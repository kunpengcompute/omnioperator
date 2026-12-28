/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2023-2024. All rights reserved.
 * Description: spiller implementation
 */
#include "spiller.h"
#include <dirent.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <new>
#include <string>
#include <system_error>
#include "memory/global_mem_tracker.h"
#include "memory/pool_listener.h"
#include "operator/util/operator_util.h"
#include "util/compiler_util.h"
#include "vector/array_vector.h"
#include "vector/map_vector.h"
#include "vector/row_vector.h"
#include "vector/unsafe_vector.h"
#include "vector/vector_helper.h"

namespace omniruntime {
namespace op {
using namespace omniruntime::vec;
using VarcharVector = Vector<LargeStringContainer<std::string_view>>;
namespace {
// StringView (unlike VARCHAR's LargeStringContainer) has no shared running-offset buffer -- each
// row is an independent 16-byte struct, and non-inline payload bytes live in a per-vector arena
// that isn't necessarily populated in row order (inline values never touch it at all). So the
// [nulls][offsets:int32_t[rowCount+1]][values] on-disk format used for VARCHAR below must be
// built by iterating rows individually for StringView, instead of reading an existing offset
// array.
ALWAYS_INLINE StringView ReadStringViewAt(BaseVector* vector, int32_t row)
{
    switch (vector->GetEncoding()) {
        case OMNI_ENCODING_CONST:
            return static_cast<ConstVector<StringView>*>(vector)->GetConstValueRef();
        case OMNI_DICTIONARY:
            return static_cast<Vector<DictionaryContainer<StringView>>*>(vector)->GetValue(row);
        default:
            return static_cast<Vector<StringView>*>(vector)->GetValueRef(row);
    }
}

// A constant vector's nulls buffer holds a single bit, so it must be probed at index 0; IsNull()
// range-checks nothing and would read past the allocation for any later row.
ALWAYS_INLINE bool StringViewIsNullAt(BaseVector* vector, int32_t row)
{
    return vector->IsNull(vector->GetEncoding() == OMNI_ENCODING_CONST ? 0 : row);
}

std::vector<int32_t> ComputeStringViewOffsets(BaseVector* vector, int32_t rowCount)
{
    std::vector<int32_t> offsets(static_cast<size_t>(rowCount) + 1, 0);
    for (int32_t i = 0; i < rowCount; i++) {
        offsets[i + 1] =
            offsets[i] + (StringViewIsNullAt(vector, i) ? 0 : static_cast<int32_t>(ReadStringViewAt(vector, i).size()));
    }
    return offsets;
}

void WriteStringViewValues(BaseVector* vector, int32_t rowCount, const std::vector<int32_t>& offsets, char* dest)
{
    for (int32_t i = 0; i < rowCount; i++) {
        if (StringViewIsNullAt(vector, i)) {
            continue;
        }
        const StringView value = ReadStringViewAt(vector, i);
        memcpy(dest + offsets[i], value.data(), value.size());
    }
}

bool WriteAll(int fd, const void* buf, size_t length, SpillIoVolume* io)
{
    auto* src = static_cast<const uint8_t*>(buf);
    while (length > 0) {
        ssize_t written;
        {
            SpillIoTimer timer(io ? &io->nanos : nullptr);
            written = ::write(fd, src, length);
        }
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            return false;
        }
        if (io) {
            io->Record(static_cast<size_t>(written));
        }
        src += written;
        length -= static_cast<size_t>(written);
    }
    return true;
}

// Compression must write through the descriptor returned by mkstemp. SpillWriter owns
// that descriptor and checks its final close before publishing the run.
class SpillOutputStream final : public omniSpark::OutputStream {
public:
    SpillOutputStream(int fd, const std::string& path, SpillIoVolume* io) : fd(fd), path(path), io(io) {}
    uint64_t getLength() const override
    {
        return bytes;
    }
    uint64_t getNaturalWriteSize() const override
    {
        return 128 * 1024;
    }
    const std::string& getName() const override
    {
        return path;
    }
    void close() override {}
    void write(const void* buf, size_t length) override
    {
        if (!WriteAll(fd, buf, length, io)) {
            throw std::system_error(errno, std::generic_category(), "Compressed spill write failed: " + path);
        }
        bytes += length;
    }

private:
    int fd;
    const std::string& path;
    SpillIoVolume* io;
    uint64_t bytes = 0;
};

BaseVector* MaybeDecodeToFlat(BaseVector* vector, std::unique_ptr<BaseVector>& decodedOwner)
{
    if (vector == nullptr) {
        return nullptr;
    }
    const auto encoding = vector->GetEncoding();
    if (encoding == OMNI_DICTIONARY) {
        decodedOwner.reset(VectorHelper::DecodeDictionaryVector(vector, nullptr));
        return decodedOwner.get();
    }
    if (encoding == OMNI_ENCODING_CONST) {
        decodedOwner.reset(VectorHelper::DecodeConstVector(vector, nullptr));
        return decodedOwner.get();
    }
    return vector;
}

void RemoveRun(const SpillFileInfo& run) noexcept
{
    if (!run.filePath.empty()) {
        (void)std::remove(run.filePath.c_str());
    }
}

std::unique_ptr<VectorBatch> MakeScratchBatch(const DataTypes& types, int32_t rows)
{
    auto batch = std::make_unique<VectorBatch>(rows);
    batch->ResizeVectorCount(types.GetSize());
    for (int32_t i = 0; i < types.GetSize(); ++i) {
        batch->SetVector(i, VectorHelper::CreateComplexVector(nullptr, types.GetType(i).get(), rows));
    }
    return batch;
}
} // namespace

// Only original batches consume quota. Roll back exactly the reservations
// made by this run if writing, closing or publishing its metadata fails.
struct SpillWriter::PendingRun {
    SpillWriter& writer;
    SpillTracker& tracker;
    uint64_t reserved = 0;
    bool committed = false;

    bool Reserve(uint64_t bytes)
    {
        if (tracker.CheckIfExceedAndReserve(bytes))
            return false;
        reserved += bytes;
        return true;
    }

    ~PendingRun() noexcept
    {
        if (!committed) {
            writer.AbortAndRemoveFileNoexcept();
            if (reserved)
                tracker.Release(reserved);
        }
    }
};

Spiller::~Spiller()
{
    RemoveSpillFiles();
}

void Spiller::RemoveSpillFiles() noexcept
{
    for (const auto& run : runs) {
        RemoveRun(run);
    }
    runs.clear();
    spillVecBatch.reset();
}

SpillMerger* Spiller::CreateSpillMerger(const std::vector<SpillFileInfo>& spillFiles, bool compressEnabled,
                                        bool compareWithHashVal, mem::OmniTaskMemoryPool* pool, ErrorCode* errorOut,
                                        bool deleteFilesOnClose)
{
    auto* merger = SpillMerger::Create(dataTypes, sortCols, sortOrders, spillTracker.get(), spillFiles, compressEnabled,
                                       pool, compareWithHashVal, tag, errorOut, deleteFilesOnClose);
    if (merger) {
        spillTracker.release();
        if (deleteFilesOnClose) {
            // Readers own the files now, even if Spiller is destroyed immediately.
            runs.clear();
        }
    }
    return merger;
}

ErrorCode Spiller::Spill(AggregationSort* sort, Operator* op, bool compareWithHashVal)
{
    compactCompareWithHashVal_ |= compareWithHashVal;
    const bool boundKeys = compareWithHashVal && op && op->ubBorrowEnabled() && !isSpillCompressEnabled;
    return SpillRun(
        sort->GetRowCount(), op,
        [&](VectorBatch* batch, uint64_t offset) { sort->SetSpillVectorBatch(batch, offset, compareWithHashVal); },
        boundKeys ? sort : nullptr);
}

ErrorCode Spiller::Spill(PagesIndex* pagesIndex, bool canInplaceSort, bool canRadixSort, Operator* op)
{
    return SpillRun(pagesIndex->GetRowCount(), op, [&](VectorBatch* batch, uint64_t offset) {
        pagesIndex->SetSpillVecBatch(batch, outputCols, offset, canInplaceSort, canRadixSort);
    });
}

template <typename FillBatch>
ErrorCode Spiller::SpillRun(uint64_t totalRowCount, Operator* op, FillBatch fillBatch, const AggregationSort* keys)
{
    if (totalRowCount == 0) {
        return ErrorCode::SUCCESS;
    }
    if (!spillTracker) {
        return ErrorCode::WRITE_FAILED;
    }
    SpillWriter writer(dataTypes, dirPaths.front(), writeBufferSize, isSpillCompressEnabled, tag);
    SpillWriter::PendingRun pending{writer, *spillTracker};
    // Reclaim can run with no task headroom. Reuse one unpooled batch within the
    // run and drop it on every exit, including exceptions from materialization.
    struct ReleaseBatch {
        std::unique_ptr<VectorBatch>& batch;
        ~ReleaseBatch()
        {
            batch.reset();
        }
    } release{spillVecBatch};

    int64_t cpuNanos = 0;
    for (uint64_t offset = 0; offset < totalRowCount;) {
        auto rows = static_cast<int32_t>(std::min<uint64_t>(maxRowCountPerBatch, totalRowCount - offset));
        if (keys)
            rows = keys->RowsWithinKeyBytes(offset, rows, OperatorUtil::MAX_VEC_BATCH_SIZE_IN_BYTES);
        if (!spillVecBatch || rows > spillVecBatch->GetRowCount()) {
            spillVecBatch.reset();
            spillVecBatch = MakeScratchBatch(dataTypes, rows);
        } else {
            spillVecBatch->Resize(rows);
        }
        fillBatch(spillVecBatch.get(), offset);
        const auto bytes = CollectVecBatchSize(dataTypes, spillVecBatch.get());
        scratchPeakBytes_ = std::max(scratchPeakBytes_, bytes);
        const auto start = ThreadCpuNanos();
        const auto result = writer.WriteBatch(spillVecBatch.get(), bytes, &pending);
        cpuNanos += ThreadCpuNanos() - start;
        if (result != ErrorCode::SUCCESS) {
            return result;
        }
        offset += rows;
    }

    const auto result = writer.Close();
    if (result != ErrorCode::SUCCESS) {
        return result;
    }
    runs.emplace_back(writer.GetSpillFileInfo());
    pending.committed = true;
    if (!isSpillCompressEnabled) {
        committedLogicalBytes += writer.GetFileLength();
    }
    diskBytes += writer.GetDiskSpilledBytes();
    if (op) {
        op->stats().AddSpilledBytes(writer.GetFileLength(), totalRowCount, cpuNanos);
    }
    return ErrorCode::SUCCESS;
}

uint64_t Spiller::CollectVecBatchSize(const type::DataTypes& dataTypes, vec::VectorBatch* vectorBatch)
{
    uint64_t result = sizeof(int32_t);
    const int32_t rowCount = vectorBatch->GetRowCount();
    const int32_t vecCount = vectorBatch->GetVectorCount();
    for (int32_t i = 0; i < vecCount; ++i) {
        result += CollectComplexVectorSize(dataTypes.GetType(i), vectorBatch->Get(i), rowCount);
    }
    return result;
}

uint64_t Spiller::CollectComplexVectorSize(const DataTypePtr& dataType, vec::BaseVector* vector, int32_t rowCount)
{
    const auto typeId = dataType->GetId();
    const auto headerBytes = [&](int32_t rows) -> uint64_t {
        return BitUtil::Nbytes(rows) + (static_cast<size_t>(rows) + 1) * sizeof(int64_t);
    };
    if (typeId == OMNI_ARRAY) {
        auto* arrayVec = static_cast<ArrayVector*>(vector);
        uint64_t result = headerBytes(rowCount);
        auto arrayType = std::dynamic_pointer_cast<ArrayType>(dataType);
        if (auto elementVec = arrayVec->GetElementVector(); arrayType && elementVec) {
            result += CollectComplexVectorSize(arrayType->ElementType(), elementVec.get(),
                                               static_cast<int32_t>(arrayVec->GetOffsets()[rowCount]));
        }
        return result;
    }
    if (typeId == OMNI_MAP) {
        auto* mapVec = static_cast<MapVector*>(vector);
        uint64_t result = headerBytes(rowCount);
        auto mapType = std::dynamic_pointer_cast<MapType>(dataType);
        if (!mapType)
            return result;
        const auto entryCount = static_cast<int32_t>(mapVec->GetOffsets()[rowCount]);
        if (auto keyVec = mapVec->GetKeyVector()) {
            result += CollectComplexVectorSize(mapType->Key(), keyVec.get(), entryCount);
        }
        if (auto valueVec = mapVec->GetValueVector()) {
            result += CollectComplexVectorSize(mapType->Value(), valueVec.get(), entryCount);
        }
        return result;
    }
    if (typeId == OMNI_ROW) {
        auto* rowVec = static_cast<RowVector*>(vector);
        uint64_t result = BitUtil::Nbytes(rowCount);
        auto rowType = std::dynamic_pointer_cast<RowType>(dataType);
        if (!rowType)
            return result;
        auto& children = rowVec->Children();
        for (size_t i = 0; i < children.size() && i < static_cast<size_t>(rowType->Size()); ++i) {
            if (children[i])
                result += CollectComplexVectorSize(rowType->Type(i), children[i].get(), rowCount);
        }
        return result;
    }
    return detail::DispatchSpillPrimitive(
        typeId, [&](auto tag) { return CollectVectorSize<typename decltype(tag)::type>(vector, rowCount); },
        [&]() -> uint64_t {
            throw omniruntime::exception::OmniException(
                "OPERATOR_RUNTIME_ERROR",
                "Do not support the data type" + std::to_string(typeId) + " in CollectComplexVectorSize.");
        });
}

bool Spiller::isSpillCompressEnable() const
{
    return isSpillCompressEnabled;
}
template <typename T>
uint64_t Spiller::CollectVectorSize(vec::BaseVector* vector, int32_t rowCount)
{
    uint64_t result = BitUtil::Nbytes(rowCount);
    if constexpr (std::is_same_v<T, std::string_view>) {
        result += (static_cast<size_t>(rowCount) + 1) * sizeof(int32_t);
        if (vector->GetEncoding() == OMNI_FLAT) {
            auto varcharVector = static_cast<Vector<LargeStringContainer<std::string_view>>*>(vector);
            auto offsets = unsafe::UnsafeStringVector::GetOffsets(varcharVector);
            result += offsets[rowCount] - offsets[0];
        } else if (vector->GetEncoding() == OMNI_ENCODING_CONST) {
            if (rowCount > 0 && !vector->IsNull(0)) {
                const auto len = VectorHelper::GetStringValueFromVector(vector, 0).size();
                result += static_cast<uint64_t>(rowCount) * len;
            }
        } else {
            for (int32_t row = 0; row < rowCount; ++row) {
                if (!vector->IsNull(row)) {
                    result += VectorHelper::GetStringValueFromVector(vector, row).size();
                }
            }
        }
    } else if constexpr (std::is_same_v<T, StringView>) {
        // offsets
        result += (static_cast<uint64_t>(rowCount) + 1) * sizeof(int32_t);
        // value length: no shared offset buffer to read, sum each row's own length instead.
        auto offsets = ComputeStringViewOffsets(vector, rowCount);
        result += offsets[rowCount];
    } else {
        result += rowCount * sizeof(T);
    }
    return result;
}

ErrorCode SpillWriter::CreateTempFile()
{
    // Allocate the path before opening the file. Moving it into the writer cannot throw.
    const auto tid = static_cast<uint32_t>(std::hash<pthread_t>{}(pthread_self()));
    auto path = dirPath + "/" + std::to_string(getpid()) + "-" + std::to_string(tid) + "-spill-XXXXXX";
    fd = mkstemp(path.data());
    if (fd == -1) {
        const int error = errno;
        LogError("Mkstemp in %s failed (errno=%d).", dirPath.c_str(), error);
        return ErrorCode::MKSTEMP_FAILED;
    }
    filePath.swap(path);
    if (fchmod(fd, S_IRUSR | S_IWUSR) == -1) {
        const int error = errno;
        LogError("Fchmod %s failed (errno=%d).", filePath.c_str(), error);
        return ErrorCode::WRITE_FAILED;
    }
    return ErrorCode::SUCCESS;
}

SpillFileInfo SpillWriter::GetSpillFileInfo() const
{
    if (state != State::Closed) {
        return {};
    }
    return {filePath, fileLength, totalRowCount, diskBytes};
}

ErrorCode SpillWriter::WriteVecBatch(VectorBatch* batch, uint64_t bytes)
{
    return WriteBatch(batch, bytes, nullptr);
}

ErrorCode SpillWriter::WriteBatch(VectorBatch* batch, uint64_t bytes, PendingRun* run)
{
    if (!IsOpen()) {
        return ErrorCode::WRITE_FAILED;
    }
    if (!batch || batch->GetRowCount() <= 0 || batch->GetVectorCount() != dataTypes.GetSize() ||
        bytes > UINT64_MAX - fileLength || bytes > SIZE_MAX) {
        AbortAndRemoveFileNoexcept();
        return ErrorCode::WRITE_FAILED;
    }
    SpillIoTimer timer(ioTiming ? &ioTiming->batchNanos : nullptr);
    if (ioTiming) {
        ++ioTiming->calls;
    }
    try {
        // Uncompressed batches always consume quota; compressed disk writes follow the upstream exemption.
        if (run && !IsSpillCompressEnabled && !run->Reserve(bytes)) {
            return ErrorCode::EXCEED_SPILL_THRESHOLD;
        }
        const auto result = WriteDiskBatch(batch, bytes);
        if (result != ErrorCode::SUCCESS) {
            AbortAndRemoveFileNoexcept();
            return result;
        }
        fileLength += bytes;
        totalRowCount += batch->GetRowCount();
        return ErrorCode::SUCCESS;
    } catch (...) {
        AbortAndRemoveFileNoexcept();
        throw;
    }
}

ErrorCode SpillWriter::WriteDiskBatch(VectorBatch* batch, uint64_t bytes)
{
    if (fd == -1) {
        const auto result = CreateTempFile();
        if (result != ErrorCode::SUCCESS) {
            return result;
        }
        if (IsSpillCompressEnabled) {
            InitCompressStream();
        }
    }
    if (writeBufferOffset != 0 && bytes > writeBufferSize - writeBufferOffset) {
        if (WriteDisk(writeBuffer.get(), writeBufferOffset) != ErrorCode::SUCCESS) {
            return ErrorCode::WRITE_FAILED;
        }
        writeBufferOffset = 0;
    }
    if (bytes > writeBufferSize || writeBufferSize == 0) {
        return SerializeBatch(batch);
    }
    if (!writeBuffer) {
        if (writeBufferSize <= static_cast<uint64_t>(PTRDIFF_MAX)) {
            writeBuffer.reset(new (std::nothrow) uint8_t[writeBufferSize]);
        }
        if (!writeBuffer) {
            writeBufferSize = 0;
            return SerializeBatch(batch);
        }
    }
    const auto result = WriteBuffered(batch, writeBuffer.get() + writeBufferOffset, bytes);
    if (result == ErrorCode::SUCCESS) {
        writeBufferOffset += bytes;
    }
    return result;
}

ErrorCode SpillWriter::WriteBuffered(VectorBatch* batch, uint8_t* buffer, size_t bytes)
{
    destination = buffer;
    remaining = bytes;
    const auto result = SerializeBatch(batch);
    destination = nullptr;
    return result == ErrorCode::SUCCESS && remaining == 0 ? ErrorCode::SUCCESS : ErrorCode::WRITE_FAILED;
}

ErrorCode SpillWriter::Write(const void* buf, size_t length)
{
    if (length == 0) {
        return ErrorCode::SUCCESS;
    }
    if (!destination) {
        return WriteDisk(buf, length);
    }
    if (length > remaining) {
        return ErrorCode::WRITE_FAILED;
    }
    std::memcpy(destination, buf, length);
    destination += length;
    remaining -= length;
    return ErrorCode::SUCCESS;
}

ErrorCode SpillWriter::WriteDisk(const void* buf, size_t length)
{
    if (!IsSpillCompressEnabled) {
        if (!WriteAll(fd, buf, length, ioTiming ? &ioTiming->diskIo : nullptr)) {
            const int error = errno;
            LogError("Write to %s failed (errno=%d).", filePath.c_str(), error);
            return ErrorCode::WRITE_FAILED;
        }
        diskBytes += length;
        return ErrorCode::SUCCESS;
    }

    // Fill the existing LZ4 input block across fields and batches. BackUp is only needed
    // at flush, so unbuffered writes don't create one LZ4 frame per null bitmap.
    const auto* src = static_cast<const char*>(buf);
    while (length > 0) {
        if (compressRemaining == 0) {
            void* buffer = nullptr;
            if (!compress_stream->Next(&buffer, &compressRemaining) || compressRemaining <= 0) {
                return ErrorCode::WRITE_FAILED;
            }
            compressDestination = static_cast<char*>(buffer);
        }
        const size_t count = std::min(length, static_cast<size_t>(compressRemaining));
        memcpy(compressDestination, src, count);
        src += count;
        compressDestination += count;
        compressRemaining -= static_cast<int>(count);
        length -= count;
        unflushed_size += count;
        if (unflushed_size >= FLUSH_THRESHOLD) {
            FlushCompressed();
        }
    }
    return ErrorCode::SUCCESS;
}

void SpillWriter::InitCompressStream()
{
    omniSpark::WriterOptions options;
    options.setCompression(omniSpark::CompressionKind_LZ4);
    options.setCompressionBlockSize(SPILL_COMPRESS_BLOCK_SIZE);
    options.setCompressionStrategy(omniSpark::CompressionStrategy_COMPRESSION);
    out_stream = std::make_unique<SpillOutputStream>(fd, filePath, ioTiming ? &ioTiming->diskIo : nullptr);
    auto factory = createStreamsFactory(options, out_stream.get());
    compress_stream = factory->createStream();
}

void SpillWriter::FlushCompressed()
{
    if (unflushed_size == 0) {
        return;
    }
    if (compressRemaining != 0) {
        compress_stream->BackUp(compressRemaining);
        compressRemaining = 0;
    }
    diskBytes += compress_stream->flush();
    unflushed_size = 0;
}

uint64_t SpillWriter::getTotalCompressBytes() const
{
    return IsSpillCompressEnabled ? diskBytes : 0;
}

void SpillWriter::ReleaseBuffers() noexcept
{
    destination = nullptr;
    writeBuffer.reset();
    writeBufferOffset = 0;
    compressDestination = nullptr;
    compress_stream.reset();
    out_stream.reset();
}

void SpillWriter::AbortAndRemoveFileNoexcept() noexcept
{
    if (IsOpen() && ioTiming) {
        ioTiming->Log(tag, "write", fileLength, totalRowCount, false);
    }
    ReleaseBuffers();
    state = State::Aborted;
    if (fd >= 0) {
        (void)::close(fd);
        fd = -1;
    }
    if (!filePath.empty()) {
        (void)std::remove(filePath.c_str());
        filePath.clear();
    }
    fileLength = 0;
    totalRowCount = 0;
}

SpillWriter::~SpillWriter()
{
    if (IsOpen()) {
        AbortAndRemoveFileNoexcept();
    }
}

ErrorCode SpillWriter::Close()
{
    if (!IsOpen()) {
        return state == State::Closed ? ErrorCode::SUCCESS : ErrorCode::WRITE_FAILED;
    }
    try {
        SpillIoTimer timer(ioTiming ? &ioTiming->closeNanos : nullptr);
        if (writeBufferOffset != 0 && WriteDisk(writeBuffer.get(), writeBufferOffset) != ErrorCode::SUCCESS) {
            AbortAndRemoveFileNoexcept();
            return ErrorCode::WRITE_FAILED;
        }
        FlushCompressed();
        ReleaseBuffers();
        if (fd >= 0) {
            if (::close(std::exchange(fd, -1)) != 0) {
                AbortAndRemoveFileNoexcept();
                return ErrorCode::WRITE_FAILED;
            }
        }
    } catch (...) {
        AbortAndRemoveFileNoexcept();
        throw;
    }
    state = State::Closed;
    if (ioTiming) {
        ioTiming->Log(tag, "write", fileLength, totalRowCount, true);
    }
    return ErrorCode::SUCCESS;
}

ErrorCode SpillWriter::SerializeBatch(vec::VectorBatch* vectorBatch)
{
    int32_t rowCount = vectorBatch->GetRowCount();
    if (Write(&rowCount, sizeof(rowCount)) != ErrorCode::SUCCESS) {
        LogError("Write row count to %s failed.", filePath.c_str());
        return ErrorCode::WRITE_FAILED;
    }

    int32_t vecCount = vectorBatch->GetVectorCount();
    for (int32_t i = 0; i < vecCount; i++) {
        auto vector = vectorBatch->Get(i);
        auto result = WriteComplexVector(dataTypes.GetType(i), vector, rowCount);
        if (result != ErrorCode::SUCCESS) {
            return result;
        }
    }

    return ErrorCode::SUCCESS;
}

template <typename T>
ErrorCode SpillWriter::WriteVector(BaseVector* vector, int32_t rowCount)
{
    std::unique_ptr<BaseVector> decoded;
    vector = MaybeDecodeToFlat(vector, decoded);
    if (!vector || Write(unsafe::UnsafeBaseVector::GetNulls(vector), BitUtil::Nbytes(rowCount)) != ErrorCode::SUCCESS) {
        return ErrorCode::WRITE_FAILED;
    }
    if constexpr (std::is_same_v<T, std::string_view>) {
        auto* strings = static_cast<VarcharVector*>(vector);
        auto* offsets = unsafe::UnsafeStringVector::GetOffsets(strings);
        const int32_t start = offsets[0];
        if (start < 0 || offsets[rowCount] < start) {
            return ErrorCode::WRITE_FAILED;
        }
        // A slice can start in the middle of the source payload. The restored
        // vector always owns a payload beginning at offset zero.
        std::vector<int32_t> rebased;
        if (start != 0) {
            rebased.resize(static_cast<size_t>(rowCount) + 1);
            std::transform(offsets, offsets + rebased.size(), rebased.begin(),
                           [start](int32_t value) { return value - start; });
            offsets = rebased.data();
        }
        if (Write(offsets, (static_cast<size_t>(rowCount) + 1) * sizeof(int32_t)) != ErrorCode::SUCCESS) {
            return ErrorCode::WRITE_FAILED;
        }
        return offsets[rowCount] == 0 ?
                   ErrorCode::SUCCESS :
                   Write(unsafe::UnsafeStringVector::GetValues(strings) + start, offsets[rowCount]);
    } else if constexpr (std::is_same_v<T, StringView>) {
        const auto offsets = ComputeStringViewOffsets(vector, rowCount);
        if (Write(offsets.data(), offsets.size() * sizeof(int32_t)) != ErrorCode::SUCCESS) {
            return ErrorCode::WRITE_FAILED;
        }
        const auto valueLength = offsets[rowCount];
        if (valueLength > 0) {
            std::vector<char> valuesBuf(static_cast<size_t>(valueLength));
            WriteStringViewValues(vector, rowCount, offsets, valuesBuf.data());
            if (Write(valuesBuf.data(), static_cast<size_t>(valueLength)) != ErrorCode::SUCCESS) {
                return ErrorCode::WRITE_FAILED;
            }
        }
        return ErrorCode::SUCCESS;
    } else {
        return Write(unsafe::UnsafeVector::GetRawValues(static_cast<Vector<T>*>(vector)), rowCount * sizeof(T));
    }
}

ErrorCode SpillWriter::WriteNullsAndOffsets(BaseVector* vector, const int64_t* offsets, int32_t rowCount,
                                            int32_t& entryCount)
{
    if (Write(unsafe::UnsafeBaseVector::GetNulls(vector), BitUtil::Nbytes(rowCount)) != ErrorCode::SUCCESS ||
        Write(offsets, (static_cast<size_t>(rowCount) + 1) * sizeof(int64_t)) != ErrorCode::SUCCESS ||
        offsets[rowCount] < 0 || offsets[rowCount] > INT32_MAX) {
        return ErrorCode::WRITE_FAILED;
    }
    entryCount = static_cast<int32_t>(offsets[rowCount]);
    return ErrorCode::SUCCESS;
}

ErrorCode SpillWriter::WriteComplexVector(const DataTypePtr& dataType, omniruntime::vec::BaseVector* vector,
                                          int32_t rowCount)
{
    const auto typeId = dataType->GetId();
    if (typeId == OMNI_ARRAY) {
        auto* arrayVec = static_cast<ArrayVector*>(vector);
        auto arrayType = std::dynamic_pointer_cast<ArrayType>(dataType);
        auto elementVec = arrayVec->GetElementVector();
        int32_t elementCount = 0;
        if (!arrayType || !elementVec ||
            WriteNullsAndOffsets(arrayVec, arrayVec->GetOffsets(), rowCount, elementCount) != ErrorCode::SUCCESS) {
            return ErrorCode::WRITE_FAILED;
        }
        return WriteComplexVector(arrayType->ElementType(), elementVec.get(), elementCount);
    }
    if (typeId == OMNI_MAP) {
        auto* mapVec = static_cast<MapVector*>(vector);
        auto mapType = std::dynamic_pointer_cast<MapType>(dataType);
        int32_t entryCount = 0;
        if (!mapType ||
            WriteNullsAndOffsets(mapVec, mapVec->GetOffsets(), rowCount, entryCount) != ErrorCode::SUCCESS) {
            return ErrorCode::WRITE_FAILED;
        }
        if (auto keyVec = mapVec->GetKeyVector()) {
            if (auto res = WriteComplexVector(mapType->Key(), keyVec.get(), entryCount); res != ErrorCode::SUCCESS) {
                return res;
            }
        }
        if (auto valueVec = mapVec->GetValueVector()) {
            return WriteComplexVector(mapType->Value(), valueVec.get(), entryCount);
        }
        return ErrorCode::SUCCESS;
    }
    if (typeId == OMNI_ROW) {
        auto* rowVec = static_cast<RowVector*>(vector);
        auto rowType = std::dynamic_pointer_cast<RowType>(dataType);
        if (!rowType ||
            Write(unsafe::UnsafeBaseVector::GetNulls(rowVec), BitUtil::Nbytes(rowCount)) != ErrorCode::SUCCESS) {
            return ErrorCode::WRITE_FAILED;
        }
        auto& children = rowVec->Children();
        for (size_t i = 0; i < children.size() && i < static_cast<size_t>(rowType->Size()); ++i) {
            if (children[i]) {
                if (auto res = WriteComplexVector(rowType->Type(static_cast<int>(i)), children[i].get(), rowCount);
                    res != ErrorCode::SUCCESS) {
                    return res;
                }
            }
        }
        return ErrorCode::SUCCESS;
    }
    return detail::DispatchSpillPrimitive(
        typeId, [&](auto tag) { return WriteVector<typename decltype(tag)::type>(vector, rowCount); },
        [&]() -> ErrorCode {
            throw omniruntime::exception::OmniException(
                "OPERATOR_RUNTIME_ERROR",
                "Do not support the data type" + std::to_string(typeId) + " in SerializeBatch.");
        });
}

namespace {
// Preserve child nulls when copying a ROW. Primitive vectors and collection
// payloads use the same copy helpers as the operator output path.
void CopyMergeValue(BaseVector* src, int32_t row, BaseVector* dst, int32_t outputRow)
{
    if (src->IsNull(row)) {
        VectorHelper::SetNull(dst, outputRow);
        return;
    }
    if (src->GetTypeId() == OMNI_ROW) {
        auto* from = static_cast<RowVector*>(src);
        auto* to = static_cast<RowVector*>(dst);
        for (int32_t i = 0; i < from->ChildSize(); ++i) {
            CopyMergeValue(from->ChildAt(i).get(), row, to->ChildAt(i).get(), outputRow);
        }
        return;
    }
    if (src->GetTypeId() == OMNI_VARCHAR || src->GetTypeId() == OMNI_CHAR || src->GetTypeId() == OMNI_VARBINARY) {
        const auto value = static_cast<VarcharVector*>(src)->GetValue(row);
        static_cast<VarcharVector*>(dst)->SetValue(outputRow, value);
        return;
    }
    VectorHelper::CopyValue(src, row, dst, outputRow);
}
} // namespace

ErrorCode Spiller::CompactOneWave(const std::vector<SpillFileInfo>& inputs, SpillFileInfo& output,
                                  bool compareWithHashVal)
{
    ErrorCode error = ErrorCode::SUCCESS;
    // Intermediate batches are spill scratch. Leave the source files intact until
    // every output in this pass has been closed and its metadata is available.
    std::unique_ptr<SpillMerger> merger(
        SpillMerger::Create(dataTypes, sortCols, sortOrders, nullptr, inputs, isSpillCompressEnabled, nullptr,
                            compareWithHashVal || compactCompareWithHashVal_, tag, &error, false));
    if (!merger) {
        return error == ErrorCode::SUCCESS ? ErrorCode::READ_FAILED : error;
    }
    SpillWriter writer(dataTypes, dirPaths.front(), writeBufferSize, isSpillCompressEnabled, tag);
    // Compaction rewrites rows already accounted for by SpillRun. Its outputs
    // consume physical storage only and must not reserve the input a second time.
    SpillWriter::PendingRun pending{writer, *spillTracker};
    const int32_t maxRows = std::min(maxRowCountPerBatch, 4096);
    constexpr uint64_t payloadLimit = OperatorUtil::MAX_VEC_BATCH_SIZE_IN_BYTES;
    std::vector<int32_t> variableColumns;
    for (int32_t i = 0; i < dataTypes.GetSize(); ++i) {
        const auto id = dataTypes.GetType(i)->GetId();
        if (id == OMNI_ARRAY || id == OMNI_MAP || id == OMNI_ROW || id == OMNI_VARCHAR || id == OMNI_CHAR ||
            id == OMNI_VARBINARY || id == OMNI_STRING_VIEW) {
            variableColumns.push_back(i);
        }
    }
    uint64_t remainingRows = merger->GetTotalRowCount();
    auto* src = merger->CurrentBatch();
    std::unique_ptr<VectorBatch> batch;
    while (remainingRows != 0) {
        const int32_t capacity = static_cast<int32_t>(std::min<uint64_t>(maxRows, remainingRows));
        batch = MakeScratchBatch(dataTypes, capacity);
        int32_t rows = 0;
        uint64_t payload = 0;
        while (rows < capacity && payload < payloadLimit) {
            if (!src) {
                return ErrorCode::READ_FAILED;
            }
            // Spill readers produce flat children. The difference of two prefix
            // sizes includes nested offsets, keys and values without a deep copy.
            const auto row = merger->CurrentRowIndex();
            uint64_t nextBytes = 0;
            for (const auto i : variableColumns) {
                const auto& type = dataTypes.GetType(i);
                auto* col = src->Get(i);
                if (type->GetId() == OMNI_STRING_VIEW) {
                    nextBytes += sizeof(int32_t) + (col->IsNull(row) ? 0 : ReadStringViewAt(col, row).size());
                } else {
                    nextBytes +=
                        CollectComplexVectorSize(type, col, row + 1) - CollectComplexVectorSize(type, col, row);
                }
            }
            // Keep the current row for the next page. An oversized single row
            // must make progress on its own, never split a collection.
            if (rows && nextBytes > payloadLimit - payload)
                break;
            for (int32_t i = 0; i < dataTypes.GetSize(); ++i) {
                CopyMergeValue(src->Get(i), row, batch->Get(i), rows);
            }
            payload += nextBytes;
            ++rows;
            merger->Pop();
            src = merger->CurrentBatch();
        }
        // A slice shares its parent's buffers. Keep the owner at full capacity
        // and destroy the view after synchronous serialization, before reuse.
        std::unique_ptr<VectorBatch> slice;
        if (rows < batch->GetRowCount()) {
            slice = std::make_unique<VectorBatch>(rows);
            slice->ResizeVectorCount(dataTypes.GetSize());
            for (int32_t i = 0; i < dataTypes.GetSize(); ++i) {
                slice->SetVector(i, batch->Get(i)->Slice(0, rows));
            }
        }
        auto* page = slice ? slice.get() : batch.get();
        const auto bytes = CollectVecBatchSize(dataTypes, page);
        scratchPeakBytes_ = std::max(scratchPeakBytes_, bytes);
        error = writer.WriteVecBatch(page, bytes);
        if (error != ErrorCode::SUCCESS) {
            return error;
        }
        remainingRows -= rows;
    }
    batch.reset();
    error = writer.Close();
    if (error != ErrorCode::SUCCESS) {
        return error;
    }
    output = writer.GetSpillFileInfo();
    pending.committed = true;
    return ErrorCode::SUCCESS;
}

namespace {
uint64_t DiskReaderDescriptors()
{
    struct rlimit limit {};
    if (::getrlimit(RLIMIT_NOFILE, &limit) != 0)
        return 0;
    auto* dir = ::opendir("/proc/self/fd");
    if (!dir)
        dir = ::opendir("/dev/fd");
    if (!dir)
        return 0;
    uint64_t open = 0;
    errno = 0;
    while (::readdir(dir))
        ++open;
    const bool complete = errno == 0;
    ::closedir(dir);
    if (!complete || open >= limit.rlim_cur)
        return 0;
    // This is an advisory snapshot. Leave half the free descriptors for
    // shuffle and other users, allowing for at least eight concurrent tasks.
    return (limit.rlim_cur - open) / 2 / std::max<uint64_t>(8, mem::GetActiveTaskPoolCount());
}
} // namespace

size_t Spiller::DiskAggReaderLimit(uint64_t peakPage, uint64_t wavePage, uint64_t memory, uint64_t descriptors)
{
    // Payloads can grow during a refill. Leave space for vector metadata,
    // read buffers and one outstanding replacement allocation.
    const uint64_t page = std::max(peakPage, wavePage);
    constexpr uint64_t overhead = 64ULL << 10;
    if (!peakPage || !wavePage || page >= memory || page > UINT64_MAX - overhead) {
        return kDefaultMaxMergeFanIn;
    }
    const uint64_t slots = (memory - page) / (page + overhead);
    return std::clamp<uint64_t>(std::min(slots, descriptors), kDefaultMaxMergeFanIn, kMaxDiskAggReaders);
}

size_t Spiller::DiskAggReaderLimit(mem::OmniTaskMemoryPool* pool) const
{
    if (!pool || !pool->getListener())
        return kDefaultMaxMergeFanIn;
    // A previous high-water mark is only a sizing hint. Bound the final
    // streams to half that mark, within the space the task has since freed.
    const auto peak = pool->peakBytes();
    const auto budget = std::min<int64_t>({256LL << 20, peak / 2, peak - pool->currentBytes()});
    if (budget <= 0)
        return kDefaultMaxMergeFanIn;

    // CompactOneWave bounds the combined variable payload. Include fixed
    // columns, null bitmaps and offsets, and account for wide single rows
    // via the actual peak of the original pages.
    const uint64_t rows = std::min(maxRowCountPerBatch, 4096);
    uint64_t wave = OperatorUtil::MAX_VEC_BATCH_SIZE_IN_BYTES + sizeof(int32_t);
    for (const auto& type : dataTypes.Get()) {
        wave += BitUtil::Nbytes(rows);
        switch (type->GetId()) {
            case OMNI_ARRAY:
            case OMNI_MAP:
            case OMNI_ROW:
            case OMNI_VARCHAR:
            case OMNI_CHAR:
            case OMNI_VARBINARY:
                wave += sizeof(int64_t);
                break;
            case OMNI_STRING_VIEW:
                wave += rows * sizeof(StringView);
                break;
            default: {
                const auto width = OperatorUtil::GetTypeSize(type);
                if (width <= 0)
                    return kDefaultMaxMergeFanIn;
                wave += rows * width;
            }
        }
    }
    const auto slots = DiskAggReaderLimit(ScratchPeakBytes(), wave, budget, DiskReaderDescriptors());
    if (slots > kDefaultMaxMergeFanIn) {
        const auto needed = budget - pool->availableReservation();
        if (needed > 0 && pool->getListener()->wouldSpill(needed))
            return kDefaultMaxMergeFanIn;
    }
    return slots;
}

ErrorCode Spiller::CompactPassToLimit(std::vector<SpillFileInfo>& files, size_t fanIn, bool compareWithHashVal,
                                      size_t target)
{
    if (!spillTracker || fanIn == 0) {
        return ErrorCode::WRITE_FAILED;
    }
    std::vector<SpillFileInfo> next;
    const auto count = files.size();
    next.reserve(std::max(target, (count + fanIn - 1) / fanIn));
    struct PassGuard {
        std::vector<SpillFileInfo>& outputs;
        size_t created = 0;
        ~PassGuard()
        {
            for (size_t i = 0; i < created; ++i) {
                RemoveRun(outputs[i]);
            }
        }
    } guard{next};
    size_t start = 0;
    // Consuming k inputs reduces the stream count by k-1. Once the final
    // readers fit, retain the untouched suffix and its original ownership.
    while (count - start > 1 && count - start + next.size() > target) {
        const auto excess = count - start + next.size() - target;
        const auto end = start + std::min({fanIn, count - start, excess + 1});
        std::vector<SpillFileInfo> inputs(files.begin() + start, files.begin() + end);
        next.emplace_back();
        auto result = CompactOneWave(inputs, next.back(), compareWithHashVal);
        if (result != ErrorCode::SUCCESS) {
            return result;
        }
        ++guard.created;
        start = end;
    }
    next.insert(next.end(), files.begin() + start, files.end());
    // FinishSpill returns a snapshot. Prepare its replacement before retiring inputs.
    auto snapshot = next;
    for (size_t i = 0; i < guard.created; ++i) {
        diskBytes += next[i].diskBytes;
    }
    guard.created = 0;
    for (size_t i = 0; i < start; ++i) {
        RemoveRun(files[i]);
    }
    runs.swap(next);
    files.swap(snapshot);
    return ErrorCode::SUCCESS;
}

ErrorCode Spiller::CompactDiskAggRuns(std::vector<SpillFileInfo>& files, size_t readers, bool compareWithHashVal)
{
    readers = std::clamp(readers, kDefaultMaxMergeFanIn, kMaxDiskAggReaders);
    while (files.size() > readers) {
        const auto result = CompactPassToLimit(files, kDefaultMaxMergeFanIn, compareWithHashVal, readers);
        if (result != ErrorCode::SUCCESS)
            return result;
    }
    return ErrorCode::SUCCESS;
}

ErrorCode Spiller::CompactSpillFiles(std::vector<SpillFileInfo>& files, size_t maxFanIn, bool compareWithHashVal)
{
    const auto fanIn = std::max<size_t>(2, maxFanIn);
    while (files.size() > fanIn) {
        auto result = CompactPassToLimit(files, fanIn, compareWithHashVal, 1);
        if (result != ErrorCode::SUCCESS) {
            return result;
        }
    }
    return ErrorCode::SUCCESS;
}
} // namespace op
} // namespace omniruntime
