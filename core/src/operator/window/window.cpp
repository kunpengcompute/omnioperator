/*
 * @Copyright: Copyright (c) Huawei Technologies Co., Ltd. 2021-2024. All rights reserved.
 * @Description: window implementations
 */

#include "window.h"
#include <cmath>
#include <cstring>
#include "vector/unsafe_vector.h"
#include "lead_lag_function.h"

using namespace std;
using namespace omniruntime::vec;
namespace omniruntime {
namespace op {
const int MID_SEARCH_FACTOR = 2;
const int32_t STREAM_OUTPUT_CAPACITY_FACTOR = 2;

WindowOperatorFactory::WindowOperatorFactory(const DataTypes &sourceTypes, int32_t *outputCols, int32_t outputColsCount,
    int32_t *windowFunctionTypes, int32_t windowFunctionCount, int32_t *partitionCols, int32_t partitionCount,
    int32_t *preGroupedCols, int32_t preGroupedCount, int32_t *sortCols, int32_t *sortAscendings,
    int32_t *sortNullFirsts, int32_t sortColCount, int32_t preSortedChannelPrefix, int32_t expectedPositions,
    const DataTypes &allTypes, int32_t *argumentChannels, int32_t argumentChannelsCount, int32_t *windowFrameTypesField,
    int32_t *windowFrameStartTypesField, int32_t *windowFrameStartChannelsField, int32_t *windowFrameEndTypesField,
    int32_t *windowFrameEndChannelsField, const OperatorConfig &operatorConfig,
    WindowFunctionOptions *windowFunctionOptionsField)
    : sourceTypes(sourceTypes),
      outputColsCount(outputColsCount),
      windowFunctionCount(windowFunctionCount),
      partitionCount(partitionCount),
      preGroupedCount(preGroupedCount),
      sortColCount(sortColCount),
      preSortedChannelPrefix(preSortedChannelPrefix),
      expectedPositions(expectedPositions),
      allTypes(allTypes),
      argumentChannelsCount(argumentChannelsCount),
      operatorConfig(operatorConfig)
{
    this->outputCols.insert(this->outputCols.begin(), outputCols, outputCols + outputColsCount);
    this->windowFunctionTypes.insert(this->windowFunctionTypes.begin(), windowFunctionTypes,
        windowFunctionTypes + windowFunctionCount);
    this->partitionCols.insert(this->partitionCols.begin(), partitionCols, partitionCols + partitionCount);
    this->preGroupedCols.insert(this->preGroupedCols.begin(), preGroupedCols, preGroupedCols + preGroupedCount);
    this->sortCols.insert(this->sortCols.begin(), sortCols, sortCols + sortColCount);
    this->sortAscendings.insert(this->sortAscendings.begin(), sortAscendings, sortAscendings + sortColCount);
    this->sortNullFirsts.insert(this->sortNullFirsts.begin(), sortNullFirsts, sortNullFirsts + sortColCount);
    this->argumentChannels.insert(this->argumentChannels.begin(), argumentChannels,
        argumentChannels + argumentChannelsCount);
    this->windowFrameTypes.insert(this->windowFrameTypes.begin(), windowFrameTypesField,
        windowFrameTypesField + windowFunctionCount); // each windowFunction has one windowFrame
    this->windowFrameStartTypes.insert(this->windowFrameStartTypes.begin(), windowFrameStartTypesField,
        windowFrameStartTypesField + windowFunctionCount);
    this->windowFrameStartChannels.insert(this->windowFrameStartChannels.begin(), windowFrameStartChannelsField,
        windowFrameStartChannelsField + windowFunctionCount);
    this->windowFrameEndTypes.insert(this->windowFrameEndTypes.begin(), windowFrameEndTypesField,
        windowFrameEndTypesField + windowFunctionCount);
    this->windowFrameEndChannels.insert(this->windowFrameEndChannels.begin(), windowFrameEndChannelsField,
        windowFrameEndChannelsField + windowFunctionCount);
    if (windowFunctionOptionsField != nullptr) {
        this->windowFunctionOptions.insert(this->windowFunctionOptions.begin(), windowFunctionOptionsField,
            windowFunctionOptionsField + windowFunctionCount);
    } else {
        this->windowFunctionOptions.resize(windowFunctionCount);
        for (int32_t i = 0; i < windowFunctionCount; ++i) {
            if (this->windowFunctionTypes[i] == OMNI_WINDOW_TYPE_NTH_VALUE) {
                this->windowFunctionOptions[i].nthValueOffset = this->windowFrameStartChannels[i];
            }
        }
    }
}

OmniStatus WindowOperatorFactory::Init()
{
    return OMNI_STATUS_NORMAL;
}

WindowOperatorFactory::~WindowOperatorFactory() = default;

WindowOperatorFactory *WindowOperatorFactory::CreateWindowOperatorFactory(const DataTypes &sourceTypesField,
    int32_t *outputColsField, int32_t outputColsCountField, int32_t *windowFunctionTypesField,
    int32_t windowFunctionCountField, int32_t *partitionColsField, int32_t partitionCountField,
    int32_t *preGroupedColsField, int32_t preGroupedCountField, int32_t *sortColsField, int32_t *sortAscendingsField,
    int32_t *sortNullFirstsField, int32_t sortColCountField, int32_t preSortedChannelPrefixField,
    int32_t expectedPositionsField, const DataTypes &allTypesField, int32_t *argumentChannelsField,
    int32_t argumentChannelsCountField, int32_t *windowFrameTypesField, int32_t *windowFrameStartTypesField,
    int32_t *windowFrameStartChannelsField, int32_t *windowFrameEndTypesField, int32_t *windowFrameEndChannelsField,
    WindowFunctionOptions *windowFunctionOptionsField)
{
    OperatorConfig defaultConfig;
    auto operatorFactory = new WindowOperatorFactory(sourceTypesField, outputColsField, outputColsCountField,
        windowFunctionTypesField, windowFunctionCountField, partitionColsField, partitionCountField,
        preGroupedColsField, preGroupedCountField, sortColsField, sortAscendingsField, sortNullFirstsField,
        sortColCountField, preSortedChannelPrefixField, expectedPositionsField, allTypesField, argumentChannelsField,
        argumentChannelsCountField, windowFrameTypesField, windowFrameStartTypesField, windowFrameStartChannelsField,
        windowFrameEndTypesField, windowFrameEndChannelsField, defaultConfig, windowFunctionOptionsField);
    operatorFactory->Init();
    return operatorFactory;
}

WindowOperatorFactory *WindowOperatorFactory::CreateWindowOperatorFactory(const DataTypes &sourceTypesField,
    int32_t *outputColsField, int32_t outputColsCountField, int32_t *windowFunctionTypesField,
    int32_t windowFunctionCountField, int32_t *partitionColsField, int32_t partitionCountField,
    int32_t *preGroupedColsField, int32_t preGroupedCountField, int32_t *sortColsField, int32_t *sortAscendingsField,
    int32_t *sortNullFirstsField, int32_t sortColCountField, int32_t preSortedChannelPrefixField,
    int32_t expectedPositionsField, const DataTypes &allTypesField, int32_t *argumentChannelsField,
    int32_t argumentChannelsCountField, int32_t *windowFrameTypesField, int32_t *windowFrameStartTypesField,
    int32_t *windowFrameStartChannelsField, int32_t *windowFrameEndTypesField, int32_t *windowFrameEndChannelsField,
    const OperatorConfig &operatorConfig, WindowFunctionOptions *windowFunctionOptionsField)
{
    auto operatorFactory = new WindowOperatorFactory(sourceTypesField, outputColsField, outputColsCountField,
        windowFunctionTypesField, windowFunctionCountField, partitionColsField, partitionCountField,
        preGroupedColsField, preGroupedCountField, sortColsField, sortAscendingsField, sortNullFirstsField,
        sortColCountField, preSortedChannelPrefixField, expectedPositionsField, allTypesField, argumentChannelsField,
        argumentChannelsCountField, windowFrameTypesField, windowFrameStartTypesField, windowFrameStartChannelsField,
        windowFrameEndTypesField, windowFrameEndChannelsField, operatorConfig, windowFunctionOptionsField);
    operatorFactory->Init();
    return operatorFactory;
}

Operator *WindowOperatorFactory::CreateOperator()
{
    auto windowOperator = new WindowOperator(sourceTypes, outputCols, outputColsCount, windowFunctionTypes,
        windowFunctionCount, partitionCols, partitionCount, preGroupedCols, preGroupedCount, sortCols, sortAscendings,
        sortNullFirsts, sortColCount, preSortedChannelPrefix, expectedPositions, allTypes, argumentChannels,
        argumentChannelsCount, windowFrameTypes, windowFrameStartTypes, windowFrameStartChannels, windowFrameEndTypes,
        windowFrameEndChannels, windowFunctionOptions, operatorConfig);
    windowOperator->Init();
    return windowOperator;
}

WindowOperator::WindowOperator(const type::DataTypes &sourceTypes, std::vector<int32_t> &outputCols,
    int32_t outputColsCount, std::vector<int32_t> &windowFunctionTypes, int32_t windowFunctionCount,
    std::vector<int32_t> &partitionCols, int32_t partitionCount, std::vector<int32_t> &preGroupedCols,
    int32_t preGroupedCount, std::vector<int32_t> &sortCols, std::vector<int32_t> &sortAscendings,
    std::vector<int32_t> &sortNullFirsts, int32_t sortColCount, int32_t preSortedChannelPrefix,
    int32_t expectedPositions, const type::DataTypes &allTypes, std::vector<int32_t> &argumentChannels,
    int32_t argumentChannelsCount, const std::vector<int32_t> &windowFrameTypes,
    const std::vector<int32_t> &windowFrameStartTypes, const std::vector<int32_t> &windowFrameStartChannels,
    const std::vector<int32_t> &windowFrameEndTypes, const std::vector<int32_t> &windowFrameEndChannels,
    const std::vector<WindowFunctionOptions> &windowFunctionOptions, const OperatorConfig &operatorConfig)
    : sourceTypes(sourceTypes),
      typesCount(sourceTypes.GetSize()),
      outputCols(outputCols),
      outputColsCount(outputColsCount),
      windowFunctionTypes(windowFunctionTypes),
      windowFunctionCount(windowFunctionCount),
      partitionCols(partitionCols),
      partitionCount(partitionCount),
      preGroupedCols(preGroupedCols),
      preGroupedCount(preGroupedCount),
      originSortCols(sortCols),
      originSortColCount(sortColCount),
      sortColCount(sortColCount + partitionCount),
      preSortedChannelPrefix(preSortedChannelPrefix),
      expectedPositions(expectedPositions),
      allTypes(allTypes),
      pendingInput(nullptr),
      partition(nullptr),
      argumentChannels(argumentChannels),
      argumentChannelsCount(argumentChannelsCount),
      windowFrameTypes(windowFrameTypes),
      windowFrameStartTypes(windowFrameStartTypes),
      windowFrameStartChannels(windowFrameStartChannels),
      windowFrameEndTypes(windowFrameEndTypes),
      windowFrameEndChannels(windowFrameEndChannels),
      windowFunctionOptions(windowFunctionOptions),
      operatorConfig(operatorConfig)
{
    for (int32_t i = 0; i < partitionCount; i++) {
        this->sortCols.push_back(partitionCols[i]);
        this->sortAscendings.push_back(true);
        this->sortNullFirsts.push_back(false);
    }
    for (int32_t i = partitionCount; i < partitionCount + sortColCount; i++) {
        this->sortCols.push_back(sortCols[i - partitionCount]);
        this->sortAscendings.push_back(sortAscendings[i - partitionCount]);
        this->sortNullFirsts.push_back(sortNullFirsts[i - partitionCount]);
    }

    if (sourceTypes.GetSize() == 1 && sourceTypes.GetType(0)->GetId() != OMNI_VARCHAR &&
        sourceTypes.GetType(0)->GetId() != OMNI_CHAR && sourceTypes.GetType(0)->GetId() != OMNI_BOOLEAN) {
        canInplaceSort = true;
    }
    isOverflowAsNull = operatorConfig.GetOverflowConfig()->IsOverflowAsNull();
}

OmniStatus WindowOperator::Init()
{
    OmniStatus ret = OMNI_STATUS_NORMAL;
    pagesIndex = std::make_unique<PagesIndex>(sourceTypes);
    for (int32_t i = 0; i < windowFunctionCount; i++) {
        auto type = windowFunctionTypes[i];
        auto windowFrame = std::make_unique<WindowFrameInfo>(static_cast<FrameType>(windowFrameTypes[i]),
            static_cast<FrameBoundType>(windowFrameStartTypes[i]), windowFrameStartChannels[i],
            static_cast<FrameBoundType>(windowFrameEndTypes[i]), windowFrameEndChannels[i]);
        switch (type) {
            case OMNI_WINDOW_TYPE_ROW_NUMBER:
                windowFunctions.push_back(std::move(make_unique<RowNumberFunction>(std::move(windowFrame),
                    NoneDataType::Instance(), allTypes.GetType(sourceTypes.GetSize() + i))));
                break;
            case OMNI_WINDOW_TYPE_RANK:
                windowFunctions.push_back(std::move(make_unique<RankFunction>(std::move(windowFrame),
                    NoneDataType::Instance(), allTypes.GetType(sourceTypes.GetSize() + i))));
                break;
            case OMNI_WINDOW_TYPE_PERCENT_RANK:
                windowFunctions.push_back(std::move(make_unique<PercentRankFunction>(std::move(windowFrame),
                    NoneDataType::Instance(), allTypes.GetType(sourceTypes.GetSize() + i))));
                break;
            case OMNI_WINDOW_TYPE_CUME_DIST:
                windowFunctions.push_back(std::move(make_unique<CumeDistFunction>(std::move(windowFrame),
                    NoneDataType::Instance(), allTypes.GetType(sourceTypes.GetSize() + i))));
                break;
            case OMNI_WINDOW_TYPE_LEAD: {
                const auto &options = windowFunctionOptions[i];
                int64_t leadOffset = windowFrameStartChannels[i];
                int32_t leadDefaultChannel = windowFrameEndChannels[i];
                bool leadHasDefault = (leadDefaultChannel >= 0);
                windowFunctions.push_back(std::move(make_unique<LeadFunction>(std::move(windowFrame),
                    sourceTypes.GetType(argumentChannels[i]), allTypes.GetType(sourceTypes.GetSize() + i),
                    argumentChannels[i], leadOffset, leadHasDefault, leadDefaultChannel, options.IsIgnoreNulls())));
                break;
            }
            case OMNI_WINDOW_TYPE_LAG: {
                const auto &options = windowFunctionOptions[i];
                int64_t lagOffset = windowFrameStartChannels[i];
                int32_t lagDefaultChannel = windowFrameEndChannels[i];
                bool lagHasDefault = (lagDefaultChannel >= 0);
                windowFunctions.push_back(std::move(make_unique<LagFunction>(std::move(windowFrame),
                    sourceTypes.GetType(argumentChannels[i]), allTypes.GetType(sourceTypes.GetSize() + i),
                    argumentChannels[i], lagOffset, lagHasDefault, lagDefaultChannel, options.IsIgnoreNulls())));
                break;
            }
            // for aggregate function we use AggregateType
            case OMNI_AGGREGATION_TYPE_SUM:
            case OMNI_AGGREGATION_TYPE_COUNT_COLUMN:
            case OMNI_AGGREGATION_TYPE_AVG:
            case OMNI_AGGREGATION_TYPE_SAMP:
            case OMNI_AGGREGATION_TYPE_STD_POP:
            case OMNI_AGGREGATION_TYPE_VAR_SAMP:
            case OMNI_AGGREGATION_TYPE_VAR_POP:
            case OMNI_AGGREGATION_TYPE_MAX:
            case OMNI_AGGREGATION_TYPE_MIN:
            case OMNI_AGGREGATION_TYPE_FIRST_INCLUDENULL:
            case OMNI_AGGREGATION_TYPE_FIRST_IGNORENULL:
            case OMNI_AGGREGATION_TYPE_LAST_INCLUDENULL:
            case OMNI_AGGREGATION_TYPE_LAST_IGNORENULL:
                windowFunctions.push_back(std::move(make_unique<AggregateWindowFunction>(argumentChannels[i], type,
                    sourceTypes.GetType(argumentChannels[i]), allTypes.GetType(sourceTypes.GetSize() + i),
                    std::move(windowFrame), executionContext.get(), isOverflowAsNull)));
                break;
            case OMNI_AGGREGATION_TYPE_COUNT_ALL:
                windowFunctions.push_back(std::move(make_unique<CountAllWindowFunction>(std::move(windowFrame),
                    NoneDataType::Instance(), allTypes.GetType(sourceTypes.GetSize() + i))));
                break;
            case OMNI_WINDOW_TYPE_NTH_VALUE: {
                const auto &options = windowFunctionOptions[i];
                int64_t nthOffset = options.nthValueOffset;
                if (nthOffset < 1) {
                    nthOffset = 1;
                }
                windowFunctions.push_back(std::move(make_unique<NthValueFunction>(std::move(windowFrame),
                    sourceTypes.GetType(argumentChannels[i]), allTypes.GetType(sourceTypes.GetSize() + i),
                    argumentChannels[i], nthOffset, options.nthValueOffsetChannel, options.IsIgnoreNulls())));
                break;
            }
            case OMNI_WINDOW_TYPE_NTILE: {
                int32_t numBuckets = windowFrameStartChannels[i];
                if (numBuckets < 1) {
                    numBuckets = 1;
                }
                windowFunctions.push_back(std::move(make_unique<NtileFunction>(std::move(windowFrame),
                    NoneDataType::Instance(), allTypes.GetType(sourceTypes.GetSize() + i),
                    numBuckets)));
                break;
            }
            case OMNI_WINDOW_TYPE_DENSE_RANK:
                windowFunctions.push_back(std::move(make_unique<DenseRankFunction>(std::move(windowFrame),
                    NoneDataType::Instance(), allTypes.GetType(sourceTypes.GetSize() + i))));
                break;
            default:
                ret = OMNI_STATUS_ERROR;
                break;
        }
    }
    SetOperatorName(metricsNameWindow);
    return ret;
}

WindowOperator::~WindowOperator()
{
    delete pendingInput;
}

int32_t WindowOperator::AddInput(VectorBatch *vecBatch)
{
    auto rowCount = vecBatch->GetRowCount();
    if (rowCount <= 0) {
        VectorHelper::FreeVecBatch(vecBatch);
        ResetInputVecBatch();
        return 0;
    }
    UpdateAddInputInfo(rowCount);
    totalRowCount += rowCount;
    pagesIndex->AddVecBatch(vecBatch);
    ResetInputVecBatch();
    if (operatorConfig.GetSpillConfig()->NeedSpill(pagesIndex.get())) {
        auto result = SpillToDisk();
        pagesIndex->Clear();
        executionContext->GetArena()->Reset();
        if (result != ErrorCode::SUCCESS) {
            throw omniruntime::exception::OmniException(GetErrorCode(result), GetErrorMessage(result));
        }
    }
    return 0;
}

void WindowOperator::PrepareOutput()
{
    // first, build the final output col number according to the outputCols and additional cols created by the window
    int32_t allCount = allTypes.GetSize();
    int finalOutputCols[allCount];
    for (int32_t i = 0; i < outputColsCount; i++) {
        finalOutputCols[finalOutputColsCount] = outputCols[i];
        finalOutputColsCount++;
    }
    for (int32_t i = typesCount; i < allCount; i++) {
        finalOutputCols[finalOutputColsCount] = i;
        finalOutputColsCount++;
    }

    // next, get output
    maxRowCount = OperatorUtil::GetMaxRowCount(allTypes.Get(), finalOutputCols, finalOutputColsCount);

    outputTypes.reserve(finalOutputColsCount);
    for (int colIdx = 0; colIdx < finalOutputColsCount; ++colIdx) {
        outputTypes.push_back(allTypes.GetType(finalOutputCols[colIdx]));
    }

    if (spiller == nullptr) {
        Initialization();
        if (totalRowCount == 0) {
            return;
        }
        FinishPagesIndex();
    } else {
        maxRowCountPerVecBatch = OperatorUtil::GetMaxRowCount(sourceTypes.GetSize());
        InitStreamOutput();
    }
    inputVecBatchForAgg = make_unique<VectorBatch>(totalRowCount);
    inputVecBatchForAgg->ResizeVectorCount(1);
}

int32_t WindowOperator::GetOutput(VectorBatch **outputVecBatch)
{
    if (!noMoreInput_) {
        SetStatus(OMNI_STATUS_NORMAL);
        return 0;
    }
    // check whether the output is completed
    if (totalRowCount == 0 || totalRowCount == rowCountOutputted) {
        if (totalRowCount == 0 && noMoreInput_) {
            SetStatus(OMNI_STATUS_FINISHED);
            return 0;
        }
        totalRowCount = 0;
        rowCountOutputted = 0;
        hasPrepare = false;
        if (inputVecBatchForAgg != nullptr) {
            inputVecBatchForAgg->SetVector(0, nullptr);
        }
        pagesIndex->Clear();
        executionContext->GetArena()->Reset();
        UpdateGetOutputInfo(0);
        if (totalRowCount == 0) {
            SetStatus(OMNI_STATUS_NORMAL);
        } else {
            SetStatus(OMNI_STATUS_FINISHED);
        }
        return 0;
    }

    if (!hasPrepare) {
        PrepareOutput();
        hasPrepare = true;
    }

    if (hasSpill) {
        GetOutputFromDisk(outputVecBatch);
    } else {
        GetOutputFromMemory(outputVecBatch);
    }
    if (*outputVecBatch != nullptr) {
        UpdateGetOutputInfo((*outputVecBatch)->GetRowCount());
    } else {
        UpdateGetOutputInfo(0);
    }

    if (totalRowCount == rowCountOutputted) {
        totalRowCount = 0;
        rowCountOutputted = 0;
        hasPrepare = false;
        inputVecBatchForAgg->SetVector(0, nullptr);
        // reset
        spillRowCountRead = 0;
        hasStreamGroup = false;
        pagesIndex->Clear();
        executionContext->GetArena()->Reset();
        SetStatus(OMNI_STATUS_FINISHED);
    }

    return 0;
}

void WindowOperator::GetOutputFromMemory(VectorBatch **outputVecBatch)
{
    /*
     * First, new a vectorBatch dedicated to calling the agg interface with a single column;
     * Second, the vector in the vectorBatch is obtained from the AggregateWindowFunction::Accumulate with
     * argumentChannels.
     * This is mainly to avoid using location information to copy data and construct a continuous vectorBatch when
     * calling agg interface.
     */
    int32_t rowCount = static_cast<int32_t>(min(maxRowCount, totalRowCount - rowCountOutputted));
    auto output = std::make_unique<VectorBatch>(rowCount);
    auto outputPtr = output.get();
    DataTypes dataTypes(outputTypes);
    VectorHelper::AppendVectors(outputPtr, dataTypes, rowCount);

    try {
        ProcessData(outputPtr, rowCount);
    } catch (const OmniException &e) {
        // in ProcessData, WindowFunction may be throw exception:
        // when spark sum/avg decimal overflow, it will throw exception when
        // OverflowConfigId==OVERFLOW_CONFIG_EXCEPTION
        totalRowCount = 0;
        rowCountOutputted = 0;
        hasPrepare = false;
        inputVecBatchForAgg->SetVector(0, nullptr);
        pagesIndex->Clear();
        throw e;
    }

    *outputVecBatch = output.release();
    rowCountOutputted += rowCount;
}

void WindowOperator::ProcessData(VectorBatch *&outputVecBatch, int32_t rowCount)
{
    // build the output data with original input vecBatch, input data are not changed in window operator
    // we add extra columns of window result to the output vecBatch in window partition
    pagesIndex->GetOutput(outputCols.data(), outputColsCount, outputVecBatch, sourceTypes.GetIds(), rowCountOutputted,
        rowCount);

    for (int32_t j = 0; j < rowCount; j++) {
        if (partition == nullptr || !partition->HasNext()) {
            int32_t partitionStart = partition == nullptr ? 0 : partition->GetPartitionEnd();
            if (partitionStart >= pagesIndex->GetRowCount()) {
                partition = nullptr;
                break;
            }
            int32_t partitionEnd = FindGroupEnd(pagesIndex.get(), unGroupedPartitionHashStrategy.get(), partitionStart);
            partition = make_unique<WindowPartition>(sourceTypes, pagesIndex.get(), partitionStart, partitionEnd,
                outputCols.data(), outputColsCount, windowFunctions, peerGroupHashStrategy.get());
        }
        partition->ProcessNextRow(inputVecBatchForAgg.get(), outputVecBatch, j);
    }
}

void WindowOperator::Initialization()
{
    pagesIndex->Prepare();

    // right now we assume the pregroup and presort are null
    preGroupedPartitionHashStrategy = make_unique<PagesHashStrategy>(pagesIndex->GetColumns(), pagesIndex->GetTypes(),
        preGroupedCols.data(), preGroupedCount);
    unGroupedPartitionHashStrategy = make_unique<PagesHashStrategy>(pagesIndex->GetColumns(), pagesIndex->GetTypes(),
        partitionCols.data(), partitionCount);
    preSortedPartitionHashStrategy = make_unique<PagesHashStrategy>(pagesIndex->GetColumns(), pagesIndex->GetTypes(),
        preGroupedCols.data(), preGroupedCount);
    peerGroupHashStrategy = make_unique<PagesHashStrategy>(pagesIndex->GetColumns(), pagesIndex->GetTypes(),
        originSortCols.data(), originSortColCount);
}

void WindowOperator::FinishPagesIndex()
{
    SortPagesIndexIfNecessary();
}

void WindowOperator::SortPagesIndexIfNecessary()
{
    if (pagesIndex->GetRowCount() > 1 && sortColCount != 0) {
        int32_t startPosition = 0;
        auto positionCount = pagesIndex->GetRowCount();
        while (startPosition < positionCount) {
            int32_t endPosition = FindGroupEnd(pagesIndex.get(), preSortedPartitionHashStrategy.get(), startPosition);
            pagesIndex->Sort(sortCols.data(), sortAscendings.data(), sortNullFirsts.data(), sortColCount, startPosition,
                endPosition);
            startPosition = endPosition;
        }
    }
}

int32_t FindGroupEnd(PagesIndex *pagesIndex, PagesHashStrategy *pagesHashStrategy, int32_t startPosition)
{
    int32_t left = startPosition;
    int32_t right = pagesIndex->GetRowCount();

    while (left + 1 < right) {
        int32_t middle = left + (right - left) / MID_SEARCH_FACTOR;

        if (PositionEqualsPosition(pagesIndex, pagesHashStrategy, startPosition, middle)) {
            left = middle;
        } else {
            right = middle;
        }
    }

    return right;
}

OmniStatus WindowOperator::Close()
{
    if (inputVecBatchForAgg != nullptr) {
        inputVecBatchForAgg->SetVector(0, nullptr);
    }
    // delete spiller object when exception occurs
    if (spiller != nullptr) {
        spiller->RemoveSpillFiles();
    }
    delete spiller;
    spiller = nullptr;
    delete spillMerger;
    spillMerger = nullptr;

    // ensure free pagesIndex if exception occurs
    pagesIndex->Clear();
    UpdateCloseInfo();
    return OMNI_STATUS_NORMAL;
}

uint64_t WindowOperator::GetSpilledBytes()
{
    return spilledBytes;
}

ErrorCode WindowOperator::SpillToDisk()
{
    auto rowCount = pagesIndex->GetRowCount();
    if (rowCount <= 0) {
        return ErrorCode::SUCCESS;
    }

    if (spiller == nullptr) {
        auto spillConfig = operatorConfig.GetSpillConfig();
        OperatorConfig::CheckSpillConfig(spillConfig);
        size_t sortColsCount = sortCols.size();
        std::vector<SortOrder> sortOrders;
        for (size_t i = 0; i < sortColsCount; i++) {
            SortOrder sortOrder{ sortAscendings[i] == 1, sortNullFirsts[i] == 1 };
            sortOrders.emplace_back(sortOrder);
        }
        spiller = new Spiller(sourceTypes, sortCols, sortOrders, spillConfig->GetSpillPath(),
            spillConfig->GetMaxSpillBytes(), spillConfig->GetWriteBufferSize(), spillConfig->IsSpillCompressEnabled(),
            spillConfig->GetDiskReserveBytes());
        hasSpill = true;
    }

    Sort();

    LogDebug("Spill data to disk starting in window operator, rowCount=%lld\n", rowCount);
    auto result = spiller->Spill(pagesIndex.get(), canInplaceSort, false, this);
    UpdateSpillTimesInfo();
    LogDebug("Spill data to disk finished in window operator, rowCount=%lld\n", rowCount);
    return result;
}

void WindowOperator::Sort()
{
    if (canInplaceSort) {
        DYNAMIC_TYPE_DISPATCH(pagesIndex->PrepareInplaceSort, sourceTypes.GetType(0)->GetId(), sortNullFirsts[0]);
    } else {
        pagesIndex->Prepare();
    }

    int32_t positionCount = pagesIndex->GetRowCount();

    if (canInplaceSort) {
        pagesIndex->SortInplace(sortCols.data(), sortAscendings.data(), sortNullFirsts.data(), sortColCount, 0,
            positionCount);
    } else {
        pagesIndex->Sort(sortCols.data(), sortAscendings.data(), sortNullFirsts.data(), sortColCount, 0, positionCount);
    }
}

void WindowOperator::GetOutputFromDisk(VectorBatch **outputVecBatch)
{
    if (spillMerger == nullptr) {
        auto result = SpillToDisk();
        pagesIndex->Clear();
        spilledBytes = spiller->GetSpilledBytes();
        if (result != ErrorCode::SUCCESS) {
            throw omniruntime::exception::OmniException(GetErrorCode(result), GetErrorMessage(result));
        }
        auto spillFiles = spiller->FinishSpill();
        UpdateSpillFileInfo(spillFiles.size());
        spillMerger = spiller->CreateSpillMerger(spillFiles, spiller->isSpillCompressEnable());
        if (spillMerger == nullptr) {
            delete spiller;
            spiller = nullptr;
            throw omniruntime::exception::OmniException("SPILL_FAILED", "Create spill merger failed.");
        }
        delete spiller;
        spiller = nullptr;

        currentBatch = spillMerger->CurrentBatch();
        currentRowIdx = spillMerger->CurrentRowIndex();
    }

    try {
        if (isStreamOutput) {
            *outputVecBatch = GetStreamOutputFromDisk();
            return;
        }
        int32_t rowCount = min(maxRowCount, totalRowCount - rowCountOutputted);
        auto output = std::make_unique<VectorBatch>(rowCount);
        auto outputPtr = output.get();
        DataTypes dataTypes(outputTypes);
        VectorHelper::AppendVectors(outputPtr, dataTypes, rowCount);
        ProcessDataFromDisk(outputPtr, rowCount);
        *outputVecBatch = output.release();
    } catch (const OmniException &e) {
        // in ProcessData, WindowFunction may be throw exception:
        // when spark sum/avg decimal overflow, it will throw exception when
        // OverflowConfigId==OVERFLOW_CONFIG_EXCEPTION
        totalRowCount = 0;
        rowCountOutputted = 0;
        spillRowCountRead = 0;
        hasStreamGroup = false;
        streamCarryBatch = nullptr;
        hasPrepare = false;
        inputVecBatchForAgg->SetVector(0, nullptr);
        pagesIndex->Clear();
        throw e;
    }
}

void WindowOperator::ProcessDataFromDisk(VectorBatch *&outputVecBatch, int32_t rowCount)
{
    if (partition != nullptr && partition->HasNext()) {
        int32_t outputCount = min(partitionRowCount - partitionOutputted, rowCount);
        pagesIndex->GetOutput(outputCols.data(), outputColsCount, outputVecBatch, sourceTypes.GetIds(),
            partitionOutputted, outputCount);
    }

    for (int32_t i = 0; i < rowCount; i++) {
        if (partition == nullptr || !partition->HasNext()) {
            if (!ProcessNextWindowPartition()) {
                partition = nullptr;
                break;
            }
            inputVecBatchForAgg->SetVector(0, nullptr);
            inputVecBatchForAgg = make_unique<VectorBatch>(partitionRowCount);
            inputVecBatchForAgg->ResizeVectorCount(1);
            int32_t outputCount = min(partitionRowCount, rowCount - i);
            pagesIndex->GetOutput(outputCols.data(), outputColsCount, outputVecBatch, sourceTypes.GetIds(), 0,
                outputCount, i);
        }
        partition->ProcessNextRow(inputVecBatchForAgg.get(), outputVecBatch, i);
        rowCountOutputted++;
        partitionOutputted++;
    }
}

// keep the first rowCount rows without touching their null flags, VectorBatch::Resize resets them
static VectorBatch *TruncateVecBatch(VectorBatch *vecBatch, const DataTypes &dataTypes, int32_t rowCount)
{
    auto *result = new VectorBatch(rowCount);
    int32_t vectorCount = vecBatch->GetVectorCount();
    for (int32_t i = 0; i < vectorCount; i++) {
        auto vector = vecBatch->Get(i);
        auto typeId = vector->GetTypeId();
        if (typeId == OMNI_ARRAY || typeId == OMNI_ROW || typeId == OMNI_MAP) {
            // the size of the child vectors can not be shrunk, so copy the rows
            auto newVector = VectorHelper::CreateComplexVector(dataTypes.GetType(i).get(), rowCount);
            for (int32_t rowIdx = 0; rowIdx < rowCount; rowIdx++) {
                VectorHelper::CopyValue(vector, rowIdx, newVector, rowIdx);
            }
            result->Append(newVector);
            delete vector;
        } else {
            unsafe::UnsafeBaseVector::SetSize(vector, rowCount);
            result->Append(vector);
        }
    }
    vecBatch->ClearVectors();
    delete vecBatch;
    return result;
}

// copy the first rowCounts[i] rows of each column into a batch with a larger capacity
static VectorBatch *ExpandVecBatch(VectorBatch *vecBatch, const DataTypes &dataTypes,
    const std::vector<int32_t> &rowCounts, int32_t capacity)
{
    auto *result = new VectorBatch(capacity);
    VectorHelper::AppendVectors(result, dataTypes, capacity);
    int32_t vectorCount = vecBatch->GetVectorCount();
    for (int32_t i = 0; i < vectorCount; i++) {
        if (rowCounts[i] > 0) {
            VectorHelper::AppendVector(result->Get(i), 0, vecBatch->Get(i), rowCounts[i]);
        }
    }
    VectorHelper::FreeVecBatch(vecBatch);
    return result;
}

bool WindowOperator::ProcessNextWindowPartition()
{
    if (rowCountOutputted == totalRowCount) {
        return false;
    }

    pagesIndex->Clear();
    partitionRowCount = 0;
    partitionOutputted = 0;

    int32_t vecBatchRowCount = min(maxRowCountPerVecBatch, totalRowCount - rowCountOutputted);
    VectorBatch *partitionVecBatch = nullptr;
    int32_t rowIdx = 0;
    VectorBatch *lastVecBatch = nullptr;
    int32_t lastRowIdx = 0;

    while (lastVecBatch == nullptr || IsSamePartition(lastVecBatch, lastRowIdx)) {
        if (partitionVecBatch == nullptr) {
            partitionVecBatch = new VectorBatch(vecBatchRowCount);
            VectorHelper::AppendVectors(partitionVecBatch, sourceTypes, vecBatchRowCount);
        }
        PaddingPartitionVecBatch(partitionVecBatch, rowIdx);

        lastVecBatch = partitionVecBatch;
        lastRowIdx = rowIdx;
        rowIdx++;
        partitionRowCount++;

        // the batch is owned by pagesIndex from now on, lastVecBatch is still valid
        if (rowIdx == vecBatchRowCount) {
            pagesIndex->AddVecBatch(partitionVecBatch);
            partitionVecBatch = nullptr;
            rowIdx = 0;
        }

        if (rowCountOutputted + partitionRowCount == totalRowCount) {
            break;
        }

        spillMerger->Pop();
        currentBatch = spillMerger->CurrentBatch();
        currentRowIdx = spillMerger->CurrentRowIndex();
    }

    if (partitionVecBatch != nullptr) {
        pagesIndex->AddVecBatch(TruncateVecBatch(partitionVecBatch, sourceTypes, rowIdx));
    }

    pagesIndex->Prepare();
    peerGroupHashStrategy = make_unique<PagesHashStrategy>(pagesIndex->GetColumns(), pagesIndex->GetTypes(),
        originSortCols.data(), originSortColCount);

    inputVecBatchForAgg->SetVector(0, nullptr);
    inputVecBatchForAgg = make_unique<VectorBatch>(totalRowCount);
    inputVecBatchForAgg->ResizeVectorCount(1);

    partition = make_unique<WindowPartition>(sourceTypes, pagesIndex.get(), 0, partitionRowCount, outputCols.data(),
        outputColsCount, windowFunctions, peerGroupHashStrategy.get());

    return true;
}

static bool IsStreamSupportedType(type::DataTypeId typeId)
{
    switch (typeId) {
        case OMNI_BYTE:
        case OMNI_INT:
        case OMNI_DATE32:
        case OMNI_LONG:
        case OMNI_DECIMAL64:
        case OMNI_TIMESTAMP:
        case OMNI_DOUBLE:
        case OMNI_FLOAT:
        case OMNI_BOOLEAN:
        case OMNI_SHORT:
        case OMNI_DECIMAL128:
        case OMNI_VARCHAR:
        case OMNI_CHAR:
            return true;
        default:
            return false;
    }
}

static bool IsStreamOffsetType(type::DataTypeId typeId)
{
    return typeId == OMNI_BYTE || typeId == OMNI_SHORT || typeId == OMNI_INT || typeId == OMNI_LONG;
}

static bool IsAggregateFunction(int32_t functionType)
{
    switch (functionType) {
        case OMNI_AGGREGATION_TYPE_SUM:
        case OMNI_AGGREGATION_TYPE_COUNT_COLUMN:
        case OMNI_AGGREGATION_TYPE_AVG:
        case OMNI_AGGREGATION_TYPE_SAMP:
        case OMNI_AGGREGATION_TYPE_STD_POP:
        case OMNI_AGGREGATION_TYPE_VAR_SAMP:
        case OMNI_AGGREGATION_TYPE_VAR_POP:
        case OMNI_AGGREGATION_TYPE_MAX:
        case OMNI_AGGREGATION_TYPE_MIN:
        case OMNI_AGGREGATION_TYPE_FIRST_INCLUDENULL:
        case OMNI_AGGREGATION_TYPE_FIRST_IGNORENULL:
        case OMNI_AGGREGATION_TYPE_LAST_INCLUDENULL:
        case OMNI_AGGREGATION_TYPE_LAST_IGNORENULL:
            return true;
        default:
            return false;
    }
}

bool WindowOperator::CanStreamFromDisk()
{
    for (int32_t i = 0; i < outputColsCount; i++) {
        if (!IsStreamSupportedType(sourceTypes.GetType(outputCols[i])->GetId())) {
            return false;
        }
    }
    for (int32_t i = 0; i < partitionCount; i++) {
        if (!IsStreamSupportedType(sourceTypes.GetType(partitionCols[i])->GetId())) {
            return false;
        }
    }
    for (int32_t i = 0; i < originSortColCount; i++) {
        if (!IsStreamSupportedType(sourceTypes.GetType(originSortCols[i])->GetId())) {
            return false;
        }
    }
    for (int32_t i = 0; i < windowFunctionCount; i++) {
        if (!IsStreamSupportedType(allTypes.GetType(typesCount + i)->GetId()) || !CanStreamFunction(i)) {
            return false;
        }
    }
    return true;
}

bool WindowOperator::CanStreamFunction(int32_t functionIdx)
{
    auto functionType = windowFunctionTypes[functionIdx];
    auto outputTypeId = allTypes.GetType(typesCount + functionIdx)->GetId();
    // the value of a row is copied to the output as is
    auto isOutputType = [this, outputTypeId](int32_t channel) {
        return sourceTypes.GetType(channel)->GetId() == outputTypeId;
    };
    switch (functionType) {
        case OMNI_WINDOW_TYPE_ROW_NUMBER:
        case OMNI_WINDOW_TYPE_RANK:
        case OMNI_WINDOW_TYPE_DENSE_RANK:
            return true;
        case OMNI_WINDOW_TYPE_PERCENT_RANK:
        case OMNI_WINDOW_TYPE_CUME_DIST:
        case OMNI_WINDOW_TYPE_NTILE:
            // they need the partition size, which is only known up front when all rows are in one partition
            return partitionCount == 0;
        case OMNI_WINDOW_TYPE_LEAD: {
            auto function = static_cast<LeadFunction *>(windowFunctions[functionIdx].get());
            auto defaultChannel = function->GetDefaultValueChannel();
            return isOutputType(function->GetValueChannel()) && (defaultChannel < 0 || isOutputType(defaultChannel));
        }
        case OMNI_WINDOW_TYPE_LAG: {
            auto function = static_cast<LagFunction *>(windowFunctions[functionIdx].get());
            auto defaultChannel = function->GetDefaultValueChannel();
            return isOutputType(function->GetValueChannel()) && (defaultChannel < 0 || isOutputType(defaultChannel));
        }
        case OMNI_WINDOW_TYPE_NTH_VALUE: {
            auto function = static_cast<NthValueFunction *>(windowFunctions[functionIdx].get());
            auto offsetChannel = function->GetOffsetChannel();
            if (!isOutputType(function->GetValueChannel()) ||
                (offsetChannel >= 0 && !IsStreamOffsetType(sourceTypes.GetType(offsetChannel)->GetId()))) {
                return false;
            }
            break;
        }
        case OMNI_AGGREGATION_TYPE_COUNT_ALL:
            break;
        default:
            if (!IsAggregateFunction(functionType)) {
                return false;
            }
            break;
    }
    // only a frame growing from the partition start can be computed row by row
    if (windowFrameStartTypes[functionIdx] != OMNI_FRAME_BOUND_UNBOUNDED_PRECEDING ||
        windowFrameEndTypes[functionIdx] != OMNI_FRAME_BOUND_CURRENT_ROW) {
        return false;
    }
    // without order by, the range frame of every row is the whole partition
    return windowFrameTypes[functionIdx] != OMNI_FRAME_TYPE_RANGE || originSortColCount > 0;
}

// whether the result depends on the rows of the whole peer group, so it is written when the peer group ends
bool WindowOperator::IsStreamPeerPending(int32_t functionIdx)
{
    switch (windowFunctionTypes[functionIdx]) {
        case OMNI_WINDOW_TYPE_CUME_DIST:
            return true;
        case OMNI_WINDOW_TYPE_ROW_NUMBER:
        case OMNI_WINDOW_TYPE_RANK:
        case OMNI_WINDOW_TYPE_DENSE_RANK:
        case OMNI_WINDOW_TYPE_PERCENT_RANK:
        case OMNI_WINDOW_TYPE_NTILE:
        case OMNI_WINDOW_TYPE_LEAD:
        case OMNI_WINDOW_TYPE_LAG:
            return false;
        default:
            return windowFrameTypes[functionIdx] == OMNI_FRAME_TYPE_RANGE;
    }
}

void WindowOperator::InitStreamOutput()
{
    isStreamOutput = CanStreamFromDisk();
    if (!isStreamOutput) {
        return;
    }
    hasStreamPeerPending = false;
    for (int32_t i = 0; i < windowFunctionCount; i++) {
        if (IsStreamPeerPending(i)) {
            hasStreamPeerPending = true;
        }
    }
    streamStates.clear();
    streamStates.resize(windowFunctionCount);
    streamCarryBatch = nullptr;
    streamCarryRowCount = 0;
    streamGroupKeys.clear();
    streamGroupKeys.resize(typesCount);
    auto createKey = [this](int32_t columnId) {
        if (streamGroupKeys[columnId] == nullptr) {
            streamGroupKeys[columnId].reset(
                VectorHelper::CreateComplexVector(sourceTypes.GetType(columnId).get(), 1));
        }
    };
    for (int32_t i = 0; i < partitionCount; i++) {
        createKey(partitionCols[i]);
    }
    for (int32_t i = 0; i < originSortColCount; i++) {
        createKey(originSortCols[i]);
    }
}

/*
 * The spill data is sorted by partition and order by columns, so the window functions are computed row by row
 * while reading. Peer group results (range frame, cume_dist) are filled when the peer group ends, and a batch is
 * only returned at a peer group boundary. Lead results are filled when the following rows arrive, and the rows
 * still waiting are moved to the next batch. So the memory used is about one output batch (plus one peer group or
 * the lead offset rows), not the partition.
 */
VectorBatch *WindowOperator::GetStreamOutputFromDisk()
{
    auto targetRowCount = static_cast<int32_t>(maxRowCount);
    DataTypes dataTypes(outputTypes);
    std::unique_ptr<VectorBatch> output;
    int32_t capacity;
    int32_t rowCount;
    if (streamCarryBatch != nullptr) {
        output = std::move(streamCarryBatch);
        capacity = streamCarryCapacity;
        rowCount = streamCarryRowCount;
    } else {
        capacity = targetRowCount * STREAM_OUTPUT_CAPACITY_FACTOR;
        output = std::make_unique<VectorBatch>(capacity);
        VectorHelper::AppendVectors(output.get(), dataTypes, capacity);
        rowCount = 0;
    }

    int32_t peerGroupStart = rowCount;
    while (spillRowCountRead < totalRowCount) {
        bool isNewPartition = !hasStreamGroup || !IsSameStreamKey(partitionCols.data(), partitionCount);
        bool isNewPeerGroup = isNewPartition || !IsSameStreamKey(originSortCols.data(), originSortColCount);
        if (isNewPeerGroup) {
            FinishStreamPeerGroup(output.get(), peerGroupStart, rowCount);
        }
        if (isNewPartition) {
            FinishStreamPartition(output.get());
        }
        // rows of an unfinished peer group can not be returned while a peer group result is pending
        if ((isNewPeerGroup || !hasStreamPeerPending) && GetStreamResolvedRowCount(rowCount) >= targetRowCount) {
            break;
        }
        if (isNewPeerGroup) {
            if (isNewPartition) {
                StartStreamPartition();
            }
            UpdateStreamGroupKey();
            hasStreamGroup = true;
            peerGroupStart = rowCount;
            streamRank = streamPartitionRowCount + 1;
            streamDenseRank++;
        }

        // a peer group larger than the batch has to be kept in memory until it ends
        if (rowCount == capacity) {
            auto rowCounts = GetStreamWrittenRowCounts(rowCount, peerGroupStart);
            capacity *= STREAM_OUTPUT_CAPACITY_FACTOR;
            output.reset(ExpandVecBatch(output.release(), dataTypes, rowCounts, capacity));
        }
        ProcessStreamRow(output.get(), rowCount);
        rowCount++;

        spillRowCountRead++;
        if (spillRowCountRead < totalRowCount) {
            spillMerger->Pop();
            currentBatch = spillMerger->CurrentBatch();
            currentRowIdx = spillMerger->CurrentRowIndex();
        }
    }
    if (spillRowCountRead == totalRowCount) {
        FinishStreamPeerGroup(output.get(), peerGroupStart, rowCount);
        FinishStreamPartition(output.get());
    }

    int32_t resolvedRowCount = GetStreamResolvedRowCount(rowCount);
    if (resolvedRowCount < rowCount) {
        CarryStreamRows(output, dataTypes, resolvedRowCount, rowCount, capacity);
    }
    rowCountOutputted += resolvedRowCount;
    if (resolvedRowCount == capacity) {
        return output.release();
    }
    return TruncateVecBatch(output.release(), dataTypes, resolvedRowCount);
}

// the rows written in each output column, the others are filled later
std::vector<int32_t> WindowOperator::GetStreamWrittenRowCounts(int32_t rowCount, int32_t peerGroupStart)
{
    std::vector<int32_t> rowCounts(outputColsCount + windowFunctionCount, rowCount);
    for (int32_t i = 0; i < windowFunctionCount; i++) {
        const auto &pendingRows = streamStates[i].pendingRows;
        if (IsStreamPeerPending(i)) {
            rowCounts[outputColsCount + i] = peerGroupStart;
        } else if (!pendingRows.empty()) {
            rowCounts[outputColsCount + i] = pendingRows.front().outputRow;
        }
    }
    return rowCounts;
}

// rows before the first row waiting for lead can be returned
int32_t WindowOperator::GetStreamResolvedRowCount(int32_t rowCount)
{
    int32_t resolvedRowCount = rowCount;
    for (const auto &state : streamStates) {
        if (!state.pendingRows.empty()) {
            resolvedRowCount = std::min(resolvedRowCount, state.pendingRows.front().outputRow);
        }
    }
    return resolvedRowCount;
}

// move rows [carryStart, rowCount) into a new batch kept for the next output, varchar columns can only be written
// in increasing row order, so the unwritten tail of each column is left for the pending results
void WindowOperator::CarryStreamRows(std::unique_ptr<VectorBatch> &output, const DataTypes &dataTypes,
    int32_t carryStart, int32_t rowCount, int32_t capacity)
{
    auto rowCounts = GetStreamWrittenRowCounts(rowCount, rowCount);
    auto carryBatch = std::make_unique<VectorBatch>(capacity);
    VectorHelper::AppendVectors(carryBatch.get(), dataTypes, capacity);
    int32_t vectorCount = output->GetVectorCount();
    for (int32_t i = 0; i < vectorCount; i++) {
        int32_t carryCount = rowCounts[i] - carryStart;
        if (carryCount > 0) {
            auto slice = VectorHelper::SliceVector(output->Get(i), carryStart, carryCount);
            VectorHelper::AppendVector(carryBatch->Get(i), 0, slice, carryCount);
            delete slice;
        }
    }
    for (auto &state : streamStates) {
        for (auto &pendingRow : state.pendingRows) {
            pendingRow.outputRow -= carryStart;
        }
    }
    streamCarryBatch = std::move(carryBatch);
    streamCarryRowCount = rowCount - carryStart;
    streamCarryCapacity = capacity;
}

void WindowOperator::StartStreamPartition()
{
    streamPartitionRowCount = 0;
    streamRank = 0;
    streamDenseRank = 0;
    for (int32_t i = 0; i < windowFunctionCount; i++) {
        if (IsAggregateFunction(windowFunctionTypes[i])) {
            static_cast<AggregateWindowFunction *>(windowFunctions[i].get())->StreamReset();
        }
        auto &state = streamStates[i];
        state.count = 0;
        state.nthOffset = 0;
        state.hasNthValue = false;
        state.history.clear();
    }
}

void WindowOperator::UpdateStreamGroupKey()
{
    auto updateKey = [this](int32_t columnId) {
        auto keyVector = streamGroupKeys[columnId].get();
        keyVector->SetNotNull(0);
        PaddingPartitionColumn(keyVector, 0, columnId);
    };
    for (int32_t i = 0; i < partitionCount; i++) {
        updateKey(partitionCols[i]);
    }
    for (int32_t i = 0; i < originSortColCount; i++) {
        updateKey(originSortCols[i]);
    }
}

bool WindowOperator::IsSameStreamKey(const int32_t *cols, int32_t colCount)
{
    for (int32_t i = 0; i < colCount; i++) {
        if (!IsSameValue(streamGroupKeys[cols[i]].get(), 0, cols[i])) {
            return false;
        }
    }
    return true;
}

void WindowOperator::ProcessStreamRow(VectorBatch *outputVecBatch, int32_t rowIdx)
{
    for (int32_t i = 0; i < outputColsCount; i++) {
        PaddingPartitionColumn(outputVecBatch->Get(i), rowIdx, outputCols[i]);
    }

    streamPartitionRowCount++;
    for (int32_t i = 0; i < windowFunctionCount; i++) {
        auto column = outputVecBatch->Get(outputColsCount + i);
        bool isRowsFrame = windowFrameTypes[i] == OMNI_FRAME_TYPE_ROWS;
        switch (windowFunctionTypes[i]) {
            case OMNI_WINDOW_TYPE_ROW_NUMBER:
                VectorHelper::SetValue(column, rowIdx, &streamPartitionRowCount);
                break;
            case OMNI_WINDOW_TYPE_RANK:
                VectorHelper::SetValue(column, rowIdx, &streamRank);
                break;
            case OMNI_WINDOW_TYPE_DENSE_RANK:
                VectorHelper::SetValue(column, rowIdx, &streamDenseRank);
                break;
            case OMNI_WINDOW_TYPE_PERCENT_RANK: {
                // there is no partition by, so the partition is the whole input
                auto partitionSize = static_cast<int64_t>(totalRowCount);
                double percentRank = partitionSize == 1 ? 0.0 :
                    static_cast<double>(streamRank - 1) / static_cast<double>(partitionSize - 1);
                VectorHelper::SetValue(column, rowIdx, &percentRank);
                break;
            }
            case OMNI_WINDOW_TYPE_CUME_DIST:
                break;
            case OMNI_WINDOW_TYPE_NTILE:
                ProcessStreamNtile(i, column, rowIdx);
                break;
            case OMNI_WINDOW_TYPE_LAG:
                ProcessStreamLag(i, column, rowIdx);
                break;
            case OMNI_WINDOW_TYPE_LEAD:
                ProcessStreamLead(i, column, rowIdx);
                break;
            case OMNI_WINDOW_TYPE_NTH_VALUE:
                ProcessStreamNthValue(i, column, rowIdx);
                break;
            case OMNI_AGGREGATION_TYPE_COUNT_ALL:
                if (isRowsFrame) {
                    VectorHelper::SetValue(column, rowIdx, &streamPartitionRowCount);
                }
                break;
            default: {
                auto function = static_cast<AggregateWindowFunction *>(windowFunctions[i].get());
                auto argumentVector = currentBatch->Get(function->GetArgumentChannel());
                function->StreamAccumulate(inputVecBatchForAgg.get(), argumentVector, currentRowIdx);
                if (isRowsFrame) {
                    function->StreamEvaluate(column, rowIdx);
                }
                break;
            }
        }
    }
}

void WindowOperator::ProcessStreamNtile(int32_t functionIdx, BaseVector *column, int32_t rowIdx)
{
    auto numBuckets = static_cast<int64_t>(
        static_cast<NtileFunction *>(windowFunctions[functionIdx].get())->GetNumBuckets());
    if (numBuckets <= 0) {
        VectorHelper::SetNull(column, rowIdx);
        return;
    }
    // there is no partition by, so the partition is the whole input
    auto partitionSize = static_cast<int64_t>(totalRowCount);
    int64_t position = streamPartitionRowCount - 1;
    int64_t bucket;
    if (numBuckets >= partitionSize) {
        bucket = position + 1;
    } else {
        int64_t rowsPerBucket = partitionSize / numBuckets;
        int64_t bucketsWithExtraRow = partitionSize % numBuckets;
        if (position < bucketsWithExtraRow * (rowsPerBucket + 1)) {
            bucket = position / (rowsPerBucket + 1) + 1;
        } else {
            bucket = (position - bucketsWithExtraRow) / rowsPerBucket + 1;
        }
    }
    VectorHelper::SetValue(column, rowIdx, &bucket);
}

void WindowOperator::ProcessStreamLag(int32_t functionIdx, BaseVector *column, int32_t rowIdx)
{
    auto function = static_cast<LagFunction *>(windowFunctions[functionIdx].get());
    auto &history = streamStates[functionIdx].history;
    int64_t offset = function->GetOffset();
    StreamValue current;
    ReadStreamValue(function->GetValueChannel(), current);
    if (offset == 0) {
        WriteStreamValue(functionIdx, column, rowIdx, current);
        return;
    }
    if (offset < 0 || offset >= static_cast<int64_t>(totalRowCount)) {
        StreamValue defaultValue;
        ReadStreamValue(function->GetDefaultValueChannel(), defaultValue);
        WriteStreamValue(functionIdx, column, rowIdx, defaultValue);
        return;
    }

    // history holds the previous offset values (non-null values when nulls are ignored)
    if (static_cast<int64_t>(history.size()) == offset) {
        WriteStreamValue(functionIdx, column, rowIdx, history.front());
    } else {
        StreamValue defaultValue;
        ReadStreamValue(function->GetDefaultValueChannel(), defaultValue);
        WriteStreamValue(functionIdx, column, rowIdx, defaultValue);
    }
    if (!function->IsIgnoreNulls() || !current.isNull) {
        history.push_back(std::move(current));
        if (static_cast<int64_t>(history.size()) > offset) {
            history.pop_front();
        }
    }
}

void WindowOperator::ProcessStreamLead(int32_t functionIdx, BaseVector *column, int32_t rowIdx)
{
    auto function = static_cast<LeadFunction *>(windowFunctions[functionIdx].get());
    auto &state = streamStates[functionIdx];
    int64_t offset = function->GetOffset();
    StreamValue current;
    ReadStreamValue(function->GetValueChannel(), current);
    if (offset == 0) {
        WriteStreamValue(functionIdx, column, rowIdx, current);
        return;
    }
    StreamValue defaultValue;
    ReadStreamValue(function->GetDefaultValueChannel(), defaultValue);
    if (offset < 0 || offset >= static_cast<int64_t>(totalRowCount)) {
        WriteStreamValue(functionIdx, column, rowIdx, defaultValue);
        return;
    }

    // the current row is the target of the earlier rows waiting for it
    bool ignoreNulls = function->IsIgnoreNulls();
    int64_t position = streamPartitionRowCount - 1;
    if (ignoreNulls && !current.isNull) {
        state.count++;
    }
    if (!ignoreNulls || !current.isNull) {
        int64_t reached = ignoreNulls ? state.count : position;
        auto &pendingRows = state.pendingRows;
        while (!pendingRows.empty() && pendingRows.front().target == reached) {
            WriteStreamValue(functionIdx, column, pendingRows.front().outputRow, current);
            pendingRows.pop_front();
        }
    }
    int64_t target = (ignoreNulls ? state.count : position) + offset;
    state.pendingRows.push_back(StreamLeadRow{ rowIdx, target, std::move(defaultValue) });
}

void WindowOperator::ProcessStreamNthValue(int32_t functionIdx, BaseVector *column, int32_t rowIdx)
{
    auto function = static_cast<NthValueFunction *>(windowFunctions[functionIdx].get());
    auto &state = streamStates[functionIdx];
    if (streamPartitionRowCount == 1) {
        // the offset of nth_value is a constant in Spark, so it is taken from the first row of the partition
        auto offsetChannel = function->GetOffsetChannel();
        state.nthOffset = offsetChannel < 0 ? function->GetOffset() : 0;
        auto offsetVector = offsetChannel < 0 ? nullptr : currentBatch->Get(offsetChannel);
        if (offsetVector != nullptr && !offsetVector->IsNull(currentRowIdx)) {
            switch (sourceTypes.GetType(offsetChannel)->GetId()) {
                case OMNI_BYTE:
                    state.nthOffset = VectorHelper::GetFlatValue<OMNI_BYTE>(offsetVector, currentRowIdx);
                    break;
                case OMNI_SHORT:
                    state.nthOffset = VectorHelper::GetFlatValue<OMNI_SHORT>(offsetVector, currentRowIdx);
                    break;
                case OMNI_INT:
                    state.nthOffset = VectorHelper::GetFlatValue<OMNI_INT>(offsetVector, currentRowIdx);
                    break;
                default:
                    state.nthOffset = VectorHelper::GetFlatValue<OMNI_LONG>(offsetVector, currentRowIdx);
                    break;
            }
        }
    }
    if (!state.hasNthValue && state.nthOffset >= 1) {
        StreamValue current;
        ReadStreamValue(function->GetValueChannel(), current);
        if ((!function->IsIgnoreNulls() || !current.isNull) && ++state.count == state.nthOffset) {
            state.nthValue = std::move(current);
            state.hasNthValue = true;
        }
    }
    if (windowFrameTypes[functionIdx] == OMNI_FRAME_TYPE_ROWS) {
        if (state.hasNthValue) {
            WriteStreamValue(functionIdx, column, rowIdx, state.nthValue);
        } else {
            VectorHelper::SetNull(column, rowIdx);
        }
    }
}

void WindowOperator::FinishStreamPeerGroup(VectorBatch *outputVecBatch, int32_t groupStart, int32_t groupEnd)
{
    for (int32_t i = 0; i < windowFunctionCount; i++) {
        if (!IsStreamPeerPending(i)) {
            continue;
        }
        auto column = outputVecBatch->Get(outputColsCount + i);
        switch (windowFunctionTypes[i]) {
            case OMNI_AGGREGATION_TYPE_COUNT_ALL:
                for (int32_t rowIdx = groupStart; rowIdx < groupEnd; rowIdx++) {
                    VectorHelper::SetValue(column, rowIdx, &streamPartitionRowCount);
                }
                break;
            case OMNI_WINDOW_TYPE_CUME_DIST: {
                // there is no partition by, so the partition is the whole input
                double cumeDist = static_cast<double>(streamPartitionRowCount) / static_cast<double>(totalRowCount);
                for (int32_t rowIdx = groupStart; rowIdx < groupEnd; rowIdx++) {
                    VectorHelper::SetValue(column, rowIdx, &cumeDist);
                }
                break;
            }
            case OMNI_WINDOW_TYPE_NTH_VALUE: {
                const auto &state = streamStates[i];
                for (int32_t rowIdx = groupStart; rowIdx < groupEnd; rowIdx++) {
                    if (state.hasNthValue) {
                        WriteStreamValue(i, column, rowIdx, state.nthValue);
                    } else {
                        VectorHelper::SetNull(column, rowIdx);
                    }
                }
                break;
            }
            default: {
                auto function = static_cast<AggregateWindowFunction *>(windowFunctions[i].get());
                for (int32_t rowIdx = groupStart; rowIdx < groupEnd; rowIdx++) {
                    function->StreamEvaluate(column, rowIdx);
                }
                break;
            }
        }
    }
}

// the rows of the ended partition still waiting for lead get the default value
void WindowOperator::FinishStreamPartition(VectorBatch *outputVecBatch)
{
    for (int32_t i = 0; i < windowFunctionCount; i++) {
        auto &pendingRows = streamStates[i].pendingRows;
        auto column = outputVecBatch->Get(outputColsCount + i);
        for (const auto &pendingRow : pendingRows) {
            WriteStreamValue(i, column, pendingRow.outputRow, pendingRow.defaultValue);
        }
        pendingRows.clear();
    }
}

template <type::DataTypeId typeId>
static void CopyToStreamValue(BaseVector *vector, int32_t rowIdx, StreamValue *value)
{
    using T = typename type::NativeType<typeId>::type;
    auto data = VectorHelper::GetFlatValue<typeId>(vector, rowIdx);
    if constexpr (std::is_same_v<T, std::string_view>) {
        value->data.assign(data.data(), data.size());
    } else {
        value->data.assign(reinterpret_cast<const char *>(&data), sizeof(T));
    }
}

template <type::DataTypeId typeId>
static void CopyFromStreamValue(const StreamValue *value, BaseVector *vector, int32_t rowIdx)
{
    using T = typename type::NativeType<typeId>::type;
    if constexpr (std::is_same_v<T, std::string_view>) {
        VectorHelper::SetFlatValue<typeId>(vector, rowIdx, std::string_view(value->data));
    } else {
        T data;
        memcpy(&data, value->data.data(), sizeof(T));
        VectorHelper::SetFlatValue<typeId>(vector, rowIdx, data);
    }
}

// a negative channel reads a null value
void WindowOperator::ReadStreamValue(int32_t channel, StreamValue &value)
{
    if (channel < 0) {
        value.isNull = true;
        return;
    }
    auto vector = currentBatch->Get(channel);
    value.isNull = vector->IsNull(currentRowIdx);
    if (!value.isNull) {
        DYNAMIC_TYPE_DISPATCH(CopyToStreamValue, sourceTypes.GetType(channel)->GetId(), vector, currentRowIdx,
            &value);
    }
}

void WindowOperator::WriteStreamValue(int32_t functionIdx, BaseVector *column, int32_t rowIdx,
    const StreamValue &value)
{
    if (value.isNull) {
        VectorHelper::SetNull(column, rowIdx);
        return;
    }
    DYNAMIC_TYPE_DISPATCH(CopyFromStreamValue, allTypes.GetType(typesCount + functionIdx)->GetId(), &value, column,
        rowIdx);
}

template <typename T>
static ALWAYS_INLINE bool ValueEqualsLastValue(vec::BaseVector *partitionVector, vec::BaseVector *currentVector,
    int32_t lastIdx, int32_t nextIdx)
{
    if constexpr (std::is_same_v<T, std::string_view>) {
        std::string_view lastValue;
        std::string_view nextValue;
        lastValue = static_cast<Vector<LargeStringContainer<std::string_view>> *>(partitionVector)->GetValue(lastIdx);
        nextValue = static_cast<Vector<LargeStringContainer<std::string_view>> *>(currentVector)->GetValue(nextIdx);
        auto lastValueLength = lastValue.length();
        if (lastValueLength != nextValue.length()) {
            return false;
        }
        if (memcmp(lastValue.data(), nextValue.data(), lastValueLength) == 0) {
            return true;
        } else {
            return false;
        }
    } else if constexpr (std::is_same_v<T, double>) {
        double lastValue = static_cast<Vector<double> *>(partitionVector)->GetValue(lastIdx);
        double nextValue = static_cast<Vector<double> *>(currentVector)->GetValue(nextIdx);
        return lastValue == nextValue || (std::isnan(lastValue) && std::isnan(nextValue));
    } else if constexpr (std::is_same_v<T, float>) {
        float lastValue = static_cast<Vector<float> *>(partitionVector)->GetValue(lastIdx);
        float nextValue = static_cast<Vector<float> *>(currentVector)->GetValue(nextIdx);
        return lastValue == nextValue || (std::isnan(lastValue) && std::isnan(nextValue));
    } else {
        T lastValue = static_cast<Vector<T> *>(partitionVector)->GetValue(lastIdx);
        T nextValue = static_cast<Vector<T> *>(currentVector)->GetValue(nextIdx);
        return lastValue == nextValue;
    }
}

bool WindowOperator::IsSamePartition(VectorBatch *lastBatch, int32_t lastIdx)
{
    for (int32_t i = 0; i < partitionCount; i++) {
        int32_t columnId = partitionCols.data()[i];
        if (!IsSameValue(lastBatch->Get(columnId), lastIdx, columnId)) {
            return false;
        }
    }
    return true;
}

bool WindowOperator::IsSameValue(BaseVector *lastVector, int32_t lastIdx, int32_t columnId)
{
    auto currentVector = currentBatch->Get(columnId);
    auto lastIsNull = lastVector->IsNull(lastIdx);
    auto currentIsNull = currentVector->IsNull(currentRowIdx);
    if (lastIsNull && currentIsNull) {
        return true;
    }
    if (lastIsNull || currentIsNull) {
        return false;
    }

    bool isSame = true;
    auto columnTypeId = sourceTypes.GetType(columnId)->GetId();
    switch (columnTypeId) {
        case OMNI_BYTE:
            isSame = ValueEqualsLastValue<int8_t>(lastVector, currentVector, lastIdx, currentRowIdx);
            break;
        case OMNI_INT:
        case OMNI_DATE32:
            isSame = ValueEqualsLastValue<int32_t>(lastVector, currentVector, lastIdx, currentRowIdx);
            break;
        case OMNI_LONG:
        case OMNI_DECIMAL64:
        case OMNI_TIMESTAMP:
            isSame = ValueEqualsLastValue<int64_t>(lastVector, currentVector, lastIdx, currentRowIdx);
            break;
        case OMNI_DOUBLE:
            isSame = ValueEqualsLastValue<double>(lastVector, currentVector, lastIdx, currentRowIdx);
            break;
        case OMNI_FLOAT:
            isSame = ValueEqualsLastValue<float>(lastVector, currentVector, lastIdx, currentRowIdx);
            break;
        case OMNI_BOOLEAN:
            isSame = ValueEqualsLastValue<bool>(lastVector, currentVector, lastIdx, currentRowIdx);
            break;
        case OMNI_SHORT:
            isSame = ValueEqualsLastValue<int16_t>(lastVector, currentVector, lastIdx, currentRowIdx);
            break;
        case OMNI_DECIMAL128:
            isSame = ValueEqualsLastValue<Decimal128>(lastVector, currentVector, lastIdx, currentRowIdx);
            break;
        case OMNI_VARCHAR:
        case OMNI_CHAR:
            isSame = ValueEqualsLastValue<string_view>(lastVector, currentVector, lastIdx, currentRowIdx);
            break;
        case OMNI_ARRAY:
            // Reuse OperatorUtil::CompareArrayValue (lexicographic, null-aware) for equality check
            isSame = (OperatorUtil::CompareArrayValue(lastVector, lastIdx, currentVector, currentRowIdx) ==
                OperatorUtil::COMPARE_STATUS_EQUAL);
            break;
        case OMNI_ROW:
            // Use OperatorUtil::CompareStructValue for struct equality check
            isSame = (OperatorUtil::CompareStructValue(lastVector, lastIdx, currentVector, currentRowIdx) ==
                OperatorUtil::COMPARE_STATUS_EQUAL);
            break;
        default:
            break;
    }
    return isSame;
}

void WindowOperator::PaddingPartitionVecBatch(vec::VectorBatch *partitionVecBatch, int32_t rowIdx)
{
    auto outputColSize = static_cast<int32_t>(sourceTypes.GetSize());
    for (int32_t i = 0; i < outputColSize; i++) {
        PaddingPartitionColumn(partitionVecBatch->Get(i), rowIdx, i);
    }
}

void WindowOperator::PaddingPartitionColumn(vec::BaseVector *partitionVector, int32_t rowIdx, int32_t colIdx)
{
    auto typeId = sourceTypes.GetType(colIdx)->GetId();
    switch (typeId) {
        case OMNI_BYTE:
            PaddingPartitionVector<int8_t>(partitionVector, rowIdx, colIdx);
            break;
        case OMNI_INT:
        case OMNI_DATE32:
            PaddingPartitionVector<int32_t>(partitionVector, rowIdx, colIdx);
            break;
        case OMNI_LONG:
        case OMNI_DECIMAL64:
        case OMNI_TIMESTAMP:
            PaddingPartitionVector<int64_t>(partitionVector, rowIdx, colIdx);
            break;
        case OMNI_DOUBLE:
            PaddingPartitionVector<double>(partitionVector, rowIdx, colIdx);
            break;
        case OMNI_FLOAT:
            PaddingPartitionVector<float>(partitionVector, rowIdx, colIdx);
            break;
        case OMNI_BOOLEAN:
            PaddingPartitionVector<bool>(partitionVector, rowIdx, colIdx);
            break;
        case OMNI_SHORT:
            PaddingPartitionVector<int16_t>(partitionVector, rowIdx, colIdx);
            break;
        case OMNI_DECIMAL128:
            PaddingPartitionVector<Decimal128>(partitionVector, rowIdx, colIdx);
            break;
        case OMNI_VARCHAR:
        case OMNI_CHAR:
            PaddingPartitionVector<std::string_view>(partitionVector, rowIdx, colIdx);
            break;
        case OMNI_ARRAY:
            PaddingPartitionArrayVector(partitionVector, rowIdx, colIdx);
            break;
        case OMNI_ROW:
            PaddingPartitionRowVector(partitionVector, rowIdx, colIdx);
            break;
        default:
            break;
    }
}

template <typename T>
void WindowOperator::PaddingPartitionVector(vec::BaseVector *groupedVector, int32_t rowIdx, int32_t colIdx)
{
    if constexpr (std::is_same_v<T, std::string_view>) {
        using VarcharVector = Vector<LargeStringContainer<std::string_view>>;
        auto currentVector = static_cast<VarcharVector *>(currentBatch->Get(colIdx));
        if (currentVector->IsNull(currentRowIdx)) {
            static_cast<VarcharVector *>(groupedVector)->SetNull(rowIdx);
        } else {
            auto value = currentVector->GetValue(currentRowIdx);
            static_cast<VarcharVector *>(groupedVector)->SetValue(rowIdx, value);
        }
    } else {
        auto currentVector = static_cast<Vector<T> *>(currentBatch->Get(colIdx));
        if (currentVector->IsNull(currentRowIdx)) {
            static_cast<Vector<T> *>(groupedVector)->SetNull(rowIdx);
        } else {
            static_cast<Vector<T> *>(groupedVector)->SetValue(rowIdx, currentVector->GetValue(currentRowIdx));
        }
    }
}

void WindowOperator::PaddingPartitionArrayVector(vec::BaseVector *groupedVector, int32_t rowIdx, int32_t colIdx)
{
    auto *srcArray = static_cast<ArrayVector *>(currentBatch->Get(colIdx));
    auto *dstArray = static_cast<ArrayVector *>(groupedVector);
    if (srcArray->IsNull(currentRowIdx)) {
        dstArray->SetNull(rowIdx);
    } else {
        // 对齐Velox：使用GetValue获取数组切片，然后设置到目标位置
        BaseVector *arraySlice = srcArray->GetValue(currentRowIdx);
        dstArray->SetValue(rowIdx, arraySlice);
        delete arraySlice;  // GetValue返回的是新分配的向量，需要手动释放
    }
}

void WindowOperator::PaddingPartitionRowVector(vec::BaseVector *groupedVector, int32_t rowIdx, int32_t colIdx)
{
    auto *srcRow = static_cast<RowVector *>(currentBatch->Get(colIdx));
    auto *dstRow = static_cast<RowVector *>(groupedVector);
    if (srcRow->IsNull(currentRowIdx)) {
        dstRow->SetNull(rowIdx);
    } else {
        // For RowVector, we need to copy each field individually
        for (int i = 0; i < srcRow->ChildSize(); i++) {
            auto *srcField = srcRow->ChildAt(i).get();
            auto *dstField = dstRow->ChildAt(i).get();
            
            // Copy the value from source to destination
            if (srcField->IsNull(currentRowIdx)) {
                dstField->SetNull(rowIdx);
            } else {
                // 对齐Velox：使用Slice获取指定行的数据，然后Append
                BaseVector* srcSlice = srcField->Slice(currentRowIdx, 1);
                VectorHelper::AppendVector(dstField, rowIdx, srcSlice, 1);
                delete srcSlice;  // Slice返回新分配的向量，需要释放
            }
        }
    }
}

}
}
