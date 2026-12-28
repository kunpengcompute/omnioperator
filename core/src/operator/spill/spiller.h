/*
 * @Copyright: Copyright (c) Huawei Technologies Co., Ltd. 2022-2024. All rights reserved.
 * @Description: spiller implementation
 */

#ifndef OMNI_RUNTIME_SPILLER_H
#define OMNI_RUNTIME_SPILLER_H

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "io/ColumnWriter.hh"
#include "operator/aggregation/group_aggregation_sort.h"
#include "operator/pages_index.h"
#include "spill_merger.h"
#include "type/data_types.h"

namespace omniruntime {
namespace op {
class SpillWriter {
public:
    SpillWriter(const type::DataTypes& dataTypes, const std::string& dirPath, uint64_t writeBufferSize = 0,
                bool IsSpillCompressEnabled = false, const std::string& tag = "spill", int64_t taskAttemptId = -1)
        : tag(tag),
          taskAttemptId(taskAttemptId),
          ioTiming(SpillIoTiming::Create(taskAttemptId)),
          dataTypes(dataTypes),
          dirPath(dirPath),
          writeBufferSize(writeBufferSize),
          IsSpillCompressEnabled(IsSpillCompressEnabled)
    {
    }

    ~SpillWriter();

    ErrorCode WriteVecBatch(vec::VectorBatch* vectorBatch, uint64_t vectorBatchSize);

    // Only Close publishes a run. An open/aborted writer has no readable data.
    SpillFileInfo GetSpillFileInfo() const;
    uint64_t GetDiskSpilledBytes() const noexcept
    {
        return diskBytes;
    }
    uint64_t GetTotalRowCount() const noexcept
    {
        return totalRowCount;
    }
    uint64_t GetFileLength() const noexcept
    {
        return fileLength;
    }
    const SpillIoTiming* GetIoTimingForTest() const noexcept
    {
        return ioTiming.get();
    }
    uint64_t GetWriteBufferSizeForTest() const noexcept
    {
        return writeBufferSize;
    }
    bool HasLocalWriteBufferForTest() const noexcept
    {
        return writeBuffer != nullptr;
    }
    uint64_t getTotalCompressBytes() const;

    ErrorCode Close();

    void AbortAndRemoveFileNoexcept() noexcept;

private:
    friend class Spiller;
    struct PendingRun;
    ErrorCode WriteBatch(vec::VectorBatch* batch, uint64_t bytes, PendingRun* run);
    enum class State {
        Open,
        Closed,
        Aborted
    };
    bool IsOpen() const noexcept
    {
        return state == State::Open;
    }
    State state = State::Open;
    uint64_t diskBytes = 0;
    std::string tag;
    int64_t taskAttemptId;
    std::unique_ptr<SpillIoTiming> ioTiming;
    // Non-null only while serializing into a bounded batch-sized region.
    uint8_t* destination = nullptr;
    size_t remaining = 0;

    ErrorCode WriteDiskBatch(vec::VectorBatch* batch, uint64_t bytes);
    ErrorCode WriteBuffered(vec::VectorBatch* batch, uint8_t* buffer, size_t bytes);
    ErrorCode WriteDisk(const void* buf, size_t length);
    void ReleaseBuffers() noexcept;
    ErrorCode CreateTempFile();
    ErrorCode SerializeBatch(vec::VectorBatch* vectorBatch);

    template <typename T>
    ErrorCode WriteVector(omniruntime::vec::BaseVector* vector, int32_t rowCount);
    ErrorCode WriteNullsAndOffsets(vec::BaseVector* vector, const int64_t* offsets, int32_t rowCount,
                                   int32_t& entryCount);
    ErrorCode WriteComplexVector(const DataTypePtr& dataType, omniruntime::vec::BaseVector* vector, int32_t rowCount);

    ErrorCode Write(const void* buf, size_t length);

    void InitCompressStream();
    void FlushCompressed();

    type::DataTypes dataTypes;
    std::string dirPath;
    int32_t fd = -1;
    std::string filePath;
    uint64_t writeBufferSize = 0;
    uint64_t writeBufferOffset = 0;
    std::unique_ptr<uint8_t[]> writeBuffer;
    uint64_t fileLength = 0;
    uint64_t totalRowCount = 0;

    std::unique_ptr<omniSpark::OutputStream> out_stream;
    std::unique_ptr<omniSpark::BufferedOutputStream> compress_stream;
    uint64_t unflushed_size = 0;
    constexpr static uint64_t FLUSH_THRESHOLD = 64 * 1024 * 1024;
    bool IsSpillCompressEnabled = false;
    char* compressDestination = nullptr;
    int compressRemaining = 0;
};

class Spiller {
public:
    Spiller(const type::DataTypes& dataTypes, const std::vector<int32_t>& sortCols,
            const std::vector<SortOrder>& sortOrders, const std::string& spillPath, uint64_t maxSpillBytes,
            uint64_t writeBufferSize = 0, bool isSpillCompressEnabled = false, const std::string& tag = "spill")
        : dataTypes(dataTypes),
          sortCols(sortCols),
          sortOrders(sortOrders),
          writeBufferSize(writeBufferSize),
          isSpillCompressEnabled(isSpillCompressEnabled),
          tag(tag)
    {
        dirPaths.emplace_back(spillPath);
        int32_t dataTypeCount = dataTypes.GetSize();
        for (int32_t i = 0; i < dataTypeCount; i++) {
            outputCols.emplace_back(i);
        }

        maxRowCountPerBatch = OperatorUtil::GetMaxRowCount(dataTypes.Get(), outputCols.data(), dataTypeCount);
        spillTracker.reset(GetRootSpillTracker().CreateSpillTracker(maxSpillBytes));
    }

    ~Spiller();

    static constexpr size_t kDefaultMaxMergeFanIn = 32;
    static constexpr size_t kMaxDiskAggReaders = 128;

    // Only for uncompressed, ordinary-borrow HashAgg. Intermediate waves
    // still open at most kDefaultMaxMergeFanIn inputs.
    size_t DiskAggReaderLimit(mem::OmniTaskMemoryPool* pool) const;
    static size_t DiskAggReaderLimit(uint64_t peakPage, uint64_t wavePage, uint64_t memory, uint64_t descriptors);
    ErrorCode CompactDiskAggRuns(std::vector<SpillFileInfo>& files, size_t readers, bool compareWithHashVal);

    void LimitRowsPerBatch(int32_t maxRows)
    {
        maxRowCountPerBatch = std::clamp(maxRows, 1, maxRowCountPerBatch);
    }

    void ReleaseStagingBatch() noexcept
    {
        spillVecBatch.reset();
    }

    size_t GetSpillFileCount() const noexcept
    {
        return runs.size();
    }

    // Compact the latest snapshot returned by FinishSpill before opening readers.
    ErrorCode CompactSpillFiles(std::vector<SpillFileInfo>& spillFiles, size_t maxFanIn = kDefaultMaxMergeFanIn,
                                bool compareWithHashVal = false);

    ErrorCode Spill(PagesIndex* pagesIndex, bool canInplaceSort, bool canRadixSort, Operator* op);

    ErrorCode Spill(AggregationSort* aggregationSort, Operator* op, bool compareWithHashVal = false);

    std::vector<SpillFileInfo> FinishSpill()
    {
        spillVecBatch.reset();
        return runs;
    }

    SpillMerger* CreateSpillMerger(const std::vector<SpillFileInfo>& spillFiles, bool compressEnabled,
                                   omniruntime::mem::OmniTaskMemoryPool* pool, ErrorCode* errorOut = nullptr,
                                   bool deleteFilesOnClose = true)
    {
        return CreateSpillMerger(spillFiles, compressEnabled, false, pool, errorOut, deleteFilesOnClose);
    }

    SpillMerger* CreateSpillMerger(const std::vector<SpillFileInfo>& spillFiles, bool compressEnabled,
                                   bool compareWithHashVal, omniruntime::mem::OmniTaskMemoryPool* pool,
                                   ErrorCode* errorOut = nullptr, bool deleteFilesOnClose = true);

    // Keep the legacy zero for compressed disk-only operators.
    uint64_t GetSpilledBytes() const
    {
        return committedLogicalBytes;
    }

    uint64_t GetDiskSpilledBytes() const noexcept
    {
        return diskBytes;
    }

    // Largest write batch built by Spill(); reported in operator stats only.
    uint64_t ScratchPeakBytes() const
    {
        return scratchPeakBytes_;
    }

    // Legacy callers take ownership and delete this tracker themselves.
    SpillTracker* GetSpillTracker() const
    {
        return spillTracker.release();
    }

    void RemoveSpillFiles() noexcept;

    bool isSpillCompressEnable() const;

    /// Logical serialized size consumed by SpillWriter for one batch.
    static uint64_t CollectVecBatchSize(const type::DataTypes& dataTypes, vec::VectorBatch* vectorBatch);

private:
    template <typename T>
    static uint64_t CollectVectorSize(vec::BaseVector* vector, int32_t rowCount);
    static uint64_t CollectComplexVectorSize(const DataTypePtr& dataType, vec::BaseVector* vector, int32_t rowCount);

    template <typename FillBatch>
    ErrorCode SpillRun(uint64_t totalRowCount, Operator* op, FillBatch fillBatch,
                       const AggregationSort* keys = nullptr);

    ErrorCode CompactOneWave(const std::vector<SpillFileInfo>& inputs, SpillFileInfo& output, bool compareWithHashVal);
    ErrorCode CompactPassToLimit(std::vector<SpillFileInfo>& files, size_t fanIn, bool compareWithHashVal,
                                 size_t target);

    DataTypes dataTypes;
    std::vector<int32_t> sortCols;
    std::vector<SortOrder> sortOrders;
    std::vector<std::string> dirPaths;
    std::vector<int32_t> outputCols;
    int32_t maxRowCountPerBatch;
    // Write batch for one Spill() call. Built outside task pools and released before Spill() returns.
    std::unique_ptr<vec::VectorBatch> spillVecBatch = nullptr;
    uint64_t scratchPeakBytes_ = 0;
    uint64_t committedLogicalBytes = 0;
    uint64_t diskBytes = 0;
    std::vector<SpillFileInfo> runs;
    bool compactCompareWithHashVal_ = false;
    mutable std::unique_ptr<SpillTracker> spillTracker;
    uint64_t writeBufferSize = 0;
    bool isSpillCompressEnabled = false;
    std::string tag;
};
} // namespace op
} // namespace omniruntime
#endif // OMNI_RUNTIME_SPILLER_H
