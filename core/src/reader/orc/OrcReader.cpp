#include "OrcReader.h"
#include "OmniColReader.hh"
#include "OrcFileOverride.hh"
#include "OrcRowGroupRange.h"
#include "orc/Compression.hh"

#include <algorithm>

namespace omniruntime::reader {

namespace
{

class PrefetchedOrcStream : public ::orc::SeekableInputStream {
public:
    PrefetchedOrcStream(PrefetchableInputStream &input, IoRegion region, ::orc::MemoryPool &pool)
        : input_(input), region_(region), buffer_(pool) {}

    bool Next(const void **data, int *size) override
    {
        if (backedUp_ != 0) {
            *size = backedUp_;
            *data = buffer_.data() + buffer_.size() - backedUp_;
            backedUp_ = 0;
        } else {
            const auto offset = region_.offset + position_;
            const auto limit = std::min(region_.length - position_, input_.getNaturalReadSize());
            const auto length = input_.readSize(offset, limit);
            *size = static_cast<int>(length);
            if (length == 0) {
                return false;
            }
            buffer_.resize(length);
            input_.read(buffer_.data(), length, offset);
            *data = buffer_.data();
        }
        position_ += *size;
        return true;
    }

    void BackUp(int count) override
    {
        backedUp_ = count;
        position_ -= count;
    }

    bool Skip(int count) override
    {
        const auto remaining = region_.length - position_;
        const auto length = static_cast<uint64_t>(count);
        position_ += std::min(length, remaining);
        backedUp_ = 0;
        return length <= remaining;
    }

    int64_t ByteCount() const override { return static_cast<int64_t>(position_); }

    void seek(::orc::PositionProvider &positions) override
    {
        const auto position = positions.next();
        if (position > region_.length) {
            throw ::orc::ParseError("Seek past the end of ORC stream in " + input_.getName());
        }
        position_ = position;
        backedUp_ = 0;
    }

    std::string getName() const override { return input_.getName(); }

private:
    PrefetchableInputStream &input_;
    IoRegion region_;
    ::orc::DataBuffer<char> buffer_;
    uint64_t position_{0};
    int backedUp_{0};
};

class PrefetchedStripeStreams : public ::orc::StripeStreamsImpl {
public:
    PrefetchedStripeStreams(const ::orc::RowReaderImpl &reader, uint64_t stripe,
                            const ::orc::proto::StripeInformation &info, const ::orc::proto::StripeFooter &footer,
                            ::orc::InputStream &input, const ::orc::Timezone &writerTimezone,
                            const ::orc::Timezone &readerTimezone, PrefetchableInputStream *prefetch)
        : StripeStreamsImpl(reader, stripe, info, footer, info.offset(), input, writerTimezone, readerTimezone),
          reader_(reader), info_(info), footer_(footer), prefetch_(prefetch) {}

    std::unique_ptr<::orc::SeekableInputStream> getStream(
        uint64_t column, ::orc::proto::Stream_Kind kind, bool shouldStream) const override
    {
        if (!shouldStream || prefetch_ == nullptr) {
            return StripeStreamsImpl::getStream(column, kind, shouldStream);
        }

        uint64_t offset = info_.offset();
        for (const auto &stream : footer_.streams()) {
            if (stream.has_kind() && stream.column() == column && stream.kind() == kind) {
                const auto dataEnd = info_.offset() + info_.indexlength() + info_.datalength();
                if (offset + stream.length() > dataEnd) {
                    throw ::orc::ParseError("ORC stream extends past the end of stripe data in " + prefetch_->getName());
                }
                auto &pool = getMemoryPool();
                auto fileStream = std::make_unique<PrefetchedOrcStream>(*prefetch_, IoRegion{offset, stream.length()}, pool);
                return ::orc::createDecompressor(reader_.getCompression(), std::move(fileStream),
                                                 reader_.getCompressionSize(), pool);
            }
            offset += stream.length();
        }
        return nullptr;
    }

private:
    const ::orc::RowReaderImpl &reader_;
    const ::orc::proto::StripeInformation &info_;
    const ::orc::proto::StripeFooter &footer_;
    PrefetchableInputStream *prefetch_;
};

// Row-index positions follow the decoder's seek order: PRESENT, DATA, then LENGTH/SECONDARY.
int StreamPosition(::orc::proto::Stream_Kind kind, ::orc::proto::Type_Kind type, bool hasPresent, bool compressed)
{
    if (kind == ::orc::proto::Stream_Kind_PRESENT) {
        return 0;
    }
    const int bytePositions = 1 + compressed;
    const int firstDataPosition = hasPresent ? bytePositions + 2 : 0;
    if (kind == ::orc::proto::Stream_Kind_SECONDARY) {
        const bool timestamp = type == ::orc::proto::Type_Kind_TIMESTAMP ||
                               type == ::orc::proto::Type_Kind_TIMESTAMP_INSTANT;
        return firstDataPosition + bytePositions + timestamp;
    }
    if (kind == ::orc::proto::Stream_Kind_LENGTH &&
        (type == ::orc::proto::Type_Kind_STRING || type == ::orc::proto::Type_Kind_CHAR ||
         type == ::orc::proto::Type_Kind_VARCHAR || type == ::orc::proto::Type_Kind_BINARY)) {
        return firstDataPosition + bytePositions;
    }
    return firstDataPosition;
}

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

OrcRowReader::OrcRowReader(std::shared_ptr<FileContents> contents, const std::shared_ptr<ReaderOptions>& options)
: ::orc::RowReaderImpl(contents, options->GetOrcRowReaderOptions())
{
    contents_ = contents;
    options_ = options;
    julianDaysPtr = std::make_unique<common::JulianGregorianRebaseDays>();
    julianPtr = options->GetJulianPtr();
    predicatePtr = options->GetPredicatePtr();
    rowType_ = options->GetRowType();
    fileRowType_ = options->GetFileRowType();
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
        auto *prefetch = dynamic_cast<PrefetchableInputStream *>(contents_->stream.get());
        const bool filterRowGroups = prefetch != nullptr && options_->GetCoalesceMaxBytes() > 0 &&
            PrefetchSelectedStreams(*prefetch);

        // get writer timezone info from stripe footer to help understand timestamp values.
        const ::orc::Timezone &writerTimezone =
            currentStripeFooter.has_writertimezone() ?
            ::orc::getTimezoneByName(currentStripeFooter.writertimezone()) :
            localTimezone;
        PrefetchedStripeStreams stripeStreams(*this, currentStripe, currentStripeInfo, currentStripeFooter,
                                              *contents_->stream, writerTimezone, readerTimezone,
                                              filterRowGroups ? prefetch : nullptr);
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

bool OrcRowReader::PrefetchSelectedStreams(PrefetchableInputStream &input)
{
    const auto &selected = getSelectedColumns();
    std::vector<RowGroupRun> groupRuns;
    std::vector<bool> hasPresent;
    const bool compressed = getCompression() != ::orc::CompressionKind_NONE;
    const auto lookahead = rowGroupEndPadding(compressed, getCompressionSize());
    const auto stride = footer->rowindexstride();
    bool filterRowGroups = false;
    if (stride != 0 && lookahead != 0 && sargsApplier &&
        computeBatchSize(rowsInCurrentStripe, currentRowInStripe, rowsInCurrentStripe, stride,
                         sargsApplier->getRowGroups()) != rowsInCurrentStripe) {
        filterRowGroups = true;
        const auto &groups = sargsApplier->getRowGroups();
        uint64_t endRow = currentRowInStripe;
        for (auto firstRow = advanceToNextRowGroup(endRow, rowsInCurrentStripe, stride, groups);
             firstRow < rowsInCurrentStripe;
             firstRow = advanceToNextRowGroup(endRow, rowsInCurrentStripe, stride, groups)) {
            endRow = firstRow + computeBatchSize(rowsInCurrentStripe, firstRow, rowsInCurrentStripe, stride, groups);
            groupRuns.push_back({static_cast<int>(firstRow / stride),
                                   endRow < rowsInCurrentStripe ? static_cast<int>(endRow / stride)
                                                                : static_cast<int>(groups.size())});
        }
        hasPresent.resize(selected.size());
        for (const auto &stream : currentStripeFooter.streams()) {
            if (stream.kind() == ::orc::proto::Stream_Kind_PRESENT) {
                hasPresent[stream.column()] = true;
            }
        }
    }

    std::vector<IoRegion> regions;
    uint64_t offset = currentStripeInfo.offset();
    const auto dataStart = offset + currentStripeInfo.indexlength();
    for (const auto &stream : currentStripeFooter.streams()) {
        const auto start = offset;
        const auto length = stream.length();
        const auto column = stream.column();
        offset += length;
        if (start < dataStart || column >= selected.size() || !selected[column]) {
            continue;
        }

        const auto kind = stream.kind();
        const auto encoding = currentStripeFooter.columns(static_cast<int>(column)).kind();
        const bool dictionary = kind == ::orc::proto::Stream_Kind_DICTIONARY_DATA ||
            (kind == ::orc::proto::Stream_Kind_LENGTH &&
             (encoding == ::orc::proto::ColumnEncoding_Kind_DICTIONARY ||
              encoding == ::orc::proto::ColumnEncoding_Kind_DICTIONARY_V2));
        if (!filterRowGroups || dictionary) {
            regions.push_back({start, length});
            continue;
        }

        const auto index = rowIndexes.find(column);
        if (index == rowIndexes.end()) {
            continue;
        }
        const auto position = StreamPosition(kind, footer->types(static_cast<int>(column)).kind(),
                                             hasPresent[column], compressed);
        const auto &rowIndex = index->second;
        appendRowGroupRegions(regions, {start, length}, groupRuns, rowIndex.entry_size(), lookahead,
                              [&](int group) -> uint64_t { return rowIndex.entry(group).positions(position); });
    }

    const auto maxDistance = std::max<int64_t>(0, options_->GetCoalesceMaxDistance());
    input.prefetchRegions(coalesceRegions(std::move(regions), maxDistance, options_->GetCoalesceMaxBytes()));
    return filterRowGroups;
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
        reader->next(reinterpret_cast<void *&>(batch), rowsToRead, nullptr, baseTp, omniTypeID);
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
