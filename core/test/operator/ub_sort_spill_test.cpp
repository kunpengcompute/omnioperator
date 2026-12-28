/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: Operator-level disk spill and merge regression for Sort.
 */
#include "operator/sort/sort_expr.h"
#include "ub_sort_spill_test_util.h"
#include "vector/array_vector.h"
#include "vector/dictionary_container.h"
#include "vector/map_vector.h"
#include "vector/row_vector.h"

namespace omniruntime::test::ubspill {
namespace {
class UbSortSpillTest : public SortedSpillTest {
protected:
    expressions::FieldExpr key{0, type::LongType()};
    std::vector<ExprPtr> keys{&key};
    std::shared_ptr<OrderByNode> plan = std::make_shared<OrderByNode>(
        "sort", std::vector<int32_t>{0}, std::vector<int32_t>{1}, std::vector<int32_t>{1}, input, keys);
};

TEST_F(UbSortSpillTest, PlainSortReclaimsRunsAndMergesTheResidentTail)
{
    const auto query = Query("");
    std::unique_ptr<SortOperatorFactory> factory(SortOperatorFactory::CreateSortOperatorFactory(plan, query));
    auto node = Create<SortOperator>(*factory);
    ASSERT_EQ(node->Init(), OMNI_STATUS_NORMAL);
    EXPECT_EQ(provider->attempts.load(), 0);
    node->AddInput(Pairs({{6, 60}, {3, 30}}));
    EXPECT_EQ(provider->attempts.load(), 0);
    pool()->reclaim(1);
    const auto firstBytes = node->GetDiskSpilledBytes();
    ASSERT_GT(firstBytes, 0u);
    node->AddInput(Pairs({{5, 50}, {1, 10}}));
    pool()->reclaim(1);
    ASSERT_GT(node->GetDiskSpilledBytes(), firstBytes);
    EXPECT_EQ(provider->attempts.load(), 0);
    node->AddInput(Pairs({{4, 40}, {2, 20}}));
    node->noMoreInput();
    auto output = Next(*node);
    ASSERT_NE(output, nullptr);
    ASSERT_EQ(output->GetRowCount(), 6);
    for (int32_t row = 0; row < 6; ++row) {
        EXPECT_EQ(Value(*output, 0, row), row + 1);
        EXPECT_EQ(Value(*output, 1, row), 10 * (row + 1));
    }
    EXPECT_TRUE(node->isFinished());
    EXPECT_EQ(node->stats().spilledFiles, 3u);
    EXPECT_EQ(node->stats().spilledRows, 6u);
    EXPECT_EQ(node->stats().spilledBytes, node->GetDiskSpilledBytes());
    EXPECT_EQ(node->stats().diskSpilledBytes, node->GetDiskSpilledBytes());
}

TEST_F(UbSortSpillTest, FailedLastRunDoesNotPublishPartialOutputOrInflateMetrics)
{
    std::unique_ptr<SortOperatorFactory> factory(
        SortOperatorFactory::CreateSortOperatorFactory(plan, Query("", false, "4m", 64)));
    auto node = Create<SortOperator>(*factory);
    ASSERT_EQ(node->Init(), OMNI_STATUS_NORMAL);
    node->AddInput(Pairs({{3, 30}, {1, 10}}));
    pool()->reclaim(1);
    const auto bytes = node->GetDiskSpilledBytes();
    ASSERT_GT(bytes, 0u);
    node->AddInput(Pairs({{4, 40}, {2, 20}}));
    node->noMoreInput();
    VectorBatch* output = nullptr;
    EXPECT_THROW(node->GetOutput(&output), exception::OmniException);
    EXPECT_EQ(output, nullptr);
    EXPECT_EQ(node->stats().spilledBytes, bytes);
    EXPECT_EQ(node->stats().diskSpilledBytes, bytes);
    EXPECT_EQ(node->stats().spilledRows, 2u);
    EXPECT_EQ(node->GetDiskSpilledBytes(), bytes);
}

namespace {
VectorBatch* MakeSingleLongFlatBatch(mem::OmniTaskMemoryPool* task,
                                     std::initializer_list<std::pair<bool, int64_t>> rows)
{
    const auto n = static_cast<int32_t>(rows.size());
    auto batch = std::make_unique<VectorBatch>(n);
    auto* col = new Vector<int64_t>(n, task);
    int32_t i = 0;
    for (const auto& [isNull, val] : rows) {
        if (isNull) {
            col->SetNull(i);
        } else {
            col->SetValue(i, val);
        }
        ++i;
    }
    batch->Append(col);
    return batch.release();
}

VectorBatch* MakeSingleLongDictBatch(mem::OmniTaskMemoryPool* task,
                                     std::initializer_list<std::pair<bool, int64_t>> rows,
                                     std::initializer_list<int64_t> dictVals)
{
    const auto n = static_cast<int32_t>(rows.size());
    const auto dSize = static_cast<int32_t>(dictVals.size());
    auto dict = std::make_shared<vec::AlignedBuffer<int64_t>>(dSize, task->getBoundAllocator(), false);
    int32_t di = 0;
    for (int64_t dv : dictVals) {
        dict->GetBuffer()[di++] = dv;
    }
    std::vector<int32_t> ids(n, 0);
    auto nulls = std::make_unique<vec::NullsBuffer>(n);
    int32_t i = 0;
    for (const auto& [isNull, idx] : rows) {
        if (isNull) {
            nulls->SetNull(i, true);
            ids[i] = 0;
        } else {
            nulls->SetNull(i, false);
            ids[i] = static_cast<int32_t>(idx);
        }
        ++i;
    }
    auto container = std::make_shared<vec::DictionaryContainer<int64_t>>(ids.data(), n, std::move(dict), dSize, 0);
    auto* dictVec = new Vector<vec::DictionaryContainer<int64_t>>(n, container, nulls.get(), task);
    auto batch = std::make_unique<VectorBatch>(n);
    batch->Append(dictVec);
    return batch.release();
}

// Strict listener for single-column inplace sort spill: tracks positive deltas
// while off-pool PrepareInplaceSort runs and rejects any unauthorized growth
// under zero local headroom.
class InplaceSortBudgetListener final : public mem::PoolListener {
public:
    bool wouldSpill(int64_t delta) override
    {
        return delta > 0 && delta > limit - billed;
    }

    void allocationChanged(int64_t delta) override
    {
        if (delta > 0 && forbidPositive) {
            ++unexpectedPositive;
            throw mem::ReservationDenied("unexpected positive charge during off-pool inplace prepare");
        }
        if (wouldSpill(delta)) {
            ++denials;
            if (openAfterDenial) {
                limit = 6LL << 30;
            }
            if (reclaimPool != nullptr) {
                forbidPositive = true;
                const int64_t freed = reclaimPool->reclaim(delta);
                forbidPositive = false;
                billed -= freed;
            }
            throw mem::ReservationDenied("sort final reservation denied");
        }
        billed += delta;
    }

    int64_t limit = 6LL << 30;
    int64_t billed = 0;
    int denials = 0;
    int unexpectedPositive = 0;
    bool forbidPositive = false;
    bool openAfterDenial = false;
    mem::OmniTaskMemoryPool* reclaimPool = nullptr;
};
} // namespace

TEST_F(UbSortSpillTest, SingleColFlatAndDictInplaceZeroHeadroomReclaimAndFinalDenial)
{
    for (const bool testFinalDenial : {false, true}) {
        SCOPED_TRACE(testFinalDenial);
        InplaceSortBudgetListener listener;
        mem::OmniTaskMemoryPool task(&listener);
        auto singleTypes = std::make_shared<DataTypes>(std::vector<DataTypePtr>{LongType()});
        int32_t outputCols[] = {0};
        int32_t sortCols[] = {0};
        int32_t ascending[] = {1};
        int32_t nullsFirst[] = {1};
        OperatorConfig cfg(SparkSpillConfig(path, 32ULL << 20, INT32_MAX));
        SortOperatorFactory factory(*singleTypes, outputCols, 1, sortCols, ascending, nullsFirst, 1, cfg);
        auto node = Create<SortOperator>(factory, &task);
        ASSERT_EQ(node->Init(), OMNI_STATUS_NORMAL);

        node->AddInput(MakeSingleLongFlatBatch(&task, {{false, 30}, {true, 0}, {false, 10}}));
        // Non-sparse dictionary with NULL row.
        node->AddInput(MakeSingleLongDictBatch(&task, {{false, 1}, {true, 0}, {false, 0}}, {5, 20}));

        if (!testFinalDenial) {
            task.releaseUnusedReservation();
            listener.forbidPositive = true;
            const int64_t freed = task.reclaim(1);
            listener.forbidPositive = false;
            listener.billed -= freed;
            EXPECT_GT(freed, 0);
            EXPECT_EQ(listener.unexpectedPositive, 0);
            EXPECT_EQ(listener.denials, 0);
            EXPECT_GT(node->stats().spilledRows, 0u);
        } else {
            node->noMoreInput();
            task.releaseUnusedReservation();
            listener.limit = listener.billed;
            listener.openAfterDenial = true;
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
            auto* col = static_cast<Vector<int64_t>*>(out->Get(0));
            EXPECT_TRUE(col->IsNull(0));
            EXPECT_TRUE(col->IsNull(1));
            EXPECT_EQ(col->GetValue(2), 5);
            EXPECT_EQ(col->GetValue(3), 10);
            EXPECT_EQ(col->GetValue(4), 20);
            EXPECT_EQ(col->GetValue(5), 30);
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
        auto* col = static_cast<Vector<int64_t>*>(out->Get(0));
        EXPECT_TRUE(col->IsNull(0));
        EXPECT_TRUE(col->IsNull(1));
        EXPECT_EQ(col->GetValue(2), 5);
        EXPECT_EQ(col->GetValue(3), 10);
        EXPECT_EQ(col->GetValue(4), 20);
        EXPECT_EQ(col->GetValue(5), 30);
        out.reset();
        node.reset();
        EXPECT_EQ(task.currentBytes(), 0);
    }
}

TEST_F(UbSortSpillTest, ArrayCompareAndSpillCopyDoNotAllocateOnPoolDuringReclaim)
{
    // Part 1: PagesIndex sorting directly on an OMNI_ARRAY key triggers OperatorUtil::CompareArrayValue
    // and complex spill copy without charging positive pool delta.
    InplaceSortBudgetListener listener;
    mem::OmniTaskMemoryPool task(&listener);
    auto makeArrayBatch = [&](const std::vector<std::pair<std::vector<std::pair<bool, int32_t>>, int64_t>>& rows) {
        const auto n = static_cast<int32_t>(rows.size());
        auto batch = std::make_unique<VectorBatch>(n);
        auto elems = std::shared_ptr<BaseVector>(new Vector<int32_t>(0, &task));
        auto* arr = new vec::ArrayVector(n, elems, &task);
        auto* vals = new Vector<int64_t>(n, &task);
        for (int32_t r = 0; r < n; ++r) {
            if (rows[r].second < 0) {
                arr->SetNull(r);
                vals->SetValue(r, rows[r].second);
            } else {
                const auto& vec = rows[r].first;
                std::unique_ptr<Vector<int32_t>> rowElems(
                    new Vector<int32_t>(static_cast<int32_t>(vec.size()), nullptr));
                for (size_t j = 0; j < vec.size(); ++j) {
                    if (vec[j].first) {
                        rowElems->SetNull(static_cast<int32_t>(j));
                    } else {
                        rowElems->SetValue(static_cast<int32_t>(j), vec[j].second);
                    }
                }
                arr->SetValue(r, rowElems.get());
                vals->SetValue(r, rows[r].second);
            }
        }
        batch->Append(arr);
        batch->Append(vals);
        return batch.release();
    };

    auto arrayKeyTypes =
        std::make_shared<DataTypes>(std::vector<DataTypePtr>{std::make_shared<ArrayType>(IntType()), LongType()});
    {
        PagesIndex pages(*arrayKeyTypes, false, false, false, &task);
        pages.AddVecBatch(makeArrayBatch({
            {{{false, 3}, {false, 1}}, 31},
            {{}, -1},                      // NULL array -> ordered first
            {{{false, 1}, {true, 0}}, 10}, // [1, NULL]
            {{{false, 1}, {false, 2}}, 12},
        }));
        pages.Prepare();
        task.releaseUnusedReservation();
        listener.forbidPositive = true;
        int32_t sortCol = 0;
        int32_t asc = 1;
        int32_t nullFirst = 1;
        pages.Sort(&sortCol, &asc, &nullFirst, 1, 0, pages.GetRowCount());
        auto scratch = std::make_unique<VectorBatch>(4);
        VectorHelper::AppendVectors(scratch.get(), *arrayKeyTypes, 4, nullptr);
        int32_t outCols[] = {0, 1};
        pages.GetOutput(outCols, 2, scratch.get(), arrayKeyTypes->GetIds(), 0, 4);
        EXPECT_EQ(listener.unexpectedPositive, 0);
        EXPECT_TRUE(scratch->Get(0)->IsNull(0));
        EXPECT_EQ(Value(*scratch, 1, 0), -1);
        EXPECT_EQ(Value(*scratch, 1, 1), 10);
        EXPECT_EQ(Value(*scratch, 1, 2), 12);
        EXPECT_EQ(Value(*scratch, 1, 3), 31);
        listener.forbidPositive = false;
        pages.Clear();
        scratch.reset();
        EXPECT_EQ(task.currentBytes(), 0);
    }

    // Part 2: Full SortOperator spill+merge with ARRAY payload column under zero-headroom reclaim.
    int32_t outputCols[] = {0, 1};
    int32_t sortCols[] = {1};
    int32_t ascending[] = {1};
    int32_t nullsFirst[] = {1};
    OperatorConfig cfg(SparkSpillConfig(path, 32ULL << 20, INT32_MAX));
    SortOperatorFactory factory(*arrayKeyTypes, outputCols, 2, sortCols, ascending, nullsFirst, 1, cfg);
    auto node = Create<SortOperator>(factory, &task);
    ASSERT_EQ(node->Init(), OMNI_STATUS_NORMAL);

    node->AddInput(makeArrayBatch({
        {{{false, 3}, {false, 1}}, 31},
        {{}, -1},
        {{{false, 1}, {true, 0}}, 10},
        {{{false, 1}, {false, 2}}, 12},
    }));
    task.releaseUnusedReservation();
    listener.forbidPositive = true;
    const int64_t freed = task.reclaim(1);
    listener.forbidPositive = false;
    listener.billed -= freed;
    EXPECT_GT(freed, 0);
    EXPECT_EQ(listener.unexpectedPositive, 0);
    EXPECT_GT(node->stats().spilledRows, 0u);

    node->noMoreInput();
    auto out = Next(*node);
    ASSERT_NE(out, nullptr);
    ASSERT_EQ(out->GetRowCount(), 4);
    EXPECT_TRUE(out->Get(0)->IsNull(0));
    EXPECT_EQ(Value(*out, 1, 0), -1);
    EXPECT_EQ(Value(*out, 1, 1), 10);
    EXPECT_EQ(Value(*out, 1, 2), 12);
    EXPECT_EQ(Value(*out, 1, 3), 31);
    auto* outArr = static_cast<vec::ArrayVector*>(out->Get(0));
    auto* outElems = static_cast<Vector<int32_t>*>(outArr->GetElementVector().get());
    EXPECT_EQ(outArr->GetSize(1), 2);
    EXPECT_EQ(outElems->GetValue(static_cast<int32_t>(outArr->GetOffset(1))), 1);
    EXPECT_TRUE(outElems->IsNull(static_cast<int32_t>(outArr->GetOffset(1) + 1)));
    EXPECT_EQ(outArr->GetSize(2), 2);
    EXPECT_EQ(outElems->GetValue(static_cast<int32_t>(outArr->GetOffset(2))), 1);
    EXPECT_EQ(outElems->GetValue(static_cast<int32_t>(outArr->GetOffset(2) + 1)), 2);
    EXPECT_EQ(outArr->GetSize(3), 2);
    EXPECT_EQ(outElems->GetValue(static_cast<int32_t>(outArr->GetOffset(3))), 3);
    EXPECT_EQ(outElems->GetValue(static_cast<int32_t>(outArr->GetOffset(3) + 1)), 1);
    out.reset();
    node.reset();
    EXPECT_EQ(task.currentBytes(), 0);
}

TEST_F(UbSortSpillTest, ReusedSpillBatchClearsStaleNullBitsAcrossComplexRows)
{
    // Regression for P0: within one spill run, Spiller reuses its scratch VectorBatch across
    // LimitRowsPerBatch(1) writes. Row 0 sets nested element NULL bits; row 1 must clear them.
    InplaceSortBudgetListener listener;
    mem::OmniTaskMemoryPool task(&listener);
    auto arrType = std::make_shared<ArrayType>(IntType());
    auto mapType = std::make_shared<MapType>(VarcharType(), IntType());
    std::vector<DataTypePtr> rowFields{IntType(), arrType};
    auto rowType = std::make_shared<RowType>(rowFields);
    DataTypes schema(std::vector<DataTypePtr>{LongType(), arrType, mapType, rowType});

    constexpr int32_t kRows = 6;
    auto inputBatch = std::make_unique<VectorBatch>(kRows);
    auto* keys = new Vector<int64_t>(kRows, &task);
    auto* arr = static_cast<vec::ArrayVector*>(VectorHelper::CreateComplexVector(&task, arrType.get(), kRows));
    auto* map = static_cast<vec::MapVector*>(VectorHelper::CreateComplexVector(&task, mapType.get(), kRows));
    auto* row = static_cast<vec::RowVector*>(VectorHelper::CreateComplexVector(&task, rowType.get(), kRows));
    auto* mapK = static_cast<Vector<vec::LargeStringContainer<std::string_view>>*>(map->GetKeyVector().get());
    auto* mapV = static_cast<Vector<int32_t>*>(map->GetValueVector().get());
    auto* rowF0 = static_cast<Vector<int32_t>*>(row->ChildAt(0).get());
    auto* rowF1 = static_cast<vec::ArrayVector*>(row->ChildAt(1).get());

    auto setArr = [](vec::ArrayVector* dst, int32_t idx, std::initializer_list<std::pair<bool, int32_t>> elems) {
        std::unique_ptr<Vector<int32_t>> v(new Vector<int32_t>(static_cast<int32_t>(elems.size()), nullptr));
        int32_t i = 0;
        for (const auto& [isNull, val] : elems) {
            if (isNull)
                v->SetNull(i);
            else
                v->SetValue(i, val);
            ++i;
        }
        dst->SetValue(idx, v.get());
    };

    int32_t mapPos = 0;
    auto setMap = [&](int32_t idx, std::initializer_list<std::tuple<std::string_view, bool, int32_t>> kvs) {
        map->SetNotNull(idx);
        map->SetSize(idx, static_cast<int32_t>(kvs.size()));
        if (kvs.size() > 0) {
            mapK->Expand(mapPos + static_cast<int32_t>(kvs.size()));
            mapV->Expand(mapPos + static_cast<int32_t>(kvs.size()));
            for (const auto& [k, isNull, v] : kvs) {
                mapK->SetValue(mapPos, k);
                if (isNull)
                    mapV->SetNull(mapPos);
                else
                    mapV->SetValue(mapPos, v);
                ++mapPos;
            }
        }
    };

    // Row 0 (key=1): all nested element-0 slots are NULL
    keys->SetValue(0, 1);
    setArr(arr, 0, {{true, 0}});
    setMap(0, {{"k", true, 0}});
    row->SetNotNull(0);
    rowF0->SetNull(0);
    setArr(rowF1, 0, {{true, 0}});

    // Row 1 (key=2): non-null values in slot 0 (must overwrite stale NULL bits)
    keys->SetValue(1, 2);
    setArr(arr, 1, {{false, 7}});
    setMap(1, {{"k", false, 42}});
    row->SetNotNull(1);
    rowF0->SetValue(1, 9);
    setArr(rowF1, 1, {{false, 88}});

    // Row 2 (key=3): empty collections + null scalar field
    keys->SetValue(2, 3);
    setArr(arr, 2, {});
    setMap(2, {});
    row->SetNotNull(2);
    rowF0->SetNull(2);
    setArr(rowF1, 2, {});

    // Row 3 (key=4): mixed nulls and values
    keys->SetValue(3, 4);
    setArr(arr, 3, {{false, 1}, {true, 0}, {false, 2}});
    setMap(3, {{"a", false, 1}, {"b", true, 0}});
    row->SetNotNull(3);
    rowF0->SetValue(3, 5);
    setArr(rowF1, 3, {{false, 3}, {true, 0}, {false, 4}});

    // Row 4 (key=5): top-level NULLs
    keys->SetValue(4, 5);
    arr->SetNull(4);
    map->SetNull(4);
    row->SetNull(4);

    // Row 5 (key=6): top-level NULL -> non-null recovery
    keys->SetValue(5, 6);
    setArr(arr, 5, {{false, 99}});
    setMap(5, {{"z", false, 77}});
    row->SetNotNull(5);
    rowF0->SetValue(5, 6);
    setArr(rowF1, 5, {{false, 66}});

    inputBatch->Append(keys);
    inputBatch->Append(arr);
    inputBatch->Append(map);
    inputBatch->Append(row);

    PagesIndex pages(schema, false, false, false, &task);
    pages.AddVecBatch(inputBatch.release());
    pages.Prepare();
    int32_t sortCol = 0;
    int32_t asc = 1;
    int32_t nullFirst = 1;
    pages.Sort(&sortCol, &asc, &nullFirst, 1, 0, pages.GetRowCount());

    std::vector<int32_t> sortCols{0};
    std::vector<SortOrder> sortOrders{{true, true}};
    Spiller spiller(schema, sortCols, sortOrders, path, 32ULL << 20, 0, false);
    spiller.LimitRowsPerBatch(1);

    task.releaseUnusedReservation();
    listener.forbidPositive = true;
    ASSERT_EQ(spiller.Spill(&pages, false, false, nullptr), ErrorCode::SUCCESS);
    EXPECT_EQ(listener.unexpectedPositive, 0);
    listener.forbidPositive = false;
    pages.Clear();

    auto files = spiller.FinishSpill();
    ASSERT_EQ(files.size(), 1U);
    std::unique_ptr<SpillMerger> merger(
        SpillMerger::Create(schema, sortCols, sortOrders, nullptr, files, false, nullptr));
    ASSERT_NE(merger, nullptr);

    int32_t seen = 0;
    while (auto* cur = merger->CurrentBatch()) {
        bool isLast = false;
        const int32_t r = merger->CurrentRowIndex(isLast);
        const int64_t k = static_cast<Vector<int64_t>*>(cur->Get(0))->GetValue(r);
        auto* a = static_cast<vec::ArrayVector*>(cur->Get(1));
        auto* m = static_cast<vec::MapVector*>(cur->Get(2));
        auto* st = static_cast<vec::RowVector*>(cur->Get(3));
        EXPECT_EQ(k, seen + 1);
        if (seen == 0) {
            ASSERT_FALSE(a->IsNull(r));
            ASSERT_EQ(a->GetSize(r), 1);
            EXPECT_TRUE(a->GetElementVector()->IsNull(static_cast<int32_t>(a->GetOffset(r))));
            ASSERT_FALSE(m->IsNull(r));
            ASSERT_EQ(m->GetSize(r), 1);
            EXPECT_TRUE(m->GetValueVector()->IsNull(static_cast<int32_t>(m->GetOffset(r))));
            ASSERT_FALSE(st->IsNull(r));
            EXPECT_TRUE(st->ChildAt(0)->IsNull(r));
            auto* sf1 = static_cast<vec::ArrayVector*>(st->ChildAt(1).get());
            ASSERT_EQ(sf1->GetSize(r), 1);
            EXPECT_TRUE(sf1->GetElementVector()->IsNull(static_cast<int32_t>(sf1->GetOffset(r))));
        } else if (seen == 1) {
            ASSERT_FALSE(a->IsNull(r));
            ASSERT_EQ(a->GetSize(r), 1);
            const auto off = static_cast<int32_t>(a->GetOffset(r));
            EXPECT_FALSE(a->GetElementVector()->IsNull(off));
            EXPECT_EQ(static_cast<Vector<int32_t>*>(a->GetElementVector().get())->GetValue(off), 7);
            ASSERT_FALSE(m->IsNull(r));
            ASSERT_EQ(m->GetSize(r), 1);
            const auto moff = static_cast<int32_t>(m->GetOffset(r));
            EXPECT_FALSE(m->GetValueVector()->IsNull(moff));
            EXPECT_EQ(static_cast<Vector<int32_t>*>(m->GetValueVector().get())->GetValue(moff), 42);
            ASSERT_FALSE(st->IsNull(r));
            EXPECT_FALSE(st->ChildAt(0)->IsNull(r));
            EXPECT_EQ(static_cast<Vector<int32_t>*>(st->ChildAt(0).get())->GetValue(r), 9);
            auto* sf1 = static_cast<vec::ArrayVector*>(st->ChildAt(1).get());
            ASSERT_EQ(sf1->GetSize(r), 1);
            const auto soff = static_cast<int32_t>(sf1->GetOffset(r));
            EXPECT_FALSE(sf1->GetElementVector()->IsNull(soff));
            EXPECT_EQ(static_cast<Vector<int32_t>*>(sf1->GetElementVector().get())->GetValue(soff), 88);
        } else if (seen == 2) {
            ASSERT_FALSE(a->IsNull(r));
            EXPECT_EQ(a->GetSize(r), 0);
            ASSERT_FALSE(m->IsNull(r));
            EXPECT_EQ(m->GetSize(r), 0);
            ASSERT_FALSE(st->IsNull(r));
            EXPECT_TRUE(st->ChildAt(0)->IsNull(r));
            EXPECT_EQ(static_cast<vec::ArrayVector*>(st->ChildAt(1).get())->GetSize(r), 0);
        } else if (seen == 3) {
            ASSERT_EQ(a->GetSize(r), 3);
            const auto off = static_cast<int32_t>(a->GetOffset(r));
            auto* ae = static_cast<Vector<int32_t>*>(a->GetElementVector().get());
            EXPECT_EQ(ae->GetValue(off), 1);
            EXPECT_TRUE(ae->IsNull(off + 1));
            EXPECT_EQ(ae->GetValue(off + 2), 2);
            ASSERT_EQ(m->GetSize(r), 2);
            const auto moff = static_cast<int32_t>(m->GetOffset(r));
            auto* mv = static_cast<Vector<int32_t>*>(m->GetValueVector().get());
            EXPECT_FALSE(mv->IsNull(moff));
            EXPECT_EQ(mv->GetValue(moff), 1);
            EXPECT_TRUE(mv->IsNull(moff + 1));
            EXPECT_EQ(static_cast<Vector<int32_t>*>(st->ChildAt(0).get())->GetValue(r), 5);
            auto* sf1 = static_cast<vec::ArrayVector*>(st->ChildAt(1).get());
            ASSERT_EQ(sf1->GetSize(r), 3);
            const auto soff = static_cast<int32_t>(sf1->GetOffset(r));
            auto* sfe = static_cast<Vector<int32_t>*>(sf1->GetElementVector().get());
            EXPECT_EQ(sfe->GetValue(soff), 3);
            EXPECT_TRUE(sfe->IsNull(soff + 1));
            EXPECT_EQ(sfe->GetValue(soff + 2), 4);
        } else if (seen == 4) {
            EXPECT_TRUE(a->IsNull(r));
            EXPECT_TRUE(m->IsNull(r));
            EXPECT_TRUE(st->IsNull(r));
        } else if (seen == 5) {
            ASSERT_FALSE(a->IsNull(r));
            ASSERT_EQ(a->GetSize(r), 1);
            const auto off = static_cast<int32_t>(a->GetOffset(r));
            EXPECT_FALSE(a->GetElementVector()->IsNull(off));
            EXPECT_EQ(static_cast<Vector<int32_t>*>(a->GetElementVector().get())->GetValue(off), 99);
            ASSERT_FALSE(m->IsNull(r));
            ASSERT_EQ(m->GetSize(r), 1);
            const auto moff = static_cast<int32_t>(m->GetOffset(r));
            EXPECT_FALSE(m->GetValueVector()->IsNull(moff));
            EXPECT_EQ(static_cast<Vector<int32_t>*>(m->GetValueVector().get())->GetValue(moff), 77);
            ASSERT_FALSE(st->IsNull(r));
            EXPECT_FALSE(st->ChildAt(0)->IsNull(r));
            EXPECT_EQ(static_cast<Vector<int32_t>*>(st->ChildAt(0).get())->GetValue(r), 6);
            auto* sf1 = static_cast<vec::ArrayVector*>(st->ChildAt(1).get());
            ASSERT_EQ(sf1->GetSize(r), 1);
            const auto soff = static_cast<int32_t>(sf1->GetOffset(r));
            EXPECT_FALSE(sf1->GetElementVector()->IsNull(soff));
            EXPECT_EQ(static_cast<Vector<int32_t>*>(sf1->GetElementVector().get())->GetValue(soff), 66);
        }
        ++seen;
        merger->Pop();
    }
    EXPECT_EQ(seen, kRows);
    merger.reset();
    EXPECT_EQ(task.currentBytes(), 0);
}
} // namespace
} // namespace omniruntime::test::ubspill
