/*
 * @Copyright: Copyright (c) Huawei Technologies Co., Ltd. 2021-2024. All rights reserved.
 * @Description: window implementations
 */
#ifndef __WINDOW_H__
#define __WINDOW_H__

#include <deque>
#include <string>
#include <vector>
#include "plannode/planNode.h"
#include "operator/operator.h"
#include "operator/operator_factory.h"
#include "operator/pages_index.h"
#include "operator/spill/spiller.h"
#include "operator/spill/spill_merger.h"
#include "type/data_types.h"
#include "window_function_options.h"
#include "window_partition.h"

namespace omniruntime {
namespace op {
class WindowOperatorFactory : public OperatorFactory {
public:
    WindowOperatorFactory(const type::DataTypes &sourceTypes, int32_t *outputCols, int32_t outputColsCount,
        int32_t *windowFunctionTypes, int32_t windowFunctionCount, int32_t *partitionCols, int32_t partitionCount,
        int32_t *preGroupedCols, int32_t preGroupedCount, int32_t *sortCols, int32_t *sortAscendings,
        int32_t *sortNullFirsts, int32_t sortColCount, int32_t preSortedChannelPrefix, int32_t expectedPositions,
        const type::DataTypes &allTypes, int32_t *argumentChannels, int32_t argumentChannelsCount,
        int32_t *windowFrameTypesField, int32_t *windowFrameStartTypesField, int32_t *windowFrameStartChannelsField,
        int32_t *windowFrameEndTypesField, int32_t *windowFrameEndChannelsField, const OperatorConfig &operatorConfig,
        WindowFunctionOptions *windowFunctionOptionsField = nullptr);

    ~WindowOperatorFactory() override;

    static WindowOperatorFactory *CreateWindowOperatorFactory(const type::DataTypes &sourceTypesField,
        int32_t *outputColsField, int32_t outputColsCountField, int32_t *windowFunctionTypesField,
        int32_t windowFunctionCountField, int32_t *partitionColsField, int32_t partitionCountField,
        int32_t *preGroupedColsField, int32_t preGroupedCountField, int32_t *sortColsField,
        int32_t *sortAscendingsField, int32_t *sortNullFirstsField, int32_t sortColCountField,
        int32_t preSortedChannelPrefixField, int32_t expectedPositionsField, const type::DataTypes &allTypesField,
        int32_t *argumentChannelsField, int32_t argumentChannelsCountField, int32_t *windowFrameTypesField,
        int32_t *windowFrameStartTypesField, int32_t *windowFrameStartChannelsField, int32_t *windowFrameEndTypesField,
        int32_t *windowFrameEndChannelsField, WindowFunctionOptions *windowFunctionOptionsField = nullptr);

    static WindowOperatorFactory *CreateWindowOperatorFactory(const type::DataTypes &sourceTypesField,
        int32_t *outputColsField, int32_t outputColsCountField, int32_t *windowFunctionTypesField,
        int32_t windowFunctionCountField, int32_t *partitionColsField, int32_t partitionCountField,
        int32_t *preGroupedColsField, int32_t preGroupedCountField, int32_t *sortColsField,
        int32_t *sortAscendingsField, int32_t *sortNullFirstsField, int32_t sortColCountField,
        int32_t preSortedChannelPrefixField, int32_t expectedPositionsField, const type::DataTypes &allTypesField,
        int32_t *argumentChannelsField, int32_t argumentChannelsCountField, int32_t *windowFrameTypesField,
        int32_t *windowFrameStartTypesField, int32_t *windowFrameStartChannelsField, int32_t *windowFrameEndTypesField,
        int32_t *windowFrameEndChannelsField, const OperatorConfig &operatorConfig,
        WindowFunctionOptions *windowFunctionOptionsField = nullptr);

    Operator *CreateOperator() override;

    const DataTypes &GetSourceTypes() const
    {
        return sourceTypes;
    }

    int32_t GetTypesCount() const
    {
        return sourceTypes.GetSize();
    }

    int32_t *GetOutputCols() const
    {
        return const_cast<int32_t *>(outputCols.data());
    }

    int32_t GetOutputColsCount() const
    {
        return outputColsCount;
    }

    int32_t *GetWindowFunctionTypes() const
    {
        return const_cast<int32_t *>(windowFunctionTypes.data());
    }

    int32_t GetWindowFunctionCount() const
    {
        return windowFunctionCount;
    }

    int32_t *GetPartitionCols() const
    {
        return const_cast<int32_t *>(partitionCols.data());
    }

    int32_t GetPartitionCount() const
    {
        return partitionCount;
    }

    int32_t *GetPreGroupedCols() const
    {
        return const_cast<int32_t *>(preGroupedCols.data());
    }

    int32_t GetPreGroupedCount() const
    {
        return preGroupedCount;
    }

    int32_t *GetSortCols() const
    {
        return const_cast<int32_t *>(sortCols.data());
    }

    int32_t *GetSortAscendings() const
    {
        return const_cast<int32_t *>(sortAscendings.data());
    }

    int32_t *GetSortNullFirsts() const
    {
        return const_cast<int32_t *>(sortNullFirsts.data());
    }

    int32_t GetSortColCount() const
    {
        return sortColCount;
    }

    int32_t GetPreSortedChannelPrefix() const
    {
        return preSortedChannelPrefix;
    }

    int32_t GetExpectedPositions() const
    {
        return expectedPositions;
    }

    const DataTypes &GetAllTypes() const
    {
        return allTypes;
    }

    int32_t GetAllCount() const
    {
        return allTypes.GetSize();
    }

    int32_t *GetArgumentChannels() const
    {
        return const_cast<int32_t *>(argumentChannels.data());
    }

    int32_t GetArgumentChannelsCount() const
    {
        return argumentChannelsCount;
    }

    int32_t *GetWindowFrameTypes() const
    {
        return const_cast<int32_t *>(windowFrameTypes.data());
    }

    int32_t *GetWindowFrameStartTypes() const
    {
        return const_cast<int32_t *>(windowFrameStartTypes.data());
    }

    int32_t *GetWindowFrameStartChannels() const
    {
        return const_cast<int32_t *>(windowFrameStartChannels.data());
    }

    int32_t *GetWindowFrameEndTypes() const
    {
        return const_cast<int32_t *>(windowFrameEndTypes.data());
    }

    int32_t *GetWindowFrameEndChannels() const
    {
        return const_cast<int32_t *>(windowFrameEndChannels.data());
    }

    WindowFunctionOptions *GetWindowFunctionOptions() const
    {
        return const_cast<WindowFunctionOptions *>(windowFunctionOptions.data());
    }

    OmniStatus Init();

private:
    DataTypes sourceTypes;
    std::vector<int32_t> outputCols;
    int32_t outputColsCount;
    std::vector<int32_t> windowFunctionTypes;
    int32_t windowFunctionCount;
    std::vector<int32_t> partitionCols;
    int32_t partitionCount;
    std::vector<int32_t> preGroupedCols;
    int32_t preGroupedCount;
    std::vector<int32_t> sortCols;
    std::vector<int32_t> sortAscendings;
    std::vector<int32_t> sortNullFirsts;
    int32_t sortColCount;
    int32_t preSortedChannelPrefix;
    int32_t expectedPositions;
    DataTypes allTypes;
    std::vector<int32_t> argumentChannels;
    int32_t argumentChannelsCount;
    std::vector<int32_t> windowFrameTypes;
    std::vector<int32_t> windowFrameStartTypes;
    std::vector<int32_t> windowFrameStartChannels;
    std::vector<int32_t> windowFrameEndTypes;
    std::vector<int32_t> windowFrameEndChannels;
    std::vector<WindowFunctionOptions> windowFunctionOptions;
    OperatorConfig operatorConfig;
};

// a value copied out of a spilled row, the row itself is gone once the spill merger moves on
struct StreamValue {
    bool isNull = true;
    std::string data;
};

// an output row of lead waiting for the value of a following row
struct StreamLeadRow {
    int32_t outputRow;
    // the partition position of the target row, or the non-null count reaching it when nulls are ignored
    int64_t target;
    StreamValue defaultValue;
};

struct StreamFunctionState {
    // nth_value: rows (or non-null rows) seen; lead/lag ignoring nulls: non-null rows seen
    int64_t count = 0;
    int64_t nthOffset = 0;
    bool hasNthValue = false;
    StreamValue nthValue;
    // lag: the previous values (or previous non-null values) that can still be referenced
    std::deque<StreamValue> history;
    std::deque<StreamLeadRow> pendingRows;
};

class WindowOperator : public Operator {
public:
    WindowOperator(const type::DataTypes &sourceTypes, std::vector<int32_t> &outputCols, int32_t outputColsCount,
        std::vector<int32_t> &windowFunctionTypes, int32_t windowFunctionCount, std::vector<int32_t> &partitionCols,
        int32_t partitionCount, std::vector<int32_t> &preGroupedCols, int32_t preGroupedCount,
        std::vector<int32_t> &sortCols, std::vector<int32_t> &sortAscendings, std::vector<int32_t> &sortNullFirsts,
        int32_t sortColCount, int32_t preSortedChannelPrefix, int32_t expectedPositions,
        const type::DataTypes &allTypes, std::vector<int32_t> &argumentChannels, int32_t argumentChannelsCount,
        const std::vector<int32_t> &windowFrameTypes, const std::vector<int32_t> &windowFrameStartTypes,
        const std::vector<int32_t> &windowFrameStartChannels, const std::vector<int32_t> &windowFrameEndTypes,
        const std::vector<int32_t> &windowFrameEndChannels,
        const std::vector<WindowFunctionOptions> &windowFunctionOptions, const OperatorConfig &operatorConfig);

    ~WindowOperator() override;

    int32_t AddInput(omniruntime::vec::VectorBatch *vecBatch) override;
    int32_t GetOutput(omniruntime::vec::VectorBatch **outputVecBatch) override;

    OmniStatus Close() override;

    uint64_t GetSpilledBytes() override;

    void SortPagesIndexIfNecessary();
    void FinishPagesIndex();

    OmniStatus Init() override;

private:
    type::DataTypes sourceTypes;
    std::vector<type::DataTypePtr> outputTypes;
    int32_t typesCount;
    std::vector<int32_t> outputCols;
    int32_t outputColsCount;
    std::vector<int32_t> windowFunctionTypes;
    int32_t windowFunctionCount;
    std::vector<int32_t> partitionCols;
    int32_t partitionCount;
    std::vector<int32_t> preGroupedCols;
    int32_t preGroupedCount;
    std::vector<int32_t> originSortCols;
    int32_t originSortColCount;
    std::vector<int32_t> sortCols;
    std::vector<int32_t> sortAscendings;
    std::vector<int32_t> sortNullFirsts;
    int32_t sortColCount;
    int32_t preSortedChannelPrefix;
    int32_t expectedPositions;
    type::DataTypes allTypes;
    std::unique_ptr<PagesIndex> pagesIndex;
    omniruntime::vec::VectorBatch *pendingInput;
    std::unique_ptr<PagesHashStrategy> preGroupedPartitionHashStrategy = nullptr;
    std::unique_ptr<PagesHashStrategy> unGroupedPartitionHashStrategy = nullptr;
    std::unique_ptr<PagesHashStrategy> preSortedPartitionHashStrategy = nullptr;
    std::unique_ptr<PagesHashStrategy> peerGroupHashStrategy = nullptr;
    std::unique_ptr<VectorBatch> inputVecBatchForAgg = nullptr;
    std::unique_ptr<WindowPartition> partition;
    std::vector<std::unique_ptr<WindowFunction>> windowFunctions;
    std::vector<int32_t> argumentChannels;
    int32_t argumentChannelsCount;
    const std::vector<int32_t> &windowFrameTypes;
    const std::vector<int32_t> &windowFrameStartTypes;
    const std::vector<int32_t> &windowFrameStartChannels;
    const std::vector<int32_t> &windowFrameEndTypes;
    const std::vector<int32_t> &windowFrameEndChannels;
    const std::vector<WindowFunctionOptions> &windowFunctionOptions;
    OperatorConfig operatorConfig;
    bool isOverflowAsNull;

    void Initialization();
    void ProcessData(omniruntime::vec::VectorBatch *&outputVecBatch, int32_t rowCount);
    void ProcessDataFromDisk(omniruntime::vec::VectorBatch *&outputVecBatch, int32_t rowCount);
    void PrepareOutput();
    ErrorCode SpillToDisk();
    void GetOutputFromMemory(VectorBatch **outputVecBatch);
    void GetOutputFromDisk(VectorBatch **outputVecBatch);
    void Sort();
    void PaddingPartitionVecBatch(vec::VectorBatch *partitionVecBatch, int32_t rowIdx);
    void PaddingPartitionColumn(vec::BaseVector *partitionVector, int32_t rowIdx, int32_t colIdx);
    template <typename T> void PaddingPartitionVector(vec::BaseVector *groupedVector, int32_t rowIdx, int32_t colIdx);
    void WindowOperator::PaddingPartitionArrayVector(vec::BaseVector *groupedVector, int32_t rowIdx, int32_t colIdx);
    void WindowOperator::PaddingPartitionRowVector(vec::BaseVector *groupedVector, int32_t rowIdx, int32_t colIdx);
    bool ProcessNextWindowPartition();
    bool IsSamePartition(VectorBatch *lastBatch, int32_t lastIdx);
    bool IsSameValue(vec::BaseVector *lastVector, int32_t lastIdx, int32_t columnId);

    // stream the window functions over the sorted spill data without materializing the whole partition
    bool CanStreamFromDisk();
    bool CanStreamFunction(int32_t functionIdx);
    bool IsStreamPeerPending(int32_t functionIdx);
    void InitStreamOutput();
    vec::VectorBatch *GetStreamOutputFromDisk();
    void StartStreamPartition();
    void UpdateStreamGroupKey();
    bool IsSameStreamKey(const int32_t *cols, int32_t colCount);
    void ProcessStreamRow(vec::VectorBatch *outputVecBatch, int32_t rowIdx);
    void ProcessStreamLag(int32_t functionIdx, vec::BaseVector *column, int32_t rowIdx);
    void ProcessStreamLead(int32_t functionIdx, vec::BaseVector *column, int32_t rowIdx);
    void ProcessStreamNthValue(int32_t functionIdx, vec::BaseVector *column, int32_t rowIdx);
    void ProcessStreamNtile(int32_t functionIdx, vec::BaseVector *column, int32_t rowIdx);
    void FinishStreamPeerGroup(vec::VectorBatch *outputVecBatch, int32_t groupStart, int32_t groupEnd);
    void FinishStreamPartition(vec::VectorBatch *outputVecBatch);
    void ReadStreamValue(int32_t channel, StreamValue &value);
    void WriteStreamValue(int32_t functionIdx, vec::BaseVector *column, int32_t rowIdx, const StreamValue &value);
    std::vector<int32_t> GetStreamWrittenRowCounts(int32_t rowCount, int32_t peerGroupStart);
    int32_t GetStreamResolvedRowCount(int32_t rowCount);
    void CarryStreamRows(std::unique_ptr<vec::VectorBatch> &output, const DataTypes &dataTypes, int32_t carryStart,
        int32_t rowCount, int32_t capacity);

    bool hasPrepare = false;
    size_t totalRowCount = 0;
    size_t rowCountOutputted = 0;
    size_t maxRowCount;
    int finalOutputColsCount = 0;

    // for spill
    bool hasSpill = false;
    Spiller *spiller = nullptr;
    SpillMerger *spillMerger = nullptr;
    bool canInplaceSort = false;
    vec::VectorBatch *currentBatch = nullptr;
    int32_t currentRowIdx = 0;
    int32_t partitionRowCount = 0;
    int32_t partitionOutputted = 0;
    size_t maxRowCountPerVecBatch = 0;
    uint64_t spilledBytes = 0;

    // for stream output from disk
    bool isStreamOutput = false;
    bool hasStreamPeerPending = false;
    size_t spillRowCountRead = 0;
    bool hasStreamGroup = false;
    int64_t streamPartitionRowCount = 0;
    int64_t streamRank = 0;
    int64_t streamDenseRank = 0;
    // key values of the first row of the current peer group, indexed by source column
    std::vector<std::unique_ptr<vec::BaseVector>> streamGroupKeys;
    std::vector<StreamFunctionState> streamStates;
    // rows whose lead results are not known yet, returned with a later batch
    std::unique_ptr<vec::VectorBatch> streamCarryBatch;
    int32_t streamCarryRowCount = 0;
    int32_t streamCarryCapacity = 0;
};

int32_t FindGroupEnd(PagesIndex *pagesIndex, PagesHashStrategy *pagesHashStrategy, int32_t startPosition);
}
}
#endif