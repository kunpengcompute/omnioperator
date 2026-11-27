/**
 * Copyright (C) 2023-2023. Huawei Technologies Co., Ltd. All rights reserved.
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <cstring>
#include <set>
#include <unordered_map>
#include "ParquetReader.h"
#include "reader/common/UriInfo.h"
#include "reader/arrowadapter/FileSystemAdapter.h"
#include "arrow/dataset/file_parquet.h"
#include "mutex"
#include "reader/common/PredicateCondition.h"

using namespace arrow;
using namespace arrow::internal;
using namespace parquet::arrow;
using namespace omniruntime::reader;
using namespace omniruntime::type;

static std::mutex mutex_;
static std::mutex map_mutex;
static std::unordered_map<std::string, Filesystem*> restore_filesysptr;
static constexpr int32_t LOCAL_FILE_PREFIX = 5;
static constexpr int32_t LOCAL_FILE_PREFIX_EXT = 7;
static const std::string LOCAL_FILE = "file:";
static const std::string HDFS_FILE = "hdfs:";
static const std::string ARROW_LIST_FIELD_SUFFIX = ".list.element";
static const std::string ARROW_MAP_FIELD_SUFFIX = ".key_value.key";

namespace
{

void ClearRecordBatch(std::vector<BaseVector*>& recordBatch)
{
    for (auto vec : recordBatch)
    {
        delete vec;
    }
    recordBatch.clear();
}

using ColumnReaders = std::vector<std::shared_ptr<ParquetColumnReader>>;

// Trailing pool param forwards the per-task pool from ParquetReader's
// options_->GetTaskPool() through to the hot CreateVector allocation inside
// common::GetFlatBaseVectorsFromBitMark. Symmetric with OrcReader.cpp.
uint64_t FilterData(uint8_t *bitMark, std::vector<BaseVector*> *recordBatch, int32_t vectorSize,
                    const std::set<int32_t>& isNullSet, const std::set<int32_t>& isNotNullSet,
                    omniruntime::mem::OmniTaskMemoryPool *taskPool)
{
    std::vector<BaseVector*> resultBatch;
    if (common::GetFlatBaseVectorsFromBitMark(*recordBatch, resultBatch, bitMark, vectorSize, isNullSet, isNotNullSet,
                                              taskPool)) {
        ClearRecordBatch(*recordBatch);
        *recordBatch = std::move(resultBatch);
        return (*recordBatch)[0]->GetSize();
    }
    ClearRecordBatch(resultBatch);
    return vectorSize;
}

void PackOneColumn(BaseVector *&col, uint8_t *bitMark, int32_t vectorSize, bool isAllNull, bool isAllNotNull,
                   omniruntime::mem::OmniTaskMemoryPool *taskPool) {
    std::vector<BaseVector *> one{col}, out;
    std::set<int32_t> nullSet, notNullSet;
    if (isAllNull) nullSet.insert(0);
    if (isAllNotNull) notNullSet.insert(0);
    if (common::GetFlatBaseVectorsFromBitMark(one, out, bitMark, vectorSize, nullSet, notNullSet, taskPool)) {
        col = out[0];
        delete one[0];
    }
}

bool CanPushFilter(const std::shared_ptr<common::PredicateCondition> &pred, const ColumnReaders &readers,
                   std::set<int32_t> &filter_cols)
{
    filter_cols.clear();
    if (pred == nullptr || pred->MutableBitMark() == nullptr) {
        return false;
    }
    pred->CollectFilterColumns(filter_cols);
    const int32_t nreaders = static_cast<int32_t>(readers.size());
    for (int32_t c : filter_cols) {
        if (c < 0 || c >= nreaders) {
            return false;
        }
    }
    return !filter_cols.empty();
}

void BindCacheCols(ColumnReaders &readers, common::PredicateCondition *pred, const std::set<int32_t> &cols,
                   uint8_t *dst, int32_t n, FilterBitCombine rest, bool pack_first)
{
    bool first = true;
    for (int32_t c : cols) {
        readers[c]->SetDictCacheFilter(pred, c, dst, n, first ? FilterBitCombine::kSet : rest, pack_first && first);
        first = false;
    }
}

void AndBitMark(uint8_t *dst, const uint8_t *src, int32_t nbytes)
{
    for (int32_t i = 0; i < nbytes; ++i) {
        dst[i] &= src[i];
    }
}

void BindDictCache(ColumnReaders &readers, common::PredicateCondition *pred, const common::DictCachePlan &plan,
                   uint8_t *bits, int32_t n, int32_t nbytes, std::vector<std::vector<uint8_t>> &or_scratch)
{
    if (plan.Empty()) {
        return;
    }
    BindCacheCols(readers, pred, plan.and_cols, bits, n, FilterBitCombine::kAnd, false);
    const bool or_into_main = plan.WritesOrIntoMain();
    if (!or_into_main) {
        or_scratch.resize(plan.or_groups.size());
    }
    for (size_t gi = 0; gi < plan.or_groups.size(); ++gi) {
        uint8_t *dst = bits;
        if (!or_into_main) {
            or_scratch[gi].assign(static_cast<size_t>(nbytes) + 8, 0);
            dst = or_scratch[gi].data();
        }
        BindCacheCols(readers, pred, plan.or_groups[gi].cols, dst, n, FilterBitCombine::kOr, false);
    }
}

void MergeCachedBitMark(common::PredicateCondition *pred, std::vector<BaseVector *> &batch,
                        const common::DictCachePlan &plan, uint8_t *bits, int32_t nbytes,
                        const std::vector<std::vector<uint8_t>> &or_scratch)
{
    for (size_t gi = 0; gi < or_scratch.size(); ++gi) {
        const uint8_t *src = or_scratch[gi].data();
        if (plan.and_cols.empty() && gi == 0) {
            memcpy(bits, src, static_cast<size_t>(nbytes));
        } else {
            AndBitMark(bits, src, nbytes);
        }
    }
    for (auto *cj : plan.remaining) {
        AndBitMark(bits, cj->compute(batch).trueBits, nbytes);
    }
}

Status DecodeAllColumns(ColumnReaders &readers, std::vector<BaseVector *> &batch, int64_t read_size)
{
    for (size_t i = 0; i < readers.size(); ++i) {
        RETURN_NOT_OK(readers[i]->NextBatch(read_size, &batch[i]));
    }
    return Status::OK();
}

void FinishPackedBatch(ColumnReaders &readers, common::PredicateCondition *pred, std::vector<BaseVector *> &batch,
                       uint8_t *bits, int32_t read_size, int32_t pass_n, long *batchRowSize,
                       FilterBatchState &filter_batch, omniruntime::mem::OmniTaskMemoryPool *taskPool)
{
    if (pass_n <= 0) {
        return;
    }
    auto packed_ok = [&](size_t i) {
        return readers[i]->UsedPackedSelect() && batch[i] != nullptr && batch[i]->GetSize() == pass_n;
    };
    const bool full_pass = pass_n == read_size;
    bool any_packed = full_pass;
    for (size_t i = 0; !any_packed && i < readers.size(); ++i) {
        any_packed = packed_ok(i);
    }
    if (!any_packed) {
        return;
    }
    if (!full_pass) {
        const auto &nullSet = pred->getIsAllNullColumns();
        const auto &notNullSet = pred->getIsAllNotNullColumns();
        for (size_t i = 0; i < readers.size(); ++i) {
            if (packed_ok(i) || batch[i] == nullptr) {
                continue;
            }
            const int32_t col = static_cast<int32_t>(i);
            PackOneColumn(batch[i], bits, read_size, nullSet.count(col) != 0,
                          notNullSet.count(col) != 0 || !batch[i]->HasNull(), taskPool);
        }
    }
    filter_batch.columns_packed = true;
    *batchRowSize = pass_n;
}

Status DecodeWithPushedFilter(ColumnReaders &readers, common::PredicateCondition *pred,
                              const std::set<int32_t> &filter_cols, std::vector<BaseVector *> &batch,
                              long *batchRowSize, int64_t read_size, FilterBatchState &filter_batch,
                              omniruntime::mem::OmniTaskMemoryPool *taskPool)
{
    const int32_t n = static_cast<int32_t>(read_size);
    uint8_t *bits = pred->MutableBitMark();
    const int32_t nbytes = omniruntime::BitUtil::Nbytes(n);
    memset(bits, 0, static_cast<size_t>(nbytes));

    common::DictCachePlan plan;
    common::BuildDictCachePlan(pred, plan);
    std::vector<std::vector<uint8_t>> or_scratch;
    BindDictCache(readers, pred, plan, bits, n, nbytes, or_scratch);

    const std::set<int32_t> cache_cols = plan.CacheCols();
    const bool try_cache = !plan.Empty();
    bool cache_ok = try_cache;
    for (int32_t c : filter_cols) {
        RETURN_NOT_OK(readers[c]->NextBatch(read_size, &batch[c]));
        if (try_cache && cache_cols.count(c) != 0) {
            cache_ok = cache_ok && readers[c]->DictCacheFilledBits();
        }
    }
    if (!cache_ok) {
        pred->compute(batch);
    } else {
        MergeCachedBitMark(pred, batch, plan, bits, nbytes, or_scratch);
    }
    filter_batch.bits_ready = true;

    const int32_t pass_n = omniruntime::BitUtil::CountBits(reinterpret_cast<const uint64_t *>(bits), 0, n);
    const bool pack_payloads = pass_n < n;
    for (size_t i = 0; i < readers.size(); ++i) {
        if (filter_cols.count(static_cast<int32_t>(i)) != 0) {
            continue;
        }
        if (pack_payloads) {
            readers[i]->SetPackedSelectBits(bits);
        }
        RETURN_NOT_OK(readers[i]->NextBatch(read_size, &batch[i]));
    }
    FinishPackedBatch(readers, pred, batch, bits, n, pass_n, batchRowSize, filter_batch, taskPool);
    return Status::OK();
}

bool ReadAndFilterData(ParquetRowReader& rowReaderPtr,
                       std::vector<BaseVector*> *recordBatch, uint64_t &batchRowSize, int *omniTypeId, uint64_t batchLen)
{
    batchRowSize = rowReaderPtr.NextDirect(recordBatch, omniTypeId, batchLen);
    std::shared_ptr<common::PredicateCondition>& predicateCondition = rowReaderPtr.GetPredicatePtr();
    if (batchRowSize == 0 || predicateCondition == nullptr) {
        return false;
    }
    try {
        const FilterBatchState &filter_batch = rowReaderPtr.LastFilterBatch();
        uint8_t *bitMark = filter_batch.bits_ready ? predicateCondition->MutableBitMark()
                                                  : predicateCondition->compute(*recordBatch).trueBits;
        int32_t vectorSize = filter_batch.bits_ready ? filter_batch.full_read_size : (*recordBatch)[0]->GetSize();
        if (vectorSize <= 0) {
            vectorSize = (*recordBatch)[0]->GetSize();
        }
        if (omniruntime::BitUtil::CountBits(reinterpret_cast<const uint64_t *>(bitMark), 0, vectorSize) == 0) {
            ClearRecordBatch(*recordBatch);
            return true;
        }
        if (filter_batch.columns_packed) {
            return false;
        }
        // Thread the per-task pool from ParquetReader's options_->GetTaskPool()
        // (same source as OrcRowReader).
        auto* taskPool = rowReaderPtr.GetTaskPool();
        batchRowSize = FilterData(bitMark, recordBatch, vectorSize, predicateCondition->getIsAllNullColumns(),
                                  predicateCondition->getIsAllNotNullColumns(), taskPool);
    } catch (const std::exception &e) {
        ClearRecordBatch(*recordBatch);
        throw OmniException("OPERATOR_RUNTIME_ERROR", std::string("Parquet predicate filtering failed: ") + e.what());
    }
    return false;
}

}

const FilterBatchState &ParquetRowReader::LastFilterBatch() const { return parquetReader_.LastFilterBatch(); }

ParquetRowReader::ParquetRowReader(ParquetReader &parquetReader) : parquetReader_(parquetReader) {
    this->predicatePtr = parquetReader.GetOptions()->GetPredicatePtr();
    this->rowType_ = parquetReader.GetOptions()->GetRowType();
    this->fileRowType_ = parquetReader.GetOptions()->GetFileRowType();
    this->julianPtr = parquetReader.GetOptions()->GetJulianPtr();
}

uint64_t ParquetRowReader::Next(std::vector<BaseVector *> **batch, int *omniTypeId, uint64_t batchLen)
{
    auto recordBatch = new std::vector<omniruntime::vec::BaseVector *>(parquetReader_.columnReaders.size(), nullptr);
    uint64_t batchRowSize = 0;
    bool needReadAgain = ReadAndFilterData(*this, recordBatch, batchRowSize, omniTypeId, batchLen);
    while (needReadAgain) {
        ClearRecordBatch(*recordBatch);
        recordBatch->assign(parquetReader_.columnReaders.size(), nullptr);
        needReadAgain = ReadAndFilterData(*this, recordBatch, batchRowSize, omniTypeId, batchLen);
    }

    *batch = recordBatch;
    if (batchRowSize <= 0) {
        ClearRecordBatch(*recordBatch);
        return 0;
    }

    return batchRowSize;
}

uint64_t ParquetRowReader::NextDirect(std::vector<BaseVector *> *batch, int *omniTypeId, uint64_t batchLen)
{
    long batchRowSize = 0;
    auto state = parquetReader_.ReadNextBatch(*batch, &batchRowSize);
    if (!state.ok()) {
        ClearRecordBatch(*batch);
        throw OmniException(state.ToString().c_str());
        return 0;
    }
    return static_cast<uint64_t>(batchRowSize);
}

// the ugi is UserGroupInformation
std::string omniruntime::reader::GetFileSystemKey(std::string& path, std::string& ugi)
{
    // if the local file, all the files are the same key "file:"
    std::string result = ugi;

    // if the hdfs file, only get the ip and port just like the ugi + ip + port as key
    if (path.substr(0, LOCAL_FILE_PREFIX) == HDFS_FILE) {
        auto end = path.find("/", LOCAL_FILE_PREFIX_EXT);
        std::string ip_and_port = path.substr(LOCAL_FILE_PREFIX_EXT, end - LOCAL_FILE_PREFIX_EXT);
        result += ip_and_port;
        return result;
    }

    // if the local file, get the ugi + "file" as the key
    if (path.substr(0, LOCAL_FILE_PREFIX) == LOCAL_FILE) {
        // process the path "file://" head, the arrow could not read the head
        path = path.substr(LOCAL_FILE_PREFIX);
        result += "file:";
        return result;
    }

    // if not the local, not the hdfs, get the ugi + path as the key
    result += path;
    return result;
}

Filesystem* omniruntime::reader::GetFileSystemPtr(UriInfo &uri, std::string& ugi, arrow::Status &status)
{
    std::string fullPath = uri.ToString();
    auto key = GetFileSystemKey(fullPath, ugi);

    // if not find key, create the filesystem ptr
    std::lock_guard<std::mutex> lock(map_mutex);
    auto iter = restore_filesysptr.find(key);
    if (iter == restore_filesysptr.end()) {
        Filesystem* fs = new Filesystem();
        auto result = arrow_adapter::FileSystemFromUriOrPath(uri);
        status = result.status();
        if (!status.ok()) {
          delete fs;
          return nullptr;
        }
        fs->filesys_ptr = std::move(result).ValueUnsafe();
        restore_filesysptr[key] = fs;
    }

    return restore_filesysptr[key];
}

Status ParquetReader::InitReader(UriInfo &uri, int64_t capacity, std::string& ugi)
{
    // Configure reader settings
    auto reader_properties = parquet::ReaderProperties(pool);

    // Configure Arrow-specific reader settings
    auto arrow_reader_properties = parquet::ArrowReaderProperties();
    arrow_reader_properties.set_batch_size(capacity);

    // Get the file from filesystem
    Status result;
    mutex_.lock();
    Filesystem* fs = GetFileSystemPtr(uri, ugi, result);
    mutex_.unlock();
    if (fs == nullptr || fs->filesys_ptr == nullptr) {
        return Status::IOError(result);
    }
    std::string path = uri.ToString();
    ARROW_ASSIGN_OR_RAISE(file, fs->filesys_ptr->OpenInputFile(path));

    FileReaderBuilder reader_builder;
    ARROW_RETURN_NOT_OK(reader_builder.Open(file, reader_properties));
    reader_builder.memory_pool(pool);
    reader_builder.properties(arrow_reader_properties);

    ARROW_ASSIGN_OR_RAISE(arrow_reader, reader_builder.Build());
    return arrow::Status::OK();
}

Status ParquetReader::InitRecordReader(int64_t start, int64_t end, bool hasExpressionTree,
    Expression pushedFilterArray, const std::vector<std::string>& fieldNames)
{
    std::vector<int> row_group_indices;
    auto filesource = std::make_shared<dataset::FileSource>(file);
    ARROW_RETURN_NOT_OK(GetRowGroupIndices(*filesource, start, end, hasExpressionTree, pushedFilterArray, row_group_indices));
    std::vector<int> column_indices;
    ARROW_RETURN_NOT_OK(GetColumnIndices(fieldNames, column_indices));
    ARROW_RETURN_NOT_OK(GetRecordBatchReader(row_group_indices, column_indices));
    return arrow::Status::OK();
}

Status ParquetReader::GetRowGroupIndices(dataset::FileSource filesource, int64_t start, int64_t end,
    bool hasExpressionTree, Expression pushedFilterArray, std::vector<int> &out)
{
    auto metadata = arrow_reader->parquet_reader()->metadata();
    std::vector<int> groups;
    for (int i = 0; i < metadata->num_row_groups(); i++) {
        auto startIndex = metadata->RowGroup(i)->file_offset();
        if (startIndex >= start && startIndex < end) {
            groups.push_back(i);
        }
    }
    if (!hasExpressionTree) {
        out = groups;
        return arrow::Status::OK();
    }
    auto parquet_format = std::make_shared<arrow::dataset::ParquetFileFormat>();
    std::shared_ptr<Schema> schema;
    ARROW_RETURN_NOT_OK(arrow_reader->GetSchema(&schema));
    ARROW_ASSIGN_OR_RAISE(auto parquetFileFragment, parquet_format->MakeFragment(filesource, literal(true), schema, groups));
    ARROW_ASSIGN_OR_RAISE(auto finalExpr, pushedFilterArray.Bind(*schema));
    ARROW_RETURN_NOT_OK(parquetFileFragment->EnsureCompleteMetadata(arrow_reader.get()));
    ARROW_ASSIGN_OR_RAISE(auto readFragment, parquetFileFragment->Subset(finalExpr));
    auto result = static_cast<arrow::dataset::ParquetFileFragment*>(readFragment.get())->row_groups();
    out = result;
    return Status::OK();
}

Status ParquetReader::GetColumnIndices(const std::vector<std::string>& fieldNames, std::vector<int> &out)
{
    auto schema = arrow_reader->parquet_reader()->metadata()->schema();

    int index = 0;
    for (const auto& fieldName : fieldNames) {
        if ((index = schema->ColumnIndex(fieldName)) != -1) {
            out.push_back(index);
        } else if ((index = schema->ColumnIndex(fieldName + ARROW_LIST_FIELD_SUFFIX)) != -1) {
            out.push_back(index);
        } else if ((index = schema->ColumnIndex(fieldName + ARROW_MAP_FIELD_SUFFIX)) != -1) {
            out.push_back(index);
        } else {
            return Status::Invalid("Field not found in schema: " + fieldName);
        }
    }
    return Status::OK();
}

Status ParquetReader::ReadNextBatch(std::vector<omniruntime::vec::BaseVector*> &batch, long *batchRowSize)
{
    ARROW_RETURN_NOT_OK(rb_reader->ReadNext(batch, batchRowSize));
    return arrow::Status::OK();
}

Status ParquetReader::ReadOneBatch(std::vector<omniruntime::vec::BaseVector*> &batch, long *batchRowSize,
                                   int64_t read_size)
{
    filter_batch_.BeginBatch(static_cast<int32_t>(read_size));
    for (auto &reader : columnReaders) {
        reader->ClearFilterBindings();
    }

    const auto &pred = options_->GetPredicatePtr();
    std::set<int32_t> filter_cols;
    if (!CanPushFilter(pred, columnReaders, filter_cols)) {
        filter_batch_.ClearReadSize();
        return DecodeAllColumns(columnReaders, batch, read_size);
    }
    return DecodeWithPushedFilter(columnReaders, pred.get(), filter_cols, batch, batchRowSize, read_size, filter_batch_,
                                  options_->GetTaskPool());
}

Status ParquetReader::GetRecordBatchReader(const std::vector<int> &row_group_indices,
    const std::vector<int> &column_indices)
{
    std::shared_ptr<::arrow::Schema> batch_schema;
    RETURN_NOT_OK(GetFieldReaders(row_group_indices, column_indices, &columnReaders, &batch_schema));

    // Thread the per-task pool down to every column reader's leaf record reader so the
    // bulk decode in ParquetTypedRecordReader::InitVec allocates pool-accounted output
    // Vectors. nullptr is tolerated by the pool-bound Vector ctor. Symmetric with ORC.
    auto* taskPool = options_ != nullptr ? options_->GetTaskPool() : nullptr;
    for (const auto& columnReader : columnReaders) {
        if (columnReader != nullptr) {
            columnReader->SetTaskPool(taskPool);
        }
    }

    int64_t num_rows = 0;
    for(int row_group : row_group_indices) {
        num_rows += arrow_reader->parquet_reader()->metadata()->RowGroup(row_group)->num_rows();
    }
    auto batches = [num_rows, this](std::vector<omniruntime::vec::BaseVector*> &batch, long *batchRowSize) mutable -> Status {
        const int64_t read_size = std::min(arrow_reader->properties().batch_size(), num_rows);
        num_rows -= read_size;
        *batchRowSize = read_size;
        if (columnReaders.empty() || read_size <= 0) {
            return Status::OK();
        }
        try {
            RETURN_NOT_OK(ReadOneBatch(batch, batchRowSize, read_size));
        } catch (const std::exception &e) {
            return Status::Invalid(e.what());
        }
        for (const auto &column : batch) {
            if (column == nullptr) {
                return Status::Invalid("BaseVector should not be nullptr after reading");
            }
        }
        return Status::OK();
    };

    // todo zhangxin
    rb_reader = std::make_unique<OmniRecordBatchReader>(std::move(batches));
    return Status::OK();
}

std::shared_ptr<std::unordered_set<int>> VectorToSharedSet(const std::vector<int> &values) {
    std::shared_ptr<std::unordered_set<int>> result(new std::unordered_set<int>());
    result->insert(values.begin(), values.end());
    return result;
}

Status ParquetReader::GetFieldReaders(const std::vector<int> &row_group_indices, const std::vector<int> &column_indices,
    std::vector<std::shared_ptr<ParquetColumnReader>>* out, std::shared_ptr<::arrow::Schema>* out_schema)
{
    // We only read schema fields which have columns indicated in the indices vector
    ARROW_ASSIGN_OR_RAISE(std::vector<int> field_indices, arrow_reader->manifest().GetFieldIndices(column_indices));
    auto included_leaves = VectorToSharedSet(column_indices);
    out->resize(field_indices.size());
    ::arrow::FieldVector out_fields(field_indices.size());

    for (size_t i = 0; i < out->size(); i++) {
        std::unique_ptr<ParquetColumnReader> reader;
        RETURN_NOT_OK(GetFieldReader(field_indices[i], included_leaves, row_group_indices, &reader));
        out_fields[i] = reader->field();
        out->at(i) = std::move(reader);
    }

    *out_schema = ::arrow::schema(std::move(out_fields), arrow_reader->manifest().schema_metadata);
    return Status::OK();
}

FileColumnIteratorFactory SomeRowGroupsFactory(std::vector<int> row_group_indices) {
    return [row_group_indices] (int i, parquet::ParquetFileReader* reader) {
        return new FileColumnIterator(i, reader, row_group_indices);
    };
}

Status ParquetReader::GetFieldReader(int i, const std::shared_ptr<std::unordered_set<int>>& included_leaves,
    const std::vector<int> &row_group_indices, std::unique_ptr<ParquetColumnReader>* out)
{
    if (ARROW_PREDICT_FALSE(i < 0 || static_cast<size_t>(i) >= arrow_reader->manifest().schema_fields.size())) {
        return Status::Invalid("Column index out of bounds (got ", i,
            ", should be between 0 and ", arrow_reader->manifest().schema_fields.size(), ")");
    }
    auto ctx = std::make_shared<ReaderContext>();
    ctx->reader = arrow_reader->parquet_reader();
    ctx->pool = pool;
    ctx->iterator_factory = SomeRowGroupsFactory(row_group_indices);
    ctx->filter_leaves = true;
    ctx->included_leaves = included_leaves;
    auto field = arrow_reader->manifest().schema_fields[i];
    return GetReader(field, field.field, ctx, out);
}

Status ParquetReader::GetReader(const SchemaField &field, const std::shared_ptr<Field> &arrow_field,
                                const std::shared_ptr<ReaderContext> &ctx, std::unique_ptr<ParquetColumnReader> *out)
{
    BEGIN_PARQUET_CATCH_EXCEPTIONS

    auto type_id = arrow_field->type()->id();

    if (type_id == ::arrow::Type::EXTENSION) {
        return Status::Invalid("Unsupported type: ", arrow_field->ToString());
    }

    if (field.children.size() == 0) {
        if (!field.is_leaf()) {
            return Status::Invalid("Parquet non-leaf node has no children");
        }
        std::unique_ptr<FileColumnIterator> input(ctx->iterator_factory(field.column_index, ctx->reader));
        *out = std::make_unique<ParquetColumnReader>(ctx, arrow_field, std::move(input), field.level_info,
                                                     rebaseInfoPtr.get());
    } else if (type_id == ::arrow::Type::LIST || type_id == ::arrow::Type::MAP ||
               type_id == ::arrow::Type::FIXED_SIZE_LIST ||
               type_id == ::arrow::Type::LARGE_LIST) {
        auto list_field = arrow_field;
        auto child = &field.children[0];
        std::unique_ptr<ParquetColumnReader> child_reader;
        RETURN_NOT_OK(GetReader(*child, child->field, ctx, &child_reader));
        if (child_reader == nullptr) {
            *out = nullptr;
            return Status::OK();
        }

        // These two types might not be equal if there column pruning occurred.
        // further down the stack.
        const std::shared_ptr<::arrow::DataType> reader_child_type = child_reader->field()->type();
        // This should really never happen but was raised as a question on the code
        // review, this should  be pretty cheap check so leave it in.
        if (ARROW_PREDICT_FALSE(list_field->type()->num_fields() != 1)) {
            return Status::Invalid("expected exactly one child field for: ",
                                   list_field->ToString());
        }
        const ::arrow::DataType& schema_child_type = *(list_field->type()->field(0)->type());
        if (type_id == ::arrow::Type::MAP) {
            list_field = list_field->WithType(std::make_shared<::arrow::MapType>(
                    field.children[0].field->type()->field(0),
                    field.children[0].field->type()->field(1)));
            *out = std::make_unique<ListReader>(ctx, list_field, field.level_info,
                                                std::move(child_reader));
        } else if (type_id == ::arrow::Type::LIST) {
            if (!reader_child_type->Equals(schema_child_type)) {
                list_field = list_field->WithType(::arrow::list(reader_child_type));
            }

            *out = std::make_unique<ListReader>(ctx, list_field, field.level_info,
                                                std::move(child_reader));
        } else if (type_id == ::arrow::Type::LARGE_LIST) {
            if (!reader_child_type->Equals(schema_child_type)) {
                list_field = list_field->WithType(::arrow::large_list(reader_child_type));
            }

            *out = std::make_unique<ListReader>(ctx, list_field, field.level_info,
                                                std::move(child_reader));
        } else if (type_id == ::arrow::Type::FIXED_SIZE_LIST) {
            if (!reader_child_type->Equals(schema_child_type)) {
                auto& fixed_list_type =
                        checked_cast<const ::arrow::FixedSizeListType&>(*list_field->type());
                int32_t list_size = fixed_list_type.list_size();
                list_field =
                        list_field->WithType(::arrow::fixed_size_list(reader_child_type, list_size));
            }

            *out = std::make_unique<ListReader>(ctx, list_field, field.level_info,
                                                std::move(child_reader));
        } else {
            return Status::UnknownError("Unknown list type: ", field.field->ToString());
        }
    } else if (type_id == ::arrow::Type::STRUCT) {
        std::vector<std::shared_ptr<Field>> child_fields;
        int arrow_field_idx = 0;
        std::vector<std::unique_ptr<ParquetColumnReader>> child_readers;
        for (const auto& child : field.children) {
            std::unique_ptr<ParquetColumnReader> child_reader;
            RETURN_NOT_OK(GetReader(child, child.field , ctx, &child_reader));
            if (!child_reader) {
                arrow_field_idx++;
                // If all children were pruned, then we do not try to read this field
                continue;
            }
            std::shared_ptr<::arrow::Field> child_field = child.field;
            const ::arrow::DataType& reader_child_type = *child_reader->field()->type();
            const ::arrow::DataType& schema_child_type =
                    *arrow_field->type()->field(arrow_field_idx++)->type();
            // These might not be equal if column pruning occurred.
            if (!schema_child_type.Equals(reader_child_type)) {
                child_field = child_field->WithType(child_reader->field()->type());
            }
            child_fields.push_back(child_field);
            child_readers.emplace_back(std::move(child_reader));
        }
        if (child_fields.empty()) {
            *out = nullptr;
            return Status::OK();
        }
        auto filtered_field =
                ::arrow::field(arrow_field->name(), ::arrow::struct_(child_fields),
                               arrow_field->nullable(), arrow_field->metadata());
        *out = std::make_unique<StructReader>(ctx, filtered_field, field.level_info,
                                              std::move(child_readers));
    } else {
        return Status::Invalid("Unsupported type: ", arrow_field->ToString());
    }
    return Status::OK();

    END_PARQUET_CATCH_EXCEPTIONS
}
