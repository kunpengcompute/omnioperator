/*
 * @Copyright: Copyright (c) Huawei Technologies Co., Ltd. 2021-2024. All rights reserved.
 * @Description: lookup join implementations
 */
#include "lookup_join.h"
#include <algorithm>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <sstream>
#include <utility>
#include <vector>
#include "hash_builder.h"
#include "join_spill_state.h"
#include "memory/ub_policy.h"
#include "operator/omni_id_type_vector_traits.h"
#include "operator/reclaim_context.h"
#include "operator/spill/spiller.h"
#include "operator/util/operator_util.h"
#include "reader/common/Filter.h"
#include "row_ref.h"
#include "simd/simd.h"
#include "type/data_type.h"
#include "util/debug.h"
#include "vector/large_string_container.h"
#include "vector/vector_helper.h"

static constexpr int8_t BUFFER_SIZE = 8;

using namespace omniruntime::vec;
namespace omniruntime::op {
namespace {

template <DataTypeId typeId>
void AppendUnvisitedBuildValue(VectorBatch* vectorBatch, int32_t destCol, int32_t destRowIndex, uint32_t srcRowIndex,
                               BaseVector* src)
{
    using Type = typename NativeAndVectorType<typeId>::type;
    using VectorT = typename NativeAndVectorType<typeId>::vector;
    using DictVector = typename NativeAndVectorType<typeId>::dictVector;

    auto destVector = static_cast<VectorT*>(vectorBatch->Get(destCol));
    if (src->IsNull(srcRowIndex)) {
        destVector->SetNull(destRowIndex);
        return;
    }
    Type value;
    if (src->GetEncoding() == OMNI_ENCODING_CONST) {
        value = static_cast<vec::ConstVector<Type>*>(src)->GetConstValue();
    } else if (src->GetEncoding() == OMNI_DICTIONARY) {
        value = static_cast<DictVector*>(src)->GetValue(srcRowIndex);
    } else {
        value = static_cast<VectorT*>(src)->GetValue(srcRowIndex);
    }
    destVector->SetValue(destRowIndex, value);
}

} // namespace

void LookupJoinOperatorFactory::CommonInitActions(const type::DataTypes& probeTypes, int32_t* probeOutputCols,
                                                  int32_t probeOutputColsCount, int32_t* probeHashCols,
                                                  int32_t probeHashColsCount, int32_t* buildOutputCols,
                                                  int32_t buildOutputColsCount, const type::DataTypes& buildOutputTypes,
                                                  int32_t* outputList)
{
    int32_t tempProbeHashColTypes[probeHashColsCount];
    auto probeTypeIds = probeTypes.GetIds();
    for (int32_t i = 0; i < probeHashColsCount; i++) {
        tempProbeHashColTypes[i] = probeTypeIds[probeHashCols[i]];
    }
    if (probeOutputCols != nullptr) {
        this->probeOutputCols = std::vector<int>(probeOutputCols, probeOutputCols + probeOutputColsCount);
    }
    this->probeHashCols = std::vector<int>(probeHashCols, probeHashCols + probeHashColsCount);
    if (buildOutputCols != nullptr) {
        this->buildOutputCols = std::vector<int>(buildOutputCols, buildOutputCols + buildOutputColsCount);
    }
    if (outputList != nullptr) {
        this->outputList = std::vector<int>(outputList, outputList + buildOutputColsCount + probeOutputColsCount);
    }
    this->probeHashColTypes = std::vector<int32_t>(tempProbeHashColTypes, tempProbeHashColTypes + probeHashColsCount);
    this->rowSize = OperatorUtil::GetOutputRowSize(probeTypes.Get(), probeOutputCols, probeOutputColsCount);
    if (buildOutputColsCount != 0) {
        this->rowSize += OperatorUtil::GetRowSize(buildOutputTypes.Get());
    }
}

LookupJoinOperatorFactory::LookupJoinOperatorFactory(
    const type::DataTypes& probeTypes, int32_t* probeOutputCols, int32_t probeOutputColsCount, int32_t* probeHashCols,
    int32_t probeHashColsCount, int32_t* buildOutputCols, int32_t buildOutputColsCount,
    const type::DataTypes& buildOutputTypes, HashTableVariants* hashTables, omniruntime::expressions::Expr* filterExpr,
    bool isShuffleExchangeBuildPlan, OverflowConfig* overflowConfig)
    : probeTypes(probeTypes),
      buildOutputTypes(buildOutputTypes),
      hashTables(hashTables),
      isShuffleExchangeBuildPlan(isShuffleExchangeBuildPlan),
      originalProbeColsCount(probeTypes.GetSize())
{
    CommonInitActions(probeTypes, probeOutputCols, probeOutputColsCount, probeHashCols, probeHashColsCount,
                      buildOutputCols, buildOutputColsCount, buildOutputTypes);
    std::visit([&](auto&& arg) { arg.SetProbeTypes(&(this->probeTypes)); }, *hashTables);
    JoinFilterCodeGen(filterExpr, overflowConfig);
}

LookupJoinOperatorFactory::LookupJoinOperatorFactory(
    const type::DataTypes& probeTypes, int32_t* probeOutputCols, int32_t probeOutputColsCount, int32_t* probeHashCols,
    int32_t probeHashColsCount, int32_t* buildOutputCols, int32_t buildOutputColsCount,
    const type::DataTypes& buildOutputTypes, HashTableVariants* hashTables, omniruntime::expressions::Expr* filterExpr,
    int32_t originalProbeColsCount, bool isShuffleExchangeBuildPlan, OverflowConfig* overflowConfig,
    int32_t* outputList)
    : probeTypes(probeTypes),
      buildOutputTypes(buildOutputTypes),
      hashTables(hashTables),
      isShuffleExchangeBuildPlan(isShuffleExchangeBuildPlan),
      originalProbeColsCount(originalProbeColsCount)
{
    CommonInitActions(probeTypes, probeOutputCols, probeOutputColsCount, probeHashCols, probeHashColsCount,
                      buildOutputCols, buildOutputColsCount, buildOutputTypes, outputList);
    std::visit([&](auto&& arg) { arg.SetProbeTypes(&(this->probeTypes)); }, *hashTables);
    JoinFilterCodeGen(filterExpr, overflowConfig);
}

LookupJoinOperatorFactory::~LookupJoinOperatorFactory()
{
    delete simpleFilter;
    simpleFilter = nullptr;
}

LookupJoinOperatorFactory* LookupJoinOperatorFactory::CreateLookupJoinOperatorFactory(
    const DataTypes& probeTypesIn, int32_t* probeOutputColsIn, int32_t probeOutputColsCount, int32_t* probeHashColsIn,
    int32_t probeHashColsCount, int32_t* buildOutputColsIn, int32_t buildOutputColsCount,
    const DataTypes& buildOutputTypesIn, int64_t hashBuilderFactoryAddr, omniruntime::expressions::Expr* filterExpr,
    bool isShuffleBuildPlan, OverflowConfig* overflowConfig)
{
    auto hashBuilderFactory = reinterpret_cast<HashBuilderOperatorFactory*>(hashBuilderFactoryAddr);
    auto pOperatorFactory = new LookupJoinOperatorFactory(
        probeTypesIn, probeOutputColsIn, probeOutputColsCount, probeHashColsIn, probeHashColsCount, buildOutputColsIn,
        buildOutputColsCount, buildOutputTypesIn, hashBuilderFactory->GetHashTablesVariants(), filterExpr,
        isShuffleBuildPlan, overflowConfig);
    pOperatorFactory->SetEagerReleaseBuildState(!hashBuilderFactory->IsPrebuilt() &&
                                                hashBuilderFactory->GetBroadcastHashTableId().empty());
    return pOperatorFactory;
}

LookupJoinOperatorFactory* LookupJoinOperatorFactory::CreateLookupJoinOperatorFactory(
    const DataTypes& probeTypesIn, int32_t* probeOutputColsIn, int32_t probeOutputColsCount, int32_t* probeHashColsIn,
    int32_t probeHashColsCount, int32_t* buildOutputColsIn, int32_t buildOutputColsCount,
    const DataTypes& buildOutputTypesIn, int64_t hashBuilderFactoryAddr, omniruntime::expressions::Expr* filterExpr,
    int32_t origProbeColsCount, bool isShuffleBuildPlan, OverflowConfig* overflowConfig, int32_t* outputListIn)
{
    auto hashBuilderFactory = reinterpret_cast<HashBuilderOperatorFactory*>(hashBuilderFactoryAddr);
    auto pOperatorFactory = new LookupJoinOperatorFactory(
        probeTypesIn, probeOutputColsIn, probeOutputColsCount, probeHashColsIn, probeHashColsCount, buildOutputColsIn,
        buildOutputColsCount, buildOutputTypesIn, hashBuilderFactory->GetHashTablesVariants(), filterExpr,
        origProbeColsCount, isShuffleBuildPlan, overflowConfig, outputListIn);
    pOperatorFactory->SetEagerReleaseBuildState(!hashBuilderFactory->IsPrebuilt() &&
                                                hashBuilderFactory->GetBroadcastHashTableId().empty());
    return pOperatorFactory;
}

LookupJoinOperatorFactory* LookupJoinOperatorFactory::CreateLookupJoinOperatorFactory(
    std::shared_ptr<const HashJoinNode> planNode, HashBuilderOperatorFactory* hashBuilderOperatorFactory,
    const config::QueryConfig& queryConfig)
{
    // Extract necessary information from planNode
    auto joinType = planNode->GetJoinType();
    auto buildOutputTypes = planNode->RightOutputType();
    auto buildOutputColsCount = buildOutputTypes->GetSize();
    if (planNode->IsLeftSemi() || planNode->IsLeftAnti()) {
        buildOutputColsCount = 0;
    } else if (planNode->IsExistence()) {
        buildOutputColsCount = 1;
        buildOutputTypes = std::make_shared<DataTypes>(DataTypes({BooleanType()}));
    }
    std::vector<int32_t> buildOutputCols;
    if (planNode->IsExistence()) {
        buildOutputCols.emplace_back(1);
    } else {
        for (size_t index = 0; index < buildOutputColsCount; index++) {
            buildOutputCols.emplace_back(index);
        }
    }

    auto probeOutputTypes = planNode->LeftOutputType();
    auto probeOutputColsCount = probeOutputTypes->GetSize();
    std::vector<int32_t> probeOutputCols;
    for (size_t index = 0; index < probeOutputColsCount; index++) {
        probeOutputCols.emplace_back(index);
    }

    std::vector<int32_t> probeHashCols;
    for (const auto& key : planNode->LeftKeys()) {
        auto fieldKey = dynamic_cast<FieldExpr*>(key);
        probeHashCols.emplace_back(fieldKey->colVal);
    }
    auto probeHashColsCount = (int32_t)probeHashCols.size();

    auto filter = planNode->Filter();
    auto isShuffle = planNode->IsShuffle();

    auto overflowConfig = queryConfig.IsOverFlowASNull() ? new OverflowConfig(OVERFLOW_CONFIG_NULL) :
                                                           new OverflowConfig(OVERFLOW_CONFIG_EXCEPTION);

    auto pLookupJoinOperatorFactory = new LookupJoinOperatorFactory(
        *probeOutputTypes, probeOutputCols.data(), probeOutputColsCount, probeHashCols.data(), probeHashColsCount,
        buildOutputCols.data(), buildOutputColsCount, *buildOutputTypes,
        hashBuilderOperatorFactory->GetHashTablesVariants(), filter, isShuffle, overflowConfig);

    delete overflowConfig;
    overflowConfig = nullptr;
    pLookupJoinOperatorFactory->SetJoinSpillPolicy(queryConfig.spillEnabled() && queryConfig.joinSpillEnabled(),
                                                   JoinSubPartitionConfig::FromQueryConfig(queryConfig),
                                                   queryConfig.passiveReclaimEffective());
    pLookupJoinOperatorFactory->SetJoinSpillState(hashBuilderOperatorFactory->GetJoinSpillState());
    pLookupJoinOperatorFactory->SetEagerReleaseBuildState(
        !hashBuilderOperatorFactory->IsPrebuilt() && hashBuilderOperatorFactory->GetBroadcastHashTableId().empty());
    return pLookupJoinOperatorFactory;
}

Operator* LookupJoinOperatorFactory::CreateOperator(mem::OmniTaskMemoryPool* pool)
{
    auto pLookupJoinOperator = new LookupJoinOperator(
        pool, probeTypes, probeOutputCols, probeHashCols, probeHashColTypes, buildOutputCols, buildOutputTypes,
        hashTables, simpleFilter, originalProbeColsCount, rowSize, isShuffleExchangeBuildPlan, outputList,
        joinSpillEnabled_, joinSubPartCfg_, joinSpillState_.get(), passiveReclaimEnabled_);
    pLookupJoinOperator->KeepJoinSpillState(joinSpillState_);
    pLookupJoinOperator->SetEagerReleaseBuildState(eagerReleaseBuildState_);
    return pLookupJoinOperator;
}

void LookupJoinOperator::KeepJoinSpillState(std::shared_ptr<JoinSpillState> state)
{
    joinSpillStateKeep_ = std::move(state);
    if (joinSpillState_ == nullptr) {
        joinSpillState_ = joinSpillStateKeep_.get();
    }
}

void LookupJoinOperatorFactory::SetJoinSpillPolicy(bool joinSpillEnabled, JoinSubPartitionConfig joinSubPartCfg,
                                                   bool passiveReclaimEnabled)
{
    joinSpillEnabled_ = joinSpillEnabled;
    joinSubPartCfg_ = joinSubPartCfg;
    passiveReclaimEnabled_ = passiveReclaimEnabled;
}

void LookupJoinOperatorFactory::SetJoinSpillState(std::shared_ptr<JoinSpillState> joinSpillState)
{
    joinSpillState_ = std::move(joinSpillState);
}

void LookupJoinOperatorFactory::JoinFilterCodeGen(Expr* filterExpr, OverflowConfig* overflowConfig)
{
    if (filterExpr == nullptr) {
        return;
    }
    simpleFilter = new SimpleFilter(*filterExpr);
    auto result = simpleFilter->Initialize(overflowConfig);
    if (!result) {
        delete simpleFilter;
        simpleFilter = nullptr;
        throw omniruntime::exception::OmniException("EXPRESSION_NOT_SUPPORT", "The expression is not supported yet.");
    }
}

LookupJoinOperator::LookupJoinOperator(mem::OmniTaskMemoryPool* pool, const type::DataTypes& probeTypes,
                                       std::vector<int32_t>& probeOutputCols, std::vector<int32_t>& probeHashCols,
                                       std::vector<int32_t>& probeHashColTypes, std::vector<int32_t>& buildOutputCols,
                                       const type::DataTypes& buildOutputTypes, HashTableVariants* hashTables,
                                       SimpleFilter* simpleFilter, int32_t originalProbeColsCount,
                                       int32_t outputRowSize, bool isShuffleExchangeBuildPlan, bool joinSpillEnabled,
                                       JoinSubPartitionConfig joinSubPartCfg, JoinSpillState* joinSpillState,
                                       bool passiveReclaimEnabled)
    : Operator(pool),
      probeTypes(probeTypes),
      probeOutputCols(probeOutputCols),
      probeHashCols(probeHashCols),
      probeHashColTypes(probeHashColTypes),
      buildOutputCols(buildOutputCols),
      buildOutputTypes(buildOutputTypes),
      hashTables(hashTables),
      simpleFilter(simpleFilter),
      originalProbeColsCount(originalProbeColsCount),
      isShuffleExchangeBuildPlan(isShuffleExchangeBuildPlan),
      joinSpillEnabled_(joinSpillEnabled),
      passiveReclaimEnabled_(passiveReclaimEnabled),
      joinSubPartCfg_(joinSubPartCfg),
      joinSpillState_(joinSpillState)
{
    joinType = std::visit([&](auto&& arg) { return arg.GetJoinType(); }, *hashTables);
    buildSide = std::visit([&](auto&& arg) { return arg.GetBuildSide(); }, *hashTables);
    unvisitedBuildOutputPending_ = NeedsUnvisitedBuildOutput();
    probeSpillFiles_.resize(joinSubPartCfg_.numSubPartitions);
    pathAWriters_.resize(joinSubPartCfg_.numSubPartitions);
    std::vector<DataTypePtr> tmpProbeOutputTypesVec;
    for (size_t i = 0; i < probeOutputCols.size(); i++) {
        tmpProbeOutputTypesVec.emplace_back(probeTypes.GetType(probeOutputCols[i]));
    }
    this->probeOutputTypes = DataTypes(tmpProbeOutputTypesVec);

    this->outputBuilder = std::make_unique<LookupJoinOutputBuilder>(probeOutputCols, probeOutputTypes.GetIds(),
                                                                    buildOutputCols, buildOutputTypes, outputRowSize);
    this->outputBuilder->SetPool(pool);
    this->probeHashColumns = new BaseVector*[probeHashCols.size()]();     // 2D array
    this->probeOutputColumns = new BaseVector*[probeOutputCols.size()](); // 2D array
    SetOperatorName(opNameForLookUpJoin);
    if (simpleFilter != nullptr) {
        auto usedColumns = simpleFilter->GetVectorIndexes();
        for (const auto& col : usedColumns) {
            if (col < originalProbeColsCount) {
                probeFilterCols.emplace_back(col);
            } else {
                buildFilterCols.emplace_back(col);
            }
        }
        auto buildColsCount = std::visit([&](auto&& arg) { return arg.GetBuildDataTypes()->GetSize(); }, *hashTables);
        auto allColsCount = originalProbeColsCount + buildColsCount;
        this->values = new int64_t[allColsCount]();
        this->nulls = new bool[allColsCount]();
        this->lengths = new int32_t[allColsCount]();

        this->probeFilterColumns = new BaseVector*[this->probeFilterCols.size()]();
        auto probeFilterColsCount = this->probeFilterCols.size();
        auto buildFilterColsCount = this->buildFilterCols.size();
        this->probeFilterTypeIds = new int32_t[probeFilterColsCount];
        this->buildFilterTypeIds = new int32_t[buildFilterColsCount];
        auto probeTypeIds = probeTypes.GetIds();
        for (size_t i = 0; i < probeFilterColsCount; i++) {
            this->probeFilterTypeIds[i] = probeTypeIds[this->probeFilterCols[i]];
        }
        auto buildTypeIds = std::visit([&](auto&& arg) { return arg.GetBuildDataTypes()->GetIds(); }, *hashTables);
        for (size_t i = 0; i < buildFilterColsCount; i++) {
            this->buildFilterTypeIds[i] = buildTypeIds[this->buildFilterCols[i] - originalProbeColsCount];
        }

        if (simpleFilter->UsesVectorizedStringViewFilter() && !TryEnableSideLocalFilter(allColsCount)) {
            this->vectorizedFilter_ =
                std::make_unique<VectorizedRowFilter>(simpleFilter->GetExpression(), allColsCount);
        }
    }
    InitIdentityProjections({});
    if (pool != nullptr && joinSpillEnabled_ && passiveReclaimEnabled_ && joinSpillState_ != nullptr &&
        joinSpillState_->IsHandoffSessionEnabled()) {
        pool->registerSpillable(this);
        spillableRegistered_ = true;
        RefreshHasMoreProbeInput();
    }
}

LookupJoinOperator::LookupJoinOperator(mem::OmniTaskMemoryPool* pool, const type::DataTypes& probeTypes,
                                       std::vector<int32_t>& probeOutputCols, std::vector<int32_t>& probeHashCols,
                                       std::vector<int32_t>& probeHashColTypes, std::vector<int32_t>& buildOutputCols,
                                       const type::DataTypes& buildOutputTypes, HashTableVariants* hashTables,
                                       SimpleFilter* simpleFilter, int32_t originalProbeColsCount,
                                       int32_t outputRowSize, bool isShuffleExchangeBuildPlan,
                                       std::vector<int32_t>& outputList, bool joinSpillEnabled,
                                       JoinSubPartitionConfig joinSubPartCfg, JoinSpillState* joinSpillState,
                                       bool passiveReclaimEnabled)
    : LookupJoinOperator(pool, probeTypes, probeOutputCols, probeHashCols, probeHashColTypes, buildOutputCols,
                         buildOutputTypes, hashTables, simpleFilter, originalProbeColsCount, outputRowSize,
                         isShuffleExchangeBuildPlan, joinSpillEnabled, joinSubPartCfg, joinSpillState,
                         passiveReclaimEnabled)
{
    this->outputBuilder = std::make_unique<LookupJoinOutputBuilder>(
        probeOutputCols, probeOutputTypes.GetIds(), buildOutputCols, buildOutputTypes, outputRowSize, outputList);
    this->outputBuilder->SetPool(pool);
    InitIdentityProjections(outputList);
}

LookupJoinOperator::LookupJoinOperator(const type::DataTypes& probeTypes, std::vector<int32_t>& probeOutputCols,
                                       std::vector<int32_t>& probeHashCols, std::vector<int32_t>& probeHashColTypes,
                                       std::vector<int32_t>& buildOutputCols, const type::DataTypes& buildOutputTypes,
                                       HashTableVariants* hashTables, SimpleFilter* simpleFilter,
                                       int32_t originalProbeColsCount, int32_t outputRowSize,
                                       bool isShuffleExchangeBuildPlan, bool joinSpillEnabled,
                                       JoinSubPartitionConfig joinSubPartCfg, JoinSpillState* joinSpillState,
                                       bool passiveReclaimEnabled)
    : LookupJoinOperator(nullptr, probeTypes, probeOutputCols, probeHashCols, probeHashColTypes, buildOutputCols,
                         buildOutputTypes, hashTables, simpleFilter, originalProbeColsCount, outputRowSize,
                         isShuffleExchangeBuildPlan, joinSpillEnabled, joinSubPartCfg, joinSpillState,
                         passiveReclaimEnabled)
{
}

LookupJoinOperator::LookupJoinOperator(const type::DataTypes& probeTypes, std::vector<int32_t>& probeOutputCols,
                                       std::vector<int32_t>& probeHashCols, std::vector<int32_t>& probeHashColTypes,
                                       std::vector<int32_t>& buildOutputCols, const type::DataTypes& buildOutputTypes,
                                       HashTableVariants* hashTables, SimpleFilter* simpleFilter,
                                       int32_t originalProbeColsCount, int32_t outputRowSize,
                                       bool isShuffleExchangeBuildPlan, std::vector<int32_t>& outputList,
                                       bool joinSpillEnabled, JoinSubPartitionConfig joinSubPartCfg,
                                       JoinSpillState* joinSpillState, bool passiveReclaimEnabled)
    : LookupJoinOperator(nullptr, probeTypes, probeOutputCols, probeHashCols, probeHashColTypes, buildOutputCols,
                         buildOutputTypes, hashTables, simpleFilter, originalProbeColsCount, outputRowSize,
                         isShuffleExchangeBuildPlan, outputList, joinSpillEnabled, joinSubPartCfg, joinSpillState,
                         passiveReclaimEnabled)
{
}

LookupJoinOperator::~LookupJoinOperator()
{
    if (joinSpillState_ != nullptr) {
        joinSpillState_->AbandonProbe();
    }
    if (spillableRegistered_) {
        pool()->unregisterSpillable(this);
        spillableRegistered_ = false;
    }
    delete[] probeHashColumns;
    delete[] probeOutputColumns;
    delete[] probeFilterColumns;
    delete[] values;
    delete[] nulls;
    delete[] lengths;
    delete[] probeFilterTypeIds;
    delete[] buildFilterTypeIds;
    if (curInputBatch != nullptr) {
        VectorHelper::FreeVecBatch(curInputBatch);
        curInputBatch = nullptr;
    }
    if (pendingRestoreProbeBatch_ != nullptr) {
        VectorHelper::FreeVecBatch(pendingRestoreProbeBatch_);
        pendingRestoreProbeBatch_ = nullptr;
    }
    for (auto* pending : pendingProbeOutputs_) {
        VectorHelper::FreeVecBatch(pending);
    }
    pendingProbeOutputs_.clear();
    DiscardProbeSpill();
}

void LookupJoinOperator::InitIdentityProjections(const std::vector<int32_t>& outputList)
{
    identityProjections_.clear();
    const auto joinType = std::visit([&](auto&& arg) { return arg.GetJoinType(); }, *hashTables);
    // Outer join must not drop probe rows; only INNER / LEFT_SEMI pass through identity for DFP.
    if (joinType != OMNI_JOIN_TYPE_INNER && joinType != OMNI_JOIN_TYPE_LEFT_SEMI) {
        return;
    }
    const auto buildSide = std::visit([&](auto&& arg) { return arg.GetBuildSide(); }, *hashTables);
    const auto probeN = probeOutputCols.size();
    const auto buildN = buildOutputCols.size();
    const bool buildLeft = (buildSide == BuildSide::OMNI_BUILD_LEFT);

    auto prePermutePos = [&](size_t probeIdx) -> int32_t {
        return buildLeft ? static_cast<int32_t>(buildN + probeIdx) : static_cast<int32_t>(probeIdx);
    };

    if (outputList.empty()) {
        for (size_t i = 0; i < probeN; ++i) {
            identityProjections_.emplace_back(static_cast<uint32_t>(probeOutputCols[i]),
                                              static_cast<uint32_t>(prePermutePos(i)));
        }
        return;
    }
    for (size_t out = 0; out < outputList.size(); ++out) {
        const int src = outputList[out];
        size_t probeIdx = probeN;
        if (buildLeft) {
            if (src >= static_cast<int32_t>(buildN)) {
                probeIdx = static_cast<size_t>(src) - buildN;
            }
        } else if (src >= 0 && static_cast<size_t>(src) < probeN) {
            probeIdx = static_cast<size_t>(src);
        }
        if (probeIdx < probeN) {
            identityProjections_.emplace_back(static_cast<uint32_t>(probeOutputCols[probeIdx]),
                                              static_cast<uint32_t>(out));
        }
    }
}

bool LookupJoinOperator::UsesHandoffRestorePath() const
{
    return joinSpillState_ != nullptr;
}

bool LookupJoinOperator::UsedPathARestore() const
{
    return UsesHandoffRestorePath() && !joinSpillState_->SpillPartitionIds().empty();
}

bool LookupJoinOperator::NeedsUnvisitedBuildOutput() const
{
    return joinType == OMNI_JOIN_TYPE_FULL || (joinType == OMNI_JOIN_TYPE_LEFT && buildSide == OMNI_BUILD_LEFT) ||
           (joinType == OMNI_JOIN_TYPE_RIGHT && buildSide == OMNI_BUILD_RIGHT);
}

void LookupJoinOperator::FinishFullTableProbeOnce()
{
    if (probeFullTableFinishedMarked_ || joinSpillState_ == nullptr) {
        return;
    }
    JoinHandoffSnapshot snap;
    if (!joinSpillState_->TryGetHandoffForProbe(&snap) || !snap.spillPartitionIds.empty() ||
        snap.restoredPartitionId.has_value()) {
        return;
    }
    probeFullTableFinishedMarked_ = true;
    joinSpillState_->ProbeFinished(0);
}

void LookupJoinOperator::ReleaseSharedBuildState()
{
    (void)hashTables;
}

void LookupJoinOperator::ReleaseThisJoinTableIfBothSidesDone()
{
    if (joinSpillState_ != nullptr || !eagerReleaseBuildState_) {
        // Session HT is owned by HashBuilder factory (build driver).
        // Cached BHJ HT is owned by its cache entry and may serve later tasks.
        return;
    }
    if (hashTables != nullptr && !unvisitedBuildOutputPending_) {
        std::visit([](auto&& arg) { arg.ReleaseBuildState(); }, *hashTables);
    }
}

bool LookupJoinOperator::HandoffComplete() const
{
    return joinSpillState_ != nullptr && joinSpillState_->GetHandoffPhase() == JoinHandoffPhase::Complete;
}

void LookupJoinOperator::DiscardProbeSpill()
{
    AbortJoinSpillWriters(pathAWriters_);
    probeRestoreReader_.reset();
    for (auto& files : probeSpillFiles_) {
        for (const auto& file : files) {
            RemoveJoinSpillFile(file.filePath);
        }
        files.clear();
    }
}

void LookupJoinOperator::MaybeReleaseBuildStateAfterProbe()
{
    if (unvisitedBuildOutputPending_ || probePathAActive_ || probeRestoreActive_ || restoreUnvisitedEmitPending_) {
        return;
    }
    ReleaseSharedBuildState();
    ReleaseThisJoinTableIfBothSidesDone();
}

void LookupJoinOperator::MaybeFinishAfterProbeDrained()
{
    if (!noMoreInput_ || probePathAActive_ || probeRestoreActive_ || curInputBatch != nullptr) {
        return;
    }
    if (joinSpillState_ == nullptr) {
        SetStatus(OMNI_STATUS_FINISHED);
        MaybeReleaseBuildStateAfterProbe();
        return;
    }
    const auto phase = joinSpillState_->GetHandoffPhase();
    if (phase == JoinHandoffPhase::Complete) {
        SetStatus(OMNI_STATUS_FINISHED);
        MaybeReleaseBuildStateAfterProbe();
        return;
    }
    if (phase != JoinHandoffPhase::RestoreRound) {
        return;
    }
    JoinHandoffSnapshot snap;
    if (!joinSpillState_->TryGetHandoffForProbe(&snap) || !snap.spillPartitionIds.empty() ||
        snap.restoredPartitionId.has_value()) {
        return;
    }
    if (!NeedsUnvisitedBuildOutput()) {
        FinishFullTableProbeOnce();
    }
    SetStatus(OMNI_STATUS_FINISHED);
    MaybeReleaseBuildStateAfterProbe();
}

void LookupJoinOperator::ApplyProbeHandoffIfReady()
{
    if (joinSpillState_ == nullptr) {
        return;
    }
    JoinHandoffSnapshot snap;
    if (!joinSpillState_->TryGetHandoffForProbe(&snap)) {
        return;
    }
    if (snap.handoffGeneration == lastSeenHandoffGeneration_) {
        return;
    }
    lastSeenHandoffGeneration_ = snap.handoffGeneration;
    if (snap.restoredPartitionId.has_value()) {
        probePathAActive_ = false;
        probeRestoreActive_ = true;
        restoreRoundHasProbed_ = false;
        probeRestorePartitionId_ = *snap.restoredPartitionId;
        restoreUnvisitedEmitPending_ = false;
        restoreUnvisitedEmitNext_ = 0;
        restoreUnvisitedEmitAddrs_.clear();
        // Empty-table probe ingest may call InitFirst while slot 0 is still empty; refresh
        // build-side filter column pointers after this partition is restored into the hash table.
        if (simpleFilter != nullptr) {
            std::visit(
                [&](auto&& arg) {
                    arg.InitBuildFilterCols(buildFilterCols, originalProbeColsCount, tableBuildFilterColPtrs);
                },
                *hashTables);
        }
        // The probe now holds this restore round's small table; it may be flushed on a checkpoint.
        joinSpillState_->SetTableInHandRestoreSmallTable(probeRestorePartitionId_);
        // A restore partition flushed once keeps its probe read cursor so replay does not
        // re-read batches that were already consumed before the flush.
        if (!joinSpillState_->WasRestorePartitionFlushed(probeRestorePartitionId_)) {
            probeSpillReadFileIndex_ = 0;
            probeRestoreReader_.reset();
            if (pendingRestoreProbeBatch_ != nullptr) {
                VectorHelper::FreeVecBatch(pendingRestoreProbeBatch_);
                pendingRestoreProbeBatch_ = nullptr;
            }
        }
        return;
    }
    if (!snap.spillPartitionIds.empty() && snap.numDistinct == 0) {
        joinSpillState_->SetTableInHandNone();
        probePathAActive_ = true;
        probeRestoreActive_ = false;
        pathASpillPartitionIds_ = snap.spillPartitionIds;
        if (!pathARunId_.has_value()) {
            pathARunId_ = joinSpillState_->NextRunId();
        }
        return;
    }
    probePathAActive_ = false;
    probeRestoreActive_ = false;
    // Full-table (or empty build) handoff: the probe now holds the in-memory table.
    joinSpillState_->SetTableInHandFullTable();
}

void LookupJoinOperator::FlushPendingPathACurInputIfNeeded()
{
    if (probePathAActive_ && curInputBatch != nullptr) {
        auto* leftover = curInputBatch;
        curInputBatch = nullptr;
        TrySpillPathAProbeInput(leftover);
    }
}

void LookupJoinOperator::ClosePathASpillWriters()
{
    const auto closed = joinSpillState_->CloseSpillWriters(JoinSpillSide::Probe, pathAWriters_, probeSpillFiles_);
    stats_.spilledFiles += closed;
}

void LookupJoinOperator::MaybeFinishPathAIngest()
{
    if (!probePathAActive_ || !noMoreInput_ || curInputBatch != nullptr) {
        return;
    }
    ClosePathASpillWriters();
    joinSpillState_->MarkProbePathAFinished();
    probePathAActive_ = false;
}

bool LookupJoinOperator::TrySpillPathAProbeInput(omniruntime::vec::VectorBatch* vecBatch)
{
    if (joinSpillState_ == nullptr || vecBatch == nullptr) {
        return false;
    }
    UniqueVecBatch owned(vecBatch);
    ResetInputVecBatch();
    if (firstVecBatch) {
        firstVecBatch = false;
        InitFirst();
    }
    if (probeSpillFiles_.size() != joinSubPartCfg_.numSubPartitions) {
        probeSpillFiles_.assign(joinSubPartCfg_.numSubPartitions, {});
    }
    if (pathAWriters_.size() != joinSubPartCfg_.numSubPartitions) {
        pathAWriters_.resize(joinSubPartCfg_.numSubPartitions);
    }
    if (!pathARunId_.has_value()) {
        pathARunId_ = joinSpillState_->NextRunId();
    }
    JoinSubPartitioner partitioner(joinSubPartCfg_);
    const auto buckets = partitioner.PartitionRowsByKeyColumns(owned.get(), probeTypes, probeHashCols);
    std::vector<std::vector<int32_t>> positions(joinSubPartCfg_.numSubPartitions);
    for (size_t row = 0; row < buckets.size(); ++row) {
        positions[buckets[row]].push_back(static_cast<int32_t>(row));
    }
    // Unspilled buckets are probed now. LeftAnti emits the unmatched probe row.
    // LeftSemi drops it, the same as Inner. Existence emits it with exists=false.
    const bool emitUnmatchedProbe = (joinType == OMNI_JOIN_TYPE_LEFT && buildSide == OMNI_BUILD_RIGHT) ||
                                    (joinType == OMNI_JOIN_TYPE_RIGHT && buildSide == OMNI_BUILD_LEFT) ||
                                    joinType == OMNI_JOIN_TYPE_FULL || joinType == OMNI_JOIN_TYPE_LEFT_ANTI;
    for (uint32_t subPartition = 0; subPartition < positions.size(); ++subPartition) {
        if (positions[subPartition].empty()) {
            continue;
        }
        const bool inIds = std::find(pathASpillPartitionIds_.begin(), pathASpillPartitionIds_.end(), subPartition) !=
                           pathASpillPartitionIds_.end();
        if (!inIds) {
            if (joinType == OMNI_JOIN_TYPE_EXISTENCE) {
                EmitPathAExistenceMisses(owned.get(), positions[subPartition]);
            } else if (emitUnmatchedProbe) {
                size_t offset = 0;
                auto nullPad = CopyJoinSpillChunk(owned.get(), positions[subPartition], offset, probeTypes);
                if (nullPad != nullptr) {
                    if (firstVecBatch) {
                        firstVecBatch = false;
                        InitFirst();
                    }
                    if (curInputBatch != nullptr) {
                        VectorHelper::FreeVecBatch(curInputBatch);
                    }
                    curInputBatch = nullPad.release();
                    curProbePosition = 0;
                    PrepareCurrentProbe();
                    PrepareSerializers();
                    for (int32_t i = 0; i < curInputBatch->GetRowCount(); ++i) {
                        outputBuilder->AppendRow(i, nullptr, 0);
                    }
                    EnqueueCurrentOutput();
                    VectorHelper::FreeVecBatch(curInputBatch);
                    curInputBatch = nullptr;
                }
            }
            continue;
        }
        size_t offset = 0;
        const auto& selected = positions[subPartition];
        try {
            while (offset < selected.size()) {
                auto subBatch = CopyJoinSpillChunk(owned.get(), selected, offset, probeTypes);
                const uint64_t vecBatchSize = Spiller::CollectVecBatchSize(probeTypes, subBatch.get());
                joinSpillState_->AccountSpilledBytes(vecBatchSize);
                auto& writer = pathAWriters_[subPartition];
                if (!writer) {
                    const std::string path = joinSpillState_->ProbeSubPartitionDir(*pathARunId_, subPartition);
                    writer = joinSpillState_->CreateSpillWriter(JoinSpillSide::Probe, probeTypes, path);
                }
                if (writer->WriteVecBatch(subBatch.get(), vecBatchSize) != ErrorCode::SUCCESS) {
                    throw OmniException("JOIN_SPILL_WRITE_FAILED", "Failed to spill probe side input.");
                }
                stats_.spillScratchPeakBytes = std::max(stats_.spillScratchPeakBytes, vecBatchSize);
                const uint64_t rowCount = static_cast<uint64_t>(subBatch->GetRowCount());
                probeSpilledRows_ += rowCount;
                stats_.AddSpilledBytes(vecBatchSize, rowCount, 0);
            }
        } catch (...) {
            AbortJoinSpillWriters(pathAWriters_);
            throw;
        }
    }
    SetStatus(OMNI_STATUS_NORMAL);
    return true;
}

void LookupJoinOperator::EmitPathAExistenceMisses(VectorBatch* source, const std::vector<int32_t>& positions)
{
    size_t offset = 0;
    auto rows = CopyJoinSpillChunk(source, positions, offset, probeTypes);
    if (rows == nullptr) {
        return;
    }
    if (curInputBatch != nullptr) {
        VectorHelper::FreeVecBatch(curInputBatch);
    }
    curInputBatch = rows.release();
    curProbePosition = 0;
    PrepareCurrentProbe();
    PrepareSerializers();
    // ConstructExistenceColumn sizes the flag column from all pending rows, so flush before
    // the builder holds more than one output batch.
    for (int32_t i = 0; i < curInputBatch->GetRowCount(); ++i) {
        outputBuilder->AppendExistenceRow<false>(i);
        if (outputBuilder->IsFull()) {
            EnqueueCurrentOutput();
        }
    }
    EnqueueCurrentOutput();
    VectorHelper::FreeVecBatch(curInputBatch);
    curInputBatch = nullptr;
}

namespace {
UniqueVecBatch ReadProbeBatch(SpillReader& reader)
{
    std::unique_ptr<VectorBatch> batch;
    bool end = false;
    if (reader.ReadVecBatch(batch, end) != ErrorCode::SUCCESS || (!end && !batch)) {
        throw OmniException("JOIN_SPILL_READ_FAILED", "Failed to restore probe side spill file.");
    }
    return UniqueVecBatch(end ? nullptr : batch.release());
}
} // namespace

bool LookupJoinOperator::LoadNextRestoreProbeInput()
{
    if (!probeRestoreActive_ || probeRestorePartitionId_ >= probeSpillFiles_.size()) {
        return false;
    }
    auto& files = probeSpillFiles_[probeRestorePartitionId_];
    try {
        UniqueVecBatch current(pendingRestoreProbeBatch_);
        pendingRestoreProbeBatch_ = nullptr;
        while (!current) {
            if (probeSpillReadFileIndex_ >= files.size()) {
                return false;
            }
            auto& file = files[probeSpillReadFileIndex_];
            probeRestoreReader_ = std::make_unique<SpillReader>(probeTypes, file.filePath, file.fileLength,
                                                                file.totalRowCount, false, pool(), false, "join-probe",
                                                                joinSpillState_->TaskAttemptId());
            ++probeSpillReadFileIndex_;
            current = ReadProbeBatch(*probeRestoreReader_);
            if (!current) {
                probeRestoreReader_.reset();
            }
        }
        if (firstVecBatch) {
            firstVecBatch = false;
            InitFirst();
        }
        curInputBatch = current.release();
        curProbePosition = 0;
        PrepareCurrentProbe();
        PrepareSerializers();
        SetStatus(OMNI_STATUS_NORMAL);
        // Keep just one batch ahead. This distinguishes the last batch from a
        // reclaim checkpoint with more input in the very same file.
        pendingRestoreProbeBatch_ = ReadProbeBatch(*probeRestoreReader_).release();
        if (!pendingRestoreProbeBatch_) {
            probeRestoreReader_.reset();
        }
        return true;
    } catch (...) {
        DiscardProbeSpill();
        throw;
    }
}

bool LookupJoinOperator::HasPendingRestoreProbeInput() const
{
    if (!probeRestoreActive_ || probeRestorePartitionId_ >= probeSpillFiles_.size()) {
        return false;
    }
    if (pendingRestoreProbeBatch_ != nullptr || probeRestoreReader_ != nullptr) {
        return true;
    }
    return probeSpillReadFileIndex_ < probeSpillFiles_[probeRestorePartitionId_].size();
}

void LookupJoinOperator::EnqueueCurrentOutput()
{
    while (!outputBuilder->IsEmpty()) {
        VectorBatch* output = nullptr;
        outputBuilder->BuildOutput(probeOutputColumns, joinType, isShuffleExchangeBuildPlan, &output, buildSide);
        if (output != nullptr) {
            pendingProbeOutputs_.push_back(output);
        }
    }
    outputBuilder->Clear();
}

bool LookupJoinOperator::DrainPendingOutput(VectorBatch** outputVecBatch)
{
    if (pendingProbeOutputs_.empty()) {
        return false;
    }
    *outputVecBatch = pendingProbeOutputs_.front();
    pendingProbeOutputs_.erase(pendingProbeOutputs_.begin());
    UpdateGetOutputInfo((*outputVecBatch)->GetRowCount());
    return true;
}

void LookupJoinOperator::FinishFullTableProbeAfterOuter()
{
    unvisitedBuildOutputPending_ = false;
    FinishFullTableProbeOnce();
    MaybeReleaseBuildStateAfterProbe();
}

void LookupJoinOperator::FinishRestoreRound()
{
    if (joinSpillState_ == nullptr) {
        return;
    }
    // The restore small table is released here; no held table remains to flush.
    joinSpillState_->SetTableInHandNone();
    if (pendingRestoreProbeBatch_ != nullptr) {
        VectorHelper::FreeVecBatch(pendingRestoreProbeBatch_);
        pendingRestoreProbeBatch_ = nullptr;
    }
    probeRestoreReader_.reset();
    std::visit([&](auto&& arg) { arg.ReclaimBuildPartition(0); }, *hashTables);
    joinSpillState_->ProbeFinished(probeRestorePartitionId_);
    probeRestoreActive_ = false;
    probeSpillReadFileIndex_ = 0;
    restoreUnvisitedEmitPending_ = false;
    restoreUnvisitedEmitNext_ = 0;
    restoreUnvisitedEmitAddrs_.clear();
}

void LookupJoinOperator::FinishRestoreRoundAfterHeldFlush()
{
    if (joinSpillState_ == nullptr) {
        return;
    }
    // The held table is already cleared; keep the probe read cursor for the re-run.
    joinSpillState_->ProbeFinished(probeRestorePartitionId_);
    probeRestoreActive_ = false;
    restoreRoundHasProbed_ = false;
    restoreUnvisitedEmitPending_ = false;
    restoreUnvisitedEmitNext_ = 0;
    restoreUnvisitedEmitAddrs_.clear();
}

void LookupJoinOperator::RefreshHasMoreProbeInput()
{
    if (joinSpillState_ == nullptr) {
        return;
    }
    const bool hasMore = curInputBatch != nullptr || HasPendingRestoreProbeInput() ||
                         (probePathAActive_ && !noMoreInput_);
    joinSpillState_->SetHasMoreProbeInput(hasMore || !noMoreInput_);
}

namespace {
class ProbeInNrsGuard {
public:
    explicit ProbeInNrsGuard(JoinSpillState* state) : state_(state)
    {
        if (state_ != nullptr) {
            state_->SetProbeInNrs(true);
        }
    }
    ~ProbeInNrsGuard()
    {
        if (state_ != nullptr) {
            state_->SetProbeInNrs(false);
        }
    }

private:
    JoinSpillState* state_;
};
} // namespace

bool LookupJoinOperator::CanReclaimHeldTable() const
{
    if (!spillableRegistered_ || !joinSpillEnabled_ || joinSpillState_ == nullptr || hashTables == nullptr ||
        !joinSpillState_->CanFlushHeldTable() || isInNonReclaimableSection() || isFinished() ||
        outputBuilder == nullptr || !outputBuilder->IsEmpty() || !pendingProbeOutputs_.empty() ||
        restoreUnvisitedEmitPending_ || canReplaceWithDynamicFilter_) {
        return false;
    }
    // A full-table handoff may be flushed before the first row of a held probe
    // batch is processed. ApplyProbeHandoffIfReady then moves that batch to Path A.
    // A restore round may only flush at a batch boundary, preserving its reader cursor.
    if (curInputBatch != nullptr &&
        (curProbePosition != 0 || joinSpillState_->TableInHand().kind != JoinSpillTableInHandKind::FullTable)) {
        return false;
    }
    return std::visit([&](auto&& arg) { return !arg.GetResidentInputVecBatches(0).empty(); }, *hashTables);
}

uint64_t LookupJoinOperator::reclaimableBytes() const
{
    if (!CanReclaimHeldTable()) {
        return 0;
    }
    const bool localOnly = ubBorrowEnabled();
    return std::visit(
        [&](auto&& arg) -> uint64_t {
            uint64_t bytes = localOnly ?
                                 SaturatingAdd(arg.EstimateLocalHashTableBytes(), arg.EstimateLocalArenaBytes()) :
                                 SaturatingAdd(arg.EstimateHashTableBytes(), arg.EstimateArenaBytes());
            const auto& batches = arg.GetResidentInputVecBatches(0);
            if (localOnly) {
                return SaturatingAdd(bytes, EstimateLocalJoinBatchesBytes(batches));
            }
            for (auto* batch : batches) {
                if (batch != nullptr)
                    bytes = SaturatingAdd(bytes, batch->EstimateFlatSize());
            }
            return bytes;
        },
        *hashTables);
}

int64_t LookupJoinOperator::reclaim(int64_t targetBytes)
{
    if (targetBytes <= 0 || pool() == nullptr || reclaimableBytes() == 0) {
        return 0;
    }
    NonReclaimableSection section(this);
    const auto hand = joinSpillState_->TableInHand();
    const int64_t before = pool()->currentBytes();
    joinSpillState_->FlushHeldBuildTable(hashTables, joinSubPartCfg_, pool());
    if (hand.kind == JoinSpillTableInHandKind::RestoreSmallTable) {
        // The spill reader and its lookahead stay live for the next restore of this bucket.
        FinishRestoreRoundAfterHeldFlush();
    } else {
        ApplyProbeHandoffIfReady();
    }
    RefreshHasMoreProbeInput();
    return std::max<int64_t>(0, before - pool()->currentBytes());
}

void LookupJoinOperator::BeginRestoreUnvisitedEmit()
{
    if (restoreUnvisitedEmitPending_ || !NeedsUnvisitedBuildOutput()) {
        return;
    }
    restoreUnvisitedEmitAddrs_.clear();
    restoreUnvisitedEmitNext_ = 0;
    std::visit(
        [&](auto&& arg) {
            using Mapped = typename std::decay_t<decltype(arg)>::Mapped;
            if constexpr (std::is_same_v<Mapped, RowRefListWithFlags>) {
                auto collectFromList = [&](const auto& value) {
                    auto it = value->Begin();
                    while (it.IsOk()) {
                        if (!it->visited) {
                            restoreUnvisitedEmitAddrs_.emplace_back(it->vecBatchIdx, it->rowIdx);
                        }
                        ++it;
                    }
                };
                // Walk the live table pointer, not GetHashTableTypes(): ResetPartition
                // leaves the last type behind after a prior restore round.
                if (auto& arrayTable = arg.GetArrayTable(0); arrayTable != nullptr) {
                    arrayTable->ForEachValue([&](const auto& value, const auto&) { collectFromList(value); });
                }
                if (auto& hashTable = arg.GetHashTable(0); hashTable != nullptr) {
                    hashTable->hashmap.ForEachValue([&](const auto& value, const auto&) { collectFromList(value); });
                }
            }
        },
        *hashTables);
    restoreUnvisitedEmitPending_ = true;
}

bool LookupJoinOperator::EmitRestoreUnvisitedBuildBatch(VectorBatch** outputVecBatch)
{
    ProbeInNrsGuard nrs(joinSpillState_);
    BeginRestoreUnvisitedEmit();
    if (!restoreUnvisitedEmitPending_ || restoreUnvisitedEmitNext_ >= restoreUnvisitedEmitAddrs_.size()) {
        return false;
    }
    const int32_t maxRows = outputBuilder->GetMaxRowCount();
    const int32_t rowCount =
        std::min(maxRows, static_cast<int32_t>(restoreUnvisitedEmitAddrs_.size() - restoreUnvisitedEmitNext_));
    auto result = std::make_unique<VectorBatch>(rowCount);
    for (int32_t col = 0; col < probeOutputTypes.GetSize(); ++col) {
        const auto typeId = probeOutputTypes.GetType(col)->GetId();
        auto* vector = VectorHelper::CreateVector(pool(), OMNI_FLAT, typeId, rowCount);
        for (int32_t row = 0; row < rowCount; ++row) {
            if (typeId == type::OMNI_VARCHAR || typeId == type::OMNI_CHAR || typeId == type::OMNI_VARBINARY) {
                static_cast<Vector<LargeStringContainer<std::string_view>>*>(vector)->SetNull(row);
            } else {
                vector->SetNull(row);
            }
        }
        result->Append(vector);
    }
    for (int32_t buildCol = 0; buildCol < buildOutputTypes.GetSize(); ++buildCol) {
        result->Append(
            VectorHelper::CreateVector(pool(), OMNI_FLAT, buildOutputTypes.GetType(buildCol)->GetId(), rowCount));
    }

    const auto* buildIds = buildOutputTypes.GetIds();
    std::visit(
        [&](auto&& arg) {
            auto*** columns = arg.GetColumns(0);
            if (columns == nullptr) {
                return;
            }
            for (int32_t i = 0; i < rowCount; ++i) {
                const auto& addr = restoreUnvisitedEmitAddrs_[restoreUnvisitedEmitNext_ + static_cast<size_t>(i)];
                for (size_t col = 0; col < buildOutputCols.size(); ++col) {
                    const auto destCol = static_cast<int32_t>(col + probeOutputCols.size());
                    auto* src = columns[buildOutputCols[col]][addr.first];
                    DYNAMIC_TYPE_DISPATCH(AppendUnvisitedBuildValue, buildIds[col], result.get(), destCol, i,
                                          addr.second, src);
                }
            }
        },
        *hashTables);

    outputBuilder->ApplyOutputColumnOrder(result.get(), buildSide);
    *outputVecBatch = result.release();
    restoreUnvisitedEmitNext_ += static_cast<size_t>(rowCount);
    // Both callers return immediately after emitting restored build rows.
    UpdateGetOutputInfo(rowCount);
    return true;
}

BlockingReason LookupJoinOperator::IsBlocked(ContinueFuture* future)
{
    (void)future;
    ApplyProbeHandoffIfReady();
    if (probePathAActive_ || probeRestoreActive_) {
        return BlockingReason::kNotBlocked;
    }
    if (HandoffComplete()) {
        return BlockingReason::kNotBlocked;
    }
    OmniStatus tableStatus = std::visit([&](auto&& arg) { return arg.GetStatus(); }, *hashTables);
    if (tableStatus == OmniStatus::OMNI_STATUS_NORMAL) {
        return BlockingReason::kWaitForJoinBuild;
    }
    if (joinSpillEnabled_ && joinSpillState_ != nullptr) {
        const auto phase = joinSpillState_->GetHandoffPhase();
        if (phase == JoinHandoffPhase::ProbePathA || phase == JoinHandoffPhase::RestoreRound) {
            JoinHandoffSnapshot snap;
            if (!joinSpillState_->TryGetHandoffForProbe(&snap)) {
                return BlockingReason::kWaitForJoinBuild;
            }
            if (snap.handoffGeneration != lastSeenHandoffGeneration_) {
                return BlockingReason::kNotBlocked;
            }
            // A handoff for this generation was already applied; spill/restore stay unblocked above.
            if (snap.restoredPartitionId.has_value() || (!snap.spillPartitionIds.empty() && snap.numDistinct == 0)) {
                return BlockingReason::kWaitForJoinBuild;
            }
        }
    }
    return BlockingReason::kNotBlocked;
}

bool LookupJoinOperator::hasPendingDynamicFilters() const
{
    if (dynamicFiltersPushed_ || hashTables == nullptr || HandoffComplete()) {
        return false;
    }
    const auto& raw = std::visit(
        [](auto&& arg) -> const std::unordered_map<int32_t, ::common::FilterPtr>& { return arg.GetDynamicFilters(); },
        *hashTables);
    return !raw.empty();
}

std::unordered_map<uint32_t, ::common::FilterPtr> LookupJoinOperator::getPendingDynamicFilters()
{
    if (dynamicFiltersPushed_ || hashTables == nullptr || HandoffComplete()) {
        return {};
    }
    const auto& raw = std::visit(
        [](auto&& arg) -> const std::unordered_map<int32_t, ::common::FilterPtr>& { return arg.GetDynamicFilters(); },
        *hashTables);
    const auto& buildCols =
        std::visit([](auto&& arg) -> const std::vector<int32_t>& { return arg.GetBuildHashCols(); }, *hashTables);
    std::unordered_map<uint32_t, ::common::FilterPtr> pending;
    const size_t n = std::min(probeHashCols.size(), buildCols.size());
    for (size_t i = 0; i < n; ++i) {
        auto it = raw.find(buildCols[i]);
        if (it != raw.end() && it->second != nullptr) {
            pending[static_cast<uint32_t>(probeHashCols[i])] = it->second;
        }
    }
    return pending;
}

bool LookupJoinOperator::needsInput()
{
    if (!pendingProbeOutputs_.empty() || probeRestoreActive_ || HasPendingRestoreProbeInput()) {
        return false;
    }
    return Operator::needsInput() && curInputBatch == nullptr;
}

void LookupJoinOperator::PrepareCurrentProbe()
{
    vectorizedProbeStates_.clear();
    int32_t columnCount = probeTypes.GetSize();
    BaseVector* probeAllColumns[columnCount];
    for (int32_t columnIdx = 0; columnIdx < columnCount; columnIdx++) {
        probeAllColumns[columnIdx] = curInputBatch->Get(columnIdx);
    }
    for (size_t j = 0; j < probeHashCols.size(); ++j) {
        probeHashColumns[j] = probeAllColumns[probeHashCols[j]];
    }
    for (size_t j = 0; j < probeOutputCols.size(); ++j) {
        probeOutputColumns[j] = probeAllColumns[probeOutputCols[j]];
    }
    // The array-table SIMD path reads the raw KeyType selected from the logical
    // join schema. A VARCHAR logical key can arrive as a type-26 StringView
    // after an exchange, so it must use the type-aware scalar probe path.
    const bool hasStringViewProbeKey =
        std::any_of(probeHashColumns, probeHashColumns + probeHashCols.size(),
                    [](BaseVector* vector) { return vector->GetTypeId() == type::OMNI_STRING_VIEW; });
    probeSimd =
        !hasStringViewProbeKey && isSingleHT &&
        std::visit([&](auto&& arg) { return arg.CanProbeSIMD(probeHashColumns, probeHashCols.size(), partitionMask); },
                   *hashTables);
    if (isSingleHT && !probeSimd) {
        curProbeNulls.resize(curInputBatch->GetRowCount());
        std::fill(curProbeNulls.begin(), curProbeNulls.end(), 0);
        PopulateProbeNulls();
    } else {
        curProbeNulls.resize(curInputBatch->GetRowCount());
        std::fill(curProbeNulls.begin(), curProbeNulls.end(), 0);
        curProbeHashes.resize(curInputBatch->GetRowCount());
        std::fill(curProbeHashes.begin(), curProbeHashes.end(), 0);
        PopulateProbeHashes();
    }

    if (this->simpleFilter != nullptr) {
        int32_t index = 0;
        for (const auto& col : probeFilterCols) {
            probeFilterColumns[index++] = probeAllColumns[col];
        }
        if (!vectorizedFilter_ && !sideLocalFilter_ &&
            std::any_of(probeFilterColumns, probeFilterColumns + probeFilterCols.size(),
                        [](BaseVector* vector) { return vector->GetTypeId() == type::OMNI_STRING_VIEW; })) {
            EnableVectorizedFilterForPhysicalStringView(-1);
        }
        if (sideLocalFilter_) {
            sideLocalFilter_->BindProbeColumns(probeFilterCols, probeFilterColumns);
        }
    }

    subPartitionProbePermutation_.clear();
    curProbeSubPartitions.clear();
}

bool LookupJoinOperator::CanCacheSingleProbeKey() const
{
    return std::none_of(probeHashColumns, probeHashColumns + probeHashCols.size(),
                        [](BaseVector* vector) { return vector->GetTypeId() == type::OMNI_STRING_VIEW; });
}

uint32_t LookupJoinOperator::GetProbePartition(int32_t probePosition) const
{
    if (probeRestoreActive_) {
        return 0;
    }
    return HashUtil::GetRawHashPartition(curProbeHashes[probePosition], partitionMask);
}

void LookupJoinOperator::PrepareSerializers()
{
    probeSerializers.clear();
    for (size_t i = 0; i < probeHashCols.size(); ++i) {
        auto curVector = probeHashColumns[i];
        auto typeId = static_cast<size_t>(curVector->GetTypeId());
        VectorSerializerIgnoreNull serializer = nullptr;
        if (curVector->GetEncoding() == Encoding::OMNI_DICTIONARY &&
            typeId < dicVectorSerializerIgnoreNullCenter.size()) {
            serializer = dicVectorSerializerIgnoreNullCenter[typeId];
        } else if (curVector->GetEncoding() == Encoding::OMNI_ENCODING_CONST &&
                   typeId < constVectorSerializerIgnoreNullCenter.size()) {
            serializer = constVectorSerializerIgnoreNullCenter[typeId];
        }

        // Complex join keys (e.g. struct) may fall back to flat serializer.
        if (serializer == nullptr && typeId < vectorSerializerIgnoreNullCenter.size()) {
            serializer = vectorSerializerIgnoreNullCenter[typeId];
        }
        if (serializer == nullptr) {
            throw OmniException("UNSUPPORTED_ERROR", "No probe serializer for join key type");
        }
        PushBackProbeSerializer(serializer);
    }
}

void LookupJoinOperator::ProcessProbe()
{
    if (vectorizedFilter_) {
        ProcessVectorizedProbe();
        return;
    }
    bool hasFilter = simpleFilter != nullptr;
    switch (joinType) {
        case OMNI_JOIN_TYPE_INNER:
            if (hasFilter && isSingleHT) {
                ProbeBatchForInnerJoin<true, true>();
            } else if (hasFilter) {
                ProbeBatchForInnerJoin<true, false>();
            } else if (isSingleHT) {
                ProbeBatchForInnerJoin<false, true>();
            } else {
                ProbeBatchForInnerJoin<false, false>();
            }
            break;
        case OMNI_JOIN_TYPE_LEFT:
        case OMNI_JOIN_TYPE_RIGHT:
            if (buildSide == (joinType == OMNI_JOIN_TYPE_LEFT ? OMNI_BUILD_LEFT : OMNI_BUILD_RIGHT)) {
                if (hasFilter && isSingleHT) {
                    ProbeBatchForSameSideOuterJoin<true, true>();
                } else if (hasFilter) {
                    ProbeBatchForSameSideOuterJoin<true, false>();
                } else if (isSingleHT) {
                    ProbeBatchForSameSideOuterJoin<false, true>();
                } else {
                    ProbeBatchForSameSideOuterJoin<false, false>();
                }
            } else {
                if (hasFilter && isSingleHT) {
                    ProbeBatchForOppositeSideOuterJoin<true, true>();
                } else if (hasFilter) {
                    ProbeBatchForOppositeSideOuterJoin<true, false>();
                } else if (isSingleHT) {
                    ProbeBatchForOppositeSideOuterJoin<false, true>();
                } else {
                    ProbeBatchForOppositeSideOuterJoin<false, false>();
                }
            }
            break;
        case OMNI_JOIN_TYPE_FULL:
            if (hasFilter && isSingleHT) {
                ProbeBatchForFullJoin<true, true>();
            } else if (hasFilter) {
                ProbeBatchForFullJoin<true, false>();
            } else if (isSingleHT) {
                ProbeBatchForFullJoin<false, true>();
            } else {
                ProbeBatchForFullJoin<false, false>();
            }
            break;
        case OMNI_JOIN_TYPE_LEFT_SEMI:
            if (hasFilter && isSingleHT) {
                ProbeBatchForLeftSemiJoin<true, true>();
            } else if (hasFilter) {
                ProbeBatchForLeftSemiJoin<true, false>();
            } else if (isSingleHT) {
                ProbeBatchForLeftSemiJoin<false, true>();
            } else {
                ProbeBatchForLeftSemiJoin<false, false>();
            }
            break;
        case OMNI_JOIN_TYPE_LEFT_ANTI:
            if (hasFilter && isSingleHT) {
                ProbeBatchForLeftAntiJoin<true, true>();
            } else if (hasFilter) {
                ProbeBatchForLeftAntiJoin<true, false>();
            } else if (isSingleHT) {
                ProbeBatchForLeftAntiJoin<false, true>();
            } else {
                ProbeBatchForLeftAntiJoin<false, false>();
            }
            break;
        case OMNI_JOIN_TYPE_EXISTENCE:
            if (hasFilter && isSingleHT) {
                ProbeBatchForExistenceJoin<true, true>();
            } else if (hasFilter) {
                ProbeBatchForExistenceJoin<true, false>();
            } else if (isSingleHT) {
                ProbeBatchForExistenceJoin<false, true>();
            } else {
                ProbeBatchForExistenceJoin<false, false>();
            }
            break;
        default: {
            std::string omniExceptionInfo = "Error in ProcessProbe, no such join type " + std::to_string(joinType);
            throw omniruntime::exception::OmniException("UNSUPPORTED_ERROR", omniExceptionInfo);
        }
    }
}

int32_t LookupJoinOperator::AddInput(VectorBatch* vecBatch)
{
    NonReclaimableSection section(this);
    if (vecBatch->GetRowCount() <= 0) {
        VectorHelper::FreeVecBatch(vecBatch);
        ResetInputVecBatch();
        SetStatus(OMNI_STATUS_NORMAL);
        return 0;
    }
    UpdateAddInputInfo(vecBatch->GetRowCount());

    if (firstVecBatch) {
        firstVecBatch = false;
        InitFirst();
        MaybeEnableReplaceWithDynamicFilter();
    }

    // Scan already applied an exact unique-key filter; skip hash probe and spill.
    if (canReplaceWithDynamicFilter_) {
        curInputBatch = vecBatch;
        curProbePosition = 0;
        SetStatus(OMNI_STATUS_NORMAL);
        return 0;
    }

    ApplyProbeHandoffIfReady();
    FlushPendingPathACurInputIfNeeded();
    if (probePathAActive_) {
        TrySpillPathAProbeInput(vecBatch);
        return 0;
    }
    curInputBatch = vecBatch;
    curProbePosition = 0;
    RefreshHasMoreProbeInput();
    if (probePathAActive_) {
        auto* held = curInputBatch;
        curInputBatch = nullptr;
        if (held != nullptr) {
            TrySpillPathAProbeInput(held);
        }
        return 0;
    }

    PrepareCurrentProbe();
    PrepareSerializers();

    // maybe the data has been pulled after the previous probe, and the operator status will be set to finished
    // and needs to be reset to normal.
    SetStatus(OMNI_STATUS_NORMAL);
    return 0;
}

int32_t LookupJoinOperator::GetOutput(VectorBatch** outputVecBatch)
{
    NonReclaimableSection section(this);
    ApplyProbeHandoffIfReady();
    FlushPendingPathACurInputIfNeeded();
    MaybeFinishPathAIngest();
    if (DrainPendingOutput(outputVecBatch)) {
        return 0;
    }
    if (probeRestoreActive_ && curInputBatch == nullptr) {
        RefreshHasMoreProbeInput();
        if (LoadNextRestoreProbeInput()) {
            return GetOutput(outputVecBatch);
        }
        if (EmitRestoreUnvisitedBuildBatch(outputVecBatch)) {
            return 0;
        }
        FinishRestoreRound();
        if (joinSpillState_ != nullptr && joinSpillState_->GetHandoffPhase() == JoinHandoffPhase::Complete) {
            // FULL/SameSide: do not clear unvisitedBuildOutputPending_ here.
            // Wrapper still runs LookupOuterJoin on the same hashTables.
            SetStatus(OMNI_STATUS_FINISHED);
            MaybeReleaseBuildStateAfterProbe();
        }
        return 0;
    }
    if (curInputBatch == nullptr) {
        MaybeFinishAfterProbeDrained();
        return 0;
    }

    if (canReplaceWithDynamicFilter_) {
        return EmitReplacedWithDynamicFilterOutput(outputVecBatch);
    }

    auto inputRowCount = curInputBatch->GetRowCount();
    if (curProbePosition < inputRowCount) {
        // start probe
        {
            ProbeInNrsGuard nrs(joinSpillState_);
            ProcessProbe();
        }
        executionContext->GetArena()->Reset();
    }

    // handle the output
    if (!outputBuilder->IsEmpty()) {
        outputBuilder->BuildOutput(probeOutputColumns, joinType, isShuffleExchangeBuildPlan, outputVecBatch, buildSide);
        if (UNLIKELY(IsDebugEnable()) && *outputVecBatch != nullptr) {
            std::cout << "[OmniRuntime][JoinSubPartitioner][probe] merged_subpartition_output_rows="
                      << (*outputVecBatch)->GetRowCount() << "\n";
            std::cout.flush();
        }
    }
    if (curProbePosition >= inputRowCount && outputBuilder->IsEmpty()) {
        VectorHelper::FreeVecBatch(curInputBatch);
        curInputBatch = nullptr;
        curProbePosition = 0;
        outputBuilder->Clear();

        if (probeRestoreActive_) {
            restoreRoundHasProbed_ = true;
            RefreshHasMoreProbeInput();
            // Return a completed output batch before loading the next spilled probe batch.
            // This leaves a safe pool-reclaim checkpoint with the restore reader cursor intact.
            if (*outputVecBatch == nullptr || !HasPendingRestoreProbeInput()) {
                if (!LoadNextRestoreProbeInput()) {
                    // Probe output must survive unvisited-build emit in the same call.
                    if (*outputVecBatch != nullptr) {
                        pendingProbeOutputs_.push_back(*outputVecBatch);
                        *outputVecBatch = nullptr;
                    }
                    if (EmitRestoreUnvisitedBuildBatch(outputVecBatch)) {
                        return 0;
                    }
                    FinishRestoreRound();
                    if (DrainPendingOutput(outputVecBatch)) {
                        return 0;
                    }
                }
            }
        } else if (!probeRestoreActive_ && noMoreInput_ && !probePathAActive_) {
            MaybeFinishAfterProbeDrained();
        }
    }
    if ((*outputVecBatch != nullptr)) {
        UpdateGetOutputInfo((*outputVecBatch)->GetRowCount());
    } else {
        UpdateGetOutputInfo(0);
    }
    return 0;
}

OmniStatus LookupJoinOperator::Close()
{
    if (joinSpillState_ != nullptr) {
        joinSpillState_->AbandonProbe();
    }
    if (curInputBatch != nullptr) {
        VectorHelper::FreeVecBatch(curInputBatch);
        curInputBatch = nullptr;
    }
    if (pendingRestoreProbeBatch_ != nullptr) {
        VectorHelper::FreeVecBatch(pendingRestoreProbeBatch_);
        pendingRestoreProbeBatch_ = nullptr;
    }
    for (auto* pending : pendingProbeOutputs_) {
        VectorHelper::FreeVecBatch(pending);
    }
    pendingProbeOutputs_.clear();
    DiscardProbeSpill();
    UpdateCloseInfo();
    return OMNI_STATUS_NORMAL;
}

void LookupJoinOperator::InitFirst()
{
    // A build side with zero batches, or a reused broadcast relation, may not
    // have driven HashBuilderOperator::GetOutput before this probe pipeline
    // starts. BuildHashTable represents zero rows as an empty native table;
    // materialize every missing partition before vectorized probing. Under join
    // spill the build driver owns table lifetimes (spilled partitions have no
    // table and are restored one at a time into slot 0), so leave them alone.
    if (joinSpillState_ == nullptr) {
        std::visit([&](auto&& arg) { arg.EnsureHashTablesBuilt(); }, *hashTables);
    }
    joinType = std::visit([&](auto&& arg) { return arg.GetJoinType(); }, *hashTables);
    buildSide = std::visit([&](auto&& arg) { return arg.GetBuildSide(); }, *hashTables);
    auto hashTableCount = std::visit([&](auto&& arg) { return arg.GetHashTableCount(); }, *hashTables);
    partitionMask = hashTableCount - 1;
    isSingleHT = hashTableCount == 1;

    if (simpleFilter != nullptr) {
        std::visit(
            [&](auto&& arg) {
                arg.InitBuildFilterCols(buildFilterCols, originalProbeColsCount, tableBuildFilterColPtrs);
            },
            *hashTables);
    }
}

void LookupJoinOperator::MaybeEnableReplaceWithDynamicFilter()
{
    canReplaceWithDynamicFilter_ = false;
    if (!dynamicFiltersPushed_ || hashTables == nullptr) {
        return;
    }
    // Align with Velox HashProbe: only replace probe when at least one filter
    // reached an operator that can execute it (canAddDynamicFilter / Scan).
    if (dynamicFiltersAppliedCount_ == 0) {
        LogDebug("DFP: canReplace skipped: filter did not reach a scan (applied=0)");
        return;
    }
    if (simpleFilter != nullptr) {
        return;
    }
    if (joinType != OMNI_JOIN_TYPE_INNER && joinType != OMNI_JOIN_TYPE_LEFT_SEMI) {
        return;
    }
    if (probeHashCols.size() != 1 || !buildOutputCols.empty()) {
        return;
    }
    const auto& raw = std::visit(
        [](auto&& arg) -> const std::unordered_map<int32_t, ::common::FilterPtr>& { return arg.GetDynamicFilters(); },
        *hashTables);
    if (raw.empty()) {
        return;
    }
    for (const auto& [channel, filter] : raw) {
        (void)channel;
        if (filter != nullptr && filter->kind() == ::common::FilterKind::kBigintValuesUsingBloomFilter) {
            LogDebug("DFP: canReplace skipped bloom probeCh=%d", probeHashCols[0]);
            return;
        }
    }
    const bool hasDuplicateKeys = std::visit([](auto&& arg) { return arg.HasDuplicateKeys(); }, *hashTables);
    if (hasDuplicateKeys) {
        LogDebug("DFP: canReplace skipped duplicate build keys probeCh=%d", probeHashCols[0]);
        return;
    }
    canReplaceWithDynamicFilter_ = true;
    int filterKind = -1;
    if (!raw.empty() && raw.begin()->second != nullptr) {
        filterKind = static_cast<int>(raw.begin()->second->kind());
    }
    LogDebug("DFP: canReplaceWithDynamicFilter enabled joinType=%d probeCh=%d filterKind=%d "
             "filterCount=%zu appliedCount=%zu",
             static_cast<int>(joinType), probeHashCols[0], filterKind, raw.size(), dynamicFiltersAppliedCount_);
}

int32_t LookupJoinOperator::EmitReplacedWithDynamicFilterOutput(VectorBatch** outputVecBatch)
{
    outputBuilder->BuildPassthroughProbeOutput(curInputBatch, outputVecBatch, buildSide);
    VectorHelper::FreeVecBatch(curInputBatch);
    curInputBatch = nullptr;
    curProbePosition = 0;
    if (noMoreInput_) {
        SetStatus(OMNI_STATUS_FINISHED);
    }
    if ((*outputVecBatch != nullptr)) {
        UpdateGetOutputInfo((*outputVecBatch)->GetRowCount());
    } else {
        UpdateGetOutputInfo(0);
    }
    return 0;
}

template <typename T, bool hasJoinFilter, JoinType joinType, bool hasNull>
void LookupJoinOperator::ArrayJoinProbe(BaseVector*** buildColumns, size_t probeHashColsCount, T&& arg,
                                        ExecutionContext* contextPtr)
{
    int32_t tmpProbePosition = curProbePosition;
    int32_t numProbeRows = curInputBatch->GetRowCount();
    bool hasProduceRow = false;
    for (; tmpProbePosition < numProbeRows; tmpProbePosition++) {
        // spill case: get probePosition from subPartitionProbePermutation_
        // normal case: probePosition = tmpProbePosition
        int32_t probePosition = ProbePhysicalRow(tmpProbePosition);
        if constexpr (hasNull) {
            if (probeHashColumns[0]->IsNull(probePosition)) {
                if constexpr (joinType == OMNI_JOIN_TYPE_LEFT || joinType == OMNI_JOIN_TYPE_FULL ||
                              joinType == OMNI_JOIN_TYPE_LEFT_ANTI) {
                    outputBuilder->AppendRow(probePosition, nullptr, 0);
                }
                continue;
            }
        }
        auto result =
            arg.Find(probeSerializers, contextPtr, probeHashColumns, probeHashColsCount, probePosition, partitionMask);
        if constexpr (joinType == OMNI_JOIN_TYPE_LEFT || joinType == OMNI_JOIN_TYPE_FULL ||
                      joinType == OMNI_JOIN_TYPE_LEFT_ANTI) {
            hasProduceRow = false;
        }
        if (result.IsInsert()) {
            auto it = result.GetValue()->Begin();
            ProbeJoinPosition<hasJoinFilter>(probePosition);
            while (it.IsOk()) {
                uint64_t address;
                if constexpr (joinType != OMNI_JOIN_TYPE_LEFT_ANTI && joinType != OMNI_JOIN_TYPE_FULL) {
                    address = LookupJoinOutputBuilder::EncodeAddress(it->rowIdx, it->vecBatchIdx);
                }
                bool filterResult = true;
                if constexpr (hasJoinFilter) {
                    filterResult = BuildJoinPosition(partitionMask, it->rowIdx, it->vecBatchIdx, contextPtr);
                    if (filterResult) {
                        if constexpr (joinType != OMNI_JOIN_TYPE_LEFT_ANTI && joinType != OMNI_JOIN_TYPE_FULL) {
                            outputBuilder->AppendRow(probePosition, buildColumns, address);
                        }
                        if constexpr (joinType == OMNI_JOIN_TYPE_RIGHT) {
                            arg.PositionVisited(it);
                        }
                        if constexpr (joinType == OMNI_JOIN_TYPE_LEFT || joinType == OMNI_JOIN_TYPE_LEFT_ANTI) {
                            hasProduceRow = true;
                        }
                        if constexpr (joinType == OMNI_JOIN_TYPE_LEFT_SEMI || joinType == OMNI_JOIN_TYPE_LEFT_ANTI) {
                            break;
                        }
                    }
                } else {
                    if constexpr (joinType != OMNI_JOIN_TYPE_LEFT_ANTI && joinType != OMNI_JOIN_TYPE_FULL) {
                        outputBuilder->AppendRow(probePosition, buildColumns, address);
                    }
                    if constexpr (joinType == OMNI_JOIN_TYPE_RIGHT) {
                        arg.PositionVisited(it);
                    }
                    if constexpr (joinType == OMNI_JOIN_TYPE_LEFT || joinType == OMNI_JOIN_TYPE_LEFT_ANTI) {
                        hasProduceRow = true;
                    }
                    if constexpr (joinType == OMNI_JOIN_TYPE_LEFT_SEMI || joinType == OMNI_JOIN_TYPE_LEFT_ANTI) {
                        break;
                    }
                }
                if constexpr (joinType == OMNI_JOIN_TYPE_FULL) {
                    if (filterResult) {
                        address = LookupJoinOutputBuilder::EncodeAddress(it->rowIdx, it->vecBatchIdx);
                        outputBuilder->AppendRow(probePosition, buildColumns, address);
                        arg.PositionVisited(it);
                        hasProduceRow = true;
                    }
                }
                ++it;
            }
        }
        if constexpr (joinType == OMNI_JOIN_TYPE_LEFT || joinType == OMNI_JOIN_TYPE_FULL ||
                      joinType == OMNI_JOIN_TYPE_LEFT_ANTI) {
            if (!hasProduceRow) {
                outputBuilder->AppendRow(probePosition, nullptr, 0);
            }
        }
        if (outputBuilder->IsFull()) {
            curProbePosition = tmpProbePosition + 1;
            return;
        }
    }
    curProbePosition = numProbeRows;
}

template <typename T, bool hasJoinFilter, JoinType joinType>
void LookupJoinOperator::DealWithProbeMatchResult(int64_t* matchRowsData, int64_t* matchSlotsData,
                                                  int64_t* noMatchRowsData, int32_t matchRowCnt, int32_t noMatchRowCnt,
                                                  T&& arg, ExecutionContext* contextPtr, BaseVector*** buildColumns)
{
    bool hasProduceRow = false;
    auto& arrayTable = arg.GetArrayTable(partitionMask);
    for (int32_t j = 0; j < matchRowCnt; j++) {
        auto it = arrayTable->TransformPtr(matchSlotsData[j])->Begin();
        auto rowIndex = matchRowsData[j];
        if constexpr (hasJoinFilter && (joinType == OMNI_JOIN_TYPE_LEFT || joinType == OMNI_JOIN_TYPE_FULL ||
                                        joinType == OMNI_JOIN_TYPE_LEFT_ANTI)) {
            hasProduceRow = false;
        }
        ProbeJoinPosition<hasJoinFilter>(rowIndex);
        while (it.IsOk()) {
            uint64_t address;
            if constexpr (joinType != OMNI_JOIN_TYPE_LEFT_ANTI && joinType != OMNI_JOIN_TYPE_FULL) {
                address = LookupJoinOutputBuilder::EncodeAddress(it->rowIdx, it->vecBatchIdx);
            }
            bool filterResult = true;
            if constexpr (hasJoinFilter) {
                filterResult = BuildJoinPosition(partitionMask, it->rowIdx, it->vecBatchIdx, contextPtr);
                if (filterResult) {
                    if constexpr (joinType != OMNI_JOIN_TYPE_LEFT_ANTI && joinType != OMNI_JOIN_TYPE_FULL) {
                        outputBuilder->AppendRow(rowIndex, buildColumns, address);
                    }
                    if constexpr (joinType == OMNI_JOIN_TYPE_LEFT || joinType == OMNI_JOIN_TYPE_RIGHT ||
                                  joinType == OMNI_JOIN_TYPE_LEFT_ANTI) {
                        hasProduceRow = true;
                    }
                    if constexpr (joinType == OMNI_JOIN_TYPE_RIGHT) {
                        arg.PositionVisited(it);
                    }
                    if constexpr (joinType == OMNI_JOIN_TYPE_LEFT_SEMI || joinType == OMNI_JOIN_TYPE_LEFT_ANTI) {
                        break;
                    }
                }
            } else {
                if constexpr (joinType != OMNI_JOIN_TYPE_LEFT_ANTI && joinType != OMNI_JOIN_TYPE_FULL) {
                    outputBuilder->AppendRow(rowIndex, buildColumns, address);
                }
                if constexpr (joinType == OMNI_JOIN_TYPE_RIGHT) {
                    arg.PositionVisited(it);
                }
                if constexpr (joinType == OMNI_JOIN_TYPE_LEFT_SEMI || joinType == OMNI_JOIN_TYPE_LEFT_ANTI) {
                    break;
                }
            }
            if constexpr (joinType == OMNI_JOIN_TYPE_FULL) {
                if (filterResult) {
                    address = LookupJoinOutputBuilder::EncodeAddress(it->rowIdx, it->vecBatchIdx);
                    outputBuilder->AppendRow(rowIndex, buildColumns, address);
                    arg.PositionVisited(it);
                    hasProduceRow = true;
                }
            }
            ++it;
        }
        if constexpr (hasJoinFilter && (joinType == OMNI_JOIN_TYPE_LEFT || joinType == OMNI_JOIN_TYPE_FULL ||
                                        joinType == OMNI_JOIN_TYPE_LEFT_ANTI)) {
            if (!hasProduceRow) {
                outputBuilder->AppendRow(rowIndex, nullptr, 0);
            }
        }
    }
    if constexpr (joinType == OMNI_JOIN_TYPE_LEFT || joinType == OMNI_JOIN_TYPE_FULL ||
                  joinType == OMNI_JOIN_TYPE_LEFT_ANTI) {
        for (int32_t j = 0; j < noMatchRowCnt; j++) {
            outputBuilder->AppendRow(noMatchRowsData[j], nullptr, 0);
        }
    }
}

template <typename T, typename KeyType, bool hasJoinFilter, JoinType joinType, bool hasNull>
void LookupJoinOperator::DealWithProbeMatchResultNeon(KeyType* hashes, KeyType* matches, int32_t len, int32_t rowStart,
                                                      const int64_t* slots, const bool* isAssigned, T&& arg,
                                                      ExecutionContext* contextPtr, BaseVector*** buildColumns)
{
    bool hasProduceRow = false;
    auto& arrayTable = arg.GetArrayTable(partitionMask);
    auto probeVector = probeHashColumns[0];
    for (int32_t j = 0; j < len; j++) {
        bool notNull = true;
        int32_t rowIndex = rowStart + j;
        if constexpr (hasNull) {
            notNull = !probeVector->IsNull(rowIndex);
        }
        if (matches[j] && notNull && isAssigned[hashes[j]]) {
            auto it = arrayTable->TransformPtr(slots[hashes[j]])->Begin();
            if constexpr (hasJoinFilter && (joinType == OMNI_JOIN_TYPE_LEFT || joinType == OMNI_JOIN_TYPE_FULL ||
                                            joinType == OMNI_JOIN_TYPE_LEFT_ANTI)) {
                hasProduceRow = false;
            }
            ProbeJoinPosition<hasJoinFilter>(rowIndex);
            while (it.IsOk()) {
                uint64_t address;
                if constexpr (joinType != OMNI_JOIN_TYPE_LEFT_ANTI && joinType != OMNI_JOIN_TYPE_FULL) {
                    address = LookupJoinOutputBuilder::EncodeAddress(it->rowIdx, it->vecBatchIdx);
                }
                bool filterResult = true;
                if constexpr (hasJoinFilter) {
                    filterResult = BuildJoinPosition(partitionMask, it->rowIdx, it->vecBatchIdx, contextPtr);
                    if (filterResult) {
                        if constexpr (joinType != OMNI_JOIN_TYPE_LEFT_ANTI && joinType != OMNI_JOIN_TYPE_FULL) {
                            outputBuilder->AppendRow(rowIndex, buildColumns, address);
                        }
                        if constexpr (joinType == OMNI_JOIN_TYPE_LEFT || joinType == OMNI_JOIN_TYPE_RIGHT ||
                                      joinType == OMNI_JOIN_TYPE_LEFT_ANTI) {
                            hasProduceRow = true;
                        }
                        if constexpr (joinType == OMNI_JOIN_TYPE_RIGHT) {
                            arg.PositionVisited(it);
                        }
                        if constexpr (joinType == OMNI_JOIN_TYPE_LEFT_SEMI || joinType == OMNI_JOIN_TYPE_LEFT_ANTI) {
                            break;
                        }
                    }
                } else {
                    if constexpr (joinType != OMNI_JOIN_TYPE_LEFT_ANTI && joinType != OMNI_JOIN_TYPE_FULL) {
                        outputBuilder->AppendRow(rowIndex, buildColumns, address);
                    }
                    if constexpr (joinType == OMNI_JOIN_TYPE_RIGHT) {
                        arg.PositionVisited(it);
                    }
                    if constexpr (joinType == OMNI_JOIN_TYPE_LEFT_SEMI || joinType == OMNI_JOIN_TYPE_LEFT_ANTI) {
                        break;
                    }
                }
                if constexpr (joinType == OMNI_JOIN_TYPE_FULL) {
                    if (filterResult) {
                        address = LookupJoinOutputBuilder::EncodeAddress(it->rowIdx, it->vecBatchIdx);
                        outputBuilder->AppendRow(rowIndex, buildColumns, address);
                        arg.PositionVisited(it);
                        hasProduceRow = true;
                    }
                }
                ++it;
            }
            if constexpr (hasJoinFilter && (joinType == OMNI_JOIN_TYPE_LEFT || joinType == OMNI_JOIN_TYPE_FULL ||
                                            joinType == OMNI_JOIN_TYPE_LEFT_ANTI)) {
                if (!hasProduceRow) {
                    outputBuilder->AppendRow(rowIndex, nullptr, 0);
                }
            }
        } else if constexpr (joinType == OMNI_JOIN_TYPE_LEFT || joinType == OMNI_JOIN_TYPE_FULL ||
                             joinType == OMNI_JOIN_TYPE_LEFT_ANTI) {
            outputBuilder->AppendRow(rowIndex, nullptr, 0);
        }
    }
}

void Int16ArrayCompareNeon(int16_t* originKey, int16_t* keyResult, int16_t* cmpResult, int16x8_t vMin, int16x8_t vMax,
                           int16_t minValue, int16_t maxValue)
{
    int16x8x3_t vCmp;
    int16x8x3_t vecKey;
    int16x8x3_t vIndex;

    vecKey = vld3q_s16(originKey + 8);

    keyResult[0] = originKey[0] - minValue;
    keyResult[1] = originKey[1] - minValue;
    vIndex.val[0] = vsubq_s16(vecKey.val[0], vMin);
    keyResult[2] = originKey[2] - minValue;
    keyResult[3] = originKey[3] - minValue;
    keyResult[4] = originKey[4] - minValue;
    keyResult[5] = originKey[5] - minValue;
    vIndex.val[1] = vsubq_s16(vecKey.val[1], vMin);
    keyResult[6] = originKey[6] - minValue;
    keyResult[7] = originKey[7] - minValue;
    vIndex.val[2] = vsubq_s16(vecKey.val[2], vMin);
    vst3q_s16(keyResult + 8, vIndex);

    cmpResult[0] = maxValue >= originKey[0] && originKey[0] >= minValue;
    cmpResult[1] = maxValue >= originKey[1] && originKey[1] >= minValue;
    cmpResult[2] = maxValue >= originKey[2] && originKey[2] >= minValue;
    vCmp.val[0] = (int16x8_t)vcgeq_s16(vecKey.val[0], vMin);
    vCmp.val[0] = vandq_s16(vCmp.val[0], (int16x8_t)vcleq_s16(vecKey.val[0], vMax));
    cmpResult[3] = maxValue >= originKey[3] && originKey[3] >= minValue;
    cmpResult[4] = maxValue >= originKey[4] && originKey[4] >= minValue;
    cmpResult[5] = maxValue >= originKey[5] && originKey[5] >= minValue;
    vCmp.val[1] = (int16x8_t)vcgeq_s16(vecKey.val[1], vMin);
    vCmp.val[1] = vandq_s16(vCmp.val[1], (int16x8_t)vcleq_s16(vecKey.val[1], vMax));
    cmpResult[6] = maxValue >= originKey[6] && originKey[6] >= minValue;
    cmpResult[7] = maxValue >= originKey[7] && originKey[7] >= minValue;
    vCmp.val[2] = (int16x8_t)vcgeq_s16(vecKey.val[2], vMin);
    vCmp.val[2] = vandq_s16(vCmp.val[2], (int16x8_t)vcleq_s16(vecKey.val[2], vMax));

    vst3q_s16(cmpResult + 8, vCmp);
}

void Int32ArrayCompareNeon(int32_t* originKey, int32_t* keyResult, int32_t* cmpResult, int32x4_t vMin, int32x4_t vMax,
                           int32_t minValue, int32_t maxValue)
{
    int32x4x3_t vCmp;
    int32x4x3_t vecKey;
    int32x4x3_t vIndex;

    vecKey = vld3q_s32(originKey + 4);

    keyResult[0] = originKey[0] - minValue;
    vIndex.val[0] = vsubq_s32(vecKey.val[0], vMin);
    keyResult[1] = originKey[1] - minValue;
    vIndex.val[1] = vsubq_s32(vecKey.val[1], vMin);
    keyResult[2] = originKey[2] - minValue;
    vIndex.val[2] = vsubq_s32(vecKey.val[2], vMin);
    keyResult[3] = originKey[3] - minValue;
    vst3q_s32(keyResult + 4, vIndex);

    cmpResult[0] = maxValue >= originKey[0] && originKey[0] >= minValue;
    vCmp.val[0] = (int32x4_t)vcgeq_s32(vecKey.val[0], vMin);
    vCmp.val[0] = vandq_s32(vCmp.val[0], (int32x4_t)vcleq_s32(vecKey.val[0], vMax));
    cmpResult[1] = maxValue >= originKey[1] && originKey[1] >= minValue;
    vCmp.val[1] = (int32x4_t)vcgeq_s32(vecKey.val[1], vMin);
    vCmp.val[1] = vandq_s32(vCmp.val[1], (int32x4_t)vcleq_s32(vecKey.val[1], vMax));
    cmpResult[2] = maxValue >= originKey[2] && originKey[2] >= minValue;
    vCmp.val[2] = (int32x4_t)vcgeq_s32(vecKey.val[2], vMin);
    vCmp.val[2] = vandq_s32(vCmp.val[2], (int32x4_t)vcleq_s32(vecKey.val[2], vMax));
    cmpResult[3] = maxValue >= originKey[3] && originKey[3] >= minValue;

    vst3q_s32(cmpResult + 4, vCmp);
}

void Int64ArrayCompareNeon(int64_t* originKey, int64_t* keyResult, int64_t* cmpResult, int64x2_t vMin, int64x2_t vMax,
                           int64_t minValue, int64_t maxValue)
{
    int64x2x3_t vCmp;
    int64x2x3_t vecKey;
    int64x2x3_t vHashes;

    vecKey = vld3q_s64(originKey + 2);

    keyResult[0] = originKey[0] - minValue;
    vHashes.val[0] = vsubq_s64(vecKey.val[0], vMin);
    vHashes.val[1] = vsubq_s64(vecKey.val[1], vMin);
    keyResult[1] = originKey[1] - minValue;
    vHashes.val[2] = vsubq_s64(vecKey.val[2], vMin);
    vst3q_s64(keyResult + 2, vHashes);

    cmpResult[0] = maxValue >= originKey[0] && originKey[0] >= minValue;
    vCmp.val[0] = (int64x2_t)vcgeq_s64(vecKey.val[0], vMin);
    vCmp.val[0] = vandq_s64(vCmp.val[0], (int64x2_t)vcleq_s64(vecKey.val[0], vMax));
    vCmp.val[1] = (int64x2_t)vcgeq_s64(vecKey.val[1], vMin);
    vCmp.val[1] = vandq_s64(vCmp.val[1], (int64x2_t)vcleq_s64(vecKey.val[1], vMax));

    cmpResult[1] = maxValue >= originKey[1] && originKey[1] >= minValue;
    vCmp.val[2] = (int64x2_t)vcgeq_s64(vecKey.val[2], vMin);
    vCmp.val[2] = vandq_s64(vCmp.val[2], (int64x2_t)vcleq_s64(vecKey.val[2], vMax));

    vst3q_s64(cmpResult + 2, vCmp);
}

template <typename T, bool hasJoinFilter, JoinType joinType, bool hasNull>
void LookupJoinOperator::ArrayJoinProbeSIMDNeon(BaseVector*** buildColumns, size_t probeHashColsCount, T&& arg,
                                                ExecutionContext* contextPtr)
{
    // 4*128/8
    constexpr int32_t simdLen = 64;
    auto inputRowCount = curInputBatch->GetRowCount();
    auto probeVector = arg.GetSingleProbeHashKeyBase(probeHashColumns);
    using KeyType = typename std::remove_pointer<decltype(probeVector)>::type;
    // get KeyType from hashmap
    constexpr int32_t vecLanes = simdLen / sizeof(KeyType);
    int32_t probePosition = curProbePosition;
    probeVector += probePosition;
    __builtin_prefetch(probeVector, 0, 3);
    int32_t end = inputRowCount / vecLanes * vecLanes;
    auto maxMinPair = arg.GetmaxMinValue(partitionMask);
    auto minValue = static_cast<KeyType>(maxMinPair.second);
    auto maxValue = static_cast<KeyType>(maxMinPair.first);
    auto& arrayTable = arg.GetArrayTable(partitionMask);
    bool* isAssigned = arrayTable->GetAssigned();
    auto slots = reinterpret_cast<int64_t*>(arrayTable->GetSlots());
    alignas(ALIGNMENT_SIZE) KeyType hashes[vecLanes];
    alignas(ALIGNMENT_SIZE) KeyType matches[vecLanes];
    if constexpr (std::is_same_v<KeyType, int16_t>) {
        int16x8_t vMin = vdupq_n_s16(minValue);
        int16x8_t vMax = vdupq_n_s16(maxValue);
        for (; probePosition < end; probePosition += vecLanes) {
            Int16ArrayCompareNeon(probeVector, hashes, matches, vMin, vMax, minValue, maxValue);
            probeVector += vecLanes;
            __builtin_prefetch(probeVector, 0, 3);

            DealWithProbeMatchResultNeon<decltype(arg), KeyType, hasJoinFilter, joinType, hasNull>(
                hashes, matches, vecLanes, probePosition, slots, isAssigned, arg, contextPtr, buildColumns);

            if (UNLIKELY(outputBuilder->IsFull())) {
                curProbePosition = probePosition + vecLanes;
                return;
            }
        }
    } else if constexpr (std::is_same_v<KeyType, int32_t>) {
        int32x4_t vMin = vdupq_n_s32(minValue);
        int32x4_t vMax = vdupq_n_s32(maxValue);
        for (; probePosition < end; probePosition += vecLanes) {
            Int32ArrayCompareNeon(probeVector, hashes, matches, vMin, vMax, minValue, maxValue);
            probeVector += vecLanes;
            __builtin_prefetch(probeVector, 0, 3);

            DealWithProbeMatchResultNeon<decltype(arg), KeyType, hasJoinFilter, joinType, hasNull>(
                hashes, matches, vecLanes, probePosition, slots, isAssigned, arg, contextPtr, buildColumns);

            if (UNLIKELY(outputBuilder->IsFull())) {
                curProbePosition = probePosition + vecLanes;
                return;
            }
        }
    } else if constexpr (std::is_same_v<KeyType, int64_t>) {
        int64x2_t vMin = vdupq_n_s64(minValue);
        int64x2_t vMax = vdupq_n_s64(maxValue);
        for (; probePosition < end; probePosition += vecLanes) {
            Int64ArrayCompareNeon(probeVector, hashes, matches, vMin, vMax, minValue, maxValue);
            probeVector += vecLanes;
            __builtin_prefetch(probeVector, 0, 3);

            DealWithProbeMatchResultNeon<decltype(arg), KeyType, hasJoinFilter, joinType, hasNull>(
                hashes, matches, vecLanes, probePosition, slots, isAssigned, arg, contextPtr, buildColumns);

            if (UNLIKELY(outputBuilder->IsFull())) {
                curProbePosition = probePosition + vecLanes;
                return;
            }
        }
    }
    curProbePosition = probePosition;
    // deal with rest of rows
    ArrayJoinProbe<decltype(arg), hasJoinFilter, joinType, hasNull>(buildColumns, probeHashColsCount, arg, contextPtr);
}

template <bool hasJoinFilter, bool singleHT>
void LookupJoinOperator::ProbeBatchForInnerJoin()
{
    std::visit(
        [&](auto&& arg) {
            auto inputRowCount = curInputBatch->GetRowCount();
            auto contextPtr = executionContext.get();
            uint32_t partition = partitionMask;
            auto buildColumns = arg.GetColumns(partition);
            auto probeHashColsCount = probeHashCols.size();
            int32_t tmpProbePosition = curProbePosition;
            InitForProbe<hasJoinFilter>(partition);
            bool isInsert = true;
            typename std::decay_t<decltype(arg)>::Mapped* rowRefList = nullptr;
            // get KeyType from hashmap
            using KeyType = decltype(arg.keyType);
            KeyType cacheKeyValue{};
            if constexpr (singleHT && std::remove_reference<decltype(arg)>::type::IS_SIMPLE_KEY) {
                if (probeSimd) {
                    if (probeHashColumns[0]->HasNull()) {
                        ArrayJoinProbeSIMDNeon<decltype(arg), hasJoinFilter, OMNI_JOIN_TYPE_INNER, true>(
                            buildColumns, probeHashColsCount, arg, contextPtr);
                    } else {
                        ArrayJoinProbeSIMDNeon<decltype(arg), hasJoinFilter, OMNI_JOIN_TYPE_INNER, false>(
                            buildColumns, probeHashColsCount, arg, contextPtr);
                    }
                    return;
                }
            }
            if (std::remove_reference_t<decltype(arg)>::IS_SIMPLE_KEY && !arg.GetIsMultiCols() &&
                CanCacheSingleProbeKey()) {
                for (; tmpProbePosition < inputRowCount; tmpProbePosition++) {
                    int32_t probePosition = ProbePhysicalRow(tmpProbePosition);
                    if (curProbeNulls[probePosition]) {
                        continue;
                    }
                    if constexpr (!singleHT) {
                        // spill case: curProbeSubPartitions[static_cast<size_t>(probePosition)];
                        // normal case: HashUtil::GetRawHashPartition(curProbeHashes[probePosition], partitionMask);
                        partition = GetProbePartition(probePosition);
                    }

                    auto result = arg.Find(probeSerializers, contextPtr, probeHashColumns, probeHashColsCount,
                                           probePosition, partition);
                    isInsert = result.IsInsert();
                    if (!isInsert) {
                        continue;
                    }
                    rowRefList = result.GetValue();
                    cacheKeyValue = arg.GetKeyValue(probeHashColumns, probePosition);
                    break;
                }
            }

            for (; tmpProbePosition < inputRowCount; tmpProbePosition++) {
                int32_t probePosition = ProbePhysicalRow(tmpProbePosition);
                if (curProbeNulls[probePosition]) {
                    continue;
                }

                if constexpr (!singleHT) {
                    partition = GetProbePartition(probePosition);
                    buildColumns = arg.GetColumns(partition);
                    InitForProbe<hasJoinFilter>(partition, false);
                }
                // only support single probe column
                if (std::remove_reference_t<decltype(arg)>::IS_SIMPLE_KEY && !arg.GetIsMultiCols() &&
                    CanCacheSingleProbeKey()) {
                    auto keyValue = arg.GetKeyValue(probeHashColumns, probePosition);
                    if (keyValue != cacheKeyValue) {
                        cacheKeyValue = keyValue;
                        auto result = arg.Find(probeSerializers, contextPtr, probeHashColumns, probeHashColsCount,
                                               probePosition, partition);
                        isInsert = result.IsInsert();
                        if (!isInsert) {
                            continue;
                        }
                        rowRefList = result.GetValue();
                    } else {
                        if (!isInsert) {
                            continue;
                        }
                    }
                } else {
                    auto result = arg.Find(probeSerializers, contextPtr, probeHashColumns, probeHashColsCount,
                                           probePosition, partition);
                    isInsert = result.IsInsert();
                    if (!isInsert) {
                        continue;
                    }
                    rowRefList = result.GetValue();
                }

                // probe matched in hash table
                auto it = rowRefList->Begin();
                ProbeJoinPosition<hasJoinFilter>(probePosition);

                while (it.IsOk()) {
                    auto address = LookupJoinOutputBuilder::EncodeAddress(it->rowIdx, it->vecBatchIdx);
                    if constexpr (hasJoinFilter) {
                        auto filterResult = BuildJoinPosition(partition, it->rowIdx, it->vecBatchIdx, contextPtr);
                        if (filterResult) {
                            outputBuilder->AppendRow(probePosition, buildColumns, address);
                        }
                    } else {
                        outputBuilder->AppendRow(probePosition, buildColumns, address);
                    }
                    ++it;
                }

                if (outputBuilder->IsFull()) {
                    curProbePosition = tmpProbePosition + 1;
                    return;
                }
            }
            curProbePosition = inputRowCount;
        },
        *hashTables);
}

template <bool hasJoinFilter, bool singleHT>
void LookupJoinOperator::ProbeBatchForOppositeSideOuterJoin()
{
    std::visit(
        [&](auto&& arg) {
            auto inputRowCount = curInputBatch->GetRowCount();
            auto contextPtr = executionContext.get();
            uint32_t partition = partitionMask;
            auto buildColumns = arg.GetColumns(partition);
            auto probeHashColsCount = probeHashCols.size();
            InitForProbe<hasJoinFilter>(partition);
            if constexpr (singleHT && std::remove_reference<decltype(arg)>::type::IS_SIMPLE_KEY) {
                if (probeSimd) {
                    // OMNI_JOIN_TYPE_LEFT and OMNI_JOIN_TYPE_RIGHT use same logical ProcessProbe
                    // So we use OMNI_JOIN_TYPE_LEFT for OppositeSideOuterJoin
                    if (probeHashColumns[0]->HasNull()) {
                        ArrayJoinProbeSIMDNeon<decltype(arg), hasJoinFilter, OMNI_JOIN_TYPE_LEFT, true>(
                            buildColumns, probeHashColsCount, arg, contextPtr);
                    } else {
                        ArrayJoinProbeSIMDNeon<decltype(arg), hasJoinFilter, OMNI_JOIN_TYPE_LEFT, false>(
                            buildColumns, probeHashColsCount, arg, contextPtr);
                    }
                    return;
                }
            }
            for (int32_t tmpProbePosition = curProbePosition; tmpProbePosition < inputRowCount; tmpProbePosition++) {
                int32_t probePosition = ProbePhysicalRow(tmpProbePosition);
                if (curProbeNulls[probePosition]) {
                    outputBuilder->AppendRow(probePosition, nullptr, 0);
                    continue;
                }

                if constexpr (!singleHT) {
                    partition = GetProbePartition(probePosition);
                    buildColumns = arg.GetColumns(partition);
                    InitForProbe<hasJoinFilter>(partition, false);
                }
                bool hasProduceRow = false;
                auto result = arg.Find(probeSerializers, contextPtr, probeHashColumns, probeHashColsCount,
                                       probePosition, partition);
                if (result.IsInsert()) {
                    // probe matched in hash table
                    auto it = result.GetValue()->Begin();
                    ProbeJoinPosition<hasJoinFilter>(probePosition);
                    while (it.IsOk()) {
                        auto address = LookupJoinOutputBuilder::EncodeAddress(it->rowIdx, it->vecBatchIdx);
                        if constexpr (hasJoinFilter) {
                            auto filterResult = BuildJoinPosition(partition, it->rowIdx, it->vecBatchIdx, contextPtr);
                            if (filterResult) {
                                outputBuilder->AppendRow(probePosition, buildColumns, address);
                                hasProduceRow = true;
                            }
                        } else {
                            outputBuilder->AppendRow(probePosition, buildColumns, address);
                            hasProduceRow = true;
                        }
                        ++it;
                    }
                }
                if (!hasProduceRow) {
                    outputBuilder->AppendRow(probePosition, nullptr, 0);
                }
                if (outputBuilder->IsFull()) {
                    curProbePosition = tmpProbePosition + 1;
                    return;
                }
            }
            curProbePosition = inputRowCount;
        },
        *hashTables);
}

template <bool hasJoinFilter, bool singleHT>
void LookupJoinOperator::ProbeBatchForSameSideOuterJoin()
{
    std::visit(
        [&](auto&& arg) {
            using Mapped = typename std::decay_t<decltype(arg)>::Mapped;
            if constexpr (std::is_same_v<Mapped, RowRefListWithFlags>) {
                auto inputRowCount = curInputBatch->GetRowCount();
                auto contextPtr = executionContext.get();
                uint32_t partition = partitionMask;
                auto buildColumns = arg.GetColumns(partition);
                auto probeHashColsCount = probeHashCols.size();
                InitForProbe<hasJoinFilter>(partition);
                if constexpr (singleHT && std::remove_reference<decltype(arg)>::type::IS_SIMPLE_KEY) {
                    if (probeSimd) {
                        // OMNI_JOIN_TYPE_RIGHT and OMNI_JOIN_TYPE_RIGHT use same logical ProcessProbe
                        // So we use OMNI_JOIN_TYPE_RIGHT for SameSideOuterJoin
                        if (probeHashColumns[0]->HasNull()) {
                            ArrayJoinProbeSIMDNeon<decltype(arg), hasJoinFilter, OMNI_JOIN_TYPE_RIGHT, true>(
                                buildColumns, probeHashColsCount, arg, contextPtr);
                        } else {
                            ArrayJoinProbeSIMDNeon<decltype(arg), hasJoinFilter, OMNI_JOIN_TYPE_RIGHT, false>(
                                buildColumns, probeHashColsCount, arg, contextPtr);
                        }
                        return;
                    }
                }
                for (int32_t tmpProbePosition = curProbePosition; tmpProbePosition < inputRowCount;
                     tmpProbePosition++) {
                    int32_t probePosition = ProbePhysicalRow(tmpProbePosition);
                    if (curProbeNulls[probePosition]) {
                        continue;
                    }

                    if constexpr (!singleHT) {
                        partition = GetProbePartition(probePosition);
                        buildColumns = arg.GetColumns(partition);
                        InitForProbe<hasJoinFilter>(partition, false);
                    }

                    auto result = arg.Find(probeSerializers, contextPtr, probeHashColumns, probeHashColsCount,
                                           probePosition, partition);
                    if (result.IsInsert()) {
                        auto it = result.GetValue()->Begin();
                        ProbeJoinPosition<hasJoinFilter>(probePosition);
                        while (it.IsOk()) {
                            auto address = LookupJoinOutputBuilder::EncodeAddress(it->rowIdx, it->vecBatchIdx);
                            if constexpr (hasJoinFilter) {
                                auto filterResult =
                                    BuildJoinPosition(partition, it->rowIdx, it->vecBatchIdx, contextPtr);
                                if (filterResult) {
                                    outputBuilder->AppendRow(probePosition, buildColumns, address);
                                    arg.PositionVisited(it);
                                }
                            } else {
                                outputBuilder->AppendRow(probePosition, buildColumns, address);
                                arg.PositionVisited(it);
                            }
                            ++it;
                        }
                    }
                    if (outputBuilder->IsFull()) {
                        curProbePosition = tmpProbePosition + 1;
                        return;
                    }
                }
                curProbePosition = inputRowCount;
            }
        },
        *hashTables);
}

template <bool hasJoinFilter, bool singleHT>
void LookupJoinOperator::ProbeBatchForFullJoin()
{
    std::visit(
        [&](auto&& arg) {
            using Mapped = typename std::decay_t<decltype(arg)>::Mapped;
            if constexpr (std::is_same_v<Mapped, RowRefListWithFlags>) {
                auto inputRowCount = curInputBatch->GetRowCount();
                auto contextPtr = executionContext.get();
                uint32_t partition = partitionMask;
                auto buildColumns = arg.GetColumns(partition);
                auto probeHashColsCount = probeHashCols.size();
                InitForProbe<hasJoinFilter>(partition);
                if constexpr (singleHT && std::remove_reference<decltype(arg)>::type::IS_SIMPLE_KEY) {
                    if (probeSimd) {
                        if (probeHashColumns[0]->HasNull()) {
                            ArrayJoinProbeSIMDNeon<decltype(arg), hasJoinFilter, OMNI_JOIN_TYPE_FULL, true>(
                                buildColumns, probeHashColsCount, arg, contextPtr);
                        } else {
                            ArrayJoinProbeSIMDNeon<decltype(arg), hasJoinFilter, OMNI_JOIN_TYPE_FULL, false>(
                                buildColumns, probeHashColsCount, arg, contextPtr);
                        }
                        return;
                    }
                }
                for (int32_t tmpProbePosition = curProbePosition; tmpProbePosition < inputRowCount;
                     tmpProbePosition++) {
                    int32_t probePosition = ProbePhysicalRow(tmpProbePosition);
                    if (curProbeNulls[probePosition]) {
                        outputBuilder->AppendRow(probePosition, nullptr, 0);
                        continue;
                    }
                    if constexpr (!singleHT) {
                        partition = GetProbePartition(probePosition);
                        buildColumns = arg.GetColumns(partition);
                        InitForProbe<hasJoinFilter>(partition, false);
                    }
                    bool hasProduceRow = false;
                    auto result = arg.Find(probeSerializers, contextPtr, probeHashColumns, probeHashColsCount,
                                           probePosition, partition);
                    if (result.IsInsert()) {
                        // probe matched in hash table
                        auto it = result.GetValue()->Begin();
                        ProbeJoinPosition<hasJoinFilter>(probePosition);

                        while (it.IsOk()) {
                            bool appendRow = true;
                            if constexpr (hasJoinFilter) {
                                appendRow = BuildJoinPosition(partition, it->rowIdx, it->vecBatchIdx, contextPtr);
                            }
                            if (appendRow) {
                                auto address = LookupJoinOutputBuilder::EncodeAddress(it->rowIdx, it->vecBatchIdx);
                                outputBuilder->AppendRow(probePosition, buildColumns, address);
                                arg.PositionVisited(it);
                                hasProduceRow = true;
                            }
                            ++it;
                        }
                    }
                    if (!hasProduceRow) {
                        outputBuilder->AppendRow(probePosition, nullptr, 0);
                    }

                    if (outputBuilder->IsFull()) {
                        curProbePosition = tmpProbePosition + 1;
                        return;
                    }
                }
                curProbePosition = inputRowCount;
            }
        },
        *hashTables);
}

template <bool hasJoinFilter, bool singleHT>
void LookupJoinOperator::ProbeBatchForLeftSemiJoin()
{
    std::visit(
        [&](auto&& arg) {
            auto inputRowCount = curInputBatch->GetRowCount();
            auto contextPtr = executionContext.get();
            uint32_t partition = partitionMask;
            auto buildColumns = arg.GetColumns(partition);
            auto probeHashColsCount = probeHashCols.size();
            InitForProbe<hasJoinFilter>(partition);
            if constexpr (singleHT && std::remove_reference<decltype(arg)>::type::IS_SIMPLE_KEY) {
                if (probeSimd) {
                    if (probeHashColumns[0]->HasNull()) {
                        ArrayJoinProbeSIMDNeon<decltype(arg), hasJoinFilter, OMNI_JOIN_TYPE_LEFT_SEMI, true>(
                            buildColumns, probeHashColsCount, arg, contextPtr);
                    } else {
                        ArrayJoinProbeSIMDNeon<decltype(arg), hasJoinFilter, OMNI_JOIN_TYPE_LEFT_SEMI, false>(
                            buildColumns, probeHashColsCount, arg, contextPtr);
                    }
                    return;
                }
            }
            for (int32_t tmpProbePosition = curProbePosition; tmpProbePosition < inputRowCount; tmpProbePosition++) {
                int32_t probePosition = ProbePhysicalRow(tmpProbePosition);
                if (curProbeNulls[probePosition]) {
                    continue;
                }
                if constexpr (!singleHT) {
                    partition = GetProbePartition(probePosition);
                    buildColumns = arg.GetColumns(partition);
                    InitForProbe<hasJoinFilter>(partition, false);
                }

                auto result = arg.Find(probeSerializers, contextPtr, probeHashColumns, probeHashColsCount,
                                       probePosition, partition);
                if (!result.IsInsert()) {
                    continue;
                }
                // probe matched in hash table
                auto it = result.GetValue()->Begin();
                ProbeJoinPosition<hasJoinFilter>(probePosition);

                while (it.IsOk()) {
                    auto address = LookupJoinOutputBuilder::EncodeAddress(it->rowIdx, it->vecBatchIdx);
                    if constexpr (hasJoinFilter) {
                        auto filterResult = BuildJoinPosition(partition, it->rowIdx, it->vecBatchIdx, contextPtr);
                        if (filterResult) {
                            outputBuilder->AppendRow(probePosition, buildColumns, address);
                            break;
                        }
                    } else {
                        outputBuilder->AppendRow(probePosition, buildColumns, address);
                        break;
                    }
                    ++it;
                }

                if (outputBuilder->IsFull()) {
                    curProbePosition = tmpProbePosition + 1;
                    return;
                }
            }
            curProbePosition = inputRowCount;
        },
        *hashTables);
}

template <bool hasJoinFilter, bool singleHT>
void LookupJoinOperator::ProbeBatchForLeftAntiJoin()
{
    std::visit(
        [&](auto&& arg) {
            auto inputRowCount = curInputBatch->GetRowCount();
            auto contextPtr = executionContext.get();
            uint32_t partition = partitionMask;
            auto probeHashColsCount = probeHashCols.size();
            InitForProbe<hasJoinFilter>(partition);
            if constexpr (singleHT && std::remove_reference<decltype(arg)>::type::IS_SIMPLE_KEY) {
                if (probeSimd) {
                    if (probeHashColumns[0]->HasNull()) {
                        ArrayJoinProbeSIMDNeon<decltype(arg), hasJoinFilter, OMNI_JOIN_TYPE_LEFT_ANTI, true>(
                            nullptr, probeHashColsCount, arg, contextPtr);
                    } else {
                        ArrayJoinProbeSIMDNeon<decltype(arg), hasJoinFilter, OMNI_JOIN_TYPE_LEFT_ANTI, false>(
                            nullptr, probeHashColsCount, arg, contextPtr);
                    }
                    return;
                }
            }
            for (int32_t tmpProbePosition = curProbePosition; tmpProbePosition < inputRowCount; tmpProbePosition++) {
                int32_t probePosition = ProbePhysicalRow(tmpProbePosition);
                if (curProbeNulls[probePosition]) {
                    outputBuilder->AppendRow(probePosition, nullptr, 0);
                    continue;
                }

                if constexpr (!singleHT) {
                    partition = GetProbePartition(probePosition);
                    InitForProbe<hasJoinFilter>(partition, false);
                }
                bool hasProduceRow = false;
                auto result = arg.Find(probeSerializers, contextPtr, probeHashColumns, probeHashColsCount,
                                       probePosition, partition);
                if (result.IsInsert()) {
                    // probe matched in hash table
                    auto it = result.GetValue()->Begin();
                    ProbeJoinPosition<hasJoinFilter>(probePosition);

                    while (it.IsOk()) {
                        if constexpr (hasJoinFilter) {
                            auto filterResult = BuildJoinPosition(partition, it->rowIdx, it->vecBatchIdx, contextPtr);
                            if (filterResult) {
                                hasProduceRow = true;
                                break;
                            }
                        } else {
                            hasProduceRow = true;
                            break;
                        }
                        ++it;
                    }
                }

                if (!hasProduceRow) {
                    outputBuilder->AppendRow(probePosition, nullptr, 0);
                }

                if (outputBuilder->IsFull()) {
                    curProbePosition = tmpProbePosition + 1;
                    return;
                }
            }
            curProbePosition = inputRowCount;
        },
        *hashTables);
}

template <bool hasJoinFilter, bool singleHT>
void LookupJoinOperator::ProbeBatchForExistenceJoin()
{
    std::visit(
        [&](auto&& arg) {
            auto inputRowCount = curInputBatch->GetRowCount();
            auto contextPtr = executionContext.get();
            uint32_t partition = partitionMask;
            auto probeHashColsCount = probeHashCols.size();
            InitForProbe<hasJoinFilter>(partition);
            for (int32_t tmpProbePosition = curProbePosition; tmpProbePosition < inputRowCount; tmpProbePosition++) {
                int32_t probePosition = ProbePhysicalRow(tmpProbePosition);
                if (curProbeNulls[probePosition]) {
                    outputBuilder->AppendExistenceRow<false>(probePosition);
                    continue;
                }
                if constexpr (!singleHT) {
                    partition = GetProbePartition(probePosition);
                    InitForProbe<hasJoinFilter>(partition);
                }
                auto result = arg.Find(probeSerializers, contextPtr, probeHashColumns, probeHashColsCount,
                                       probePosition, partition);
                bool hasProduceRow = false;
                if (result.IsInsert()) {
                    // probe matched in hash table
                    auto it = result.GetValue()->Begin();
                    ProbeJoinPosition<hasJoinFilter>(probePosition);
                    while (it.IsOk()) {
                        if constexpr (hasJoinFilter) {
                            auto filterResult = BuildJoinPosition(partition, it->rowIdx, it->vecBatchIdx, contextPtr);
                            if (filterResult) {
                                hasProduceRow = true;
                                outputBuilder->AppendExistenceRow<true>(probePosition);
                                break;
                            }
                        } else {
                            hasProduceRow = true;
                            outputBuilder->AppendExistenceRow<true>(probePosition);
                            break;
                        }
                        ++it;
                    }
                }

                if (!hasProduceRow) {
                    outputBuilder->AppendExistenceRow<false>(probePosition);
                }

                // if the output row count exceeds the maxRowCount
                // then construct output to avoid probeIndex and buildIndex
                // consume excessive memory
                if (outputBuilder->IsFull()) {
                    curProbePosition = tmpProbePosition + 1;
                    return;
                }
            }
            curProbePosition = inputRowCount;
        },
        *hashTables);
}

void LookupJoinOperator::ProcessVectorizedProbe()
{
    constexpr int32_t batchSize = 1024;
    const bool shortCircuit = joinType == OMNI_JOIN_TYPE_LEFT_SEMI || joinType == OMNI_JOIN_TYPE_LEFT_ANTI ||
                              joinType == OMNI_JOIN_TYPE_EXISTENCE;
    // Same side resolution as ProcessProbe: a LEFT/RIGHT join preserves the build side only when the
    // build is on the preserved side; otherwise (including OMNI_BUILD_UNKNOWN) it preserves the probe.
    const bool buildIsPreservedSide = (joinType == OMNI_JOIN_TYPE_LEFT && buildSide == OMNI_BUILD_LEFT) ||
                                      (joinType == OMNI_JOIN_TYPE_RIGHT && buildSide == OMNI_BUILD_RIGHT);
    const bool preserveBuild = joinType == OMNI_JOIN_TYPE_FULL || buildIsPreservedSide;
    const bool preserveProbe =
        joinType == OMNI_JOIN_TYPE_FULL || joinType == OMNI_JOIN_TYPE_LEFT_ANTI ||
        ((joinType == OMNI_JOIN_TYPE_LEFT || joinType == OMNI_JOIN_TYPE_RIGHT) && !buildIsPreservedSide);
    std::visit(
        [&](auto& table) {
            using Iterator = ForwardIterator<typename std::decay_t<decltype(table)>::Mapped>;
            while (curProbePosition < curInputBatch->GetRowCount() && !outputBuilder->IsFull()) {
                if (vectorizedProbeStates_.empty()) {
                    vectorizedProbeEnd_ = std::min(curProbePosition + batchSize, curInputBatch->GetRowCount());
                    for (int32_t logical = curProbePosition; logical < vectorizedProbeEnd_; ++logical) {
                        const int32_t probe = ProbePhysicalRow(logical);
                        const uint32_t partition = isSingleHT ? partitionMask : GetProbePartition(probe);
                        Iterator next;
                        if (!curProbeNulls[probe]) {
                            auto found = table.Find(probeSerializers, executionContext.get(), probeHashColumns,
                                                    probeHashCols.size(), probe, partition);
                            if (found.IsInsert())
                                next = found.GetValue()->Begin();
                        }
                        vectorizedProbeStates_.push_back({probe, partition, next, false, false});
                    }
                }
                std::vector<std::pair<size_t, Iterator>> candidates;
                candidates.reserve(batchSize);
                for (size_t i = 0; i < vectorizedProbeStates_.size() && candidates.size() < batchSize; ++i) {
                    auto& state = vectorizedProbeStates_[i];
                    if (state.finished)
                        continue;
                    auto& next = std::get<Iterator>(state.next);
                    while (next.IsOk() && candidates.size() < batchSize) {
                        candidates.emplace_back(i, next);
                        ++next;
                        if (shortCircuit)
                            break;
                    }
                }
                vectorizedFilter_->BeginBatch(static_cast<int32_t>(candidates.size()));
                for (size_t row = 0; row < candidates.size(); ++row) {
                    auto& state = vectorizedProbeStates_[candidates[row].first];
                    auto it = candidates[row].second;
                    for (size_t c = 0; c < probeFilterCols.size(); ++c) {
                        vectorizedFilter_->SetBatchColumnRow(probeFilterCols[c], row, probeFilterColumns[c],
                                                             state.probe);
                    }
                    const auto& columns = tableBuildFilterColPtrs[state.partition];
                    for (size_t c = 0; c < buildFilterCols.size(); ++c) {
                        vectorizedFilter_->SetBatchColumnRow(buildFilterCols[c], row, columns[c][it->vecBatchIdx],
                                                             it->rowIdx);
                    }
                }
                const auto mask = vectorizedFilter_->EvaluateBatch(executionContext.get());
                for (size_t row = 0; row < candidates.size(); ++row) {
                    if (!mask[row])
                        continue;
                    auto& state = vectorizedProbeStates_[candidates[row].first];
                    auto it = candidates[row].second;
                    state.matched = true;
                    if (joinType == OMNI_JOIN_TYPE_EXISTENCE) {
                        outputBuilder->AppendExistenceRow<true>(state.probe);
                    } else if (joinType != OMNI_JOIN_TYPE_LEFT_ANTI) {
                        outputBuilder->AppendRow(state.probe, table.GetColumns(state.partition),
                                                 LookupJoinOutputBuilder::EncodeAddress(it->rowIdx, it->vecBatchIdx));
                    }
                    if (preserveBuild)
                        table.PositionVisited(it);
                    if (shortCircuit)
                        std::get<Iterator>(state.next) = Iterator();
                }
                bool allFinished = true;
                for (auto& state : vectorizedProbeStates_) {
                    if (state.finished)
                        continue;
                    if (std::get<Iterator>(state.next).IsOk()) {
                        allFinished = false;
                        continue;
                    }
                    if (!state.matched) {
                        if (joinType == OMNI_JOIN_TYPE_EXISTENCE)
                            outputBuilder->AppendExistenceRow<false>(state.probe);
                        else if (preserveProbe)
                            outputBuilder->AppendRow(state.probe, nullptr, 0);
                    }
                    state.finished = true;
                }
                if (allFinished) {
                    curProbePosition = vectorizedProbeEnd_;
                    vectorizedProbeStates_.clear();
                }
            }
        },
        *hashTables);
}

template <bool hasJoinFilter>
void ALWAYS_INLINE LookupJoinOperator::ProbeJoinPosition(int32_t probePosition)
{
    if constexpr (hasJoinFilter) {
        lastFilterProbePosition_ = probePosition;
        if (sideLocalFilter_) {
            // Probe leaves are evaluated per batch; BuildJoinPosition reads lastFilterProbePosition_.
            return;
        }
        for (size_t j = 0; j < probeFilterColsSize; ++j) {
            uint32_t colIdx = probeFilterCols[j];
            auto probeVec = probeFilterColumns[j];
            if (vectorizedFilter_) {
                vectorizedFilter_->SetColumnRow(colIdx, probeVec, probePosition);
                continue;
            }
            nulls[colIdx] = probeVec->IsNull(probePosition);
            values[colIdx] =
                OperatorUtil::GetValuePtrAndLength(probeVec, probePosition, lengths + colIdx, probeFilterTypeIds[j]);
        }
    }
}

bool ALWAYS_INLINE LookupJoinOperator::BuildJoinPosition(uint32_t partition, uint32_t buildRowIdx,
                                                         uint32_t buildBatchIdx, ExecutionContext* contextPtr)
{
    if (!vectorizedFilter_ && !sideLocalFilter_) {
        for (size_t j = 0; j < buildFilterColsSize; ++j) {
            if ((*buildFilterColPtrs)[j][buildBatchIdx]->GetTypeId() == type::OMNI_STRING_VIEW) {
                EnableVectorizedFilterForPhysicalStringView(lastFilterProbePosition_);
                break;
            }
        }
    }
    if (sideLocalFilter_) {
        // `partition` is not reliable on every probe path (the SIMD paths pass partitionMask);
        // derive the real partition from the build filter column table selected by InitForProbe.
        auto buildPartition = static_cast<uint32_t>(buildFilterColPtrs - tableBuildFilterColPtrs.data());
        sideLocalFilter_->SetProbeRow(lastFilterProbePosition_, contextPtr);
        return sideLocalFilter_->Evaluate(buildPartition, buildBatchIdx, buildRowIdx, buildFilterCols,
                                          *buildFilterColPtrs, contextPtr);
    }
    for (size_t j = 0; j < buildFilterColsSize; ++j) {
        uint32_t colIdx = buildFilterCols[j];
        auto buildVec = (*buildFilterColPtrs)[j][buildBatchIdx];
        if (vectorizedFilter_) {
            vectorizedFilter_->SetColumnRow(colIdx, buildVec, buildRowIdx);
            continue;
        }
        nulls[colIdx] = buildVec->IsNull(buildRowIdx);
        values[colIdx] =
            OperatorUtil::GetValuePtrAndLength(buildVec, buildRowIdx, lengths + colIdx, buildFilterTypeIds[j]);
    }
    if (vectorizedFilter_) {
        return vectorizedFilter_->Evaluate(contextPtr);
    }
    return simpleFilter->Evaluate(values, nulls, lengths, reinterpret_cast<int64_t>(contextPtr));
}

bool LookupJoinOperator::TryEnableSideLocalFilter(int32_t totalColSlots)
{
    sideLocalFilter_ =
        SideLocalJoinFilter::TryCreate(simpleFilter->GetExpression(), originalProbeColsCount, totalColSlots);
    if (sideLocalFilter_ == nullptr) {
        return false;
    }
    // probeFilterColumns may still be unbound here; PrepareCurrentProbe rebinds it for every probe batch.
    sideLocalFilter_->BindProbeColumns(probeFilterCols, probeFilterColumns);
    return true;
}

void LookupJoinOperator::EnableVectorizedFilterForPhysicalStringView(int32_t probePosition)
{
    if (vectorizedFilter_ || sideLocalFilter_) {
        return;
    }
    if (!simpleFilter->GetExpression()->supportVectorized()) {
        OMNI_THROW("EXPRESSION_NOT_SUPPORT", "StringView join residual has no vectorized evaluator");
    }
    const auto buildColsCount = std::visit([](auto&& arg) { return arg.GetBuildDataTypes()->GetSize(); }, *hashTables);
    if (TryEnableSideLocalFilter(originalProbeColsCount + buildColsCount)) {
        return;
    }
    vectorizedFilter_ =
        std::make_unique<VectorizedRowFilter>(simpleFilter->GetExpression(), originalProbeColsCount + buildColsCount);
    if (probePosition >= 0) {
        for (size_t j = 0; j < probeFilterCols.size(); ++j) {
            vectorizedFilter_->SetColumnRow(probeFilterCols[j], probeFilterColumns[j], probePosition);
        }
    }
}

template <typename T>
void CalculateColHashes(BaseVector* vec, int32_t rowCount, int64_t* hashes, std::vector<int8_t>& nulls)
{
    int64_t hash;
    if (vec->GetEncoding() == OMNI_ENCODING_CONST) {
        if (vec->IsNull(0)) {
            for (int32_t i = 0; i < rowCount; ++i) {
                nulls[i] = 1;
            }
        } else {
            auto constValue = static_cast<ConstVector<T>*>(vec)->GetConstValue();
            hash = HashUtil::HashValue(constValue);
            for (int32_t i = 0; i < rowCount; ++i) {
                hashes[i] = HashUtil::CombineHash(hashes[i], hash);
            }
        }
    } else if (vec->GetEncoding() != OMNI_DICTIONARY) {
        for (int32_t i = 0; i < rowCount; ++i) {
            if (vec->IsNull(i)) {
                nulls[i] = 1;
                continue;
            }
            hash = HashUtil::HashValue(static_cast<Vector<T>*>(vec)->GetValue(i));
            hashes[i] = HashUtil::CombineHash(hashes[i], hash);
        }
    } else {
        for (int32_t i = 0; i < rowCount; ++i) {
            if (vec->IsNull(i)) {
                nulls[i] = 1;
                continue;
            }
            hash = HashUtil::HashValue(static_cast<Vector<DictionaryContainer<T>>*>(vec)->GetValue(i));
            hashes[i] = HashUtil::CombineHash(hashes[i], hash);
        }
    }
}

void CalculateColDec64Hashes(BaseVector* vec, int32_t rowCount, int64_t* hashes, std::vector<int8_t>& nulls)
{
    int64_t hash;
    if (vec->GetEncoding() == OMNI_ENCODING_CONST) {
        if (vec->IsNull(0)) {
            for (int32_t i = 0; i < rowCount; ++i) {
                nulls[i] = 1;
            }
        } else {
            auto constValue = static_cast<ConstVector<int64_t>*>(vec)->GetConstValue();
            hash = HashUtil::HashDecimal64Value(constValue);
            for (int32_t i = 0; i < rowCount; ++i) {
                hashes[i] = HashUtil::CombineHash(hashes[i], hash);
            }
        }
    } else if (vec->GetEncoding() != OMNI_DICTIONARY) {
        for (int32_t i = 0; i < rowCount; ++i) {
            if (vec->IsNull(i)) {
                nulls[i] = 1;
                continue;
            }
            hash = HashUtil::HashDecimal64Value(static_cast<Vector<int64_t>*>(vec)->GetValue(i));
            hashes[i] = HashUtil::CombineHash(hashes[i], hash);
        }
    } else {
        for (int32_t i = 0; i < rowCount; ++i) {
            if (vec->IsNull(i)) {
                nulls[i] = 1;
                continue;
            }
            hash = HashUtil::HashDecimal64Value(static_cast<Vector<DictionaryContainer<int64_t>>*>(vec)->GetValue(i));
            hashes[i] = HashUtil::CombineHash(hashes[i], hash);
        }
    }
}

void CalculateColDec128Hashes(BaseVector* vec, int32_t rowCount, int64_t* hashes, std::vector<int8_t>& nulls)
{
    int64_t hash;
    Decimal128 decimal128Value;
    if (vec->GetEncoding() == OMNI_ENCODING_CONST) {
        if (vec->IsNull(0)) {
            for (int32_t i = 0; i < rowCount; ++i) {
                nulls[i] = 1;
            }
        } else {
            decimal128Value = static_cast<ConstVector<Decimal128>*>(vec)->GetConstValue();
            hash = HashUtil::HashValue(static_cast<int64_t>(decimal128Value.LowBits()), decimal128Value.HighBits());
            for (int32_t i = 0; i < rowCount; ++i) {
                hashes[i] = HashUtil::CombineHash(hashes[i], hash);
            }
        }
    } else if (vec->GetEncoding() != OMNI_DICTIONARY) {
        for (int32_t i = 0; i < rowCount; ++i) {
            if (vec->IsNull(i)) {
                nulls[i] = 1;
                continue;
            }
            decimal128Value = static_cast<Vector<Decimal128>*>(vec)->GetValue(i);
            hash = HashUtil::HashValue(static_cast<int64_t>(decimal128Value.LowBits()), decimal128Value.HighBits());
            hashes[i] = HashUtil::CombineHash(hashes[i], hash);
        }
    } else {
        for (int32_t i = 0; i < rowCount; ++i) {
            if (vec->IsNull(i)) {
                nulls[i] = 1;
                continue;
            }
            decimal128Value = static_cast<Vector<DictionaryContainer<Decimal128>>*>(vec)->GetValue(i);
            hash = HashUtil::HashValue(static_cast<int64_t>(decimal128Value.LowBits()), decimal128Value.HighBits());
            hashes[i] = HashUtil::CombineHash(hashes[i], hash);
        }
    }
}

void CalculateColVarcharHashes(BaseVector* vec, int32_t rowCount, int64_t* hashes, std::vector<int8_t>& nulls)
{
    int64_t hash;
    if (vec->GetEncoding() == OMNI_ENCODING_CONST) {
        if (vec->IsNull(0)) {
            for (int32_t i = 0; i < rowCount; ++i) {
                nulls[i] = 1;
            }
        } else {
            auto varcharValue = static_cast<ConstVector<std::string_view>*>(vec)->GetConstValue();
            hash = HashUtil::HashValue(reinterpret_cast<int8_t*>(const_cast<char*>(varcharValue.data())),
                                       static_cast<int32_t>(varcharValue.length()));
            for (int32_t i = 0; i < rowCount; ++i) {
                hashes[i] = HashUtil::CombineHash(hashes[i], hash);
            }
        }
    } else if (vec->GetEncoding() != OMNI_DICTIONARY) {
        for (int32_t i = 0; i < rowCount; ++i) {
            if (vec->IsNull(i)) {
                nulls[i] = 1;
                continue;
            }
            auto varcharValue = static_cast<Vector<LargeStringContainer<std::string_view>>*>(vec)->GetValue(i);
            hash = HashUtil::HashValue(reinterpret_cast<int8_t*>(const_cast<char*>(varcharValue.data())),
                                       static_cast<int32_t>(varcharValue.length()));
            hashes[i] = HashUtil::CombineHash(hashes[i], hash);
        }
    } else {
        for (int32_t i = 0; i < rowCount; ++i) {
            if (vec->IsNull(i)) {
                nulls[i] = 1;
                continue;
            }
            auto varcharValue = static_cast<Vector<DictionaryContainer<std::string_view>>*>(vec)->GetValue(i);
            hash = HashUtil::HashValue(reinterpret_cast<int8_t*>(const_cast<char*>(varcharValue.data())),
                                       static_cast<int32_t>(varcharValue.length()));
            hashes[i] = HashUtil::CombineHash(hashes[i], hash);
        }
    }
}

void CalculateColStringViewHashes(BaseVector* vec, int32_t rowCount, int64_t* hashes, std::vector<int8_t>& nulls)
{
    auto hashValue = [](const StringView& value) {
        return HashUtil::HashValue(reinterpret_cast<int8_t*>(const_cast<char*>(value.data())), value.size());
    };
    if (vec->GetEncoding() == OMNI_ENCODING_CONST) {
        if (vec->IsNull(0)) {
            std::fill(nulls.begin(), nulls.begin() + rowCount, 1);
            return;
        }
        const auto value = static_cast<ConstVector<StringView>*>(vec)->GetConstValue();
        const auto hash = hashValue(value);
        for (int32_t i = 0; i < rowCount; ++i) {
            hashes[i] = HashUtil::CombineHash(hashes[i], hash);
        }
    } else if (vec->GetEncoding() == OMNI_DICTIONARY) {
        auto* values = static_cast<Vector<DictionaryContainer<StringView>>*>(vec);
        for (int32_t i = 0; i < rowCount; ++i) {
            if (vec->IsNull(i)) {
                nulls[i] = 1;
            } else {
                hashes[i] = HashUtil::CombineHash(hashes[i], hashValue(values->GetValue(i)));
            }
        }
    } else {
        auto* values = static_cast<Vector<StringView>*>(vec);
        for (int32_t i = 0; i < rowCount; ++i) {
            if (vec->IsNull(i)) {
                nulls[i] = 1;
            } else {
                hashes[i] = HashUtil::CombineHash(hashes[i], hashValue(values->GetValue(i)));
            }
        }
    }
}

static int64_t HashArrayElementByType(BaseVector* elementVec, type::DataTypeId elementType, int64_t index);

static int64_t HashArrayVectorRow(ArrayVector* arrayVec, int64_t rowIdx)
{
    int64_t offset = arrayVec->GetOffset(rowIdx);
    int64_t size = arrayVec->GetSize(rowIdx);
    auto elementVec = arrayVec->GetElementVector().get();
    auto elementType = elementVec->GetTypeId();

    int64_t hash = HashUtil::HashValue(static_cast<int64_t>(size));
    for (int64_t i = offset; i < offset + size; i++) {
        if (elementVec->HasNull() && elementVec->IsNull(i)) {
            continue;
        }
        hash = HashUtil::CombineHash(hash, HashArrayElementByType(elementVec, elementType, i));
    }
    return hash;
}

static int64_t HashArrayElementByType(BaseVector* elementVec, type::DataTypeId elementType, int64_t index)
{
    switch (elementType) {
        case type::OMNI_INT:
        case type::OMNI_DATE32:
            return HashUtil::HashValue(static_cast<Vector<int32_t>*>(elementVec)->GetValue(index));
        case type::OMNI_LONG:
        case type::OMNI_TIMESTAMP:
        case type::OMNI_DECIMAL64:
            return HashUtil::HashValue(static_cast<Vector<int64_t>*>(elementVec)->GetValue(index));
        case type::OMNI_DOUBLE:
            return HashUtil::HashValue(static_cast<Vector<double>*>(elementVec)->GetValue(index));
        case type::OMNI_SHORT:
            return HashUtil::HashValue(
                static_cast<int32_t>(static_cast<Vector<int16_t>*>(elementVec)->GetValue(index)));
        case type::OMNI_BYTE:
            return HashUtil::HashValue(static_cast<int32_t>(static_cast<Vector<int8_t>*>(elementVec)->GetValue(index)));
        case type::OMNI_FLOAT:
            return HashUtil::HashValue(static_cast<double>(static_cast<Vector<float>*>(elementVec)->GetValue(index)));
        case type::OMNI_BOOLEAN:
            return HashUtil::HashValue(static_cast<Vector<bool>*>(elementVec)->GetValue(index));
        case type::OMNI_VARCHAR:
        case type::OMNI_CHAR:
        case type::OMNI_VARBINARY: {
            auto val = static_cast<Vector<LargeStringContainer<std::string_view>>*>(elementVec)->GetValue(index);
            return HashUtil::HashValue(reinterpret_cast<int8_t*>(const_cast<char*>(val.data())),
                                       static_cast<int32_t>(val.length()));
        }
        case type::OMNI_DECIMAL128: {
            auto val = static_cast<Vector<Decimal128>*>(elementVec)->GetValue(index);
            return HashUtil::HashValue(static_cast<int64_t>(val.LowBits()), val.HighBits());
        }
        case type::OMNI_ARRAY:
            return HashArrayVectorRow(static_cast<ArrayVector*>(elementVec), index);
        default:
            return 0;
    }
}

void CalculateColArrayHashes(BaseVector* vec, int32_t rowCount, int64_t* hashes, std::vector<int8_t>& nulls)
{
    auto* arrayVec = static_cast<ArrayVector*>(vec);
    for (int32_t i = 0; i < rowCount; ++i) {
        if (vec->IsNull(i)) {
            nulls[i] = 1;
            continue;
        }
        int64_t hash = HashArrayVectorRow(arrayVec, i);
        hashes[i] = HashUtil::CombineHash(hashes[i], hash);
    }
}

void ALWAYS_INLINE LookupJoinOperator::PopulateProbeHashes()
{
    int32_t rowCount = curInputBatch->GetRowCount();
    int64_t* hashes = curProbeHashes.data();
    auto probeHashColsCount = probeHashCols.size();

    for (size_t j = 0; j < probeHashColsCount; ++j) {
        BaseVector* hashCol = probeHashColumns[j];
        // Use the physical vector type. The plan's probeHashColTypes is a
        // logical schema and may still say VARCHAR when the batch is StringView.
        switch (hashCol->GetTypeId()) {
            case omniruntime::type::OMNI_INT:
            case omniruntime::type::OMNI_DATE32:
                CalculateColHashes<int32_t>(hashCol, rowCount, hashes, curProbeNulls);
                break;
            case omniruntime::type::OMNI_SHORT:
                CalculateColHashes<int16_t>(hashCol, rowCount, hashes, curProbeNulls);
                break;
            case omniruntime::type::OMNI_TIMESTAMP:
            case omniruntime::type::OMNI_LONG:
                CalculateColHashes<int64_t>(hashCol, rowCount, hashes, curProbeNulls);
                break;
            case omniruntime::type::OMNI_DOUBLE:
                CalculateColHashes<double>(hashCol, rowCount, hashes, curProbeNulls);
                break;
            case omniruntime::type::OMNI_FLOAT:
                CalculateColHashes<float>(hashCol, rowCount, hashes, curProbeNulls);
                break;
            case omniruntime::type::OMNI_BOOLEAN:
                CalculateColHashes<bool>(hashCol, rowCount, hashes, curProbeNulls);
                break;
            case omniruntime::type::OMNI_DECIMAL64:
                CalculateColDec64Hashes(hashCol, rowCount, hashes, curProbeNulls);
                break;
            case omniruntime::type::OMNI_DECIMAL128:
                CalculateColDec128Hashes(hashCol, rowCount, hashes, curProbeNulls);
                break;
            case omniruntime::type::OMNI_VARBINARY:
            case omniruntime::type::OMNI_VARCHAR:
            case omniruntime::type::OMNI_CHAR:
                CalculateColVarcharHashes(hashCol, rowCount, hashes, curProbeNulls);
                break;
            case omniruntime::type::OMNI_STRING_VIEW:
                CalculateColStringViewHashes(hashCol, rowCount, hashes, curProbeNulls);
                break;
            case omniruntime::type::OMNI_ARRAY:
                CalculateColArrayHashes(hashCol, rowCount, hashes, curProbeNulls);
                break;
            default:
                break;
        }
    }
}

void ALWAYS_INLINE LookupJoinOperator::PopulateProbeNulls()
{
    int32_t rowCount = curInputBatch->GetRowCount();
    auto probeHashColsCount = probeHashCols.size();
    for (size_t j = 0; j < probeHashColsCount; ++j) {
        auto probeHashColumn = probeHashColumns[j];
        if (probeHashColumn->HasNull()) {
            for (int32_t i = 0; i < rowCount; ++i) {
                curProbeNulls[i] |= probeHashColumn->IsNull(i);
            }
        }
    }
}

LookupJoinOutputBuilder::LookupJoinOutputBuilder(std::vector<int32_t>& probeOutputCols, const int32_t* probeOutputTypes,
                                                 std::vector<int32_t>& buildOutputCols,
                                                 const type::DataTypes& buildOutputTypes, int32_t outputRowSize)
    : probeOutputCols(probeOutputCols),
      probeOutputTypes(probeOutputTypes),
      buildOutputCols(buildOutputCols),
      buildOutputTypes(buildOutputTypes)
{
    // if the probe and build do not have output columns, the row size is set to DEFAULT_ROW_SIZE
    this->maxRowCount = OperatorUtil::GetMaxRowCount((outputRowSize != 0) ? outputRowSize : DEFAULT_ROW_SIZE);
    if (!probeOutputCols.empty() || !buildOutputCols.empty()) {
        // maxRowCount is a byte-derived cap (131072 rows for an 8-byte row): reserving it up
        // front costs ~3MB per join operator even when probe batches match a few rows.
        probeBuildIndex.reserve(std::min<int32_t>(maxRowCount, kInitialProbeBuildIndexRows));
    }
}

LookupJoinOutputBuilder::LookupJoinOutputBuilder(std::vector<int32_t>& probeOutputCols, const int32_t* probeOutputTypes,
                                                 std::vector<int32_t>& buildOutputCols,
                                                 const type::DataTypes& buildOutputTypes, int32_t outputRowSize,
                                                 std::vector<int32_t>& outputList)
    : probeOutputCols(probeOutputCols),
      probeOutputTypes(probeOutputTypes),
      buildOutputCols(buildOutputCols),
      buildOutputTypes(buildOutputTypes),
      outputList(outputList)
{
    // if the probe and build do not have output columns, the row size is set to DEFAULT_ROW_SIZE
    this->maxRowCount = OperatorUtil::GetMaxRowCount((outputRowSize != 0) ? outputRowSize : DEFAULT_ROW_SIZE);
    if (!probeOutputCols.empty() || !buildOutputCols.empty()) {
        // maxRowCount is a byte-derived cap (131072 rows for an 8-byte row): reserving it up
        // front costs ~3MB per join operator even when probe batches match a few rows.
        probeBuildIndex.reserve(std::min<int32_t>(maxRowCount, kInitialProbeBuildIndexRows));
    }
}

void NO_INLINE LookupJoinOutputBuilder::AppendRow(int32_t probePosition, BaseVector*** array, uint64_t address)
{
    probeRowCount++;
    auto rowIdx = LookupJoinOutputBuilder::DecodeRowId(address);
    auto vecBatchIdx = LookupJoinOutputBuilder::DecodeVectorBatchId(address);
    if (!probeOutputCols.empty() || !buildOutputCols.empty()) {
        probeBuildIndex.emplace_back(probePosition, array, vecBatchIdx, rowIdx);
    }
}

template <typename T, bool isShuffleExchangeBuildPlan>
static ALWAYS_INLINE T GetBuildValue(BaseVector* vec, int32_t rowIdx)
{
    if (vec->GetEncoding() == OMNI_ENCODING_CONST) {
        return static_cast<ConstVector<T>*>(vec)->GetConstValue();
    } else if (vec->GetEncoding() == OMNI_DICTIONARY) {
        return static_cast<Vector<DictionaryContainer<T>>*>(vec)->GetValue(rowIdx);
    } else {
        return static_cast<Vector<T>*>(vec)->GetValue(rowIdx);
    }
}

template <typename T, bool isInnerJoin, bool isShuffleExchangeBuildPlan>
static NO_INLINE BaseVector*
ConstructBuildColumn(const std::tuple<int32_t, BaseVector***, uint32_t, uint32_t>* buildTemp, uint32_t outputCol,
                     int32_t numRows, mem::OmniTaskMemoryPool* pool, int8_t parallelism)
{
    auto ret = std::make_unique<Vector<T>>(numRows, pool);
    T value;
    uint32_t preVecBatchIdx = 0;
    T rowIdxes[parallelism];
    T getResult[parallelism];
    int8_t parallelNum = 0;
    const ScalableTag<T> d;
    BaseVector* preVector = nullptr;
    for (int32_t i = 0; i < numRows; ++i) {
        BaseVector*** array = std::get<1>(buildTemp[i]);
        auto vecBatchIdx = std::get<2>(buildTemp[i]);
        auto rowIdx = std::get<3>(buildTemp[i]);
        bool nullFlag;
        if constexpr (!isInnerJoin) {
            nullFlag = array == nullptr || array[outputCol][vecBatchIdx]->IsNull(rowIdx);
        } else {
            nullFlag = array[outputCol][vecBatchIdx]->IsNull(rowIdx);
        }
        if (nullFlag) {
            ret->SetNull(i);
            for (int32_t j = 0; j < parallelNum; ++j) {
                auto currRow = i + j - parallelNum;
                if (!(ret->IsNull(currRow))) {
                    value = GetBuildValue<T, isShuffleExchangeBuildPlan>(preVector, rowIdxes[j]);
                    ret->SetValue(currRow, value);
                }
            }
            parallelNum = 0;
            preVecBatchIdx = vecBatchIdx;
            preVector = array == nullptr ? nullptr : array[outputCol][vecBatchIdx];
            continue;
        }

        BaseVector* buildVector = array[outputCol][vecBatchIdx];
        if (vecBatchIdx == preVecBatchIdx && buildVector == preVector) {
            rowIdxes[parallelNum] = rowIdx;
            parallelNum++;
            if (parallelNum == parallelism) {
                if (buildVector->GetEncoding() == OMNI_ENCODING_CONST) {
                    value = static_cast<ConstVector<T>*>(buildVector)->GetConstValue();
                    for (int j = 0; j < parallelNum; ++j) {
                        getResult[j] = value;
                    }
                    ret->SetValues(i - parallelNum + 1, static_cast<void*>(getResult), parallelNum);
                    parallelNum = 0;
                    preVecBatchIdx = vecBatchIdx;
                    preVector = buildVector;
                    continue;
                }
                T* buildVecSrc;
                if (buildVector->GetEncoding() == OMNI_DICTIONARY) {
                    auto dictionaryVector = static_cast<Vector<DictionaryContainer<T>>*>(buildVector);
                    buildVecSrc = unsafe::UnsafeDictionaryVector::GetDictionary(dictionaryVector);
                    int* ids = unsafe::UnsafeDictionaryVector::GetIds(dictionaryVector);
                    for (int j = 0; j < parallelNum; ++j) {
                        rowIdxes[j] = ids[rowIdxes[j]];
                    }
                } else {
                    buildVecSrc = unsafe::UnsafeVector::GetRawValues(static_cast<Vector<T>*>(buildVector));
                }
                auto result = GatherIndex(d, buildVecSrc, LoadU(d, rowIdxes));
                Store(result, d, getResult);
                ret->SetValues(i - parallelNum + 1, static_cast<void*>(getResult), parallelNum);
                parallelNum = 0;
            }
        } else {
            // Processing the data of the remaining rowIdxes of the previous vecBatch during cross-vecBatch.
            for (int32_t j = 0; j < parallelNum; ++j) {
                auto currRow = i + j - parallelNum;
                if (!(ret->IsNull(currRow))) {
                    value = GetBuildValue<T, isShuffleExchangeBuildPlan>(preVector, rowIdxes[j]);
                    ret->SetValue(currRow, value);
                }
            }
            parallelNum = 0;
            rowIdxes[parallelNum] = rowIdx;
            parallelNum++;
        }
        preVecBatchIdx = vecBatchIdx;
        preVector = buildVector;
    }

    // When the last row is traversed and the number of data is less than one instruction, the value is
    // assigned cyclically.
    if (parallelNum != 0) {
        for (int32_t j = 0; j < parallelNum; ++j) {
            auto currRow = numRows - parallelNum + j;
            if (!(ret->IsNull(currRow))) {
                value = GetBuildValue<T, isShuffleExchangeBuildPlan>(preVector, rowIdxes[j]);
                ret->SetValue(currRow, value);
            }
        }
        parallelNum = 0;
    }
    return ret.release();
}

template <typename T, bool isInnerJoin, bool isShuffleExchangeBuildPlan>
static NO_INLINE BaseVector*
ConstructBuildColumn(const std::tuple<int32_t, BaseVector***, uint32_t, uint32_t>* buildTemp, uint32_t outputCol,
                     int32_t numRows, mem::OmniTaskMemoryPool* pool)
{
    auto ret = new Vector<T>(numRows, pool);
    T value;
    for (int32_t i = 0; i < numRows; ++i) {
        BaseVector*** array = std::get<1>(buildTemp[i]);
        if constexpr (!isInnerJoin) {
            if (array == nullptr) {
                ret->SetNull(i);
                continue;
            }
        }
        auto vecBatchIndex = std::get<2>(buildTemp[i]);
        auto buildRowIdx = std::get<3>(buildTemp[i]);
        BaseVector* buildVector = array[outputCol][vecBatchIndex];
        if (buildVector->IsNull(buildRowIdx)) {
            ret->SetNull(i);
            continue;
        }
        value = GetBuildValue<T, isShuffleExchangeBuildPlan>(buildVector, buildRowIdx);
        ret->SetValue(i, value);
    }
    return ret;
}

// Build-side string columns of one output batch. The strings are resolved first and the
// output buffer is sized to their total: a probe batch that matches one or two rows gets a
// few bytes instead of the 32 KB default, and the buffer never has to grow while it is
// filled. The vector is charged to the task pool like the rest of the join output.
template <bool isInnerJoin, bool isShuffleExchangeBuildPlan>
static NO_INLINE BaseVector*
ConstructBuildVarcharColumn(const std::tuple<int32_t, BaseVector***, uint32_t, uint32_t>* buildTemp, uint32_t outputCol,
                            int32_t numRows, mem::OmniTaskMemoryPool* pool)
{
    using VarcharVector = Vector<LargeStringContainer<std::string_view>>;
    using DictionaryVector = Vector<DictionaryContainer<std::string_view>>;
    static thread_local std::vector<std::string_view> values;
    static thread_local std::vector<uint8_t> nulls;
    values.resize(static_cast<size_t>(numRows));
    nulls.assign(static_cast<size_t>(numRows), 0);
    int64_t totalBytes = 0;
    for (int32_t i = 0; i < numRows; ++i) {
        BaseVector*** array = std::get<1>(buildTemp[i]);
        if constexpr (!isInnerJoin) {
            if (array == nullptr) {
                nulls[i] = 1;
                continue;
            }
        }
        auto vecBatchIndex = std::get<2>(buildTemp[i]);
        auto buildRowIdx = std::get<3>(buildTemp[i]);
        auto buildVector = array[outputCol][vecBatchIndex];
        if (buildVector->IsNull(buildRowIdx)) {
            nulls[i] = 1;
            continue;
        }
        std::string_view value;
        switch (buildVector->GetTypeId()) {
            case OMNI_VARBINARY:
            case OMNI_VARCHAR:
            case OMNI_CHAR:
                // A shuffle build plan may now retain Dictionary<StringView>/VARCHAR from
                // the ORC reader.  `isShuffleExchangeBuildPlan` describes the relation
                // lifecycle, not the vector encoding; selecting the flat container merely
                // because it is true dereferences Vector::values (null for a dictionary).
                if (buildVector->GetEncoding() == OMNI_ENCODING_CONST) {
                    value = static_cast<ConstVector<std::string_view>*>(buildVector)->GetConstValue();
                } else if (buildVector->GetEncoding() == OMNI_DICTIONARY) {
                    value = static_cast<DictionaryVector*>(buildVector)->GetValue(buildRowIdx);
                } else {
                    value = static_cast<VarcharVector*>(buildVector)->GetValue(buildRowIdx);
                }
                break;
            case OMNI_STRING_VIEW: {
                StringView stringView;
                if (buildVector->GetEncoding() == OMNI_ENCODING_CONST) {
                    stringView = static_cast<ConstVector<StringView>*>(buildVector)->GetConstValue();
                } else if (buildVector->GetEncoding() == OMNI_DICTIONARY) {
                    stringView =
                        static_cast<Vector<DictionaryContainer<StringView>>*>(buildVector)->GetValue(buildRowIdx);
                } else {
                    stringView = static_cast<Vector<StringView>*>(buildVector)->GetValue(buildRowIdx);
                }
                value = stringView;
                break;
            }
            default: {
                std::stringstream message;
                message << "Unsupported build string source type in LookupJoinOutputBuilder"
                        << ", outputCol=" << outputCol << ", row=" << i << ", buildRowIdx=" << buildRowIdx
                        << ", sourceType=" << buildVector->GetTypeId() << ", targetType=VARCHAR";
                throw OmniException("UNSUPPORTED_ERROR", message.str());
            }
        }
        values[i] = value;
        totalBytes += static_cast<int64_t>(value.size());
    }
    const int capacityInBytes =
        static_cast<int>(std::min<int64_t>(std::max<int64_t>(totalBytes, 1), std::numeric_limits<int32_t>::max()));
    auto* ret = new VarcharVector(numRows, pool, capacityInBytes);
    for (int32_t i = 0; i < numRows; ++i) {
        if (nulls[i] != 0) {
            ret->SetNull(i);
        } else {
            ret->SetValue(i, values[i]);
        }
    }
    return ret;
}

template <bool isInnerJoin, bool isShuffleExchangeBuildPlan>
static NO_INLINE BaseVector*
ConstructBuildStringViewColumn(const std::tuple<int32_t, BaseVector***, uint32_t, uint32_t>* buildTemp,
                               uint32_t outputCol, int32_t numRows, mem::OmniTaskMemoryPool* pool)
{
    using VarcharVector = Vector<LargeStringContainer<std::string_view>>;
    using DictionaryVector = Vector<DictionaryContainer<std::string_view>>;
    auto* ret = new Vector<StringView>(numRows, pool);
    // Two passes instead of per-row SetValue: pass 1 stores each descriptor still pointing at the
    // build-side payload (SetNoCopy) and sums the non-inline bytes; pass 2 reserves that total
    // once and copies the payloads in. Per-row SetValue grows the 32KB arena by doubling, and
    // every growth re-copies the bytes already written and rebases every descriptor.
    uint64_t nonInlineBytes = 0;
    for (int32_t i = 0; i < numRows; ++i) {
        BaseVector*** array = std::get<1>(buildTemp[i]);
        if constexpr (!isInnerJoin) {
            if (array == nullptr) {
                ret->SetNull(i);
                continue;
            }
        }
        auto vecBatchIndex = std::get<2>(buildTemp[i]);
        auto buildRowIdx = std::get<3>(buildTemp[i]);
        auto buildVector = array[outputCol][vecBatchIndex];
        if (buildVector->IsNull(buildRowIdx)) {
            ret->SetNull(i);
            continue;
        }

        switch (buildVector->GetTypeId()) {
            case OMNI_STRING_VIEW: {
                StringView value;
                if (buildVector->GetEncoding() == OMNI_ENCODING_CONST) {
                    value = static_cast<ConstVector<StringView>*>(buildVector)->GetConstValue();
                } else if (buildVector->GetEncoding() == OMNI_DICTIONARY) {
                    value = static_cast<Vector<DictionaryContainer<StringView>>*>(buildVector)->GetValue(buildRowIdx);
                } else {
                    value = static_cast<Vector<StringView>*>(buildVector)->GetValue(buildRowIdx);
                }
                if (!value.isInline()) {
                    nonInlineBytes += value.size();
                }
                ret->SetNoCopy(i, value);
                break;
            }
            case OMNI_VARBINARY:
            case OMNI_VARCHAR:
            case OMNI_CHAR: {
                std::string_view value;
                if (buildVector->GetEncoding() == OMNI_ENCODING_CONST) {
                    value = static_cast<ConstVector<std::string_view>*>(buildVector)->GetConstValue();
                } else if (buildVector->GetEncoding() == OMNI_DICTIONARY) {
                    value = static_cast<DictionaryVector*>(buildVector)->GetValue(buildRowIdx);
                } else {
                    value = static_cast<VarcharVector*>(buildVector)->GetValue(buildRowIdx);
                }
                StringView view(value);
                if (!view.isInline()) {
                    nonInlineBytes += view.size();
                }
                ret->SetNoCopy(i, view);
                break;
            }
            default: {
                std::stringstream message;
                message << "Unsupported build string source type in LookupJoinOutputBuilder"
                        << ", outputCol=" << outputCol << ", row=" << i << ", buildRowIdx=" << buildRowIdx
                        << ", sourceType=" << buildVector->GetTypeId() << ", targetType=STRING_VIEW";
                throw OmniException("UNSUPPORTED_ERROR", message.str());
            }
        }
    }
    if (nonInlineBytes == 0) {
        return ret;
    }
    char* dest = ret->AllocateStringBytes(nonInlineBytes);
    for (int32_t i = 0; i < numRows; ++i) {
        if (ret->IsNull(i)) {
            continue;
        }
        StringView value = ret->GetValue(i);
        if (value.isInline()) {
            continue;
        }
        const auto len = value.size();
        std::memcpy(dest, value.data(), len);
        ret->SetNoCopy(i, StringView(dest, static_cast<int32_t>(len)));
        dest += len;
    }
    return ret;
}

template <bool isInnerJoin>
static NO_INLINE BaseVector*
ConstructBuildArrayColumn(const std::tuple<int32_t, BaseVector***, uint32_t, uint32_t>* buildTemp, uint32_t outputCol,
                          int32_t numRows, std::shared_ptr<DataType> elementType, mem::OmniTaskMemoryPool* pool)
{
    auto ret = std::make_unique<ArrayVector>(numRows, pool);
    DataTypeId typeId = elementType->GetId();
    std::unique_ptr<BaseVector> elementVector(VectorHelper::CreateFlatVector(pool, static_cast<int32_t>(typeId), 0));
    for (int32_t i = 0; i < numRows; i++) {
        BaseVector*** array = std::get<1>(buildTemp[i]);
        if constexpr (!isInnerJoin) {
            if (array == nullptr) {
                ret->SetNull(i);
                continue;
            }
        }
        auto vecBatchIndex = std::get<2>(buildTemp[i]);
        auto buildRowIdx = std::get<3>(buildTemp[i]);
        auto buildVector = array[outputCol][vecBatchIndex];
        if (buildVector->IsNull(buildRowIdx)) {
            ret->SetNull(i);
            continue;
        }

        std::unique_ptr<BaseVector> subVector(buildVector->Slice(buildRowIdx, 1, false));
        auto* subArrayVector = dynamic_cast<ArrayVector*>(subVector.get());
        auto subElementVector = subArrayVector->GetElementVector();
        int64_t subElementVectorLength = subArrayVector->GetSize(0);
        int elementVectorSize = elementVector->GetSize();
        elementVector->Expand(elementVectorSize + subElementVectorLength);
        VectorHelper::AppendVector(elementVector.get(), elementVectorSize, subElementVector.get(),
                                   subElementVectorLength);

        ret->SetSize(i, subElementVectorLength);
    }
    ret->SetElementVectorFromRaw(elementVector.release());
    return ret.release();
}

template <bool isInnerJoin>
static NO_INLINE BaseVector*
ConstructBuildStructColumn(const std::tuple<int32_t, BaseVector***, uint32_t, uint32_t>* buildTemp, uint32_t outputCol,
                           int32_t numRows, RowType* structType, mem::OmniTaskMemoryPool* pool)
{
    auto ret = std::make_unique<RowVector>(numRows, pool);

    const auto& childrenTypes = structType->Children();
    size_t childrenSize = structType->Size();

    for (size_t childIdx = 0; childIdx < childrenSize; ++childIdx) {
        auto childType = childrenTypes[childIdx].get();
        // create an empty vector for each child type
        BaseVector* childVector = VectorHelper::CreateComplexVector(pool, childType, numRows);
        ret->AddChild(childVector);
    }

    for (int32_t i = 0; i < numRows; i++) {
        BaseVector*** array = std::get<1>(buildTemp[i]);
        if constexpr (!isInnerJoin) {
            if (array == nullptr) {
                ret->SetNull(i);
                for (size_t childIdx = 0; childIdx < childrenSize; ++childIdx) {
                    ret->ChildAt(childIdx)->SetNull(i);
                }
                continue;
            }
        }
        auto vecBatchIndex = std::get<2>(buildTemp[i]);
        auto buildRowIdx = std::get<3>(buildTemp[i]);
        auto buildVector = array[outputCol][vecBatchIndex];
        if (buildVector->IsNull(buildRowIdx)) {
            ret->SetNull(i);
            for (size_t childIdx = 0; childIdx < childrenSize; ++childIdx) {
                ret->ChildAt(childIdx)->SetNull(i);
            }
            continue;
        }
        std::unique_ptr<BaseVector> srcVector(buildVector->Slice(buildRowIdx, 1, false));
        auto* srcStructVector = dynamic_cast<RowVector*>(srcVector.get());
        for (size_t childIdx = 0; childIdx < childrenSize; ++childIdx) {
            // extract the childVector at index 'childIdx' from the 'srcStructVector' of the current row
            // append it to the 'childVector' at index 'childIdx' of 'ret'
            BaseVector* srcChildVector = srcStructVector->ChildAt(childIdx).get();
            if (srcChildVector == nullptr) {
                ret->ChildAt(childIdx)->SetNull(i);
            } else {
                BaseVector* destChildVector = ret->ChildAt(childIdx).get();
                VectorHelper::AppendVector(destChildVector, i, srcChildVector, srcChildVector->GetSize());
            }
        }
    }
    return ret.release();
}

template <bool isInnerJoin>
static NO_INLINE BaseVector* ConstructBuildMapColumn(
    const std::tuple<int32_t, BaseVector***, uint32_t, uint32_t>* buildTemp, uint32_t outputCol, int32_t numRows,
    std::shared_ptr<DataType> keyType, std::shared_ptr<DataType> valueType, mem::OmniTaskMemoryPool* pool)
{
    auto ret = std::make_unique<MapVector>(numRows, pool);
    int32_t offset = 0;
    DataTypeId keyTypeId = keyType->GetId();
    DataTypeId valueTypeId = valueType->GetId();
    ret->AddKeys(VectorHelper::CreateFlatVector(pool, static_cast<int32_t>(keyTypeId), 1));
    ret->AddValues(VectorHelper::CreateFlatVector(pool, static_cast<int32_t>(valueTypeId), 1));
    for (int32_t i = 0; i < numRows; ++i) {
        auto [_, array, vecBatchIndex, buildRowIdx] = buildTemp[i];
        if constexpr (!isInnerJoin) {
            if (array == nullptr) {
                ret->SetNull(i);
                continue;
            }
        }
        BaseVector* buildVector = array[outputCol][vecBatchIndex];
        if (buildVector->IsNull(buildRowIdx)) {
            ret->SetNull(i);
            continue;
        }
        std::unique_ptr<BaseVector> subVector(buildVector->Slice(buildRowIdx, 1, true));
        auto* mapSubVector = dynamic_cast<MapVector*>(subVector.get());
        int64_t keyLength = mapSubVector->GetSize(0);
        ret->Append(mapSubVector, offset);
        offset += keyLength;
        ret->SetOffset(i + 1, offset);
    }
    return ret.release();
}

void NO_INLINE LookupJoinOutputBuilder::ConstructProbeColumns(VectorBatch* vectorBatch, BaseVector** probeOutputColumns,
                                                              int32_t rowCount)
{
    bool isSequentialProbeIndices = true;
    if (rowCount > 1) { // <= 1 must be sequential
        auto tmpProbeIndex = probeBuildIndex.data() + probeRowOffset;
        for (int32_t i = 1; i < rowCount; ++i) {
            if (std::get<0>(tmpProbeIndex[i]) != std::get<0>(tmpProbeIndex[i - 1]) + 1) {
                isSequentialProbeIndices = false;
                break;
            }
        }
    }

    if (!isSequentialProbeIndices || rowCount == 0) {
        // probeIndices are discrete
        ConstructProbeColumnsFromPositions(vectorBatch, probeOutputColumns, rowCount);
    } else if (rowCount == probeOutputColumns[0]->GetSize()) {
        // probeIndices are a simple covering of the vector
        ConstructProbeColumnsFromReuse(vectorBatch, probeOutputColumns, rowCount);
    } else {
        // probeIndices are sequential without holes
        ConstructProbeColumnsFromSlice(vectorBatch, probeOutputColumns, rowCount);
    }
}

template <bool isInnerJoin, bool isShuffleExchangeBuildPlan>
void NO_INLINE LookupJoinOutputBuilder::ConstructBuildColumns(VectorBatch* vectorBatch, int32_t rowCount)
{
    // The bridge constructors of these output vectors otherwise bypass the
    // operator allocator entirely. Preserve that path for unconfigured tasks.
    auto* payloadPool = mem::UbBorrowAllowed(pool_) ? pool_ : nullptr;
    // preprocess the pointer to build table vectors -- doing a few levels of
    // pointer chasing first
    const std::tuple<int32_t, BaseVector***, uint32_t, uint32_t>* buildTemp = probeBuildIndex.data() + probeRowOffset;
    for (size_t j = 0; j < buildOutputCols.size(); j++) {
        uint32_t outputCol = buildOutputCols[j];
        BaseVector* buildColumn = nullptr;
        // Preserve the vector's physical string representation across chained
        // joins. Spark's logical output schema can still say VARCHAR after an
        // exchange, while the retained native build batch is type-26. Selecting
        // ConstructBuildVarcharColumn from that stale logical id silently
        // downgrades the output and makes the next native join reinterpret it.
        auto outputType = static_cast<DataTypeId>(buildOutputTypes.GetIds()[j]);
        for (int32_t row = 0; row < rowCount; ++row) {
            BaseVector*** array = std::get<1>(buildTemp[row]);
            if (array != nullptr) {
                outputType = static_cast<DataTypeId>(array[outputCol][std::get<2>(buildTemp[row])]->GetTypeId());
                break;
            }
        }
        switch (outputType) {
            case OMNI_LONG:
            case OMNI_TIMESTAMP:
            case OMNI_DECIMAL64:
                buildColumn = ConstructBuildColumn<int64_t, isInnerJoin, isShuffleExchangeBuildPlan>(
                    buildTemp, outputCol, rowCount, payloadPool, OMNI_LANES(int64_t));
                break;
            case OMNI_INT:
            case OMNI_DATE32:
                buildColumn = ConstructBuildColumn<int32_t, isInnerJoin, isShuffleExchangeBuildPlan>(
                    buildTemp, outputCol, rowCount, payloadPool, OMNI_LANES(int32_t));
                break;
            case OMNI_VARBINARY:
            case OMNI_VARCHAR:
            case OMNI_CHAR:
                buildColumn = ConstructBuildVarcharColumn<isInnerJoin, isShuffleExchangeBuildPlan>(buildTemp, outputCol,
                                                                                                   rowCount, pool_);
                break;
            case OMNI_DECIMAL128:
                buildColumn = ConstructBuildColumn<Decimal128, isInnerJoin, isShuffleExchangeBuildPlan>(
                    buildTemp, outputCol, rowCount, payloadPool);
                break;
            case OMNI_STRING_VIEW:
                // Read the build vector by its actual physical string type. During
                // SV rollout, planner output type and retained build-vector type can
                // temporarily disagree at a BHJ boundary; blindly reinterpreting
                // VARCHAR as STRING_VIEW (or the reverse) corrupts memory.
                buildColumn = ConstructBuildStringViewColumn<isInnerJoin, isShuffleExchangeBuildPlan>(
                    buildTemp, outputCol, rowCount, pool_);
                break;
            case OMNI_SHORT:
                buildColumn = ConstructBuildColumn<int16_t, isInnerJoin, isShuffleExchangeBuildPlan>(
                    buildTemp, outputCol, rowCount, payloadPool);
                break;
            case OMNI_DOUBLE:
                buildColumn = ConstructBuildColumn<double, isInnerJoin, isShuffleExchangeBuildPlan>(
                    buildTemp, outputCol, rowCount, payloadPool);
                break;
            case OMNI_FLOAT:
                buildColumn = ConstructBuildColumn<float, isInnerJoin, isShuffleExchangeBuildPlan>(
                    buildTemp, outputCol, rowCount, payloadPool);
                break;
            case OMNI_BOOLEAN:
                buildColumn = ConstructBuildColumn<bool, isInnerJoin, isShuffleExchangeBuildPlan>(
                    buildTemp, outputCol, rowCount, payloadPool);
                break;
            case OMNI_BYTE:
                buildColumn = ConstructBuildColumn<int8_t, isInnerJoin, isShuffleExchangeBuildPlan>(
                    buildTemp, outputCol, rowCount, payloadPool);
                break;
            case OMNI_ARRAY: {
                DataTypePtr dataType = buildOutputTypes.GetType(j);
                auto arrayType = dynamic_cast<ArrayType*>(dataType.get());
                std::shared_ptr<DataType> elementType = arrayType->ElementType();
                buildColumn =
                    ConstructBuildArrayColumn<isInnerJoin>(buildTemp, outputCol, rowCount, elementType, payloadPool);
                break;
            }
            case OMNI_ROW: {
                DataTypePtr dataType = buildOutputTypes.GetType(j);
                auto structType = dynamic_cast<RowType*>(dataType.get());
                buildColumn =
                    ConstructBuildStructColumn<isInnerJoin>(buildTemp, outputCol, rowCount, structType, payloadPool);
                break;
            }
            case OMNI_MAP: {
                DataTypePtr mdataType = buildOutputTypes.GetType(j);
                auto mapType = dynamic_cast<MapType*>(mdataType.get());
                std::shared_ptr<DataType> keyType = mapType->Key();
                std::shared_ptr<DataType> valueType = mapType->Value();
                buildColumn = ConstructBuildMapColumn<isInnerJoin>(buildTemp, outputCol, rowCount, keyType, valueType,
                                                                   payloadPool);
                break;
            }
            default:
                break;
        }
        vectorBatch->Append(buildColumn);
    }
}

void LookupJoinOutputBuilder::BuildPassthroughProbeOutput(VectorBatch* probeInput, VectorBatch** outputVecBatch,
                                                          BuildSide buildSide)
{
    const int32_t rowCount = probeInput->GetRowCount();
    auto output = std::make_unique<VectorBatch>(rowCount);
    auto* outputPtr = output.get();
    for (size_t j = 0; j < probeOutputCols.size(); ++j) {
        auto* column = probeInput->Get(probeOutputCols[j]);
        outputPtr->Append(VectorHelper::SliceVector(column, 0, rowCount));
    }
    if (buildSide == OMNI_BUILD_LEFT && !buildOutputCols.empty()) {
        BaseVector** pVector = output->GetVectors();
        std::rotate(pVector, pVector + probeOutputCols.size(), pVector + output->GetVectorCount());
    }
    std::vector<int32_t> tmpVec(outputList);
    if (!tmpVec.empty()) {
        BaseVector** pVector = output->GetVectors();
        for (int i = 0; i < static_cast<int>(tmpVec.size()); i++) {
            if (tmpVec[i] != i) {
                auto temp = pVector[i];
                int src = tmpVec[i];
                int dst = i;
                do {
                    pVector[dst] = pVector[src];
                    tmpVec[dst] = dst;
                    dst = src;
                    src = tmpVec[dst];
                } while (src != i);
                pVector[dst] = temp;
                tmpVec[dst] = dst;
            }
        }
    }
    *outputVecBatch = output.release();
}

void LookupJoinOutputBuilder::BuildOutput(BaseVector** probeOutputColumns, JoinType joinType,
                                          bool isShuffleExchangeBuildPlan, VectorBatch** outputVecBatch,
                                          BuildSide buildSide)
{
    auto rowCount = std::min(probeRowCount, maxRowCount);
    auto output = std::make_unique<VectorBatch>(rowCount);
    auto outputPtr = output.get();

    if (joinType == OMNI_JOIN_TYPE_EXISTENCE) {
        if (!probeOutputCols.empty()) {
            // only probe side will produce dic vector
            ConstructProbeColumns(outputPtr, probeOutputColumns, rowCount);
        }
        ConstructExistenceColumn(outputPtr);
    } else {
        if (!probeOutputCols.empty()) {
            // only probe side will produce dic vector
            ConstructProbeColumns(outputPtr, probeOutputColumns, rowCount);
        }
        if (!buildOutputCols.empty()) {
            bool isInnerJoin = joinType == OMNI_JOIN_TYPE_INNER;
            if (isInnerJoin && isShuffleExchangeBuildPlan) {
                ConstructBuildColumns<true, true>(outputPtr, rowCount);
            } else if (isInnerJoin) {
                ConstructBuildColumns<true, false>(outputPtr, rowCount);
            } else if (isShuffleExchangeBuildPlan) {
                ConstructBuildColumns<false, true>(outputPtr, rowCount);
            } else {
                ConstructBuildColumns<false, false>(outputPtr, rowCount);
            }
        }
    }
    ApplyOutputColumnOrder(output.get(), buildSide);
    probeRowOffset += rowCount;
    probeRowCount -= rowCount;
    *outputVecBatch = output.release();
}

void LookupJoinOutputBuilder::ApplyOutputColumnOrder(VectorBatch* output, BuildSide buildSide)
{
    if (output == nullptr) {
        return;
    }
    if (buildSide == OMNI_BUILD_LEFT) {
        BaseVector** pVector = output->GetVectors();
        std::rotate(pVector, pVector + probeOutputCols.size(), pVector + output->GetVectorCount());
    }
    std::vector<int32_t> tmpVec(outputList);
    if (tmpVec.empty()) {
        return;
    }
    BaseVector** pVector = output->GetVectors();
    for (size_t i = 0; i < tmpVec.size(); ++i) {
        if (tmpVec[i] != static_cast<int32_t>(i)) {
            auto* temp = pVector[i];
            int32_t src = tmpVec[i];
            int32_t dst = static_cast<int32_t>(i);
            do {
                pVector[dst] = pVector[src];
                tmpVec[dst] = dst;
                dst = src;
                src = tmpVec[dst];
            } while (src != static_cast<int32_t>(i));
            pVector[dst] = temp;
            tmpVec[dst] = dst;
        }
    }
}

void NO_INLINE LookupJoinOutputBuilder::ConstructExistenceColumn(VectorBatch* vectorBatch)
{
    auto numRows = vectorBatch->GetRowCount();

    // Safety check: ensure the slice range is within bounds
    if (probeRowOffset + numRows > existJoinBuildIndex.size()) {
        throw OmniException("OPERATOR_RUNTIME_ERROR",
                            "ExistenceJoin: probeRowOffset (" + std::to_string(probeRowOffset) + ") + numRows (" +
                                std::to_string(numRows) + ") exceeds existJoinBuildIndex size (" +
                                std::to_string(existJoinBuildIndex.size()) + ")");
    }

    auto ret = new Vector<bool>(numRows, mem::UbBorrowAllowed(pool_) ? pool_ : nullptr);
    auto values = omniruntime::vec::unsafe::UnsafeVector::GetRawValues(ret);

    // Fix: copy only the current batch portion, not the entire existJoinBuildIndex
    // Start from probeRowOffset to get the correct slice for current batch
    std::copy(existJoinBuildIndex.begin() + probeRowOffset, existJoinBuildIndex.begin() + probeRowOffset + numRows,
              values);
    vectorBatch->Append(ret);
}
} // namespace omniruntime::op
