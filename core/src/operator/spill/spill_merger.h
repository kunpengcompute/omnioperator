/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2024-2024. All rights reserved.
 * Description: spill merger implementation
 */

#ifndef OMNI_RUNTIME_SPILL_MERGER_H
#define OMNI_RUNTIME_SPILL_MERGER_H

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "io/ColumnWriter.hh"
#include "io/Decompression.hh"
#include "loser_tree.h"
#include "operator/util/operator_util.h"
#include "spill_io_timing.h"
#include "spill_tracker.h"
#include "type/data_types.h"
#include "vector/vector_batch.h"
namespace omniruntime {
namespace op {
inline constexpr int32_t ERROR_BUFFER_SIZE = 128;

inline void GetErrorMsg(int32_t errorCode, char* buffer, int32_t bufferLen)
{
    if (buffer == nullptr || bufferLen <= 0) {
        return;
    }

    const char* msg = strerror(errorCode);
    if (msg == nullptr) {
        msg = "Unknown error";
    }

    strncpy(buffer, msg, bufferLen - 1);
    buffer[bufferLen - 1] = '\0';
}

class SortOrder {
public:
    SortOrder() = default;

    SortOrder(bool sortAscending, bool sortNullsFirst) : sortAscending(sortAscending), sortNullsFirst(sortNullsFirst) {}

    ~SortOrder() = default;

    bool IsAscending() const
    {
        return sortAscending;
    }

    bool IsNullsFirst() const
    {
        return sortNullsFirst;
    }

private:
    bool sortAscending = true;
    bool sortNullsFirst = true;
};

// LZ4 block size for compressed spill files; the reader sizes its decompress buffer to it.
// Kept below jemalloc's 8 MiB oversize threshold and representable in the 23-bit 3-byte
// compression frame header, bounding per-writer/reader LZ4 scratch buffers.
constexpr int32_t SPILL_COMPRESS_BLOCK_SIZE = 1 * 1024 * 1024;

struct SpillFileInfo {
    std::string filePath;
    uint64_t fileLength = 0; // Logical bytes across the (possibly compressed) spill file.
    uint64_t totalRowCount = 0;
    uint64_t diskBytes = 0; // Physical bytes on disk.
};

namespace detail {
template <typename T>
struct SpillTypeTag {
    using type = T;
};

// Unified primitive type dispatch shared by Spiller sizing, SpillWriter, SpillReader, and SpillMerger.
template <typename Fn, typename OnUnsupported>
inline auto DispatchSpillPrimitive(int32_t typeId, Fn&& fn, OnUnsupported&& onUnsupported)
{
    switch (typeId) {
        case type::OMNI_BOOLEAN:
            return fn(SpillTypeTag<bool>{});
        case type::OMNI_BYTE:
            return fn(SpillTypeTag<int8_t>{});
        case type::OMNI_SHORT:
            return fn(SpillTypeTag<int16_t>{});
        case type::OMNI_INT:
        case type::OMNI_DATE32:
            return fn(SpillTypeTag<int32_t>{});
        case type::OMNI_LONG:
        case type::OMNI_DECIMAL64:
        case type::OMNI_TIMESTAMP:
        case type::OMNI_DATE64:
            return fn(SpillTypeTag<int64_t>{});
        case type::OMNI_FLOAT:
            return fn(SpillTypeTag<float>{});
        case type::OMNI_DOUBLE:
            return fn(SpillTypeTag<double>{});
        case type::OMNI_DECIMAL128:
            return fn(SpillTypeTag<type::Decimal128>{});
        case type::OMNI_VARBINARY:
        case type::OMNI_VARCHAR:
        case type::OMNI_CHAR:
            return fn(SpillTypeTag<std::string_view>{});
        case type::OMNI_STRING_VIEW:
            return fn(SpillTypeTag<vec::StringView>{});
        default:
            return onUnsupported();
    }
}
} // namespace detail

class SpillReader {
public:
    SpillReader(const type::DataTypes& dataTypes, const std::string& filePath, uint64_t fileLength,
                uint64_t totalRowCount, bool isSpillCompressEnabled, omniruntime::mem::OmniTaskMemoryPool* pool,
                bool compareWithHashVal = false, const std::string& tag = "spill", int64_t taskAttemptId = -1);

    ~SpillReader();
    SpillReader(const SpillReader&) = delete;
    SpillReader& operator=(const SpillReader&) = delete;

    ErrorCode ReadVecBatch(std::unique_ptr<vec::VectorBatch>& vectorBatch, bool& isEnd);

    void SetDeleteFileOnClose(bool deleteFile) noexcept
    {
        deleteFileOnClose_ = deleteFile;
    }

    const SpillIoTiming* GetIoTimingForTest() const noexcept
    {
        return ioTiming.get();
    }

    uint64_t GetFileLength() const
    {
        return fileLength;
    }

    std::string GetFilePath() const
    {
        return filePath;
    }

private:
    template <typename T>
    ErrorCode ReadVector(vec::BaseVector* vector, int32_t rowCount);
    ErrorCode ReadNullsAndOffsets(vec::BaseVector* vector, int64_t* offsets, int32_t rowCount, int32_t& entryCount);
    ErrorCode ReadComplexVector(const DataTypePtr& dataType, vec::BaseVector* vector, int32_t rowCount);

    ErrorCode Read(void* buf, size_t bufSize);

    size_t ReadDisk(void* buf, size_t bytes);
    ErrorCode ReadWithCompress(void* buf, size_t bufSize);

    void CloseNoexcept() noexcept;

    DataTypes dataTypes;
    std::string filePath;
    uint64_t fileLength = 0;
    FILE* file = nullptr;
    uint64_t totalRowCount = 0;
    uint64_t rowOffset = 0;
    // Per-task pool threaded from the spilling operator so deserialized batches stay pool-accounted.
    omniruntime::mem::OmniTaskMemoryPool* pool_ = nullptr;

    // Reused across compressed blocks (grow-only) instead of allocating per block.
    std::vector<char> compressedBuffer_;
    std::vector<char> decompressedBuffer_;
    const char* currentBuffer_ = nullptr;
    int32_t remainLength = 0;
    bool isSpillCompressEnabled = false;
    std::string tag;
    int64_t taskAttemptId;
    std::unique_ptr<SpillIoTiming> ioTiming;
    bool failed_ = false;
    bool deleteFileOnClose_ = true;
};

class SpillMergeStream {
public:
    static SpillMergeStream* Create(const type::DataTypes& dataTypes, const SpillFileInfo& fileInfo,
                                    const std::vector<int32_t>& sortCols,
                                    std::vector<OperatorUtil::CompareFunc>& sortCompareFuncs, SpillTracker* tracker,
                                    bool compressEnabled, omniruntime::mem::OmniTaskMemoryPool* pool,
                                    const std::string& tag = "spill", ErrorCode* errorOut = nullptr,
                                    bool deleteFileOnClose = true);

    static SpillMergeStream* Create(const type::DataTypes& dataTypes, const SpillFileInfo& fileInfo,
                                    const std::vector<int32_t>& sortCols,
                                    std::vector<OperatorUtil::CompareFuncWithHashVal>& sortCompareFuncs,
                                    SpillTracker* tracker, bool spillCompressEnabled,
                                    omniruntime::mem::OmniTaskMemoryPool* pool, bool isCompareWithHashVal = false,
                                    const std::string& tag = "spill", ErrorCode* errorOut = nullptr,
                                    bool deleteFileOnClose = true);

    ~SpillMergeStream() = default;

    void SetDeleteFileOnClose(bool deleteFile) noexcept
    {
        if (reader != nullptr) {
            reader->SetDeleteFileOnClose(deleteFile);
        }
    }

    int32_t CompareTo(const SpillMergeStream& other);

    bool operator<(const SpillMergeStream& other)
    {
        return CompareTo(other) < 0;
    }

    bool HasData()
    {
        return currentRowIdx < currentRowCount;
    }

    ErrorCode GetNextBatch();

    VectorBatch* GetCurrentBatch()
    {
        return currentBatchPtr;
    }

    int32_t GetCurrentRowIdx()
    {
        return currentRowIdx;
    }

    int32_t GetCurrentRowIdx(bool& isLastRow)
    {
        isLastRow = (currentRowIdx == currentRowCount - 1);
        return currentRowIdx;
    }

    void Pop();

private:
    static SpillMergeStream* FinalizeCreate(std::unique_ptr<SpillMergeStream> stream, ErrorCode* errorOut,
                                            bool deleteFileOnClose);

    SpillMergeStream(const type::DataTypes& dataTypes, const SpillFileInfo& fileInfo,
                     const std::vector<int32_t>& sortCols, std::vector<OperatorUtil::CompareFunc>& sortCompareFuncs,
                     SpillTracker* spillTracker, bool isSpillCompressEnabled,
                     omniruntime::mem::OmniTaskMemoryPool* pool, const std::string& tag);

    SpillMergeStream(const type::DataTypes& dataTypes, const SpillFileInfo& fileInfo,
                     const std::vector<int32_t>& sortCols,
                     std::vector<OperatorUtil::CompareFuncWithHashVal>& sortCompareFuncs, SpillTracker* spillTracker,
                     bool isSpillCompressEnabled, bool isCompareWithHashVal, omniruntime::mem::OmniTaskMemoryPool* pool,
                     const std::string& tag);

    std::vector<int32_t> sortCols; // which columns in currentBatch will be used to sort ?
    std::vector<OperatorUtil::CompareFunc> sortCompareFuncs;
    std::vector<OperatorUtil::CompareFuncWithHashVal> sortCompareFuncsWithHashVal;
    bool compareWithHashVal = false;
    std::unique_ptr<SpillReader> reader;
    std::unique_ptr<vec::VectorBatch> currentBatch = nullptr;
    vec::VectorBatch* currentBatchPtr = nullptr;
    int32_t currentRowIdx = 0;
    int32_t currentRowCount = 0;
};

class SpillMerger {
public:
    static SpillMerger* Create(const type::DataTypes& dataTypes, const std::vector<int32_t>& sortCols,
                               const std::vector<SortOrder>& sortOrders, SpillTracker* tracker,
                               const std::vector<SpillFileInfo>& spillFiles, bool isSpillCompressEnabled,
                               omniruntime::mem::OmniTaskMemoryPool* pool, bool compareWithHashVal = false,
                               const std::string& tag = "spill", ErrorCode* errorOut = nullptr,
                               bool deleteFilesOnClose = true);

    ~SpillMerger();

    vec::VectorBatch* CurrentBatch();

    vec::VectorBatch* CurrentBatchWithEqual(bool& isEqual);

    int32_t CurrentRowIndex()
    {
        return currentStream->GetCurrentRowIdx();
    }

    int32_t CurrentRowIndex(bool& isLastRow)
    {
        return currentStream->GetCurrentRowIdx(isLastRow);
    }

    void Pop()
    {
        currentStream->Pop();
    }

    uint64_t GetTotalRowCount()
    {
        return totalRowCount;
    }

private:
    static void SetCompareFunctionsWithHashVal(const type::DataTypes& dataTypes, const std::vector<int32_t>& sortCols,
                                               const std::vector<SortOrder>& sortOrders,
                                               std::vector<OperatorUtil::CompareFuncWithHashVal>& sortCompareFuncs);

    static void SetCompareFunctions(const type::DataTypes& dataTypes, const std::vector<int32_t>& sortCols,
                                    const std::vector<SortOrder>& sortOrders,
                                    std::vector<OperatorUtil::CompareFunc>& sortCompareFuncs);

    template <typename T>
    static void SetCompareFunctionWithHashVal(bool isAscending, bool isNullsFirst,
                                              std::vector<OperatorUtil::CompareFuncWithHashVal>& sortCompareFuncs);

    template <typename T>
    static void SetCompareFunction(bool isAscending, bool isNullsFirst,
                                   std::vector<OperatorUtil::CompareFunc>& sortCompareFuncs);

    SpillMerger(const std::vector<SpillMergeStream*>& streams, uint64_t totalRowCount, SpillTracker* spillTracker);

    LoserTree<SpillMergeStream>* mergeStreams;
    uint64_t totalRowCount = 0;
    SpillTracker* spillTracker = nullptr;
    SpillMergeStream* currentStream = nullptr;
};
} // namespace op
} // namespace omniruntime

#endif // OMNI_RUNTIME_SPILL_MERGER_H
