/*
* You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#include "local_planner.h"
#include "memory/ub_borrow_guard.h"

#include <operator/aggregation/group_aggregation_expr.h>
#include <operator/aggregation/sort_aggregation_expr.h>

#include <operator/aggregation/non_group_aggregation_expr.h>
#include "compute/task.h"
#include "connectors/hive/HiveConnector.h"
#include "operator/expand/expand.h"
#include "operator/grouping/grouping.h"
#include "operator/join/broadcast_hash_table_cache.h"
#include "operator/join/hash_builder_expr.h"
#include "operator/join/join_spill_state.h"
#include "operator/join/join_sub_partitioner.h"
#include "operator/join/lookup_join_expr.h"
#include "operator/join/lookup_join_wrapper.h"
#include "operator/join/nest_loop_join_builder.h"
#include "operator/join/nest_loop_join_lookup_wrapper.h"
#include "operator/join/sortmergejoin/sort_merge_join_expr_v2.h"
#include "operator/limit/limit.h"
#include "operator/sort/sort_expr.h"
#include "operator/tablescan/TableScan.h"
#include "operator/topn/topn_expr.h"
#include "operator/topnsort/topn_sort_expr.h"
#include "operator/union/union.h"
#include "operator/unnest/unnest.h"
#include "operator/window/window_expr.h"
#include "operator/window/window_group_limit_expr.h"
#include "util/debug.h"
#include "util/telemetry.h"

#include "expression/expressions.h"

#include <cstdio>
#include <cstdlib>

namespace omniruntime::compute {

namespace {

bool ResolveDynamicFilterPushdownEnabled(const config::QueryConfig& queryConfig)
{
    if (queryConfig.dynamicFilterPushdownEnabled()) {
        return true;
    }
    // Gluten getOmniConf forwards Spark keys containing "omni" onto HiveConnector, even when
    // GetQueryContextConf did not copy them into QueryConfig (cpp-omni not rebuilt).
    for (const auto& [id, connector] : omniruntime::connector::getAllConnectors()) {
        auto hive = std::dynamic_pointer_cast<omniruntime::connector::hive::HiveConnector>(connector);
        if (hive == nullptr || hive->connectorConfig() == nullptr) {
            continue;
        }
        const auto& cfg = hive->connectorConfig();
        if (cfg->Get<bool>(config::QueryConfig::kDynamicFilterPushdownEnabledSpark, false) ||
            cfg->Get<bool>(config::QueryConfig::kDynamicFilterPushdownEnabled, false)) {
            LogDebug("DFP: enabled via connector config id=%s (QueryConfig key was missing)", id.c_str());
            return true;
        }
    }
    return false;
}

void PropagateJoinUbBorrowEnabled(op::Operator* op, bool enabled)
{
    if (!op)
        return;
    op->setUbBorrowEnabled(enabled);
    if (auto* builderExpr = dynamic_cast<op::HashBuilderWithExprOperator*>(op)) {
        PropagateJoinUbBorrowEnabled(builderExpr->GetHashBuilderOperator(), enabled);
    } else if (auto* wrapper = dynamic_cast<op::LookupJoinWrapperOperator*>(op)) {
        PropagateJoinUbBorrowEnabled(wrapper->GetLookupJoinWithExprOperator(), enabled);
    } else if (auto* expr = dynamic_cast<op::LookupJoinWithExprOperator*>(op)) {
        PropagateJoinUbBorrowEnabled(expr->GetLookupJoinOperator(), enabled);
    }
}

} // namespace

// Returns true if source nodes must run in a separate pipeline
bool MustStartNewPipeline(int sourceId)
{
    return sourceId != 0;
}

/// Spill key gate: INT / LONG / DATE32 / VARCHAR keys — accepts BOTH plain field keys (FIELD_E)
/// and expression keys (cast / arithmetic / substr / ...). The WithExpr build & probe operators
/// project every key expression into a materialized column BEFORE the sub-partitioner runs
/// (OperatorUtil::CreateProjections + ProjectVectors), so what the spiller actually hashes is a
/// real column and the only thing that matters here is the key's *return type* — not whether it
/// is a bare field. Return type is gated against the set HashKeyColumn can hash
/// (BOOLEAN/INT/LONG/DATE32/VARCHAR). DATE32 shares the int32 HashPrimitiveColumn path with OMNI_INT.
/// No OMNI_CHAR: Spark normalizes char(N)/varchar(N) to StringType (CharVarcharUtils), so a char
/// key reaches native as OMNI_VARCHAR. Target restore keeps one resident table slot;
/// JoinSpillState serializes the projected build schema for expression keys.
/// Join spill's on-disk format (spiller.cpp/spill_merger.cpp) and sub-partition key hashing
/// (join_sub_partitioner.cpp) also support OMNI_STRING_VIEW keys.
bool AreJoinSpillKeysSupported(const std::shared_ptr<const HashJoinNode>& joinNode)
{
    auto keysOk = [](const std::vector<omniruntime::expressions::Expr*>& keys) {
        if (keys.empty()) {
            return false;
        }
        for (auto* key : keys) {
            if (key == nullptr) {
                return false;
            }
            // Field or expression key alike — gate on the projected return type only.
            const auto id = key->GetReturnTypeId();
            if (id != omniruntime::type::OMNI_INT && id != omniruntime::type::OMNI_LONG &&
                id != omniruntime::type::OMNI_DATE32 && id != omniruntime::type::OMNI_VARCHAR &&
                id != omniruntime::type::OMNI_BOOLEAN && id != omniruntime::type::OMNI_STRING_VIEW) {
                return false;
            }
        }
        return true;
    };
    return keysOk(joinNode->LeftKeys()) && keysOk(joinNode->RightKeys());
}

/// V1 base: INNER and LEFT_SEMI. V2-A Step 1: LEFT/RIGHT Opposite
/// (Gluten forces LEFT->buildRight, RIGHT->buildLeft).
/// V2-A Step 2 (S2-1): FULL + SameSide LEFT/RIGHT (build = outer side) — SameSide/Full + visited.
bool IsJoinSpillSupported(const std::shared_ptr<const HashJoinNode>& joinNode)
{
    if (joinNode->IsNullAware()) {
        return false;
    }
    const bool probeOnlyBuildRight = (joinNode->IsLeftSemi() || joinNode->IsLeftAnti() || joinNode->IsExistence()) &&
                                     joinNode->IsBuildRight();
    const bool joinTypeSupported =
        joinNode->IsInnerJoin() || joinNode->IsFullJoin() || (joinNode->IsLeftJoin() && joinNode->IsBuildRight()) ||
        (joinNode->IsRightJoin() && joinNode->IsBuildLeft()) || (joinNode->IsLeftJoin() && joinNode->IsBuildLeft()) ||
        (joinNode->IsRightJoin() && joinNode->IsBuildRight()) || probeOnlyBuildRight;
    if (!joinTypeSupported) {
        return false;
    }
    return AreJoinSpillKeysSupported(joinNode);
}

namespace {
bool UseJoinSpillSubPartitions(const std::shared_ptr<const HashJoinNode>& joinNode,
                               const config::QueryConfig& queryConfig, const op::JoinSubPartitionConfig& subPartCfg)
{
    // Broadcast joins do not create a JoinSpillState or partition their build input.
    // Opening N table slots for them makes the probe route to unbuilt slots 1..N-1.
    return !joinNode->IsBHJ() && joinNode->IsShuffle() && queryConfig.joinSpillEffective() && subPartCfg.IsEnabled() &&
           IsJoinSpillSupported(joinNode);
}

// True while the plan being made on this thread holds a broadcast build ticket.
// LocalPlanner::plan scopes it to one plan.
thread_local bool tlsPlanHoldsBroadcastBuild = false;
} // namespace

// Pool is threaded through from OmniTask::Next → LocalPlanner::plan(..., pool)
// → planDetail(..., pool) → createOperator(..., pool).
// The production JNI path (gluten WholeStageResultIterator → OmniTask::Next)
// supplies the per-task pool decoded from nmmHandle; C++ unit-test scaffolds
// that do not have a JNI handle pass nullptr and hit the no-pool path inside
// individual operator factories.
//
// NOTE: OmniTask::Next() is the production JNI plan-exec path — gluten's
// WholeStageResultIterator::Next() drives it. Passing nullptr unconditionally
// causes a SIGSEGV when codegen .so's CreateFlatVector(pool, ...) dereferences it.
std::shared_ptr<omniruntime::op::Operator> createOperator(OperatorFactory* factory,
                                                          const std::shared_ptr<const PlanNode>& planNode,
                                                          omniruntime::mem::OmniTaskMemoryPool* pool)
{
    std::shared_ptr<omniruntime::op::Operator> operatorPtr(factory->CreateOperator(pool));
    operatorPtr->setNoMoreInput(false);
    operatorPtr->SetPlanNodeId(planNode->Id());
    if (operatorPtr->operatorType().empty()) {
        operatorPtr->SetOperatorType(string(planNode->Name()));
    }
    return std::move(operatorPtr);
}

std::shared_ptr<omniruntime::op::Operator> createUnionBuildOperator(
    std::shared_ptr<omniruntime::op::Operator> unionOperator, const std::shared_ptr<const PlanNode>& planNode)
{
    std::shared_ptr<omniruntime::op::Operator> unionBuildOperator = std::make_shared<UnionBuildOperator>(unionOperator);
    unionBuildOperator->setNoMoreInput(false);
    unionBuildOperator->SetPlanNodeId(planNode->Id());
    if (unionBuildOperator->operatorType().empty()) {
        unionBuildOperator->SetOperatorType(string(planNode->Name()));
    }
    return std::move(unionBuildOperator);
}

OperatorFactory* createOperatorFactory(const std::shared_ptr<const PlanNode>& planNode,
                                       const config::QueryConfig& queryConfig, std::shared_ptr<SplitsStore> splitsStore)
{
    if (auto orderByNode = std::dynamic_pointer_cast<const OrderByNode>(planNode)) {
        return SortWithExprOperatorFactory::CreateSortWithExprOperatorFactory(orderByNode, queryConfig);
    } else if (auto projectNode = std::dynamic_pointer_cast<const ProjectNode>(planNode)) {
        return CreateProjectOperatorFactory(projectNode, queryConfig);
    } else if (auto filterNode = std::dynamic_pointer_cast<const FilterNode>(planNode)) {
        return CreateFilterOperatorFactory(filterNode, queryConfig);
    } else if (auto windowNode = std::dynamic_pointer_cast<const WindowNode>(planNode)) {
        return WindowWithExprOperatorFactory::CreateWindowWithExprOperatorFactory(windowNode, queryConfig);
    } else if (auto windowGroupLimitNode = std::dynamic_pointer_cast<const WindowGroupLimitNode>(planNode)) {
        return WindowGroupLimitWithExprOperatorFactory::CreateWindowGroupLimitWithExprOperatorFactory(
            windowGroupLimitNode, queryConfig);
    } else if (auto topNNode = std::dynamic_pointer_cast<const TopNNode>(planNode)) {
        return TopNWithExprOperatorFactory::CreateTopNWithExprOperatorFactory(topNNode, queryConfig);
    } else if (auto topNSortNode = std::dynamic_pointer_cast<const TopNSortNode>(planNode)) {
        return TopNSortWithExprOperatorFactory::CreateTopNSortWithExprOperatorFactory(topNSortNode, queryConfig);
    } else if (auto limitNode = std::dynamic_pointer_cast<const LimitNode>(planNode)) {
        return LimitOperatorFactory::CreateLimitOperatorFactory(limitNode);
    } else if (auto unionNode = std::dynamic_pointer_cast<const UnionNode>(planNode)) {
        return UnionOperatorFactory::CreateUnionOperatorFactory(unionNode);
    } else if (auto valueStreamNode = std::dynamic_pointer_cast<const ValueStreamNode>(planNode)) {
        return ValueStreamFactory::CreateValueStreamFactory(valueStreamNode);
    } else if (auto aggregationNode = std::dynamic_pointer_cast<const AggregationNode>(planNode)) {
        if (aggregationNode->GetGroupByKeys().empty()) {
            return AggregationWithExprOperatorFactory::CreateAggregationWithExprOperatorFactory(aggregationNode,
                                                                                                queryConfig);
        }
        if (aggregationNode->IsSorted()) {
            return SortAggregationWithExprOperatorFactory::CreateSortAggregationWithExprOperatorFactory(aggregationNode,
                                                                                                        queryConfig);
        }
        return HashAggregationWithExprOperatorFactory::CreateAggregationWithExprOperatorFactory(aggregationNode,
                                                                                                queryConfig);
    } else if (auto expandNode = std::dynamic_pointer_cast<const ExpandNode>(planNode)) {
        return CreateExpandOperatorFactory(expandNode, queryConfig);
    } else if (auto groupingNode = std::dynamic_pointer_cast<const GroupingNode>(planNode)) {
        return GroupingOperatorFactory::CreateGroupingOperatorFactory(groupingNode, queryConfig);
    } else if (auto unnestNode = std::dynamic_pointer_cast<const UnnestNode>(planNode)) {
        return UnnestOperatorFactory::CreateUnnestOperatorFactory(unnestNode);
    } else if (auto tableScanNode = std::dynamic_pointer_cast<const TableScanNode>(planNode)) {
        return TableScanOperatorFactory::CreateTableScanOperatorFactory(tableScanNode, queryConfig, splitsStore);
    } else {
        throw omniruntime::exception::OmniException("PLANNODE_NOT_SUPPORT",
                                                    "The plannode is not supported yet." + planNode->Id());
    }
}

bool HasExprBuildKeys(const std::shared_ptr<const HashJoinNode>& joinNode)
{
    for (auto* expr : joinNode->RightKeys()) {
        if (expr->GetType() != omniruntime::expressions::ExprType::FIELD_E) {
            return true;
        }
    }
    return false;
}

std::pair<OperatorFactory*, HashBuilderOperatorFactory*> createHashBuilderFromCachedVariants(
    const std::shared_ptr<const HashJoinNode>& joinNode, const config::QueryConfig& queryConfig,
    op::HashTableVariants* cachedVariants, const std::string& htId)
{
    if (HasExprBuildKeys(joinNode)) {
        auto* exprFactory =
            HashBuilderWithExprOperatorFactory::CreateHashBuilderWithExprOperatorFactory(joinNode, queryConfig);
        auto* innerFactory = exprFactory->GetHashBuilderOperatorFactory();
        innerFactory->InjectCachedVariants(cachedVariants, htId);
        return std::make_pair(exprFactory, innerFactory);
    }
    auto* cachedFactory = op::HashBuilderOperatorFactory::CreateFromCachedVariants(joinNode, cachedVariants);
    cachedFactory->SetBroadcastHashTableId(htId);
    return std::make_pair(cachedFactory, cachedFactory);
}

std::pair<OperatorFactory*, HashBuilderOperatorFactory*> createHashBuilderOperatorPairFactory(
    const std::shared_ptr<const HashJoinNode>& joinNode, const config::QueryConfig& queryConfig)
{
    if (HasExprBuildKeys(joinNode)) {
        // Target spill restores one sub-partition at a time into slot 0.
        const int32_t hashTableCount = 1;
        auto hashBuilderWithExprOperatorFactory =
            HashBuilderWithExprOperatorFactory::CreateHashBuilderWithExprOperatorFactory(joinNode, queryConfig,
                                                                                         hashTableCount);
        auto hashBuilderOperatorFactory = hashBuilderWithExprOperatorFactory->GetHashBuilderOperatorFactory();
        return std::make_pair(hashBuilderWithExprOperatorFactory, hashBuilderOperatorFactory);
    } else {
        const int32_t hashTableCount = 1;

        /// Keep one resident table slot for the target's restore protocol.
        auto hashBuilderOperatorFactory =
            HashBuilderOperatorFactory::CreateHashBuilderOperatorFactory(joinNode, hashTableCount);
        return std::make_pair(hashBuilderOperatorFactory, hashBuilderOperatorFactory);
    }
}

// A plan that reads a cached broadcast table discards its build input: the prebuilt
// HashBuilderOperator frees every batch it is given. The input still came through Gluten,
// which deserializes a broadcast batch per Next(); for StringView columns that is
// StringViewVec.setBatchNative, ~4000 task-thread-seconds per q31 run at SF1000 spent on
// batches that were freed right away. End the build stream before it is read, so the build
// pipeline runs as for an empty broadcast. Only a single build pipeline whose source is a
// ValueStream is skipped; any other shape keeps reading its input.
static bool SkipCachedBuildInput(const std::vector<std::shared_ptr<OmniDriver>>& buildDrivers)
{
    if (buildDrivers.size() != 1) {
        return false;
    }
    auto* operators = buildDrivers[0]->operators();
    if (operators->empty()) {
        return false;
    }
    auto* stream = dynamic_cast<ValueStream*>((*operators)[0].get());
    if (stream == nullptr) {
        return false;
    }
    stream->SkipInput();
    return true;
}

void planDetail(const std::shared_ptr<const PlanNode>& planNode,
                std::vector<std::shared_ptr<omniruntime::op::Operator>>* currentOperators,
                std::vector<std::shared_ptr<OmniDriver>>* drivers, std::vector<OperatorFactory*>* factories,
                const config::QueryConfig& queryConfig, std::shared_ptr<SplitsStore> splitsStore,
                omniruntime::mem::OmniTaskMemoryPool* pool, std::vector<std::shared_ptr<OmniDriver>>* building)
{
    OperatorFactory* factory = nullptr;
    mem::UbPolicy joinPolicy;
    bool guardJoinSpill = false;
    if (!currentOperators) {
        drivers->emplace_back(std::make_unique<OmniDriver>(ResolveDynamicFilterPushdownEnabled(queryConfig)));
        if (building)
            building->push_back(drivers->back());
        currentOperators = drivers->back()->operators();
        factories = drivers->back()->operatorFactories();
    }

    const auto& sources = planNode->Sources();
    std::vector<std::vector<std::shared_ptr<OmniDriver>>> builderDrivers(sources.size());
    if (sources.empty()) {
        drivers->back()->inputDriver = true;
    } else {
        for (int32_t i = 0; i < sources.size(); ++i) {
            bool newPipeline = MustStartNewPipeline(i);
            planDetail(sources[i], newPipeline ? nullptr : currentOperators, newPipeline ? &builderDrivers[i] : drivers,
                       newPipeline ? nullptr : factories, queryConfig, splitsStore, pool, building);
        }
    }

    // JoinNode and UnionNode has multiple sources, so we need to create a builder driver for each source
    if (auto joinNode = std::dynamic_pointer_cast<const HashJoinNode>(planNode)) {
        const bool isBHJ = joinNode->IsBHJ();
        const bool sharedBuild = isBHJ && queryConfig.sharedBhjEnabled();
        if (!isBHJ && joinNode->IsShuffle()) {
            joinPolicy = queryConfig.ubPolicy(mem::UbOperator::HashJoin);
        }
        const bool buildOnce = queryConfig.buildHashTableOncePerExecutor();
        const std::string& htId = joinNode->BuildHashTableId();

        // Determine factory pair: either fresh build or cache-reuse for BHJ.
        std::pair<OperatorFactory*, op::HashBuilderOperatorFactory*> res;
        std::unique_ptr<OperatorFactory> pendingBuilder;
        std::shared_ptr<op::BroadcastCacheLeaseSlot> cacheLeaseSlot;
        bool readsCachedTable = false;

        // Outer/full joins mutate per-row visited flags in the shared table.
        // Dynamic filter generation also mutates cached table metadata. Keep
        // the first cache rollout on read-only inner probes.
        if (isBHJ && joinNode->IsInnerJoin() && !ResolveDynamicFilterPushdownEnabled(queryConfig) && buildOnce &&
            !htId.empty()) {
            auto& cache = op::BroadcastHashTableCache::getInstance();
            // A plan redeems its build tickets only when its drivers run. Once
            // it holds one it must not wait on another build: q44 joins one
            // broadcast twice in a task and waited on its own ticket forever.
            auto acquisition = cache.acquire(htId, !tlsPlanHoldsBroadcastBuild, sharedBuild);
            if (acquisition.builder != nullptr) {
                tlsPlanHoldsBroadcastBuild = true;
                cacheLeaseSlot = std::make_shared<op::BroadcastCacheLeaseSlot>();
                res = createHashBuilderOperatorPairFactory(joinNode, queryConfig);
                pendingBuilder.reset(res.first);
                res.second->SetBroadcastHashTableId(htId);
                res.second->SetCacheBuildTicket(std::move(acquisition.builder));
                res.second->SetCacheLeaseSlot(cacheLeaseSlot);
            } else if (acquisition.reader) {
                cacheLeaseSlot = std::make_shared<op::BroadcastCacheLeaseSlot>();
                cacheLeaseSlot->lease = std::move(acquisition.reader);
                res = createHashBuilderFromCachedVariants(joinNode, queryConfig, cacheLeaseSlot->lease.get(), htId);
                readsCachedTable = true;
            } else {
                // Shutdown stopped cache admission, Spark refused storage for
                // this table, or this plan may not wait. Build for this task only.
                res = createHashBuilderOperatorPairFactory(joinNode, queryConfig);
            }
        } else {
            res = createHashBuilderOperatorPairFactory(joinNode, queryConfig);
        }

        if (!pendingBuilder)
            pendingBuilder.reset(res.first);
        auto subPartCfg = op::JoinSubPartitionConfig::FromQueryConfig(queryConfig);
        res.second->SetSharedUbBuild(sharedBuild);
        const bool joinSpillV1Enabled = UseJoinSpillSubPartitions(joinNode, queryConfig, subPartCfg);
        guardJoinSpill = joinSpillV1Enabled && queryConfig.passiveReclaimEffective();
        std::shared_ptr<op::JoinSpillState> joinSpillState = nullptr;
        if (joinSpillV1Enabled) {
            // Spill/replay must use the schema HashBuilder actually writes: GetBuildTypes() is
            // RightOutputType for field keys, or the projected schema (outputs + expr key columns)
            // for expression keys. RightOutputType alone would omit expr keys and break restore.
            joinSpillState = std::make_shared<op::JoinSpillState>(queryConfig.SpillDir(), res.second->GetBuildTypes(),
                                                                  *joinNode->LeftOutputType(),
                                                                  subPartCfg.numSubPartitions);
            auto spillConfig = std::make_shared<op::SparkSpillConfig>(
                true, queryConfig.SpillDir(), queryConfig.maxSpillBytes(), INT32_MAX, queryConfig.memFraction(),
                queryConfig.SpillWriteBufferSize(), queryConfig.SpillEnableCompress());
            res.second->SetSpillConfig(spillConfig);
        }
        // maxSpillRunRows is unused; pass 0. Pool-driven reclaim and the debug-only EOB force
        // are independent knobs.
        res.second->SetJoinSpillSubPartitionPolicy(
            joinSpillV1Enabled, /*maxSpillRunRows=*/0, subPartCfg, queryConfig.passiveReclaimEffective(),
            queryConfig.forceBuildGroupSpillEffective(), queryConfig.spillableReservationGrowthPct());
        res.second->SetJoinSpillState(joinSpillState);
        res.second->SetDynamicFilterPushdownEnabled(ResolveDynamicFilterPushdownEnabled(queryConfig));
        // Without a join filter, semi/anti/existence probes only test key presence, so
        // duplicate build rows are never read and need not stay resident.
        const auto joinType = joinNode->GetJoinType();
        if ((joinType == OMNI_JOIN_TYPE_LEFT_SEMI || joinType == OMNI_JOIN_TYPE_LEFT_ANTI ||
             joinType == OMNI_JOIN_TYPE_EXISTENCE) &&
            joinNode->Filter() == nullptr && !joinNode->IsNullAware() && !joinNode->IsBuildLeft()) {
            res.second->SetDistinctBuild(true);
        }
        if (isBHJ && !res.second->IsPrebuilt() && !HasExprBuildKeys(joinNode)) {
            res.second->SetBroadcastParallelBuildPolicy(op::BroadcastParallelBuildPolicy::FromQueryConfig(queryConfig));
        }

        // The target join spill protocol always hands off one resident slot. The pool
        // layer only adds passive reclaim and reservation admission around that path.
        if (joinSpillV1Enabled) {
            res.second->SetJoinSpillHandoffSessionEnabled(true);
            if (joinSpillState != nullptr) {
                joinSpillState->SetInitialRuntimeLayout(op::JoinBuildRuntimeLayout::Single);
            }
        }
        if (omniruntime::telemetry::IsReclaimVerboseEnabled()) {
            std::fprintf(stderr,
                         "[OmniRuntime][JoinSpill][passive-reclaim] event=plan "
                         "planNodeId=%s spillEnabled=%d joinSpill=%d handoff=%d "
                         "passiveEnabled=%d passiveEffective=%d forceEob=%d prebuilt=%d isBHJ=%d "
                         "isShuffle=%d subPartitions=%u keysSupported=%d "
                         "v1=%d handoffSession=%d\n",
                         joinNode->Id().c_str(), queryConfig.spillEnabled() ? 1 : 0,
                         queryConfig.joinSpillEnabled() ? 1 : 0, queryConfig.joinSpillHandoffEnabled() ? 1 : 0,
                         queryConfig.passiveReclaimEnabled() ? 1 : 0, queryConfig.passiveReclaimEffective() ? 1 : 0,
                         queryConfig.forceBuildGroupSpillEffective() ? 1 : 0, res.second->IsPrebuilt() ? 1 : 0,
                         isBHJ ? 1 : 0, joinNode->IsShuffle() ? 1 : 0, subPartCfg.numSubPartitions,
                         AreJoinSpillKeysSupported(joinNode) ? 1 : 0, joinSpillV1Enabled ? 1 : 0,
                         joinSpillV1Enabled ? 1 : 0);
            std::fflush(stderr);
        }
        auto builderDriver = builderDrivers[1][0];
        if (cacheLeaseSlot != nullptr) {
            builderDriver->HoldLifetime(cacheLeaseSlot);
        }
        // The lease above keeps the cached table alive for this plan, so its input is not needed.
        if (readsCachedTable) {
            SkipCachedBuildInput(builderDrivers[1]);
        }
        builderDriver->operators()->emplace_back(createOperator(res.first, joinNode, pool));
        PropagateJoinUbBorrowEnabled(builderDriver->operators()->back().get(), joinPolicy.borrow);
        if (!isBHJ && joinNode->IsShuffle())
            mem::NoteGuardOperator(builderDriver->operators()->back().get(), guardJoinSpill && joinPolicy.borrow);
        // With handoff, keep the HashBuilder factory on the build driver: operators hold a raw
        // JoinSpillState* while the factory owns the shared_ptr; destroying the factory with the
        // probe driver would free the state while build is still blocked on restore.
        // Without spill/handoff, register on `factories` as other joins do (unchanged lifetime).
        if (joinSpillV1Enabled) {
            builderDriver->operatorFactories()->emplace_back(res.first);
        } else {
            factories->emplace_back(res.first);
        }
        pendingBuilder.release();

        if (joinNode->IsFullJoin() || (joinNode->IsLeftJoin() && joinNode->IsBuildLeft()) ||
            (joinNode->IsRightJoin() && joinNode->IsBuildRight())) {
            factory = LookupJoinWrapperOperatorFactory::CreateLookupJoinWrapperOperatorFactory(joinNode, res.second,
                                                                                               queryConfig);
        } else {
            factory = LookupJoinWithExprOperatorFactory::CreateLookupJoinWithExprOperatorFactory(joinNode, res.second,
                                                                                                 queryConfig);
        }
        if (cacheLeaseSlot != nullptr) {
            factory->HoldLifetime(cacheLeaseSlot);
        }
    } else if (auto sortMergejoinNode = std::dynamic_pointer_cast<const MergeJoinNode>(planNode)) {
        auto streamedTableWithExprOperatorFactoryV2 =
            StreamedTableWithExprOperatorFactoryV2::CreateStreamedTableWithExprOperatorFactoryV2(sortMergejoinNode,
                                                                                                 queryConfig);
        auto bufferedTableWithExprOperatorFactoryV2 =
            BufferedTableWithExprOperatorFactoryV2::CreateBufferedTableWithExprOperatorFactoryV2(
                sortMergejoinNode, reinterpret_cast<int64_t>(streamedTableWithExprOperatorFactoryV2), queryConfig);
        auto builderDriver = builderDrivers[1][0];
        builderDriver->operators()->emplace_back(
            createOperator(bufferedTableWithExprOperatorFactoryV2, sortMergejoinNode, pool));
        factories->emplace_back(bufferedTableWithExprOperatorFactoryV2);
        factory = streamedTableWithExprOperatorFactoryV2;
    } else if (auto nestedLoopJoinNode = std::dynamic_pointer_cast<const NestedLoopJoinNode>(planNode)) {
        auto nestedLoopJoinBuilderOperatorFactory =
            NestedLoopJoinBuildOperatorFactory::CreateNestedLoopJoinBuildOperatorFactory(nestedLoopJoinNode);
        auto nestedLoopJoinLookupWrapperOperatorFactory =
            NestLoopJoinLookupWrapperOperatorFactory::CreateNestLoopJoinLookupWrapperOperatorFactory(
                nestedLoopJoinNode, nestedLoopJoinBuilderOperatorFactory, queryConfig);
        auto builderDriver = builderDrivers[1][0];
        builderDriver->operators()->emplace_back(
            createOperator(nestedLoopJoinBuilderOperatorFactory, nestedLoopJoinNode, pool));
        factories->emplace_back(nestedLoopJoinBuilderOperatorFactory);
        factory = nestedLoopJoinLookupWrapperOperatorFactory;
    } else {
        factory = createOperatorFactory(planNode, queryConfig, splitsStore);
    }

    std::unique_ptr<OperatorFactory> pendingFactory(factory);
    auto currentOperator = createOperator(factory, planNode, pool);
    // Only SHJ spans two drivers. Other operators bind their own resolved policy.
    if (joinPolicy.borrow)
        PropagateJoinUbBorrowEnabled(currentOperator.get(), true);
    if (auto join = std::dynamic_pointer_cast<const HashJoinNode>(planNode);
        join && !join->IsBHJ() && join->IsShuffle())
        mem::NoteGuardOperator(currentOperator.get(), guardJoinSpill && joinPolicy.borrow);
    else if (auto* agg = dynamic_cast<op::HashAggregationWithExprOperator*>(currentOperator.get()))
        mem::NoteGuardOperator(currentOperator.get(),
                               queryConfig.aggregationSpillEnabled() && agg->GetUbPolicy().borrow);
    currentOperator->setInputOperatorCnt(sources.size());
    currentOperators->emplace_back(currentOperator);
    factories->emplace_back(factory);
    pendingFactory.release();

    if (auto unionNode = std::dynamic_pointer_cast<const UnionNode>(planNode)) {
        for (auto i = 1; i < sources.size(); i++) {
            auto builderDriver = builderDrivers[i][0];
            builderDriver->operators()->emplace_back(createUnionBuildOperator(currentOperator, planNode));
        }
    }

    for (auto builderDriver : builderDrivers) {
        drivers->insert(drivers->end(), builderDriver.begin(), builderDriver.end());
    }
}

void LocalPlanner::buildOperatorStats(std::vector<std::shared_ptr<OmniDriver>>* drivers)
{
    if (drivers->empty()) {
        LogError("drivers is empty");
        return;
    }

    for (auto index = 0; index < drivers->size(); ++index) {
        const auto operators = (*drivers)[index]->operators();
        if (operators->empty()) {
            LogError("operators is empty");
            return;
        }
        for (auto i = 0; i < operators->size(); ++i) {
            (*operators)[i]->SetOperatorId(i);
            (*operators)[i]->stats_ =
                OperatorStats(i, index, (*operators)[i]->planNodeId(), (*operators)[i]->operatorType());
        }
    }
}

void LocalPlanner::plan(const PlanFragment& fragment, std::vector<std::shared_ptr<OmniDriver>>* drivers,
                        const config::QueryConfig& queryConfig, std::shared_ptr<SplitsStore> splitsStore,
                        omniruntime::mem::OmniTaskMemoryPool* pool)
{
    // Validate UB operator policy up front so plans without HashJoin/HashAgg
    // (e.g., Sort/Window/BHJ-only) cannot bypass config checks or start the pool.
    queryConfig.validateUbPolicy();
    // Broadcast build tickets are tracked per plan.
    struct PlanTicketScope {
        bool saved = tlsPlanHoldsBroadcastBuild;
        PlanTicketScope()
        {
            tlsPlanHoldsBroadcastBuild = false;
        }
        ~PlanTicketScope()
        {
            tlsPlanHoldsBroadcastBuild = saved;
        }
    } ticketScope;
    // A nested build driver can still belong only to a recursive planner frame.
    // Retain it until publication so a failed shared build always drops its ticket.
    std::vector<std::shared_ptr<OmniDriver>> building;
    try {
        planDetail(fragment.planNode, nullptr, drivers, nullptr, queryConfig, splitsStore, pool,
                   queryConfig.sharedBhjEnabled() ? &building : nullptr);
        (*drivers)[0]->outputDriver = true;
        buildOperatorStats(drivers);
    } catch (...) {
        if (!building.empty()) {
            // No pipeline has run yet. Drop operators before the factories that own
            // the variants they reference. Avoid collecting partially initialized stats.
            for (auto& driver : building)
                driver->operators()->clear();
            for (auto& driver : building) {
                for (auto* factory : *driver->operatorFactories())
                    delete factory;
                driver->operatorFactories()->clear();
            }
            drivers->clear();
        }
        throw;
    }
}
} // namespace omniruntime::compute
