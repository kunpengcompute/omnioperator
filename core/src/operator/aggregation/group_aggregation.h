/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2021-2024. All rights reserved.
 * Description: Hash Aggregation Header
 */
#ifndef GROUP_AGGREGATION_H
#define GROUP_AGGREGATION_H

#include <atomic>

#include "aggregation.h"
#include "definitions.h"
#include "group_aggregation_sort.h"
#include "operator/aggregation/aggregator/aggregator_factory.h"
#include "operator/aggregation/aggregator/only_aggregator_factory.h"
#include "operator/config/operator_config.h"
#include "operator/execution_context.h"
#include "operator/filter/filter_and_project.h"
#include "operator/hash_util.h"
#include "operator/hashmap/array_map.h"
#include "operator/hashmap/column_marshaller.h"
#include "operator/hashmap/vector_analyzer.h"
#include "operator/pages_index.h"
#include "operator/sort/sorted_spill.h"
#include "operator/spillable_operator.h"
#include "operator/util/operator_util.h"
#include "type/data_type.h"
#include "type/data_types.h"

namespace omniruntime::op {
using namespace vec;

class HashAggregationOperatorFactory;

class HashAggregationOperator;

class HashAggregationOperator
    : public AggregationCommonOperator
    , public SpillableOperator {
public:
    // Pool-bound ctor — forwards pool to AggregationCommonOperator(pool, ...).
    HashAggregationOperator(omniruntime::mem::OmniTaskMemoryPool* pool, std::vector<ColumnIndex>& groupByCols,
                            std::vector<std::vector<int32_t>>& aggInputCols, uint32_t aggInputColsSize,
                            std::vector<DataTypes>& aggInputTypes, std::vector<DataTypes>& aggOutputTypes,
                            std::vector<std::unique_ptr<Aggregator>>&& aggs, std::vector<bool>& inputRaws,
                            std::vector<bool>& outputPartials, const std::vector<int8_t>& hasAggFilters,
                            const OperatorConfig& operatorConfig, std::vector<uint32_t> aggFuncTypesVector,
                            AggregationNode::Step step)
        : AggregationCommonOperator(pool, std::move(aggs), inputRaws, outputPartials),
          groupByCols(groupByCols),
          aggInputCols(aggInputCols),
          aggInputColsSize(aggInputColsSize),
          aggInputTypes(aggInputTypes),
          aggOutputTypes(aggOutputTypes),
          hasAggFilters(hasAggFilters),
          operatorConfig(operatorConfig)
    {
        setUbBorrowEnabled(operatorConfig.GetUbPolicy().borrow);
        isStepPartials = isPartialOutput(step) && !groupByCols.empty();
        // The memory-driven flush is eligible for a grouped partial step. A
        // first/last aggregation (excluded from isStepPartials below) stays
        // eligible only in the shape Spark's count-distinct rewrite produces,
        // first/last(x, ignoreNulls) FILTER (gid = 0): there each group has
        // one non-null candidate, so the order in which flushed states reach
        // the final aggregation cannot change the result. For any other
        // first/last a flush would let that order pick the value, and the
        // shuffle writer does not keep flush order once it has spilled
        // (in-memory batches are written before the older spilled segments).
        partialFlushEligible_ = isStepPartials;
        for (size_t aggIdx = 0; aggIdx < aggFuncTypesVector.size(); ++aggIdx) {
            const auto i = aggFuncTypesVector[aggIdx];
            const bool ignoreNull = i == OMNI_AGGREGATION_TYPE_FIRST_IGNORENULL ||
                                    i == OMNI_AGGREGATION_TYPE_LAST_IGNORENULL;
            const bool includeNull = i == OMNI_AGGREGATION_TYPE_FIRST_INCLUDENULL ||
                                     i == OMNI_AGGREGATION_TYPE_LAST_INCLUDENULL;
            if (!ignoreNull && !includeNull) {
                continue;
            }
            isStepPartials = false;
            const bool filtered = aggIdx < hasAggFilters.size() && hasAggFilters[aggIdx] == 1;
            if (!ignoreNull || !filtered) {
                partialFlushEligible_ = false;
            }
        }
        for (auto hasFilter : hasAggFilters) {
            if (hasFilter == 1) {
                aggFiltersCount++;
            }
        }
    }

    ~HashAggregationOperator() override;

    int32_t AddInput(VectorBatch* data) override;

    int32_t GetOutput(VectorBatch** outputVecBatch) override;

    OmniStatus Init() override;

    OmniStatus Close() override;

    uint64_t reclaimableBytes() const override;
    int64_t reclaim(int64_t targetBytes) override;
    bool isInNonReclaimableSection() const noexcept override
    {
        return Operator::isInNonReclaimableSection();
    }
    Operator* operatorBase() noexcept override
    {
        return this;
    }
    const char* reclaimableName() const noexcept override
    {
        return kHashAggDonorName;
    }

    template <typename Serialize>
    void Emplace(Serialize& emplaceKey, VectorBatch* vecBatch, BaseVector** groupVectors, int32_t groupColNum);

    void EmplaceToArrayMap(VectorBatch* vecBatch, BaseVector* groupVector);

    template <typename T, typename GroupMap>
    void InsertValueToArrayMap(GroupMap& arrayMap, BaseVector* groupVector, int32_t rowIdx);

    mem::UbPolicy GetUbPolicy() const noexcept
    {
        return operatorConfig.GetUbPolicy();
    }

    uint64_t GetSpilledBytes() override;
    uint64_t GetDiskSpilledBytes() const
    {
        return spill.diskBytes;
    }

    uint64_t GetUsedMemBytes() override;

    uint64_t GetTotalMemBytes() override;

    std::vector<uint64_t> GetSpecialMetricsInfo() override;

    uint64_t GetHashMapUniqueKeys() override;

    VectorBatch* AlignSchema(VectorBatch* inputVecBatch) override;

    bool isPartialOutput(AggregationNode::Step step)
    {
        return step == AggregationNode::Step::K_PARTIAL || step == AggregationNode::Step::K_INTERMEDIATE;
    }

    void SetRowCountPerBatch(int32_t rowCount)
    {
        this->rowsPerBatch = rowCount;
    }

    bool IsStepPartials() const
    {
        return isStepPartials;
    }

    /// Memory-driven partial flush, Velox HashAggregation semantics: once the
    /// partial table holds more than maxBytes the operator stops taking input
    /// (needsInput() == false), emits the table through GetOutput, resets it and
    /// continues. maxExtendedBytes is the one-time larger cap granted after a
    /// flush whose reduction was worth keeping. 0 disables the flush.
    void SetPartialFlushMemory(uint64_t maxBytes, uint64_t maxExtendedBytes);

    bool IsPartialFlushing() const
    {
        return partialFull_;
    }

    /// Whether this aggregation may flush mid-input at all (grouped partial step; a first/last
    /// aggregation only in the count-distinct rewrite's shape, see the constructor).
    bool PartialFlushEligible() const
    {
        return partialFlushEligible_;
    }

    /// Called by the wrapper when its row-ratio rule abandons partial
    /// aggregation: the pending flush is dropped so the remaining table drains
    /// through the normal finished-output path. Never called while a flush is
    /// being emitted. The memory-driven flush itself never abandons; its cap
    /// follows the reduction instead (CompletePartialFlush).
    void CancelPartialFlush()
    {
        partialFull_ = false;
    }

    uint64_t PartialFlushTimes() const
    {
        return flushTimes_;
    }

    /// Growth of the flush cap: the first table of the operator may grow past
    /// the cap up to limitBytes instead of being flushed, when the task can
    /// reserve the growth plus the room its flush needs (TryGrowPartialCap).
    /// SetPartialFlushMemory sets both values; these two override them.
    void SetPartialGrowLimit(uint64_t limitBytes)
    {
        partialGrowLimit_ = limitBytes;
    }

    /// Room for the flush: a cap may grow only when the task can also reserve
    /// drainPct percent of the new cap on top of the growth. The table stays
    /// resident while its groups are copied into the operator downstream, so a
    /// table that took all the free memory leaves none for that copy.
    void SetPartialDrainPct(uint32_t drainPct)
    {
        partialDrainPct_ = drainPct;
    }

    uint64_t PartialGrowDenied() const
    {
        return growDenied_;
    }

    uint64_t PartialGrowTimes() const
    {
        return growTimes_;
    }

    /// Batches a table marked for its flush took without expanding.
    uint64_t PartialExpansionHeldBatches() const
    {
        return expansionHeldBatches_;
    }

    uint64_t PartialFlushCap() const
    {
        return maxPartialAggregationMemory_;
    }

    /// Distinct groups seen so far: in the table + flushed + spilled.
    uint64_t CumulativeDistinctKeys();

    bool needsInput() override;

private:
    friend class HashAggregationWithExprOperator;
    friend struct HashAggResidentTestPeer;

    int32_t InitMaxRowCountAndOutputTypes();

    void InitSpillInfos();

    ErrorCode SpillHashMap();

    uint64_t EstimateRehashReservation(uint64_t incomingRows) const;

    uint64_t HashmapFreeSlots() const;

    void HoldHashmapExpansion(bool held);

    void EnsureReservationPctsCached();

    void EnsureInputFits(const VectorBatch* vecBatch);

    void ReinitializeHashmapAfterRelease();

    uint64_t EstimateReclaimableBytes(bool localOnly) const;
    void EnsureOutputFits();

    ErrorCode SpillToDisk();

    ErrorCode SpillArrayTable();

    void SetVectors(VectorBatch* output, const std::vector<DataTypePtr>& types, int32_t rowCount);

    template <typename Deserialize>
    int32_t Output(Deserialize& deserializeHashmap, VectorBatch** outputVecBatch);

    void SetGroupByColumnsHandleType(HandleType t);

    friend class HashAggregationOperatorFactory;

    template <typename V, typename D>
    friend void FillValueImpl(BaseVector* vector, int32_t rowIndex, const AggregateState& state);

    friend void FillVarcharValue(BaseVector* vector, int32_t rowIndex, const AggregateState& state);

    void InitState(int64_t aggStateAddress);

    void ProcessStates(VectorBatch* vecBatch);

    template <typename T>
    inline void InsertAggStatesToArrayMap(T* hashes, int32_t vecLanes, bool* isAssigned, int64_t* slots,
                                          mem::SimpleArenaAllocator& arenaAllocator, int32_t probePosition);

    template <typename T, bool hasNull>
    void ArrayGroupProbeSIMD(BaseVector* groupVector, VectorBatch* vecBatch);

    void ResizeArrayMap(int64_t oldMin);

    void MoveEntryArrayTableToHashMap(int64_t minValue);

    template <bool hasAgg, typename T>
    void TraverseArrayMapGetOutput(BaseVector* groupVector, std::vector<AggregateState*>* states, int64_t minValue);

    template <bool hasAgg>
    void TraverseArrayMap(BaseVector* groupVector, std::vector<AggregateState*>* states);

    void TraverseArrayMapToGetOneResult(VectorBatch* output);

    void GetOutputFromDisk(VectorBatch** outputVecBatch);

    VectorBatch* CurrentSpillBatch(bool& equalAcrossStreams);

    bool PopSpillRowAndCheckGroupEnd(bool equalAcrossStreams);

    VectorBatch* GetOutputFromDiskWithoutAgg(VectorBatch* output);

    VectorBatch* GetOutputFromDiskWithAgg(VectorBatch* output);

    void SetStateOutputVecBatch(VectorBatch* outputVecBatch, int32_t rowCount, int32_t groupColNum, int32_t aggNum);

    void CalcAndSetStatesSize();

    ALWAYS_INLINE size_t GetElementsSize();

    ALWAYS_INLINE void ReleaseHashmapCapacity();

    void ReleaseFinishedOutputState();

    uint64_t PartialTableBytes();

    bool PartialFlushPreferredOverSpill();
    /// A capped partial table that still returns its memory by flushing.
    bool PartialFlushActive() const;

    void MaybeMarkPartialFull();
    bool TryGrowPartialCap(uint64_t tableBytes);

    void FinishOutput(int32_t outputRows);

    void CompletePartialFlush(int32_t outputRows);

    std::vector<ColumnIndex> groupByCols;
    std::vector<std::vector<int32_t>> aggInputCols;
    uint32_t aggInputColsSize;
    std::vector<DataTypes> aggInputTypes;
    std::vector<DataTypes> aggOutputTypes;
    std::vector<type::DataTypePtr> outputTypes;
    HandleType groupByColumnsHandleType = HandleType::serialize;
    std::unique_ptr<TaperColumnSerializeHandler> serialize = nullptr;
    std::unique_ptr<DefaultArrayMap<AggregateState>> arrayTable = nullptr;

    std::unique_ptr<TaperGroupbySingleFixHandler<int16_t>> fixedInt16 = nullptr;
    std::unique_ptr<TaperGroupbySingleFixHandler<int32_t>> fixedInt32 = nullptr;
    std::unique_ptr<TaperGroupbySingleFixHandler<int64_t>> fixedInt64 = nullptr;
    std::unique_ptr<TaperGroupbySingleFixHandler<int32_t, true>> packedInt32 = nullptr;
    std::unique_ptr<TaperGroupbySingleFixHandler<int64_t, true>> packedInt64 = nullptr;
    std::unique_ptr<TaperGroupbySingleFixHandler<omniruntime::type::int128_t, true>> packedInt128 = nullptr;
    bool isInited = false;

    OutputState outputState;

    template <typename Deserialize>
    void TraverseHashmapToGetOneResult(Deserialize& deserializeHashmap, VectorBatch* output);

    int32_t rowsPerBatch;
    std::vector<int8_t> hasAggFilters;
    int32_t aggFiltersCount = 0;
    int64_t memoryChunkSize = 0;

    // for spill
    bool isStepPartials = true;
    OperatorConfig operatorConfig;
    SortedSpill spill;
    std::vector<SortOrder> sortOrders;
    std::vector<int32_t> groupByCloIdx;
    uint64_t spillTotalRowCount = 0;
    uint64_t spillRowOffset = 0;
    // Borrowed from the merger until Pop(). May be the first row of the next output batch.
    VectorBatch* compactedBatch_ = nullptr;
    std::unique_ptr<AggregateState[]> groupStates = nullptr;
    std::vector<AggregateState*> rowStates;
    uint64_t usedMemBytes = 0;
    uint64_t totalMemBytes = 0;
    std::vector<type::DataTypePtr> aggTypes;
    std::vector<type::DataTypePtr> spillTypes;
    OutputState spillOutputState;
    bool hasSpill = false;
    std::unique_ptr<AggregationSort> aggregationSort = nullptr;
    int32_t totalAggStatesSize = 0;
    VectorAnalyzer* vectorAnalyzer = nullptr;
    std::vector<AggregateState*> rowsAggStates;
    std::vector<AggregateState*> currentRowStates;
    std::vector<AggregateState*> newGroupStates;
    int8_t resizeArrayMapCnt = 0;
    std::atomic<bool> reclaimInProgress_{false};
    bool hashmapCapacityReleased_ = false;
    bool outputStarted_ = false;

    // Memory-driven partial flush state (see SetPartialFlushMemory). flushedRows_
    // and spilledRows_ keep GetHashMapUniqueKeys() cumulative: the wrapper's
    // abandon rule compares distinct keys against cumulative input rows, and a
    // reclaim empties the in-memory table without resetting that input count.
    uint64_t maxPartialAggregationMemory_ = 0;
    uint64_t maxExtendedPartialAggregationMemory_ = 0;
    bool partialFlushEligible_ = false;
    bool partialFull_ = false;
    bool partialFlushing_ = false;
    uint64_t basePartialAggregationMemory_ = 0;
    uint64_t partialInputRowsSinceFlush_ = 0;
    uint64_t flushedRows_ = 0;
    uint64_t spilledRows_ = 0;
    uint64_t flushTimes_ = 0;
    // Growth of the first table past the cap (TryGrowPartialCap): the limit, the
    // room a growth leaves for the flush, and whether the first flush has given
    // its verdict.
    uint64_t partialGrowLimit_ = 0;
    uint32_t partialDrainPct_ = 0;
    bool partialGrowthDecided_ = false;
    uint64_t growTimes_ = 0;
    uint64_t expansionHeldBatches_ = 0;
    uint64_t growDenied_ = 0;

    // QueryConfig is immutable for a query's lifetime (QueryConfig.h). Cache the
    // clamped reservation percentages once instead of copying QueryConfig and
    // re-parsing the config map on every AddInput. Defaults mirror QueryConfig's
    // kDefaultPct values; EnsureReservationPctsCached() fills them on first use.
    int32_t minSpillableReservationPct_{5};
    int32_t spillableReservationGrowthPct_{10};
    bool reservationPctsCached_{false};
};

class HashAggregationOperatorFactory : public AggregationCommonOperatorFactory {
public:
    /*
     * @param groupByCol      the col index which is used as group column in VectorBatch
     * @param groupInputTypes all the group types
     * @param aggsCols        aggsCols contains all aggregators 's all agg col index
     * @param aggInputTypes   input types of all aggregators
     * @param aggOutputTypes  output types of all aggregators
     * @param aggFuncTypes    func types of aggregators
     * @param maskColsVector  mask col index in VectorBatch
     * @param inputRaws       whether the input VectorBatch is raw, the input raw is true in the first stage
     * @param outputPartials  whether the output VectorBatch is partial result
     * @param operatorConfig  the operator config
     */
    HashAggregationOperatorFactory(std::vector<uint32_t>& groupByCol, const DataTypes& groupInputTypes,
                                   std::vector<std::vector<uint32_t>>& aggsCols, std::vector<DataTypes>& aggInputTypes,
                                   std::vector<DataTypes>& aggOutputTypes, std::vector<uint32_t>& aggFuncTypes,
                                   std::vector<uint32_t>& maskColsVector, std::vector<bool> inputRaws,
                                   std::vector<bool> outputPartials, const OperatorConfig& operatorConfig)
        : AggregationCommonOperatorFactory(inputRaws, outputPartials, maskColsVector,
                                           operatorConfig.GetOverflowConfig()->IsOverflowAsNull(),
                                           operatorConfig.IsStatisticalAggregate()),
          groupByColsVector(groupByCol),
          groupByTypes(groupInputTypes),
          aggsInputColsVector(aggsCols),
          aggInputTypes(aggInputTypes),
          aggOutputTypes(aggOutputTypes),
          aggFuncTypesVector(aggFuncTypes),
          operatorConfig(operatorConfig)
    {
    }

    HashAggregationOperatorFactory(std::vector<uint32_t>& groupByCol, const DataTypes& groupInputTypes,
                                   std::vector<std::vector<uint32_t>>& aggsCols, std::vector<DataTypes>& aggInputTypes,
                                   std::vector<DataTypes>& aggOutputTypes, std::vector<uint32_t>& aggFuncTypes,
                                   std::vector<uint32_t>& maskColsVector, std::vector<bool> inputRaws,
                                   std::vector<bool> outputPartials, bool overflowAsNull = false,
                                   bool isStatisticalAggregate = false)
        : AggregationCommonOperatorFactory(inputRaws, outputPartials, maskColsVector, overflowAsNull),
          groupByColsVector(groupByCol),
          groupByTypes(groupInputTypes),
          aggsInputColsVector(aggsCols),
          aggInputTypes(aggInputTypes),
          aggOutputTypes(aggOutputTypes),
          aggFuncTypesVector(aggFuncTypes)
    {
    }

    /*
     * @param groupByCol      the col index which is used as group column in VectorBatch
     * @param groupInputTypes all the group types
     * @param aggsCols        aggsCols contains all aggregators 's all agg col index
     * @param aggInputTypes   input types of all aggregators
     * @param aggOutputTypes  output types of all aggregators
     * @param aggFuncTypes    func types of aggregators
     * @param maskColsVector  mask col index in VectorBatch
     * @param inputRaws       whether the input VectorBatch is raw, the input raw is true in the first stage
     * @param outputPartials  whether the output VectorBatch is partial result
     * @param hasAggFilters   whether handle the agg filter when AddInput
     * @param operatorConfig  the operator config
     * this is for HashAggregationWithExprOperatorFactory
     */
    HashAggregationOperatorFactory(std::vector<uint32_t>& groupByCol, const DataTypes& groupInputTypes,
                                   std::vector<std::vector<uint32_t>>& aggsCols, std::vector<DataTypes>& aggInputTypes,
                                   std::vector<DataTypes>& aggOutputTypes, std::vector<uint32_t>& aggFuncTypes,
                                   std::vector<uint32_t>& maskColsVector, std::vector<bool> inputRaws,
                                   std::vector<bool> outputPartials, const std::vector<int8_t>& hasAggFilters,
                                   const OperatorConfig& operatorConfig, AggregationNode::Step step,
                                   const std::vector<std::string>& aggUdafNames = {})
        : AggregationCommonOperatorFactory(inputRaws, outputPartials, maskColsVector,
                                           operatorConfig.GetOverflowConfig()->IsOverflowAsNull(),
                                           operatorConfig.IsStatisticalAggregate()),
          groupByColsVector(groupByCol),
          groupByTypes(groupInputTypes),
          aggsInputColsVector(aggsCols),
          aggInputTypes(aggInputTypes),
          aggOutputTypes(aggOutputTypes),
          aggFuncTypesVector(aggFuncTypes),
          aggUdafNamesVector(aggUdafNames),
          hasAggFilters(hasAggFilters),
          operatorConfig(operatorConfig),
          step(step)
    {
    }

    ~HashAggregationOperatorFactory() override = default;

    using OperatorFactory::CreateOperator;
    // Pool-bound override
    Operator* CreateOperator(omniruntime::mem::OmniTaskMemoryPool* pool) override;

    OmniStatus Init() override;

    OmniStatus Close() override;

private:
    std::vector<uint32_t> groupByColsVector;
    std::vector<int32_t> groupByColIndices;
    DataTypes groupByTypes;
    std::vector<std::vector<uint32_t>> aggsInputColsVector;
    std::vector<std::vector<int32_t>> aggsInputCols;
    std::vector<std::vector<uint32_t>> aggOutputColsVector;
    std::vector<DataTypes> aggInputTypes;
    std::vector<DataTypes> aggOutputTypes;
    std::vector<uint32_t> aggFuncTypesVector;
    std::vector<std::string> aggUdafNamesVector;
    std::vector<std::unique_ptr<AggregatorFactory>> aggregatorFactories;
    HandleType handleType;
    std::vector<int8_t> hasAggFilters;
    OperatorConfig operatorConfig;
    AggregationNode::Step step;
    void ChooseGroupByType();
};
} // end of namespace omniruntime::op
#endif
