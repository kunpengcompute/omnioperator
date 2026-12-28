/*
 * @Copyright: Copyright (c) Huawei Technologies Co., Ltd. 2021-2023. All rights reserved.
 * @Description: lookup join implementations
 */
#ifndef __LOOKUP_JOIN_H__
#define __LOOKUP_JOIN_H__

#include <memory>
#include <optional>
#include "common_join.h"
#include "hash_builder.h"
#include "join_filter_vectorized.h"
#include "join_sub_partitioner.h"
#include "operator/filter/filter_and_project.h"
#include "operator/operator.h"
#include "operator/operator_factory.h"
#include "operator/spill/spill_merger.h"
#include "operator/spillable_operator.h"
#include "plannode/planNode.h"
#include "type/data_type.h"
#include "type/data_types.h"

namespace omniruntime {
namespace op {
class JoinSpillState;
class SpillWriter;

class LookupJoinOutputBuilder {
public:
    LookupJoinOutputBuilder(std::vector<int32_t>& probeOutputCols, const int32_t* probeOutputTypes,
                            std::vector<int32_t>& buildOutputCols, const type::DataTypes& buildOutputTypes,
                            int32_t outputRowSize);
    LookupJoinOutputBuilder(std::vector<int32_t>& probeOutputCols, const int32_t* probeOutputTypes,
                            std::vector<int32_t>& buildOutputCols, const type::DataTypes& buildOutputTypes,
                            int32_t outputRowSize, std::vector<int32_t>& outputList);
    ~LookupJoinOutputBuilder() = default;
    void AppendRow(int32_t probePosition, BaseVector*** array, uint64_t address);
    void BuildOutput(BaseVector** probeOutputColumns, JoinType joinType, bool isShuffleExchangeBuildPlan,
                     VectorBatch** outputVecBatch, BuildSide buildSide);
    void ConstructProbeColumns(VectorBatch* vectorBatch, BaseVector** probeAllColumns, int32_t rowCount);
    void BuildPassthroughProbeOutput(VectorBatch* probeInput, VectorBatch** outputVecBatch, BuildSide buildSide);
    template <bool isInnerJoin, bool isShuffleExchangeBuildPlan>
    void ConstructBuildColumns(VectorBatch* vectorBatch, int32_t rowCount);
    // Defined in the header so callers outside lookup_join.cpp (e.g. tests) can instantiate it.
    template <bool isMatched>
    ALWAYS_INLINE void AppendExistenceRow(int32_t probePosition)
    {
        probeRowCount++;
        if (probeOutputCols.size() > 0) {
            probeBuildIndex.emplace_back(probePosition, nullptr, 0, 0);
        }
        existJoinBuildIndex.emplace_back(isMatched);
    }
    void ConstructExistenceColumn(VectorBatch* vectorBatch);
    void ApplyOutputColumnOrder(VectorBatch* output, BuildSide buildSide);

    ALWAYS_INLINE int32_t GetMaxRowCount() const
    {
        return maxRowCount;
    }

    ALWAYS_INLINE bool IsFull()
    {
        return probeRowCount >= maxRowCount;
    }

    ALWAYS_INLINE bool WillFull(int32_t rowCount)
    {
        return probeRowCount + rowCount >= maxRowCount;
    }

    ALWAYS_INLINE bool IsEmpty()
    {
        return probeRowCount <= 0;
    }

    ALWAYS_INLINE void Clear()
    {
        probeRowOffset = 0;
        probeRowCount = 0;
        probeBuildIndex.clear();
        existJoinBuildIndex.clear();
    }

    static const uint32_t SHIFT_SIZE_32 = 32;
    static ALWAYS_INLINE uint64_t EncodeAddress(uint32_t rowId, uint32_t vectorBatchId)
    {
        return (static_cast<uint64_t>(rowId) << SHIFT_SIZE_32) | vectorBatchId;
    }

    static ALWAYS_INLINE uint32_t DecodeRowId(uint64_t sliceAddress)
    {
        return static_cast<uint32_t>(sliceAddress >> SHIFT_SIZE_32);
    }

    static ALWAYS_INLINE uint32_t DecodeVectorBatchId(uint64_t sliceAddress)
    {
        return static_cast<uint32_t>(sliceAddress);
    }

private:
    ALWAYS_INLINE void ConstructProbeColumnsFromPositions(VectorBatch* vectorBatch, BaseVector** probeOutputColumns,
                                                          int32_t rowCount)
    {
        auto probeOutputColsCount = probeOutputCols.size();
        auto tempIndex = probeBuildIndex.data() + probeRowOffset;
        int32_t probePositions[rowCount];
        for (int32_t i = 0; i < rowCount; ++i) {
            probePositions[i] = std::get<0>(tempIndex[i]);
        }
        for (size_t j = 0; j < probeOutputColsCount; ++j) {
            auto column = probeOutputColumns[j];
            // The Substrait/Spark schema can remain logical VARCHAR while an
            // exchange has materialized this column as physical StringView.
            // Dictionary construction is layout-sensitive: using VARCHAR here
            // reinterprets the 16-byte StringView descriptors as Varchar
            // containers, corrupting chained native broadcast joins.
            auto type = column->GetTypeId();
            // we want to keep only one level dictionary vector here
            // if the data is non-dictionary, we build dictionary to avoid data copy
            BaseVector* probeColumn = nullptr;
            if (column->GetEncoding() == vec::OMNI_ENCODING_CONST) {
                probeColumn = VectorHelper::SliceVector(column, 0, rowCount);
            } else if (column->GetEncoding() == vec::OMNI_ENCODING_ARRAY ||
                       column->GetEncoding() == vec::OMNI_ENCODING_STRUCT) {
                probeColumn = column->CopyPositions(probePositions, 0, rowCount);
            } else if (column->GetEncoding() == vec::OMNI_DICTIONARY) {
                probeColumn = VectorHelper::CopyPositionsVector(column, probePositions, 0, rowCount);
            } else if (column->GetEncoding() == vec::OMNI_ENCODING_MAP) {
                probeColumn = column->CopyPositions(probePositions, 0, rowCount);
            } else {
                probeColumn =
                    VectorHelper::CreateDictionaryVector(probePositions, rowCount, column, type, false, pool_);
            }
            vectorBatch->Append(probeColumn);
        }
    }

    ALWAYS_INLINE void ConstructProbeColumnsFromReuse(VectorBatch* vectorBatch, BaseVector** probeOutputColumns,
                                                      int32_t rowCount)
    {
        auto probeOutputColsCount = probeOutputCols.size();
        for (size_t j = 0; j < probeOutputColsCount; ++j) {
            auto column = probeOutputColumns[j];
            auto resultColumn = VectorHelper::SliceVector(column, 0, rowCount);
            vectorBatch->Append(resultColumn);
        }
    }

    ALWAYS_INLINE void ConstructProbeColumnsFromSlice(VectorBatch* vectorBatch, BaseVector** probeOutputColumns,
                                                      int32_t rowCount)
    {
        auto probeOutputColsCount = probeOutputCols.size();
        auto offset = std::get<0>(probeBuildIndex[probeRowOffset]);
        for (size_t j = 0; j < probeOutputColsCount; ++j) {
            auto column = probeOutputColumns[j];
            auto resultColumn = VectorHelper::SliceVector(column, offset, rowCount);
            vectorBatch->Append(resultColumn);
        }
    }

    static constexpr int32_t kInitialProbeBuildIndexRows = 4096;
    int32_t maxRowCount = 0;
    std::vector<int32_t> probeOutputCols;
    const int32_t* probeOutputTypes;
    std::vector<int32_t> buildOutputCols;
    std::vector<int32_t> outputList;
    DataTypes buildOutputTypes;
    int32_t probeRowCount = 0;
    int32_t probeRowOffset = 0;
    std::vector<std::tuple<int32_t, BaseVector***, uint32_t, uint32_t>> probeBuildIndex;
    std::vector<bool> existJoinBuildIndex;
    mem::OmniTaskMemoryPool* pool_ = nullptr;

public:
    void SetPool(mem::OmniTaskMemoryPool* pool)
    {
        pool_ = pool;
    }
};

class LookupJoinOperatorFactory : public OperatorFactory {
public:
    LookupJoinOperatorFactory(const type::DataTypes& probeTypes, int32_t* probeOutputCols, int32_t probeOutputColsCount,
                              int32_t* probeHashCols, int32_t probeHashColsCount, int32_t* buildOutputCols,
                              int32_t buildOutputColsCount, const type::DataTypes& buildOutputTypes,
                              HashTableVariants* hashTables, omniruntime::expressions::Expr* filterExpr,
                              bool isShuffleExchangeBuildPlan, OverflowConfig* overflowConfig);
    LookupJoinOperatorFactory(const type::DataTypes& probeTypes, int32_t* probeOutputCols, int32_t probeOutputColsCount,
                              int32_t* probeHashCols, int32_t probeHashColsCount, int32_t* buildOutputCols,
                              int32_t buildOutputColsCount, const type::DataTypes& buildOutputTypes,
                              HashTableVariants* hashTables, omniruntime::expressions::Expr* filterExpr,
                              int32_t originalProbeColsCount, bool isShuffleExchangeBuildPlan,
                              OverflowConfig* overflowConfig, int32_t* outputList = nullptr);
    ~LookupJoinOperatorFactory() override;
    static LookupJoinOperatorFactory* CreateLookupJoinOperatorFactory(
        const DataTypes& probeTypesIn, int32_t* probeOutputColsIn, int32_t probeOutputColsCount,
        int32_t* probeHashColsIn, int32_t probeHashColsCount, int32_t* buildOutputColsIn, int32_t buildOutputColsCount,
        const DataTypes& buildOutputTypesIn, int64_t hashBuilderFactoryAddr, omniruntime::expressions::Expr* filterExpr,
        bool isShuffleBuildPlan, OverflowConfig* overflowConfig);
    // this is only for LookupJoinWithExprOperator
    static LookupJoinOperatorFactory* CreateLookupJoinOperatorFactory(
        const DataTypes& probeTypesIn, int32_t* probeOutputColsIn, int32_t probeOutputColsCount,
        int32_t* probeHashColsIn, int32_t probeHashColsCount, int32_t* buildOutputColsIn, int32_t buildOutputColsCount,
        const DataTypes& buildOutputTypesIn, int64_t hashBuilderFactoryAddr, omniruntime::expressions::Expr* filterExpr,
        int32_t origProbeColsCount, bool isShuffleBuildPlan, OverflowConfig* overflowConfig,
        int32_t* outputListIn = nullptr);
    static LookupJoinOperatorFactory* CreateLookupJoinOperatorFactory(
        std::shared_ptr<const HashJoinNode> planNode, HashBuilderOperatorFactory* hashBuilderOperatorFactory,
        const config::QueryConfig& queryConfig);
    using OperatorFactory::CreateOperator;
    Operator* CreateOperator(mem::OmniTaskMemoryPool* pool) override;

    void SetJoinSpillPolicy(bool joinSpillEnabled, JoinSubPartitionConfig joinSubPartCfg = {},
                            bool passiveReclaimEnabled = false);
    void SetJoinSpillState(std::shared_ptr<JoinSpillState> joinSpillState);
    void SetEagerReleaseBuildState(bool enabled)
    {
        eagerReleaseBuildState_ = enabled;
    }

private:
    void CommonInitActions(const type::DataTypes& probeTypes, int32_t* probeOutputCols, int32_t probeOutputColsCount,
                           int32_t* probeHashCols, int32_t probeHashColsCount, int32_t* buildOutputCols,
                           int32_t buildOutputColsCount, const type::DataTypes& buildOutputTypes,
                           int32_t* outputList = nullptr);
    void JoinFilterCodeGen(Expr* filterExpr, OverflowConfig* overflowConfig);

    DataTypes probeTypes;                 // all types for probe
    std::vector<int32_t> probeOutputCols; // output columns for probe
    std::vector<int32_t> probeHashCols;   // join columns for probe
    std::vector<int32_t> probeHashColTypes;
    std::vector<int32_t> buildOutputCols; // output columns for build
    std::vector<int32_t> outputList;
    DataTypes buildOutputTypes; // output column types for build
    HashTableVariants* hashTables;
    bool isShuffleExchangeBuildPlan;
    int32_t rowSize; // estimation of rowSize
    SimpleFilter* simpleFilter = nullptr;
    // this is for lookup join with expression operator when join key and join filter both are expressions
    int32_t originalProbeColsCount;
    bool joinSpillEnabled_ = false;
    bool passiveReclaimEnabled_ = false;
    bool eagerReleaseBuildState_ = true;
    JoinSubPartitionConfig joinSubPartCfg_;
    std::shared_ptr<JoinSpillState> joinSpillState_;
};

class LookupJoinOperator
    : public Operator
    , public SpillableOperator {
public:
    LookupJoinOperator(mem::OmniTaskMemoryPool* pool, const type::DataTypes& probeTypes,
                       std::vector<int32_t>& probeOutputCols, std::vector<int32_t>& probeHashCols,
                       std::vector<int32_t>& probeHashColTypes, std::vector<int32_t>& buildOutputCols,
                       const type::DataTypes& buildOutputTypes, HashTableVariants* hashTables,
                       SimpleFilter* simpleFilter, int32_t originalProbeColsCount, int32_t outputRowSize,
                       bool isShuffleExchangeBuildPlan, bool joinSpillEnabled = false,
                       JoinSubPartitionConfig joinSubPartCfg = {}, JoinSpillState* joinSpillState = nullptr,
                       bool passiveReclaimEnabled = false);
    LookupJoinOperator(mem::OmniTaskMemoryPool* pool, const type::DataTypes& probeTypes,
                       std::vector<int32_t>& probeOutputCols, std::vector<int32_t>& probeHashCols,
                       std::vector<int32_t>& probeHashColTypes, std::vector<int32_t>& buildOutputCols,
                       const type::DataTypes& buildOutputTypes, HashTableVariants* hashTables,
                       SimpleFilter* simpleFilter, int32_t originalProbeColsCount, int32_t outputRowSize,
                       bool isShuffleExchangeBuildPlan, std::vector<int32_t>& outputList, bool joinSpillEnabled = false,
                       JoinSubPartitionConfig joinSubPartCfg = {}, JoinSpillState* joinSpillState = nullptr,
                       bool passiveReclaimEnabled = false);

    std::array<uint64_t, 3> StringViewFilterStats() const override
    {
        if (!vectorizedFilter_)
            return {0, 0, 0};
        return {vectorizedFilter_->EvaluationCalls(), vectorizedFilter_->EvaluationRows(),
                static_cast<uint64_t>(vectorizedFilter_->MaxEvaluationRows())};
    }

    LookupJoinOperator(const type::DataTypes& probeTypes, std::vector<int32_t>& probeOutputCols,
                       std::vector<int32_t>& probeHashCols, std::vector<int32_t>& probeHashColTypes,
                       std::vector<int32_t>& buildOutputCols, const type::DataTypes& buildOutputTypes,
                       HashTableVariants* hashTables, SimpleFilter* simpleFilter, int32_t originalProbeColsCount,
                       int32_t outputRowSize, bool isShuffleExchangeBuildPlan, bool joinSpillEnabled = false,
                       JoinSubPartitionConfig joinSubPartCfg = {}, JoinSpillState* joinSpillState = nullptr,
                       bool passiveReclaimEnabled = false);

    LookupJoinOperator(const type::DataTypes& probeTypes, std::vector<int32_t>& probeOutputCols,
                       std::vector<int32_t>& probeHashCols, std::vector<int32_t>& probeHashColTypes,
                       std::vector<int32_t>& buildOutputCols, const type::DataTypes& buildOutputTypes,
                       HashTableVariants* hashTables, SimpleFilter* simpleFilter, int32_t originalProbeColsCount,
                       int32_t outputRowSize, bool isShuffleExchangeBuildPlan, std::vector<int32_t>& outputList,
                       bool joinSpillEnabled = false, JoinSubPartitionConfig joinSubPartCfg = {},
                       JoinSpillState* joinSpillState = nullptr, bool passiveReclaimEnabled = false);
    ~LookupJoinOperator() override;
    int32_t AddInput(omniruntime::vec::VectorBatch* vecBatch) override;
    int32_t GetOutput(omniruntime::vec::VectorBatch** outputVecBatch) override;
    OmniStatus Close() override;
    BlockingReason IsBlocked(ContinueFuture* future) override;
    bool needsInput() override;
    void noMoreInput() override
    {
        Operator::noMoreInput();
        RefreshHasMoreProbeInput();
    }
    void setNoMoreInput(bool value) override
    {
        Operator::setNoMoreInput(value);
        RefreshHasMoreProbeInput();
    }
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
        return "LookupJoinOperator";
    }

    bool hasPendingDynamicFilters() const override;

    std::unordered_map<uint32_t, ::common::FilterPtr> getPendingDynamicFilters() override;

    void clearPendingDynamicFilters() override
    {
        dynamicFiltersPushed_ = true;
    }

    void onDynamicFiltersPushed(size_t appliedCount) override
    {
        dynamicFiltersAppliedCount_ = appliedCount;
    }

    bool IsRestoreRoundActive() const
    {
        return probeRestoreActive_;
    }

    bool UsesHandoffRestorePath() const;
    bool UsedPathARestore() const;
    uint64_t ProbeSpilledRows() const
    {
        return probeSpilledRows_;
    }
    bool NeedsUnvisitedBuildOutput() const;
    void FinishFullTableProbeAfterOuter();
    void ReleaseSharedBuildState();
    void KeepJoinSpillState(std::shared_ptr<JoinSpillState> state);
    void SetEagerReleaseBuildState(bool enabled)
    {
        eagerReleaseBuildState_ = enabled;
    }

private:
    void ReleaseThisJoinTableIfBothSidesDone();
    /// After Complete the build driver may already have deleted hashTables.
    bool HandoffComplete() const;
    void DiscardProbeSpill();

private:
    void InitFirst();
    void InitIdentityProjections(const std::vector<int32_t>& outputList);
    void MaybeEnableReplaceWithDynamicFilter();
    int32_t EmitReplacedWithDynamicFilterOutput(omniruntime::vec::VectorBatch** outputVecBatch);

    template <typename T, bool hasJoinFilter, JoinType joinType, bool hasNull>
    void ArrayJoinProbeSIMDNeon(BaseVector*** buildColumns, size_t probeHashColsCount, T&& arg,
                                ExecutionContext* contextPtr);

    template <typename T, bool hasJoinFilter, JoinType joinType>
    void DealWithProbeMatchResult(int64_t* matchRowsData, int64_t* matchSlotsData, int64_t* noMatchRowsData,
                                  int32_t matchRowCnt, int32_t noMatchRowCnt, T&& arg, ExecutionContext* contextPtr,
                                  BaseVector*** buildColumns);

    template <typename T, typename KeyType, bool hasJoinFilter, JoinType joinType, bool hasNull>
    void DealWithProbeMatchResultNeon(KeyType* hashes, KeyType* matches, int32_t len, int32_t rowStart,
                                      const int64_t* slots, const bool* isAssigned, T&& arg,
                                      ExecutionContext* contextPtr, BaseVector*** buildColumns);

    template <typename T, bool hasJoinFilter, JoinType joinType, bool hasNull>
    void ArrayJoinProbe(BaseVector*** buildColumns, size_t probeHashColsCount, T&& arg, ExecutionContext* contextPtr);
    template <bool hasJoinFilter, bool singleHT>
    void ProbeBatchForInnerJoin();
    template <bool hasJoinFilter, bool singleHT>
    void ProbeBatchForOppositeSideOuterJoin();
    template <bool hasJoinFilter, bool singleHT>
    void ProbeBatchForSameSideOuterJoin();
    template <bool hasJoinFilter, bool singleHT>
    void ProbeBatchForFullJoin();
    template <bool hasJoinFilter, bool singleHT>
    void ProbeBatchForLeftSemiJoin();
    template <bool hasJoinFilter, bool singleHT>
    void ProbeBatchForLeftAntiJoin();
    template <bool hasJoinFilter, bool singleHT>
    void ProbeBatchForExistenceJoin();
    template <bool hasJoinFilter>
    void ProbeJoinPosition(int32_t probePosition);
    bool BuildJoinPosition(uint32_t partition, uint32_t buildRowIdx, uint32_t buildBatchIdx,
                           ExecutionContext* contextPtr);
    void PrepareCurrentProbe();
    void PrepareSerializers();
    bool TrySpillPathAProbeInput(omniruntime::vec::VectorBatch* vecBatch);
    void EmitPathAExistenceMisses(omniruntime::vec::VectorBatch* source, const std::vector<int32_t>& positions);
    void ClosePathASpillWriters();
    bool LoadNextRestoreProbeInput();
    bool HasPendingRestoreProbeInput() const;
    void ApplyProbeHandoffIfReady();
    void FlushPendingPathACurInputIfNeeded();
    void MaybeFinishPathAIngest();
    void FinishFullTableProbeOnce();
    void MaybeFinishAfterProbeDrained();
    void MaybeReleaseBuildStateAfterProbe();
    void BeginRestoreUnvisitedEmit();
    bool EmitRestoreUnvisitedBuildBatch(VectorBatch** outputVecBatch);
    void EnqueueCurrentOutput();
    bool DrainPendingOutput(VectorBatch** outputVecBatch);
    void FinishRestoreRound();
    void FinishRestoreRoundAfterHeldFlush();
    bool CanReclaimHeldTable() const;
    void RefreshHasMoreProbeInput();
    void PopulateProbeHashes();
    void PopulateProbeNulls();
    /// The simple-key cache stores a non-owning KeyType between probe rows.  A
    /// StringView probe can be inline, in which case converting a copied
    /// descriptor to StringRef leaves that cache pointing at a dead stack
    /// object.  Keep type-26 on the native lookup path, but rebuild its
    /// serialized key per row instead of retaining that borrowed reference.
    bool CanCacheSingleProbeKey() const;
    void ProcessProbe();
    void ProcessVectorizedProbe();
    struct VectorizedProbeState {
        int32_t probe;
        uint32_t partition;
        std::variant<ForwardIterator<RowRefList>, ForwardIterator<RowRefListWithFlags>> next;
        bool matched{false};
        bool finished{false};
    };
    std::vector<VectorizedProbeState> vectorizedProbeStates_;
    int32_t vectorizedProbeEnd_{0};
    uint32_t GetProbePartition(int32_t probePosition) const;
    // curProbePosition is a logical index into subPartitionProbePermutation_. When the output
    // batch fills mid-batch, resume from the logical index (tmpProbePosition + 1), never from the
    // physical row this returns: under join sub-partitioning that would re-probe or skip rows.
    ALWAYS_INLINE int32_t ProbePhysicalRow(int32_t probePosition) const
    {
        if (!subPartitionProbePermutation_.empty()) {
            return subPartitionProbePermutation_[static_cast<size_t>(probePosition)];
        }
        return probePosition;
    }

    template <bool hasJoinFilter>
    ALWAYS_INLINE void InitForProbe(uint32_t partition, bool initSize = true)
    {
        if constexpr (hasJoinFilter) {
            if (initSize) {
                probeFilterColsSize = probeFilterCols.size();
                buildFilterColsSize = buildFilterCols.size();
            }
            buildFilterColPtrs = GetBuildFilterColPtrs(partition);
        }
    }

    ALWAYS_INLINE std::vector<BaseVector**>* GetBuildFilterColPtrs(uint32_t partition)
    {
        return &tableBuildFilterColPtrs[partition];
    }

    void PushBackProbeSerializer(VectorSerializerIgnoreNull& serializer)
    {
        probeSerializers.push_back(serializer);
    }

    DataTypes probeTypes;
    std::vector<int32_t> probeOutputCols;
    std::vector<int32_t> probeHashCols;
    std::vector<int32_t> probeHashColTypes;
    std::vector<int32_t> buildOutputCols;
    DataTypes probeOutputTypes;
    DataTypes buildOutputTypes;
    HashTableVariants* hashTables;

    omniruntime::vec::BaseVector** probeHashColumns = nullptr; // Vector *[join column count]
    omniruntime::vec::BaseVector** probeOutputColumns = nullptr;
    std::vector<int64_t> curProbeHashes;
    std::vector<int8_t> curProbeNulls;
    std::vector<uint32_t> curProbeSubPartitions;
    std::vector<int32_t> subPartitionProbePermutation_;

    std::unique_ptr<LookupJoinOutputBuilder> outputBuilder;
    omniruntime::vec::VectorBatch* curInputBatch = nullptr;
    int32_t curProbePosition = 0;
    JoinType joinType;
    BuildSide buildSide;
    uint32_t partitionMask = 0;
    bool isSingleHT;
    bool probeSimd;
    bool isShuffleExchangeBuildPlan;

    // this is for join filter
    SimpleFilter* simpleFilter = nullptr;
    // A physical StringView may reach a join whose logical filter fields are still VARCHAR.
    // In that case the expression-only scanner cannot select the vectorized evaluator.
    std::unique_ptr<VectorizedRowFilter> vectorizedFilter_;
    // Preferred over vectorizedFilter_ when every residual leaf is side-local (see SideLocalJoinFilter).
    std::unique_ptr<SideLocalJoinFilter> sideLocalFilter_;
    bool TryEnableSideLocalFilter(int32_t totalColSlots);
    void EnableVectorizedFilterForPhysicalStringView(int32_t probePosition);
    int32_t lastFilterProbePosition_ = 0;
    int32_t originalProbeColsCount;
    std::vector<int32_t> probeFilterCols;
    std::vector<int32_t> buildFilterCols;
    int32_t* probeFilterTypeIds = nullptr;
    int32_t* buildFilterTypeIds = nullptr;
    omniruntime::vec::BaseVector** probeFilterColumns = nullptr;
    int64_t* values = nullptr;
    bool* nulls = nullptr;
    int32_t* lengths = nullptr;
    std::vector<std::vector<BaseVector**>> tableBuildFilterColPtrs;
    bool firstVecBatch = true;
    std::vector<VectorSerializerIgnoreNull> probeSerializers;
    std::vector<BaseVector**>* buildFilterColPtrs = nullptr;
    size_t probeFilterColsSize = 0;
    size_t buildFilterColsSize = 0;
    bool joinSpillEnabled_ = false;
    bool passiveReclaimEnabled_ = false;
    bool eagerReleaseBuildState_ = true;
    bool spillableRegistered_ = false;
    JoinSubPartitionConfig joinSubPartCfg_;
    JoinSpillState* joinSpillState_ = nullptr;
    std::shared_ptr<JoinSpillState> joinSpillStateKeep_;
    /// Initialized from NeedsUnvisitedBuildOutput() after joinType/buildSide.
    /// Cleared when outer / restore-unvisited for this join is done. Guard
    /// MaybeRelease with this bit, not the type predicate.
    bool unvisitedBuildOutputPending_ = false;
    std::vector<std::vector<SpillFileInfo>> probeSpillFiles_;
    std::vector<std::unique_ptr<SpillWriter>> pathAWriters_;
    std::unique_ptr<SpillReader> probeRestoreReader_;
    omniruntime::vec::VectorBatch* pendingRestoreProbeBatch_ = nullptr;
    std::optional<uint64_t> pathARunId_;
    std::vector<uint32_t> pathASpillPartitionIds_;
    bool probePathAActive_ = false;
    bool probeRestoreActive_ = false;
    bool restoreRoundHasProbed_ = false;
    uint32_t probeRestorePartitionId_ = 0;
    uint64_t lastSeenHandoffGeneration_ = 0;
    size_t probeSpillReadFileIndex_ = 0;
    uint64_t probeSpilledRows_ = 0;
    bool dynamicFiltersPushed_ = false;
    size_t dynamicFiltersAppliedCount_ = 0;
    bool canReplaceWithDynamicFilter_ = false;
    bool restoreUnvisitedEmitPending_ = false;
    size_t restoreUnvisitedEmitNext_ = 0;
    std::vector<std::pair<uint32_t, uint32_t>> restoreUnvisitedEmitAddrs_;
    bool probeFullTableFinishedMarked_ = false;
    std::vector<omniruntime::vec::VectorBatch*> pendingProbeOutputs_;
};
} // namespace op
} // namespace omniruntime
#endif
