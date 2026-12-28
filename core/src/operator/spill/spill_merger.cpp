/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2024-2024. All rights reserved.
 * Description: spill merger implementation
 */
#include "spill_merger.h"
#include <unistd.h>
#include <cerrno>
#include <cstdio>
#include "vector/map_vector.h"
#include "vector/row_vector.h"

namespace omniruntime {
namespace op {
using VarcharVector = Vector<LargeStringContainer<std::string_view>>;

using namespace omniSpark;

SpillReader::SpillReader(const type::DataTypes& dataTypes, const std::string& filePath, uint64_t fileLength,
                         uint64_t totalRowCount, bool isSpillCompressEnabled, mem::OmniTaskMemoryPool* pool,
                         bool /*compareWithHashVal*/, const std::string& tag, int64_t taskAttemptId)
    : dataTypes(dataTypes),
      filePath(filePath),
      fileLength(fileLength),
      totalRowCount(totalRowCount),
      pool_(pool),
      isSpillCompressEnabled(isSpillCompressEnabled),
      tag(tag),
      taskAttemptId(taskAttemptId),
      ioTiming(SpillIoTiming::Create(taskAttemptId))
{
}

void SpillReader::CloseNoexcept() noexcept
{
    if (file) {
        SpillIoTimer timer(ioTiming ? &ioTiming->closeNanos : nullptr);
        (void)std::fclose(file);
        file = nullptr;
    }
    if (deleteFileOnClose_ && !filePath.empty()) {
        (void)std::remove(filePath.c_str());
        deleteFileOnClose_ = false;
    }
    std::vector<char>().swap(compressedBuffer_);
    std::vector<char>().swap(decompressedBuffer_);
    currentBuffer_ = nullptr;
    remainLength = 0;
}

SpillReader::~SpillReader()
{
    CloseNoexcept();
    if (ioTiming) {
        ioTiming->Log(tag, "read", fileLength, rowOffset, !failed_ && rowOffset == totalRowCount);
    }
}

ErrorCode SpillReader::ReadVecBatch(std::unique_ptr<vec::VectorBatch>& vectorBatch, bool& isEnd)
{
    isEnd = true;
    if (failed_ || rowOffset == totalRowCount) {
        CloseNoexcept();
        return failed_ ? ErrorCode::READ_FAILED : ErrorCode::SUCCESS;
    }

    SpillIoTimer timer(ioTiming ? &ioTiming->batchNanos : nullptr);
    if (ioTiming) {
        ++ioTiming->calls;
    }
    // A short read or an exception leaves the stream unusable. Return ownership to
    // the caller only after the last column has been read.
    failed_ = true;
    auto batch = std::move(vectorBatch);
    int32_t rowCount = 0;
    if (Read(&rowCount, sizeof(rowCount)) != ErrorCode::SUCCESS || rowCount <= 0 ||
        static_cast<uint64_t>(rowCount) > totalRowCount - rowOffset) {
        CloseNoexcept();
        LogError("Read spill row count failed tag=%s task=%lld file=%s", tag.c_str(),
                 static_cast<long long>(taskAttemptId), filePath.c_str());
        return ErrorCode::READ_FAILED;
    }

    // Resize clears nulls using the current row count, so it cannot grow a shrunk batch.
    if (!batch || rowOffset == 0 || rowCount > batch->GetRowCount() || batch->GetVectorCount() != dataTypes.GetSize()) {
        batch.reset();
        batch = std::make_unique<VectorBatch>(rowCount);
        batch->ResizeVectorCount(dataTypes.GetSize());
        const auto& types = dataTypes.Get();
        for (int32_t i = 0; i < dataTypes.GetSize(); ++i) {
            const auto typeId = types[i]->GetId();
            // Restored partitions may retain every batch. Grow strings to the payload
            // size and keep all restored vectors charged to the caller's task pool.
            if (typeId == OMNI_VARCHAR || typeId == OMNI_CHAR || typeId == OMNI_VARBINARY) {
                batch->SetVector(i, new VarcharVector(rowCount, pool_, 1, typeId));
            } else {
                batch->SetVector(i, VectorHelper::CreateComplexVector(pool_, types[i].get(), rowCount));
            }
        }
    } else {
        batch->Resize(rowCount);
    }

    for (int32_t i = 0; i < dataTypes.GetSize(); ++i) {
        const auto status = ReadComplexVector(dataTypes.GetType(i), batch->Get(i), rowCount);
        if (status != ErrorCode::SUCCESS) {
            CloseNoexcept();
            return status;
        }
    }
    rowOffset += rowCount;
    vectorBatch = std::move(batch);
    failed_ = false;
    isEnd = false;
    return ErrorCode::SUCCESS;
}

template <typename T>
ErrorCode SpillReader::ReadVector(BaseVector* vector, int32_t rowCount)
{
    uint8_t* nulls = unsafe::UnsafeBaseVector::GetNulls(vector);
    if (Read(nulls, BitUtil::Nbytes(rowCount)) != ErrorCode::SUCCESS) {
        LogError("Read value nulls from %s failed.", filePath.c_str());
        return ErrorCode::READ_FAILED;
    }
    if constexpr (std::is_same_v<T, std::string_view>) {
        // Format: {nulls, int32 offsets[rowCount + 1], values[offsets[rowCount]]}
        auto* resultVector = static_cast<VarcharVector*>(vector);
        auto* offsets = reinterpret_cast<int32_t*>(VectorHelper::UnsafeGetOffsetsAddr(resultVector));
        if (Read(offsets, (static_cast<size_t>(rowCount) + 1) * sizeof(int32_t)) != ErrorCode::SUCCESS) {
            LogError("Read value offsets from %s failed.", filePath.c_str());
            return ErrorCode::READ_FAILED;
        }
        if (offsets[0] != 0 || offsets[rowCount] < 0) {
            return ErrorCode::READ_FAILED;
        }
        if (const auto length = offsets[rowCount]; length > 0) {
            char* valuesBuffer = unsafe::UnsafeStringVector::ExpandStringBuffer(resultVector, length);
            if (Read(valuesBuffer, length) != ErrorCode::SUCCESS) {
                LogError("Read values from %s failed.", filePath.c_str());
                return ErrorCode::READ_FAILED;
            }
        }
    } else if constexpr (std::is_same_v<T, StringView>) {
        // StringView has no shared offset buffer to read directly into (see the write-side
        // ComputeStringViewOffsets/WriteStringViewValues helpers in spiller.cpp for why) -- read
        // offsets/values into local scratch buffers, then reconstruct each row's 16-byte
        // struct via SetValue, which deep-copies non-inline payload bytes into this vector's own
        // string buffer (vector.h's Vector<StringView>::SetValue) so the scratch buffers below can
        // be safely dropped once this function returns.
        auto resultVector = static_cast<Vector<StringView>*>(vector);

        std::vector<int32_t> offsets(static_cast<size_t>(rowCount) + 1);
        auto offsetSize = static_cast<ssize_t>(offsets.size() * sizeof(int32_t));
        if (Read(offsets.data(), offsetSize) != ErrorCode::SUCCESS) {
            LogError("Read value offsets from %s failed.", filePath.c_str());
            return ErrorCode::READ_FAILED;
        }

        auto length = offsets[rowCount];
        std::vector<char> valuesBuf;
        if (length > 0) {
            valuesBuf.resize(static_cast<size_t>(length));
            if (Read(valuesBuf.data(), length) != ErrorCode::SUCCESS) {
                LogError("Read values from %s failed.", filePath.c_str());
                return ErrorCode::READ_FAILED;
            }
        }
        for (int32_t i = 0; i < rowCount; i++) {
            if (resultVector->IsNull(i)) {
                continue;
            }
            resultVector->SetValue(i, StringView(valuesBuf.data() + offsets[i], offsets[i + 1] - offsets[i]));
        }
    } else {
        auto* values = unsafe::UnsafeVector::GetRawValues(static_cast<Vector<T>*>(vector));
        if (Read(values, static_cast<size_t>(rowCount) * sizeof(T)) != ErrorCode::SUCCESS) {
            LogError("Read values from %s failed.", filePath.c_str());
            return ErrorCode::READ_FAILED;
        }
    }
    return ErrorCode::SUCCESS;
}

std::pair<size_t, bool> parseCompressionHeader(const char* header_buf)
{
    size_t compressedSize = 0;
    bool is_original = false;

    compressedSize |= (static_cast<uint8_t>(header_buf[0]) >> 1);
    is_original = (static_cast<uint8_t>(header_buf[0]) & 0x01) == 1;

    compressedSize |= (static_cast<uint8_t>(header_buf[1]) << 7);

    compressedSize |= (static_cast<uint8_t>(header_buf[2]) << 15);

    return {compressedSize, is_original};
}

ErrorCode SpillReader::ReadNullsAndOffsets(BaseVector* vector, int64_t* offsets, int32_t rowCount, int32_t& entryCount)
{
    if (Read(unsafe::UnsafeBaseVector::GetNulls(vector), BitUtil::Nbytes(rowCount)) != ErrorCode::SUCCESS ||
        Read(offsets, (static_cast<size_t>(rowCount) + 1) * sizeof(int64_t)) != ErrorCode::SUCCESS ||
        offsets[rowCount] < 0 || offsets[rowCount] > INT32_MAX) {
        return ErrorCode::READ_FAILED;
    }
    entryCount = static_cast<int32_t>(offsets[rowCount]);
    return ErrorCode::SUCCESS;
}

ErrorCode SpillReader::ReadComplexVector(const DataTypePtr& dataType, BaseVector* vector, int32_t rowCount)
{
    const int32_t typeId = dataType->GetId();
    auto readChild = [&](const DataTypePtr& childType, const std::shared_ptr<BaseVector>& child, int32_t count) {
        child->Expand(count);
        return ReadComplexVector(childType, child.get(), count);
    };
    if (typeId == OMNI_ARRAY) {
        auto* arrayVec = static_cast<vec::ArrayVector*>(vector);
        auto arrayType = std::dynamic_pointer_cast<ArrayType>(dataType);
        auto elementVec = arrayVec->GetElementVector();
        int32_t elementCount = 0;
        if (!arrayType || !elementVec ||
            ReadNullsAndOffsets(arrayVec, arrayVec->GetOffsets(), rowCount, elementCount) != ErrorCode::SUCCESS) {
            return ErrorCode::READ_FAILED;
        }
        return readChild(arrayType->ElementType(), elementVec, elementCount);
    }
    if (typeId == OMNI_MAP) {
        auto* mapVec = static_cast<vec::MapVector*>(vector);
        auto mapType = std::dynamic_pointer_cast<MapType>(dataType);
        int32_t entryCount = 0;
        if (!mapType || ReadNullsAndOffsets(mapVec, mapVec->GetOffsets(), rowCount, entryCount) != ErrorCode::SUCCESS) {
            return ErrorCode::READ_FAILED;
        }
        if (auto keyVec = mapVec->GetKeyVector()) {
            if (auto res = readChild(mapType->Key(), keyVec, entryCount); res != ErrorCode::SUCCESS)
                return res;
        }
        if (auto valueVec = mapVec->GetValueVector()) {
            if (auto res = readChild(mapType->Value(), valueVec, entryCount); res != ErrorCode::SUCCESS)
                return res;
        }
        return ErrorCode::SUCCESS;
    }
    if (typeId == OMNI_ROW) {
        auto* rowVec = static_cast<vec::RowVector*>(vector);
        auto rowType = std::dynamic_pointer_cast<RowType>(dataType);
        if (!rowType ||
            Read(unsafe::UnsafeBaseVector::GetNulls(rowVec), BitUtil::Nbytes(rowCount)) != ErrorCode::SUCCESS) {
            return ErrorCode::READ_FAILED;
        }
        auto& children = rowVec->Children();
        for (size_t i = 0; i < children.size() && i < static_cast<size_t>(rowType->Size()); ++i) {
            if (children[i]) {
                if (auto res = ReadComplexVector(rowType->Type(static_cast<int>(i)), children[i].get(), rowCount);
                    res != ErrorCode::SUCCESS) {
                    return res;
                }
            }
        }
        return ErrorCode::SUCCESS;
    }
    return detail::DispatchSpillPrimitive(
        typeId, [&](auto tag) { return ReadVector<typename decltype(tag)::type>(vector, rowCount); },
        [&]() -> ErrorCode {
            LogError("ReadComplexVector failed for unsupported typeId=%d", typeId);
            return ErrorCode::READ_FAILED;
        });
}

ErrorCode SpillReader::Read(void* buf, size_t bufSize)
{
    if (bufSize == 0) {
        return ErrorCode::SUCCESS;
    }
    if (!file) {
        if (filePath.empty()) {
            return ErrorCode::READ_FAILED;
        }
        file = std::fopen(filePath.c_str(), "rb");
        if (!file) {
            const int error = errno;
            LogError("Open spill file %s failed (errno=%d).", filePath.c_str(), error);
            return ErrorCode::READ_FAILED;
        }
    }
    if (isSpillCompressEnabled) {
        return ReadWithCompress(buf, bufSize);
    }
    if (ReadDisk(buf, bufSize) != bufSize) {
        const int error = std::ferror(file) ? errno : EIO;
        LogError("Read from %s failed (errno=%d).", filePath.c_str(), error);
        return ErrorCode::READ_FAILED;
    }
    return ErrorCode::SUCCESS;
}

size_t SpillReader::ReadDisk(void* buf, size_t bytes)
{
    if (!ioTiming) {
        return std::fread(buf, 1, bytes, file);
    }
    size_t count;
    {
        SpillIoTimer timer(&ioTiming->diskIo.nanos);
        count = std::fread(buf, 1, bytes, file);
    }
    if (count != 0) {
        ioTiming->diskIo.Record(count);
    }
    return count;
}

ErrorCode SpillReader::ReadWithCompress(void* buf, size_t bufSize)
{
    if (bufSize == 0) {
        return ErrorCode::SUCCESS;
    }

    auto* dst = static_cast<uint8_t*>(buf);
    while (bufSize > 0) {
        if (remainLength == 0) {
            char header_data[3];
            if (ReadDisk(header_data, 3) != 3) {
                return ErrorCode::READ_FAILED;
            }
            std::pair<size_t, bool> header_info = parseCompressionHeader(header_data);
            size_t compressed_block_size = header_info.first;
            bool is_original_data = header_info.second;
            const size_t maxAllowedBlockSize = is_original_data ? static_cast<size_t>(SPILL_COMPRESS_BLOCK_SIZE) :
                                                                  (static_cast<size_t>(SPILL_COMPRESS_BLOCK_SIZE) * 2);
            if (compressed_block_size == 0 || compressed_block_size > maxAllowedBlockSize) {
                return ErrorCode::READ_FAILED;
            }
            if (compressedBuffer_.size() < compressed_block_size) {
                compressedBuffer_.resize(compressed_block_size);
            }
            if (ReadDisk(compressedBuffer_.data(), compressed_block_size) != compressed_block_size) {
                return ErrorCode::READ_FAILED;
            }
            if (is_original_data) {
                currentBuffer_ = compressedBuffer_.data();
                remainLength = static_cast<int32_t>(compressed_block_size);
            } else {
                if (decompressedBuffer_.empty()) {
                    decompressedBuffer_.resize(SPILL_COMPRESS_BLOCK_SIZE);
                }
                int decomp_len = LZ4_decompress_safe(compressedBuffer_.data(), decompressedBuffer_.data(),
                                                     static_cast<int>(compressed_block_size),
                                                     static_cast<int>(decompressedBuffer_.size()));
                if (decomp_len <= 0) {
                    return ErrorCode::READ_FAILED;
                }
                currentBuffer_ = decompressedBuffer_.data();
                remainLength = decomp_len;
            }
        }

        const size_t bytes_to_copy = std::min(static_cast<size_t>(remainLength), bufSize);
        memcpy(dst, currentBuffer_, bytes_to_copy);
        dst += bytes_to_copy;
        bufSize -= bytes_to_copy;
        currentBuffer_ += bytes_to_copy;
        remainLength -= static_cast<int32_t>(bytes_to_copy);
    }

    return ErrorCode::SUCCESS;
}

int32_t SpillMergeStream::CompareTo(const SpillMergeStream& other)
{
    auto leftVectorBatch = currentBatchPtr;
    auto rightVectorBatch = other.currentBatchPtr;
    auto leftPosition = currentRowIdx;
    auto rightPosition = other.currentRowIdx;
    auto sortColsCount = sortCols.size();
    if (compareWithHashVal) {
        BaseVector* leftHashVector = leftVectorBatch->Get(0);
        BaseVector* rightHashVector = rightVectorBatch->Get(0);

        for (size_t i = 0; i < sortColsCount; i++) {
            int32_t sortCol = sortCols[i];
            BaseVector* leftVector = leftVectorBatch->Get(sortCol);
            BaseVector* rightVector = rightVectorBatch->Get(sortCol);
            int32_t compare = sortCompareFuncsWithHashVal[i](leftHashVector, leftVector, leftPosition, rightHashVector,
                                                             rightVector, rightPosition);
            if (compare != 0) {
                return compare;
            }
        }
        return 0;
    }

    for (size_t i = 0; i < sortColsCount; i++) {
        int32_t sortCol = sortCols[i];
        BaseVector* leftVector = leftVectorBatch->Get(sortCol);
        BaseVector* rightVector = rightVectorBatch->Get(sortCol);
        int32_t compare = sortCompareFuncs[i](leftVector, leftPosition, rightVector, rightPosition);
        if (compare != 0) {
            return compare;
        }
    }
    return 0;
}

void SpillMerger::SetCompareFunctionsWithHashVal(const type::DataTypes& dataTypes, const std::vector<int32_t>& sortCols,
                                                 const std::vector<SortOrder>& sortOrders,
                                                 std::vector<OperatorUtil::CompareFuncWithHashVal>& sortCompareFuncs)
{
    auto dataTypeIds = dataTypes.GetIds();
    auto sortColSize = sortCols.size();
    for (size_t i = 0; i < sortColSize; i++) {
        auto typeId = dataTypeIds[sortCols[i]];
        bool isAscending = sortOrders[i].IsAscending();
        bool isNullsFirst = sortOrders[i].IsNullsFirst();
        switch (typeId) {
            case OMNI_CHAR:
            case OMNI_VARCHAR:
                SetCompareFunctionWithHashVal<std::string_view>(isAscending, isNullsFirst, sortCompareFuncs);
                break;

            case OMNI_STRING_VIEW:
                // T = StringView (not std::string_view) takes CompareFlatTemplateWithHashVal's
                // generic branch, which reads via Vector<StringView>::GetValue and compares with
                // StringView's own operator>/operator< -- correct without any VARCHAR-specific
                // handling, unlike the std::string_view branch above (which is hardcoded to
                // reinterpret_cast to VarcharVector and would corrupt memory if used for this type).
                SetCompareFunctionWithHashVal<StringView>(isAscending, isNullsFirst, sortCompareFuncs);
                break;

            default:
                std::string errStr =
                    "Do not support the data type" + std::to_string(typeId) + " in SetCompareFunctions.";
                throw omniruntime::exception::OmniException("OPERATOR_RUNTIME_ERROR", errStr);
        }
    }
}

void SpillMerger::SetCompareFunctions(const type::DataTypes& dataTypes, const std::vector<int32_t>& sortCols,
                                      const std::vector<SortOrder>& sortOrders,
                                      std::vector<OperatorUtil::CompareFunc>& sortCompareFuncs)
{
    auto dataTypeIds = dataTypes.GetIds();
    for (size_t i = 0; i < sortCols.size(); ++i) {
        const auto typeId = dataTypeIds[sortCols[i]];
        const bool isAscending = sortOrders[i].IsAscending();
        const bool isNullsFirst = sortOrders[i].IsNullsFirst();
        // DispatchSpillPrimitive maps OMNI_STRING_VIEW to StringView so it takes
        // CompareFlatTemplate's generic (non-VARCHAR-hardcoded) branch.
        detail::DispatchSpillPrimitive(
            typeId,
            [&](auto tag) {
                SetCompareFunction<typename decltype(tag)::type>(isAscending, isNullsFirst, sortCompareFuncs);
            },
            [&] {
                throw omniruntime::exception::OmniException(
                    "OPERATOR_RUNTIME_ERROR",
                    "Do not support the data type" + std::to_string(typeId) + " in SetCompareFunctions.");
            });
    }
}

template <typename T>
void SpillMerger::SetCompareFunctionWithHashVal(bool isAscending, bool isNullsFirst,
                                                std::vector<OperatorUtil::CompareFuncWithHashVal>& sortCompareFuncs)
{
    sortCompareFuncs.emplace_back(
        isAscending ? (isNullsFirst ? OperatorUtil::CompareFlatTemplateWithHashVal<T, true, true, true> :
                                      OperatorUtil::CompareFlatTemplateWithHashVal<T, true, true, false>) :
                      (isNullsFirst ? OperatorUtil::CompareFlatTemplateWithHashVal<T, false, true, true> :
                                      OperatorUtil::CompareFlatTemplateWithHashVal<T, false, true, false>));
}

template <typename T>
void SpillMerger::SetCompareFunction(bool isAscending, bool isNullsFirst,
                                     std::vector<OperatorUtil::CompareFunc>& sortCompareFuncs)
{
    sortCompareFuncs.emplace_back(isAscending ?
                                      (isNullsFirst ? OperatorUtil::CompareFlatTemplate<T, true, true, true> :
                                                      OperatorUtil::CompareFlatTemplate<T, true, true, false>) :
                                      (isNullsFirst ? OperatorUtil::CompareFlatTemplate<T, false, true, true> :
                                                      OperatorUtil::CompareFlatTemplate<T, false, true, false>));
}

SpillMergeStream* SpillMergeStream::Create(const type::DataTypes& dataTypes, const SpillFileInfo& fileInfo,
                                           const std::vector<int32_t>& sortCols,
                                           std::vector<OperatorUtil::CompareFunc>& sortCompareFuncs,
                                           SpillTracker* tracker, bool compressEnabled,
                                           omniruntime::mem::OmniTaskMemoryPool* pool, const std::string& tag,
                                           ErrorCode* errorOut, bool deleteFileOnClose)
{
    std::unique_ptr<SpillMergeStream> stream(
        new SpillMergeStream(dataTypes, fileInfo, sortCols, sortCompareFuncs, tracker, compressEnabled, pool, tag));
    return FinalizeCreate(std::move(stream), errorOut, deleteFileOnClose);
}

SpillMergeStream* SpillMergeStream::Create(const type::DataTypes& dataTypes, const SpillFileInfo& fileInfo,
                                           const std::vector<int32_t>& sortCols,
                                           std::vector<OperatorUtil::CompareFuncWithHashVal>& sortCompareFuncs,
                                           SpillTracker* tracker, bool spillCompressEnabled,
                                           omniruntime::mem::OmniTaskMemoryPool* pool, bool isCompareWithHashVal,
                                           const std::string& tag, ErrorCode* errorOut, bool deleteFileOnClose)
{
    std::unique_ptr<SpillMergeStream> stream(new SpillMergeStream(dataTypes, fileInfo, sortCols, sortCompareFuncs,
                                                                  tracker, spillCompressEnabled, isCompareWithHashVal,
                                                                  pool, tag));
    return FinalizeCreate(std::move(stream), errorOut, deleteFileOnClose);
}

SpillMergeStream::SpillMergeStream(const type::DataTypes& dataTypes, const SpillFileInfo& fileInfo,
                                   const std::vector<int32_t>& sortCols,
                                   std::vector<OperatorUtil::CompareFunc>& sortCompareFuncs,
                                   SpillTracker* /*spillTracker*/, bool isSpillCompressEnabled,
                                   omniruntime::mem::OmniTaskMemoryPool* pool, const std::string& tag)
    : sortCols(sortCols),
      sortCompareFuncs(sortCompareFuncs),
      reader(std::make_unique<SpillReader>(dataTypes, fileInfo.filePath, fileInfo.fileLength, fileInfo.totalRowCount,
                                           isSpillCompressEnabled, pool, false, tag))
{
}

SpillMergeStream::SpillMergeStream(const type::DataTypes& dataTypes, const SpillFileInfo& fileInfo,
                                   const std::vector<int32_t>& sortCols,
                                   std::vector<OperatorUtil::CompareFuncWithHashVal>& sortCompareFuncs,
                                   SpillTracker* /*spillTracker*/, bool isSpillCompressEnabled,
                                   bool isCompareWithHashVal, omniruntime::mem::OmniTaskMemoryPool* pool,
                                   const std::string& tag)
    : sortCols(sortCols),
      sortCompareFuncsWithHashVal(sortCompareFuncs),
      compareWithHashVal(isCompareWithHashVal),
      reader(std::make_unique<SpillReader>(dataTypes, fileInfo.filePath, fileInfo.fileLength, fileInfo.totalRowCount,
                                           isSpillCompressEnabled, pool, compareWithHashVal, tag))
{
}

ErrorCode SpillMergeStream::GetNextBatch()
{
    bool isEnd = false;
    auto result = reader->ReadVecBatch(currentBatch, isEnd);
    currentBatchPtr = currentBatch.get();
    if (isEnd) {
        currentBatch.reset();
        currentBatchPtr = nullptr;
        currentRowIdx = 0;
        currentRowCount = 0;
        return result;
    }

    currentRowIdx = 0;
    currentRowCount = currentBatchPtr->GetRowCount();
    return result;
}

void SpillMergeStream::Pop()
{
    if (++currentRowIdx >= currentRowCount) {
        auto result = GetNextBatch();
        if (result != ErrorCode::SUCCESS) {
            std::string errMsg = "Read from spill file " + reader->GetFilePath() + " failed.";
            throw omniruntime::exception::OmniException("SPILL_READ_FAILED", errMsg);
        }
    }
}

SpillMergeStream* SpillMergeStream::FinalizeCreate(std::unique_ptr<SpillMergeStream> stream, ErrorCode* errorOut,
                                                   bool deleteFileOnClose)
{
    stream->SetDeleteFileOnClose(deleteFileOnClose);
    auto result = stream->GetNextBatch();
    if (result != ErrorCode::SUCCESS) {
        if (errorOut != nullptr) {
            *errorOut = result;
        }
        return nullptr;
    }
    return stream.release();
}

SpillMerger* SpillMerger::Create(const type::DataTypes& dataTypes, const std::vector<int32_t>& sortCols,
                                 const std::vector<SortOrder>& sortOrders, SpillTracker* tracker,
                                 const std::vector<SpillFileInfo>& spillFiles, bool isSpillCompressEnabled,
                                 omniruntime::mem::OmniTaskMemoryPool* pool, bool compareWithHashVal,
                                 const std::string& tag, ErrorCode* errorOut, bool deleteFilesOnClose)
{
    if (errorOut != nullptr) {
        *errorOut = ErrorCode::SUCCESS;
    }
    std::vector<OperatorUtil::CompareFunc> sortCompareFuncs;
    std::vector<OperatorUtil::CompareFuncWithHashVal> sortCompareFuncsWithHashVal;
    if (compareWithHashVal) {
        SetCompareFunctionsWithHashVal(dataTypes, sortCols, sortOrders, sortCompareFuncsWithHashVal);
    } else {
        SetCompareFunctions(dataTypes, sortCols, sortOrders, sortCompareFuncs);
    }

    std::vector<std::unique_ptr<SpillMergeStream>> ownedStreams;
    ownedStreams.reserve(spillFiles.size());
    uint64_t mergedRowCount = 0;
    for (const auto& fileInfo : spillFiles) {
        if (fileInfo.totalRowCount > UINT64_MAX - mergedRowCount) {
            if (errorOut) {
                *errorOut = ErrorCode::READ_FAILED;
            }
            return nullptr;
        }
        std::unique_ptr<SpillMergeStream> stream(
            compareWithHashVal ?
                SpillMergeStream::Create(dataTypes, fileInfo, sortCols, sortCompareFuncsWithHashVal, tracker,
                                         isSpillCompressEnabled, pool, compareWithHashVal, tag, errorOut, false) :
                SpillMergeStream::Create(dataTypes, fileInfo, sortCols, sortCompareFuncs, tracker,
                                         isSpillCompressEnabled, pool, tag, errorOut, false));
        if (!stream) {
            return nullptr;
        }
        ownedStreams.emplace_back(std::move(stream));
        mergedRowCount += fileInfo.totalRowCount;
    }
    std::vector<SpillMergeStream*> streams;
    streams.reserve(ownedStreams.size());
    for (const auto& s : ownedStreams) {
        streams.push_back(s.get());
    }
    // Input files still belong to the caller if opening any one stream or
    // constructing the merge tree fails.
    auto* merger = new SpillMerger(streams, mergedRowCount, tracker);
    for (auto& s : ownedStreams) {
        s->SetDeleteFileOnClose(deleteFilesOnClose);
        s.release();
    }
    return merger;
}

SpillMerger::SpillMerger(const std::vector<SpillMergeStream*>& streams, uint64_t totalRowCount,
                         SpillTracker* spillTracker)
    : mergeStreams(streams.empty() ? nullptr : new LoserTree<SpillMergeStream>(streams)),
      totalRowCount(totalRowCount),
      spillTracker(spillTracker)
{
}

SpillMerger::~SpillMerger()
{
    delete mergeStreams;
    delete spillTracker;
}

vec::VectorBatch* SpillMerger::CurrentBatch()
{
    currentStream = mergeStreams ? mergeStreams->Next() : nullptr;
    return currentStream ? currentStream->GetCurrentBatch() : nullptr;
}

vec::VectorBatch* SpillMerger::CurrentBatchWithEqual(bool& isEqual)
{
    isEqual = false;
    currentStream = mergeStreams ? mergeStreams->NextWithEqual(isEqual) : nullptr;
    return currentStream ? currentStream->GetCurrentBatch() : nullptr;
}
} // namespace op
} // namespace omniruntime
