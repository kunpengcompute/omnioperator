#include "OrcReader.h"
#include "OmniColReader.hh"
#include "reader/filesystem/hdfs_file.h"
#include "util/debug.h"
#include <algorithm>
#include <iomanip>
#include <sstream>


namespace {

std::string ProtoHex(const std::string& value, size_t maxBytes = 512) {
    const size_t n = std::min(value.size(), maxBytes);
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    for (size_t i = 0; i < n; ++i) {
        out << std::setw(2) << static_cast<unsigned int>(static_cast<unsigned char>(value[i]));
    }
    if (value.size() > maxBytes) {
        out << "...";
    }
    return out.str();
}

}

namespace omniruntime::reader {

void OrcReader::LogDiagnostics(const std::string& path)
{
    if (!fs::ShouldLogHdfsFileRead(path)) {
        return;
    }

    const auto footerBytes = footer->SerializeAsString();
    const auto postscriptBytes = contents_->postscript ? contents_->postscript->SerializeAsString() : "";
    LogWarn(
        "GLUTEN_ORC_READ_DIAG event=NATIVE_ORC_POSTSCRIPT "
        "reader_impl=current-omnioperator reader_side=native path=%s length=%llu "
        "footer_length=%llu compression=%d compression_block_size=%llu version_count=%d "
        "raw_hex=%s",
        path.c_str(), static_cast<unsigned long long>(postscriptBytes.size()),
        static_cast<unsigned long long>(contents_->postscript ? contents_->postscript->footerlength() : 0),
        contents_->postscript ? static_cast<int>(contents_->postscript->compression()) : -1,
        static_cast<unsigned long long>(contents_->postscript ? contents_->postscript->compressionblocksize() : 0),
        contents_->postscript ? contents_->postscript->version_size() : 0,
        ProtoHex(postscriptBytes).c_str());
    LogWarn(
        "GLUTEN_ORC_READ_DIAG event=NATIVE_ORC_FOOTER_PROTO "
        "reader_impl=current-omnioperator reader_side=native path=%s length=%llu raw_hex=%s",
        path.c_str(), static_cast<unsigned long long>(footerBytes.size()), ProtoHex(footerBytes).c_str());

    LogWarn(
        "GLUTEN_ORC_READ_DIAG event=NATIVE_ORC_FILE_FOOTER "
        "reader_impl=current-omnioperator reader_side=native path=%s rows=%llu "
        "content_length=%llu stripe_count=%d type_count=%d",
        path.c_str(),
        static_cast<unsigned long long>(footer->numberofrows()),
        static_cast<unsigned long long>(footer->contentlength()),
        footer->stripes_size(),
        footer->types_size());
    LogWarn(
        "GLUTEN_ORC_READ_DIAG event=NATIVE_ORC_SCHEMA "
        "reader_impl=current-omnioperator reader_side=native path=%s schema=%s",
        path.c_str(),
        getType().toString().c_str());
    for (int typeId = 0; typeId < footer->types_size(); ++typeId) {
        LogWarn(
            "GLUTEN_ORC_READ_DIAG event=NATIVE_ORC_TYPE "
            "reader_impl=current-omnioperator reader_side=native path=%s type_id=%d details=%s",
            path.c_str(), typeId, footer->types(typeId).ShortDebugString().c_str());
    }

    for (int stripeId = 0; stripeId < footer->stripes_size(); ++stripeId) {
        const auto& stripe = footer->stripes(stripeId);
        LogWarn(
            "GLUTEN_ORC_READ_DIAG event=NATIVE_ORC_STRIPE "
            "reader_impl=current-omnioperator reader_side=native path=%s stripe_id=%d "
            "offset=%llu index_length=%llu data_length=%llu footer_length=%llu rows=%llu",
            path.c_str(),
            stripeId,
            static_cast<unsigned long long>(stripe.offset()),
            static_cast<unsigned long long>(stripe.indexlength()),
            static_cast<unsigned long long>(stripe.datalength()),
            static_cast<unsigned long long>(stripe.footerlength()),
            static_cast<unsigned long long>(stripe.numberofrows()));

        try {
            const auto stripeFooter = getStripeFooter(stripe, *contents_.get());
            LogWarn(
                "GLUTEN_ORC_READ_DIAG event=NATIVE_ORC_STRIPE_FOOTER "
                "reader_impl=current-omnioperator reader_side=native path=%s stripe_id=%d "
                "stream_count=%d encoding_count=%d raw_hex=%s",
                path.c_str(), stripeId, stripeFooter.streams_size(), stripeFooter.columns_size(),
                ProtoHex(stripeFooter.SerializeAsString()).c_str());
            uint64_t streamOffset = stripe.offset();
            const uint64_t indexEnd = stripe.offset() + stripe.indexlength();
            const uint64_t dataEnd = indexEnd + stripe.datalength();
            for (int streamId = 0; streamId < stripeFooter.streams_size(); ++streamId) {
                const auto& stream = stripeFooter.streams(streamId);
                const char* region = streamOffset < indexEnd ? "index" :
                    (streamOffset < dataEnd ? "data" : "unexpected");
                LogWarn(
                    "GLUTEN_ORC_READ_DIAG event=NATIVE_ORC_STREAM "
                    "reader_impl=current-omnioperator reader_side=native path=%s stripe_id=%d "
                    "stream_id=%d kind=%d column=%d offset=%llu length=%llu region=%s "
                    "compression_block_size=%llu",
                    path.c_str(), stripeId, streamId, static_cast<int>(stream.kind()),
                    stream.has_column() ? stream.column() : -1,
                    static_cast<unsigned long long>(streamOffset),
                    static_cast<unsigned long long>(stream.length()), region,
                    static_cast<unsigned long long>(contents_->postscript->compressionblocksize()));
                streamOffset += stream.length();
            }
            for (int columnId = 0; columnId < stripeFooter.columns_size(); ++columnId) {
                const auto& encoding = stripeFooter.columns(columnId);
                LogWarn(
                    "GLUTEN_ORC_READ_DIAG event=NATIVE_ORC_COLUMN_ENCODING "
                    "reader_impl=current-omnioperator reader_side=native path=%s stripe_id=%d "
                    "column_id=%d kind=%d dictionary_size=%llu",
                    path.c_str(), stripeId, columnId, static_cast<int>(encoding.kind()),
                    static_cast<unsigned long long>(encoding.has_dictionarysize() ? encoding.dictionarysize() : 0));
            }
        } catch (const std::exception& e) {
            LogWarn("GLUTEN_ORC_READ_DIAG event=NATIVE_ORC_STRIPE_FOOTER_FAILED "
                    "reader_impl=current-omnioperator reader_side=native path=%s stripe_id=%d error=%s",
                    path.c_str(), stripeId, e.what());
        }
    }
}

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

uint64_t FilterData(uint8_t *bitMark, std::vector<BaseVector*> *recordBatch, int32_t vectorSize,
    const std::set<int32_t>& isNullSet, const std::set<int32_t>& isNotNullSet)
{
    std::vector<BaseVector*> resultBatch;
    if (common::GetFlatBaseVectorsFromBitMark(*recordBatch, resultBatch, bitMark, vectorSize, isNullSet, isNotNullSet)) {
        ClearRecordBatch(*recordBatch);
        *recordBatch = std::move(resultBatch);
        return (*recordBatch)[0]->GetSize();
    }
    // 失败返回原始的
    ClearRecordBatch(resultBatch);
    return vectorSize;
}

bool ReadAndFilterData(OrcRowReader& rowReaderPtr,
std::vector<BaseVector*> *recordBatch, uint64_t &batchRowSize, int *omniTypeId, uint64_t batchLen)
{
    batchRowSize = rowReaderPtr.NextDirect(recordBatch, omniTypeId, batchLen);
    std::shared_ptr<common::PredicateCondition>& predicateCondition = rowReaderPtr.GetPredicatePtr();
    if (batchRowSize == 0 || predicateCondition == nullptr) {
        return false;
    }
    predicateCondition->ClearSurvivingPositions();
    try {
        auto predicateResult = predicateCondition->compute(*recordBatch);
        // WHERE keeps TRUE only; FALSE and UNKNOWN are both rejected.
        uint8_t *bitMark = predicateResult.trueBits;
        int32_t vectorSize = (*recordBatch)[0]->GetSize();
        if (omniruntime::BitUtil::CountBits(reinterpret_cast<const uint64_t *>(bitMark), 0, vectorSize) == 0) {
            ClearRecordBatch(*recordBatch);
            return true;
        }
        // Capture file-absolute positions of surviving rows before FilterData compacts
        // the batch, so the connector can build a correct row_index vector afterwards.
        uint64_t batchStart = rowReaderPtr.LastReadRowPosition();
        std::vector<int64_t> positions;
        positions.reserve(vectorSize);
        for (int32_t i = 0; i < vectorSize; ++i) {
            if (omniruntime::BitUtil::IsBitSet(reinterpret_cast<const uint64_t *>(bitMark), i)) {
                positions.push_back(static_cast<int64_t>(batchStart) + i);
            }
        }
        batchRowSize = FilterData(bitMark, recordBatch, vectorSize, predicateCondition->getIsAllNullColumns(),
            predicateCondition->getIsAllNotNullColumns());
        predicateCondition->SetSurvivingPositions(std::move(positions));
    } catch (const std::exception &e) {
        ClearRecordBatch(*recordBatch);
        LogError("filterData fail: %s", e.what());
    }
    return false;
}

}

OrcRowReader::OrcRowReader(std::shared_ptr<FileContents> contents, const std::shared_ptr<ReaderOptions>& options,
    const std::unordered_map<std::string, std::string> &columnNames,
    const std::vector<std::string> &predicateColumns)
: ::orc::RowReaderImpl(contents, options->GetOrcRowReaderOptions())
{
    contents_ = contents;
    options_ = options;
    const auto &selected = getSelectedType();
    std::vector<std::string> batchColumnNames;
    for (uint64_t column = 0; column < selected.getSubtypeCount(); ++column) {
        batchColumnNames.push_back(selected.getFieldName(column));
    }
    options->ParsePredicate(batchColumnNames, predicateColumns);
    julianDaysPtr = std::make_unique<common::JulianGregorianRebaseDays>();
    julianPtr = options->GetJulianPtr();
    predicatePtr = options->GetPredicatePtr();
    rowType_ = options->GetRowType();
    fileRowType_ = options->GetFileRowType();
    if (fileRowType_ != nullptr && fileRowType_->size() > 0) {
        outputColumnIndices_.assign(fileRowType_->size(), -1);
        std::unordered_map<std::string, int32_t> queryColumns;
        for (int32_t column = 0; column < fileRowType_->size(); ++column) {
            const auto &name = fileRowType_->nameOf(column);
            const auto mapped = columnNames.find(name);
            queryColumns.emplace(mapped == columnNames.end() ? name : mapped->second, column);
        }
        for (uint64_t fileColumn = 0; fileColumn < selected.getSubtypeCount(); ++fileColumn) {
            const auto queryColumn = queryColumns.find(selected.getFieldName(fileColumn));
            if (queryColumn != queryColumns.end()) {
                outputColumnIndices_[queryColumn->second] = static_cast<int32_t>(fileColumn);
                fileTypeIds_.push_back(fileRowType_->childAt(queryColumn->second)->GetId());
            } else {
                fileTypeIds_.push_back(getDefaultOmniType(selected.getSubtype(fileColumn)));
            }
        }
        needsColumnProjection_ = fileTypeIds_.size() != outputColumnIndices_.size();
        for (size_t column = 0; column < outputColumnIndices_.size(); ++column) {
            needsColumnProjection_ |= outputColumnIndices_[column] != static_cast<int32_t>(column);
        }
    }
    const auto& path = contents_->stream->getName();
    if (::fs::ShouldLogHdfsFileRead(path)) {
        std::string diagMsg = "GLUTEN_ORC_READ_DIAG event=NATIVE_ORC_SELECTED_SCHEMA "
            "reader_impl=current-omnioperator reader_side=native path=" + path +
            " schema=" + getSelectedType().toString();
        LogWarn("%s", diagMsg.c_str());
    }
}

void OrcRowReader::ProjectColumns(std::vector<BaseVector *> &columns, uint64_t rowCount)
{
    projectedColumns_.resize(outputColumnIndices_.size());
    for (size_t column = 0; column < outputColumnIndices_.size(); ++column) {
        const auto fileColumn = outputColumnIndices_[column];
        if (fileColumn >= 0) {
            projectedColumns_[column] = columns[fileColumn];
            columns[fileColumn] = nullptr;
        } else {
            auto *missing = vec::VectorHelper::CreateComplexVector(fileRowType_->childAt(column).get(), rowCount);
            missing->SetNulls(0, true, rowCount);
            projectedColumns_[column] = missing;
        }
    }
    ClearRecordBatch(columns);
    columns.swap(projectedColumns_);
}


void OrcRowReader::StartNextStripe()
{
    reader.reset(); // ColumnReaders use lots of memory; free old memory first
    rowIndexes.clear();
    bloomFilterIndex.clear();

    do {
        currentStripeInfo = footer->stripes(static_cast<int>(currentStripe));
        uint64_t fileLength = contents_->stream->getLength();
        if (currentStripeInfo.offset() + currentStripeInfo.indexlength() +
            currentStripeInfo.datalength() + currentStripeInfo.footerlength() >= fileLength) {
            std::stringstream msg;
            msg << "Malformed StripeInformation at stripe index " << currentStripe << ": fileLength="
                << fileLength << ", StripeInfo=(offset=" << currentStripeInfo.offset() << ", indexLength="
                << currentStripeInfo.indexlength() << ", dataLength=" << currentStripeInfo.datalength()
                << ", footerLength=" << currentStripeInfo.footerlength() << ")";
            throw ::orc::ParseError(msg.str());
        }
        currentStripeFooter = getStripeFooter(currentStripeInfo, *contents_.get());
        rowsInCurrentStripe = currentStripeInfo.numberofrows();

        if (sargsApplier) {
            // read row group statistics and bloom filters of current stripe
            loadStripeIndex();
            if (fs::ShouldLogHdfsFileRead(contents_->stream->getName())) {
                LogWarn(
                    "GLUTEN_ORC_READ_DIAG event=NATIVE_ORC_ROW_INDEX "
                    "reader_impl=current-omnioperator reader_side=native path=%s stripe_id=%llu "
                    "row_index_entries=%llu bloom_filter_entries=%llu row_index_stride=%llu",
                    contents_->stream->getName().c_str(),
                    static_cast<unsigned long long>(currentStripe),
                    static_cast<unsigned long long>(rowIndexes.size()),
                    static_cast<unsigned long long>(bloomFilterIndex.size()),
                    static_cast<unsigned long long>(footer->rowindexstride()));
            }
            // select row groups to read in the current stripe
            sargsApplier->pickRowGroups(rowsInCurrentStripe, rowIndexes, bloomFilterIndex);
            if (sargsApplier->hasSelectedFrom(currentRowInStripe)) {
                // current stripe has at least one row group matching the predicate
                break;
            } else {
                // advance to next stripe when current stripe has no matching rows
                currentStripe += 1;
                currentRowInStripe = 0;
            }
        }
    } while (sargsApplier && currentStripe < lastStripe);

    if (currentStripe < lastStripe) {
        // get writer timezone info from stripe footer to help understand timestamp values.
        const ::orc::Timezone &writerTimezone =
            currentStripeFooter.has_writertimezone() ?
            ::orc::getTimezoneByName(currentStripeFooter.writertimezone()) :
            localTimezone;
        ::orc::StripeStreamsImpl stripeStreams(*this, currentStripe, currentStripeInfo,
                                               currentStripeFooter, currentStripeInfo.offset(),
                                               *contents_->stream, writerTimezone,
                                               readerTimezone);
        reader = omniruntime::reader::omniBuildReader(getSelectedType(), stripeStreams,
            (julianPtr == nullptr) ? nullptr : julianPtr.get(),
            options_->GetTimezoneRawOffsetMicros());

        if (sargsApplier) {
            // move to the 1st selected row group when PPD is enabled.
            currentRowInStripe = advanceToNextRowGroup(currentRowInStripe, rowsInCurrentStripe,
                                                       footer->rowindexstride(), sargsApplier->getRowGroups());
            previousRow = firstRowOfStripe[currentStripe] + currentRowInStripe - 1;
            if (currentRowInStripe > 0) {
                seekToRowGroup(static_cast<uint32_t>(currentRowInStripe / footer->rowindexstride()));
            }
        }
    }
}

uint64_t OrcRowReader::NextDirect(std::vector<BaseVector *> *batch, int *omniTypeID, uint64_t batchLen)
{
    if (currentStripe >= lastStripe) {
        if (lastStripe > 0) {
            previousRow = firstRowOfStripe[lastStripe - 1] +
                          footer->stripes(static_cast<int>(lastStripe - 1)).numberofrows();
        } else {
            previousRow = 0;
        }
        return false;
    }
    if (currentRowInStripe == 0) {
        StartNextStripe();
    }

    uint64_t rowsToRead = std::min(batchLen, rowsInCurrentStripe - currentRowInStripe);
    if (sargsApplier) {
        rowsToRead = computeBatchSize(rowsToRead, currentRowInStripe, rowsInCurrentStripe,
                                      footer->rowindexstride(), sargsApplier->getRowGroups());
    }
    if (rowsToRead == 0) {
        previousRow = lastStripe <= 0 ? footer->numberofrows() :
                      firstRowOfStripe[lastStripe - 1] +
                      footer->stripes(static_cast<int>(lastStripe - 1)).numberofrows();
        return rowsToRead;
    }
    if (enableEncodedBlock) {
        throw omniruntime::exception::OmniException("EXPRESSION_NOT_SUPPORT", "enableEncodedBlock is not finished!!!");
    } else {
        const ::orc::Type &baseTp = this->getSelectedType();
        auto *decodeTypes = fileTypeIds_.empty() ? omniTypeID : fileTypeIds_.data();
        reader->next(reinterpret_cast<void *&>(batch), rowsToRead, nullptr, baseTp, decodeTypes);
    }
    previousRow = firstRowOfStripe[currentStripe] + currentRowInStripe;
    currentRowInStripe += rowsToRead;
    if (sargsApplier) {
        uint64_t nextRowToRead = advanceToNextRowGroup(currentRowInStripe, rowsInCurrentStripe,
                                                       footer->rowindexstride(), sargsApplier->getRowGroups());
        if (currentRowInStripe != nextRowToRead) {
            // it is guaranteed to be at start of a row group
            currentRowInStripe = nextRowToRead;
            if (currentRowInStripe < rowsInCurrentStripe) {
                seekToRowGroup(static_cast<uint32_t>(currentRowInStripe / footer->rowindexstride()));
            }
        }
    }
    if (currentRowInStripe >= rowsInCurrentStripe) {
        currentStripe += 1;
        currentRowInStripe = 0;
    }
    return rowsToRead;
}

uint64_t OrcRowReader::Next(std::vector<BaseVector *> **batch, int *omniTypeID, uint64_t batchLen)
{
    auto recordBatch = new std::vector<BaseVector *>();
    uint64_t batchRowSize = 0;
    bool needReadAgain = ReadAndFilterData(*this, recordBatch, batchRowSize, omniTypeID, batchLen);
    while (needReadAgain) {
        needReadAgain = ReadAndFilterData(*this, recordBatch, batchRowSize, omniTypeID, batchLen);
    }
    *batch = recordBatch;
    if (batchRowSize <= 0) {
        return batchRowSize;
    }

    // Vector predicates consume file-order columns. Project only after filtering,
    // before date rebasing and the connector consume query-order columns.
    if (needsColumnProjection_) {
        ProjectColumns(*recordBatch, batchRowSize);
    }

    for (int i = 0; i < fileRowType_->size(); ++i) {
        if (fileRowType_->childAt(i)->GetId() == type::DataTypeId::OMNI_DATE32) {
            auto vector = recordBatch->at(i);
            for (int j = 0; j < batchRowSize; ++j) {
                auto intVector = reinterpret_cast<Vector<int32_t> *>(vector);
                auto srcVal = intVector->GetValue(j);
                auto finalVal = (GetJulianDaysPtr()->RebaseJulianToGregorianDays(srcVal));
                intVector->SetValue(j, finalVal);
            }
        }
    }
    return batchRowSize;
}
}
