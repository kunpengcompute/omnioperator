/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: Public spill format, ownership, fallback and rollback tests without the UB SDK.
 */

#include <gtest/gtest.h>
#include <sys/resource.h>
#include <unistd.h>
#include <atomic>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#include "compute/plannode_stats.h"
#include "memory/global_mem_tracker.h"
#include "memory/omni_task_memory_pool.h"
#include "memory/pool_listener.h"
#include "memory/remote_memory/ordinary_remote_allocator.h"
#include "memory/remote_memory/remote_spill_memory.h"
#include "memory/remote_memory/ub_block_provider.h"
#include "operator/join/hash_builder.h"
#include "operator/operator.h"
#include "operator/reclaim_context.h"
#include "operator/spill/spiller.h"
#include "vector/array_vector.h"
#include "vector/map_vector.h"
#include "vector/vector_helper.h"

namespace omniruntime::op {
namespace {
using namespace omniruntime::type;
using namespace omniruntime::vec;
using StringVector = Vector<LargeStringContainer<std::string_view>>;
constexpr uint64_t BLOCK = 4ULL << 20;
constexpr uint64_t LARGE_QUOTA = 6ULL << 30;

class DefaultMockBlockProvider final : public mem::UbBlockProvider {
public:
    const char* Name() const noexcept override
    {
        return "spill-default-mock";
    }
    uint64_t UnitBytes() const noexcept override
    {
        return BLOCK;
    }
    mem::UbBlockAcquireResult AcquireBlock(size_t bytes, bool, bool dedicated) override
    {
        mem::UbBlockAcquireResult result;
        // Bound the mock's real footprint even for the production-sized quota test.
        void* ptr = nullptr;
        if (bytes > BLOCK || ::posix_memalign(&ptr, 64, bytes) != 0) {
            result.status = -1;
            return result;
        }
        result.handle.ptr = ptr;
        result.handle.bytes = bytes;
        result.handle.dedicated = dedicated;
        result.handle.locality = mem::UbBlockLocality::LocalUbShmem;
        return result;
    }
    int ReleaseBlock(mem::UbBlockHandle&& handle) override
    {
        std::free(handle.ptr);
        return 0;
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

class MockSpillPool {
public:
    explicit MockSpillPool(uint64_t limit = BLOCK, std::shared_ptr<mem::UbBlockProvider> provider = nullptr)
    {
        mem::ResetRemoteLeasePoolForTest();
        mem::SetUbBlockBackendModeForTest(mem::UbBlockBackendMode::DynamicShmem);
        mem::SetUbBlockProviderForTest(provider ? std::move(provider) : std::make_shared<DefaultMockBlockProvider>());
        mem::RemoteLeaseTestHooks hooks;
        hooks.initFn = [] {
            return 0;
        };
        hooks.finalizeFn = [] {
            return 0;
        };
        mem::SetRemoteLeaseTestHooksForTest(std::move(hooks));
        mem::ConfigureRemoteLeaseHugePage(false);
        mem::ConfigureRemoteLeaseIdleTimeoutMs(0);
        mem::ConfigureTaskUbPool(limit);
    }

    ~MockSpillPool()
    {
        mem::FinalizeRemoteMemory();
        mem::ResetRemoteLeasePoolForTest();
    }
};

class UbSpillTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        const char* tmp = std::getenv("TMPDIR");
        path = (tmp && *tmp ? std::string(tmp) : ::testing::TempDir()) + "/omni-ub-spill-XXXXXX";
        ASSERT_NE(::mkdtemp(path.data()), nullptr);
    }

    void TearDown() override
    {
        EXPECT_TRUE(std::filesystem::is_empty(path));
        std::filesystem::remove_all(path);
    }

    std::string path;
    DataTypes ints{std::vector<DataTypePtr>{IntType()}};
};

std::unique_ptr<VectorBatch> IntBatch(int32_t first, int32_t rows)
{
    auto batch = std::make_unique<VectorBatch>(rows);
    auto* values = new Vector<int32_t>(rows, nullptr);
    batch->Append(values);
    for (int32_t i = 0; i < rows; ++i) {
        values->SetValue(i, first + i);
    }
    return batch;
}

std::unique_ptr<VectorBatch> PayloadBatch(int32_t first, int32_t rows, size_t width)
{
    auto batch = IntBatch(first, rows);
    auto* values = new StringVector(rows, nullptr);
    batch->Append(values);
    const std::string payload(width, 'x');
    for (int32_t i = 0; i < rows; ++i) {
        if (i % 5 == 4) {
            values->SetNull(i);
        } else {
            values->SetValue(i, payload);
        }
    }
    return batch;
}

void PrepareInts(PagesIndex& index, int32_t first, int32_t rows)
{
    index.AddVecBatch(IntBatch(first, rows).release());
    index.Prepare();
    int32_t key = 0;
    int32_t ascending = 1;
    int32_t nullFirst = 0;
    index.Sort(&key, &ascending, &nullFirst, 1, 0, rows);
}

TEST_F(UbSpillTest, DiskDefaultAndUnpublishedRuns)
{
    MockSpillPool pool;
    auto batch = IntBatch(5, 8);
    const auto bytes = Spiller::CollectVecBatchSize(ints, batch.get());
    for (bool compress : {false, true}) {
        SpillWriter writer(ints, path, 4096, compress);
        ASSERT_EQ(writer.WriteVecBatch(batch.get(), bytes), ErrorCode::SUCCESS);
        EXPECT_TRUE(writer.HasLocalWriteBufferForTest());
        EXPECT_TRUE(writer.GetSpillFileInfo().filePath.empty());
        EXPECT_EQ(writer.GetSpillFileInfo().totalRowCount, 0U);
        ASSERT_EQ(writer.Close(), ErrorCode::SUCCESS);
        ASSERT_EQ(writer.Close(), ErrorCode::SUCCESS);
        EXPECT_EQ(writer.WriteVecBatch(batch.get(), bytes), ErrorCode::WRITE_FAILED);
        EXPECT_FALSE(writer.HasLocalWriteBufferForTest());
        auto run = writer.GetSpillFileInfo();
        ASSERT_FALSE(run.filePath.empty());
        EXPECT_EQ(run.fileLength, bytes);
        EXPECT_EQ(run.diskBytes, std::filesystem::file_size(run.filePath));
        EXPECT_EQ(writer.getTotalCompressBytes(), compress ? run.diskBytes : 0);
        ASSERT_EQ(writer.GetIoTimingForTest() != nullptr, SpillIoTiming::SummaryEnabled());
        if (const auto* io = writer.GetIoTimingForTest()) {
            EXPECT_EQ(io->diskIo.bytes, run.diskBytes);
            EXPECT_EQ(io->calls, 1U);
        }
        SpillReader reader(ints, run.filePath, run.fileLength, run.totalRowCount, compress, nullptr);
        std::unique_ptr<VectorBatch> out;
        bool end = false;
        ASSERT_EQ(reader.ReadVecBatch(out, end), ErrorCode::SUCCESS);
        ASSERT_FALSE(end);
        EXPECT_EQ(static_cast<Vector<int32_t>*>(out->Get(0))->GetValue(7), 12);
        ASSERT_EQ(reader.ReadVecBatch(out, end), ErrorCode::SUCCESS);
        EXPECT_TRUE(end);
        EXPECT_FALSE(std::filesystem::exists(run.filePath));
        ASSERT_EQ(reader.GetIoTimingForTest() != nullptr, SpillIoTiming::SummaryEnabled());
        if (const auto* io = reader.GetIoTimingForTest()) {
            EXPECT_EQ(io->diskIo.bytes, run.diskBytes);
            EXPECT_EQ(io->calls, 1U);
        }
    }
    EXPECT_EQ(mem::GetRemoteLeaseStats().leaseMallocCount, 0U);
    {
        SpillWriter abandoned(ints, path, 4096);
        ASSERT_EQ(abandoned.WriteVecBatch(batch.get(), bytes), ErrorCode::SUCCESS);
        EXPECT_FALSE(std::filesystem::is_empty(path));
    }
    EXPECT_TRUE(std::filesystem::is_empty(path));
}

// Deterministic placement without a UB SDK or dependence on host memory pressure.
class TieredTestProvider final : public mem::UbBlockProvider {
public:
    const char* Name() const noexcept override
    {
        return "spill-test";
    }
    uint64_t UnitBytes() const noexcept override
    {
        return BLOCK;
    }
    mem::UbBlockAcquireResult AcquireBlock(size_t bytes, bool, bool dedicated) override
    {
        mem::UbBlockAcquireResult result;
        if (::posix_memalign(&result.handle.ptr, 64, bytes) != 0) {
            result.status = -1;
            return result;
        }
        result.handle.bytes = bytes;
        result.handle.dedicated = dedicated;
        const auto index = issued.fetch_add(1, std::memory_order_relaxed);
        result.handle.locality =
            index == 0 ? mem::UbBlockLocality::LocalOsMmap :
                         (index == 1 ? mem::UbBlockLocality::RemoteUbShmem : mem::UbBlockLocality::LocalUbShmem);
        return result;
    }
    int ReleaseBlock(mem::UbBlockHandle&& handle) override
    {
        std::free(handle.ptr);
        return 0;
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

private:
    std::atomic<unsigned> issued{0};
};

TEST_F(UbSpillTest, ShuffleBuildProtectsInputRoomDuringDistinctAndFinalTableGrowth)
{
    MockSpillPool pool(3 * BLOCK, std::make_shared<TieredTestProvider>());
    constexpr int64_t mib = 1LL << 20;
    for (bool distinct : {false, true}) {
        SCOPED_TRACE(distinct);
        struct Listener final : mem::PoolListener {
            int64_t billed = 0;
            bool wouldSpill(int64_t bytes) override
            {
                return billed + bytes > (190LL << 20);
            }
            void allocationChanged(int64_t diff) override
            {
                EXPECT_FALSE(wouldSpill(diff));
                billed += diff;
            }
        } listener;
        mem::OmniTaskMemoryPool task(&listener);
        task.AddMemory(180 * mib);
        DataTypes types({LongType(), LongType()});
        int32_t column = 0;
        std::unique_ptr<HashBuilderOperatorFactory> factory(
            HashBuilderOperatorFactory::CreateHashBuilderOperatorFactory(
                distinct ? OMNI_JOIN_TYPE_LEFT_SEMI : OMNI_JOIN_TYPE_INNER, OMNI_BUILD_RIGHT, types, &column, 1, 1));
        factory->SetDistinctBuild(distinct);
        std::unique_ptr<Operator, decltype(&Operator::DeleteOperator)> build(factory->CreateOperator(&task),
                                                                             &Operator::DeleteOperator);
        build->setUbBorrowEnabled(true);
        constexpr int rows = 4096;
        auto batch = std::make_unique<VectorBatch>(rows);
        for (int col = 0; col < 2; ++col) {
            auto* values = new Vector<int64_t>(rows, &task);
            batch->Append(values);
            for (int i = 0; i < rows; ++i)
                values->SetValue(i, i * 10000LL);
        }
        {
            ActiveOperatorCallSection active(build.get(), "addInput");
            build->AddInput(batch.release());
        }
        if (distinct)
            EXPECT_GT(task.ubBorrowedBytes(), 0U);
        build->noMoreInput();
        {
            ActiveOperatorCallSection active(build.get(), "getOutput");
            VectorBatch* unused = nullptr;
            build->GetOutput(&unused);
            EXPECT_EQ(unused, nullptr);
        }
        EXPECT_FALSE(ResidentGrowthSection::Active());
        EXPECT_GT(build->stats().ubBeforeReclaimBytes, 0U);
        task.AddMemory(8 * mib);
        EXPECT_EQ(task.reclaimDiagnostics().calls, 0U);
        task.SubMemory(8 * mib);
        build.reset();
        factory.reset();
        task.SubMemory(180 * mib);
        task.releaseAllReservation();
        EXPECT_EQ(listener.billed, 0);
        EXPECT_EQ(mem::GetOrdinaryRemoteLiveBytes(), 0U);
    }
}

TEST_F(UbSpillTest, TruncatedLz4NeverPublishesAnOutputBatch)
{
    bool end = false;
    std::unique_ptr<VectorBatch> out;
    auto batch = IntBatch(1, 10);
    SpillWriter writer(ints, path, 0, true);
    ASSERT_EQ(writer.WriteVecBatch(batch.get(), Spiller::CollectVecBatchSize(ints, batch.get())), ErrorCode::SUCCESS);
    ASSERT_EQ(writer.Close(), ErrorCode::SUCCESS);
    const auto run = writer.GetSpillFileInfo();
    ASSERT_GT(run.diskBytes, 3U);
    ASSERT_EQ(::truncate(run.filePath.c_str(), run.diskBytes - 1), 0);
    SpillReader damaged(ints, run.filePath, run.fileLength, run.totalRowCount, true, nullptr);
    EXPECT_EQ(damaged.ReadVecBatch(out, end), ErrorCode::READ_FAILED);
    EXPECT_TRUE(end);
    EXPECT_FALSE(out);
    EXPECT_EQ(damaged.ReadVecBatch(out, end), ErrorCode::READ_FAILED);
    EXPECT_FALSE(std::filesystem::exists(run.filePath));
}

class SpillStatsOperator final : public Operator {
public:
    explicit SpillStatsOperator(mem::OmniTaskMemoryPool* pool) : Operator(pool) {}
    int32_t AddInput(VectorBatch*) override
    {
        return 0;
    }
    int32_t GetOutput(VectorBatch**) override
    {
        return 0;
    }
    void Refresh(Operator* inner)
    {
        UpdateSpilledMetrics(inner);
    }
};

TEST_F(UbSpillTest, PhysicalDiskBytesSurviveWrapperDriverAndPlanAggregation)
{
    SpillStatsOperator inner(nullptr), wrapper(nullptr);
    inner.stats().AddSpilledBytes(1024, 12, 0, 0);
    inner.stats().AddSpilledBytes(512, 3, 0, 71);
    wrapper.stats().ubBorrowedBytes = 4096;
    wrapper.stats().ubBeforeReclaimBytes = 2048;
    wrapper.Refresh(&inner);
    wrapper.Refresh(&inner); // refreshing cumulative stats must not charge twice
    OperatorStats pipeline;
    pipeline.Add(wrapper.stats());
    EXPECT_EQ(pipeline.spilledBytes, 1536U);
    EXPECT_EQ(pipeline.diskSpilledBytes, 71U);
    PlanNodeStats node;
    node.Add(pipeline);
    pipeline.Clear();
    ASSERT_EQ(pipeline.diskSpilledBytes, 0U);
    pipeline.AddSpilledBytes(100, 1, 0);
    PlanNodeStats another;
    another.Add(pipeline);
    node += another;
    EXPECT_EQ(node.spilledBytes, 1636U);
    EXPECT_EQ(node.diskSpilledBytes, 171U);
    EXPECT_EQ(node.ubBorrowedBytes, 4096U);
    EXPECT_EQ(node.ubBeforeReclaimBytes, 2048U);
}

TEST_F(UbSpillTest, DefaultCompressedDiskRetainsBaselineQuotaAndLogicalStats)
{
    DataTypes types({VarcharType()});
    std::vector<std::unique_ptr<Aggregator>> empty;
    AggregationSort input(empty);
    std::string payload(4096, 'x');
    input.ResizeKvVector(3);
    for (int i = 0; i < 3; ++i) {
        input.ParseHashMapToVector(StringRef{payload}, nullptr, i);
    }
    // Three single-row batches. Each has a row count, a null byte and two string offsets.
    const uint64_t logical = 3 * (sizeof(int32_t) + 1 + 2 * sizeof(int32_t) + payload.size());
    constexpr uint64_t budget = 10 * 1024;
    ASSERT_GT(logical, budget);
    for (uint64_t buffer : {0U, 65536U}) {
        SpillStatsOperator op(nullptr);
        Spiller disk(types, {0}, {SortOrder(true, false)}, path, budget, buffer, true);
        disk.LimitRowsPerBatch(1);
        ASSERT_EQ(disk.Spill(&input, &op), ErrorCode::SUCCESS);
        EXPECT_EQ(disk.GetSpilledBytes(), 0U); // c6ce6805 did not reserve compressed disk spill.
        EXPECT_EQ(op.stats().spilledBytes, logical);
        EXPECT_EQ(op.stats().diskSpilledBytes, logical); // UB off retains the original Task metric
        EXPECT_EQ(op.stats().spilledRows, 3U);
        ASSERT_GT(disk.GetDiskSpilledBytes(), 0U);
        EXPECT_LT(disk.GetDiskSpilledBytes(), budget);
        auto files = disk.FinishSpill();
        ASSERT_EQ(files.size(), 1U);
        EXPECT_EQ(files[0].fileLength, logical);
        EXPECT_EQ(files[0].diskBytes, std::filesystem::file_size(files[0].filePath));
        std::unique_ptr<SpillMerger> merger(disk.CreateSpillMerger(files, true, nullptr));
        ASSERT_NE(merger, nullptr);
        for (int i = 0; i < 3; ++i) {
            auto* batch = merger->CurrentBatch();
            ASSERT_NE(batch, nullptr);
            EXPECT_EQ(static_cast<StringVector*>(batch->Get(0))->GetValue(0), payload);
            merger->Pop();
        }
        EXPECT_EQ(merger->CurrentBatch(), nullptr);
    }
}

TEST_F(UbSpillTest, RollBackLogicalQuotaAndRetryWithoutTaskScratch)
{
    mem::OmniTaskMemoryPool task(nullptr);
    SpillStatsOperator op(&task);
    PagesIndex longRun(ints);
    PagesIndex shortRun(ints);
    PrepareInts(longRun, 0, 4);
    PrepareInts(shortRun, 8, 2);
    auto sample = IntBatch(0, 2);
    const auto bytes = Spiller::CollectVecBatchSize(ints, sample.get());
    for (bool compress : {false, true}) {
        SCOPED_TRACE(::testing::Message() << "compress=" << compress);
        const auto before = task.currentBytes();
        const auto beforeRows = op.stats().spilledRows;
        const auto beforeBytes = op.stats().spilledBytes;
        const auto beforeDisk = op.stats().diskSpilledBytes;
        Spiller spiller(ints, {0}, {SortOrder(true, false)}, path, 2 * bytes, 0, compress);
        spiller.LimitRowsPerBatch(2);
        if (compress) {
            // Both batches reach disk even at the uncompressed quota boundary.
            ASSERT_EQ(spiller.Spill(&longRun, false, false, &op), ErrorCode::SUCCESS);
            EXPECT_EQ(spiller.GetSpilledBytes(), 0U);
            EXPECT_GT(spiller.GetDiskSpilledBytes(), 0U);
            EXPECT_EQ(op.stats().spilledBytes, beforeBytes + 2 * bytes);
            EXPECT_EQ(op.stats().spilledRows, beforeRows + 4);
            EXPECT_EQ(task.currentBytes(), before);
            EXPECT_EQ(spiller.GetSpillFileCount(), 1U);
            continue;
        }
        ASSERT_EQ(spiller.Spill(&longRun, false, false, &op), ErrorCode::EXCEED_SPILL_THRESHOLD);
        EXPECT_EQ(spiller.GetSpilledBytes(), 0U);
        EXPECT_EQ(spiller.GetDiskSpilledBytes(), 0U);
        EXPECT_EQ(op.stats().spilledRows, beforeRows);
        EXPECT_EQ(op.stats().spilledBytes, beforeBytes);
        EXPECT_EQ(op.stats().diskSpilledBytes, beforeDisk);
        EXPECT_TRUE(spiller.FinishSpill().empty());
        EXPECT_TRUE(std::filesystem::is_empty(path));
        EXPECT_EQ(task.currentBytes(), before);
        EXPECT_EQ(spiller.ScratchPeakBytes(), bytes);
        ASSERT_EQ(spiller.Spill(&shortRun, false, false, &op), ErrorCode::SUCCESS);
        EXPECT_EQ(task.currentBytes(), before);
        EXPECT_EQ(spiller.GetSpilledBytes(), bytes);
        EXPECT_EQ(op.stats().spilledBytes, beforeBytes + bytes);
        EXPECT_EQ(op.stats().diskSpilledBytes, beforeDisk + bytes);
        EXPECT_EQ(op.stats().spilledRows, beforeRows + 2);
        auto files = spiller.FinishSpill();
        ASSERT_EQ(files.size(), 1U);
        EXPECT_EQ(spiller.GetDiskSpilledBytes(), files[0].diskBytes);
        EXPECT_GT(files[0].diskBytes, 0U);
    }
}

TEST_F(UbSpillTest, HashMergePreservesNullsAndOffsetsAcrossFullPartialAndOversizedPages)
{
    DataTypes types({LongType(), VarcharType(), IntType(), VarcharType()});
    Spiller spiller(types, {1}, {SortOrder(true, false)}, path, LARGE_QUOTA, 4096, true, "hashagg");
    spiller.LimitRowsPerBatch(5);
    // The key sorts opposite to the hash. The last two columns model nullable
    // fixed and variable-width aggregate states, including non-null empty strings.
    auto payload = [](int i) {
        if (i == 6)
            return std::string(480 * 1024, 'a');
        if (i == 7)
            return std::string(600 * 1024, 'b');
        if (i == 9)
            return std::string((1 << 20) + 1, 'c');
        return i % 8 == 0 ? std::string() : std::to_string(i);
    };
    std::vector<SpillFileInfo> files;
    for (int i = 0; i < 33; ++i) {
        VectorBatch batch(1);
        auto* hash = new Vector<int64_t>(1, nullptr);
        batch.Append(hash);
        auto* key = new StringVector(1, nullptr);
        batch.Append(key);
        auto* number = new Vector<int32_t>(1, nullptr);
        batch.Append(number);
        auto* value = new StringVector(1, nullptr);
        batch.Append(value);
        hash->SetValue(0, i);
        key->SetValue(0, std::to_string(2000 - i));
        if (i % 3 == 1) {
            number->SetNull(0);
        } else {
            number->SetValue(0, i + 100);
        }
        if (i % 6 == 5) {
            value->SetNull(0);
        } else {
            value->SetValue(0, payload(i));
        }
        SpillWriter writer(types, path, 0, true, "hashagg");
        ASSERT_EQ(writer.WriteVecBatch(&batch, Spiller::CollectVecBatchSize(types, &batch)), ErrorCode::SUCCESS);
        ASSERT_EQ(writer.Close(), ErrorCode::SUCCESS);
        files.emplace_back(writer.GetSpillFileInfo());
    }
    ASSERT_EQ(spiller.CompactSpillFiles(files, Spiller::kDefaultMaxMergeFanIn, true), ErrorCode::SUCCESS);
    ASSERT_EQ(files.size(), 2U);
    ASSERT_EQ(files[0].totalRowCount, 32U);
    ASSERT_GT(files[0].diskBytes, 0U);
    std::unique_ptr<SpillMerger> merger(spiller.CreateSpillMerger(files, true, true, nullptr));
    ASSERT_TRUE(merger);
    std::vector<int32_t> pages;
    for (int i = 0; i < 33; ++i) {
        auto* out = merger->CurrentBatch();
        ASSERT_TRUE(out);
        const auto row = merger->CurrentRowIndex();
        if (row == 0)
            pages.push_back(out->GetRowCount());
        EXPECT_EQ(static_cast<Vector<int64_t>*>(out->Get(0))->GetValue(row), i);
        EXPECT_EQ(static_cast<StringVector*>(out->Get(1))->GetValue(row), std::to_string(2000 - i));
        auto* number = static_cast<Vector<int32_t>*>(out->Get(2));
        auto* value = static_cast<StringVector*>(out->Get(3));
        ASSERT_EQ(number->IsNull(row), i % 3 == 1);
        if (!number->IsNull(row)) {
            EXPECT_EQ(number->GetValue(row), i + 100);
        }
        ASSERT_EQ(value->IsNull(row), i % 6 == 5);
        if (!value->IsNull(row)) {
            EXPECT_EQ(value->GetValue(row), payload(i));
        }
        merger->Pop();
    }
    EXPECT_EQ(merger->CurrentBatch(), nullptr);
    EXPECT_EQ(pages, (std::vector<int32_t>{5, 2, 2, 1, 5, 5, 5, 5, 2, 1}));
}

TEST_F(UbSpillTest, CompactionCountsArrayElementsAndMapValuesBeforeAdvancing)
{
    // The first two rows only exceed the page target together. The third
    // exceeds it by itself and must still be returned whole, exactly once.
    const size_t wide = 600 * 1024;
    DataTypes types(
        {IntType(), std::make_shared<ArrayType>(VarcharType()), std::make_shared<MapType>(IntType(), VarcharType())});
    for (bool compress : {false, true}) {
        std::vector<SpillFileInfo> files;
        Spiller spiller(types, {0}, {SortOrder(true, false)}, path, LARGE_QUOTA, 4096, compress);
        for (int i = 0; i < 4; ++i) {
            auto batch = IntBatch(i, 1);
            auto elements = std::make_shared<StringVector>(1, nullptr);
            auto keys = std::make_shared<Vector<int32_t>>(1, nullptr);
            auto values = std::make_shared<StringVector>(1, nullptr);
            elements->SetValue(0, std::string(i == 0 ? wide : 1, 'a'));
            keys->SetValue(0, i + 10);
            values->SetValue(0, std::string(i == 1 ? wide : (i == 2 ? 2 * wide : 1), 'v'));
            auto* array = new ArrayVector(1, elements, nullptr);
            array->SetSize(0, 1);
            batch->Append(array);
            auto* map = new MapVector(1, keys, values, nullptr);
            map->SetSize(0, 1);
            batch->Append(map);
            SpillWriter writer(types, path, 4096, compress);
            ASSERT_EQ(writer.WriteVecBatch(batch.get(), Spiller::CollectVecBatchSize(types, batch.get())),
                      ErrorCode::SUCCESS);
            ASSERT_EQ(writer.Close(), ErrorCode::SUCCESS);
            files.emplace_back(writer.GetSpillFileInfo());
        }
        ASSERT_EQ(spiller.CompactSpillFiles(files, 3), ErrorCode::SUCCESS);
        ASSERT_EQ(files.size(), 2U);
        ASSERT_EQ(files.front().totalRowCount, 3U);
        std::unique_ptr<SpillMerger> merger(spiller.CreateSpillMerger(files, compress, nullptr));
        ASSERT_TRUE(merger);
        for (int i = 0; i < 4; ++i) {
            auto* out = merger->CurrentBatch();
            ASSERT_TRUE(out);
            ASSERT_EQ(out->GetRowCount(), 1);
            ASSERT_EQ(merger->CurrentRowIndex(), 0);
            EXPECT_EQ(static_cast<Vector<int32_t>*>(out->Get(0))->GetValue(0), i);
            auto* array = static_cast<ArrayVector*>(out->Get(1));
            auto* map = static_cast<MapVector*>(out->Get(2));
            ASSERT_EQ(array->GetSize(0), 1);
            ASSERT_EQ(map->GetSize(0), 1);
            EXPECT_EQ(static_cast<StringVector*>(array->GetElementVector().get())->GetValue(0),
                      std::string(i == 0 ? wide : 1, 'a'));
            EXPECT_EQ(static_cast<Vector<int32_t>*>(map->GetKeyVector().get())->GetValue(0), i + 10);
            EXPECT_EQ(static_cast<StringVector*>(map->GetValueVector().get())->GetValue(0),
                      std::string(i == 1 ? wide : (i == 2 ? 2 * wide : 1), 'v'));
            merger->Pop();
        }
        EXPECT_EQ(merger->CurrentBatch(), nullptr);
    }
}

TEST_F(UbSpillTest, MultiPassMergeDoesNotDoubleChargeLogicalSpill)
{
    SpillStatsOperator op(nullptr);
    Spiller spiller(ints, {0}, {SortOrder(true, false)}, path, LARGE_QUOTA, 128, true);
    for (int i = 4; i >= 0; --i) {
        PagesIndex index(ints);
        PrepareInts(index, i * 3, 3);
        ASSERT_EQ(spiller.Spill(&index, false, false, &op), ErrorCode::SUCCESS);
    }
    const auto logical = op.stats().spilledBytes;
    EXPECT_EQ(logical, 5 * Spiller::CollectVecBatchSize(ints, IntBatch(0, 3).get()));
    EXPECT_EQ(spiller.GetSpilledBytes(), 0U);
    const auto physical = spiller.GetDiskSpilledBytes();
    auto files = spiller.FinishSpill();
    ASSERT_EQ(files.size(), 5U); // 5 -> 3 -> 2, including an unpaired run on each pass.
    ASSERT_EQ(spiller.CompactSpillFiles(files, 2), ErrorCode::SUCCESS);
    ASSERT_EQ(files.size(), 2U);
    ASSERT_EQ(spiller.GetSpillFileCount(), files.size());
    const auto after = spiller.GetDiskSpilledBytes();
    ASSERT_EQ(spiller.CompactSpillFiles(files, 2), ErrorCode::SUCCESS);
    EXPECT_EQ(spiller.GetDiskSpilledBytes(), after);
    EXPECT_EQ(spiller.GetSpilledBytes(), 0U);
    EXPECT_EQ(op.stats().spilledBytes, logical);
    EXPECT_GT(spiller.GetDiskSpilledBytes(), physical);
    std::unique_ptr<SpillMerger> merger(spiller.CreateSpillMerger(files, true, nullptr));
    ASSERT_NE(merger, nullptr);
    for (int i = 0; i < 15; ++i) {
        auto* batch = merger->CurrentBatch();
        ASSERT_NE(batch, nullptr);
        EXPECT_EQ(static_cast<Vector<int32_t>*>(batch->Get(0))->GetValue(merger->CurrentRowIndex()), i);
        merger->Pop();
    }
    EXPECT_EQ(merger->CurrentBatch(), nullptr);
}

TEST_F(UbSpillTest, BorrowOnlyWideKeysBoundInitialPagesAndAllowOversizedRows)
{
    constexpr size_t mib = 1ULL << 20;
    std::vector<std::unique_ptr<Aggregator>> aggregators;
    AggregationSort sort(aggregators);
    const std::vector<std::string> keys{std::string(mib + 1, 'a'), std::string(mib / 2, 'b'), std::string(mib / 2, 'c'),
                                        "d"};
    sort.ResizeKvVector(keys.size());
    for (size_t i = 0; i < keys.size(); ++i) {
        sort.ParseHashMapToVectorWithHashVal(StringRef(keys[i]), nullptr, i, i);
    }
    const DataTypes types({LongType(), VarcharType()});
    for (bool borrow : {false, true}) {
        SpillStatsOperator node(nullptr);
        node.setUbBorrowEnabled(borrow);
        Spiller spiller(types, {1}, {SortOrder(true, false)}, path, LARGE_QUOTA, 4096, false, "hashagg");
        ASSERT_EQ(spiller.Spill(&sort, &node, true), ErrorCode::SUCCESS);
        auto files = spiller.FinishSpill();
        ASSERT_EQ(files.size(), 1U);
        std::unique_ptr<SpillMerger> merger(spiller.CreateSpillMerger(files, false, true, nullptr));
        ASSERT_TRUE(merger);
        std::vector<int> pages;
        for (const auto& key : keys) {
            auto* batch = merger->CurrentBatch();
            ASSERT_NE(batch, nullptr);
            const auto row = merger->CurrentRowIndex();
            if (!row)
                pages.push_back(batch->GetRowCount());
            EXPECT_EQ(static_cast<StringVector*>(batch->Get(1))->GetValue(row), key);
            merger->Pop();
        }
        EXPECT_EQ(pages, (borrow ? std::vector<int>{1, 2, 1} : std::vector<int>{4}));
        EXPECT_EQ(merger->CurrentBatch(), nullptr);
    }
}

TEST_F(UbSpillTest, DiskAggReaderBudgetBoundsPagesAndDescriptors)
{
    constexpr uint64_t page = 1ULL << 20;
    EXPECT_EQ(Spiller::DiskAggReaderLimit(page, page, 256 * page, 512), 128U);
    EXPECT_EQ(Spiller::DiskAggReaderLimit(page, page, 256 * page, 71), 71U);
    EXPECT_EQ(Spiller::DiskAggReaderLimit(page, page, 256 * page, 0), 32U);
    EXPECT_EQ(Spiller::DiskAggReaderLimit(0, page, 256 * page, 512), 32U);
    EXPECT_EQ(Spiller::DiskAggReaderLimit(page, page, 0, 512), 32U);
    EXPECT_EQ(Spiller::DiskAggReaderLimit(8 * page, page, 256 * page, 512), 32U);
    EXPECT_EQ(Spiller::DiskAggReaderLimit(page, 8 * page, 256 * page, 512), 32U);
    EXPECT_EQ(Spiller::DiskAggReaderLimit(UINT64_MAX, page, UINT64_MAX, 512), 32U);
}

TEST_F(UbSpillTest, DiskAggCompactsOnlyExcessRunsAndRetainsSuffix)
{
    struct Case {
        int runs;
        size_t limit;
        size_t consumed;
        size_t outputs;
    };
    for (auto c : {Case{32, 32, 0, 0}, Case{33, 32, 2, 1}, Case{33, 128, 0, 0}, Case{119, 128, 0, 0},
                   Case{128, 128, 0, 0}, Case{129, 128, 2, 1}, Case{180, 128, 54, 2}}) {
        SCOPED_TRACE(c.runs);
        Spiller spiller(ints, {0}, {SortOrder(true, false)}, path, LARGE_QUOTA, 4096);
        for (int i = c.runs - 1; i >= 0; --i) {
            PagesIndex index(ints);
            PrepareInts(index, i, 1);
            ASSERT_EQ(spiller.Spill(&index, false, false, nullptr), ErrorCode::SUCCESS);
        }
        auto files = spiller.FinishSpill();
        const auto original = files;
        const auto logical = spiller.GetSpilledBytes();
        ASSERT_EQ(spiller.CompactDiskAggRuns(files, c.limit, false), ErrorCode::SUCCESS);
        ASSERT_EQ(files.size(), original.size() - c.consumed + c.outputs);
        uint64_t rewritten = 0;
        for (size_t i = 0; i < c.outputs; ++i) {
            EXPECT_LE(files[i].totalRowCount, 32U);
            rewritten += files[i].diskBytes;
        }
        for (size_t i = 0; i < c.consumed; ++i) {
            EXPECT_FALSE(std::filesystem::exists(original[i].filePath));
        }
        for (size_t i = c.consumed; i < original.size(); ++i) {
            EXPECT_EQ(files[i - c.consumed + c.outputs].filePath, original[i].filePath);
        }
        EXPECT_EQ(spiller.GetSpilledBytes(), logical);
        EXPECT_EQ(spiller.GetDiskSpilledBytes(), logical + rewritten);
        std::unique_ptr<SpillMerger> merger(spiller.CreateSpillMerger(files, false, nullptr));
        ASSERT_NE(merger, nullptr);
        for (int i = 0; i < c.runs; ++i) {
            auto* batch = merger->CurrentBatch();
            ASSERT_NE(batch, nullptr);
            EXPECT_EQ(static_cast<Vector<int32_t>*>(batch->Get(0))->GetValue(merger->CurrentRowIndex()), i);
            merger->Pop();
        }
        EXPECT_EQ(merger->CurrentBatch(), nullptr);
        merger.reset();
        EXPECT_TRUE(std::filesystem::is_empty(path));
    }
}

TEST_F(UbSpillTest, DiskAggSecondPassOnlyMergesTwoOfThirtyThreeRemainingRuns)
{
    Spiller spiller(ints, {0}, {SortOrder(true, false)}, path, LARGE_QUOTA, 4096);
    for (int i = 0; i < 1025; ++i) {
        PagesIndex index(ints);
        PrepareInts(index, i, 1);
        ASSERT_EQ(spiller.Spill(&index, false, false, nullptr), ErrorCode::SUCCESS);
    }
    auto files = spiller.FinishSpill();
    const auto tail = files.back().filePath;
    const auto original = spiller.GetDiskSpilledBytes();
    ASSERT_EQ(spiller.CompactDiskAggRuns(files, 32, false), ErrorCode::SUCCESS);
    ASSERT_EQ(files.size(), 32U);
    EXPECT_EQ(files.front().totalRowCount, 64U);
    EXPECT_EQ(files.back().filePath, tail);
    EXPECT_EQ(files.back().totalRowCount, 1U);
    const auto firstWave = Spiller::CollectVecBatchSize(ints, IntBatch(0, 32).get());
    EXPECT_EQ(spiller.GetDiskSpilledBytes(), original + 32 * firstWave + files.front().diskBytes);
    spiller.RemoveSpillFiles();
    EXPECT_TRUE(std::filesystem::is_empty(path));
}

TEST_F(UbSpillTest, DiskAggFailedPartialPassPreservesOriginalFilesAndCounters)
{
    Spiller spiller(ints, {0}, {SortOrder(true, false)}, path, LARGE_QUOTA, 4096);
    for (int i = 0; i < 66; ++i) {
        PagesIndex index(ints);
        PrepareInts(index, i, 1);
        ASSERT_EQ(spiller.Spill(&index, false, false, nullptr), ErrorCode::SUCCESS);
    }
    auto files = spiller.FinishSpill();
    const auto physical = spiller.GetDiskSpilledBytes();
    // The first wave is complete when the second encounters the broken input.
    ASSERT_EQ(::truncate(files[33].filePath.c_str(), 0), 0);
    EXPECT_EQ(spiller.CompactDiskAggRuns(files, 32, false), ErrorCode::READ_FAILED);
    ASSERT_EQ(files.size(), 66U);
    EXPECT_EQ(spiller.GetDiskSpilledBytes(), physical);
    for (const auto& file : files)
        EXPECT_TRUE(std::filesystem::exists(file.filePath));
    spiller.RemoveSpillFiles();
    EXPECT_TRUE(std::filesystem::is_empty(path));
}

TEST_F(UbSpillTest, FailedMergeKeepsOriginalRunsAndCleansStagedOutput)
{
    Spiller spiller(ints, {0}, {SortOrder(true, false)}, path, LARGE_QUOTA);
    for (int i = 0; i < 4; ++i) {
        PagesIndex index(ints);
        PrepareInts(index, i, 1);
        ASSERT_EQ(spiller.Spill(&index, false, false, nullptr), ErrorCode::SUCCESS);
    }
    auto files = spiller.FinishSpill();
    const auto logical = spiller.GetSpilledBytes();
    ASSERT_EQ(files.size(), 4U);
    ASSERT_EQ(::truncate(files[3].filePath.c_str(), 0), 0);
    ASSERT_EQ(spiller.CompactSpillFiles(files, 2), ErrorCode::READ_FAILED);
    EXPECT_EQ(spiller.GetSpilledBytes(), logical);
    ErrorCode error = ErrorCode::SUCCESS;
    std::unique_ptr<SpillMerger> failed(spiller.CreateSpillMerger(files, false, nullptr, &error));
    EXPECT_FALSE(failed);
    EXPECT_EQ(error, ErrorCode::READ_FAILED);
    for (const auto& file : files) {
        EXPECT_TRUE(std::filesystem::exists(file.filePath));
    }
    spiller.RemoveSpillFiles();
    EXPECT_TRUE(std::filesystem::is_empty(path));
}

#if GTEST_HAS_DEATH_TEST
void CheckSpillLogging(bool summary, const std::string& dir)
{
    ::setenv("OMNI_SPILL_IO", summary ? "1" : "0", 1);
    DataTypes types({IntType()});
    auto batch = IntBatch(1, 2);
    SpillWriter writer(types, dir, 0, false, "hashagg", 42);
    ASSERT_EQ(writer.WriteVecBatch(batch.get(), Spiller::CollectVecBatchSize(types, batch.get())), ErrorCode::SUCCESS);
    ASSERT_EQ(writer.Close(), ErrorCode::SUCCESS);
    ASSERT_EQ(writer.Close(), ErrorCode::SUCCESS);
    const auto* io = writer.GetIoTimingForTest();
    ASSERT_EQ(io != nullptr, summary);
    if (io) {
        EXPECT_EQ(io->diskIo.bytes, writer.GetFileLength());
    }
    auto info = writer.GetSpillFileInfo();
    SpillReader reader(types, info.filePath, info.fileLength, info.totalRowCount, false, nullptr, false, "hashagg", 42);
    ASSERT_EQ(reader.GetIoTimingForTest() != nullptr, summary);
    std::unique_ptr<VectorBatch> out;
    bool end = false;
    ASSERT_EQ(reader.ReadVecBatch(out, end), ErrorCode::SUCCESS);
    ASSERT_FALSE(end);
}

TEST(UbSpillDeathTest, BasicIoLoggingIsOptIn)
{
    // Environment switches are cached on the first reader or writer in a process.
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
    for (bool enabled : {false, true}) {
        const char* expected =
            !enabled ? "" :
                       "spill-io: tag=hashagg side=read bytes=13 rows=2 .*calls=1 .*task_attempt=42 .*disk_bytes=13";
        ASSERT_EXIT(
            {
                ::alarm(20);
                const auto* tmp = std::getenv("TMPDIR");
                CheckSpillLogging(enabled, tmp && *tmp ? tmp : ::testing::TempDir());
                ::_exit(::testing::Test::HasFailure() ? 1 : 0);
            },
            ::testing::ExitedWithCode(0), expected);
    }
}

int CheckLargeQuota()
{
    RootSpillTracker root;
    root.SetMaxBytes(LARGE_QUOTA);
    ChildSpillTracker child(&root, LARGE_QUOTA);
    for (SpillTracker* tracker : std::vector<SpillTracker*>{&root, &child}) {
        if (tracker->CheckIfExceedAndReserve(LARGE_QUOTA - 1) || !tracker->CheckIfExceedAndReserve(1) ||
            !tracker->CheckIfExceedAndReserve(UINT64_MAX)) {
            return 1;
        }
        tracker->Release(LARGE_QUOTA);
        if (tracker->GetSpilledBytes() != 0) {
            return 2;
        }
    }
    std::atomic<bool> failed{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < 500; ++i) {
                if (root.CheckIfExceedAndReserve(1ULL << 30)) {
                    failed.store(true);
                    return;
                }
                root.Release(1ULL << 30);
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    return failed.load() || root.GetSpilledBytes() != 0 ? 3 : 0;
}

TEST(UbSpillDeathTest, SixGiBQuotaAndConcurrentRollbackFinishWithinTimeout)
{
    ASSERT_EXIT(
        {
            ::alarm(20);
            ::_exit(CheckLargeQuota());
        },
        ::testing::ExitedWithCode(0), "");
}

int CheckCloseFailure(const std::string& path, bool compress)
{
    ::signal(SIGXFSZ, SIG_IGN);
    const struct rlimit limit {
        0, 0
    };
    if (::setrlimit(RLIMIT_FSIZE, &limit) != 0) {
        return 1;
    }
    DataTypes types({IntType()});
    auto input = IntBatch(1, 8);
    SpillWriter writer(types, path, 4096, compress);
    if (writer.WriteVecBatch(input.get(), Spiller::CollectVecBatchSize(types, input.get())) != ErrorCode::SUCCESS) {
        return 2;
    }
    try {
        if (writer.Close() == ErrorCode::SUCCESS) {
            return 3;
        }
    } catch (const std::system_error&) {
        // The compressor's OutputStream propagates a failed write as an exception.
    }
    const auto info = writer.GetSpillFileInfo();
    return writer.HasLocalWriteBufferForTest() || !info.filePath.empty() || info.totalRowCount != 0 ||
                   !std::filesystem::is_empty(path) ?
               4 :
               0;
}

TEST_F(UbSpillTest, FinalWriteFailureDoesNotPublishOrLeak)
{
    for (bool compress : {false, true}) {
        ASSERT_EXIT(
            {
                ::alarm(20);
                ::_exit(CheckCloseFailure(path, compress));
            },
            ::testing::ExitedWithCode(0), "");
    }
}
#endif
} // namespace
} // namespace omniruntime::op
