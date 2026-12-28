/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: Task-local shuffle hash join spill, replay and cancellation.
 */
#include <gtest/gtest.h>
#include <unistd.h>
#include <algorithm>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sys/mman.h>
#include "compute/local_planner.h"
#include "memory/omni_task_telemetry.h"
#include "memory/pool_listener.h"
#include "memory/remote_memory/remote_spill_memory.h"
#include "memory/remote_memory/ub_block_provider.h"
#include "memory/reservation_denied.h"
#include "operator/hash_util.h"
#include "operator/join/hash_builder.h"
#include "operator/join/hash_builder_expr.h"
#include "operator/join/join_spill_state.h"
#include "operator/join/lookup_join.h"
#include "operator/join/lookup_join_expr.h"
#include "operator/join/lookup_join_wrapper.h"
#include "operator/reclaim_context.h"
#include "operator/spill/spiller.h"
#include "operator/window/window_frame.h"
#include "plannode/RowVectorStream.h"
#include "ub_sort_spill_test_util.h"
#include "vector/array_vector.h"
#include "vector/map_vector.h"
#include "vector/row_vector.h"
#include "vector/unsafe_vector.h"
#include "vector/vector_helper.h"

namespace omniruntime::op {
namespace {
using namespace omniruntime::type;
using namespace omniruntime::vec;
using Strings = Vector<LargeStringContainer<std::string_view>>;
using Rows = std::vector<std::pair<int64_t, int64_t>>;
constexpr uint64_t UNIT = 4ULL << 20;
constexpr uint64_t POOL_LIMIT = 6ULL << 30;

// Mock only the physical block provider. The real allocator, file format, reader,
// handoff, hash table and probe all run in these tests.
class JoinMockBlockProvider final : public mem::UbBlockProvider {
public:
    const char* Name() const noexcept override
    {
        return "join-spill-mock";
    }
    uint64_t UnitBytes() const noexcept override
    {
        return UNIT;
    }
    mem::UbBlockAcquireResult AcquireBlock(size_t bytes, bool, bool dedicated) override
    {
        mem::UbBlockAcquireResult result;
        void* base = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (base == MAP_FAILED) {
            result.status = -1;
            return result;
        }
        result.handle.ptr = base;
        result.handle.bytes = bytes;
        result.handle.dedicated = dedicated;
        result.handle.locality = mem::UbBlockLocality::LocalUbShmem;
        return result;
    }
    int ReleaseBlock(mem::UbBlockHandle&& handle) override
    {
        return ::munmap(handle.ptr, handle.bytes);
    }
    bool IsLocalMemoryPressured() override
    {
        return false;
    }
    bool Shutdown() override
    {
        return true;
    }
    void ForceCleanupOnProcessExit() noexcept override {}
    mem::UbBlockProviderStats GetStats() const override
    {
        return {};
    }
    void SetHugePageEnabled(bool) override {}
};

class TestLeases {
public:
    explicit TestLeases(uint64_t limit = 4 * UNIT)
    {
        mem::ResetRemoteLeasePoolForTest();
        mem::SetUbBlockBackendModeForTest(mem::UbBlockBackendMode::DynamicShmem);
        mem::SetUbBlockProviderForTest(std::make_shared<JoinMockBlockProvider>());
        mem::RemoteLeaseTestHooks hooks;
        hooks.initFn = [] {
            return 0;
        };
        hooks.finalizeFn = [] {
            return 0;
        };
        mem::SetRemoteLeaseTestHooksForTest(std::move(hooks));
        mem::ConfigureRemoteLeaseHugePage(false);
        mem::ConfigureTaskUbPool(limit);
    }

    ~TestLeases()
    {
        mem::ClearIdleRemoteSpill();
        EXPECT_EQ(mem::GetOrdinaryLeaseBorrowed(), 0U);
        EXPECT_TRUE(mem::FinalizeRemoteMemory());
        mem::ResetRemoteLeasePoolForTest();
    }
};

struct DeleteJoinOp {
    void operator()(Operator* op) const
    {
        Operator::DeleteOperator(op);
    }
};

class SpillJoin {
public:
    mem::OmniTaskMemoryPool pool;
    JoinSubPartitionConfig cfg{4, 0, 0};
    std::shared_ptr<JoinSpillState> state;
    std::shared_ptr<SparkSpillConfig> config;
    std::unique_ptr<HashBuilderOperatorFactory> builder;
    std::unique_ptr<LookupJoinOperatorFactory> lookup;
    std::unique_ptr<HashBuilderOperator, DeleteJoinOp> build;
    std::unique_ptr<LookupJoinOperator, DeleteJoinOp> probe;
    JoinType kind;
    Rows result;
    bool flushed = false;

    SpillJoin(JoinType kind, mem::UbPolicy policy, bool distinct = false,
              const DataTypes& types = DataTypes({LongType(), LongType()}),
              std::vector<int32_t> keys = std::vector<int32_t>{0}, mem::PoolListener* listener = nullptr,
              bool forceSpill = true)
        : pool(listener),
          kind(kind)
    {
        const auto path = std::filesystem::temp_directory_path().string();
        mem::SetOmniTaskPoolTelemetry(&pool, "join", "query", "test", 317);
        state = std::make_shared<JoinSpillState>(path, types, types, cfg.numSubPartitions);
        state->SetHandoffSessionEnabled(true);
        config = std::make_shared<SparkSpillConfig>(path, POOL_LIMIT, INT32_MAX);
        builder.reset(HashBuilderOperatorFactory::CreateHashBuilderOperatorFactory(
            kind, OMNI_BUILD_RIGHT, types, keys.data(), static_cast<int32_t>(keys.size()), 1));
        builder->SetJoinSpillSubPartitionPolicy(true, 0, cfg, true, forceSpill, 10);
        builder->SetSpillConfig(config);
        builder->SetJoinSpillState(state);
        builder->SetDistinctBuild(distinct);
        build.reset(static_cast<HashBuilderOperator*>(builder->CreateOperator(&pool)));

        // Output just row IDs (or an existence bit). This makes duplicate and
        // missing matches visible even if their keys are identical.
        int32_t id = types.GetSize() - 1;
        const bool probeOnly = kind == OMNI_JOIN_TYPE_LEFT_SEMI || kind == OMNI_JOIN_TYPE_LEFT_ANTI;
        const DataTypes buildOut({kind == OMNI_JOIN_TYPE_EXISTENCE ? BooleanType() : LongType()});
        lookup.reset(LookupJoinOperatorFactory::CreateLookupJoinOperatorFactory(
            types, &id, 1, keys.data(), static_cast<int32_t>(keys.size()), &id, probeOnly ? 0 : 1, buildOut,
            reinterpret_cast<int64_t>(builder.get()), nullptr, true, nullptr));
        lookup->SetJoinSpillPolicy(true, cfg, true);
        lookup->SetJoinSpillState(state);
        probe.reset(static_cast<LookupJoinOperator*>(lookup->CreateOperator(&pool)));
        build->setUbBorrowEnabled(policy.borrow);
        probe->setUbBorrowEnabled(policy.borrow);
        probe->setNoMoreInput(false);
    }

    // Mirror one driver dispatch. No permission crosses into input creation,
    // an unrelated operator or the explicit reclaim checkpoint.
    static void Input(Operator* op, VectorBatch* batch)
    {
        ActiveOperatorCallSection active(op, "AddInput", op->operatorType().c_str(), true);
        Operator::NonReclaimableSection guard(op);
        op->AddInput(batch);
    }

    static void Output(Operator* op, VectorBatch** batch)
    {
        ActiveOperatorCallSection active(op, "GetOutput", op->operatorType().c_str(), true);
        Operator::NonReclaimableSection guard(op);
        op->GetOutput(batch);
    }

    VectorBatch* Batch(const Rows& rows)
    {
        UniqueVecBatch batch(new VectorBatch(rows.size()));
        batch->ResizeVectorCount(2);
        auto* keys = new Vector<int64_t>(rows.size(), &pool);
        batch->SetVector(0, keys);
        auto* ids = new Vector<int64_t>(rows.size(), &pool);
        batch->SetVector(1, ids);
        for (size_t i = 0; i < rows.size(); ++i) {
            keys->SetValue(i, rows[i].first);
            if (rows[i].first < 0) {
                keys->SetNull(i);
            }
            ids->SetValue(i, rows[i].second);
        }
        return batch.release();
    }

    void Publish()
    {
        build->noMoreInput();
        VectorBatch* unused = nullptr;
        Output(build.get(), &unused);
        ASSERT_EQ(unused, nullptr);
        ASSERT_EQ(state->GetHandoffPhase(), JoinHandoffPhase::ProbePathA);
        // Drop idle leases while there are no writers or readers. Only saved
        // prefixes can keep the data alive across this point.
        mem::ClearIdleRemoteSpill();
    }

    void RestoreFirst()
    {
        probe->noMoreInput();
        VectorBatch* out = nullptr;
        Output(probe.get(), &out);
        ASSERT_EQ(out, nullptr);
        ASSERT_TRUE(state->BuildCanAdvanceRestore());
        pool.releaseUnusedReservation();
        Output(build.get(), &out);
        ASSERT_EQ(out, nullptr);
        ASSERT_EQ(build->GetHashTableSize(), 1U);
    }

    size_t Capacity()
    {
        return std::visit(
            [](auto& table) -> size_t {
                const auto& map = table.GetHashTable(0);
                return map ? map->hashmap.GetCapacity() : 0;
            },
            *builder->GetHashTablesVariants());
    }

    void Drain(bool flushOnce = false)
    {
        probe->noMoreInput();
        for (int i = 0; i < 1000 && !(build->isFinished() && probe->isFinished()); ++i) {
            VectorBatch* out = nullptr;
            Output(build.get(), &out);
            ASSERT_EQ(out, nullptr);
            ASSERT_LE(build->GetHashTableSize(), 1U);
            Output(probe.get(), &out);
            UniqueVecBatch batch(out);
            if (!batch) {
                continue;
            }
            const bool probeOnly = kind == OMNI_JOIN_TYPE_LEFT_SEMI || kind == OMNI_JOIN_TYPE_LEFT_ANTI;
            ASSERT_EQ(batch->GetVectorCount(), probeOnly ? 1 : 2);
            for (int32_t row = 0; row < batch->GetRowCount(); ++row) {
                auto readId = [&](int col) -> int64_t {
                    return batch->Get(col)->IsNull(row) ? -1 :
                                                          VectorHelper::GetFlatValue<OMNI_LONG>(batch->Get(col), row);
                };
                if (kind == OMNI_JOIN_TYPE_EXISTENCE) {
                    ASSERT_FALSE(batch->Get(1)->IsNull(row));
                    result.emplace_back(readId(0), VectorHelper::GetFlatValue<OMNI_BOOLEAN>(batch->Get(1), row));
                } else {
                    result.emplace_back(readId(0), probeOnly ? -1 : readId(1));
                }
            }
            if (flushOnce && !flushed && state->TableInHand().kind == JoinSpillTableInHandKind::RestoreSmallTable &&
                probe->reclaimableBytes() > 0) {
                const auto before = state->BuildSpilledRows();
                probe->reclaim(1);
                ASSERT_GT(state->BuildSpilledRows(), before);
                flushed = true;
            }
        }
        ASSERT_TRUE(build->isFinished());
        ASSERT_TRUE(probe->isFinished());
        ASSERT_EQ(state->GetHandoffPhase(), JoinHandoffPhase::Complete);
        // Compare final physical totals after the last writer wave on both sides.
        EXPECT_EQ(build->stats().diskSpilledBytes, state->BuildDiskSpilledBytes());
        EXPECT_EQ(probe->stats().diskSpilledBytes, state->ProbeDiskSpilledBytes());
        std::sort(result.begin(), result.end());
    }
};

TEST(UbJoinSpillTest, DiskSpillProducesExactResultsAndRejectsLegacyUbSpillConfig)
{
    TestLeases leases;
    const config::QueryConfig rejectSpill(std::unordered_map<std::string, std::string>{
        {"spark.omni.ub.pool.size", "16m"}, {"spark.omni.ub.spill.operators", "hashjoin"}});
    EXPECT_THROW(rejectSpill.ubPolicy(mem::UbOperator::HashJoin), std::invalid_argument);

    SpillJoin disk(OMNI_JOIN_TYPE_INNER, {true});
    disk.build->AddInput(disk.Batch({{0, 10}, {0, 11}, {1, 12}}));
    disk.Publish();
    disk.probe->AddInput(disk.Batch({{0, 20}, {1, 21}, {0, 22}}));
    disk.Drain();
    EXPECT_EQ(disk.result, Rows({{20, 10}, {20, 11}, {21, 12}, {22, 10}, {22, 11}}));
    EXPECT_EQ(disk.state->BuildDiskSpilledBytes(), disk.state->BuildSpilledBytes());
    EXPECT_EQ(disk.state->ProbeDiskSpilledBytes(), disk.probe->stats().spilledBytes);
    EXPECT_EQ(mem::GetOrdinaryLeaseBorrowed(), 0U);
}

TEST(UbJoinSpillTest, DistinctRestorePreservesProbeMultiplicityNullsAndFlags)
{
    TestLeases leases;
    for (const auto kind : {OMNI_JOIN_TYPE_LEFT_SEMI, OMNI_JOIN_TYPE_LEFT_ANTI, OMNI_JOIN_TYPE_EXISTENCE}) {
        SCOPED_TRACE(kind);
        for (bool distinct : {false, true}) {
            SCOPED_TRACE(distinct);
            SpillJoin task(kind, {}, distinct);
            task.build->AddInput(task.Batch({{0, 1}, {0, 2}, {1, 3}, {-1, 4}}));
            task.build->AddInput(task.Batch({{1, 5}, {2, 6}, {2, 7}}));
            std::visit([&](const auto& table) { EXPECT_EQ(table.GetTotalRowCount(0), distinct ? 3U : 7U); },
                       *task.builder->GetHashTablesVariants());
            ASSERT_GT(task.build->reclaimableBytes(), 0U);
            task.build->reclaim(1);
            // After the latch, raw input still needs dedup during restore.
            task.build->AddInput(task.Batch({{2, 8}, {3, 9}, {3, 10}, {-1, 11}}));
            task.Publish();
            EXPECT_EQ(task.state->BuildSpilledRows(), distinct ? 7U : 11U);
            task.probe->AddInput(task.Batch({{2, 0}, {3, 1}, {2, 2}, {-1, 3}, {8, 4}}));
            task.Drain();
            if (kind == OMNI_JOIN_TYPE_EXISTENCE) {
                EXPECT_EQ(task.result, Rows({{0, 1}, {1, 1}, {2, 1}, {3, 0}, {4, 0}}));
            } else if (kind == OMNI_JOIN_TYPE_LEFT_SEMI) {
                EXPECT_EQ(task.result, Rows({{0, -1}, {1, -1}, {2, -1}}));
            } else {
                EXPECT_EQ(task.result, Rows({{3, -1}, {4, -1}}));
            }
            EXPECT_GT(task.state->BuildDiskSpilledBytes(), 0U);
            EXPECT_GT(task.state->ProbeDiskSpilledBytes(), 0U);
        }
    }
}

class RestoreListener final : public mem::PoolListener {
public:
    void allocationChanged(int64_t diff) override
    {
        const auto request = CurrentReservationRequest();
        if (diff > 0 && request.site && std::string_view(request.site) == site) {
            ++attempts;
            estimate = request.estimate;
            EXPECT_TRUE(request.requestor && request.requestor->isInNonReclaimableSection());
            if (fail)
                throw exception::OmniException("JOIN_SPILL_WRITE_FAILED", "donor failed during arbitration");
            if (deny)
                throw mem::ReservationDenied("deny sized join restore");
        }
        billed += diff;
    }
    std::string_view site = "HashBuilderOperator::TryProduceNextRestoreRound";
    bool deny = false;
    bool fail = false;
    int attempts = 0;
    int64_t estimate = 0;
    int64_t billed = 0;
};

Rows LongKeysInBucketZero(const JoinSubPartitionConfig& cfg, size_t count)
{
    const JoinSubPartitioner partitioner(cfg);
    Rows rows;
    for (int64_t key = 0; rows.size() < count; ++key) {
        if (partitioner.SubPartitionFromHash(HashUtil::HashValue(key)) == 0)
            rows.emplace_back(key, key);
    }
    return rows;
}

class JoinBudget final : public mem::PoolListener {
public:
    bool wouldSpill(int64_t delta) override
    {
        const auto req = CurrentReservationRequest();
        if (req.site && std::string_view(req.site) == "HashBuilderOperator::LocalIndex") {
            localIndexRequests.push_back(req.estimate);
        }
        if (onHint) {
            auto callback = std::exchange(onHint, nullptr);
            callback();
        }
        return !staleHint && delta > 0 && delta > localLimit - billed;
    }

    void allocationChanged(int64_t diff) override
    {
        if (diff > 0 && diff > localLimit - billed) {
            ++denials;
            throw mem::ReservationDenied("join local limit");
        }
        billed += diff;
    }

    int64_t localLimit = INT64_MAX;
    int64_t billed = 0;
    int denials = 0;
    bool staleHint = false;
    std::function<void()> onHint;
    std::vector<int64_t> localIndexRequests;
};

using UbJoinPlannerTest = omniruntime::test::ubspill::SortedSpillTest;

TEST_F(UbJoinPlannerTest, PlannerBindsBorrowToBothShuffleJoinDriversOnly)
{
    for (const bool broadcast : {false, true}) {
        for (const bool enabled : {false, true}) {
            SCOPED_TRACE(::testing::Message() << "broadcast=" << broadcast << " borrow=" << enabled);
            JoinBudget listener;
            mem::OmniTaskMemoryPool task(&listener);
            auto types = std::make_shared<DataTypes>(std::vector<DataTypePtr>{LongType(), LongType()});
            auto left = std::make_shared<const ValueStreamNode>("0", types, nullptr);
            auto right = std::make_shared<const ValueStreamNode>("1", types, nullptr);
            expressions::FieldExpr leftKey(0, LongType()), rightKey(0, LongType());
            auto join = std::make_shared<const HashJoinNode>("2", OMNI_JOIN_TYPE_INNER, BuildSide::OMNI_BUILD_RIGHT,
                                                             false, !broadcast, std::vector<ExprPtr>{&leftKey},
                                                             std::vector<ExprPtr>{&rightKey}, nullptr, left, right,
                                                             types, types, std::vector<ExprPtr>{}, broadcast);
            const config::QueryConfig query(std::unordered_map<std::string, std::string>{
                {"spark.omni.ub.pool.size", "16m"},
                {"spark.omni.ub.borrow.operators", enabled ? "hashjoin" : "hashagg"},
                {"spark.omni.ub.spill.operators", ""}});
            std::vector<std::shared_ptr<compute::OmniDriver>> drivers;
            compute::LocalPlanner::plan(PlanFragment(join), &drivers, query, nullptr, &task);
            EXPECT_EQ(drivers.size(), 2U);
            for (auto& driver : drivers) {
                const auto& ops = *driver->operators();
                ASSERT_EQ(ops.size(), 2U);
                EXPECT_FALSE(ops.front()->ubBorrowEnabled());
                EXPECT_EQ(ops.back()->ubBorrowEnabled(), enabled && !broadcast);
            }
            for (auto& driver : drivers)
                driver->close();
        }
    }
}

TEST_F(UbJoinPlannerTest, PlannerPropagatesBorrowFlagToInnerJoinOperators)
{
    for (const JoinType joinType : {OMNI_JOIN_TYPE_INNER, OMNI_JOIN_TYPE_FULL}) {
        for (const bool exprKeys : {false, true}) {
            for (const bool broadcast : {false, true}) {
                for (const bool enabled : {false, true}) {
                    SCOPED_TRACE(::testing::Message() << "joinType=" << joinType << " exprKeys=" << exprKeys
                                                      << " broadcast=" << broadcast << " borrow=" << enabled);
                    JoinBudget listener;
                    mem::OmniTaskMemoryPool task(&listener);
                    auto types = std::make_shared<DataTypes>(std::vector<DataTypePtr>{LongType(), LongType()});
                    auto left = std::make_shared<const ValueStreamNode>("0", types, nullptr);
                    auto right = std::make_shared<const ValueStreamNode>("1", types, nullptr);
                    expressions::FieldExpr leftField(0, LongType()), rightField(0, LongType());
                    std::unique_ptr<expressions::BinaryExpr> leftAdd;
                    std::unique_ptr<expressions::BinaryExpr> rightAdd;
                    ExprPtr leftKey = &leftField;
                    ExprPtr rightKey = &rightField;
                    if (exprKeys) {
                        leftAdd = std::make_unique<expressions::BinaryExpr>(
                            expressions::Operator::ADD, new expressions::FieldExpr(0, LongType()),
                            new expressions::LiteralExpr(int64_t{1}, LongType()), LongType());
                        rightAdd = std::make_unique<expressions::BinaryExpr>(
                            expressions::Operator::ADD, new expressions::FieldExpr(0, LongType()),
                            new expressions::LiteralExpr(int64_t{1}, LongType()), LongType());
                        leftKey = leftAdd.get();
                        rightKey = rightAdd.get();
                    }
                    auto join = std::make_shared<const HashJoinNode>(
                        "2", joinType, BuildSide::OMNI_BUILD_RIGHT, false, !broadcast, std::vector<ExprPtr>{leftKey},
                        std::vector<ExprPtr>{rightKey}, nullptr, left, right, types, types, std::vector<ExprPtr>{},
                        broadcast);
                    const config::QueryConfig query(std::unordered_map<std::string, std::string>{
                        {"spark.omni.ub.pool.size", "16m"},
                        {"spark.omni.ub.borrow.operators", enabled ? "hashjoin" : "hashagg"},
                        {"spark.omni.ub.spill.operators", ""}});
                    std::vector<std::shared_ptr<compute::OmniDriver>> drivers;
                    compute::LocalPlanner::plan(PlanFragment(join), &drivers, query, nullptr, &task);
                    ASSERT_EQ(drivers.size(), 2U);
                    const bool expected = enabled && !broadcast;
                    bool sawBuild = false;
                    bool sawProbe = false;
                    for (auto& driver : drivers) {
                        const auto& ops = *driver->operators();
                        ASSERT_EQ(ops.size(), 2U);
                        Operator* op = ops.back().get();
                        EXPECT_EQ(op->ubBorrowEnabled(), expected);
                        if (auto* builderExpr = dynamic_cast<HashBuilderWithExprOperator*>(op)) {
                            ASSERT_TRUE(exprKeys);
                            ASSERT_NE(builderExpr->GetHashBuilderOperator(), nullptr);
                            EXPECT_EQ(builderExpr->GetHashBuilderOperator()->ubBorrowEnabled(), expected);
                            sawBuild = true;
                        } else if (dynamic_cast<HashBuilderOperator*>(op) != nullptr) {
                            ASSERT_FALSE(exprKeys);
                            sawBuild = true;
                        } else if (auto* wrapper = dynamic_cast<LookupJoinWrapperOperator*>(op)) {
                            ASSERT_EQ(joinType, OMNI_JOIN_TYPE_FULL);
                            auto* expr = wrapper->GetLookupJoinWithExprOperator();
                            ASSERT_NE(expr, nullptr);
                            EXPECT_EQ(expr->ubBorrowEnabled(), expected);
                            ASSERT_NE(expr->GetLookupJoinOperator(), nullptr);
                            EXPECT_EQ(expr->GetLookupJoinOperator()->ubBorrowEnabled(), expected);
                            sawProbe = true;
                        } else if (auto* expr = dynamic_cast<LookupJoinWithExprOperator*>(op)) {
                            ASSERT_EQ(joinType, OMNI_JOIN_TYPE_INNER);
                            ASSERT_NE(expr->GetLookupJoinOperator(), nullptr);
                            EXPECT_EQ(expr->GetLookupJoinOperator()->ubBorrowEnabled(), expected);
                            sawProbe = true;
                        }
                    }
                    EXPECT_TRUE(sawBuild);
                    EXPECT_TRUE(sawProbe);
                    for (auto& driver : drivers)
                        driver->close();
                }
            }
        }
    }
}

TEST_F(UbJoinPlannerTest, PlannerValidatesUbPolicyAcrossAllPlanTypesWithoutStartingPool)
{
    auto left = std::make_shared<const ValueStreamNode>("left", types, nullptr);
    auto right = std::make_shared<const ValueStreamNode>("right", types, nullptr);
    expressions::FieldExpr leftKey(0, LongType()), rightKey(0, LongType());
    std::vector<expressions::Expr*> sortKeys{&leftKey};
    auto sortPlan = std::make_shared<const OrderByNode>("sort", std::vector<int32_t>{0}, std::vector<int32_t>{1},
                                                        std::vector<int32_t>{0}, left, sortKeys);
    auto winResult = std::make_shared<DataTypes>(std::vector<DataTypePtr>{LongType()});
    auto winAll = std::make_shared<DataTypes>(std::vector<DataTypePtr>{LongType(), LongType(), LongType()});
    auto windowPlan = std::make_shared<const WindowNode>(
        "window", std::vector<int32_t>{OMNI_WINDOW_TYPE_ROW_NUMBER}, std::vector<int32_t>{0}, std::vector<int32_t>{},
        std::vector<int32_t>{1}, std::vector<int32_t>{0}, std::vector<int32_t>{0}, 0, 100, winResult, winAll,
        std::vector<ExprPtr>{}, std::vector<int32_t>{OMNI_FRAME_TYPE_RANGE},
        std::vector<int32_t>{OMNI_FRAME_BOUND_UNBOUNDED_PRECEDING}, std::vector<int32_t>{-1},
        std::vector<int32_t>{OMNI_FRAME_BOUND_CURRENT_ROW}, std::vector<int32_t>{-1},
        std::vector<WindowFunctionOptions>(1), left);
    auto bhjPlan = std::make_shared<const HashJoinNode>(
        "bhj", OMNI_JOIN_TYPE_INNER, BuildSide::OMNI_BUILD_RIGHT, false, false, std::vector<ExprPtr>{&leftKey},
        std::vector<ExprPtr>{&rightKey}, nullptr, left, right, types, types, std::vector<ExprPtr>{}, true);
    auto shjPlan = std::make_shared<const HashJoinNode>(
        "shj", OMNI_JOIN_TYPE_INNER, BuildSide::OMNI_BUILD_RIGHT, false, true, std::vector<ExprPtr>{&leftKey},
        std::vector<ExprPtr>{&rightKey}, nullptr, left, right, types, types, std::vector<ExprPtr>{}, false);

    const std::vector<std::pair<const char*, PlanNodePtr>> plans{
        {"sort", sortPlan},
        {"window", windowPlan},
        {"bhj", bhjPlan},
        {"shj", shjPlan},
    };
    const std::vector<std::pair<std::string, std::string>> invalidConfigs{
        {"", "OFF"}, {"", "none"}, {"", "hashagg"}, {"sort", ""}, {"window", ""}, {"hashjoin,sort", ""},
    };

    for (const auto& [planName, planNode] : plans) {
        for (const auto& [borrow, spill] : invalidConfigs) {
            SCOPED_TRACE(::testing::Message()
                         << "plan=" << planName << " borrow='" << borrow << "' spill='" << spill << "'");
            JoinBudget listener;
            mem::OmniTaskMemoryPool task(&listener);
            const config::QueryConfig query(
                std::unordered_map<std::string, std::string>{{"spark.omni.ub.pool.size", "16g"},
                                                             {"spark.omni.ub.borrow.operators", borrow},
                                                             {"spark.omni.ub.spill.operators", spill}});
            std::vector<std::shared_ptr<compute::OmniDriver>> drivers;
            EXPECT_THROW(compute::LocalPlanner::plan(PlanFragment(planNode), &drivers, query, nullptr, &task),
                         std::invalid_argument);
            EXPECT_TRUE(drivers.empty());
            EXPECT_EQ(mem::GetOrdinaryRemoteLimit(), 0ULL);
            EXPECT_EQ(mem::GetEffectiveOrdinaryLeaseCapacity(16ULL << 30), 0ULL);
            EXPECT_FALSE(mem::NeedsRemoteMemoryShutdownOnExit());
            EXPECT_FALSE(mem::IsProcessUbSdkInitialized());
            EXPECT_EQ(mem::GetRemoteLeaseStats().borrowedBytes, 0ULL);
        }

        for (const auto& [borrow, spill] : std::vector<std::pair<std::string, std::string>>{{"", "   "}, {"  ", ""}}) {
            SCOPED_TRACE(::testing::Message()
                         << "plan=" << planName << " empty_borrow='" << borrow << "' empty_spill='" << spill << "'");
            JoinBudget listener;
            mem::OmniTaskMemoryPool task(&listener);
            const config::QueryConfig query(
                std::unordered_map<std::string, std::string>{{"spark.omni.ub.pool.size", "16g"},
                                                             {"spark.omni.ub.borrow.operators", borrow},
                                                             {"spark.omni.ub.spill.operators", spill}});
            std::vector<std::shared_ptr<compute::OmniDriver>> drivers;
            EXPECT_NO_THROW(compute::LocalPlanner::plan(PlanFragment(planNode), &drivers, query, nullptr, &task));
            EXPECT_FALSE(drivers.empty());
            for (auto& driver : drivers)
                driver->close();
            EXPECT_EQ(mem::GetOrdinaryRemoteLimit(), 0ULL);
            EXPECT_FALSE(mem::IsProcessUbSdkInitialized());
        }
    }
}

void CheckResidentAdmission(mem::UbPolicy policy, bool pressure, bool exhausted = false)
{
    SCOPED_TRACE(::testing::Message() << "borrow=" << policy.borrow << " pressure=" << pressure
                                      << " exhausted=" << exhausted);
    JoinBudget listener;
    {
        SpillJoin task(OMNI_JOIN_TYPE_INNER, policy, false, DataTypes({LongType(), LongType()}), {0}, &listener, false);
        Rows rows;
        for (int64_t i = 0; i < 4096; ++i)
            rows.emplace_back(i * 10000, i);
        auto* buildData = task.Batch(rows);
        task.Input(task.build.get(), buildData);
        task.pool.releaseUnusedReservation();
        // An end-of-input handoff must trim pre-existing idle credit too.
        if (!pressure)
            ASSERT_TRUE(task.pool.maybeReserve(1));
        // A 4096-row sparse key uses 8192 slots. With pressure the gap is
        // exactly one payload. The key must not be used to cover the gap.
        using Map = JoinHashMap<int64_t, RowRefList*>;
        const int64_t indexBytes = Map::EstimateInitSlotsBytes(8192);
        const int64_t payloadBytes = rows.size() * sizeof(int64_t);
        listener.localLimit = listener.billed + (pressure ? indexBytes - payloadBytes : (1 << 20));
        task.build->noMoreInput();
        VectorBatch* unused = nullptr;
        task.Output(task.build.get(), &unused);
        ASSERT_EQ(unused, nullptr);
        if (policy.borrow)
            EXPECT_EQ(task.pool.availableReservation(), 0);
        const bool borrow = policy.borrow && pressure && !exhausted;
        const bool spill = pressure && !borrow;
        EXPECT_EQ(task.state->GetHandoffPhase(), spill ? JoinHandoffPhase::ProbePathA : JoinHandoffPhase::RestoreRound);
        EXPECT_EQ(task.state->BuildSpilledRows(), spill ? rows.size() : 0U);
        EXPECT_EQ(task.pool.ubBorrowedBytes() > 0, borrow);
        EXPECT_EQ(task.build->stats().ubBeforeReclaimBytes > 0, borrow);
        // A payload allocation miss bypasses the Spark listener entirely.
        EXPECT_EQ(listener.denials > 0, spill && !policy.borrow);
        if (borrow) {
            EXPECT_EQ(task.Capacity(), 8192U);
            EXPECT_EQ(listener.billed, listener.localLimit);
        }
        EXPECT_EQ(listener.billed, std::max(task.pool.currentBytes(), task.pool.reservedBytes()));
        EXPECT_EQ(task.state->BuildDiskSpilledBytes() > 0, spill);

        listener.localLimit = INT64_MAX;
        auto* probeData = task.Batch(rows);
        task.Input(task.probe.get(), probeData);
        const auto beforeProbe = task.pool.ubBorrowedBytes();
        // The fixed-width output vector requires 32 KiB. Leave room locally for metadata.
        if (borrow)
            listener.localLimit = listener.billed + 16384;
        task.Drain();
        EXPECT_EQ(task.pool.ubBorrowedBytes() > beforeProbe, borrow);
        EXPECT_EQ(task.probe->stats().ubBeforeReclaimBytes > 0, borrow);
        if (borrow)
            EXPECT_EQ(listener.denials, 0);
        EXPECT_EQ(task.probe->stats().spilledRows > 0, spill);
        ASSERT_EQ(task.result.size(), rows.size());
        for (const auto& row : rows) {
            EXPECT_EQ(task.result[row.second], std::make_pair(row.second, row.second));
        }
    }
    EXPECT_EQ(listener.billed, 0);
    EXPECT_EQ(mem::GetOrdinaryRemoteLiveBytes(), 0U);
}

void CheckDistinctBorrow()
{
    JoinBudget listener;
    {
        SpillJoin task(OMNI_JOIN_TYPE_LEFT_SEMI, {true}, true, DataTypes({LongType(), LongType()}), {0}, &listener,
                       false);
        task.Input(task.build.get(), task.Batch({{0, 1}}));
        task.pool.releaseUnusedReservation();
        auto rows = LongKeysInBucketZero(task.cfg, 4096);
        rows.emplace_back(-1, 8);
        rows.emplace_back(0, 9);
        auto* input = task.Batch(rows);
        listener.localLimit = listener.billed + 16384;
        task.Input(task.build.get(), input);
        EXPECT_GT(task.pool.ubBorrowedBytes(), 0);
        EXPECT_EQ(task.Capacity(), 8192U);
        task.build->noMoreInput();
        VectorBatch* unused = nullptr;
        task.Output(task.build.get(), &unused);
        ASSERT_EQ(unused, nullptr);
        ASSERT_EQ(task.state->GetHandoffPhase(), JoinHandoffPhase::RestoreRound);
        EXPECT_EQ(task.state->BuildSpilledRows(), 0U);
        EXPECT_EQ(listener.denials, 0);
        listener.localLimit = INT64_MAX;
        task.Input(task.probe.get(), task.Batch({{0, 2}, {-1, 3}, {0, 4}, {rows[42].first, 5}}));
        task.Drain();
        EXPECT_EQ(task.result, Rows({{2, -1}, {4, -1}, {5, -1}}));
    }
    EXPECT_EQ(listener.billed, 0);
    EXPECT_EQ(mem::GetOrdinaryRemoteLiveBytes(), 0U);
}

void CheckBorrowOnReplay(bool distinct)
{
    SCOPED_TRACE(::testing::Message() << "distinct=" << distinct);
    JoinBudget listener;
    {
        SpillJoin task(distinct ? OMNI_JOIN_TYPE_LEFT_SEMI : OMNI_JOIN_TYPE_INNER, {true}, distinct,
                       DataTypes({LongType(), LongType()}), {0}, &listener);
        const auto rows = LongKeysInBucketZero(task.cfg, 4096);
        task.Input(task.build.get(), task.Batch(rows));
        task.Publish(); // Explicit force must still partition the build.
        task.Input(task.probe.get(), task.Batch(rows));
        task.pool.releaseUnusedReservation();
        ASSERT_EQ(task.pool.ubBorrowedBytes(), 0);
        listener.localLimit = listener.billed + 16384;
        task.RestoreFirst();
        const auto restored = task.pool.ubBorrowedBytes();
        ASSERT_GT(restored, 0);
        EXPECT_FALSE(task.build->LastRestoreUsedAdaptiveOpen());
        listener.localLimit = listener.billed + 16384;
        task.Drain();
        EXPECT_GT(task.pool.ubBorrowedBytes(), restored);
        EXPECT_EQ(listener.denials, 0);
        EXPECT_GT(task.state->BuildDiskSpilledBytes(), 0U);
        EXPECT_GT(task.state->ProbeDiskSpilledBytes(), 0U);
        ASSERT_EQ(task.result.size(), rows.size());
        for (size_t i = 0; i < rows.size(); ++i) {
            EXPECT_EQ(task.result[i], std::make_pair(rows[i].second, distinct ? -1 : rows[i].second));
        }
    }
    EXPECT_EQ(listener.billed, 0);
    EXPECT_EQ(mem::GetOrdinaryRemoteLiveBytes(), 0U);
}

TEST(UbJoinSpillTest, OnlyExclusiveLocalArraysWithinBoundsCanMove)
{
    mem::OmniTaskMemoryPool pool(nullptr);
    mem::OmniTaskMemoryPool other(nullptr);
    using Access = unsafe::UnsafeVector;
    Vector<int64_t> values(32, &pool);
    EXPECT_EQ(Access::LocalPayloadBytes(&values, &pool), 32 * sizeof(int64_t));
    EXPECT_EQ(Access::LocalPayloadBytes(&values, &other), 0U);
    Vector<int64_t> unbound(32, nullptr);
    EXPECT_EQ(Access::LocalPayloadBytes(&unbound, &pool), 0U);
    {
        std::unique_ptr<BaseVector> slice(values.Slice(8, 16));
        EXPECT_EQ(Access::LocalPayloadBytes(&values, &pool), 0U);
        EXPECT_EQ(Access::LocalPayloadBytes(static_cast<Vector<int64_t>*>(slice.get()), &pool), 0U);
    }
    values.Reserve(64, false, false);
    EXPECT_EQ(Access::LocalPayloadBytes(&values, &pool), 64 * sizeof(int64_t));
    values.SetOffset(40);
    EXPECT_EQ(Access::LocalPayloadBytes(&values, &pool), 0U);
    values.SetOffset(0);
    auto owner = std::make_shared<std::vector<int64_t>>(32);
    auto view = mem::AlignedBuffer<int64_t>::Borrow(owner->data(), 32, owner);
    Vector<int64_t> mapped(32, OMNI_FLAT, values.GetNullsBuffer(), std::move(view), &pool);
    mapped.SetSliced(true);
    EXPECT_EQ(Access::LocalPayloadBytes(&mapped, &pool), 0U);
    int32_t ids[] = {1, 0};
    std::unique_ptr<BaseVector> dict(VectorHelper::CreateDictionary(ids, 2, &values, false, &pool));
    using Dict = Vector<DictionaryContainer<int64_t>>;
    EXPECT_EQ(unsafe::UnsafeDictionaryVector::PayloadBytes(static_cast<Dict*>(dict.get()), &pool, false), 0U);
    Strings text(2, &pool);
    text.SetValue(0, "zero");
    text.SetValue(1, "one");
    std::unique_ptr<BaseVector> textSlice(text.Slice(1, 1));
    EXPECT_EQ(unsafe::UnsafeStringVector::PayloadBytes(&text, &pool, false), 0U);
    using DictText = Vector<DictionaryContainer<std::string_view>>;
    std::unique_ptr<BaseVector> dictText(VectorHelper::CreateStringDictionary(ids, 2, &text, false, &pool));
    EXPECT_EQ(unsafe::UnsafeDictionaryVector::PayloadBytes(static_cast<DictText*>(dictText.get()), &pool, false), 0U);
}

TEST(UbJoinSpillTest, EmptyDictionaryAtAllocationEndDoesNotCountBorrowedValues)
{
    mem::OmniTaskMemoryPool pool(nullptr);
    Vector<int64_t> values(4, &pool);
    std::unique_ptr<BaseVector> empty(values.Slice(4, 0));
    VectorBatch batch(0);
    batch.Append(
        VectorHelper::CreateDictionary<int64_t>(nullptr, 0, static_cast<Vector<int64_t>*>(empty.get()), false, &pool));
    EXPECT_EQ(EstimateLocalJoinBatchBytes(&batch), batch.EstimateFlatSize());
}

TEST(UbJoinSpillTest, ReplacementCreditPreservesPreviousGrantsAndUnwindsOnException)
{
    JoinBudget listener;
    SpillJoin task(OMNI_JOIN_TYPE_INNER, {true}, false, DataTypes({LongType(), LongType()}), {0}, &listener, false);
    ActiveOperatorCallSection active(task.build.get(), "GetOutput");
    auto& pool = task.pool;
    constexpr int64_t unit = 8LL << 20;
    const auto initial = pool.currentBytes();
    ASSERT_TRUE(pool.maybeReserve(unit));
    const auto baseline = pool.reservedBytes();
    ASSERT_EQ(baseline, initial + unit);
    {
        mem::OmniTaskMemoryPool::ReplacementReservation credit(pool);
        ASSERT_TRUE(credit.reserve(unit + 4096));
        pool.AddMemory(8192);
        credit.release();
        EXPECT_EQ(pool.reservedBytes(), baseline);
        EXPECT_EQ(listener.billed, baseline);
        pool.SubMemory(8192);
    }
    pool.releaseAllReservation();
    pool.AddMemory(8192);
    const auto billed = listener.billed;
    EXPECT_THROW(
        {
            mem::OmniTaskMemoryPool::ReplacementReservation credit(pool);
            ASSERT_TRUE(credit.reserve(0));
            pool.SubMemory(4096);
            EXPECT_EQ(listener.billed, billed);
            EXPECT_EQ(pool.availableReservation(), 4096);
            throw std::runtime_error("copy failure");
        },
        std::runtime_error);
    EXPECT_EQ(pool.reservedBytes(), 0);
    EXPECT_EQ(listener.billed, billed - 4096);
    pool.SubMemory(4096);
    EXPECT_EQ(listener.billed, initial);
}

void CheckPayloadPlacement(bool dense, bool shareLast, bool tooSmall, bool stale = false)
{
    SCOPED_TRACE(::testing::Message() << "dense=" << dense << " shared=" << shareLast << " small=" << tooSmall);
    JoinBudget listener;
    {
        SpillJoin task(OMNI_JOIN_TYPE_INNER, {true}, false, DataTypes({LongType(), LongType()}), {0}, &listener, false);
        constexpr int64_t count = 1024;
        constexpr int64_t payload = count * sizeof(int64_t);
        const int64_t step = dense ? 1 : 10000;
        Rows first, last;
        for (int64_t i = 0; i < count; ++i) {
            first.emplace_back(i * step, i);
            last.emplace_back((count + i) * step, count + i);
        }
        auto* a = task.Batch(first);
        auto* b = task.Batch(last);
        auto* aValues = static_cast<Vector<int64_t>*>(a->Get(1));
        auto* bValues = static_cast<Vector<int64_t>*>(b->Get(1));
        auto* key = static_cast<Vector<int64_t>*>(b->Get(0));
        auto* keyBefore = key->GetValuesBuffer();
        auto pinned = shareLast ? unsafe::UnsafeVector::GetValues(bValues) : nullptr;
        bValues->SetNull(1);
        // Simulate other local state large enough for the full 32 MiB margin.
        constexpr int64_t other = 256LL << 20;
        task.pool.AddMemory(other);
        task.Input(task.build.get(), a);
        task.Input(task.build.get(), b);
        task.pool.releaseUnusedReservation();
        using Map = JoinHashMap<int64_t, RowRefList*>;
        using Slot = DefaultArrayMap<RowRefList>::Slot;
        const int64_t index = dense ? (2 * count * (sizeof(Slot) + sizeof(bool)) + sizeof(Slot)) :
                                      Map::EstimateInitSlotsBytes(4096);
        const auto gap = tooSmall ? (shareLast ? payload : 2 * payload) + 1 : (stale ? 2 : 1) * payload;
        listener.staleHint = stale;
        listener.localLimit = listener.billed + index - gap;
        task.build->noMoreInput();
        VectorBatch* unused = nullptr;
        task.Output(task.build.get(), &unused);
        EXPECT_EQ(listener.billed, std::max(task.pool.currentBytes(), task.pool.reservedBytes()));
        if (stale)
            EXPECT_GE(listener.denials, 2);
        listener.staleHint = false;
        if (tooSmall) {
            ASSERT_EQ(task.state->GetHandoffPhase(), JoinHandoffPhase::ProbePathA);
            EXPECT_EQ(task.pool.ubBorrowedBytes(), 0);
            EXPECT_EQ(task.state->BuildSpilledRows(), 2 * count);
        } else {
            ASSERT_EQ(task.state->GetHandoffPhase(), JoinHandoffPhase::RestoreRound);
            EXPECT_EQ(task.Capacity(), dense ? 0U : 4096U);
            EXPECT_EQ(keyBefore, key->GetValuesBuffer());
            EXPECT_FALSE(mem::detail::IsOrdinaryAllocation(keyBefore));
            EXPECT_EQ(mem::detail::IsOrdinaryAllocation(aValues->GetValuesBuffer()), shareLast || stale);
            EXPECT_EQ(mem::detail::IsOrdinaryAllocation(bValues->GetValuesBuffer()), !shareLast);
            EXPECT_EQ(bValues->GetValue(0), count);
            EXPECT_TRUE(bValues->IsNull(1));
            EXPECT_EQ(EstimateLocalJoinBatchBytes(a) + EstimateLocalJoinBatchBytes(b),
                      a->EstimateFlatSize() + b->EstimateFlatSize() - gap);
            EXPECT_EQ(listener.billed, listener.localLimit);
            if (!stale) {
                const auto& stats = task.build->stats();
                EXPECT_EQ(stats.ubBorrowedBytes - stats.ubBeforeReclaimBytes, gap);
            }
        }
        task.pool.SubMemory(other);
        listener.localLimit = INT64_MAX;
        pinned.reset();
        task.Input(task.probe.get(), task.Batch({{0, 11}, {count * step, 12}, {(count + 1) * step, 13}}));
        task.Drain();
        EXPECT_EQ(task.result, Rows({{11, 0}, {12, count}, {13, -1}}));
    }
    EXPECT_EQ(listener.billed, 0);
    EXPECT_EQ(mem::GetOrdinaryRemoteLiveBytes(), 0U);
}

// No new listener grant is possible. Two columns suffice; the third
// must stay local even though it belongs to the same batch.
void CheckWideBatchReplacement()
{
    JoinBudget listener;
    {
        SpillJoin task(OMNI_JOIN_TYPE_INNER, {true}, false, DataTypes({LongType(), LongType(), LongType(), LongType()}),
                       {0}, &listener, false);
        constexpr int64_t count = 1024;
        Rows rows;
        for (int64_t i = 0; i < count; ++i)
            rows.emplace_back(i, i + 1);
        auto* batch = task.Batch(rows);
        for (int col : {2, 3}) {
            auto* values = new Vector<int64_t>(count, &task.pool);
            batch->Append(values);
            for (int i = 0; i < count; ++i)
                values->SetValue(i, i + col);
        }
        task.Input(task.build.get(), batch);
        task.pool.releaseUnusedReservation();
        listener.localLimit = listener.billed;
        task.build->noMoreInput();
        VectorBatch* out = nullptr;
        task.Output(task.build.get(), &out);
        ASSERT_EQ(task.state->GetHandoffPhase(), JoinHandoffPhase::RestoreRound);
        for (int col = 0; col < 4; ++col) {
            auto* values = static_cast<Vector<int64_t>*>(batch->Get(col));
            EXPECT_EQ(mem::detail::IsOrdinaryAllocation(values->GetValuesBuffer()), col == 1 || col == 2);
            EXPECT_EQ(values->GetValue(17), 17 + col);
        }
        EXPECT_EQ(listener.denials, 0);
        EXPECT_EQ(task.pool.availableReservation(), 0);
        EXPECT_EQ(task.pool.currentBytes(), listener.billed);
    }
    EXPECT_EQ(listener.billed, 0);
    EXPECT_EQ(mem::GetOrdinaryRemoteLiveBytes(), 0U);
}

// Restrict the whole executor to one physical unit and leave exactly
// one column free. The second migration must fail without corrupting the
// first one, and disk replay must read both columns from their actual tiers.
void CheckPartialMigrationSpill()
{
    JoinBudget listener;
    {
        SpillJoin task(OMNI_JOIN_TYPE_INNER, {true}, false, DataTypes({LongType(), LongType()}), {0}, &listener, false);
        constexpr int64_t count = 1024;
        constexpr int64_t payload = count * sizeof(int64_t);
        Rows rows;
        for (int64_t i = 0; i < count; ++i)
            rows.emplace_back(i * 10000, i);
        task.Input(task.build.get(), task.Batch(rows));
        task.Input(task.build.get(), task.Batch(rows));
        using Map = JoinHashMap<int64_t, RowRefList*>;
        listener.localLimit = listener.billed + Map::EstimateInitSlotsBytes(4096) - 2 * payload;
        const auto held = mem::ReserveUbBroadcastBytes(POOL_LIMIT - UNIT);
        {
            ActiveOperatorCallSection active(task.build.get(), "GetOutput");
            auto* grant = CurrentActiveOperatorCall().ub;
            ASSERT_TRUE(grant->reserve(UNIT));
            auto* occupied = grant->allocate(UNIT - payload, false);
            ASSERT_NE(occupied, nullptr);
            VectorBatch* out = nullptr;
            task.build->noMoreInput();
            task.build->GetOutput(&out);
            EXPECT_TRUE(mem::FreeOrdinaryRemote(occupied));
        }
        mem::ReleaseUbBroadcastBytes(held);
        EXPECT_EQ(task.pool.ubBorrowedBytes(), payload);
        EXPECT_EQ(task.build->stats().ubBorrowedBytes, payload);
        EXPECT_EQ(task.build->stats().ubBeforeReclaimBytes, 0);
        EXPECT_EQ(task.pool.availableReservation(), 0);
        EXPECT_EQ(task.state->GetHandoffPhase(), JoinHandoffPhase::ProbePathA);
        EXPECT_EQ(task.state->BuildSpilledRows(), 2 * count);
        EXPECT_EQ(mem::GetOrdinaryRemoteLiveBytes(), 0U);
        listener.localLimit = INT64_MAX;
        task.Input(task.probe.get(), task.Batch({{10000, 19}}));
        task.Drain();
        EXPECT_EQ(task.result, Rows({{19, 1}, {19, 1}}));
    }
    EXPECT_EQ(listener.billed, 0);
}

// The listener predicts every residual will fit but grants no new bytes.
// Three 8 KiB payloads cover a 18440-byte dense index. The fourth must stay local.
void CheckStaleHintNeedsNoNewCredit(bool consumeHeadroom)
{
    JoinBudget listener;
    {
        SpillJoin task(OMNI_JOIN_TYPE_INNER, {true}, false, DataTypes({LongType(), LongType()}), {0}, &listener, false);
        std::vector<Vector<int64_t>*> payloads;
        for (int batch = 0; batch < 4; ++batch) {
            Rows rows;
            for (int i = 0; i < 1024; ++i)
                rows.emplace_back(i + 1024 * (batch % 2), i + batch * 1024);
            auto* input = task.Batch(rows);
            payloads.push_back(static_cast<Vector<int64_t>*>(input->Get(1)));
            task.Input(task.build.get(), input);
        }
        constexpr int64_t unit = 8LL << 20;
        if (consumeHeadroom) {
            ASSERT_TRUE(task.pool.maybeReserve(1));
            task.pool.AddMemory(unit - 16384);
            listener.onHint = [&] {
                task.pool.AddMemory(16384);
            };
        }
        listener.localLimit = listener.billed;
        listener.staleHint = !consumeHeadroom;
        task.build->noMoreInput();
        VectorBatch* unused = nullptr;
        task.Output(task.build.get(), &unused);
        ASSERT_EQ(task.state->GetHandoffPhase(), JoinHandoffPhase::RestoreRound);
        EXPECT_EQ(task.state->BuildSpilledRows(), 0);
        for (size_t i = 0; i < payloads.size(); ++i) {
            EXPECT_EQ(mem::detail::IsOrdinaryAllocation(payloads[i]->GetValuesBuffer()), i != 0);
        }
        listener.localLimit = INT64_MAX;
        listener.staleHint = false;
        if (consumeHeadroom)
            task.pool.SubMemory(unit);
        task.Input(task.probe.get(), task.Batch({{0, 7}, {1024, 9}}));
        task.Drain();
        EXPECT_EQ(task.result, Rows({{7, 0}, {7, 2048}, {9, 1024}, {9, 3072}}));
    }
    EXPECT_EQ(listener.billed, 0);
    EXPECT_EQ(mem::GetOrdinaryRemoteLiveBytes(), 0U);
}

void CheckDeniedArenaRollsBackIndex(bool dense)
{
    JoinBudget listener;
    {
        SpillJoin task(OMNI_JOIN_TYPE_INNER, {true}, false, DataTypes({LongType(), LongType()}), {0}, &listener, false);
        Rows rows;
        const int64_t step = dense ? 1 : 10000;
        for (int64_t i = 0; i < 1024; ++i)
            rows.emplace_back(i * step, i);
        task.Input(task.build.get(), task.Batch(rows));
        using Map = JoinHashMap<int64_t, RowRefList*>;
        const auto before = task.pool.currentBytes();
        // The whole index and exactly one arena chunk fit. UB is exhausted.
        using Slot = DefaultArrayMap<RowRefList>::Slot;
        const auto index = dense ? 1024 * (sizeof(Slot) + sizeof(bool)) + sizeof(Slot) :
                                   Map::EstimateInitSlotsBytes(2048);
        listener.localLimit = listener.billed + index + 4096;
        {
            ActiveOperatorCallSection active(task.build.get(), "GetOutput");
            std::visit(
                [&](auto& table) {
                    EXPECT_FALSE(table.TryBuildLocalIndex());
                    EXPECT_EQ(table.GetHashTable(0), nullptr);
                    EXPECT_EQ(table.GetArrayTable(0), nullptr);
                    EXPECT_EQ(table.GetColumns(0), nullptr);
                    EXPECT_EQ(table.EstimateArenaBytes(), 0U);
                    EXPECT_EQ(table.GetTotalRowCount(0), rows.size());
                },
                *task.builder->GetHashTablesVariants());
        }
        EXPECT_GT(listener.denials, 0);
        EXPECT_EQ(task.pool.currentBytes(), before);
        EXPECT_EQ(listener.billed, before);
        const auto denials = listener.denials;
        listener.localLimit = INT64_MAX;
        ASSERT_TRUE(task.pool.maybeReserve(1));
        constexpr int64_t other = (8LL << 20) - 128;
        task.pool.AddMemory(other);
        listener.localLimit = listener.billed + index + 4096 - 128;
        task.Publish();
        EXPECT_EQ(task.pool.availableReservation(), 0);
        task.pool.SubMemory(other);
        EXPECT_GT(listener.denials, denials);
        EXPECT_EQ(task.state->BuildSpilledRows(), rows.size());
        EXPECT_GT(task.state->BuildDiskSpilledBytes(), 0);
        listener.localLimit = INT64_MAX;
        task.Input(task.probe.get(), task.Batch({{step, 11}, {2 * step, 12}}));
        task.Drain();
        EXPECT_EQ(task.result, Rows({{11, 1}, {12, 2}}));
    }
    EXPECT_EQ(listener.billed, 0);
}

void CheckExclusiveSliceAndDictionary(bool dictionary)
{
    JoinBudget listener;
    {
        SpillJoin task(OMNI_JOIN_TYPE_INNER, {true}, false, DataTypes({LongType(), LongType()}), {0}, &listener, false);
        constexpr int n = 128;
        auto batch = std::make_unique<VectorBatch>(n);
        auto* keys = new Vector<int64_t>(n, &task.pool);
        batch->Append(keys);
        auto source = std::make_unique<Vector<int64_t>>(n + 3, &task.pool);
        source->Reserve(n + 16, false, false);
        std::vector<int32_t> ids(n);
        for (int i = 0; i < n; ++i) {
            keys->SetValue(i, i);
            source->SetValue(i + 3, i + 50);
            ids[i] = n - i - 1;
        }
        source->SetNull(5);
        std::unique_ptr<BaseVector> slice(source->Slice(3, n));
        source.reset();
        auto* flat = static_cast<Vector<int64_t>*>(slice.get());
        if (dictionary) {
            batch->Append(VectorHelper::CreateDictionary(ids.data(), n, flat, false, &task.pool));
            slice.reset();
        } else {
            batch->Append(slice.release());
        }
        auto* input = batch.get();
        task.Input(task.build.get(), batch.release());
        // The physical allocation, including the prefix and spare capacity,
        // can cover a gap larger than the logical payload.
        using Slot = DefaultArrayMap<RowRefList>::Slot;
        constexpr int64_t index = n * (sizeof(Slot) + sizeof(bool)) + sizeof(Slot);
        constexpr int64_t physical = (n + 16) * sizeof(int64_t);
        listener.localLimit = listener.billed + index - physical;
        task.build->noMoreInput();
        VectorBatch* unused = nullptr;
        task.Output(task.build.get(), &unused);
        ASSERT_EQ(task.state->GetHandoffPhase(), JoinHandoffPhase::RestoreRound);
        EXPECT_EQ(task.build->stats().ubBorrowedBytes - task.build->stats().ubBeforeReclaimBytes, physical);
        EXPECT_EQ(input->EstimateFlatSize() - EstimateLocalJoinBatchBytes(input), n * sizeof(int64_t));
        EXPECT_FALSE(mem::detail::IsOrdinaryAllocation(keys->GetValuesBuffer()));
        listener.localLimit = INT64_MAX;
        task.Input(task.probe.get(), task.Batch({{0, 10}, {2, 11}, {n - 3, 12}, {n - 1, 13}}));
        task.Drain();
        const Rows expected = dictionary ? Rows{{10, 177}, {11, 175}, {12, -1}, {13, 50}} :
                                           Rows{{10, 50}, {11, -1}, {12, 175}, {13, 177}};
        EXPECT_EQ(task.result, expected);
    }
    EXPECT_EQ(listener.billed, 0);
    EXPECT_EQ(mem::GetOrdinaryRemoteLiveBytes(), 0U);
}

void CheckNestedPayload()
{
    JoinBudget listener;
    {
        std::vector<DataTypePtr> fields{ArrayDataType(LongType()), MapDataType(IntType(), VarBinaryType()), CharType(8),
                                        LongType()};
        SpillJoin task(OMNI_JOIN_TYPE_INNER, {true}, false, DataTypes({LongType(), RowDataType(fields), LongType()}),
                       {0}, &listener, false);
        auto* pool = &task.pool;
        auto batch = std::make_unique<VectorBatch>(3);
        auto* keys = new Vector<int64_t>(3, pool);
        batch->Append(keys);
        auto* row = new RowVector(3, pool);
        batch->Append(row);
        auto* elements = new Vector<int64_t>(3, pool);
        auto* array = new ArrayVector(3, vec::VectorPtr(elements), pool);
        row->AddChild(array);
        auto* mapKeys = new Vector<int32_t>(3, pool);
        auto* binary = new Strings(3, pool, 64, OMNI_VARBINARY);
        auto* map = new MapVector(3, vec::VectorPtr(mapKeys), vec::VectorPtr(binary), pool);
        row->AddChild(map);
        for (int i = 0; i < 3; ++i) {
            keys->SetValue(i, i * 10000);
            array->SetSize(i, 1);
            elements->SetValue(i, 100 + i);
            map->SetSize(i, 1);
            mapKeys->SetValue(i, i + 1);
        }
        binary->SetValue(0, std::string_view("x\0y", 3));
        binary->SetNull(1);
        binary->SetValue(2, "");
        auto* offsets = unsafe::UnsafeStringVector::GetOffsets(binary);
        auto words = std::make_unique<Strings>(4, pool, 64);
        words->SetValue(0, "skip");
        words->SetValue(1, "one");
        words->SetNull(2);
        words->SetValue(3, "three");
        std::unique_ptr<BaseVector> part(words->Slice(1, 3));
        int ids[] = {2, 1, 0};
        using Dict = Vector<DictionaryContainer<std::string_view>>;
        auto* dict = static_cast<Dict*>(
            VectorHelper::CreateStringDictionary(ids, 3, static_cast<Strings*>(part.get()), false, pool));
        words.reset();
        part.reset();
        row->AddChild(dict);
        auto* originalIds = unsafe::UnsafeDictionaryVector::GetIds(dict);
        auto shared = std::make_shared<Vector<int64_t>>(3, pool);
        row->AddChild(shared);
        batch->Append(new ConstVector<int64_t>(42, OMNI_LONG, 3, pool));
        auto* input = batch.get();
        const uint64_t localBefore = EstimateLocalJoinBatchBytes(input);
        task.Input(task.build.get(), batch.release());
        const auto physical = 3 * sizeof(int64_t) + 3 * sizeof(int32_t) + 2 * (sizeof(LargeStringBuffer) + 64);
        using Index = JoinHashMap<int64_t, RowRefList*>;
        listener.localLimit = listener.billed + Index::EstimateInitSlotsBytes(32) - physical;
        task.build->noMoreInput();
        VectorBatch* unused = nullptr;
        task.Output(task.build.get(), &unused);
        ASSERT_EQ(task.state->GetHandoffPhase(), JoinHandoffPhase::RestoreRound);
        EXPECT_TRUE(mem::detail::IsOrdinaryAllocation(elements->GetValuesBuffer()));
        EXPECT_TRUE(mem::detail::IsOrdinaryAllocation(mapKeys->GetValuesBuffer()));
        EXPECT_TRUE(mem::detail::IsOrdinaryAllocation(unsafe::UnsafeStringVector::GetValues(binary)));
        EXPECT_TRUE(mem::detail::IsOrdinaryAllocation(unsafe::UnsafeDictionaryVector::GetVarCharDictionary(dict)));
        EXPECT_FALSE(mem::detail::IsOrdinaryAllocation(shared->GetValuesBuffer()));
        EXPECT_EQ(elements->GetValue(2), 102);
        EXPECT_EQ(mapKeys->GetValue(2), 3);
        EXPECT_EQ(unsafe::UnsafeStringVector::GetOffsets(binary), offsets);
        EXPECT_EQ(binary->GetValue(0), std::string_view("x\0y", 3));
        EXPECT_TRUE(binary->IsNull(1));
        EXPECT_TRUE(binary->GetValue(2).empty());
        EXPECT_EQ(unsafe::UnsafeDictionaryVector::GetIds(dict), originalIds);
        EXPECT_EQ(dict->GetValue(0), "three");
        EXPECT_TRUE(dict->IsNull(1));
        EXPECT_EQ(dict->GetValue(2), "one");
        // Relocating the 4 leaf buffers reduces the physical local estimate by their exact capacities
        // (and EstimateLocalJoinBatchBytes never amplifies the local ConstVector inline value by row count).
        EXPECT_EQ(localBefore - EstimateLocalJoinBatchBytes(input),
                  3 * sizeof(int64_t) + 3 * sizeof(int32_t) + 64 + 64);
        EXPECT_EQ(unsafe::UnsafeStringVector::PayloadBytes(binary, pool, false), 0U);
    }
    EXPECT_EQ(listener.billed, 0);
    EXPECT_EQ(mem::GetOrdinaryRemoteLiveBytes(), 0U);
}

void CheckJoinBorrow()
{
    auto provider = std::make_shared<omniruntime::test::ubspill::TestBlockProvider>();
    mem::ResetRemoteLeasePoolForTest();
    mem::SetUbBlockBackendModeForTest(mem::UbBlockBackendMode::DynamicShmem);
    mem::SetUbBlockProviderForTest(provider);
    mem::ConfigureTaskUbPool(POOL_LIMIT);
    // A configured pool by itself grants no access. A full shared pool must
    // return to local admission and the existing disk path on denial.
    const auto held = mem::ReserveUbBroadcastBytes(POOL_LIMIT);
    CheckResidentAdmission({true}, true, true);
    CheckDeniedArenaRollsBackIndex(false);
    CheckDeniedArenaRollsBackIndex(true);
    mem::ReleaseUbBroadcastBytes(held);
    CheckResidentAdmission({}, true);
    CheckResidentAdmission({true}, false);
    EXPECT_EQ(provider->ordinaryAttempts.load(), 0);
    CheckPartialMigrationSpill();
    CheckWideBatchReplacement();
    CheckStaleHintNeedsNoNewCredit(false);
    CheckStaleHintNeedsNoNewCredit(true);
    mem::ClearIdleRemoteSpill();
    for (auto locality : {mem::UbBlockLocality::LocalOsMmap, mem::UbBlockLocality::RemoteUbShmem}) {
        provider->locality = locality;
        CheckExclusiveSliceAndDictionary(false);
        CheckExclusiveSliceAndDictionary(true);
        CheckNestedPayload();
        for (bool dense : {false, true}) {
            CheckPayloadPlacement(dense, false, false);
            CheckPayloadPlacement(dense, true, false);
            CheckPayloadPlacement(dense, false, false, true);
            CheckPayloadPlacement(dense, true, true);
            CheckPayloadPlacement(dense, false, true);
        }
        mem::ClearIdleRemoteSpill();
    }
    CheckResidentAdmission({true}, true);
    CheckDistinctBorrow();
    CheckBorrowOnReplay(false);
    CheckBorrowOnReplay(true);
    EXPECT_GT(provider->ordinaryAttempts.load(), 0);
    mem::ClearIdleRemoteSpill();
    EXPECT_EQ(provider->liveBlocks.load(), 0);
    EXPECT_TRUE(mem::FinalizeRemoteMemory());
    mem::ResetRemoteLeasePoolForTest();
}

template <typename Fn>
void RunInDeathChild(unsigned timeoutSeconds, Fn&& body)
{
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
    ASSERT_EXIT(
        {
            std::signal(SIGALRM, SIG_DFL);
            ::alarm(timeoutSeconds);
            body();
            const auto* result = ::testing::UnitTest::GetInstance()->current_test_info()->result();
            for (int i = 0; i < result->total_part_count(); ++i) {
                const auto& part = result->GetTestPartResult(i);
                if (part.failed()) {
                    std::fprintf(stderr, "line %d: %s\n", part.line_number(), part.message());
                }
            }
            ::_exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

TEST(UbJoinSpillDeathTest, SixGiBPoolBorrowsBeforeSpillOnBuildProbeAndRestore)
{
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
    ASSERT_EXIT(
        {
            std::signal(SIGALRM, SIG_DFL);
            alarm(60);
            CheckJoinBorrow();
            const auto* result = ::testing::UnitTest::GetInstance()->current_test_info()->result();
            for (int i = 0; i < result->total_part_count(); ++i) {
                const auto& part = result->GetTestPartResult(i);
                if (part.failed())
                    std::fprintf(stderr, "line %d: %s\n", part.line_number(), part.message());
            }
            _exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

TEST(UbJoinSpillTest, PathAUnboundedCopyHandlesSingleSlotConstProbeColumns)
{
    // 1. Direct CopyJoinSpillChunk with 2-arg single-slot ConstVectors across >=64 rows.
    constexpr int32_t kRows = 70;
    DataTypes types({LongType(), LongType(), LongType(), VarcharType(), VarcharType()});
    UniqueVecBatch source(new VectorBatch(kRows));
    source->ResizeVectorCount(5);
    auto* keys = new Vector<int64_t>(kRows);
    for (int32_t i = 0; i < kRows; ++i)
        keys->SetValue(i, i + 1);
    auto* constInt = new ConstVector<int64_t>(42, OMNI_LONG);
    auto* constNullInt = new ConstVector<int64_t>(0, OMNI_LONG);
    constNullInt->SetNull(0);
    auto* constStr = new ConstVector<std::string_view>("const_payload", OMNI_VARCHAR);
    auto* constNullStr = new ConstVector<std::string_view>("ignored", OMNI_VARCHAR);
    constNullStr->SetNull(0);
    source->SetVector(0, keys);
    source->SetVector(1, constInt);
    source->SetVector(2, constNullInt);
    source->SetVector(3, constStr);
    source->SetVector(4, constNullStr);

    std::vector<int32_t> positions(kRows);
    for (int32_t i = 0; i < kRows; ++i)
        positions[i] = i;
    size_t offset = 0;
    auto copied = CopyJoinSpillChunk(source.get(), positions, offset, types);
    ASSERT_NE(copied, nullptr);
    ASSERT_EQ(copied->GetRowCount(), kRows);
    EXPECT_EQ(offset, static_cast<size_t>(kRows));
    for (int32_t r : {0, 1, 63, 64, 69}) {
        EXPECT_FALSE(copied->Get(1)->IsNull(r));
        EXPECT_EQ(VectorHelper::GetFlatValue<OMNI_LONG>(copied->Get(1), r), 42);
        EXPECT_TRUE(copied->Get(2)->IsNull(r));
        EXPECT_FALSE(copied->Get(3)->IsNull(r));
        EXPECT_EQ(VectorHelper::GetFlatValue<OMNI_VARCHAR>(copied->Get(3), r), "const_payload");
        EXPECT_TRUE(copied->Get(4)->IsNull(r));
    }

    // 2. End-to-end Path A LEFT join emitting unmatched probe rows carrying single-slot ConstVectors.
    TestLeases leases;
    DataTypes probeTypes({LongType(), LongType(), LongType()});
    DataTypes buildTypes({LongType(), LongType()});
    const auto dir = std::filesystem::temp_directory_path().string();
    mem::OmniTaskMemoryPool pool(nullptr);
    JoinSubPartitionConfig cfg{4, 0, 0};
    auto state = std::make_shared<JoinSpillState>(dir, buildTypes, probeTypes, cfg.numSubPartitions);
    state->SetHandoffSessionEnabled(true);
    auto spillCfg = std::make_shared<SparkSpillConfig>(dir, POOL_LIMIT, INT32_MAX);
    int32_t keyCol = 0;
    std::unique_ptr<HashBuilderOperatorFactory> builder(HashBuilderOperatorFactory::CreateHashBuilderOperatorFactory(
        OMNI_JOIN_TYPE_LEFT, OMNI_BUILD_RIGHT, buildTypes, &keyCol, 1, 1));
    builder->SetJoinSpillSubPartitionPolicy(true, 0, cfg, true, true, 10);
    builder->SetSpillConfig(spillCfg);
    builder->SetJoinSpillState(state);
    std::unique_ptr<HashBuilderOperator, DeleteJoinOp> build(
        static_cast<HashBuilderOperator*>(builder->CreateOperator(&pool)));
    int32_t probeOutCols[] = {1, 2};
    int32_t buildOutCols[] = {1};
    DataTypes buildOutTypes({LongType()});
    std::unique_ptr<LookupJoinOperatorFactory> lookup(LookupJoinOperatorFactory::CreateLookupJoinOperatorFactory(
        probeTypes, probeOutCols, 2, &keyCol, 1, buildOutCols, 1, buildOutTypes,
        reinterpret_cast<int64_t>(builder.get()), nullptr, true, nullptr));
    lookup->SetJoinSpillPolicy(true, cfg, true);
    lookup->SetJoinSpillState(state);
    std::unique_ptr<LookupJoinOperator, DeleteJoinOp> probe(
        static_cast<LookupJoinOperator*>(lookup->CreateOperator(&pool)));
    probe->setNoMoreInput(false);

    // Spill only bucket 0 on build side; probe rows fall exclusively in another bucket (unspilled -> Path A nullPad).
    const JoinSubPartitioner partitioner(cfg);
    int64_t b0Key = 0;
    while (partitioner.SubPartitionFromHash(HashUtil::HashValue(b0Key)) != 0)
        ++b0Key;
    int64_t otherKey = 0;
    while (partitioner.SubPartitionFromHash(HashUtil::HashValue(otherKey)) == 0)
        ++otherKey;

    UniqueVecBatch bBatch(new VectorBatch(1));
    auto* bKey = new Vector<int64_t>(1, &pool);
    auto* bVal = new Vector<int64_t>(1, &pool);
    bKey->SetValue(0, b0Key);
    bVal->SetValue(0, 7);
    bBatch->Append(bKey);
    bBatch->Append(bVal);
    build->AddInput(bBatch.release());
    build->noMoreInput();
    VectorBatch* out = nullptr;
    build->GetOutput(&out);
    ASSERT_EQ(out, nullptr);

    UniqueVecBatch pBatch(new VectorBatch(kRows));
    auto* pKey = new Vector<int64_t>(kRows, &pool);
    for (int32_t i = 0; i < kRows; ++i)
        pKey->SetValue(i, otherKey);
    auto* pConst = new ConstVector<int64_t>(55, OMNI_LONG);
    auto* pConstNull = new ConstVector<int64_t>(0, OMNI_LONG);
    pConstNull->SetNull(0);
    pBatch->Append(pKey);
    pBatch->Append(pConst);
    pBatch->Append(pConstNull);
    probe->AddInput(pBatch.release());
    probe->noMoreInput();

    int32_t emitted = 0;
    for (int step = 0; step < 32 && !(build->isFinished() && probe->isFinished()); ++step) {
        out = nullptr;
        build->GetOutput(&out);
        ASSERT_EQ(out, nullptr);
        probe->GetOutput(&out);
        UniqueVecBatch res(out);
        if (!res)
            continue;
        for (int32_t r = 0; r < res->GetRowCount(); ++r, ++emitted) {
            EXPECT_FALSE(res->Get(0)->IsNull(r));
            EXPECT_EQ(VectorHelper::GetFlatValue<OMNI_LONG>(res->Get(0), r), 55);
            EXPECT_TRUE(res->Get(1)->IsNull(r));
            EXPECT_TRUE(res->Get(2)->IsNull(r));
        }
    }
    EXPECT_EQ(emitted, kRows);
}

TEST(UbJoinSpillTest, CompositeStringsEmptyAndRepeatedKeysAfterReclaim)
{
    TestLeases leases;
    DataTypes types({VarcharType(), VarcharType(), LongType()});
    SpillJoin task(OMNI_JOIN_TYPE_EXISTENCE, {}, true, types, {0, 1, 0});
    auto batch = [&](bool probe) {
        UniqueVecBatch input(new VectorBatch(5));
        input->ResizeVectorCount(3);
        auto* first = new Strings(5, &task.pool);
        input->SetVector(0, first);
        auto* second = new Strings(5, &task.pool);
        input->SetVector(1, second);
        auto* id = new Vector<int64_t>(5, &task.pool);
        input->SetVector(2, id);
        for (int i = 0; i < 5; ++i) {
            first->SetValue(i, i == 0 ? "" : "prefix");
            if (i == 4) {
                second->SetNull(i);
            } else {
                second->SetValue(i, probe && i == 3 ? "different" : "x");
            }
            id->SetValue(i, i);
        }
        return input.release();
    };
    task.build->AddInput(batch(false));
    task.build->reclaim(1);
    ASSERT_GT(task.state->BuildSpilledRows(), 0U);
    task.build->AddInput(batch(false));
    UniqueVecBatch allNull(batch(false));
    auto* missing = new ConstVector<std::string_view>("", OMNI_VARCHAR, 1, &task.pool);
    missing->SetNull(0);
    delete allNull->Get(1);
    allNull->SetVector(1, missing);
    task.build->AddInput(allNull.release());
    task.Publish();
    // 2 distinct rows before reclaim ("", "x") and ("prefix", "x") + 5 + 5 raw rows after reclaim.
    EXPECT_EQ(task.state->BuildSpilledRows(), 12U);
    task.probe->AddInput(batch(true));
    task.Drain();
    EXPECT_EQ(task.result, Rows({{0, 1}, {1, 1}, {2, 1}, {3, 0}, {4, 0}}));
    EXPECT_GT(task.state->BuildDiskSpilledBytes(), 0U);
    EXPECT_GT(task.state->ProbeDiskSpilledBytes(), 0U);
}

TEST(UbJoinSpillTest, SelectedRowsUseExactStringBytesAndKeepDictionaryNulls)
{
    Strings words(3, nullptr);
    words.SetValue(0, "one");
    words.SetNull(1);
    words.SetValue(2, "two!");
    const int32_t ids[] = {2, 1, 0};
    VectorBatch source(3);
    source.Append(VectorHelper::CreateStringDictionary(ids, 3, &words));
    auto* numbers = new Vector<int64_t>(3, nullptr);
    source.Append(numbers);
    auto* flat = new Strings(3, nullptr);
    source.Append(flat);
    for (int i = 0; i < 3; ++i)
        numbers->SetValue(i, i);
    flat->SetValue(0, "unused");
    flat->SetValue(1, "");
    flat->SetNull(2);
    DataTypes types({VarcharType(), LongType(), VarcharType()});
    const std::vector<int32_t> selected{0, 2, 1, 2};
    size_t offset = 1;
    auto copy = CopyJoinSpillChunk(&source, selected, offset, types);
    ASSERT_NE(copy, nullptr);
    ASSERT_EQ(offset, selected.size());
    ASSERT_EQ(copy->GetRowCount(), 3);
    auto* keys = static_cast<Strings*>(copy->Get(0));
    EXPECT_EQ(unsafe::UnsafeStringVector::GetCapacityInBytes(keys), 6U);
    EXPECT_EQ(keys->GetValue(0), "one");
    EXPECT_TRUE(keys->IsNull(1));
    EXPECT_EQ(keys->GetValue(2), "one");
    EXPECT_EQ(VectorHelper::GetFlatValue<OMNI_LONG>(copy->Get(1), 1), 1);
    auto* values = static_cast<Strings*>(copy->Get(2));
    EXPECT_EQ(unsafe::UnsafeStringVector::GetCapacityInBytes(values), 1U);
    EXPECT_TRUE(values->IsNull(0));
    EXPECT_FALSE(values->IsNull(1));
    EXPECT_TRUE(values->GetValue(1).empty());
    EXPECT_TRUE(values->IsNull(2));
    EXPECT_EQ(CopyJoinSpillChunk(&source, selected, offset, types), nullptr);
}

TEST(UbJoinSpillTest, BothSidesRespectOneSpillLimitAndAbortUnpublishedBatches)
{
    TestLeases leases;
    SpillJoin task(OMNI_JOIN_TYPE_INNER, {});
    task.build->AddInput(task.Batch({{0, 1}}));
    task.Publish();
    const auto bytes = task.state->BuildSpilledBytes();
    ASSERT_GT(bytes, 0U);
    task.config->SetMaxSpillBytes(2 * bytes);
    task.probe->AddInput(task.Batch({{0, 2}}));
    EXPECT_THROW(task.probe->AddInput(task.Batch({{0, 3}})), exception::OmniException);
    EXPECT_EQ(task.probe->stats().spilledFiles, 0U);
    task.probe->Close();
    EXPECT_EQ(task.state->GetHandoffPhase(), JoinHandoffPhase::Complete);
}

TEST(UbJoinSpillTest, BuildFailureDoesNotPublishEarlierBatches)
{
    TestLeases leases;
    SpillJoin task(OMNI_JOIN_TYPE_INNER, {});
    UniqueVecBatch batch(task.Batch({{0, 1}}));
    const auto run = task.state->NextRunId();
    task.state->SpillBuildSubPartition(run, 0, batch.get());
    task.config->SetMaxSpillBytes(task.state->BuildSpilledBytes());
    EXPECT_THROW(task.state->SpillBuildSubPartition(run, 1, batch.get()), exception::OmniException);
    task.state->CloseBuildWriters();
    EXPECT_EQ(task.state->BuildSpilledFiles(), 0U);
    EXPECT_EQ(task.state->BuildDiskSpilledBytes(), 0U);
    EXPECT_FALSE(task.state->HasAnyPendingBuildSpill());
}

TEST(UbJoinSpillTest, ClosingFailedWriterRollsBackWholeWave)
{
    TestLeases leases;
    SpillJoin task(OMNI_JOIN_TYPE_INNER, {});
    UniqueVecBatch batch(task.Batch({{0, 1}}));
    const auto& types = task.state->BuildTypes();
    const auto bytes = Spiller::CollectVecBatchSize(types, batch.get());
    std::vector<std::unique_ptr<SpillWriter>> writers;
    std::vector<std::vector<SpillFileInfo>> files(2);
    for (int i = 0; i < 2; ++i) {
        writers.emplace_back(
            task.state->CreateSpillWriter(JoinSpillSide::Build, types, task.state->ProbeSubPartitionDir(0, i)));
        ASSERT_EQ(writers.back()->WriteVecBatch(batch.get(), bytes), ErrorCode::SUCCESS);
    }
    // Simulate an aborted second partition after the first has been written.
    writers[1]->AbortAndRemoveFileNoexcept();
    EXPECT_THROW(task.state->CloseSpillWriters(JoinSpillSide::Build, writers, files), exception::OmniException);
    EXPECT_TRUE(files[0].empty());
    EXPECT_TRUE(files[1].empty());
    EXPECT_EQ(task.state->BuildDiskSpilledBytes(), 0U);
}

// Restore the first bucket again at a real probe batch boundary. One key is
// matched only before the flush, and a different build row is never matched.
void CheckHeldRestore()
{
    TestLeases leases(POOL_LIMIT);
    SpillJoin task(OMNI_JOIN_TYPE_FULL, {});
    Rows build;
    Rows first;
    Rows second;
    Rows expected;
    for (int64_t key = 0; key < 64; ++key) {
        build.emplace_back(key, key + 100);
        first.emplace_back(key, key);
        expected.emplace_back(key, key + 100);
        if (key % 2 == 0) {
            second.emplace_back(key, key + 200);
            expected.emplace_back(key + 200, key + 100);
            expected.emplace_back(key + 400, key + 100);
        }
    }
    build.emplace_back(99, 199);
    expected.emplace_back(-1, 199);
    task.build->AddInput(task.Batch(build));
    task.Publish();
    ASSERT_GT(task.state->SpillPartitionIds().size(), 1U);
    task.probe->AddInput(task.Batch(first));
    task.probe->AddInput(task.Batch(second));
    for (auto& row : second) {
        row.second += 200;
    }
    task.probe->AddInput(task.Batch(second));
    task.Drain(true);
    ASSERT_TRUE(task.flushed);
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(task.result, expected);
    EXPECT_GT(task.state->BuildSpilledRows(), build.size());
    EXPECT_EQ(task.state->BuildDiskSpilledBytes(), task.state->BuildSpilledBytes());
    EXPECT_GT(task.state->ProbeDiskSpilledBytes(), 0U);
    EXPECT_EQ(task.state->ProbeDiskSpilledBytes(), task.probe->stats().spilledBytes);
}

TEST(UbJoinSpillDeathTest, SixGiBPoolHeldRestoreKeepsCursorAndVisitedFlags)
{
    ASSERT_EXIT(
        {
            alarm(45);
            CheckHeldRestore();
            _exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

void CheckFullOuterHeldReclaimWithZeroHeadroom()
{
    JoinBudget listener;
    {
        SpillJoin task(OMNI_JOIN_TYPE_FULL, {true}, false, DataTypes({LongType(), LongType()}), {0}, &listener, false);
        Rows buildRows;
        Rows probeBefore;
        Rows probeAfter;
        Rows expected;
        for (int64_t key = 0; key < 2048; ++key) {
            buildRows.emplace_back(key, key + 10000);
            if (key % 2 == 0) {
                probeBefore.emplace_back(key, key);
                expected.emplace_back(key, key + 10000);
            } else if (key < 64) {
                probeAfter.emplace_back(key, key);
                expected.emplace_back(key, key + 10000);
            } else {
                expected.emplace_back(-1, key + 10000);
            }
        }
        probeBefore.emplace_back(999999, 77777);
        expected.emplace_back(77777, -1);

        task.Input(task.build.get(), task.Batch(buildRows));
        task.pool.releaseUnusedReservation();
        // Tighten local headroom so Build borrows UB and holds FullTable in memory.
        listener.localLimit = listener.billed + 16384;
        task.build->noMoreInput();
        VectorBatch* unused = nullptr;
        task.Output(task.build.get(), &unused);
        ASSERT_EQ(unused, nullptr);
        ASSERT_GT(task.pool.ubBorrowedBytes(), 0);
        const auto& buildStats = task.build->stats();
        ASSERT_EQ(buildStats.ubBorrowedBytes - buildStats.ubBeforeReclaimBytes, buildRows.size() * sizeof(int64_t));

        // Probe one batch to mark matched build rows visited before reclaim.
        listener.localLimit = INT64_MAX;
        task.Input(task.probe.get(), task.Batch(probeBefore));
        for (int i = 0; i < 16; ++i) {
            VectorBatch* out = nullptr;
            task.Output(task.probe.get(), &out);
            UniqueVecBatch batch(out);
            if (!batch)
                break;
            for (int32_t row = 0; row < batch->GetRowCount(); ++row) {
                auto readId = [&](int col) -> int64_t {
                    return batch->Get(col)->IsNull(row) ? -1 :
                                                          VectorHelper::GetFlatValue<OMNI_LONG>(batch->Get(col), row);
                };
                task.result.emplace_back(readId(0), readId(1));
            }
        }
        ASSERT_EQ(task.state->TableInHand().kind, JoinSpillTableInHandKind::FullTable);
        ASSERT_GT(task.probe->reclaimableBytes(), 0U);

        // Mirror Spark-driven reclaim with zero local headroom and noBorrow active:
        // AppendVisitedFlagsToResident must stay off the task pool.
        task.pool.releaseUnusedReservation();
        listener.localLimit = listener.billed;
        const int denialsBefore = listener.denials;
        const int64_t freed = task.pool.reclaim(8LL << 20);
        EXPECT_EQ(listener.denials, denialsBefore);
        EXPECT_GT(freed, 0);
        listener.billed -= freed;
        EXPECT_GT(task.state->BuildSpilledRows(), 0U);
        EXPECT_EQ(task.state->TableInHand().kind, JoinSpillTableInHandKind::None);

        // Continue probing and verify visited flags survived the held-table flush.
        listener.localLimit = INT64_MAX;
        task.Input(task.probe.get(), task.Batch(probeAfter));
        task.Drain();
        std::sort(expected.begin(), expected.end());
        EXPECT_EQ(task.result, expected);
    }
    EXPECT_EQ(listener.billed, 0);
    EXPECT_EQ(mem::GetOrdinaryRemoteLiveBytes(), 0U);
}

TEST(UbJoinSpillDeathTest, SixGiBPoolFullOuterHeldReclaimDoesNotChargeTaskPool)
{
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
    ASSERT_EXIT(
        {
            std::signal(SIGALRM, SIG_DFL);
            alarm(60);
            auto provider = std::make_shared<omniruntime::test::ubspill::TestBlockProvider>();
            mem::ResetRemoteLeasePoolForTest();
            mem::SetUbBlockBackendModeForTest(mem::UbBlockBackendMode::DynamicShmem);
            mem::SetUbBlockProviderForTest(provider);
            mem::ConfigureTaskUbPool(POOL_LIMIT);
            CheckFullOuterHeldReclaimWithZeroHeadroom();
            mem::ClearIdleRemoteSpill();
            EXPECT_EQ(provider->liveBlocks.load(), 0);
            EXPECT_TRUE(mem::FinalizeRemoteMemory());
            mem::ResetRemoteLeasePoolForTest();
            const auto* result = ::testing::UnitTest::GetInstance()->current_test_info()->result();
            for (int i = 0; i < result->total_part_count(); ++i) {
                const auto& part = result->GetTestPartResult(i);
                if (part.failed())
                    std::fprintf(stderr, "line %d: %s\n", part.line_number(), part.message());
            }
            _exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

void CheckDeferredPathAHeldReclaim()
{
    JoinBudget listener;
    {
        mem::OmniTaskMemoryPool task(&listener);
        const auto spillPath = std::filesystem::temp_directory_path().string();
        const DataTypes types({LongType(), VarcharType()});
        int32_t keyCol = 0;
        int32_t outCol = 1;
        JoinSubPartitionConfig cfg{4, 0, 0};
        auto state = std::make_shared<JoinSpillState>(spillPath, types, types, cfg.numSubPartitions);
        state->SetHandoffSessionEnabled(true);
        auto spillCfg = std::make_shared<SparkSpillConfig>(spillPath, POOL_LIMIT, INT32_MAX);

        std::unique_ptr<HashBuilderOperatorFactory> builder(
            HashBuilderOperatorFactory::CreateHashBuilderOperatorFactory(OMNI_JOIN_TYPE_FULL, OMNI_BUILD_RIGHT, types,
                                                                         &keyCol, 1, 1));
        builder->SetJoinSpillSubPartitionPolicy(true, 0, cfg, true, false, 10);
        builder->SetSpillConfig(spillCfg);
        builder->SetJoinSpillState(state);
        std::unique_ptr<HashBuilderOperator, DeleteJoinOp> build(
            static_cast<HashBuilderOperator*>(builder->CreateOperator(&task)));

        const DataTypes buildOut({VarcharType()});
        std::unique_ptr<LookupJoinOperatorFactory> lookup(LookupJoinOperatorFactory::CreateLookupJoinOperatorFactory(
            types, &outCol, 1, &keyCol, 1, &outCol, 1, buildOut, reinterpret_cast<int64_t>(builder.get()), nullptr,
            true, nullptr));
        lookup->SetJoinSpillPolicy(true, cfg, true);
        lookup->SetJoinSpillState(state);
        std::unique_ptr<LookupJoinOperator, DeleteJoinOp> probe(
            static_cast<LookupJoinOperator*>(lookup->CreateOperator(&task)));
        build->setUbBorrowEnabled(true);
        probe->setUbBorrowEnabled(true);
        probe->setNoMoreInput(false);

        auto makeStrBatch = [&](const std::vector<std::pair<int64_t, std::string_view>>& rows) {
            UniqueVecBatch batch(new VectorBatch(static_cast<int32_t>(rows.size())));
            auto* k = new Vector<int64_t>(static_cast<int32_t>(rows.size()), &task);
            auto* v = new Strings(static_cast<int32_t>(rows.size()), &task);
            for (size_t i = 0; i < rows.size(); ++i) {
                k->SetValue(static_cast<int32_t>(i), rows[i].first);
                v->SetValue(static_cast<int32_t>(i), rows[i].second);
            }
            batch->Append(k);
            batch->Append(v);
            return batch.release();
        };

        auto bucketOf = [&](int64_t key) -> uint32_t {
            return static_cast<uint32_t>(static_cast<uint64_t>(HashUtil::HashValue(key)) & 3U);
        };
        std::vector<std::pair<int64_t, std::string_view>> buildRows;
        std::vector<std::pair<int64_t, std::string_view>> probeRows;
        int64_t hitKey = -1;
        // Deliberately leave bucket 3 empty on the Build side so Probe misses into bucket 3
        // hit lookup_join.cpp empty-bucket null-padding (ConstructBuildVarcharColumn).
        for (int64_t i = 0; buildRows.size() < 2048; ++i) {
            if (bucketOf(i) != 3U) {
                buildRows.emplace_back(i, "b");
                if (hitKey < 0) {
                    hitKey = i;
                }
            }
        }
        int64_t emptyMiss1 = -1;
        int64_t emptyMiss2 = -1;
        for (int64_t k = 100000; emptyMiss2 < 0; ++k) {
            if (bucketOf(k) == 3U) {
                if (emptyMiss1 < 0)
                    emptyMiss1 = k;
                else
                    emptyMiss2 = k;
            }
        }
        probeRows.emplace_back(emptyMiss1, "miss1");
        probeRows.emplace_back(hitKey, "hit1");
        probeRows.emplace_back(emptyMiss2, "miss2");

        SpillJoin::Input(build.get(), makeStrBatch(buildRows));
        task.releaseUnusedReservation();
        // Force relocation of the string body before the held-table flush.
        listener.localLimit = listener.billed;
        build->noMoreInput();
        VectorBatch* unused = nullptr;
        SpillJoin::Output(build.get(), &unused);
        ASSERT_EQ(unused, nullptr);
        ASSERT_EQ(build->stats().ubBorrowedBytes - build->stats().ubBeforeReclaimBytes,
                  sizeof(LargeStringBuffer) + INITIAL_STRING_SIZE);

        // Hold curInputBatch in probe before calling GetOutput, then force zero-headroom reclaim.
        listener.localLimit = INT64_MAX;
        SpillJoin::Input(probe.get(), makeStrBatch(probeRows));
        ASSERT_EQ(state->TableInHand().kind, JoinSpillTableInHandKind::FullTable);
        ASSERT_GT(probe->reclaimableBytes(), 0U);
        task.releaseUnusedReservation();
        listener.localLimit = listener.billed;
        const int denialsBefore = listener.denials;
        const int64_t poolBefore = task.currentBytes();
        const int64_t freed = task.reclaim(8LL << 20);
        EXPECT_EQ(listener.denials, denialsBefore);
        EXPECT_GT(freed, 0);
        EXPECT_EQ(poolBefore - task.currentBytes(), freed);
        listener.billed -= freed;
        // Bucket 3 must be absent from spilled build partitions (empty bucket verified).
        const auto spilledIds = state->SpillPartitionIds();
        EXPECT_EQ(std::count(spilledIds.begin(), spilledIds.end(), 3U), 0);
        // Probe must have deferred Path A null-pad materialization out of reclaim().
        EXPECT_EQ(probe->stats().spilledRows, 0U);
        EXPECT_EQ(state->TableInHand().kind, JoinSpillTableInHandKind::None);

        // Subsequent GetOutput materializes the deferred curInputBatch cleanly.
        listener.localLimit = INT64_MAX;
        probe->noMoreInput();
        std::vector<std::pair<std::string, std::string>> results;
        for (int i = 0; i < 1000 && !(build->isFinished() && probe->isFinished()); ++i) {
            VectorBatch* out = nullptr;
            SpillJoin::Output(build.get(), &out);
            ASSERT_EQ(out, nullptr);
            SpillJoin::Output(probe.get(), &out);
            UniqueVecBatch batch(out);
            if (!batch) {
                continue;
            }
            for (int32_t r = 0; r < batch->GetRowCount(); ++r) {
                std::string p =
                    batch->Get(0)->IsNull(r) ? "NULL" : std::string(static_cast<Strings*>(batch->Get(0))->GetValue(r));
                std::string b =
                    batch->Get(1)->IsNull(r) ? "NULL" : std::string(static_cast<Strings*>(batch->Get(1))->GetValue(r));
                results.emplace_back(std::move(p), std::move(b));
            }
        }
        ASSERT_TRUE(build->isFinished());
        ASSERT_TRUE(probe->isFinished());
        EXPECT_GT(probe->stats().spilledRows, 0U);
        EXPECT_EQ(std::count(results.begin(), results.end(), std::make_pair(std::string("miss1"), std::string("NULL"))),
                  1);
        EXPECT_EQ(std::count(results.begin(), results.end(), std::make_pair(std::string("miss2"), std::string("NULL"))),
                  1);
        EXPECT_EQ(std::count(results.begin(), results.end(), std::make_pair(std::string("hit1"), std::string("b"))), 1);
        EXPECT_EQ(results.size(), 2050U);

        // Destroy operators before task pool dtor and verify zero balance beforehand.
        probe.reset();
        build.reset();
        lookup.reset();
        builder.reset();
        state.reset();
        task.releaseUnusedReservation();
        EXPECT_EQ(task.currentBytes(), 0);
        EXPECT_EQ(task.reservedBytes(), 0);
        EXPECT_EQ(listener.billed, 0);
    }
    EXPECT_EQ(mem::GetOrdinaryRemoteLiveBytes(), 0U);
}

void CheckRestoreSmallTableAndMultiBatchFlags(JoinType joinKind)
{
    SCOPED_TRACE(::testing::Message() << "restore_small joinKind=" << static_cast<int>(joinKind));
    JoinBudget listener;
    {
        SpillJoin task(joinKind, {true}, false, DataTypes({LongType(), LongType()}), {0}, &listener, true);
        Rows build;
        Rows first;
        Rows second;
        Rows expected;
        for (int64_t key = 0; key < 128; ++key) {
            build.emplace_back(key, key + 1000);
            first.emplace_back(key, key);
            expected.emplace_back(key, key + 1000);
            if (key % 2 == 0) {
                second.emplace_back(key, key + 2000);
                expected.emplace_back(key + 2000, key + 1000);
            }
        }
        build.emplace_back(999, 1999);
        expected.emplace_back(-1, 1999);
        if (joinKind == OMNI_JOIN_TYPE_FULL) {
            first.emplace_back(88888, 77777);
            expected.emplace_back(77777, -1);
        }

        // Multi-batch build to cover multi-batch visited flag append during held reclaim.
        Rows buildPart1(build.begin(), build.begin() + 64);
        Rows buildPart2(build.begin() + 64, build.end());
        SpillJoin::Input(task.build.get(), task.Batch(buildPart1));
        SpillJoin::Input(task.build.get(), task.Batch(buildPart2));
        task.Publish();
        ASSERT_GT(task.state->SpillPartitionIds().size(), 1U);

        SpillJoin::Input(task.probe.get(), task.Batch(first));
        SpillJoin::Input(task.probe.get(), task.Batch(second));
        task.probe->noMoreInput();

        bool testedRestoreReclaim = false;
        for (int i = 0; i < 1000 && !(task.build->isFinished() && task.probe->isFinished()); ++i) {
            VectorBatch* out = nullptr;
            SpillJoin::Output(task.build.get(), &out);
            ASSERT_EQ(out, nullptr);
            SpillJoin::Output(task.probe.get(), &out);
            UniqueVecBatch batch(out);
            if (batch) {
                for (int32_t row = 0; row < batch->GetRowCount(); ++row) {
                    auto readId = [&](int col) -> int64_t {
                        return batch->Get(col)->IsNull(row) ?
                                   -1 :
                                   VectorHelper::GetFlatValue<OMNI_LONG>(batch->Get(col), row);
                    };
                    task.result.emplace_back(readId(0), readId(1));
                }
            }
            if (!testedRestoreReclaim &&
                task.state->TableInHand().kind == JoinSpillTableInHandKind::RestoreSmallTable &&
                task.probe->reclaimableBytes() > 0) {
                task.pool.releaseUnusedReservation();
                const int64_t poolBefore = task.pool.currentBytes();
                const int denialsBefore = listener.denials;
                listener.localLimit = listener.billed;
                const int64_t freed = task.pool.reclaim(8LL << 20);
                EXPECT_EQ(listener.denials, denialsBefore);
                EXPECT_GT(freed, 0);
                EXPECT_EQ(poolBefore - task.pool.currentBytes(), freed);
                listener.billed -= freed;
                EXPECT_GT(task.state->BuildDiskSpilledBytes(), 0U);
                listener.localLimit = INT64_MAX;
                testedRestoreReclaim = true;
            }
        }
        ASSERT_TRUE(testedRestoreReclaim);
        ASSERT_TRUE(task.build->isFinished());
        ASSERT_TRUE(task.probe->isFinished());
        std::sort(expected.begin(), expected.end());
        std::sort(task.result.begin(), task.result.end());
        EXPECT_EQ(task.result, expected);

        // Verify AppendVisitedFlagsToResident leaves flags->GetPool() == nullptr on multi-batch build,
        // and verify spill write failure on batch 2 leaves zero leaked pool bytes / unpublished writers.
        {
            mem::OmniTaskMemoryPool localPool(nullptr);
            const DataTypes dt({LongType(), LongType()});
            int32_t keyCol = 0;
            int32_t outCol = 1;
            JoinSubPartitionConfig cfg{4, 0, 0};
            auto buildWithHandoff = [&](std::shared_ptr<SparkSpillConfig> spillConfig, int numBatches) {
                auto spState = std::make_shared<JoinSpillState>(std::filesystem::temp_directory_path().string(), dt, dt,
                                                                cfg.numSubPartitions);
                spState->SetHandoffSessionEnabled(true);
                auto bFactory = std::unique_ptr<HashBuilderOperatorFactory>(
                    HashBuilderOperatorFactory::CreateHashBuilderOperatorFactory(joinKind, OMNI_BUILD_RIGHT, dt,
                                                                                 &keyCol, 1, 1));
                bFactory->SetJoinSpillSubPartitionPolicy(true, 0, cfg, true, false, 10);
                bFactory->SetSpillConfig(spillConfig);
                bFactory->SetJoinSpillState(spState);
                std::unique_ptr<HashBuilderOperator, DeleteJoinOp> bOp(
                    static_cast<HashBuilderOperator*>(bFactory->CreateOperator(&localPool)));

                const DataTypes buildOut({LongType()});
                auto pFactory = std::unique_ptr<LookupJoinOperatorFactory>(
                    LookupJoinOperatorFactory::CreateLookupJoinOperatorFactory(
                        dt, &outCol, 1, &keyCol, 1, &outCol, 1, buildOut, reinterpret_cast<int64_t>(bFactory.get()),
                        nullptr, true, nullptr));
                pFactory->SetJoinSpillPolicy(true, cfg, true);
                pFactory->SetJoinSpillState(spState);
                std::unique_ptr<LookupJoinOperator, DeleteJoinOp> pOp(
                    static_cast<LookupJoinOperator*>(pFactory->CreateOperator(&localPool)));

                auto makeSmallBatch = [&](int64_t baseKey) {
                    UniqueVecBatch b(new VectorBatch(32));
                    b->ResizeVectorCount(2);
                    auto* k = new Vector<int64_t>(32, &localPool);
                    auto* v = new Vector<int64_t>(32, &localPool);
                    for (int32_t r = 0; r < 32; ++r) {
                        k->SetValue(r, baseKey + r);
                        v->SetValue(r, baseKey + r + 100);
                    }
                    b->SetVector(0, k);
                    b->SetVector(1, v);
                    return b.release();
                };
                for (int bi = 0; bi < numBatches; ++bi) {
                    bOp->AddInput(makeSmallBatch(bi * 100));
                }
                bOp->noMoreInput();
                VectorBatch* unused = nullptr;
                bOp->GetOutput(&unused);
                // Apply Probe handoff so TableInHand transitions to FullTable cleanly.
                (void)pOp->IsBlocked(nullptr);
                EXPECT_EQ(spState->TableInHand().kind, JoinSpillTableInHandKind::FullTable);
                return std::tuple{std::move(spState), std::move(bFactory), std::move(bOp), std::move(pFactory),
                                  std::move(pOp)};
            };

            uint64_t singleBatchSpillBytes = 0;
            {
                auto okCfg = std::make_shared<SparkSpillConfig>(std::filesystem::temp_directory_path().string(),
                                                                POOL_LIMIT, INT32_MAX);
                auto [spState, bFactory, bOp, pFactory, pOp] = buildWithHandoff(okCfg, 1);
                auto* variants = bFactory->GetHashTablesVariants();
                spState->FlushHeldBuildTable(variants, cfg, &localPool);
                singleBatchSpillBytes = spState->BuildSpilledBytes();
                ASSERT_GT(singleBatchSpillBytes, 0U);
                ASSERT_EQ(spState->BuildSpilledRows(), 32U);
            }
            {
                auto okCfg = std::make_shared<SparkSpillConfig>(std::filesystem::temp_directory_path().string(),
                                                                POOL_LIMIT, INT32_MAX);
                auto [spState, bFactory, bOp, pFactory, pOp] = buildWithHandoff(okCfg, 2);
                auto* variants = bFactory->GetHashTablesVariants();
                std::visit(
                    [](auto& tbl) {
                        tbl.AppendVisitedFlagsToResident(0);
                        const auto& batches = tbl.GetResidentInputVecBatches(0);
                        ASSERT_EQ(batches.size(), 2U);
                        for (auto* b : batches) {
                            ASSERT_NE(b, nullptr);
                            EXPECT_EQ(b->GetVectorCount(), 3);
                            EXPECT_EQ(b->Get(2)->GetPool(), nullptr);
                        }
                    },
                    *variants);
            }
            {
                // Allow batch 0 (32 rows) to succeed and force batch 1 to exceed maxSpillBytes.
                auto capCfg = std::make_shared<SparkSpillConfig>(std::filesystem::temp_directory_path().string(),
                                                                 singleBatchSpillBytes + 32, INT32_MAX);
                auto [spState, bFactory, bOp, pFactory, pOp] = buildWithHandoff(capCfg, 2);
                auto* variants = bFactory->GetHashTablesVariants();
                bool threwExpected = false;
                try {
                    spState->FlushHeldBuildTable(variants, cfg, &localPool);
                } catch (const exception::OmniException& e) {
                    threwExpected = e.matches("JOIN_SPILL_WRITE_FAILED", "Join spill exceeded maxSpillBytes.");
                }
                EXPECT_TRUE(threwExpected);
                EXPECT_EQ(spState->BuildSpilledRows(), 32U);
                EXPECT_NE(spState->GetHandoffPhase(), JoinHandoffPhase::ProbePathA);
                EXPECT_TRUE(spState->SpillPartitionIds().empty());
            }
            EXPECT_EQ(localPool.currentBytes(), 0);
            localPool.releaseUnusedReservation();
            EXPECT_EQ(localPool.reservedBytes(), 0);
        }

        // Explicitly destroy join operators and verify task pool reaches zero BEFORE pool dtor runs.
        task.probe.reset();
        task.build.reset();
        task.lookup.reset();
        task.builder.reset();
        task.state.reset();
        EXPECT_EQ(task.pool.currentBytes(), 0);
        task.pool.releaseUnusedReservation();
        EXPECT_EQ(task.pool.reservedBytes(), 0);
        EXPECT_EQ(listener.billed, 0);
    }
    EXPECT_EQ(mem::GetOrdinaryRemoteLiveBytes(), 0U);
}

TEST(UbJoinSpillDeathTest, SixGiBPoolDeferredPathAAndRestoreReclaimInvariants)
{
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
    ASSERT_EXIT(
        {
            std::signal(SIGALRM, SIG_DFL);
            alarm(60);
            auto provider = std::make_shared<omniruntime::test::ubspill::TestBlockProvider>();
            mem::ResetRemoteLeasePoolForTest();
            mem::SetUbBlockBackendModeForTest(mem::UbBlockBackendMode::DynamicShmem);
            mem::SetUbBlockProviderForTest(provider);
            mem::ConfigureTaskUbPool(POOL_LIMIT);
            CheckDeferredPathAHeldReclaim();
            CheckRestoreSmallTableAndMultiBatchFlags(OMNI_JOIN_TYPE_FULL);
            CheckRestoreSmallTableAndMultiBatchFlags(OMNI_JOIN_TYPE_RIGHT);
            mem::ClearIdleRemoteSpill();
            EXPECT_EQ(provider->liveBlocks.load(), 0);
            EXPECT_TRUE(mem::FinalizeRemoteMemory());
            mem::ResetRemoteLeasePoolForTest();
            const auto* result = ::testing::UnitTest::GetInstance()->current_test_info()->result();
            for (int i = 0; i < result->total_part_count(); ++i) {
                const auto& part = result->GetTestPartResult(i);
                if (part.failed())
                    std::fprintf(stderr, "line %d: %s\n", part.line_number(), part.message());
            }
            _exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

void CheckPlannerInnerLookupJoinDualDonorReclaim(JoinType joinType)
{
    auto pattern = (std::filesystem::temp_directory_path() / "omni-ub-join-reclaim-XXXXXX").string();
    ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
    const std::string spillDir = pattern;
    struct DirCleanup {
        std::string dir;
        ~DirCleanup()
        {
            if (!dir.empty()) {
                std::filesystem::remove_all(dir);
            }
        }
    } cleanup{spillDir};

    class FakeLocalDonor final : public SpillableOperator {
    public:
        FakeLocalDonor(mem::OmniTaskMemoryPool* pool, int64_t targetBytes)
            : pool_(pool),
              held_(std::make_unique<Vector<int64_t>>(
                  static_cast<int32_t>((targetBytes + static_cast<int64_t>(sizeof(int64_t)) - 1) /
                                       static_cast<int64_t>(sizeof(int64_t))),
                  pool))
        {
        }

        uint64_t reclaimableBytes() const override
        {
            return held_ ? static_cast<uint64_t>(held_->GetSize()) * sizeof(int64_t) : 0U;
        }

        int64_t reclaim(int64_t targetBytes) override
        {
            if (targetBytes <= 0 || !held_) {
                return 0;
            }
            ++reclaimCalls;
            const int64_t before = pool_->currentBytes();
            held_.reset();
            return std::max<int64_t>(0, before - pool_->currentBytes());
        }

        bool isInNonReclaimableSection() const noexcept override
        {
            return false;
        }
        Operator* operatorBase() noexcept override
        {
            return nullptr;
        }
        const char* reclaimableName() const noexcept override
        {
            return "FakeLocalDonor";
        }

        int reclaimCalls = 0;

    private:
        mem::OmniTaskMemoryPool* pool_;
        std::unique_ptr<Vector<int64_t>> held_;
    };

    {
        JoinBudget listener;
        mem::OmniTaskMemoryPool task(&listener);
        auto types = std::make_shared<DataTypes>(std::vector<DataTypePtr>{LongType(), VarcharType()});
        auto left = std::make_shared<const ValueStreamNode>("left", types, nullptr);
        auto right = std::make_shared<const ValueStreamNode>("right", types, nullptr);
        expressions::FieldExpr leftKey(0, LongType()), rightKey(0, LongType());
        auto join = std::make_shared<const HashJoinNode>(
            "join", joinType, BuildSide::OMNI_BUILD_RIGHT, false, true, std::vector<ExprPtr>{&leftKey},
            std::vector<ExprPtr>{&rightKey}, nullptr, left, right, types, types, std::vector<ExprPtr>{}, false);
        using Q = config::QueryConfig;
        const Q query(std::unordered_map<std::string, std::string>{{Q::kSpillEnabled, "true"},
                                                                   {Q::kJoinSpillEnabled, "true"},
                                                                   {Q::kSpillNumPartitionBits, "2"},
                                                                   {Q::KSpillDir, spillDir},
                                                                   {"spark.omni.ub.pool.size", "6g"},
                                                                   {"spark.omni.ub.borrow.operators", "hashjoin"},
                                                                   {"spark.omni.ub.spill.operators", ""}});
        std::vector<std::shared_ptr<compute::OmniDriver>> drivers;
        compute::LocalPlanner::plan(PlanFragment(join), &drivers, query, nullptr, &task);
        ASSERT_EQ(drivers.size(), 2U);

        Operator* buildOp = nullptr;
        Operator* outerProbeOp = nullptr;
        LookupJoinOperator* innerProbe = nullptr;
        for (auto& driver : drivers) {
            Operator* op = driver->operators()->back().get();
            if (dynamic_cast<HashBuilderOperator*>(op) != nullptr) {
                buildOp = op;
            } else if (auto* wrapper = dynamic_cast<LookupJoinWrapperOperator*>(op)) {
                outerProbeOp = wrapper;
                ASSERT_NE(wrapper->GetLookupJoinWithExprOperator(), nullptr);
                innerProbe = wrapper->GetLookupJoinWithExprOperator()->GetLookupJoinOperator();
            } else if (auto* expr = dynamic_cast<LookupJoinWithExprOperator*>(op)) {
                outerProbeOp = expr;
                innerProbe = expr->GetLookupJoinOperator();
            }
        }
        ASSERT_NE(buildOp, nullptr);
        ASSERT_NE(outerProbeOp, nullptr);
        ASSERT_NE(innerProbe, nullptr);
        ASSERT_TRUE(buildOp->ubBorrowEnabled());
        ASSERT_TRUE(outerProbeOp->ubBorrowEnabled());
        ASSERT_TRUE(innerProbe->ubBorrowEnabled());

        buildOp->setNoMoreInput(false);
        outerProbeOp->setNoMoreInput(false);

        // Feed a wide-string build batch and freeze local headroom before EOB so
        // TryBuildLocalIndex relocates the varchar buffer to ordinary remote UB.
        UniqueVecBatch buildBatch(new VectorBatch(2048));
        auto* keys = new Vector<int64_t>(2048, &task);
        auto* payload = new Strings(2048, &task);
        for (int32_t i = 0; i < 2048; ++i) {
            keys->SetValue(i, static_cast<int64_t>(i));
            payload->SetValue(i, "payload");
        }
        buildBatch->Append(keys);
        buildBatch->Append(payload);

        SpillJoin::Input(buildOp, buildBatch.release());
        task.releaseUnusedReservation();
        listener.localLimit = listener.billed;
        buildOp->noMoreInput();
        VectorBatch* unused = nullptr;
        SpillJoin::Output(buildOp, &unused);
        ASSERT_EQ(unused, nullptr);
        ASSERT_GE(buildOp->stats().ubBorrowedBytes - buildOp->stats().ubBeforeReclaimBytes,
                  static_cast<uint64_t>(INITIAL_STRING_SIZE));

        listener.localLimit = INT64_MAX;
        (void)outerProbeOp->IsBlocked(nullptr);
        const uint64_t adjusted = innerProbe->reclaimableBytes();
        ASSERT_GT(adjusted, 0U);
        innerProbe->setUbBorrowEnabled(false);
        const uint64_t inflated = innerProbe->reclaimableBytes();
        innerProbe->setUbBorrowEnabled(true);
        ASSERT_GT(inflated, adjusted);
        ASSERT_GE(inflated - adjusted, static_cast<uint64_t>(INITIAL_STRING_SIZE));

        // Choose adjusted < target < inflated < localDonorBytes.
        // Without the fix, the pool picks SHJ (inflated >= target and < localDonorBytes),
        // flushes the held build table for only <= adjusted local bytes, and then spills
        // the second donor anyway. With the fix, SHJ reports adjusted < target so the pool
        // selects FakeLocalDonor directly and leaves SHJ intact.
        const int64_t target = static_cast<int64_t>(adjusted + (inflated - adjusted) / 2);
        const int64_t localDonorBytes = static_cast<int64_t>(inflated) + (256LL << 10);
        FakeLocalDonor fakeDonor(&task, localDonorBytes);
        task.registerSpillable(&fakeDonor);

        const int64_t freed = task.reclaim(target);
        listener.billed -= freed;
        task.unregisterSpillable(&fakeDonor);

        EXPECT_GE(freed, target);
        EXPECT_EQ(fakeDonor.reclaimCalls, 1);
        EXPECT_EQ(innerProbe->reclaimableBytes(), adjusted);
        EXPECT_EQ(outerProbeOp->stats().spilledRows, 0U);

        for (auto& driver : drivers)
            driver->close();
        drivers.clear();
        EXPECT_EQ(task.currentBytes(), 0);
        task.releaseUnusedReservation();
        EXPECT_EQ(task.reservedBytes(), 0);
        EXPECT_EQ(listener.billed, 0);
    }
    EXPECT_EQ(mem::GetOrdinaryRemoteLiveBytes(), 0U);
}

TEST(UbJoinSpillDeathTest, PlannerInnerLookupJoinDeductsRelocatedUbBytesDuringDualDonorReclaim)
{
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
    ASSERT_EXIT(
        {
            std::signal(SIGALRM, SIG_DFL);
            alarm(60);
            auto provider = std::make_shared<omniruntime::test::ubspill::TestBlockProvider>();
            mem::ResetRemoteLeasePoolForTest();
            mem::SetUbBlockBackendModeForTest(mem::UbBlockBackendMode::DynamicShmem);
            mem::SetUbBlockProviderForTest(provider);
            mem::ConfigureTaskUbPool(POOL_LIMIT);
            CheckPlannerInnerLookupJoinDualDonorReclaim(OMNI_JOIN_TYPE_INNER);
            CheckPlannerInnerLookupJoinDualDonorReclaim(OMNI_JOIN_TYPE_FULL);
            mem::ClearIdleRemoteSpill();
            EXPECT_EQ(provider->liveBlocks.load(), 0);
            EXPECT_TRUE(mem::FinalizeRemoteMemory());
            mem::ResetRemoteLeasePoolForTest();
            const auto* result = ::testing::UnitTest::GetInstance()->current_test_info()->result();
            for (int i = 0; i < result->total_part_count(); ++i) {
                const auto& part = result->GetTestPartResult(i);
                if (part.failed())
                    std::fprintf(stderr, "line %d: %s\n", part.line_number(), part.message());
            }
            _exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

TEST(UbJoinSpillDeathTest, TryBuildLocalIndexFallsBackFromSparseArrayToNormalTable)
{
    RunInDeathChild(60, [] {
        auto provider = std::make_shared<omniruntime::test::ubspill::TestBlockProvider>();
        mem::ResetRemoteLeasePoolForTest();
        mem::SetUbBlockBackendModeForTest(mem::UbBlockBackendMode::DynamicShmem);
        mem::SetUbBlockProviderForTest(provider);
        mem::ConfigureTaskUbPool(POOL_LIMIT);

        // 1024 rows with sparse range [0, 16304] (within 8x of 2048): ArrayTable ~143 KiB vs NormalTable ~34 KiB.
        auto makeSparseRows = [] {
            Rows rows;
            rows.reserve(1024);
            for (int64_t i = 0; i < 1020; ++i)
                rows.emplace_back(i * 16, i);
            rows.emplace_back(0, 2000);  // duplicate key 0
            rows.emplace_back(16, 2001); // duplicate key 16
            rows.emplace_back(-1, 2002); // NULL key
            rows.emplace_back(-1, 2003); // NULL key
            return rows;
        };
        using Map = JoinHashMap<int64_t, RowRefList*>;
        const int64_t normalBytes = Map::EstimateInitSlotsBytes(2048);
        using Slot = DefaultArrayMap<RowRefList>::Slot;
        const int64_t arrayBytes =
            16305 * static_cast<int64_t>(sizeof(Slot) + sizeof(bool)) + static_cast<int64_t>(sizeof(Slot));
        ASSERT_GT(arrayBytes, normalBytes + 32768);

        for (const JoinType kind : {OMNI_JOIN_TYPE_INNER, OMNI_JOIN_TYPE_FULL}) {
            SCOPED_TRACE(kind);
            // 1. ArrayTable denied, NormalHashTable fits -> builds locally without spilling.
            {
                JoinBudget listener;
                {
                    SpillJoin task(kind, {true}, false, DataTypes({LongType(), LongType()}), {0}, &listener, false);
                    task.Input(task.build.get(), task.Batch(makeSparseRows()));
                    task.pool.releaseUnusedReservation();
                    listener.localLimit = listener.billed + normalBytes + 4096;
                    task.build->noMoreInput();
                    VectorBatch* unused = nullptr;
                    task.Output(task.build.get(), &unused);
                    ASSERT_EQ(unused, nullptr);
                    EXPECT_EQ(task.state->BuildSpilledRows(), 0U);
                    EXPECT_EQ(task.state->GetHandoffPhase(), JoinHandoffPhase::RestoreRound);
                    // Prove ArrayTable was attempted first and then fell back to NormalHashTable.
                    ASSERT_GE(listener.localIndexRequests.size(), 2U);
                    EXPECT_EQ(listener.localIndexRequests.front(), arrayBytes);
                    EXPECT_NE(
                        std::find(listener.localIndexRequests.begin(), listener.localIndexRequests.end(), normalBytes),
                        listener.localIndexRequests.end());
                    std::visit(
                        [&](auto& table) {
                            EXPECT_EQ(table.GetHashTableTypes(0), HashTableImplementationType::NORMAL_HASH_TABLE);
                            EXPECT_EQ(table.GetArrayTable(0), nullptr);
                            EXPECT_NE(table.GetHashTable(0), nullptr);
                        },
                        *task.builder->GetHashTablesVariants());

                    listener.localLimit = INT64_MAX;
                    task.Input(task.probe.get(), task.Batch({{0, 10}, {16, 11}, {999999, 12}, {-1, 13}}));
                    if (kind == OMNI_JOIN_TYPE_INNER) {
                        task.Drain();
                        EXPECT_EQ(task.result, Rows({{10, 0}, {10, 2000}, {11, 1}, {11, 2001}}));
                    } else {
                        // Full-table handoff (zero spill): LookupJoin emits matched & unmatched probe rows,
                        // and LookupOuterJoin emits unmatched build rows (including NULL build keys).
                        task.probe->noMoreInput();
                        auto collectRows = [&](Operator* op) {
                            for (int step = 0; step < 100 && !op->isFinished(); ++step) {
                                VectorBatch* out = nullptr;
                                task.Output(op, &out);
                                UniqueVecBatch batch(out);
                                if (!batch)
                                    continue;
                                for (int32_t r = 0; r < batch->GetRowCount(); ++r) {
                                    auto readId = [&](int col) -> int64_t {
                                        return batch->Get(col)->IsNull(r) ?
                                                   -1 :
                                                   VectorHelper::GetFlatValue<OMNI_LONG>(batch->Get(col), r);
                                    };
                                    task.result.emplace_back(readId(0), readId(1));
                                }
                            }
                            ASSERT_TRUE(op->isFinished());
                        };
                        collectRows(task.probe.get());
                        int32_t idCol = 1;
                        DataTypes probeTypes({LongType(), LongType()});
                        DataTypes buildOutTypes({LongType()});
                        std::unique_ptr<LookupOuterJoinOperatorFactory> outerFactory(
                            LookupOuterJoinOperatorFactory::CreateLookupOuterJoinOperatorFactory(
                                probeTypes, &idCol, 1, &idCol, buildOutTypes,
                                reinterpret_cast<int64_t>(task.builder.get())));
                        std::unique_ptr<Operator, DeleteJoinOp> outer(outerFactory->CreateOperator(&task.pool));
                        outer->noMoreInput();
                        collectRows(outer.get());
                        std::sort(task.result.begin(), task.result.end());
                        EXPECT_EQ(task.result.size(), 4U + 2U + 1018U + 2U);
                        EXPECT_TRUE(std::binary_search(task.result.begin(), task.result.end(),
                                                       std::make_pair(int64_t{10}, int64_t{2000})));
                        EXPECT_TRUE(std::binary_search(task.result.begin(), task.result.end(),
                                                       std::make_pair(int64_t{13}, int64_t{-1})));
                        EXPECT_TRUE(std::binary_search(task.result.begin(), task.result.end(),
                                                       std::make_pair(int64_t{-1}, int64_t{2002})));
                        EXPECT_TRUE(std::binary_search(task.result.begin(), task.result.end(),
                                                       std::make_pair(int64_t{-1}, int64_t{2003})));
                    }
                }
                EXPECT_EQ(listener.billed, 0);
            }

            // 2. Both ArrayTable and NormalHashTable denied -> returns false and cleanly refunds.
            {
                JoinBudget listener;
                {
                    SpillJoin task(kind, {true}, false, DataTypes({LongType(), LongType()}), {0}, &listener, false);
                    task.Input(task.build.get(), task.Batch(makeSparseRows()));
                    task.pool.releaseUnusedReservation();
                    const int64_t before = task.pool.currentBytes();
                    listener.localLimit = listener.billed;
                    const auto held = mem::ReserveUbBroadcastBytes(POOL_LIMIT);
                    {
                        ActiveOperatorCallSection active(task.build.get(), "GetOutput");
                        std::visit(
                            [&](auto& table) {
                                EXPECT_FALSE(table.TryBuildLocalIndex());
                                EXPECT_EQ(table.GetHashTable(0), nullptr);
                                EXPECT_EQ(table.GetArrayTable(0), nullptr);
                                EXPECT_EQ(table.EstimateArenaBytes(), 0U);
                            },
                            *task.builder->GetHashTablesVariants());
                    }
                    mem::ReleaseUbBroadcastBytes(held);
                    // Prove both ArrayTable and fallback NormalHashTable were attempted and cleanly refunded.
                    ASSERT_GE(listener.localIndexRequests.size(), 2U);
                    EXPECT_EQ(listener.localIndexRequests.front(), arrayBytes);
                    EXPECT_NE(
                        std::find(listener.localIndexRequests.begin(), listener.localIndexRequests.end(), normalBytes),
                        listener.localIndexRequests.end());
                    EXPECT_EQ(task.pool.currentBytes(), before);
                    EXPECT_EQ(listener.billed, before);
                }
                EXPECT_EQ(listener.billed, 0);
            }

            // 3. ArrayTable creation succeeds, arena insert denied -> rolls back without falling back to NormalTable.
            {
                JoinBudget listener;
                {
                    SpillJoin task(kind, {true}, false, DataTypes({LongType(), LongType()}), {0}, &listener, false);
                    task.Input(task.build.get(), task.Batch(makeSparseRows()));
                    task.pool.releaseUnusedReservation();
                    const int64_t before = task.pool.currentBytes();
                    listener.localLimit = listener.billed + arrayBytes + 4096;
                    const auto held = mem::ReserveUbBroadcastBytes(POOL_LIMIT);
                    {
                        ActiveOperatorCallSection active(task.build.get(), "GetOutput");
                        std::visit(
                            [&](auto& table) {
                                EXPECT_FALSE(table.TryBuildLocalIndex());
                                EXPECT_EQ(table.GetHashTable(0), nullptr);
                                EXPECT_EQ(table.GetArrayTable(0), nullptr);
                                EXPECT_EQ(table.EstimateArenaBytes(), 0U);
                            },
                            *task.builder->GetHashTablesVariants());
                    }
                    mem::ReleaseUbBroadcastBytes(held);
                    // Prove ArrayTable was attempted and insertion denial did NOT fall back to NormalHashTable.
                    ASSERT_FALSE(listener.localIndexRequests.empty());
                    EXPECT_EQ(listener.localIndexRequests.front(), arrayBytes);
                    EXPECT_EQ(
                        std::find(listener.localIndexRequests.begin(), listener.localIndexRequests.end(), normalBytes),
                        listener.localIndexRequests.end());
                    EXPECT_EQ(task.pool.currentBytes(), before);
                    EXPECT_EQ(listener.billed, before);
                }
                EXPECT_EQ(listener.billed, 0);
            }
        }

        mem::ClearIdleRemoteSpill();
        EXPECT_EQ(provider->liveBlocks.load(), 0);
        EXPECT_TRUE(mem::FinalizeRemoteMemory());
        mem::ResetRemoteLeasePoolForTest();
    });
}

TEST(UbJoinSpillDeathTest, LocalReclaimableBytesExcludesUbOnBuildDistinctAndRestore)
{
    RunInDeathChild(60, [] {
        auto provider = std::make_shared<omniruntime::test::ubspill::TestBlockProvider>();
        mem::ResetRemoteLeasePoolForTest();
        mem::SetUbBlockBackendModeForTest(mem::UbBlockBackendMode::DynamicShmem);
        mem::SetUbBlockProviderForTest(provider);
        mem::ConfigureTaskUbPool(POOL_LIMIT);

        // 1. HashBuilder distinct: all-UB batch must still advertise an independent local incremental table,
        //    whereas all-UB batch + UB incremental table reports 0 local reclaimable bytes.
        constexpr int64_t kReserveUnit = 8LL << 20;
        constexpr int64_t kMetaMargin = 1024;
        for (const bool ubTable : {false, true}) {
            SCOPED_TRACE(ubTable);
            JoinBudget listener;
            {
                SpillJoin task(OMNI_JOIN_TYPE_LEFT_SEMI, {true}, /*distinct=*/true, DataTypes({LongType(), LongType()}),
                               {0}, &listener, false);
                constexpr int32_t kRows = 16384;
                task.pool.releaseUnusedReservation();
                ASSERT_TRUE(task.pool.maybeReserve(1));
                task.pool.AddMemory(kReserveUnit - kMetaMargin);
                listener.localLimit = listener.billed;
                UniqueVecBatch ubBatch(new VectorBatch(kRows));
                {
                    ActiveOperatorCallSection active(task.build.get(), "AddInput", "HashBuilderOperator", true);
                    auto* keys = new Vector<int64_t>(kRows, &task.pool);
                    auto* vals = new Vector<int64_t>(kRows, &task.pool);
                    for (int32_t i = 0; i < kRows; ++i) {
                        keys->SetValue(i, i + 1);
                        vals->SetValue(i, i);
                    }
                    ASSERT_TRUE(mem::detail::IsOrdinaryAllocation(keys->GetValuesBuffer()));
                    ASSERT_TRUE(mem::detail::IsOrdinaryAllocation(vals->GetValuesBuffer()));
                    ASSERT_TRUE(mem::detail::IsOrdinaryAllocation(keys->GetNullsBuffer()->GetNulls()));
                    ASSERT_TRUE(mem::detail::IsOrdinaryAllocation(vals->GetNullsBuffer()->GetNulls()));
                    ubBatch->Append(keys);
                    ubBatch->Append(vals);
                }
                if (!ubTable) {
                    listener.localLimit = INT64_MAX;
                    task.pool.SubMemory(kReserveUnit - kMetaMargin);
                    task.pool.releaseUnusedReservation();
                }
                task.Input(task.build.get(), ubBatch.release());
                if (ubTable) {
                    listener.localLimit = INT64_MAX;
                    task.pool.SubMemory(kReserveUnit - kMetaMargin);
                    task.pool.releaseUnusedReservation();
                }

                const uint64_t localEst = task.build->reclaimableBytes();
                task.build->setUbBorrowEnabled(false);
                const uint64_t inflated = task.build->reclaimableBytes();
                task.build->setUbBorrowEnabled(true);
                EXPECT_GT(inflated, localEst);
                if (ubTable) {
                    EXPECT_EQ(localEst, 0U);
                } else {
                    const uint64_t expectedLocalTable =
                        std::visit([](const auto& t) { return t.LocalIncrementalTableBytes(0); },
                                   *task.builder->GetHashTablesVariants());
                    EXPECT_GT(expectedLocalTable, 0U);
                    EXPECT_EQ(localEst, expectedLocalTable);
                }
            }
            EXPECT_EQ(listener.billed, 0);
        }

        // 2. LookupJoin during probeRestoreActive_: UB-backed restore table/arena/batches must not inflate
        //    local reclaimableBytes; MakeLocalIndex local table stays accounted while UB arena is excluded.
        {
            JoinBudget listener;
            {
                SpillJoin task(OMNI_JOIN_TYPE_INNER, {true}, false, DataTypes({LongType(), LongType()}), {0}, &listener,
                               /*forceSpill=*/true);
                const auto rows = LongKeysInBucketZero(task.cfg, 2048);
                task.Input(task.build.get(), task.Batch(rows));
                task.Publish();
                // Two spilled probe batches so consuming the first initializes outputBuilder and
                // stops at a real restore batch boundary with probeRestoreActive_ == true.
                task.Input(task.probe.get(), task.Batch({{rows.front().first, 1}}));
                task.Input(task.probe.get(), task.Batch({{rows.front().first, 2}}));
                task.probe->noMoreInput();
                VectorBatch* out = nullptr;
                task.Output(task.probe.get(), &out);
                ASSERT_EQ(out, nullptr);
                ASSERT_TRUE(task.state->BuildCanAdvanceRestore());
                constexpr int64_t kRestoreMargin = 2048;
                task.pool.releaseUnusedReservation();
                ASSERT_TRUE(task.pool.maybeReserve(1));
                task.pool.AddMemory(kReserveUnit - kRestoreMargin);
                listener.localLimit = listener.billed;
                // Restore build values (16 KiB/col), hash table (>=4 KiB ctrl + 64 KiB slots) and arena (>=4 KiB/chunk)
                // all borrow UB; Vector C++ headers and small nulls fit inside kRestoreMargin.
                task.Output(task.build.get(), &out);
                ASSERT_EQ(out, nullptr);
                listener.localLimit = INT64_MAX;
                task.pool.SubMemory(kReserveUnit - kRestoreMargin);
                task.pool.releaseUnusedReservation();
                // Consume the first restore probe batch so probeRestoreActive_ && outputBuilder != nullptr.
                task.Output(task.probe.get(), &out);
                UniqueVecBatch firstRestoreOut(out);
                ASSERT_NE(firstRestoreOut, nullptr);
                firstRestoreOut.reset();
                const uint64_t localRestore = task.probe->reclaimableBytes();
                task.probe->setUbBorrowEnabled(false);
                const uint64_t inflatedRestore = task.probe->reclaimableBytes();
                task.probe->setUbBorrowEnabled(true);
                EXPECT_GT(inflatedRestore, 64ULL << 10);
                EXPECT_LT(localRestore, inflatedRestore);
                // UB table, UB arena, and UB batch value buffers must all be excluded.
                EXPECT_LT(localRestore, inflatedRestore / 4);
                task.Drain();
            }
            EXPECT_EQ(listener.billed, 0);
        }

        // 3. MakeLocalIndex keeps local primary index accounted while excluding UB arena chunks.
        {
            JoinBudget listener;
            {
                SpillJoin task(OMNI_JOIN_TYPE_INNER, {true}, false, DataTypes({LongType(), VarcharType()}), {0},
                               &listener, false);
                constexpr int32_t kRows = 2048;
                UniqueVecBatch batch(new VectorBatch(kRows));
                auto* keys = new Vector<int64_t>(kRows, &task.pool);
                // Size payload (70 KiB) just above NormalHashTable (69,648 B) so relocating it
                // covers the local index while leaving < 4 KiB local headroom, sending arena chunks to UB.
                auto* payload = new Strings(kRows, &task.pool, 70 << 10);
                for (int32_t i = 0; i < kRows; ++i) {
                    keys->SetValue(i, i * 10000);
                    payload->SetValue(i, "local-index-payload");
                }
                batch->Append(keys);
                batch->Append(payload);
                task.Input(task.build.get(), batch.release());
                task.pool.releaseUnusedReservation();
                listener.localLimit = listener.billed;
                task.build->noMoreInput();
                VectorBatch* unused = nullptr;
                task.Output(task.build.get(), &unused);
                ASSERT_EQ(unused, nullptr);
                ASSERT_EQ(task.state->BuildSpilledRows(), 0U);
                std::visit(
                    [](const auto& table) {
                        EXPECT_GT(table.EstimateLocalHashTableBytes(), 0U);
                        EXPECT_EQ(table.EstimateLocalHashTableBytes(), table.EstimateHashTableBytes());
                        EXPECT_EQ(table.EstimateLocalArenaBytes(), 0U);
                        EXPECT_GT(table.EstimateArenaBytes(), 0U);
                    },
                    *task.builder->GetHashTablesVariants());
                listener.localLimit = INT64_MAX;
            }
            EXPECT_EQ(listener.billed, 0);
        }

        // 4a. Exact per-chunk arena accounting (local chunks[0] + UB tail chunks) against actual pool drop.
        {
            JoinBudget listener;
            {
                SpillJoin task(OMNI_JOIN_TYPE_INNER, {true}, false, DataTypes({LongType(), LongType()}), {0}, &listener,
                               false);
                constexpr int32_t kRows = 2048;
                Rows rows;
                rows.reserve(kRows);
                for (int32_t i = 0; i < kRows; ++i)
                    rows.emplace_back(i * 10000, i);
                task.Input(task.build.get(), task.Batch(rows));
                using Map = JoinHashMap<int64_t, RowRefList*>;
                const int64_t normalBytes = Map::EstimateInitSlotsBytes(4096);
                // Reserve exact local headroom for NormalHashTable + chunks[0] (4096 B),
                // so chunks[0] allocates locally and chunks[1..n] borrow UB.
                task.pool.releaseUnusedReservation();
                ASSERT_TRUE(task.pool.maybeReserve(1));
                const int64_t pad = task.pool.availableReservation() - (normalBytes + 4096);
                ASSERT_GT(pad, 0);
                task.pool.AddMemory(pad);
                listener.localLimit = listener.billed;
                task.build->noMoreInput();
                VectorBatch* unused = nullptr;
                task.Output(task.build.get(), &unused);
                ASSERT_EQ(unused, nullptr);
                listener.localLimit = INT64_MAX;
                task.pool.SubMemory(pad);
                task.pool.releaseUnusedReservation();
                ASSERT_EQ(task.state->BuildSpilledRows(), 0U);
                std::visit(
                    [&](auto& table) {
                        const uint64_t localArena = table.EstimateLocalArenaBytes();
                        EXPECT_EQ(localArena, 4096U);
                        EXPECT_GT(table.EstimateArenaBytes(), 4096U);
                        const uint64_t localTable = table.EstimateLocalHashTableBytes();
                        EXPECT_EQ(localTable, static_cast<uint64_t>(normalBytes));
                        const uint64_t localBatches =
                            EstimateLocalJoinBatchesBytes(table.GetResidentInputVecBatches(0));
                        const int64_t beforeReclaim = task.pool.currentBytes();
                        table.ReclaimBuildPartition(0);
                        const int64_t actualDrop = beforeReclaim - task.pool.currentBytes();
                        // Actual pool drop equals local table + local chunks[0] + local batch buffers (+ tiny Vector headers).
                        EXPECT_GE(actualDrop, static_cast<int64_t>(localTable + localArena + localBatches));
                        EXPECT_LE(actualDrop, static_cast<int64_t>(localTable + localArena + localBatches) + 1024);
                    },
                    *task.builder->GetHashTablesVariants());
            }
            EXPECT_EQ(listener.billed, 0);
        }

        // 4b. Opposite direction: UB chunks[0] (4096 B) + local tail chunks[1..n] on a distinct varchar build.
        {
            JoinBudget listener;
            {
                SpillJoin task(OMNI_JOIN_TYPE_LEFT_SEMI, {true}, /*distinct=*/true,
                               DataTypes({VarcharType(), LongType()}), {0}, &listener, false);
                auto makeVarcharBatch = [&](int32_t startId, int32_t count) {
                    UniqueVecBatch batch(new VectorBatch(count));
                    auto* keys = new Strings(count, &task.pool, count * 48);
                    auto* ids = new Vector<int64_t>(count, &task.pool);
                    for (int32_t i = 0; i < count; ++i) {
                        const std::string key = "k_" + std::to_string(startId + i) + "_" + std::string(32, 'x');
                        keys->SetValue(i, key);
                        ids->SetValue(i, startId + i);
                    }
                    batch->Append(keys);
                    batch->Append(ids);
                    return batch.release();
                };
                // Batch 0 (32 unique keys) allocates the initial table and chunks[0] (4096 B) on UB.
                auto* batch0 = makeVarcharBatch(0, 32);
                task.pool.releaseUnusedReservation();
                listener.localLimit = listener.billed;
                task.Input(task.build.get(), batch0);
                listener.localLimit = INT64_MAX;
                std::visit(
                    [](const auto& table) {
                        EXPECT_GT(table.EstimateArenaBytes(), 0U);
                        EXPECT_EQ(table.EstimateLocalArenaBytes(), 0U);
                        EXPECT_EQ(table.LocalIncrementalTableBytes(0), 0U);
                    },
                    *task.builder->GetHashTablesVariants());

                // Batch 1 (400 unique keys) triggers rehash and allocates tail chunks[1..n] locally.
                task.Input(task.build.get(), makeVarcharBatch(32, 400));
                std::visit(
                    [&](auto& table) {
                        const uint64_t localTable = table.EstimateLocalHashTableBytes();
                        const uint64_t localArena = table.EstimateLocalArenaBytes();
                        EXPECT_GT(localTable, 0U);
                        EXPECT_EQ(localTable, table.EstimateHashTableBytes());
                        EXPECT_GE(localArena, 8192U);
                        EXPECT_EQ(table.LocalIncrementalTableBytes(0), localTable + localArena);
                        // Only chunks[0] (4096 B) remains on UB; tail chunks and rehashed table are local.
                        EXPECT_EQ(table.IncrementalTableBytes(0) - table.LocalIncrementalTableBytes(0), 4096U);
                        const uint64_t localBatches =
                            EstimateLocalJoinBatchesBytes(table.GetResidentInputVecBatches(0));
                        const int64_t beforeReclaim = task.pool.currentBytes();
                        table.ReclaimBuildPartition(0);
                        const int64_t actualDrop = beforeReclaim - task.pool.currentBytes();
                        EXPECT_GE(actualDrop, static_cast<int64_t>(localTable + localArena + localBatches));
                        EXPECT_LE(actualDrop, static_cast<int64_t>(localTable + localArena + localBatches) + 2048);
                    },
                    *task.builder->GetHashTablesVariants());
            }
            EXPECT_EQ(listener.billed, 0);
        }

        mem::ClearIdleRemoteSpill();
        EXPECT_EQ(provider->liveBlocks.load(), 0);
        EXPECT_TRUE(mem::FinalizeRemoteMemory());
        mem::ResetRemoteLeasePoolForTest();
    });
}

} // namespace
} // namespace omniruntime::op
