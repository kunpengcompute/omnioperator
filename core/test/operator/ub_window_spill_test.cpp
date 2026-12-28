/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: Window partition boundaries and paged disk restore regressions.
 */
#include <string_view>
#include "memory/global_mem_tracker.h"
#include "operator/window/window_expr.h"
#include "ub_sort_spill_test_util.h"
#include "vector/dictionary_container.h"

namespace omniruntime::test::ubspill {
namespace {
class WindowBudget {
public:
    explicit WindowBudget(int64_t bytes)
    {
        mem::SetGlobalMemoryLimit(bytes);
    }
    ~WindowBudget()
    {
        mem::SetGlobalMemoryLimit(saved);
    }

private:
    const int64_t saved = mem::GetGlobalMemoryLimit();
};

class WindowAllocationListener final : public mem::PoolListener {
public:
    bool wouldSpill(int64_t) override
    {
        if (cancel) {
            throw std::runtime_error("cancelled during window reservation");
        }
        return false;
    }

    void allocationChanged(int64_t bytes) override
    {
        const auto request = op::CurrentReservationRequest();
        if (bytes > 0 && cancel && request.site != nullptr &&
            std::string_view(request.site) == "WindowOperator::ReserveForInput") {
            throw std::runtime_error("cancelled during window reservation");
        }
        largest = std::max(largest, bytes);
    }
    int64_t largest = 0;
    bool cancel = false;
};

class UbWindowSpillTest : public SortedSpillTest {
protected:
    std::unique_ptr<WindowWithExprOperatorFactory> WindowFactory(const config::QueryConfig& query)
    {
        using Ints = std::vector<int32_t>;
        auto result = std::make_shared<DataTypes>(std::vector<DataTypePtr>{LongType()});
        auto all = std::make_shared<DataTypes>(std::vector<DataTypePtr>{LongType(), LongType(), LongType()});
        auto plan = std::make_shared<WindowNode>(
            "window", Ints{OMNI_WINDOW_TYPE_ROW_NUMBER}, Ints{0}, Ints{}, Ints{1}, Ints{0}, Ints{0}, 0, 100, result,
            all, std::vector<ExprPtr>{}, Ints{OMNI_FRAME_TYPE_RANGE}, Ints{OMNI_FRAME_BOUND_UNBOUNDED_PRECEDING},
            Ints{-1}, Ints{OMNI_FRAME_BOUND_CURRENT_ROW}, Ints{-1}, std::vector<WindowFunctionOptions>(1), input);
        return std::unique_ptr<WindowWithExprOperatorFactory>(
            WindowWithExprOperatorFactory::CreateWindowWithExprOperatorFactory(plan, query));
    }

    void CheckPageLimit()
    {
        // 64 KiB per page: 4096 input rows, 2730 projected rows. The first
        // partition crosses both boundaries and the second starts mid-page.
        WindowBudget budget(512 << 10);
        constexpr int32_t rows = 10001;
        constexpr int32_t boundary = 6003;
        constexpr int32_t outputRows = (64 << 10) / (3 * sizeof(int64_t));
        WindowAllocationListener listener;
        mem::OmniTaskMemoryPool task(&listener);
        auto factory = WindowFactory(Query(""));
        auto node = Create<WindowWithExprOperator>(*factory, &task);
        auto batch = std::make_unique<VectorBatch>(rows);
        auto* keys = new Vector<int64_t>(rows, &task);
        batch->Append(keys);
        auto* values = new Vector<int64_t>(rows, &task);
        batch->Append(values);
        for (int32_t i = 0; i < rows; ++i) {
            keys->SetValue(i, i < boundary ? 1 : 2);
            values->SetValue(i, rows - i);
        }
        node->AddInput(batch.release());
        task.reclaim(1);
        ASSERT_GT(node->GetDiskSpilledBytes(), 0u);
        node->noMoreInput();
        listener.largest = 0;
        int32_t seen = 0;
        while (!node->isFinished()) {
            auto out = Next(*node);
            ASSERT_NE(out, nullptr);
            ASSERT_LT(seen, rows);
            ASSERT_EQ(out->GetRowCount(), std::min(rows - seen, outputRows));
            for (int32_t i = 0; i < out->GetRowCount(); ++i, ++seen) {
                ASSERT_EQ(Value(*out, 0, i), seen < boundary ? 1 : 2);
                ASSERT_EQ(Value(*out, 1, i), rows - seen);
                ASSERT_EQ(Value(*out, 2, i), seen < boundary ? seen + 1 : seen - boundary + 1);
            }
        }
        EXPECT_EQ(seen, rows);
        // Both the serialized reader batch and the partition restore vectors
        // use this pool. Neither allocation may exceed one column page.
        EXPECT_LE(listener.largest, 4096 * sizeof(int64_t));
        node.reset();
        EXPECT_EQ(task.currentBytes(), 0);
    }
};

TEST_F(UbWindowSpillTest, CapsReadWriteAndOutputAcrossDiskRuns)
{
    CheckPageLimit();
}

TEST_F(UbWindowSpillTest, UsesExistingTaskReservationThroughFirstInMemoryOutput)
{
    auto factory = WindowFactory(Query(""));
    auto node = Create<WindowWithExprOperator>(*factory);
    node->AddInput(Pairs({{1, 10}, {1, 20}}));
    node->noMoreInput();
    ASSERT_TRUE(pool()->maybeReserve(1));
    const int calls = listener()->callCount;
    auto out = Next(*node);
    ASSERT_NE(out, nullptr);
    ASSERT_EQ(out->GetRowCount(), 2);
    EXPECT_EQ(Value(*out, 1, 0), 20);
    EXPECT_EQ(Value(*out, 2, 1), 2);
    EXPECT_EQ(pool()->availableReservation(), 0);
    EXPECT_EQ(listener()->callCount, calls + 1); // one release, no new grant
    EXPECT_EQ(node->GetSpilledBytes(), 0u);
}

TEST_F(UbWindowSpillTest, FailedInputProbeReleasesOnlyTheUnacceptedProjection)
{
    WindowAllocationListener listener;
    mem::OmniTaskMemoryPool task(&listener);
    auto factory = WindowFactory(Query(""));
    auto node = Create<WindowWithExprOperator>(*factory, &task);
    node->AddInput(Pairs({{1, 10}, {1, 20}}, &task));
    const auto before = task.currentBytes();
    ASSERT_GT(before, 0);
    auto* incoming = Pairs({{1, 30}}, &task);
    task.releaseUnusedReservation();
    listener.cancel = true;
    EXPECT_THROW(node->AddInput(incoming), std::runtime_error);
    listener.cancel = false;
    EXPECT_EQ(task.currentBytes(), before);
    EXPECT_EQ(node->GetSpilledBytes(), 0u);
    node.reset();
    EXPECT_EQ(task.currentBytes(), 0);
}

TEST_F(UbWindowSpillTest, GlobalWindowWithoutOrderingSurvivesForcedSpill)
{
    using Ints = std::vector<int32_t>;
    auto result = std::make_shared<DataTypes>(std::vector<DataTypePtr>{LongType()});
    auto all = std::make_shared<DataTypes>(std::vector<DataTypePtr>{LongType(), LongType(), LongType()});
    auto plan = std::make_shared<WindowNode>(
        "window", Ints{OMNI_WINDOW_TYPE_ROW_NUMBER}, Ints{}, Ints{}, Ints{}, Ints{}, Ints{}, 0, 100, result, all,
        std::vector<ExprPtr>{}, Ints{OMNI_FRAME_TYPE_RANGE}, Ints{OMNI_FRAME_BOUND_UNBOUNDED_PRECEDING}, Ints{-1},
        Ints{OMNI_FRAME_BOUND_CURRENT_ROW}, Ints{-1}, std::vector<WindowFunctionOptions>(1), input);
    std::unique_ptr<WindowWithExprOperatorFactory> factory(
        WindowWithExprOperatorFactory::CreateWindowWithExprOperatorFactory(plan, Query("")));
    auto node = Create<WindowWithExprOperator>(*factory);
    node->AddInput(Pairs({{2, 30}, {1, 20}}));
    pool()->reclaim(1);
    ASSERT_GT(node->GetDiskSpilledBytes(), 0u);
    node->noMoreInput();
    auto out = Next(*node);
    ASSERT_NE(out, nullptr);
    ASSERT_EQ(out->GetRowCount(), 2);
    EXPECT_EQ(Value(*out, 1, 0), 30);
    EXPECT_EQ(Value(*out, 1, 1), 20);
    EXPECT_EQ(Value(*out, 2, 0), 1);
    EXPECT_EQ(Value(*out, 2, 1), 2);
}

TEST_F(UbWindowSpillTest, RowNumberResetsAtPartitionBoundaryAcrossCompressedDiskRuns)
{
    auto factory = WindowFactory(Query("", true));
    auto window = Create<WindowWithExprOperator>(*factory);
    window->AddInput(Pairs({{2, 20}, {1, 10}}));
    pool()->reclaim(1);
    const auto firstDisk = window->GetDiskSpilledBytes();
    ASSERT_GT(firstDisk, 0u);
    window->AddInput(Pairs({{1, 30}, {2, 10}}));
    pool()->reclaim(1);
    ASSERT_GT(window->GetDiskSpilledBytes(), firstDisk);
    window->AddInput(Pairs({{2, 30}, {1, 20}}));
    window->noMoreInput();
    auto output = Next(*window);
    ASSERT_NE(output, nullptr);
    ASSERT_EQ(output->GetRowCount(), 6);
    ASSERT_EQ(output->GetVectorCount(), 3);
    for (int32_t row = 0; row < 6; ++row) {
        EXPECT_EQ(Value(*output, 0, row), 1 + row / 3);
        EXPECT_EQ(Value(*output, 1, row), 30 - 10 * (row % 3));
        EXPECT_EQ(Value(*output, 2, row), 1 + row % 3);
    }
    EXPECT_TRUE(window->isFinished());
    EXPECT_EQ(window->stats().spilledRows, 6u);
    EXPECT_EQ(window->stats().spilledFiles, 3u);
    EXPECT_GT(window->stats().spilledBytes, 0u);
    EXPECT_EQ(window->stats().diskSpilledBytes, window->stats().spilledBytes);
}

TEST_F(UbWindowSpillTest, APartitionCanCrossRestorePagesAndOutputBatches)
{
    auto factory = WindowFactory(Query(""));
    auto window = Create<WindowWithExprOperator>(*factory);
    constexpr int32_t rows = 80000;
    constexpr int32_t boundary = 70000;
    for (int32_t parity = 0; parity < 2; ++parity) {
        auto inputBatch = std::make_unique<VectorBatch>(rows / 2);
        auto* partitions = new Vector<int64_t>(rows / 2, pool());
        inputBatch->Append(partitions);
        auto* values = new Vector<int64_t>(rows / 2, pool());
        inputBatch->Append(values);
        for (int32_t row = 0; row < rows / 2; ++row) {
            const int32_t index = 2 * row + parity;
            partitions->SetValue(row, index < boundary ? 1 : 2);
            values->SetValue(row, rows - index);
        }
        window->AddInput(inputBatch.release());
        pool()->reclaim(1);
    }
    ASSERT_GT(window->GetDiskSpilledBytes(), 0u);
    window->noMoreInput();
    int32_t seen = 0;
    while (!window->isFinished()) {
        auto output = Next(*window);
        ASSERT_NE(output, nullptr);
        ASSERT_GT(output->GetRowCount(), 0);
        for (int32_t row = 0; row < output->GetRowCount(); ++row, ++seen) {
            ASSERT_LT(seen, rows);
            ASSERT_EQ(Value(*output, 0, row), seen < boundary ? 1 : 2);
            ASSERT_EQ(Value(*output, 1, row), rows - seen);
            ASSERT_EQ(Value(*output, 2, row), seen < boundary ? seen + 1 : seen - boundary + 1);
        }
    }
    EXPECT_EQ(seen, rows);
    EXPECT_EQ(window->stats().spilledRows, rows);
}

TEST_F(UbWindowSpillTest, SingleColFlatAndDictInplaceZeroHeadroomReclaimAndFinalDenial)
{
    auto singleTypes = std::make_shared<DataTypes>(std::vector<DataTypePtr>{LongType()});
    auto singleInput = std::make_shared<ValueStreamNode>("single", singleTypes, nullptr);
    using Ints = std::vector<int32_t>;
    auto result = std::make_shared<DataTypes>(std::vector<DataTypePtr>{LongType()});
    auto all = std::make_shared<DataTypes>(std::vector<DataTypePtr>{LongType(), LongType()});
    auto singlePlan = std::make_shared<WindowNode>(
        "window", Ints{OMNI_WINDOW_TYPE_ROW_NUMBER}, Ints{}, Ints{}, Ints{0}, Ints{1}, Ints{1}, 0, 100, result, all,
        std::vector<ExprPtr>{}, Ints{OMNI_FRAME_TYPE_RANGE}, Ints{OMNI_FRAME_BOUND_UNBOUNDED_PRECEDING}, Ints{-1},
        Ints{OMNI_FRAME_BOUND_CURRENT_ROW}, Ints{-1}, std::vector<WindowFunctionOptions>(1), singleInput);

    auto makeFlatBatch = [&](mem::OmniTaskMemoryPool* task) {
        auto b = std::make_unique<VectorBatch>(3);
        auto* col = new Vector<int64_t>(3, task);
        col->SetValue(0, 30);
        col->SetNull(1);
        col->SetValue(2, 10);
        b->Append(col);
        return b.release();
    };
    auto makeDictBatch = [&](mem::OmniTaskMemoryPool* task) {
        auto dict = std::make_shared<vec::AlignedBuffer<int64_t>>(2, task->getBoundAllocator(), false);
        dict->GetBuffer()[0] = 5;
        dict->GetBuffer()[1] = 20;
        std::vector<int32_t> ids{1, 0, 0};
        auto nulls = std::make_unique<vec::NullsBuffer>(3);
        nulls->SetNull(0, false);
        nulls->SetNull(1, true);
        nulls->SetNull(2, false);
        auto container = std::make_shared<vec::DictionaryContainer<int64_t>>(ids.data(), 3, std::move(dict), 2, 0);
        auto* col = new Vector<vec::DictionaryContainer<int64_t>>(3, container, nulls.get(), task);
        auto b = std::make_unique<VectorBatch>(3);
        b->Append(col);
        return b.release();
    };

    for (const bool finalDenial : {false, true}) {
        SCOPED_TRACE(finalDenial);
        struct StrictWindowListener final : public mem::PoolListener {
            bool wouldSpill(int64_t delta) override
            {
                return delta > 0 && delta > limit - billed;
            }
            void allocationChanged(int64_t delta) override
            {
                if (delta > 0 && forbidPositive) {
                    ++unexpectedPositive;
                    throw mem::ReservationDenied("unexpected positive delta in off-pool inplace window spill");
                }
                if (wouldSpill(delta)) {
                    ++denials;
                    limit = 6LL << 30;
                    if (reclaimPool != nullptr) {
                        forbidPositive = true;
                        const int64_t freed = reclaimPool->reclaim(delta);
                        forbidPositive = false;
                        billed -= freed;
                    }
                    throw mem::ReservationDenied("window final reservation denied");
                }
                billed += delta;
            }
            int64_t limit = 6LL << 30;
            int64_t billed = 0;
            int denials = 0;
            int unexpectedPositive = 0;
            bool forbidPositive = false;
            mem::OmniTaskMemoryPool* reclaimPool = nullptr;
        } listener;
        mem::OmniTaskMemoryPool task(&listener);
        std::unique_ptr<WindowWithExprOperatorFactory> factory(
            WindowWithExprOperatorFactory::CreateWindowWithExprOperatorFactory(singlePlan, Query("")));
        auto node = Create<WindowWithExprOperator>(*factory, &task);
        node->AddInput(makeFlatBatch(&task));
        node->AddInput(makeDictBatch(&task));

        if (!finalDenial) {
            task.releaseUnusedReservation();
            listener.forbidPositive = true;
            const int64_t freed = task.reclaim(1);
            listener.forbidPositive = false;
            listener.billed -= freed;
            EXPECT_GT(freed, 0);
            EXPECT_EQ(listener.unexpectedPositive, 0);
            EXPECT_GT(node->GetSpilledBytes(), 0u);
        } else {
            node->noMoreInput();
            task.releaseUnusedReservation();
            listener.limit = listener.billed;
            listener.reclaimPool = &task;
            std::unique_ptr<VectorBatch> out;
            {
                op::Operator::NonReclaimableSection guard(node.get());
                out = Next(*node);
            }
            ASSERT_NE(out, nullptr);
            EXPECT_EQ(listener.denials, 1);
            EXPECT_EQ(listener.unexpectedPositive, 0);
            EXPECT_EQ(node->stats().spilledRows, 6u);
            ASSERT_EQ(out->GetRowCount(), 6);
            auto* col0 = static_cast<Vector<int64_t>*>(out->Get(0));
            EXPECT_TRUE(col0->IsNull(0));
            EXPECT_TRUE(col0->IsNull(1));
            EXPECT_EQ(col0->GetValue(2), 5);
            EXPECT_EQ(col0->GetValue(3), 10);
            EXPECT_EQ(col0->GetValue(4), 20);
            EXPECT_EQ(col0->GetValue(5), 30);
            for (int32_t r = 0; r < 6; ++r) {
                EXPECT_EQ(Value(*out, 1, r), r + 1);
            }
            out.reset();
            node.reset();
            task.releaseAllReservation();
            EXPECT_EQ(task.currentBytes(), 0);
            EXPECT_EQ(listener.billed, 0);
            continue;
        }

        node->noMoreInput();
        auto out = Next(*node);
        ASSERT_NE(out, nullptr);
        ASSERT_EQ(out->GetRowCount(), 6);
        auto* col0 = static_cast<Vector<int64_t>*>(out->Get(0));
        EXPECT_TRUE(col0->IsNull(0));
        EXPECT_TRUE(col0->IsNull(1));
        EXPECT_EQ(col0->GetValue(2), 5);
        EXPECT_EQ(col0->GetValue(3), 10);
        EXPECT_EQ(col0->GetValue(4), 20);
        EXPECT_EQ(col0->GetValue(5), 30);
        for (int32_t r = 0; r < 6; ++r) {
            EXPECT_EQ(Value(*out, 1, r), r + 1);
        }
        EXPECT_EQ(node->stats().spilledRows, 6u);
        out.reset();
        node.reset();
        EXPECT_EQ(task.currentBytes(), 0);
    }
}
} // namespace
} // namespace omniruntime::test::ubspill
