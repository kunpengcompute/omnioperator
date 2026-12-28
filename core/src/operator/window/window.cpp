/*
 * @Copyright: Copyright (c) Huawei Technologies Co., Ltd. 2021-2024. All rights reserved.
 * @Description: window implementations
 */

#include "window.h"
#include <unordered_set>
#include "lead_lag_function.h"
#include "memory/global_mem_tracker.h"
#include "operator/reclaim_context.h"
#include "util/telemetry.h"

#include <algorithm>
#include <limits>
#include <string>

using namespace std;
using namespace omniruntime::vec;
namespace omniruntime {
namespace op {
const int MID_SEARCH_FACTOR = 2;

namespace {
// The executor budget is only a sizing hint. Allocation and reclamation stay
// with the task pool. In particular, pool.size is not a local memory limit.
int32_t WindowBatchRows(int64_t rowBytes)
{
    if (rowBytes <= 0) {
        return 1;
    }
    const int64_t safeRowBytes = rowBytes > 0 ? rowBytes : 1;
    const int64_t bytes = OperatorUtil::MAX_VEC_BATCH_SIZE_IN_BYTES;
    const int64_t defaultRows = 1 + (bytes - 1) / safeRowBytes;
    const int64_t limit = mem::GetGlobalMemoryLimit();
    if (limit <= 0) {
        return static_cast<int32_t>(defaultRows);
    }
    const int64_t budget = std::max<int64_t>(64LL << 10, limit / 8);
    return static_cast<int32_t>(std::clamp<int64_t>(budget / safeRowBytes, 1, defaultRows));
}

int64_t WindowRowBytes(const std::vector<type::DataTypePtr>& types)
{
    int64_t bytes = 0;
    for (const auto& type : types) {
        // VARBINARY does not derive from VarcharDataType.
        bytes += type->GetId() == OMNI_VARBINARY ? OperatorUtil::DEFAULT_CHAR_LENGTH :
                                                   std::max(0, OperatorUtil::GetTypeSize(type));
    }
    return std::max<int64_t>(1, bytes);
}
} // namespace

WindowOperatorFactory::WindowOperatorFactory(
    const DataTypes& sourceTypes, int32_t* outputCols, int32_t outputColsCount, int32_t* windowFunctionTypes,
    int32_t windowFunctionCount, int32_t* partitionCols, int32_t partitionCount, int32_t* preGroupedCols,
    int32_t preGroupedCount, int32_t* sortCols, int32_t* sortAscendings, int32_t* sortNullFirsts, int32_t sortColCount,
    int32_t preSortedChannelPrefix, int32_t expectedPositions, const DataTypes& allTypes, int32_t* argumentChannels,
    int32_t argumentChannelsCount, int32_t* windowFrameTypesField, int32_t* windowFrameStartTypesField,
    int32_t* windowFrameStartChannelsField, int32_t* windowFrameEndTypesField, int32_t* windowFrameEndChannelsField,
    const OperatorConfig& operatorConfig, WindowFunctionOptions* windowFunctionOptionsField)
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
    this->windowFrameTypes.insert(
        this->windowFrameTypes.begin(), windowFrameTypesField,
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

WindowOperatorFactory* WindowOperatorFactory::CreateWindowOperatorFactory(
    const DataTypes& sourceTypesField, int32_t* outputColsField, int32_t outputColsCountField,
    int32_t* windowFunctionTypesField, int32_t windowFunctionCountField, int32_t* partitionColsField,
    int32_t partitionCountField, int32_t* preGroupedColsField, int32_t preGroupedCountField, int32_t* sortColsField,
    int32_t* sortAscendingsField, int32_t* sortNullFirstsField, int32_t sortColCountField,
    int32_t preSortedChannelPrefixField, int32_t expectedPositionsField, const DataTypes& allTypesField,
    int32_t* argumentChannelsField, int32_t argumentChannelsCountField, int32_t* windowFrameTypesField,
    int32_t* windowFrameStartTypesField, int32_t* windowFrameStartChannelsField, int32_t* windowFrameEndTypesField,
    int32_t* windowFrameEndChannelsField, WindowFunctionOptions* windowFunctionOptionsField)
{
    OperatorConfig defaultConfig;
    auto operatorFactory = new WindowOperatorFactory(
        sourceTypesField, outputColsField, outputColsCountField, windowFunctionTypesField, windowFunctionCountField,
        partitionColsField, partitionCountField, preGroupedColsField, preGroupedCountField, sortColsField,
        sortAscendingsField, sortNullFirstsField, sortColCountField, preSortedChannelPrefixField,
        expectedPositionsField, allTypesField, argumentChannelsField, argumentChannelsCountField, windowFrameTypesField,
        windowFrameStartTypesField, windowFrameStartChannelsField, windowFrameEndTypesField,
        windowFrameEndChannelsField, defaultConfig, windowFunctionOptionsField);
    operatorFactory->Init();
    return operatorFactory;
}

WindowOperatorFactory* WindowOperatorFactory::CreateWindowOperatorFactory(
    const DataTypes& sourceTypesField, int32_t* outputColsField, int32_t outputColsCountField,
    int32_t* windowFunctionTypesField, int32_t windowFunctionCountField, int32_t* partitionColsField,
    int32_t partitionCountField, int32_t* preGroupedColsField, int32_t preGroupedCountField, int32_t* sortColsField,
    int32_t* sortAscendingsField, int32_t* sortNullFirstsField, int32_t sortColCountField,
    int32_t preSortedChannelPrefixField, int32_t expectedPositionsField, const DataTypes& allTypesField,
    int32_t* argumentChannelsField, int32_t argumentChannelsCountField, int32_t* windowFrameTypesField,
    int32_t* windowFrameStartTypesField, int32_t* windowFrameStartChannelsField, int32_t* windowFrameEndTypesField,
    int32_t* windowFrameEndChannelsField, const OperatorConfig& operatorConfig,
    WindowFunctionOptions* windowFunctionOptionsField)
{
    auto operatorFactory = new WindowOperatorFactory(
        sourceTypesField, outputColsField, outputColsCountField, windowFunctionTypesField, windowFunctionCountField,
        partitionColsField, partitionCountField, preGroupedColsField, preGroupedCountField, sortColsField,
        sortAscendingsField, sortNullFirstsField, sortColCountField, preSortedChannelPrefixField,
        expectedPositionsField, allTypesField, argumentChannelsField, argumentChannelsCountField, windowFrameTypesField,
        windowFrameStartTypesField, windowFrameStartChannelsField, windowFrameEndTypesField,
        windowFrameEndChannelsField, operatorConfig, windowFunctionOptionsField);
    operatorFactory->Init();
    return operatorFactory;
}

// Pool-bound override
Operator* WindowOperatorFactory::CreateOperator(omniruntime::mem::OmniTaskMemoryPool* pool)
{
    auto windowOperator = new WindowOperator(
        pool, sourceTypes, outputCols, outputColsCount, windowFunctionTypes, windowFunctionCount, partitionCols,
        partitionCount, preGroupedCols, preGroupedCount, sortCols, sortAscendings, sortNullFirsts, sortColCount,
        preSortedChannelPrefix, expectedPositions, allTypes, argumentChannels, argumentChannelsCount, windowFrameTypes,
        windowFrameStartTypes, windowFrameStartChannels, windowFrameEndTypes, windowFrameEndChannels,
        windowFunctionOptions, operatorConfig);
    windowOperator->Init();
    return windowOperator;
}

// Pool-bound ctor chains Operator(pool).
WindowOperator::WindowOperator(
    omniruntime::mem::OmniTaskMemoryPool* pool, const type::DataTypes& sourceTypes, std::vector<int32_t>& outputCols,
    int32_t outputColsCount, std::vector<int32_t>& windowFunctionTypes, int32_t windowFunctionCount,
    std::vector<int32_t>& partitionCols, int32_t partitionCount, std::vector<int32_t>& preGroupedCols,
    int32_t preGroupedCount, std::vector<int32_t>& sortCols, std::vector<int32_t>& sortAscendings,
    std::vector<int32_t>& sortNullFirsts, int32_t sortColCount, int32_t preSortedChannelPrefix,
    int32_t expectedPositions, const type::DataTypes& allTypes, std::vector<int32_t>& argumentChannels,
    int32_t argumentChannelsCount, const std::vector<int32_t>& windowFrameTypes,
    const std::vector<int32_t>& windowFrameStartTypes, const std::vector<int32_t>& windowFrameStartChannels,
    const std::vector<int32_t>& windowFrameEndTypes, const std::vector<int32_t>& windowFrameEndChannels,
    const std::vector<WindowFunctionOptions>& windowFunctionOptions, const OperatorConfig& operatorConfig)
    : Operator(pool),
      sourceTypes(sourceTypes),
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
    InitFromCtor(sortCols, sortAscendings, sortNullFirsts, sortColCount);
}

void WindowOperator::InitFromCtor(std::vector<int32_t>& paramSortCols, std::vector<int32_t>& paramSortAscendings,
                                  std::vector<int32_t>& paramSortNullFirsts, int32_t paramSortColCount)
{
    for (int32_t i = 0; i < partitionCount; i++) {
        this->sortCols.push_back(partitionCols[i]);
        this->sortAscendings.push_back(true);
        this->sortNullFirsts.push_back(false);
    }
    for (int32_t i = partitionCount; i < partitionCount + paramSortColCount; i++) {
        this->sortCols.push_back(paramSortCols[i - partitionCount]);
        this->sortAscendings.push_back(paramSortAscendings[i - partitionCount]);
        this->sortNullFirsts.push_back(paramSortNullFirsts[i - partitionCount]);
    }

    if (sourceTypes.GetSize() == 1 && sourceTypes.GetType(0)->GetId() != OMNI_VARCHAR &&
        sourceTypes.GetType(0)->GetId() != OMNI_CHAR && sourceTypes.GetType(0)->GetId() != OMNI_BOOLEAN &&
        sourceTypes.GetType(0)->GetId() != OMNI_STRING_VIEW) {
        canInplaceSort = true;
    }
    isOverflowAsNull = operatorConfig.GetOverflowConfig()->IsOverflowAsNull();
}

OmniStatus WindowOperator::Init()
{
    OmniStatus ret = Operator::Init();
    pagesIndex = std::make_unique<PagesIndex>(sourceTypes, operatorConfig.PdqSortEnabled(),
                                              operatorConfig.InplacePdqSortEnabled(), operatorConfig.TimSortEnabled(),
                                              pool_);
    for (int32_t i = 0; i < windowFunctionCount; i++) {
        auto type = windowFunctionTypes[i];
        auto windowFrame = std::make_unique<WindowFrameInfo>(
            static_cast<FrameType>(windowFrameTypes[i]), static_cast<FrameBoundType>(windowFrameStartTypes[i]),
            windowFrameStartChannels[i], static_cast<FrameBoundType>(windowFrameEndTypes[i]),
            windowFrameEndChannels[i]);
        switch (type) {
            case OMNI_WINDOW_TYPE_ROW_NUMBER:
                windowFunctions.push_back(std::move(make_unique<RowNumberFunction>(
                    std::move(windowFrame), NoneDataType::Instance(), allTypes.GetType(sourceTypes.GetSize() + i))));
                break;
            case OMNI_WINDOW_TYPE_RANK:
                windowFunctions.push_back(std::move(make_unique<RankFunction>(
                    std::move(windowFrame), NoneDataType::Instance(), allTypes.GetType(sourceTypes.GetSize() + i))));
                break;
            case OMNI_WINDOW_TYPE_PERCENT_RANK:
                windowFunctions.push_back(std::move(make_unique<PercentRankFunction>(
                    std::move(windowFrame), NoneDataType::Instance(), allTypes.GetType(sourceTypes.GetSize() + i))));
                break;
            case OMNI_WINDOW_TYPE_CUME_DIST:
                windowFunctions.push_back(std::move(make_unique<CumeDistFunction>(
                    std::move(windowFrame), NoneDataType::Instance(), allTypes.GetType(sourceTypes.GetSize() + i))));
                break;
            case OMNI_WINDOW_TYPE_LEAD: {
                const auto& options = windowFunctionOptions[i];
                int64_t leadOffset = windowFrameStartChannels[i];
                int32_t leadDefaultChannel = windowFrameEndChannels[i];
                bool leadHasDefault = (leadDefaultChannel >= 0);
                windowFunctions.push_back(std::move(make_unique<LeadFunction>(
                    std::move(windowFrame), sourceTypes.GetType(argumentChannels[i]),
                    allTypes.GetType(sourceTypes.GetSize() + i), argumentChannels[i], leadOffset, leadHasDefault,
                    leadDefaultChannel, options.IsIgnoreNulls())));
                break;
            }
            case OMNI_WINDOW_TYPE_LAG: {
                const auto& options = windowFunctionOptions[i];
                int64_t lagOffset = windowFrameStartChannels[i];
                int32_t lagDefaultChannel = windowFrameEndChannels[i];
                bool lagHasDefault = (lagDefaultChannel >= 0);
                windowFunctions.push_back(std::move(
                    make_unique<LagFunction>(std::move(windowFrame), sourceTypes.GetType(argumentChannels[i]),
                                             allTypes.GetType(sourceTypes.GetSize() + i), argumentChannels[i],
                                             lagOffset, lagHasDefault, lagDefaultChannel, options.IsIgnoreNulls())));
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
                windowFunctions.push_back(std::move(make_unique<AggregateWindowFunction>(
                    argumentChannels[i], type, sourceTypes.GetType(argumentChannels[i]),
                    allTypes.GetType(sourceTypes.GetSize() + i), std::move(windowFrame), executionContext.get(),
                    isOverflowAsNull)));
                break;
            case OMNI_AGGREGATION_TYPE_COUNT_ALL:
                windowFunctions.push_back(std::move(make_unique<CountAllWindowFunction>(
                    std::move(windowFrame), NoneDataType::Instance(), allTypes.GetType(sourceTypes.GetSize() + i))));
                break;
            case OMNI_WINDOW_TYPE_NTH_VALUE: {
                const auto& options = windowFunctionOptions[i];
                int64_t nthOffset = options.nthValueOffset;
                if (nthOffset < 1) {
                    nthOffset = 1;
                }
                windowFunctions.push_back(std::move(
                    make_unique<NthValueFunction>(std::move(windowFrame), sourceTypes.GetType(argumentChannels[i]),
                                                  allTypes.GetType(sourceTypes.GetSize() + i), argumentChannels[i],
                                                  nthOffset, options.nthValueOffsetChannel, options.IsIgnoreNulls())));
                break;
            }
            case OMNI_WINDOW_TYPE_NTILE: {
                int32_t numBuckets = windowFrameStartChannels[i];
                if (numBuckets < 1) {
                    numBuckets = 1;
                }
                windowFunctions.push_back(
                    std::move(make_unique<NtileFunction>(std::move(windowFrame), NoneDataType::Instance(),
                                                         allTypes.GetType(sourceTypes.GetSize() + i), numBuckets)));
                break;
            }
            case OMNI_WINDOW_TYPE_DENSE_RANK:
                windowFunctions.push_back(std::move(make_unique<DenseRankFunction>(
                    std::move(windowFrame), NoneDataType::Instance(), allTypes.GetType(sourceTypes.GetSize() + i))));
                break;
            default:
                ret = OMNI_STATUS_ERROR;
                break;
        }
    }
    SetOperatorName(metricsNameWindow);
    if (ret == OMNI_STATUS_NORMAL && pool_ != nullptr && operatorConfig.GetSpillConfig()->IsSpillEnabled()) {
        pool_->registerSpillable(this);
    }
    return ret;
}

WindowOperator::~WindowOperator()
{
    if (pool_ != nullptr) {
        pool_->unregisterSpillable(this);
    }
    delete pendingInput;
}

int64_t WindowOperator::EstimateInputReservation(const VectorBatch* vecBatch) const
{
    const auto add = [](uint64_t left, uint64_t right) {
        constexpr uint64_t max = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
        return left > max - std::min(right, max) ? max : left + right;
    };
    const auto multiply = [](uint64_t left, uint64_t right) {
        constexpr uint64_t max = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
        return right != 0 && left > max / right ? max : left * right;
    };

    const uint64_t incomingRows = static_cast<uint64_t>(vecBatch->GetRowCount());
    const uint64_t columns = static_cast<uint64_t>(sourceTypes.GetSize());

    // PagesIndex retains the already pool-accounted input by pointer, so its
    // flat bytes must not be reserved a second time. Generic PagesIndex sort
    // materializes an 8-byte address, an 8-byte value and, in the worst case,
    // a 4-byte varchar length for each row.
    constexpr uint64_t kSortScratchPerRow = 2 * sizeof(uint64_t) + sizeof(uint32_t);
    const uint64_t sortScratch = multiply(incomingRows, kSortScratchPerRow);
    const uint64_t indexScratch = multiply(columns, sizeof(BaseVector*));
    return static_cast<int64_t>(add(sortScratch, indexScratch));
}

void WindowOperator::EnsureReservationPctsCached()
{
    if (reservationPctsCached_) {
        return;
    }
    // QueryConfig is immutable for the lifetime of a query, so the clamped
    // percentages are safe to cache. Read lazily instead of in the constructor:
    // on the wrapper path the ExecutionContext receives its config after the
    // operator object exists.
    const auto queryConfig = executionContext->queryConfig();
    minSpillableReservationPct_ = std::max<int32_t>(queryConfig.minSpillableReservationPct(), 0);
    spillableReservationGrowthPct_ = std::max<int32_t>(queryConfig.spillableReservationGrowthPct(), 0);
    reservationPctsCached_ = true;
}

void WindowOperator::ReserveForInput(const VectorBatch* vecBatch)
{
    if (pool_ == nullptr || !operatorConfig.GetSpillConfig()->IsSpillEnabled() || pagesIndex->GetRowCount() == 0) {
        return;
    }
    const auto multiply = [](uint64_t left, uint64_t right) {
        constexpr uint64_t max = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
        return right != 0 && left > max / right ? max : left * right;
    };
    const uint64_t increment = static_cast<uint64_t>(EstimateInputReservation(vecBatch));
    const uint64_t currentUsage = static_cast<uint64_t>(std::max<int64_t>(pool_->currentBytes(), 0));
    EnsureReservationPctsCached();
    const uint64_t minimumReservation =
        multiply(currentUsage, static_cast<uint64_t>(minSpillableReservationPct_)) / 100;
    const uint64_t availableReservation = static_cast<uint64_t>(pool_->availableReservation());
    if (availableReservation >= minimumReservation && availableReservation > multiply(increment, 2)) {
        return;
    }
    const uint64_t growthReservation =
        multiply(currentUsage, static_cast<uint64_t>(spillableReservationGrowthPct_)) / 100;
    const int64_t target = static_cast<int64_t>(std::max(multiply(increment, 2), growthReservation));
    ReservationRequestSection request(this, reclaimableName(), "WindowOperator::ReserveForInput", target);
    ReclaimableReservationSection safeReservation(this);
    if (!pool_->maybeReserve(target) && omniruntime::telemetry::IsReclaimVerboseEnabled()) {
        // Window uses the same best-effort contract as Velox's SortBuffer:
        // failed pre-reservation does not preempt the normal allocation path.
        std::fprintf(stderr,
                     "[OMNI-WINDOW] event=ensure_input_fits outcome=reservation_denied pool=%p incoming_rows=%ld "
                     "target=%ld used=%ld reserved=%ld\n",
                     static_cast<void*>(pool_), static_cast<long>(vecBatch->GetRowCount()), static_cast<long>(target),
                     static_cast<long>(pool_->currentBytes()), static_cast<long>(pool_->reservedBytes()));
    }
}

void WindowOperator::ReserveForSort()
{
    if (pool_ == nullptr || !operatorConfig.GetSpillConfig()->IsSpillEnabled() || spill.writer != nullptr ||
        pagesIndex->GetRowCount() == 0) {
        return;
    }
    constexpr uint64_t kMax = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    const auto add = [](uint64_t left, uint64_t right) {
        constexpr uint64_t max = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
        return left > max - std::min(right, max) ? max : left + right;
    };
    const auto multiply = [](uint64_t left, uint64_t right) {
        constexpr uint64_t max = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
        return right != 0 && left > max / right ? max : left * right;
    };
    constexpr uint64_t kSortScratchPerRow = 2 * sizeof(uint64_t) + sizeof(uint32_t);
    const uint64_t rows = pagesIndex->GetRowCount();
    const uint64_t columns = sourceTypes.GetSize();
    const uint64_t batches = pagesIndex->GetVectorBatchSize();
    uint64_t estimate = multiply(rows, kSortScratchPerRow);
    estimate = add(estimate, multiply(multiply(columns, batches), sizeof(BaseVector*)));
    estimate = add(estimate, multiply(columns, sizeof(BaseVector**)));
    // The sorted index and the first projected output (including window
    // function results) coexist. The retained input is already charged.
    const auto firstRows = std::min<uint64_t>(rows, maxRowCount);
    estimate = add(estimate, multiply(firstRows, WindowRowBytes(outputTypes)));
    estimate = add(estimate, multiply((firstRows + 7) / 8, outputTypes.size()));
    constexpr uint64_t kReservationCushion = 1ULL << 20;
    estimate = add(estimate, kReservationCushion);
    const int64_t target = static_cast<int64_t>(std::min(estimate, kMax));

    ReservationRequestSection request(this, reclaimableName(), "WindowOperator::ReserveForSort", target);
    ReclaimableReservationSection safeReservation(this);
    if (!pool_->maybeReserve(target) && omniruntime::telemetry::IsReclaimVerboseEnabled()) {
        std::fprintf(stderr,
                     "[OMNI-WINDOW] event=ensure_sort_fits outcome=reservation_denied pool=%p rows=%lu target=%ld "
                     "used=%ld reserved=%ld\n",
                     static_cast<void*>(pool_), static_cast<unsigned long>(rows), static_cast<long>(target),
                     static_cast<long>(pool_->currentBytes()), static_cast<long>(pool_->reservedBytes()));
    }
}

int32_t WindowOperator::AddInput(VectorBatch* vecBatch)
{
    auto rowCount = vecBatch->GetRowCount();
    if (rowCount <= 0) {
        VectorHelper::FreeVecBatch(vecBatch);
        ResetInputVecBatch();
        return 0;
    }
    // PagesIndex expects flat/dictionary SV values; its CONST fast paths assume non-null.
    // Normalize once per input batch and own the bytes before any sort/spill can release it.
    std::unordered_set<BaseVector*> replacedInputs;
    for (int32_t col = 0; col < vecBatch->GetVectorCount(); ++col) {
        auto* source = vecBatch->Get(col);
        if (source->GetTypeId() == OMNI_STRING_VIEW && source->GetEncoding() == OMNI_ENCODING_CONST) {
            auto flat = std::make_unique<Vector<StringView>>(rowCount, pool());
            auto* constant = static_cast<ConstVector<StringView>*>(source);
            for (int32_t row = 0; row < rowCount; ++row) {
                if (source->IsNull(0))
                    flat->SetNull(row);
                else
                    flat->SetValue(row, constant->GetConstValueRef());
            }
            vecBatch->SetVector(col, flat.release());
            replacedInputs.insert(source);
        }
    }
    for (auto* source : replacedInputs)
        delete source;
    // Keep only the selected rows; compacting first lets the reservation below size itself by
    // the batch that is kept.
    VectorHelper::CompactSparseDictionaries(vecBatch, pool());
    // Reservation happens before totalRowCount and PagesIndex mutation, so the
    // active operator can safely participate in synchronous arbitration.
    ReserveForInput(vecBatch);
    UpdateAddInputInfo(rowCount);
    pagesIndex->AddVecBatch(vecBatch);
    totalRowCount += rowCount;
    ResetInputVecBatch();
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

    outputTypes.reserve(finalOutputColsCount);
    for (int colIdx = 0; colIdx < finalOutputColsCount; ++colIdx) {
        outputTypes.push_back(allTypes.GetType(finalOutputCols[colIdx]));
    }
    maxRowCount = WindowBatchRows(WindowRowBytes(outputTypes));

    // Like Velox SortBuffer::ensureSortFits, establish headroom for the
    // complete-run scratch before PagesIndex becomes non-reclaimable. A
    // synchronous arbitration may spill this operator and set spiller.
    ReserveForSort();
    if (spill.writer == nullptr) {
        Initialization();
        if (totalRowCount == 0) {
            return;
        }
        FinishPagesIndex();
    } else {
        maxRowCountPerVecBatch = WindowBatchRows(WindowRowBytes(sourceTypes.Get()));
    }
    inputVecBatchForAgg = make_unique<VectorBatch>(totalRowCount);
    inputVecBatchForAgg->ResizeVectorCount(1);
}

int32_t WindowOperator::GetOutput(VectorBatch** outputVecBatch)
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

    const bool releaseAfterFirst = !hasPrepare && pool_ != nullptr;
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
        spillOutBatch.reset();
        spillBatchOffset = 0;
        pagesIndex->Clear();
        executionContext->GetArena()->Reset();
        SetStatus(OMNI_STATUS_FINISHED);
    }

    // Keep first-output headroom until the batch is complete. For a single
    // batch this also returns the credit released by clearing the input.
    if (releaseAfterFirst) {
        std::unique_ptr<VectorBatch> output(*outputVecBatch);
        *outputVecBatch = nullptr;
        pool_->releaseAllReservation();
        *outputVecBatch = output.release();
    }
    return 0;
}

void WindowOperator::GetOutputFromMemory(VectorBatch** outputVecBatch)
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
    VectorHelper::AppendVectors(outputPtr, dataTypes, rowCount, this->pool());

    try {
        ProcessData(outputPtr, rowCount);
    } catch (const OmniException& e) {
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

void WindowOperator::ProcessData(VectorBatch*& outputVecBatch, int32_t rowCount)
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
                                                     outputCols.data(), outputColsCount, windowFunctions,
                                                     peerGroupHashStrategy.get());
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

int32_t FindGroupEnd(PagesIndex* pagesIndex, PagesHashStrategy* pagesHashStrategy, int32_t startPosition)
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
    if (inputVecBatchForAgg != nullptr && inputVecBatchForAgg->GetVectorCount() > 0) {
        inputVecBatchForAgg->SetVector(0, nullptr);
    }
    spill.Close();
    currentBatch = nullptr;
    spillOutBatch.reset();

    // ensure free pagesIndex if exception occurs
    pagesIndex->Clear();
    UpdateCloseInfo();
    return OMNI_STATUS_NORMAL;
}

uint64_t WindowOperator::GetSpilledBytes()
{
    return spill.spilledBytes;
}

uint64_t WindowOperator::reclaimableBytes() const
{
    if (!operatorConfig.GetSpillConfig()->IsSpillEnabled() || pagesIndex == nullptr || pagesIndex->GetRowCount() == 0 ||
        hasPrepare || spill.merger != nullptr || rowCountOutputted != 0 ||
        reclaimInProgress_.load(std::memory_order_acquire)) {
        return 0;
    }
    const uint64_t retained = pagesIndex->GetRetainedBytes();
    const uint64_t arenaBytes = executionContext->GetArena()->ReclaimableBytesOnReset();
    return std::max<uint64_t>(1, SaturatingAdd(retained, arenaBytes));
}

int64_t WindowOperator::reclaim(int64_t targetBytes)
{
    if (targetBytes <= 0 || pool_ == nullptr || isInNonReclaimableSection() || reclaimableBytes() == 0) {
        return 0;
    }
    bool expected = false;
    if (!reclaimInProgress_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return 0;
    }
    struct ResetFlag {
        std::atomic<bool>& flag;
        ~ResetFlag()
        {
            flag.store(false, std::memory_order_release);
        }
    } resetFlag{reclaimInProgress_};

    const int64_t before = pool_->currentBytes();
    const auto result = SpillToDisk(true);
    if (UNLIKELY(result != ErrorCode::SUCCESS)) {
        throw omniruntime::exception::OmniException(GetErrorCode(result), GetErrorMessage(result));
    }
    pagesIndex->Clear();
    executionContext->GetArena()->Reset();
    return std::max<int64_t>(0, before - pool_->currentBytes());
}

ErrorCode WindowOperator::SpillToDisk(bool offPoolInplace)
{
    auto rowCount = pagesIndex->GetRowCount();
    if (rowCount <= 0) {
        return ErrorCode::SUCCESS;
    }

    if (spill.writer == nullptr) {
        auto spillConfig = operatorConfig.GetSpillConfig();
        OperatorConfig::CheckSpillConfig(spillConfig);
        size_t sortColsCount = sortCols.size();
        std::vector<SortOrder> sortOrders;
        for (size_t i = 0; i < sortColsCount; i++) {
            SortOrder sortOrder{sortAscendings[i] == 1, sortNullFirsts[i] == 1};
            sortOrders.emplace_back(sortOrder);
        }
        spill.Start(sourceTypes, sortCols, sortOrders, operatorConfig, "window");
        spill.writer->LimitRowsPerBatch(WindowBatchRows(WindowRowBytes(sourceTypes.Get())));
        hasSpill = true;
    }

    Sort(offPoolInplace);

    LogDebug("Spill data to disk starting in window operator, rowCount=%lld\n", rowCount);
    auto result = spill.Write(pagesIndex.get(), canInplaceSort, false, this);
    stats_.spillScratchPeakBytes = std::max(stats_.spillScratchPeakBytes, spill.writer->ScratchPeakBytes());
    UpdateSpillTimesInfo();
    LogDebug("Spill data to disk finished in window operator, rowCount=%lld\n", rowCount);
    return result;
}

void WindowOperator::Sort(bool offPoolInplace)
{
    if (sortColCount == 0) {
        // A global window without ORDER BY has no key for either sort path.
        canInplaceSort = false;
        pagesIndex->Prepare();
        return;
    }
    if (canInplaceSort) {
        DYNAMIC_TYPE_DISPATCH(pagesIndex->PrepareInplaceSort, sourceTypes.GetType(0)->GetId(), sortNullFirsts[0],
                              offPoolInplace);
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

void WindowOperator::GetOutputFromDisk(VectorBatch** outputVecBatch)
{
    if (spill.merger == nullptr) {
        auto result = SpillToDisk();
        if (result != ErrorCode::SUCCESS) {
            throw omniruntime::exception::OmniException(GetErrorCode(result), GetErrorMessage(result));
        }
        pagesIndex->Clear();
        stats_.spilledFiles = spill.StartMerge(*this, false);
        UpdateSpillFileInfo(stats_.spilledFiles);
        currentBatch = spill.merger->CurrentBatch();
        if (UNLIKELY(currentBatch == nullptr)) {
            throw omniruntime::exception::OmniException("SPILL_READ_FAILED", "Unexpected EOF in window spill merger.");
        }
        currentRowIdx = spill.merger->CurrentRowIndex();
    }

    int32_t rowCount = min(maxRowCount, totalRowCount - rowCountOutputted);
    auto output = std::make_unique<VectorBatch>(rowCount);
    auto outputPtr = output.get();
    DataTypes dataTypes(outputTypes);
    VectorHelper::AppendVectors(outputPtr, dataTypes, rowCount, this->pool());
    if (!spillOutBatch) {
        AllocateRestoreBatch(totalRowCount - rowCountOutputted);
    }

    try {
        ProcessDataFromDisk(outputPtr, rowCount);
    } catch (...) {
        totalRowCount = 0;
        rowCountOutputted = 0;
        hasPrepare = false;
        if (inputVecBatchForAgg && inputVecBatchForAgg->GetVectorCount() > 0) {
            inputVecBatchForAgg->SetVector(0, nullptr);
        }
        pagesIndex->Clear();
        spillOutBatch.reset();
        currentBatch = nullptr;
        spill.Close();
        throw;
    }
    *outputVecBatch = output.release();
}

void WindowOperator::ProcessDataFromDisk(VectorBatch*& outputVecBatch, int32_t rowCount)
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
            int32_t outputCount = min(partitionRowCount, rowCount - i);
            pagesIndex->GetOutput(outputCols.data(), outputColsCount, outputVecBatch, sourceTypes.GetIds(), 0,
                                  outputCount, i);
        }
        partition->ProcessNextRow(inputVecBatchForAgg.get(), outputVecBatch, i);
        rowCountOutputted++;
        partitionOutputted++;
    }
}

void WindowOperator::AllocateRestoreBatch(size_t remaining)
{
    const auto rows = std::min(maxRowCountPerVecBatch, remaining);
    auto batch = std::make_unique<VectorBatch>(rows);
    batch->ResizeVectorCount(sourceTypes.GetSize());
    for (int32_t col = 0; col < sourceTypes.GetSize(); ++col) {
        batch->SetVector(col, VectorHelper::CreateComplexVector(pool(), sourceTypes.GetType(col).get(), rows));
    }
    spillOutBatch = std::move(batch);
    spillBatchOffset = 0;
}

void WindowOperator::AppendRestoreSlice(int32_t rowCount, int32_t offset)
{
    auto batch = std::make_unique<VectorBatch>(rowCount);
    batch->ResizeVectorCount(sourceTypes.GetSize());
    for (int32_t col = 0; col < sourceTypes.GetSize(); ++col) {
        batch->SetVector(col, VectorHelper::SliceVector(spillOutBatch->Get(col), offset, rowCount));
    }
    pagesIndex->AddVecBatch(batch.get());
    batch.release();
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
    int32_t rowIdx = 0;
    VectorBatch* lastVecBatch = nullptr;
    int32_t lastRowIdx = 0;
    bool isFirstRow = true;

    int32_t offset = spillBatchOffset;
    int32_t pageRows = spillOutBatch->GetRowCount();

    while (isFirstRow || IsSamePartition(lastVecBatch, lastRowIdx)) {
        if (UNLIKELY(spillBatchOffset == pageRows)) {
            // Compare the boundary row before replacing its page. Slices in
            // PagesIndex retain the previous page through partition output.
            AllocateRestoreBatch(totalRowCount - rowCountOutputted - partitionRowCount);
            pageRows = spillOutBatch->GetRowCount();
            offset = 0;
        }
        PaddingPartitionVecBatch(spillOutBatch.get(), spillBatchOffset++);

        isFirstRow = false;
        lastVecBatch = spillOutBatch.get();
        lastRowIdx = spillBatchOffset - 1;
        rowIdx++;
        partitionRowCount++;

        if (rowIdx == vecBatchRowCount || spillBatchOffset == pageRows) {
            AppendRestoreSlice(rowIdx, offset);
            offset += rowIdx;
            rowIdx = 0;
        }

        if (rowCountOutputted + partitionRowCount == totalRowCount) {
            break;
        }

        spill.merger->Pop();
        currentBatch = spill.merger->CurrentBatch();
        if (UNLIKELY(currentBatch == nullptr)) {
            throw omniruntime::exception::OmniException("SPILL_READ_FAILED", "Unexpected EOF in window spill merger.");
        }
        currentRowIdx = spill.merger->CurrentRowIndex();
    }

    if (rowIdx > 0) {
        AppendRestoreSlice(rowIdx, offset);
    }

    pagesIndex->Prepare();
    peerGroupHashStrategy = make_unique<PagesHashStrategy>(pagesIndex->GetColumns(), pagesIndex->GetTypes(),
                                                           originSortCols.data(), originSortColCount);

    auto nextInput = make_unique<VectorBatch>(partitionRowCount);
    nextInput->ResizeVectorCount(1);
    inputVecBatchForAgg->SetVector(0, nullptr);
    inputVecBatchForAgg = std::move(nextInput);

    partition = make_unique<WindowPartition>(sourceTypes, pagesIndex.get(), 0, partitionRowCount, outputCols.data(),
                                             outputColsCount, windowFunctions, peerGroupHashStrategy.get());

    return true;
}

// Reads a StringView from a flat or dictionary-encoded StringView vector. Returned by value: an inline
// payload lives inside the descriptor, so callers must keep the returned object alive while using data().
static ALWAYS_INLINE StringView GetStringViewValue(vec::BaseVector* vector, int32_t index)
{
    if (vector->GetEncoding() == OMNI_ENCODING_CONST) {
        return static_cast<ConstVector<StringView>*>(vector)->GetConstValueRef();
    }
    if (vector->GetEncoding() == OMNI_DICTIONARY) {
        return static_cast<Vector<DictionaryContainer<StringView>>*>(vector)->GetValue(index);
    }
    return static_cast<Vector<StringView>*>(vector)->GetValue(index);
}

template <typename T>
static ALWAYS_INLINE bool ValueEqualsLastValue(vec::VectorBatch* partitionVecBatch, vec::VectorBatch* currentVecBatch,
                                               int32_t columnId, int32_t lastIdx, int32_t nextIdx)
{
    auto partitionVector = partitionVecBatch->Get(columnId);
    auto currentVector = currentVecBatch->Get(columnId);

    if constexpr (std::is_same_v<T, std::string_view>) {
        std::string_view lastValue;
        std::string_view nextValue;
        lastValue = static_cast<Vector<LargeStringContainer<std::string_view>>*>(partitionVector)->GetValue(lastIdx);
        nextValue = static_cast<Vector<LargeStringContainer<std::string_view>>*>(currentVector)->GetValue(nextIdx);
        auto lastValueLength = lastValue.length();
        if (lastValueLength != nextValue.length()) {
            return false;
        }
        if (memcmp(lastValue.data(), nextValue.data(), lastValueLength) == 0) {
            return true;
        } else {
            return false;
        }
    } else if constexpr (std::is_same_v<T, StringView>) {
        const StringView lastValue = GetStringViewValue(partitionVector, lastIdx);
        const StringView nextValue = GetStringViewValue(currentVector, nextIdx);
        return lastValue.size() == nextValue.size() &&
               (lastValue.size() == 0 || memcmp(lastValue.data(), nextValue.data(), lastValue.size()) == 0);
    } else if constexpr (std::is_same_v<T, double>) {
        double lastValue = static_cast<Vector<double>*>(partitionVector)->GetValue(lastIdx);
        double nextValue = static_cast<Vector<double>*>(currentVector)->GetValue(nextIdx);

        if (std::abs(lastValue - nextValue) < __DBL_EPSILON__) {
            return true;
        } else {
            return false;
        }
    } else if constexpr (std::is_same_v<T, float>) {
        float lastValue = static_cast<Vector<float>*>(partitionVector)->GetValue(lastIdx);
        float nextValue = static_cast<Vector<float>*>(currentVector)->GetValue(nextIdx);

        if (std::abs(lastValue - nextValue) < __DBL_EPSILON__) {
            return true;
        } else {
            return false;
        }
    } else {
        T lastValue = static_cast<Vector<T>*>(partitionVector)->GetValue(lastIdx);
        T nextValue = static_cast<Vector<T>*>(currentVector)->GetValue(nextIdx);
        return lastValue == nextValue;
    }
}

bool WindowOperator::IsSamePartition(VectorBatch* lastBatch, int32_t lastIdx)
{
    for (int32_t i = 0; i < partitionCount; i++) {
        int32_t columnId = partitionCols.data()[i];
        auto lastVector = lastBatch->Get(columnId);
        auto currentVector = currentBatch->Get(columnId);
        auto lastIsNull = lastVector->IsNull(lastVector->GetEncoding() == OMNI_ENCODING_CONST ? 0 : lastIdx);
        auto currentIsNull =
            currentVector->IsNull(currentVector->GetEncoding() == OMNI_ENCODING_CONST ? 0 : currentRowIdx);
        if (lastIsNull && currentIsNull) {
            continue;
        }
        if (lastIsNull || currentIsNull) {
            return false;
        }

        bool isSame;
        auto columnTypeId = sourceTypes.GetType(columnId)->GetId();
        switch (columnTypeId) {
            case OMNI_BYTE:
                isSame = ValueEqualsLastValue<int8_t>(lastBatch, currentBatch, columnId, lastIdx, currentRowIdx);
                break;
            case OMNI_INT:
            case OMNI_DATE32:
                isSame = ValueEqualsLastValue<int32_t>(lastBatch, currentBatch, columnId, lastIdx, currentRowIdx);
                break;
            case OMNI_LONG:
            case OMNI_DECIMAL64:
            case OMNI_TIMESTAMP:
                isSame = ValueEqualsLastValue<int64_t>(lastBatch, currentBatch, columnId, lastIdx, currentRowIdx);
                break;
            case OMNI_DOUBLE:
                isSame = ValueEqualsLastValue<double>(lastBatch, currentBatch, columnId, lastIdx, currentRowIdx);
                break;
            case OMNI_FLOAT:
                isSame = ValueEqualsLastValue<float>(lastBatch, currentBatch, columnId, lastIdx, currentRowIdx);
                break;
            case OMNI_BOOLEAN:
                isSame = ValueEqualsLastValue<bool>(lastBatch, currentBatch, columnId, lastIdx, currentRowIdx);
                break;
            case OMNI_SHORT:
                isSame = ValueEqualsLastValue<int16_t>(lastBatch, currentBatch, columnId, lastIdx, currentRowIdx);
                break;
            case OMNI_DECIMAL128:
                isSame = ValueEqualsLastValue<Decimal128>(lastBatch, currentBatch, columnId, lastIdx, currentRowIdx);
                break;
            case OMNI_VARCHAR:
            case OMNI_CHAR:
                isSame = ValueEqualsLastValue<string_view>(lastBatch, currentBatch, columnId, lastIdx, currentRowIdx);
                break;
            case OMNI_STRING_VIEW:
                isSame = ValueEqualsLastValue<StringView>(lastBatch, currentBatch, columnId, lastIdx, currentRowIdx);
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
        if (!isSame) {
            return false;
        }
    }

    return true;
}

void WindowOperator::PaddingPartitionVecBatch(vec::VectorBatch* partitionVecBatch, int32_t rowIdx)
{
    auto outputColSize = static_cast<int32_t>(sourceTypes.GetSize());
    for (int32_t i = 0; i < outputColSize; i++) {
        auto partitionVector = partitionVecBatch->Get(i);
        auto typeId = sourceTypes.GetType(i)->GetId();
        switch (typeId) {
            case OMNI_BYTE:
                PaddingPartitionVector<int8_t>(partitionVector, rowIdx, i);
                break;
            case OMNI_INT:
            case OMNI_DATE32:
                PaddingPartitionVector<int32_t>(partitionVector, rowIdx, i);
                break;
            case OMNI_LONG:
            case OMNI_DECIMAL64:
            case OMNI_TIMESTAMP:
                PaddingPartitionVector<int64_t>(partitionVector, rowIdx, i);
                break;
            case OMNI_DOUBLE:
                PaddingPartitionVector<double>(partitionVector, rowIdx, i);
                break;
            case OMNI_FLOAT:
                PaddingPartitionVector<float>(partitionVector, rowIdx, i);
                break;
            case OMNI_BOOLEAN:
                PaddingPartitionVector<bool>(partitionVector, rowIdx, i);
                break;
            case OMNI_SHORT:
                PaddingPartitionVector<int16_t>(partitionVector, rowIdx, i);
                break;
            case OMNI_DECIMAL128:
                PaddingPartitionVector<Decimal128>(partitionVector, rowIdx, i);
                break;
            case OMNI_VARCHAR:
            case OMNI_CHAR:
                PaddingPartitionVector<std::string_view>(partitionVector, rowIdx, i);
                break;
            case OMNI_STRING_VIEW:
                PaddingPartitionVector<StringView>(partitionVector, rowIdx, i);
                break;
            case OMNI_ARRAY:
                PaddingPartitionArrayVector(partitionVector, rowIdx, i);
                break;
            case OMNI_ROW:
                PaddingPartitionRowVector(partitionVector, rowIdx, i);
                break;
        }
    }
}

template <typename T>
void WindowOperator::PaddingPartitionVector(vec::BaseVector* groupedVector, int32_t rowIdx, int32_t colIdx)
{
    if constexpr (std::is_same_v<T, std::string_view>) {
        using VarcharVector = Vector<LargeStringContainer<std::string_view>>;
        auto currentVector = static_cast<VarcharVector*>(currentBatch->Get(colIdx));
        if (currentVector->IsNull(currentVector->GetEncoding() == OMNI_ENCODING_CONST ? 0 : currentRowIdx)) {
            static_cast<VarcharVector*>(groupedVector)->SetNull(rowIdx);
        } else {
            auto value = currentVector->GetValue(currentRowIdx);
            static_cast<VarcharVector*>(groupedVector)->SetValue(rowIdx, value);
        }
    } else if constexpr (std::is_same_v<T, StringView>) {
        // Spill merge path: copy the row into the partition batch (SetValue copies a non-inline
        // payload into the destination vector's own string buffer).
        auto* source = currentBatch->Get(colIdx);
        auto* destination = static_cast<Vector<StringView>*>(groupedVector);
        if (source->IsNull(source->GetEncoding() == OMNI_ENCODING_CONST ? 0 : currentRowIdx)) {
            destination->SetNull(rowIdx);
        } else {
            const StringView value = GetStringViewValue(source, currentRowIdx);
            destination->SetValue(rowIdx, value);
        }
    } else {
        auto currentVector = static_cast<Vector<T>*>(currentBatch->Get(colIdx));
        if (currentVector->IsNull(currentVector->GetEncoding() == OMNI_ENCODING_CONST ? 0 : currentRowIdx)) {
            static_cast<Vector<T>*>(groupedVector)->SetNull(rowIdx);
        } else {
            static_cast<Vector<T>*>(groupedVector)->SetValue(rowIdx, currentVector->GetValue(currentRowIdx));
        }
    }
}

void WindowOperator::PaddingPartitionArrayVector(vec::BaseVector* groupedVector, int32_t rowIdx, int32_t colIdx)
{
    auto* srcArray = static_cast<ArrayVector*>(currentBatch->Get(colIdx));
    auto* dstArray = static_cast<ArrayVector*>(groupedVector);
    if (srcArray->IsNull(currentRowIdx)) {
        dstArray->SetNull(rowIdx);
    } else {
        // 对齐Velox：使用GetValue获取数组切片，然后设置到目标位置
        BaseVector* arraySlice = srcArray->GetValue(currentRowIdx);
        dstArray->SetValue(rowIdx, arraySlice);
        delete arraySlice; // GetValue返回的是新分配的向量，需要手动释放
    }
}

void WindowOperator::PaddingPartitionRowVector(vec::BaseVector* groupedVector, int32_t rowIdx, int32_t colIdx)
{
    auto* srcRow = static_cast<RowVector*>(currentBatch->Get(colIdx));
    auto* dstRow = static_cast<RowVector*>(groupedVector);
    if (srcRow->IsNull(currentRowIdx)) {
        dstRow->SetNull(rowIdx);
    } else {
        // For RowVector, we need to copy each field individually
        for (int i = 0; i < srcRow->ChildSize(); i++) {
            auto* srcField = srcRow->ChildAt(i).get();
            auto* dstField = dstRow->ChildAt(i).get();

            // Copy the value from source to destination
            if (srcField->IsNull(currentRowIdx)) {
                dstField->SetNull(rowIdx);
            } else {
                // 对齐Velox：使用Slice获取指定行的数据，然后Append
                BaseVector* srcSlice = srcField->Slice(currentRowIdx, 1);
                VectorHelper::AppendVector(dstField, rowIdx, srcSlice, 1);
                delete srcSlice; // Slice返回新分配的向量，需要释放
            }
        }
    }
}

} // namespace op
} // namespace omniruntime
