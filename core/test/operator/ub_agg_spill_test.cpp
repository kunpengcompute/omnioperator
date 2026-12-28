/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: HashAgg borrowing, shared spill, state merging and partial flush.
 */
#include <algorithm>
#include <csignal>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include "operator/aggregation/group_aggregation_expr.h"
#include "operator/reclaim_context.h"
#include "ub_sort_spill_test_util.h"
#include "vector/array_vector.h"
#include "vector/map_vector.h"
#include "vector/row_vector.h"

namespace omniruntime::op {
struct HashAggResidentTestPeer {
    static size_t NewGroupCount(const HashAggregationOperator& agg)
    {
        return agg.newGroupStates.size();
    }
    static uint64_t ResidentBytes(const HashAggregationOperator& agg)
    {
        return agg.EstimateReclaimableBytes(/*localOnly=*/false);
    }
};
} // namespace omniruntime::op

namespace omniruntime::test::ubspill {
namespace {
// Spark can call back into the task before granting (or denying) the
// reservation. The capacity reclaimed through that callback is repaid once.
class AggPressureListener final : public mem::PoolListener {
public:
    bool wouldSpill(int64_t bytes) override
    {
        return bytes > localLimit - billed;
    }

    void allocationChanged(int64_t bytes) override
    {
        if (bytes > 0 && wouldSpill(bytes)) {
            if (!reclaiming) {
                reclaiming = true;
                const auto request = op::CurrentReservationRequest();
                const auto freed = pool->reclaim(billed + bytes - localLimit);
                billed -= freed;
                if (freed > 0 && request.site != nullptr &&
                    op::CurrentReclaimTraceSummary().primaryDonor == request.requestor &&
                    std::string_view(request.site) == "HashAggregationOperator::EnsureInputFits") {
                    ++inputReclaims;
                }
                reclaiming = false;
            }
            if (wouldSpill(bytes)) {
                throw mem::ReservationDenied("HashAgg task share exhausted");
            }
        }
        billed += bytes;
    }

    // Fits the first 8 MiB reservation, but not the old and new tables
    // together or a fresh rounded output reservation beside the arena.
    int64_t localLimit = 11LL << 20;
    mem::OmniTaskMemoryPool* pool = nullptr;
    int64_t billed = 0;
    int inputReclaims = 0;
    bool reclaiming = false;
};

class UbAggSpillTest : public SortedSpillTest {
protected:
    expressions::FieldExpr key{0, type::LongType()};
    expressions::FieldExpr value{1, type::LongType()};
    std::vector<ExprPtr> groups{&key};
    std::vector<std::vector<ExprPtr>> arguments{{&value}};
    std::vector<ExprPtr> filters;
    std::vector<DataTypes> results{DataTypes(std::vector<DataTypePtr>{LongType()})};
    std::vector<uint32_t> functions{OMNI_AGGREGATION_TYPE_SUM};
    std::vector<uint32_t> masks{UINT32_MAX};
    std::vector<bool> inputRaw{true};

    // Exceed the 7 * 65536 slots in the 8 MiB table. Even perfectly
    // distributed keys need both the 8 and 16 MiB arrays. Repeat the first
    // range across spill runs.
    static constexpr int32_t kRows = 16384;
    static constexpr int32_t kRanges = 29;
    static constexpr int32_t kBatches = kRanges + 1;
    static constexpr int64_t kStride = 3001;
    enum class Budget {
        Disabled,
        Available,
        Limited,
        Exhausted
    };

    OperatorPtr<HashAggregationOperator> PressureSum(mem::OmniTaskMemoryPool& task, AggregationNode::Step step,
                                                     bool borrow);
    void RunPressure(AggregationNode::Step step, Budget budget, int& firstSpill);
    void ComparePressure(AggregationNode::Step step);
    void CheckNoGrowthBatch();
    void CheckPartialDrainRoom();

    // Match the driver's call boundary. Upstream input allocation and the
    // consumer of an output batch must not inherit HashAgg's UB permission.
    static size_t AddTaskInput(HashAggregationOperator& agg, VectorBatch* data)
    {
        op::ActiveOperatorCallSection active(&agg, "AddInput", nullptr, true);
        op::Operator::NonReclaimableSection guard(&agg);
        agg.AddInput(data);
        return op::CurrentActiveOperatorCall().ub->available();
    }

    static std::unique_ptr<VectorBatch> NextTaskOutput(HashAggregationOperator& agg)
    {
        op::ActiveOperatorCallSection active(&agg, "GetOutput", nullptr, true);
        op::Operator::NonReclaimableSection guard(&agg);
        return Next(agg);
    }

    OperatorPtr<HashAggregationOperator> SingleKeySum(const std::string& dir, bool compress = false)
    {
        OperatorConfig config(SparkSpillConfig(dir, 32ULL << 20, INT32_MAX, 0.9, 65536, compress));
        config.SetUbPolicy(Query("hashagg", compress).ubPolicy(mem::UbOperator::HashAgg));
        return SingleKeySum(config);
    }

    OperatorPtr<HashAggregationOperator> SingleKeySum(OperatorConfig& config)
    {
        std::vector<uint32_t> groupBy{0};
        std::vector<std::vector<uint32_t>> columns{{1}};
        HashAggregationOperatorFactory factory(groupBy, results.front(), columns, results, results, functions, masks,
                                               inputRaw, {false}, {0}, config, AggregationNode::Step::K_SINGLE);
        EXPECT_EQ(factory.Init(), OMNI_STATUS_NORMAL);
        return Create<HashAggregationOperator>(factory);
    }
};

OperatorPtr<HashAggregationOperator> UbAggSpillTest::PressureSum(mem::OmniTaskMemoryPool& task,
                                                                 AggregationNode::Step step, bool borrow)
{
    const bool partial = step == AggregationNode::Step::K_PARTIAL;
    std::vector<uint32_t> groupBy{0};
    std::vector<std::vector<uint32_t>> columns{{1}};
    OperatorConfig native(SparkSpillConfig(path, 64ULL << 20, INT32_MAX));
    HashAggregationOperatorFactory factory(groupBy, results.front(), columns, results, results, functions, masks,
                                           {partial}, {partial}, {0}, native, step);
    if (borrow) {
        factory.SetQueryConfig(config::QueryConfig(std::unordered_map<std::string, std::string>{
            {"spark.omni.ub.pool.size", "6g"}, {"spark.omni.ub.borrow.operators", "hashagg"}}));
    }
    EXPECT_EQ(factory.Init(), OMNI_STATUS_NORMAL);
    OperatorPtr<HashAggregationOperator> agg(static_cast<HashAggregationOperator*>(factory.CreateOperator(&task)),
                                             op::Operator::DeleteOperator);
    agg->setNoMoreInput(false);
    EXPECT_EQ(agg->ubBorrowEnabled(), borrow);
    EXPECT_EQ(agg->IsStepPartials(), partial);
    return agg;
}

void UbAggSpillTest::RunPressure(AggregationNode::Step step, Budget budget, int& firstSpill)
{
    SCOPED_TRACE(static_cast<int>(budget));
    const bool partial = step == AggregationNode::Step::K_PARTIAL;
    AggPressureListener listener;
    mem::OmniTaskMemoryPool task(&listener);
    listener.pool = &task;
    mem::ResetOrdinaryRemoteStatsForTest();
    const auto attemptsBefore = provider->ordinaryAttempts.load();
    auto agg = PressureSum(task, step, budget != Budget::Disabled);

    firstSpill = kBatches + 1; // No pressure spill during input.
    for (int batch = 0; batch < kBatches; ++batch) {
        SCOPED_TRACE(batch);
        ASSERT_TRUE(agg->needsInput());
        auto data = std::make_unique<VectorBatch>(kRows);
        auto* keys = new Vector<int64_t>(kRows, &task);
        data->Append(keys);
        auto* values = new Vector<int64_t>(kRows, &task);
        data->Append(values);
        for (int row = 0; row < kRows; ++row) {
            const int id = (batch % kRanges) * kRows + row;
            keys->SetValue(row, id * kStride);
            values->SetValue(row, 1 + id % 17);
        }
        const auto priorUbBytes = agg->stats().ubBeforeReclaimBytes;
        AddTaskInput(*agg, data.release());
        ASSERT_EQ(listener.billed, std::max(task.currentBytes(), task.reservedBytes()));
        if (batch == 0) {
            EXPECT_EQ(task.ubBorrowedBytes(), 0u);
            EXPECT_EQ(mem::GetOrdinaryRemotePeakLiveBytes(), 0u);
            EXPECT_EQ(provider->ordinaryAttempts.load(), attemptsBefore);
        }
        if (firstSpill > kBatches && agg->GetDiskSpilledBytes() != 0) {
            firstSpill = batch + 1;
            EXPECT_GT(listener.inputReclaims, 0);
            EXPECT_GT(task.reclaimDiagnostics().selfSelections, 0u);
            if (budget == Budget::Limited) {
                EXPECT_GE(priorUbBytes, 8ULL << 20);
            }
        }
    }
    if (budget == Budget::Available) {
        EXPECT_GE(task.ubBorrowedBytes(), 8ULL << 20);
        EXPECT_EQ(agg->stats().ubBeforeReclaimBytes, task.ubBorrowedBytes());
        EXPECT_GE(mem::GetOrdinaryRemoteLiveBytes(), 8ULL << 20);
        EXPECT_GT(mem::GetOrdinaryLeaseBorrowed(), 0u);
        EXPECT_GT(provider->ordinaryAttempts.load(), attemptsBefore);
        EXPECT_EQ(agg->GetDiskSpilledBytes(), 0u);
        if (partial) {
            // An independent request between batches must still be able to
            // reclaim the uncapped partial table, even after it borrowed.
            const auto freed = task.reclaim(task.availableReservation() + 1);
            listener.billed -= freed;
            EXPECT_GT(freed, 0);
            EXPECT_GT(agg->GetDiskSpilledBytes(), 0u);
        }
    } else if (budget == Budget::Limited) {
        EXPECT_LE(firstSpill, kBatches);
        EXPECT_GT(agg->GetDiskSpilledBytes(), 0u);
    } else {
        EXPECT_LE(firstSpill, kBatches);
        EXPECT_EQ(task.ubBorrowedBytes(), 0u);
        EXPECT_EQ(mem::GetOrdinaryRemotePeakLiveBytes(), 0u);
    }

    agg->noMoreInput();
    std::vector<bool> seen(kRanges * kRows);
    while (!agg->isFinished()) {
        auto out = NextTaskOutput(*agg);
        ASSERT_NE(out, nullptr);
        for (int row = 0; row < out->GetRowCount(); ++row) {
            ASSERT_FALSE(out->Get(0)->IsNull(row));
            ASSERT_FALSE(out->Get(1)->IsNull(row));
            const auto k = Value(*out, 0, row);
            ASSERT_EQ(k % kStride, 0);
            const auto id = k / kStride;
            ASSERT_GE(id, 0);
            ASSERT_LT(id, kRanges * kRows);
            ASSERT_FALSE(seen[id]);
            seen[id] = true;
            ASSERT_EQ(Value(*out, 1, row), (1 + id % 17) * (id < kRows ? 2 : 1));
        }
    }
    EXPECT_EQ(std::count(seen.begin(), seen.end(), true), kRanges * kRows);
    EXPECT_EQ(agg->GetSpilledBytes(), agg->GetDiskSpilledBytes());
    if (budget == Budget::Available && !partial) {
        EXPECT_EQ(agg->GetDiskSpilledBytes(), 0u);
    }
    agg.reset();
    task.releaseAllReservation();
    EXPECT_EQ(task.currentBytes(), 0);
    EXPECT_EQ(task.reservedBytes(), 0);
    EXPECT_EQ(listener.billed, 0);
}

void UbAggSpillTest::ComparePressure(AggregationNode::Step step)
{
    SCOPED_TRACE(static_cast<int>(step));
    constexpr uint64_t kPoolBytes = 6ULL << 30;
    mem::ConfigureTaskUbPool(kPoolBytes);
    const auto firstSpill = [&](Budget budget) {
        int batch = 0;
        RunPressure(step, budget, batch);
        EXPECT_EQ(mem::GetOrdinaryRemoteLiveBytes(), 0u);
        mem::ClearIdleRemoteSpill();
        EXPECT_EQ(mem::GetOrdinaryLeaseBorrowed(), 0u);
        EXPECT_EQ(provider->liveBlocks.load(), 0);
        EXPECT_TRUE(std::filesystem::is_empty(path));
        return batch;
    };
    const int local = firstSpill(Budget::Disabled);
    const int borrowed = firstSpill(Budget::Available);
    // The first array fits. Rehash must keep it live while allocating the
    // second, so 20 MiB cannot cover the 8 + 16 MiB peak.
    const auto competing = mem::ReserveUbBroadcastBytes(kPoolBytes - (20ULL << 20));
    const int limited = firstSpill(Budget::Limited);
    mem::ReleaseUbBroadcastBytes(competing);
    // Charge the entire shared budget without allocating 6 GiB of test data.
    const auto held = mem::ReserveUbBroadcastBytes(kPoolBytes);
    const int exhausted = firstSpill(Budget::Exhausted);
    if (step == AggregationNode::Step::K_PARTIAL) {
        CheckNoGrowthBatch();
    }
    mem::ReleaseUbBroadcastBytes(held);
    EXPECT_GT(limited, local);
    EXPECT_GT(borrowed, limited);
    EXPECT_EQ(exhausted, local);
}

void UbAggSpillTest::CheckNoGrowthBatch()
{
    // The UB budget is fully occupied and the input uses the last local
    // bytes. A repeated key fits the resident table without any allocation.
    AggPressureListener listener;
    mem::OmniTaskMemoryPool task(&listener);
    listener.pool = &task;
    auto agg = PressureSum(task, AggregationNode::Step::K_PARTIAL, true);
    AddTaskInput(*agg, Pairs({{7, 1}}, &task));
    auto* duplicate = Pairs({{7, 2}}, &task);
    listener.localLimit = listener.billed;
    AddTaskInput(*agg, duplicate);
    EXPECT_EQ(task.reclaimDiagnostics().calls, 0u);
    EXPECT_EQ(task.ubBorrowedBytes(), 0u);
    EXPECT_EQ(agg->GetSpilledBytes(), 0u);
    agg->noMoreInput();
    auto out = NextTaskOutput(*agg);
    ASSERT_NE(out, nullptr);
    ASSERT_EQ(out->GetRowCount(), 1);
    EXPECT_EQ(Value(*out, 1, 0), 3);
}

void UbAggSpillTest::CheckPartialDrainRoom()
{
    // The first table uses just over 4 KiB. Allow neither the downstream
    // copy nor growth, just the copy, then both. None needs an 8 MiB grant.
    constexpr int64_t drainRoom = 8192 / 100 * 100;
    for (int limitKiB : {8, 14, 32}) {
        SCOPED_TRACE(limitKiB);
        AggPressureListener listener;
        listener.localLimit = limitKiB << 10;
        mem::OmniTaskMemoryPool task(&listener);
        listener.pool = &task;
        auto agg = PressureSum(task, AggregationNode::Step::K_PARTIAL, true);
        agg->SetPartialFlushMemory(4096, 8192);
        agg->SetPartialDrainPct(100);
        const auto ubRoom = AddTaskInput(*agg, Pairs({{7, 1}, {7, 2}}, &task));
        const bool flush = limitKiB == 8;
        EXPECT_EQ(agg->PartialGrowDenied(), flush ? 1u : 0u);
        EXPECT_EQ(agg->PartialGrowTimes(), flush ? 0u : 1u);
        ASSERT_EQ(agg->IsPartialFlushing(), flush);
        EXPECT_EQ(task.reclaimDiagnostics().calls, 0u);
        EXPECT_EQ(task.ubBorrowedBytes(), 0u); // No payload allocation after the cap check.
        if (limitKiB == 14) {
            EXPECT_GT(ubRoom, 0u);
            EXPECT_LT(ubRoom, static_cast<size_t>(drainRoom));
        } else {
            EXPECT_EQ(ubRoom, 0u);
        }
        if (!flush) {
            EXPECT_GE(task.availableReservation(), drainRoom);
            agg->noMoreInput();
        }
        auto out = NextTaskOutput(*agg);
        ASSERT_NE(out, nullptr);
        ASSERT_EQ(out->GetRowCount(), 1);
        EXPECT_EQ(Value(*out, 0, 0), 7);
        EXPECT_EQ(Value(*out, 1, 0), 3);
        EXPECT_EQ(agg->PartialFlushTimes(), flush ? 1u : 0u);
        EXPECT_EQ(agg->needsInput(), flush);
        EXPECT_EQ(agg->GetSpilledBytes(), 0u);
    }
}

TEST_F(UbAggSpillTest, OrdinaryBorrowDelaysPressureSpillForPartialAndFinal)
{
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
    ASSERT_EXIT(
        {
            std::signal(SIGALRM, SIG_DFL);
            ::alarm(120);
            ComparePressure(AggregationNode::Step::K_PARTIAL);
            ComparePressure(AggregationNode::Step::K_FINAL);
            CheckPartialDrainRoom();
            mem::ClearIdleRemoteSpill();
            EXPECT_EQ(provider->liveBlocks.load(), 0);
            std::filesystem::remove(path);
            const auto* result = ::testing::UnitTest::GetInstance()->current_test_info()->result();
            for (int i = 0; i < result->total_part_count(); ++i) {
                const auto& part = result->GetTestPartResult(i);
                if (part.failed())
                    std::fprintf(stderr, "line %d: %s\n", part.line_number(), part.message());
            }
            ::_exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

TEST_F(UbAggSpillTest, WideDistinctLeavesLocalInputRoomAndClearsNewGroups)
{
    constexpr int64_t mib = 1LL << 20;
    auto blocks = std::make_shared<TestBlockProvider>();
    mem::SetUbBlockProviderForTest(blocks);
    mem::ConfigureTaskUbPool(6ULL << 30);
    AggPressureListener listener;
    listener.localLimit = 584 * mib;
    mem::OmniTaskMemoryPool task(&listener);
    listener.pool = &task;
    task.AddMemory(574 * mib); // Account a resident sibling without allocating 574 MiB.
    DataTypes groupTypes(std::vector<DataTypePtr>{VarcharType()});
    std::vector<uint32_t> groupBy{0}, empty;
    std::vector<std::vector<uint32_t>> columns;
    std::vector<DataTypes> noTypes;
    OperatorConfig config(SparkSpillConfig(path, 64ULL << 20, INT32_MAX));
    config.SetUbPolicy({true});
    HashAggregationOperatorFactory factory(groupBy, groupTypes, columns, noTypes, noTypes, empty, empty, {}, {}, {},
                                           config, AggregationNode::Step::K_FINAL);
    ASSERT_EQ(factory.Init(), OMNI_STATUS_NORMAL);
    auto agg = Create<HashAggregationOperator>(factory, &task);
    using Strings = Vector<vec::LargeStringContainer<std::string_view>>;
    constexpr int rows = 1024;
    const std::string prefix(2048, 'w');
    for (int batch = 0; batch < 3; ++batch) {
        auto data = std::make_unique<VectorBatch>(rows);
        auto* keys = new Strings(rows, nullptr);
        data->Append(keys);
        for (int i = 0; i < rows; ++i)
            keys->SetValue(i, prefix + std::to_string(batch * rows + i));
        AddTaskInput(*agg, data.release());
        EXPECT_EQ(op::HashAggResidentTestPeer::NewGroupCount(*agg), 0U);
    }
    EXPECT_GT(task.ubBorrowedBytes(), 6 * mib);
    EXPECT_GT(op::HashAggResidentTestPeer::ResidentBytes(*agg), 0U);
    EXPECT_EQ(agg->reclaimableBytes(), 0U); // Rehashed table and arena entirely in UB.
    task.AddMemory(8 * mib);                // No active operator, as for the next shuffle input.
    EXPECT_EQ(task.reclaimDiagnostics().calls, 0U);
    task.SubMemory(8 * mib);
    task.releaseUnusedReservation();
    EXPECT_EQ(task.reclaim(1), 0);
    EXPECT_EQ(task.reclaimDiagnostics().candidateSelections, 0U);
    EXPECT_EQ(agg->GetDiskSpilledBytes(), 0U);
    listener.localLimit = 6LL << 30;
    agg->noMoreInput();
    std::set<std::string> seen;
    while (!agg->isFinished()) {
        auto out = NextTaskOutput(*agg);
        ASSERT_NE(out, nullptr);
        auto* keys = static_cast<Strings*>(out->Get(0));
        for (int i = 0; i < out->GetRowCount(); ++i) {
            EXPECT_TRUE(seen.emplace(keys->GetValue(i)).second);
        }
    }
    EXPECT_EQ(seen.size(), 3 * rows);
    agg.reset();
    task.SubMemory(574 * mib);
    task.releaseAllReservation();
    EXPECT_EQ(listener.billed, 0);
    EXPECT_EQ(task.currentBytes(), 0);
    mem::ClearIdleRemoteSpill();
    EXPECT_EQ(blocks->liveBlocks.load(), 0);
}

TEST_F(UbAggSpillTest, FixedFinalSumReclaimEstimateExcludesBorrowedGrowth)
{
    constexpr int64_t mib = 1LL << 20;
    auto blocks = std::make_shared<TestBlockProvider>();
    mem::SetUbBlockProviderForTest(blocks);
    AggPressureListener listener;
    listener.localLimit = 584 * mib;
    mem::OmniTaskMemoryPool task(&listener);
    listener.pool = &task;
    auto agg = PressureSum(task, AggregationNode::Step::K_FINAL, true);
    for (int pass = 0; pass < 3; ++pass) {
        auto data = std::make_unique<VectorBatch>(kRows);
        auto* keys = new Vector<int64_t>(kRows, nullptr);
        auto* values = new Vector<int64_t>(kRows, nullptr);
        data->Append(keys);
        data->Append(values);
        for (int i = 0; i < kRows; ++i) {
            keys->SetValue(i, (pass * kRows + i) * kStride);
            values->SetValue(i, 1);
        }
        AddTaskInput(*agg, data.release());
        if (pass == 0) {
            task.releaseUnusedReservation();
            task.AddMemory(570 * mib);
        }
    }
    EXPECT_GT(task.ubBorrowedBytes(), 0U);
    task.AddMemory(8 * mib);
    EXPECT_EQ(task.reclaimDiagnostics().calls, 0U);
    task.SubMemory(8 * mib);
    task.releaseUnusedReservation();
    const auto estimate = agg->reclaimableBytes();
    EXPECT_GT(estimate, 0U);
    EXPECT_LT(estimate, op::HashAggResidentTestPeer::ResidentBytes(*agg));
    const auto freed = task.reclaim(1);
    listener.billed -= freed;
    EXPECT_EQ(freed, estimate);
    EXPECT_GT(agg->GetDiskSpilledBytes(), 0U);
    listener.localLimit = 6LL << 30;
    agg->noMoreInput();
    int count = 0;
    while (!agg->isFinished()) {
        auto out = NextTaskOutput(*agg);
        ASSERT_NE(out, nullptr);
        for (int i = 0; i < out->GetRowCount(); ++i)
            EXPECT_EQ(Value(*out, 1, i), 1);
        count += out->GetRowCount();
    }
    EXPECT_EQ(count, 3 * kRows);
    agg.reset();
    task.SubMemory(570 * mib);
    task.releaseAllReservation();
    EXPECT_EQ(listener.billed, 0);
    EXPECT_EQ(task.currentBytes(), 0);
    mem::ClearIdleRemoteSpill();
    EXPECT_EQ(blocks->liveBlocks.load(), 0);
}

TEST_F(UbAggSpillTest, QueryAndNativePoliciesReachBothHashAggOperators)
{
    CheckPolicyModes(
        "hashagg", mem::UbOperator::HashAgg,
        [&](const OperatorConfig& native, const config::QueryConfig& query, mem::UbPolicy expected) {
            std::vector<uint32_t> groupBy{0};
            std::vector<std::vector<uint32_t>> columns{{1}};
            std::vector<int8_t> hasFilters{0};
            std::vector<bool> partial{false};
            OperatorConfig conflicting;
            conflicting.SetUbPolicy({!expected.borrow});
            HashAggregationOperatorFactory plain(groupBy, results.front(), columns, results, results, functions, masks,
                                                 inputRaw, partial, hasFilters, conflicting,
                                                 AggregationNode::Step::K_SINGLE);
            ASSERT_EQ(plain.Init(), OMNI_STATUS_NORMAL);
            ExpectPolicy(Create<HashAggregationOperator>(plain)->GetUbPolicy(), conflicting.GetUbPolicy());
            plain.SetQueryConfig(query);
            auto grouped = Create<HashAggregationOperator>(plain);
            ExpectPolicy(grouped->GetUbPolicy(), expected);
            EXPECT_EQ(grouped->ubBorrowEnabled(), expected.borrow);
            plain.SetQueryConfig(config::QueryConfig());
            ExpectPolicy(Create<HashAggregationOperator>(plain)->GetUbPolicy(), conflicting.GetUbPolicy());
            HashAggregationWithExprOperatorFactory expr(groups, 1, arguments, filters, *types, results, functions,
                                                        masks, inputRaw, partial, native);
            ExpectPolicy(Create<HashAggregationWithExprOperator>(expr)->GetUbPolicy(), expected);
            auto plan = std::make_shared<AggregationNode>("agg", groups, 1, arguments, types, results, functions,
                                                          filters, masks, inputRaw, partial, false, types, input,
                                                          AggregationNode::Step::K_SINGLE);
            std::unique_ptr<HashAggregationWithExprOperatorFactory> fromPlan(
                HashAggregationWithExprOperatorFactory::CreateAggregationWithExprOperatorFactory(plan, query));
            auto planned = Create<HashAggregationWithExprOperator>(*fromPlan);
            ExpectPolicy(planned->GetUbPolicy(), expected);
            EXPECT_EQ(planned->ubBorrowEnabled(), expected.borrow);

            HashAggregationWithExprOperatorFactory direct(groups, 1, arguments, filters, *types, results, functions,
                                                          masks, inputRaw, partial, conflicting, query);
            ExpectPolicy(Create<HashAggregationWithExprOperator>(direct)->GetUbPolicy(), expected);
        });
}

TEST_F(UbAggSpillTest, GroupedSumCombinesDuplicateAndNullKeysAcrossRuns)
{
    auto plan = std::make_shared<AggregationNode>("agg", groups, 1, arguments, types, results, functions, filters,
                                                  masks, inputRaw, std::vector<bool>{false}, false, types, input,
                                                  AggregationNode::Step::K_SINGLE);
    std::unique_ptr<HashAggregationWithExprOperatorFactory> factory(
        HashAggregationWithExprOperatorFactory::CreateAggregationWithExprOperatorFactory(plan, Query("hashagg")));
    auto agg = Create<HashAggregationWithExprOperator>(*factory);
    {
        auto* batch = Pairs({{0, 11}, {1, 1}, {2, 4}, {1, 2}});
        batch->Get(0)->SetNull(0);
        agg->AddInput(batch);
        pool()->reclaim(1);
        ASSERT_GT(agg->GetDiskSpilledBytes(), 0u);
    }
    const auto firstDisk = agg->GetDiskSpilledBytes();
    auto* batch = Pairs({{2, 5}, {0, 12}, {1, 3}});
    batch->Get(0)->SetNull(1);
    agg->AddInput(batch);
    pool()->reclaim(1);
    ASSERT_GT(agg->GetDiskSpilledBytes(), firstDisk);
    agg->AddInput(Pairs({{3, 9}, {2, 6}}));
    agg->noMoreInput();
    std::map<int64_t, int64_t> actual;
    while (!agg->isFinished()) {
        auto output = Next(*agg);
        ASSERT_NE(output, nullptr);
        ASSERT_GT(output->GetRowCount(), 0);
        for (int32_t row = 0; row < output->GetRowCount(); ++row) {
            const auto group = output->Get(0)->IsNull(row) ? -1 : Value(*output, 0, row);
            ASSERT_FALSE(output->Get(1)->IsNull(row));
            ASSERT_TRUE(actual.emplace(group, Value(*output, 1, row)).second);
        }
    }
    const std::map<int64_t, int64_t> expected{{-1, 23}, {1, 6}, {2, 15}, {3, 9}};
    EXPECT_EQ(actual, expected);
    EXPECT_EQ(agg->stats().spilledFiles, 3u);
    EXPECT_EQ(agg->stats().spilledRows, 8u);
    EXPECT_EQ(agg->stats().spilledBytes, agg->GetDiskSpilledBytes());
    EXPECT_EQ(agg->stats().diskSpilledBytes, agg->GetDiskSpilledBytes());
}

TEST_F(UbAggSpillTest, RepeatedKeyAcrossMoreRunsThanSortFanInStillProducesOneGroup)
{
    auto query = Query("hashagg", true);
    OperatorConfig config(SparkSpillConfig(path, 32ULL << 20, INT32_MAX, 0.9, 65536, true));
    std::vector<bool> partial{false};
    HashAggregationWithExprOperatorFactory factory(groups, 1, arguments, filters, *types, results, functions, masks,
                                                   inputRaw, partial, config, query);
    auto agg = Create<HashAggregationWithExprOperator>(factory);
    constexpr int32_t runs = Spiller::kDefaultMaxMergeFanIn + 1;
    for (int32_t i = 0; i < runs; ++i) {
        agg->AddInput(Pairs({{7, 1}, {7, 2}}));
        pool()->reclaim(1);
    }
    const auto originalDisk = agg->GetDiskSpilledBytes();
    ASSERT_GT(originalDisk, 0u);
    agg->noMoreInput();
    auto output = Next(*agg);
    ASSERT_NE(output, nullptr);
    ASSERT_EQ(output->GetRowCount(), 1);
    EXPECT_EQ(Value(*output, 0, 0), 7);
    EXPECT_EQ(Value(*output, 1, 0), 3 * runs);
    EXPECT_TRUE(agg->isFinished());
    EXPECT_EQ(agg->stats().spilledRows, runs);
    EXPECT_EQ(agg->stats().spilledFiles, 2u);
    EXPECT_GT(agg->stats().spilledBytes, 0u);
    EXPECT_EQ(agg->stats().diskSpilledBytes, agg->stats().spilledBytes);
    EXPECT_EQ(agg->GetSpilledBytes(), 0u);
    EXPECT_GT(agg->GetDiskSpilledBytes(), originalDisk);
}

TEST_F(UbAggSpillTest, BorrowPolicyBoundsDiskOnlyMergeAndDefaultStaysUnchanged)
{
    constexpr int32_t fanIn = Spiller::kDefaultMaxMergeFanIn;
    for (const bool borrow : {false, true}) {
        for (const int32_t runs : {fanIn, fanIn + 1}) {
            SCOPED_TRACE(borrow);
            SCOPED_TRACE(runs);
            OperatorConfig config(SparkSpillConfig(path, 32ULL << 20, INT32_MAX, 0.9, 65536, false));
            config.SetUbPolicy(mem::ResolveUbPolicy(mem::UbOperator::HashAgg, borrow ? "hashagg" : "", "", "4m"));
            auto agg = SingleKeySum(config);
            ASSERT_EQ(agg->ubBorrowEnabled(), borrow);
            for (int32_t run = 0; run < runs; ++run) {
                agg->AddInput(Pairs({{7, 1}, {7, 2}}));
                pool()->reclaim(pool()->availableReservation() + 1);
            }
            const auto originalBytes = agg->GetDiskSpilledBytes();
            ASSERT_GT(originalBytes, 0u);
            agg->noMoreInput();
            auto output = Next(*agg);
            ASSERT_NE(output, nullptr);
            ASSERT_EQ(output->GetRowCount(), 1);
            EXPECT_EQ(Value(*output, 0, 0), 7);
            EXPECT_EQ(Value(*output, 1, 0), 3 * runs);
            EXPECT_TRUE(agg->isFinished());
            EXPECT_EQ(agg->stats().spilledRows, runs);
            EXPECT_EQ(agg->stats().spilledBytes, originalBytes);
            EXPECT_EQ(provider->attempts.load(), 0);
            EXPECT_EQ(agg->stats().diskSpilledBytes, originalBytes);
            if (borrow && runs > fanIn) {
                // With a tiny budget, borrow-only merges just the excess pair.
                EXPECT_EQ(agg->stats().spilledFiles, static_cast<uint32_t>(fanIn));
                EXPECT_GT(agg->GetDiskSpilledBytes(), originalBytes);
            } else {
                EXPECT_EQ(agg->stats().spilledFiles, runs);
                EXPECT_EQ(agg->GetDiskSpilledBytes(), originalBytes);
            }
            EXPECT_TRUE(std::filesystem::is_empty(path));
        }
    }
}

TEST_F(UbAggSpillTest, BorrowOnlyDiskSumMergesCompactedAndOriginalStreamsAcrossPages)
{
    // A realistic local high-water mark without a physical allocation.
    pool()->AddMemory(560LL << 20);
    pool()->SubMemory(560LL << 20);
    OperatorConfig config(SparkSpillConfig(path, 32ULL << 20, INT32_MAX, 0.9, 65536, false));
    config.SetUbPolicy(mem::ResolveUbPolicy(mem::UbOperator::HashAgg, "hashagg", "", "6g"));
    auto agg = SingleKeySum(config);
    agg->SetRowCountPerBatch(7);
    constexpr int runs = 180;
    constexpr int keys = 131;
    // 31 leading NULLs put the 128th group's first state at row 4095.
    for (int run = 0; run < runs; ++run) {
        const int rows = keys + (run != 0);
        auto batch = std::make_unique<VectorBatch>(rows);
        auto* k = new Vector<int64_t>(rows, pool());
        auto* v = new Vector<int64_t>(rows, pool());
        batch->Append(k);
        batch->Append(v);
        for (int i = 0; i < rows; ++i) {
            k->SetValue(i, i);
            v->SetValue(i, run + 1);
        }
        if (run)
            k->SetNull(keys);
        AddTaskInput(*agg, batch.release());
        ASSERT_GT(pool()->reclaim(pool()->availableReservation() + 1), 0);
    }
    const auto original = agg->GetDiskSpilledBytes();
    agg->noMoreInput();
    std::map<int64_t, int64_t> actual;
    while (!agg->isFinished()) {
        auto out = NextTaskOutput(*agg);
        ASSERT_NE(out, nullptr);
        for (int i = 0; i < out->GetRowCount(); ++i) {
            const auto id = out->Get(0)->IsNull(i) ? -1 : Value(*out, 0, i);
            ASSERT_TRUE(actual.emplace(id, Value(*out, 1, i)).second);
        }
    }
    ASSERT_EQ(actual.size(), keys + 1);
    constexpr int64_t sum = runs * (runs + 1) / 2;
    EXPECT_EQ(actual.at(-1), sum - 1);
    for (int i = 0; i < keys; ++i)
        EXPECT_EQ(actual.at(i), sum);
    EXPECT_GE(agg->stats().spilledFiles, 32U);
    EXPECT_LE(agg->stats().spilledFiles, 128U);
    EXPECT_EQ(agg->stats().diskSpilledBytes, original);
    EXPECT_GT(agg->GetDiskSpilledBytes(), original);
    EXPECT_LT(agg->GetDiskSpilledBytes(), 2 * original);
    EXPECT_TRUE(std::filesystem::is_empty(path));
}

TEST_F(UbAggSpillTest, SixGiBBorrowOnlyCompactsCompressedDiskWithoutOpeningSharedWriters)
{
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
    ASSERT_EXIT(
        {
            std::signal(SIGALRM, SIG_DFL);
            ::alarm(60);
            OperatorConfig config(SparkSpillConfig(path, 32ULL << 20, INT32_MAX, 0.9, 65536, true));
            config.SetUbPolicy(mem::ResolveUbPolicy(mem::UbOperator::HashAgg, "hashagg", "", "6g"));
            auto agg = SingleKeySum(config);
            constexpr int32_t runs = 2 * Spiller::kDefaultMaxMergeFanIn + 1;
            for (int i = 0; i < runs; ++i) {
                AddTaskInput(*agg, Pairs({{7, 1}, {7, 2}}));
                pool()->reclaim(pool()->availableReservation() + 1);
            }
            const auto logical = agg->stats().spilledBytes;
            const auto disk = agg->GetDiskSpilledBytes();
            agg->noMoreInput();
            auto output = NextTaskOutput(*agg);
            if (!output || output->GetRowCount() != 1 || Value(*output, 1, 0) != 3 * runs)
                ::_exit(2);
            if (!agg->isFinished() || agg->stats().spilledFiles != 3 || agg->stats().spilledBytes != logical)
                ::_exit(3);
            if (!disk || agg->GetDiskSpilledBytes() <= disk)
                ::_exit(4);
            if (provider->attempts.load())
                ::_exit(5);
            if (agg->stats().diskSpilledBytes != logical)
                ::_exit(7);
            output.reset();
            agg.reset();
            mem::ClearIdleRemoteSpill();
            if (!std::filesystem::is_empty(path))
                ::_exit(6);
            std::filesystem::remove(path);
            ::_exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

TEST_F(UbAggSpillTest, CompressedWavesMergeEqualKeysAcrossReaderPagesAndOutputBatches)
{
    auto agg = SingleKeySum(path, true);
    agg->SetRowCountPerBatch(7);
    constexpr int32_t runs = 2 * Spiller::kDefaultMaxMergeFanIn + 1;
    constexpr int32_t keys = 131;
    // The first wave starts with 31 NULLs, then 32 copies per key. After
    // 31 + 127 * 32 = 4095 rows, the next key straddles the 4096-row page.
    for (int32_t run = 0; run < runs; ++run) {
        const int32_t rows = keys + (run != 0);
        auto batch = std::make_unique<VectorBatch>(rows);
        auto* groupKeys = new Vector<int64_t>(rows, pool());
        batch->Append(groupKeys);
        auto* values = new Vector<int64_t>(rows, pool());
        batch->Append(values);
        for (int32_t row = 0; row < rows; ++row) {
            groupKeys->SetValue(row, row);
            values->SetValue(row, (run + 1) * (row + 1));
        }
        if (run != 0) {
            groupKeys->SetNull(keys);
        }
        agg->AddInput(batch.release());
        pool()->reclaim(1);
    }
    const auto logical = agg->stats().spilledBytes;
    const auto disk = agg->GetDiskSpilledBytes();
    ASSERT_GT(disk, 0u);
    agg->noMoreInput();
    std::map<int64_t, int64_t> actual;
    while (!agg->isFinished()) {
        auto output = Next(*agg);
        ASSERT_NE(output, nullptr);
        ASSERT_GT(output->GetRowCount(), 0);
        ASSERT_LE(output->GetRowCount(), 7);
        for (int32_t row = 0; row < output->GetRowCount(); ++row) {
            const auto key = output->Get(0)->IsNull(row) ? -1 : Value(*output, 0, row);
            ASSERT_FALSE(output->Get(1)->IsNull(row));
            ASSERT_TRUE(actual.emplace(key, Value(*output, 1, row)).second);
        }
    }
    constexpr int64_t sum = runs * (runs + 1) / 2;
    ASSERT_EQ(actual.size(), keys + 1);
    EXPECT_EQ(actual.at(-1), (sum - 1) * (keys + 1));
    for (int32_t key = 0; key < keys; ++key) {
        EXPECT_EQ(actual.at(key), sum * (key + 1));
    }
    EXPECT_EQ(agg->stats().spilledFiles, 3u);
    EXPECT_EQ(agg->stats().spilledRows, runs * (keys + 1) - 1);
    EXPECT_EQ(agg->stats().spilledBytes, logical);
    EXPECT_GT(agg->GetDiskSpilledBytes(), disk);
    EXPECT_EQ(agg->stats().diskSpilledBytes, logical);
    EXPECT_TRUE(std::filesystem::is_empty(path));
}

TEST_F(UbAggSpillTest, TwoPassesKeepOneGroupAcrossUnspillStateBatches)
{
    auto agg = SingleKeySum(path, true);
    // 1025 -> 33 -> 2 streams. The first final stream alone exceeds the
    // 128-row ProcessGroupUnspill buffer several times for this single key.
    constexpr int32_t fanIn = Spiller::kDefaultMaxMergeFanIn;
    constexpr int32_t runs = fanIn * fanIn + 1;
    for (int32_t i = 0; i < runs; ++i) {
        agg->AddInput(Pairs({{7, i + 1}}));
        pool()->reclaim(1);
    }
    const auto logical = agg->stats().spilledBytes;
    const auto disk = agg->GetDiskSpilledBytes();
    agg->noMoreInput();
    auto output = Next(*agg);
    ASSERT_NE(output, nullptr);
    ASSERT_EQ(output->GetRowCount(), 1);
    EXPECT_EQ(Value(*output, 0, 0), 7);
    EXPECT_EQ(Value(*output, 1, 0), runs * (runs + 1) / 2);
    EXPECT_TRUE(agg->isFinished());
    EXPECT_EQ(agg->stats().spilledFiles, 2u);
    EXPECT_EQ(agg->stats().spilledRows, runs);
    EXPECT_EQ(agg->stats().spilledBytes, logical);
    EXPECT_EQ(agg->stats().diskSpilledBytes, logical);
    EXPECT_GT(agg->GetDiskSpilledBytes(), disk);
    EXPECT_TRUE(std::filesystem::is_empty(path));
}

TEST_F(UbAggSpillTest, SerializedTwoColumnKeysMergeByHashAndFullKey)
{
    std::vector<uint32_t> groupBy{0, 1};
    std::vector<std::vector<uint32_t>> columns{{2}};
    std::vector<int8_t> hasFilters{0};
    OperatorConfig config(SparkSpillConfig(path, 32ULL << 20, INT32_MAX, 0.9, 65536, true));
    config.SetUbPolicy(Query("hashagg", true).ubPolicy(mem::UbOperator::HashAgg));
    HashAggregationOperatorFactory factory(groupBy, *types, columns, results, results, functions, masks, inputRaw,
                                           std::vector<bool>{false}, hasFilters, config,
                                           AggregationNode::Step::K_SINGLE);
    ASSERT_EQ(factory.Init(), OMNI_STATUS_NORMAL);
    auto agg = Create<HashAggregationOperator>(factory);
    constexpr int64_t runs = Spiller::kDefaultMaxMergeFanIn + 1;
    for (int64_t pass = 1; pass <= runs; ++pass) {
        auto* batch = Pairs({{1, 2}, {1, 3}, {2, 2}});
        auto* values = new Vector<int64_t>(3, pool());
        batch->Append(values);
        for (int32_t row = 0; row < 3; ++row) {
            values->SetValue(row, pass * (row + 1));
        }
        agg->AddInput(batch);
        pool()->reclaim(1);
    }
    ASSERT_GT(agg->GetDiskSpilledBytes(), 0u);
    agg->noMoreInput();
    auto output = Next(*agg);
    ASSERT_NE(output, nullptr);
    ASSERT_EQ(output->GetRowCount(), 3);
    std::map<std::pair<int64_t, int64_t>, int64_t> actual;
    for (int32_t row = 0; row < 3; ++row) {
        auto group = std::make_pair(Value(*output, 0, row), Value(*output, 1, row));
        ASSERT_TRUE(actual.emplace(group, Value(*output, 2, row)).second);
    }
    constexpr int64_t sum = runs * (runs + 1) / 2;
    const std::map<std::pair<int64_t, int64_t>, int64_t> expected{{{1, 2}, sum}, {{1, 3}, 2 * sum}, {{2, 2}, 3 * sum}};
    EXPECT_EQ(actual, expected);
    EXPECT_EQ(agg->stats().spilledRows, 3 * runs);
    EXPECT_EQ(agg->stats().spilledFiles, 2u);
    EXPECT_GT(agg->stats().spillScratchPeakBytes, 0u);
}

TEST_F(UbAggSpillTest, DistinctNullableCompositeKeysSurviveCompactionWithoutAggregates)
{
    std::vector<uint32_t> groupBy{0, 1};
    std::vector<std::vector<uint32_t>> columns;
    std::vector<DataTypes> noTypes;
    std::vector<uint32_t> noFunctions;
    std::vector<uint32_t> noMasks;
    OperatorConfig config(SparkSpillConfig(path, 32ULL << 20, INT32_MAX, 0.9, 65536, true));
    config.SetUbPolicy(Query("hashagg", true).ubPolicy(mem::UbOperator::HashAgg));
    HashAggregationOperatorFactory factory(groupBy, *types, columns, noTypes, noTypes, noFunctions, noMasks, {}, {}, {},
                                           config, AggregationNode::Step::K_SINGLE);
    ASSERT_EQ(factory.Init(), OMNI_STATUS_NORMAL);
    auto agg = Create<HashAggregationOperator>(factory);
    agg->SetRowCountPerBatch(1);
    constexpr int32_t runs = Spiller::kDefaultMaxMergeFanIn + 1;
    for (int32_t i = 0; i < runs; ++i) {
        auto* batch = Pairs({{1, 2}, {1, 2}, {1, 2}, {1, 2}});
        batch->Get(0)->SetNull(1);
        batch->Get(1)->SetNull(2);
        agg->AddInput(batch);
        pool()->reclaim(1);
    }
    agg->noMoreInput();
    std::set<std::pair<int64_t, int64_t>> actual;
    while (!agg->isFinished()) {
        auto output = Next(*agg);
        ASSERT_NE(output, nullptr);
        ASSERT_EQ(output->GetRowCount(), 1);
        const auto first = output->Get(0)->IsNull(0) ? -1 : Value(*output, 0, 0);
        const auto second = output->Get(1)->IsNull(0) ? -1 : Value(*output, 1, 0);
        ASSERT_TRUE(actual.emplace(first, second).second);
    }
    const std::set<std::pair<int64_t, int64_t>> expected{{1, 2}, {-1, 2}, {1, -1}};
    EXPECT_EQ(actual, expected);
    EXPECT_EQ(agg->stats().spilledFiles, 2u);
    EXPECT_EQ(agg->stats().spilledRows, 3 * runs);
}

TEST_F(UbAggSpillTest, CancelWithNextGroupPendingReleasesCompactedReaders)
{
    constexpr int32_t fanIn = Spiller::kDefaultMaxMergeFanIn;
    // With two keys both streams fit in the prefetched batches. With 129,
    // the first compacted stream has an unread page after its first 4096 rows.
    const std::pair<int32_t, int32_t> cases[] = {{fanIn + 1, 2}, {fanIn + 1, 129}, {2 * fanIn + 1, 2}};
    for (const auto& [runs, keys] : cases) {
        SCOPED_TRACE(::testing::Message() << "runs=" << runs << " keys=" << keys);
        auto agg = SingleKeySum(path, true);
        agg->SetRowCountPerBatch(1);
        for (int32_t i = 0; i < runs; ++i) {
            auto input = std::make_unique<VectorBatch>(keys);
            auto* groups = new Vector<int64_t>(keys, pool());
            input->Append(groups);
            auto* values = new Vector<int64_t>(keys, pool());
            input->Append(values);
            for (int32_t row = 0; row < keys; ++row) {
                groups->SetValue(row, row + 1);
                values->SetValue(row, 1);
            }
            agg->AddInput(input.release());
            pool()->reclaim(1);
        }
        agg->noMoreInput();
        auto output = Next(*agg);
        ASSERT_NE(output, nullptr);
        ASSERT_EQ(output->GetRowCount(), 1);
        EXPECT_EQ(Value(*output, 1, 0), runs);
        ASSERT_FALSE(agg->isFinished());
        EXPECT_EQ(agg->stats().spilledFiles, runs / fanIn + 1);
        using Files = std::filesystem::directory_iterator;
        EXPECT_EQ(std::distance(Files(path), Files()), runs / fanIn + 1);
        agg.reset();
        EXPECT_TRUE(std::filesystem::is_empty(path));
    }
}

TEST_F(UbAggSpillTest, PartialFlushWithinCapDoesNotWriteDiskRuns)
{
    std::vector<uint32_t> groupBy{0};
    std::vector<std::vector<uint32_t>> columns{{1}};
    std::vector<int8_t> hasFilters{0};
    OperatorConfig config(SparkSpillConfig(path, 32ULL << 20, INT32_MAX));
    config.SetUbPolicy(Query("hashagg").ubPolicy(mem::UbOperator::HashAgg));
    HashAggregationOperatorFactory factory(groupBy, results.front(), columns, results, results, functions, masks,
                                           inputRaw, std::vector<bool>{true}, hasFilters, config,
                                           AggregationNode::Step::K_PARTIAL);
    ASSERT_EQ(factory.Init(), OMNI_STATUS_NORMAL);
    auto agg = Create<HashAggregationOperator>(factory);
    agg->SetPartialFlushMemory(8ULL << 20, 16ULL << 20);
    agg->AddInput(Pairs({{7, 1}, {7, 2}}));
    EXPECT_EQ(agg->reclaimableBytes(), 0u);
    EXPECT_EQ(agg->reclaim(1), 0);
    ASSERT_TRUE(agg->IsPartialFlushing());
    auto output = Next(*agg);
    ASSERT_NE(output, nullptr);
    ASSERT_EQ(output->GetRowCount(), 1);
    EXPECT_EQ(Value(*output, 0, 0), 7);
    EXPECT_EQ(Value(*output, 1, 0), 3);
    EXPECT_TRUE(agg->needsInput());
    EXPECT_EQ(agg->PartialFlushTimes(), 1u);
    EXPECT_EQ(agg->GetDiskSpilledBytes(), 0u);
    EXPECT_EQ(provider->attempts.load(), 0);
}

TEST_F(UbAggSpillTest, SingleByteCountReclaimUnderArrayRulePreservesGroups)
{
    struct ArrayRuleGuard {
        AggHashTableRule saved = ConfigUtil::GetAggHashTableRule();
        explicit ArrayRuleGuard(AggHashTableRule r)
        {
            ConfigUtil::SetAggHashTableRule(r);
        }
        ~ArrayRuleGuard()
        {
            ConfigUtil::SetAggHashTableRule(saved);
        }
    } ruleGuard(AggHashTableRule::ARRAY);

    AggPressureListener listener;
    mem::OmniTaskMemoryPool task(&listener);
    listener.pool = &task;
    listener.localLimit = 6LL << 30;

    std::vector<uint32_t> groupBy{0};
    DataTypes groupTypes(std::vector<DataTypePtr>{ByteType()});
    std::vector<std::vector<uint32_t>> columns{{}};
    std::vector<DataTypes> aggInTypes{DataTypes(std::vector<DataTypePtr>{})};
    std::vector<DataTypes> aggOutTypes{DataTypes(std::vector<DataTypePtr>{LongType()})};
    std::vector<uint32_t> funcs{OMNI_AGGREGATION_TYPE_COUNT_ALL};
    std::vector<uint32_t> maskCols{UINT32_MAX};
    std::vector<bool> raw{true};
    std::vector<bool> partialOut{false};
    std::vector<int8_t> filters{0};
    OperatorConfig config(SparkSpillConfig(path, 32ULL << 20, INT32_MAX));
    config.SetUbPolicy(Query("hashagg", false, "6g").ubPolicy(mem::UbOperator::HashAgg));
    HashAggregationOperatorFactory factory(groupBy, groupTypes, columns, aggInTypes, aggOutTypes, funcs, maskCols, raw,
                                           partialOut, filters, config, AggregationNode::Step::K_SINGLE);
    ASSERT_EQ(factory.Init(), OMNI_STATUS_NORMAL);
    auto agg = Create<HashAggregationOperator>(factory, &task);

    auto makeByteBatch = [&](std::initializer_list<int8_t> vals) {
        auto b = std::make_unique<VectorBatch>(static_cast<int32_t>(vals.size()));
        auto* col = new Vector<int8_t>(static_cast<int32_t>(vals.size()), &task);
        int32_t idx = 0;
        for (int8_t v : vals) {
            col->SetValue(idx++, v);
        }
        b->Append(col);
        return b.release();
    };

    AddTaskInput(*agg, makeByteBatch({1, 1}));
    task.releaseUnusedReservation();
    listener.localLimit = listener.billed;
    const int64_t freed = task.reclaim(1);
    EXPECT_GT(freed, 0);
    listener.billed -= freed;
    EXPECT_GT(agg->GetDiskSpilledBytes(), 0u);

    listener.localLimit = 6LL << 30;
    AddTaskInput(*agg, makeByteBatch({2}));
    agg->noMoreInput();

    std::map<int8_t, int64_t> counts;
    while (!agg->isFinished()) {
        auto out = NextTaskOutput(*agg);
        if (!out) {
            break;
        }
        auto* kVec = static_cast<Vector<int8_t>*>(out->Get(0));
        auto* cVec = static_cast<Vector<int64_t>*>(out->Get(1));
        for (int32_t r = 0; r < out->GetRowCount(); ++r) {
            counts[kVec->GetValue(r)] += cVec->GetValue(r);
        }
    }
    EXPECT_EQ(counts.size(), 2u);
    EXPECT_EQ(counts[1], 2);
    EXPECT_EQ(counts[2], 1);
    agg.reset();
    EXPECT_EQ(task.currentBytes(), 0);
}

TEST_F(UbAggSpillTest, CollectListAndSetVarcharZeroHeadroomReclaimSucceeds)
{
    for (const uint32_t func : {OMNI_AGGREGATION_TYPE_COLLECT_LIST, OMNI_AGGREGATION_TYPE_COLLECT_SET}) {
        SCOPED_TRACE(func);
        AggPressureListener listener;
        mem::OmniTaskMemoryPool task(&listener);
        listener.pool = &task;
        listener.localLimit = 6LL << 30;

        std::vector<uint32_t> groupBy{0};
        DataTypes groupTypes(std::vector<DataTypePtr>{LongType()});
        std::vector<std::vector<uint32_t>> columns{{1}};
        std::vector<DataTypes> aggInTypes{DataTypes(std::vector<DataTypePtr>{VarcharType()})};
        std::vector<DataTypes> aggOutTypes{
            DataTypes(std::vector<DataTypePtr>{std::make_shared<ArrayType>(VarcharType())})};
        std::vector<uint32_t> funcs{func};
        std::vector<uint32_t> maskCols{UINT32_MAX};
        std::vector<bool> raw{true};
        std::vector<bool> partialOut{false};
        std::vector<int8_t> filters{0};
        OperatorConfig config(SparkSpillConfig(path, 32ULL << 20, INT32_MAX));
        config.SetUbPolicy(Query("hashagg", false, "6g").ubPolicy(mem::UbOperator::HashAgg));
        HashAggregationOperatorFactory factory(groupBy, groupTypes, columns, aggInTypes, aggOutTypes, funcs, maskCols,
                                               raw, partialOut, filters, config, AggregationNode::Step::K_SINGLE);
        ASSERT_EQ(factory.Init(), OMNI_STATUS_NORMAL);
        auto agg = Create<HashAggregationOperator>(factory, &task);

        auto makeStrBatch = [&](std::initializer_list<std::pair<int64_t, std::string_view>> rows) {
            auto b = std::make_unique<VectorBatch>(static_cast<int32_t>(rows.size()));
            auto* k = new Vector<int64_t>(static_cast<int32_t>(rows.size()), &task);
            auto* v = new Vector<vec::LargeStringContainer<std::string_view>>(static_cast<int32_t>(rows.size()), &task);
            int32_t i = 0;
            for (const auto& [keyVal, strVal] : rows) {
                k->SetValue(i, keyVal);
                v->SetValue(i, strVal);
                ++i;
            }
            b->Append(k);
            b->Append(v);
            return b.release();
        };

        AddTaskInput(*agg, makeStrBatch({{10, "a"}, {10, "a"}, {20, "x"}}));
        task.releaseUnusedReservation();
        listener.localLimit = listener.billed;
        const int64_t freed = task.reclaim(1);
        EXPECT_GT(freed, 0);
        listener.billed -= freed;
        EXPECT_GT(agg->GetDiskSpilledBytes(), 0u);

        listener.localLimit = 6LL << 30;
        AddTaskInput(*agg, makeStrBatch({{10, "b"}, {30, "y"}}));
        agg->noMoreInput();

        std::map<int64_t, std::vector<std::string>> actual;
        while (!agg->isFinished()) {
            auto out = NextTaskOutput(*agg);
            if (!out) {
                break;
            }
            auto* kVec = static_cast<Vector<int64_t>*>(out->Get(0));
            auto* arrVec = static_cast<vec::ArrayVector*>(out->Get(1));
            for (int32_t r = 0; r < out->GetRowCount(); ++r) {
                auto elems = arrVec->GetArrayAt(r, false);
                auto* sv = static_cast<Vector<vec::LargeStringContainer<std::string_view>>*>(elems.get());
                auto& vec = actual[kVec->GetValue(r)];
                for (int32_t e = 0; e < sv->GetSize(); ++e) {
                    vec.emplace_back(sv->GetValue(e));
                }
                std::sort(vec.begin(), vec.end());
            }
        }
        EXPECT_EQ(actual.size(), 3u);
        if (func == OMNI_AGGREGATION_TYPE_COLLECT_LIST) {
            EXPECT_EQ(actual[10], (std::vector<std::string>{"a", "a", "b"}));
        } else {
            EXPECT_EQ(actual[10], (std::vector<std::string>{"a", "b"}));
        }
        EXPECT_EQ(actual[20], (std::vector<std::string>{"x"}));
        EXPECT_EQ(actual[30], (std::vector<std::string>{"y"}));
        agg.reset();
        EXPECT_EQ(task.currentBytes(), 0);
    }
}

TEST_F(UbAggSpillTest, CollectComplexMapArrayRowZeroHeadroomReclaimAndUnspillNoLeak)
{
    auto runZeroHeadroomAgg = [&](const DataTypePtr& elemType, uint32_t func, auto makeBatch, auto verifyOutput) {
        AggPressureListener listener;
        mem::OmniTaskMemoryPool task(&listener);
        listener.pool = &task;
        listener.localLimit = 6LL << 30;

        std::vector<uint32_t> groupBy{0};
        DataTypes groupTypes(std::vector<DataTypePtr>{LongType()});
        std::vector<std::vector<uint32_t>> columns{{1}};
        std::vector<DataTypes> aggInTypes{DataTypes(std::vector<DataTypePtr>{elemType})};
        std::vector<DataTypes> aggOutTypes{DataTypes(std::vector<DataTypePtr>{std::make_shared<ArrayType>(elemType)})};
        std::vector<uint32_t> funcs{func};
        std::vector<uint32_t> maskCols{UINT32_MAX};
        std::vector<bool> raw{true};
        std::vector<bool> partialOut{false};
        std::vector<int8_t> filters{0};
        OperatorConfig config(SparkSpillConfig(path, 32ULL << 20, INT32_MAX));
        config.SetUbPolicy(Query("hashagg", false, "6g").ubPolicy(mem::UbOperator::HashAgg));
        HashAggregationOperatorFactory factory(groupBy, groupTypes, columns, aggInTypes, aggOutTypes, funcs, maskCols,
                                               raw, partialOut, filters, config, AggregationNode::Step::K_SINGLE);
        ASSERT_EQ(factory.Init(), OMNI_STATUS_NORMAL);
        auto agg = Create<HashAggregationOperator>(factory, &task);

        AddTaskInput(*agg, makeBatch(&task, 0));
        task.releaseUnusedReservation();
        listener.localLimit = listener.billed;
        const int64_t freed = task.reclaim(1);
        EXPECT_GT(freed, 0);
        listener.billed -= freed;
        EXPECT_GT(agg->GetDiskSpilledBytes(), 0u);

        listener.localLimit = 6LL << 30;
        AddTaskInput(*agg, makeBatch(&task, 1));
        agg->noMoreInput();

        std::vector<std::unique_ptr<VectorBatch>> outs;
        while (!agg->isFinished()) {
            auto out = NextTaskOutput(*agg);
            if (!out) {
                break;
            }
            outs.push_back(std::move(out));
        }
        verifyOutput(outs);
        outs.clear();
        agg.reset();
        EXPECT_EQ(task.currentBytes(), 0);
        task.releaseUnusedReservation();
        EXPECT_EQ(task.reservedBytes(), 0);
    };

    // 1. Primitive LONG collect_list & collect_set
    for (const uint32_t func : {OMNI_AGGREGATION_TYPE_COLLECT_LIST, OMNI_AGGREGATION_TYPE_COLLECT_SET}) {
        SCOPED_TRACE(::testing::Message() << "long func=" << func);
        runZeroHeadroomAgg(
            LongType(), func,
            [](mem::OmniTaskMemoryPool* t, int phase) {
                auto b = std::make_unique<VectorBatch>(2);
                auto* k = new Vector<int64_t>(2, t);
                auto* v = new Vector<int64_t>(2, t);
                k->SetValue(0, 1);
                v->SetValue(0, phase == 0 ? 100 : 100);
                k->SetValue(1, 1);
                v->SetValue(1, phase == 0 ? 200 : 300);
                b->Append(k);
                b->Append(v);
                return b.release();
            },
            [func](const std::vector<std::unique_ptr<VectorBatch>>& outs) {
                std::vector<int64_t> vals;
                for (const auto& out : outs) {
                    auto* arr = static_cast<vec::ArrayVector*>(out->Get(1));
                    for (int32_t r = 0; r < out->GetRowCount(); ++r) {
                        auto elems = arr->GetArrayAt(r, false);
                        auto* iv = static_cast<Vector<int64_t>*>(elems.get());
                        for (int32_t i = 0; i < iv->GetSize(); ++i) {
                            vals.push_back(iv->GetValue(i));
                        }
                    }
                }
                std::sort(vals.begin(), vals.end());
                if (func == OMNI_AGGREGATION_TYPE_COLLECT_LIST) {
                    EXPECT_EQ(vals, (std::vector<int64_t>{100, 100, 200, 300}));
                } else {
                    EXPECT_EQ(vals, (std::vector<int64_t>{100, 200, 300}));
                }
            });
    }

    // 2. Complex ARRAY<INT> collect_list & collect_set (also guards GetValue(j) leak on unspill)
    auto intArrType = std::make_shared<ArrayType>(IntType());
    for (const uint32_t func : {OMNI_AGGREGATION_TYPE_COLLECT_LIST, OMNI_AGGREGATION_TYPE_COLLECT_SET}) {
        SCOPED_TRACE(::testing::Message() << "array<int> func=" << func);
        runZeroHeadroomAgg(
            intArrType, func,
            [&](mem::OmniTaskMemoryPool* t, int phase) {
                auto b = std::make_unique<VectorBatch>(2);
                auto* k = new Vector<int64_t>(2, t);
                auto* arr = static_cast<vec::ArrayVector*>(VectorHelper::CreateComplexVector(t, intArrType.get(), 2));
                k->SetValue(0, 7);
                k->SetValue(1, 7);
                std::unique_ptr<Vector<int32_t>> a0(new Vector<int32_t>(2, nullptr));
                a0->SetValue(0, 1);
                a0->SetValue(1, 2);
                arr->SetValue(0, a0.get());
                std::unique_ptr<Vector<int32_t>> a1(new Vector<int32_t>(1, nullptr));
                a1->SetValue(0, phase == 0 ? 3 : 4);
                arr->SetValue(1, a1.get());
                b->Append(k);
                b->Append(arr);
                return b.release();
            },
            [func](const std::vector<std::unique_ptr<VectorBatch>>& outs) {
                std::vector<std::vector<int32_t>> inner;
                for (const auto& out : outs) {
                    auto* outer = static_cast<vec::ArrayVector*>(out->Get(1));
                    for (int32_t r = 0; r < out->GetRowCount(); ++r) {
                        auto slice = outer->GetArrayAt(r, false);
                        auto* mid = static_cast<vec::ArrayVector*>(slice.get());
                        for (int32_t j = 0; j < mid->GetSize(); ++j) {
                            auto leaf = mid->GetArrayAt(j, false);
                            auto* iv = static_cast<Vector<int32_t>*>(leaf.get());
                            std::vector<int32_t> row;
                            for (int32_t e = 0; e < iv->GetSize(); ++e) {
                                row.push_back(iv->GetValue(e));
                            }
                            inner.push_back(std::move(row));
                        }
                    }
                }
                std::sort(inner.begin(), inner.end());
                if (func == OMNI_AGGREGATION_TYPE_COLLECT_LIST) {
                    EXPECT_EQ(inner.size(), 4U);
                    EXPECT_EQ(inner[0], (std::vector<int32_t>{1, 2}));
                    EXPECT_EQ(inner[1], (std::vector<int32_t>{1, 2}));
                    EXPECT_EQ(inner[2], (std::vector<int32_t>{3}));
                    EXPECT_EQ(inner[3], (std::vector<int32_t>{4}));
                } else {
                    EXPECT_EQ(inner.size(), 3U);
                    EXPECT_EQ(inner[0], (std::vector<int32_t>{1, 2}));
                    EXPECT_EQ(inner[1], (std::vector<int32_t>{3}));
                    EXPECT_EQ(inner[2], (std::vector<int32_t>{4}));
                }
            });
    }

    // 3. Complex MAP<INT, INT> collect_list (verifies zero Slice AddMemory on pool-bound map states)
    auto intMapType = std::make_shared<MapType>(IntType(), IntType());
    runZeroHeadroomAgg(
        intMapType, OMNI_AGGREGATION_TYPE_COLLECT_LIST,
        [&](mem::OmniTaskMemoryPool* t, int phase) {
            auto b = std::make_unique<VectorBatch>(1);
            auto* k = new Vector<int64_t>(1, t);
            auto* m = static_cast<vec::MapVector*>(VectorHelper::CreateComplexVector(t, intMapType.get(), 1));
            auto* mk = static_cast<Vector<int32_t>*>(m->GetKeyVector().get());
            auto* mv = static_cast<Vector<int32_t>*>(m->GetValueVector().get());
            k->SetValue(0, 9);
            m->SetNotNull(0);
            m->SetSize(0, 2);
            mk->Expand(2);
            mv->Expand(2);
            mk->SetValue(0, phase == 0 ? 1 : 3);
            mv->SetValue(0, phase == 0 ? 10 : 30);
            mk->SetValue(1, phase == 0 ? 2 : 4);
            mv->SetValue(1, phase == 0 ? 20 : 40);
            b->Append(k);
            b->Append(m);
            return b.release();
        },
        [](const std::vector<std::unique_ptr<VectorBatch>>& outs) {
            std::vector<std::pair<int32_t, int32_t>> pairs;
            for (const auto& out : outs) {
                auto* outer = static_cast<vec::ArrayVector*>(out->Get(1));
                for (int32_t r = 0; r < out->GetRowCount(); ++r) {
                    auto slice = outer->GetArrayAt(r, false);
                    auto* mv = static_cast<vec::MapVector*>(slice.get());
                    auto* keys = static_cast<Vector<int32_t>*>(mv->GetKeyVector().get());
                    auto* vals = static_cast<Vector<int32_t>*>(mv->GetValueVector().get());
                    for (int32_t j = 0; j < mv->GetSize(); ++j) {
                        const auto off = static_cast<int32_t>(mv->GetOffset(j));
                        const auto cnt = static_cast<int32_t>(mv->GetSize(j));
                        for (int32_t e = 0; e < cnt; ++e) {
                            pairs.emplace_back(keys->GetValue(off + e), vals->GetValue(off + e));
                        }
                    }
                }
            }
            std::sort(pairs.begin(), pairs.end());
            EXPECT_EQ(pairs, (std::vector<std::pair<int32_t, int32_t>>{{1, 10}, {2, 20}, {3, 30}, {4, 40}}));
        });

    // 4. Complex ROW<INT, ARRAY<INT>> collect_list & collect_set
    std::vector<DataTypePtr> rowFields{IntType(), intArrType};
    auto nestedRowType = std::make_shared<RowType>(rowFields);
    for (const uint32_t func : {OMNI_AGGREGATION_TYPE_COLLECT_LIST, OMNI_AGGREGATION_TYPE_COLLECT_SET}) {
        SCOPED_TRACE(::testing::Message() << "row<int,array<int>> func=" << func);
        runZeroHeadroomAgg(
            nestedRowType, func,
            [&](mem::OmniTaskMemoryPool* t, int phase) {
                auto b = std::make_unique<VectorBatch>(1);
                auto* k = new Vector<int64_t>(1, t);
                auto* rv = static_cast<vec::RowVector*>(VectorHelper::CreateComplexVector(t, nestedRowType.get(), 1));
                k->SetValue(0, 5);
                rv->SetNotNull(0);
                static_cast<Vector<int32_t>*>(rv->ChildAt(0).get())->SetValue(0, phase == 0 ? 11 : 22);
                std::unique_ptr<Vector<int32_t>> e(new Vector<int32_t>(1, nullptr));
                e->SetValue(0, phase == 0 ? 111 : 222);
                static_cast<vec::ArrayVector*>(rv->ChildAt(1).get())->SetValue(0, e.get());
                b->Append(k);
                b->Append(rv);
                return b.release();
            },
            [](const std::vector<std::unique_ptr<VectorBatch>>& outs) {
                std::vector<std::pair<int32_t, int32_t>> got;
                for (const auto& out : outs) {
                    auto* outer = static_cast<vec::ArrayVector*>(out->Get(1));
                    for (int32_t r = 0; r < out->GetRowCount(); ++r) {
                        auto slice = outer->GetArrayAt(r, false);
                        auto* rv = static_cast<vec::RowVector*>(slice.get());
                        auto* f0 = static_cast<Vector<int32_t>*>(rv->ChildAt(0).get());
                        auto* f1 = static_cast<vec::ArrayVector*>(rv->ChildAt(1).get());
                        for (int32_t j = 0; j < rv->GetSize(); ++j) {
                            auto leaf = f1->GetArrayAt(j, false);
                            auto* iv = static_cast<Vector<int32_t>*>(leaf.get());
                            ASSERT_EQ(iv->GetSize(), 1);
                            got.emplace_back(f0->GetValue(j), iv->GetValue(0));
                        }
                    }
                }
                std::sort(got.begin(), got.end());
                EXPECT_EQ(got, (std::vector<std::pair<int32_t, int32_t>>{{11, 111}, {22, 222}}));
            });
    }
}

TEST_F(UbAggSpillTest, CollectComplexReusedSpillBatchClearsStaleNestedNulls)
{
    auto intArrType = std::make_shared<ArrayType>(IntType());
    std::vector<DataTypePtr> rowFields{IntType(), intArrType};
    auto nestedRowType = std::make_shared<RowType>(rowFields);

    // 2700 5-digit keys ("10000".."12699") sort identically as string and integer,
    // exceeding the default ~2622-row spill write batch so a single reclaim reuses the
    // same write VectorBatch across batch 1 (all NULL nested arrays) and batch 2 (non-NULL).
    constexpr int32_t kTotalGroups = 2700;
    constexpr int64_t kBaseKey = 10000;
    constexpr int32_t kNullGroups = 2640;

    for (const uint32_t func : {OMNI_AGGREGATION_TYPE_COLLECT_LIST, OMNI_AGGREGATION_TYPE_COLLECT_SET}) {
        SCOPED_TRACE(::testing::Message() << "reused spill batch func=" << func);
        AggPressureListener listener;
        mem::OmniTaskMemoryPool task(&listener);
        listener.pool = &task;
        listener.localLimit = 6LL << 30;

        std::vector<uint32_t> groupBy{0};
        DataTypes groupTypes(std::vector<DataTypePtr>{LongType()});
        std::vector<std::vector<uint32_t>> columns{{1}};
        std::vector<DataTypes> aggInTypes{DataTypes(std::vector<DataTypePtr>{nestedRowType})};
        std::vector<DataTypes> aggOutTypes{
            DataTypes(std::vector<DataTypePtr>{std::make_shared<ArrayType>(nestedRowType)})};
        std::vector<uint32_t> funcs{func};
        std::vector<uint32_t> maskCols{UINT32_MAX};
        std::vector<bool> raw{true};
        std::vector<bool> partialOut{false};
        std::vector<int8_t> filters{0};
        OperatorConfig config(SparkSpillConfig(path, 32ULL << 20, INT32_MAX));
        config.SetUbPolicy(Query("hashagg", false, "6g").ubPolicy(mem::UbOperator::HashAgg));
        HashAggregationOperatorFactory factory(groupBy, groupTypes, columns, aggInTypes, aggOutTypes, funcs, maskCols,
                                               raw, partialOut, filters, config, AggregationNode::Step::K_SINGLE);
        ASSERT_EQ(factory.Init(), OMNI_STATUS_NORMAL);
        auto agg = Create<HashAggregationOperator>(factory, &task);

        auto batch = std::make_unique<VectorBatch>(kTotalGroups);
        auto* keys = new Vector<int64_t>(kTotalGroups, &task);
        auto* rows =
            static_cast<vec::RowVector*>(VectorHelper::CreateComplexVector(&task, nestedRowType.get(), kTotalGroups));
        auto* f0 = static_cast<Vector<int32_t>*>(rows->ChildAt(0).get());
        auto* f1 = static_cast<vec::ArrayVector*>(rows->ChildAt(1).get());
        auto* f1Elems = static_cast<Vector<int32_t>*>(f1->GetElementVector().get());
        for (int32_t i = 0; i < kTotalGroups; ++i) {
            const int64_t k = kBaseKey + i;
            keys->SetValue(i, k);
            rows->SetNotNull(i);
            f0->SetValue(i, static_cast<int32_t>(k));
            if (i < kNullGroups) {
                f1->SetNull(i);
            } else {
                const auto off = static_cast<int32_t>(f1->GetOffset(i));
                f1->SetNotNull(i);
                f1->SetSize(i, 2);
                f1Elems->Expand(off + 2);
                f1Elems->SetNotNull(off);
                f1Elems->SetValue(off, 7);
                f1Elems->SetNotNull(off + 1);
                f1Elems->SetValue(off + 1, i - kNullGroups);
            }
        }
        batch->Append(keys);
        batch->Append(rows);

        AddTaskInput(*agg, batch.release());
        task.releaseUnusedReservation();
        listener.localLimit = listener.billed;
        const int64_t freed = task.reclaim(1);
        EXPECT_GT(freed, 0);
        listener.billed -= freed;
        EXPECT_GT(agg->GetDiskSpilledBytes(), 0u);

        listener.localLimit = 6LL << 30;
        agg->noMoreInput();

        std::map<int64_t, std::pair<int32_t, std::optional<std::vector<int32_t>>>> actual;
        while (!agg->isFinished()) {
            auto out = NextTaskOutput(*agg);
            if (!out) {
                break;
            }
            auto* outKeys = static_cast<Vector<int64_t>*>(out->Get(0));
            auto* outerArr = static_cast<vec::ArrayVector*>(out->Get(1));
            for (int32_t r = 0; r < out->GetRowCount(); ++r) {
                ASSERT_FALSE(outerArr->IsNull(r));
                auto slice = outerArr->GetArrayAt(r, false);
                auto* rv = static_cast<vec::RowVector*>(slice.get());
                ASSERT_EQ(rv->GetSize(), 1);
                ASSERT_FALSE(rv->IsNull(0));
                auto* outF0 = static_cast<Vector<int32_t>*>(rv->ChildAt(0).get());
                auto* outF1 = static_cast<vec::ArrayVector*>(rv->ChildAt(1).get());
                std::optional<std::vector<int32_t>> arrVal;
                if (!outF1->IsNull(0)) {
                    auto leaf = outF1->GetArrayAt(0, false);
                    auto* iv = static_cast<Vector<int32_t>*>(leaf.get());
                    std::vector<int32_t> elems;
                    for (int32_t e = 0; e < iv->GetSize(); ++e) {
                        ASSERT_FALSE(iv->IsNull(e));
                        elems.push_back(iv->GetValue(e));
                    }
                    arrVal = std::move(elems);
                }
                actual.emplace(outKeys->GetValue(r), std::make_pair(outF0->GetValue(0), std::move(arrVal)));
            }
        }
        ASSERT_EQ(actual.size(), static_cast<size_t>(kTotalGroups));
        for (int32_t i = 0; i < kTotalGroups; ++i) {
            const int64_t k = kBaseKey + i;
            auto it = actual.find(k);
            ASSERT_NE(it, actual.end()) << "missing key=" << k;
            EXPECT_EQ(it->second.first, static_cast<int32_t>(k));
            if (i < kNullGroups) {
                EXPECT_FALSE(it->second.second.has_value()) << "expected NULL array for key=" << k;
            } else {
                ASSERT_TRUE(it->second.second.has_value()) << "stale NULL bit leaked into key=" << k;
                EXPECT_EQ(*it->second.second, (std::vector<int32_t>{7, i - kNullGroups})) << "key=" << k;
            }
        }

        agg.reset();
        EXPECT_EQ(task.currentBytes(), 0);
        task.releaseUnusedReservation();
        EXPECT_EQ(task.reservedBytes(), 0);
    }
}

TEST_F(UbAggSpillTest, CollectNestedArrayOfArrayNormalAndZeroHeadroomReclaim)
{
    using InnerArr = std::optional<std::vector<std::optional<int32_t>>>;
    using NestedRow = std::optional<std::vector<InnerArr>>;

    auto innerArrType = std::make_shared<ArrayType>(IntType());
    auto nestedArrType = std::make_shared<ArrayType>(innerArrType);

    auto buildBatch = [&](mem::OmniTaskMemoryPool* pool, const std::vector<std::pair<int64_t, NestedRow>>& rowsData) {
        const auto rowCnt = static_cast<int32_t>(rowsData.size());
        auto b = std::make_unique<VectorBatch>(rowCnt);
        auto* kVec = new Vector<int64_t>(rowCnt, pool);
        auto* outerArr =
            static_cast<vec::ArrayVector*>(VectorHelper::CreateComplexVector(pool, nestedArrType.get(), rowCnt));
        auto* midArr = static_cast<vec::ArrayVector*>(outerArr->GetElementVector().get());
        auto* leafInts = static_cast<Vector<int32_t>*>(midArr->GetElementVector().get());

        for (int32_t r = 0; r < rowCnt; ++r) {
            kVec->SetValue(r, rowsData[r].first);
            if (!rowsData[r].second.has_value()) {
                outerArr->SetNull(r);
                continue;
            }
            const auto& outerElems = *rowsData[r].second;
            const auto outerOff = static_cast<int32_t>(outerArr->GetOffset(r));
            const auto outerLen = static_cast<int32_t>(outerElems.size());
            outerArr->SetNotNull(r);
            outerArr->SetSize(r, outerLen);
            if (outerLen == 0) {
                continue;
            }
            midArr->Expand(outerOff + outerLen);
            for (int32_t j = 0; j < outerLen; ++j) {
                const int32_t midIdx = outerOff + j;
                if (!outerElems[j].has_value()) {
                    midArr->SetNull(midIdx);
                    continue;
                }
                const auto& leafVals = *outerElems[j];
                const auto leafOff = static_cast<int32_t>(midArr->GetOffset(midIdx));
                const auto leafLen = static_cast<int32_t>(leafVals.size());
                midArr->SetNotNull(midIdx);
                midArr->SetSize(midIdx, leafLen);
                if (leafLen > 0) {
                    leafInts->Expand(leafOff + leafLen);
                    for (int32_t e = 0; e < leafLen; ++e) {
                        if (!leafVals[e].has_value()) {
                            leafInts->SetNull(leafOff + e);
                        } else {
                            leafInts->SetNotNull(leafOff + e);
                            leafInts->SetValue(leafOff + e, *leafVals[e]);
                        }
                    }
                }
            }
        }
        b->Append(kVec);
        b->Append(outerArr);
        return b.release();
    };

    auto decodeOutput = [](const std::vector<std::unique_ptr<VectorBatch>>& outs) {
        std::map<int64_t, std::vector<std::vector<InnerArr>>> actual;
        for (const auto& out : outs) {
            auto* kVec = static_cast<Vector<int64_t>*>(out->Get(0));
            auto* resArr = static_cast<vec::ArrayVector*>(out->Get(1));
            for (int32_t r = 0; r < out->GetRowCount(); ++r) {
                EXPECT_FALSE(resArr->IsNull(r));
                auto& groupEntries = actual[kVec->GetValue(r)];
                auto midSlice = resArr->GetArrayAt(r, false);
                auto* midVec = static_cast<vec::ArrayVector*>(midSlice.get());
                for (int32_t entryIdx = 0; entryIdx < midVec->GetSize(); ++entryIdx) {
                    EXPECT_FALSE(midVec->IsNull(entryIdx));
                    auto innerSlice = midVec->GetArrayAt(entryIdx, false);
                    auto* innerVec = static_cast<vec::ArrayVector*>(innerSlice.get());
                    std::vector<InnerArr> entry;
                    for (int32_t j = 0; j < innerVec->GetSize(); ++j) {
                        if (innerVec->IsNull(j)) {
                            entry.emplace_back(std::nullopt);
                            continue;
                        }
                        auto leafSlice = innerVec->GetArrayAt(j, false);
                        auto* iv = static_cast<Vector<int32_t>*>(leafSlice.get());
                        std::vector<std::optional<int32_t>> elems;
                        for (int32_t e = 0; e < iv->GetSize(); ++e) {
                            if (iv->IsNull(e)) {
                                elems.emplace_back(std::nullopt);
                            } else {
                                elems.emplace_back(iv->GetValue(e));
                            }
                        }
                        entry.emplace_back(std::move(elems));
                    }
                    groupEntries.push_back(std::move(entry));
                }
            }
        }
        for (auto& [k, entries] : actual) {
            std::sort(entries.begin(), entries.end());
        }
        return actual;
    };

    const std::vector<InnerArr> rowA{std::vector<std::optional<int32_t>>{7}, std::vector<std::optional<int32_t>>{}};
    const std::vector<InnerArr> rowEmpty{};
    const std::vector<InnerArr> rowNulls{std::vector<std::optional<int32_t>>{std::nullopt, 5}, std::nullopt};
    const std::vector<InnerArr> rowOneEmpty{std::vector<std::optional<int32_t>>{}};
    const std::vector<InnerArr> rowOneNull{std::nullopt};

    const std::vector<std::pair<int64_t, NestedRow>> phase0Rows{
        {1, rowA}, {1, rowEmpty}, {1, std::nullopt}, {1, rowNulls}, {2, std::nullopt},
    };
    const std::vector<std::pair<int64_t, NestedRow>> phase1Rows{
        {1, rowA},
        {1, rowOneEmpty},
        {1, rowOneNull},
    };

    for (const uint32_t func : {OMNI_AGGREGATION_TYPE_COLLECT_LIST, OMNI_AGGREGATION_TYPE_COLLECT_SET}) {
        for (const bool withReclaim : {false, true}) {
            SCOPED_TRACE(::testing::Message() << "array<array<int>> func=" << func << " reclaim=" << withReclaim);
            AggPressureListener listener;
            mem::OmniTaskMemoryPool task(&listener);
            listener.pool = &task;
            listener.localLimit = 6LL << 30;

            std::vector<uint32_t> groupBy{0};
            DataTypes groupTypes(std::vector<DataTypePtr>{LongType()});
            std::vector<std::vector<uint32_t>> columns{{1}};
            std::vector<DataTypes> aggInTypes{DataTypes(std::vector<DataTypePtr>{nestedArrType})};
            std::vector<DataTypes> aggOutTypes{
                DataTypes(std::vector<DataTypePtr>{std::make_shared<ArrayType>(nestedArrType)})};
            std::vector<uint32_t> funcs{func};
            std::vector<uint32_t> maskCols{UINT32_MAX};
            std::vector<bool> raw{true};
            std::vector<bool> partialOut{false};
            std::vector<int8_t> filters{0};
            OperatorConfig config(SparkSpillConfig(path, 32ULL << 20, INT32_MAX));
            config.SetUbPolicy(Query("hashagg", false, "6g").ubPolicy(mem::UbOperator::HashAgg));
            HashAggregationOperatorFactory factory(groupBy, groupTypes, columns, aggInTypes, aggOutTypes, funcs,
                                                   maskCols, raw, partialOut, filters, config,
                                                   AggregationNode::Step::K_SINGLE);
            ASSERT_EQ(factory.Init(), OMNI_STATUS_NORMAL);
            auto agg = Create<HashAggregationOperator>(factory, &task);

            AddTaskInput(*agg, buildBatch(&task, phase0Rows));
            if (withReclaim) {
                task.releaseUnusedReservation();
                listener.localLimit = listener.billed;
                const int64_t freed = task.reclaim(1);
                EXPECT_GT(freed, 0);
                listener.billed -= freed;
                EXPECT_GT(agg->GetDiskSpilledBytes(), 0u);
                listener.localLimit = 6LL << 30;
            }
            AddTaskInput(*agg, buildBatch(&task, phase1Rows));
            agg->noMoreInput();

            std::vector<std::unique_ptr<VectorBatch>> outs;
            while (!agg->isFinished()) {
                auto out = NextTaskOutput(*agg);
                if (!out) {
                    break;
                }
                outs.push_back(std::move(out));
            }
            auto actual = decodeOutput(outs);
            ASSERT_EQ(actual.size(), 2u);
            EXPECT_TRUE(actual[2].empty());

            std::vector<std::vector<InnerArr>> expected1 =
                (func == OMNI_AGGREGATION_TYPE_COLLECT_LIST) ?
                    std::vector<std::vector<InnerArr>>{rowA, rowA, rowEmpty, rowNulls, rowOneEmpty, rowOneNull} :
                    std::vector<std::vector<InnerArr>>{rowA, rowEmpty, rowNulls, rowOneEmpty, rowOneNull};
            std::sort(expected1.begin(), expected1.end());
            EXPECT_EQ(actual[1], expected1);

            outs.clear();
            agg.reset();
            EXPECT_EQ(task.currentBytes(), 0);
            task.releaseUnusedReservation();
            EXPECT_EQ(task.reservedBytes(), 0);
        }
    }
}
} // namespace
} // namespace omniruntime::test::ubspill
