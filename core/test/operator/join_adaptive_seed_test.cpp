/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: Checked normal/adaptive build preserves every sparse key.
 */
#include <memory>
#include <vector>

#include "gtest/gtest.h"
#include "memory/omni_task_memory_pool.h"
#include "operator/join/join_hash_table_variants.h"
#include "type/data_types.h"
#include "vector/vector_helper.h"

using namespace omniruntime::op;
using namespace omniruntime::type;
using namespace omniruntime::vec;

namespace {
using Table = JoinHashTableVariants<int64_t, RowRefList>;

VectorBatch* MakeSparseKeys(omniruntime::mem::OmniTaskMemoryPool* pool, int32_t rows)
{
    auto* batch = new VectorBatch(rows);
    auto* keys = new Vector<int64_t>(rows, pool);
    for (int32_t row = 0; row < rows; ++row) {
        keys->SetValue(row, static_cast<int64_t>(row) * 10000);
    }
    batch->Append(keys);
    return batch;
}

void CheckScalarProbe(bool adaptive, int32_t rows = 10000, bool chooseSeed = false, size_t expectedCapacity = 0)
{
    omniruntime::mem::OmniTaskMemoryPool pool(nullptr);
    DataTypes types({LongType()});
    std::vector<int32_t> hashCols{0};
    Table table(1, &types, hashCols, OMNI_JOIN_TYPE_INNER, OMNI_BUILD_RIGHT, false);
    table.SetPool(&pool);
    table.AddVecBatch(0, MakeSparseKeys(&pool, rows));
    table.Prepare(0);
    if (chooseSeed) {
        table.BuildHashTableAdaptive(0, true);
    } else if (adaptive) {
        table.BuildHashTableAdaptive(0);
    } else {
        table.BuildHashTable(0);
    }
    if (expectedCapacity) {
        ASSERT_NE(table.GetHashTable(0), nullptr);
        ASSERT_EQ(table.GetHashTable(0)->hashmap.GetCapacity(), expectedCapacity);
    }
    const auto freeBatch = [](VectorBatch* batch) {
        VectorHelper::FreeVecBatch(batch);
    };
    std::unique_ptr<VectorBatch, decltype(freeBatch)> probe(MakeSparseKeys(&pool, rows + 1), freeBatch);
    BaseVector* probeColumns[] = {probe->Get(0)};
    std::vector<VectorSerializerIgnoreNull> serializers;
    ExecutionContext context(4096, &pool);
    for (int32_t row = 0; row <= rows; ++row) {
        const auto result = table.Find(serializers, &context, probeColumns, 1, row, 0);
        ASSERT_EQ(result.IsInsert(), row < rows) << "row=" << row << " adaptive=" << adaptive;
    }
}
} // namespace

TEST(JoinAdaptiveSeedTest, PresizedBuildPreservesAllSparseKeys)
{
    CheckScalarProbe(false);
}

TEST(JoinAdaptiveSeedTest, AdaptiveRestoreGrowsWithoutLosingSparseKeys)
{
    CheckScalarProbe(true);
}

// The probe may build a table before the build driver does. The second build must keep the table
// (and the visited flags set on it) and must not count the partition twice.
TEST(JoinAdaptiveSeedTest, RepeatedBuildKeepsFinishedTable)
{
    omniruntime::mem::OmniTaskMemoryPool pool(nullptr);
    DataTypes types({LongType()});
    std::vector<int32_t> hashCols{0};
    Table table(1, &types, hashCols, OMNI_JOIN_TYPE_INNER, OMNI_BUILD_RIGHT, false);
    table.SetPool(&pool);
    constexpr int32_t rows = 100;
    table.AddVecBatch(0, MakeSparseKeys(&pool, rows));
    table.EnsureHashTablesBuilt();
    const auto* built = table.GetHashTable(0).get();
    ASSERT_NE(built, nullptr);

    table.Prepare(0);
    table.BuildHashTable(0);
    table.BuildHashTableAdaptive(0);
    EXPECT_EQ(table.GetHashTable(0).get(), built);
    EXPECT_EQ(table.GetHashTableSize(), 1U);

    // Reclaim starts a new generation that has to be built again.
    table.ReclaimBuildPartition(0);
    EXPECT_EQ(table.GetHashTableSize(), 0U);
    table.AddVecBatch(0, MakeSparseKeys(&pool, rows));
    table.Prepare(0);
    table.BuildHashTable(0);
    EXPECT_NE(table.GetHashTable(0).get(), nullptr);
    EXPECT_EQ(table.GetHashTableSize(), 1U);

    table.AddVecBatch(0, MakeSparseKeys(&pool, rows));
    EXPECT_ANY_THROW(table.BuildHashTable(0));
}

TEST(JoinAdaptiveSeedTest, OptInChoosesSmallerFinalTableAcrossGrowthThresholds)
{
    // ceil(256 * .9) = 231, ceil(1024 * .9) = 922. The insert after
    // crossing the threshold is the one that actually triggers a rehash.
    CheckScalarProbe(true, 232, true, 256);
    CheckScalarProbe(true, 233, false, 1024);
    CheckScalarProbe(true, 233, true, 512);
    CheckScalarProbe(true, 923, true, 1024);
    CheckScalarProbe(true, 924, false, 4096);
    CheckScalarProbe(true, 924, true, 2048);
}
