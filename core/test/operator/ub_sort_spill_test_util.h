/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: Task-pool fixtures for the sorted-run spill operators.
 */
#ifndef OMNI_RUNTIME_UB_SORT_SPILL_TEST_UTIL_H
#define OMNI_RUNTIME_UB_SORT_SPILL_TEST_UTIL_H

#include <unistd.h>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "memory/remote_memory/ordinary_remote_allocator.h"
#include "memory/remote_memory/remote_spill_memory.h"
#include "memory/remote_memory/ub_block_provider.h"
#include "operator/operator.h"
#include "operator/reclaim_context.h"
#include "plannode/RowVectorStream.h"
#include "util/test_pool_fixture.h"
#include "util/type_util.h"

namespace omniruntime::test::ubspill {
using vec::Vector;
using vec::VectorBatch;

constexpr uint64_t kBlockBytes = 4ULL << 20;

// Only the physical provider is simulated. Allocation, admission, serialization,
// disk fallback and the ownership transfer to readers use production code.
class TestBlockProvider final : public mem::UbBlockProvider {
public:
    const char* Name() const noexcept override
    {
        return "operator-test";
    }
    uint64_t UnitBytes() const noexcept override
    {
        return kBlockBytes;
    }

    mem::UbBlockAcquireResult AcquireBlock(size_t bytes, bool, bool dedicated) override
    {
        ++attempts;
        mem::UbBlockAcquireResult result;
        // Ordinary arenas require a cache-line aligned base.
        if (::posix_memalign(&result.handle.ptr, 64, bytes) != 0) {
            result.status = -1;
            return result;
        }
        std::memset(result.handle.ptr, 0, bytes);
        ++liveBlocks;
        result.handle.bytes = bytes;
        result.handle.dedicated = dedicated;
        result.handle.locality = locality.load();
        return result;
    }

    mem::UbBlockAcquireResult AcquireBlockForPool(size_t bytes, bool preferLocal, bool dedicated,
                                                  mem::UbBlockCategory category) override
    {
        if (category == mem::UbBlockCategory::Ordinary) {
            ++ordinaryAttempts;
        }
        return AcquireBlock(bytes, preferLocal, dedicated);
    }

    int ReleaseBlock(mem::UbBlockHandle&& handle) override
    {
        std::free(handle.ptr);
        --liveBlocks;
        return 0;
    }

    bool IsLocalMemoryPressured() override
    {
        return false;
    }
    bool Shutdown() override
    {
        return liveBlocks.load() == 0;
    }
    void ForceCleanupOnProcessExit() noexcept override {}
    mem::UbBlockProviderStats GetStats() const override
    {
        return {};
    }
    void SetHugePageEnabled(bool) override {}

    std::atomic<mem::UbBlockLocality> locality{mem::UbBlockLocality::RemoteUbShmem};
    std::atomic<int> attempts{0};
    std::atomic<int> ordinaryAttempts{0};
    std::atomic<int> liveBlocks{0};
};

template <typename T>
using OperatorPtr = std::unique_ptr<T, decltype(&op::Operator::DeleteOperator)>;

// Model an executor with a small amount of local capacity left. A competing
// task releases its memory after one arbitration, so the merge can proceed.
class SortedReservationListener final : public mem::PoolListener {
public:
    bool wouldSpill(int64_t delta) override
    {
        return delta > 0 && delta > limit - billed;
    }

    void allocationChanged(int64_t delta) override
    {
        const auto request = op::CurrentReservationRequest();
        if (wouldSpill(delta)) {
            ++denials;
            lastEstimate = request.estimate;
            limit = 6LL << 30;
            if (reclaimPool) {
                billed -= reclaimPool->reclaim(delta);
            }
            throw mem::ReservationDenied("sorted run local reservation denied");
        }
        billed += delta;
    }

    int64_t limit = 6LL << 30;
    int64_t billed = 0;
    int64_t lastEstimate = 0;
    int denials = 0;
    mem::OmniTaskMemoryPool* reclaimPool = nullptr;
};

class SortedSpillTest : public TestPoolFixture {
protected:
    void SetUp() override
    {
        TestPoolFixture::SetUp();
        auto pattern = (std::filesystem::temp_directory_path() / "omni-ub-spill-XXXXXX").string();
        ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
        path = std::move(pattern);
        mem::ResetRemoteLeasePoolForTest();
        mem::SetUbBlockBackendModeForTest(mem::UbBlockBackendMode::DynamicShmem);
        mem::SetUbBlockProviderForTest(provider);
    }

    void TearDown() override
    {
        EXPECT_EQ(pool()->currentBytes(), 0);
        TestPoolFixture::TearDown();
        mem::ClearIdleRemoteSpill();
        EXPECT_EQ(provider->liveBlocks.load(), 0);
        EXPECT_EQ(mem::GetOrdinaryLeaseBorrowed(), 0u);
        mem::ResetRemoteLeasePoolForTest();
        if (!path.empty()) {
            EXPECT_TRUE(std::filesystem::is_empty(path));
            std::filesystem::remove_all(path);
        }
    }

    config::QueryConfig Query(const std::string& operators, bool compress = false, const std::string& budget = "4m",
                              uint64_t maxSpillBytes = 32ULL << 20) const
    {
        using Q = config::QueryConfig;
        std::unordered_map<std::string, std::string> values{
            {Q::kSpillEnabled, "true"},
            {Q::kOrderBySpillEnabled, "true"},
            {Q::kWindowSpillEnabled, "true"},
            {Q::kAggregationSpillEnabled, "true"},
            {Q::KSpillDir, path},
            {Q::KColumnarSpillDirDiskReserveSize, std::to_string(maxSpillBytes)},
            {Q::kMaxSpillBytes, std::to_string(maxSpillBytes)},
            {Q::KColumnarSpillWriteBufferSize, compress ? "65536" : "0"},
            {Q::KColumnarSpillEnableCompress, compress ? "true" : "false"}};
        if (!operators.empty()) {
            values.emplace("spark.omni.ub.pool.size", budget);
            values.emplace("spark.omni.ub.borrow.operators", operators);
        }
        return Q(std::move(values));
    }

    static void ExpectPolicy(mem::UbPolicy actual, mem::UbPolicy expected)
    {
        EXPECT_EQ(actual.borrow, expected.borrow);
    }

    template <typename Check>
    void CheckPolicyModes(const std::string& name, mem::UbOperator kind, Check check)
    {
        for (const bool borrow : {false, true}) {
            SCOPED_TRACE(borrow);
            const mem::UbPolicy expected{borrow};
            // A nonempty list selecting a different operator still means off here.
            const config::QueryConfig query(std::unordered_map<std::string, std::string>{
                {"spark.omni.ub.pool.size", "4m"}, {"spark.omni.ub.borrow.operators", borrow ? name : "hashjoin"}});
            ExpectPolicy(query.ubPolicy(kind), expected);
            OperatorConfig native;
            native.SetUbPolicy(expected);
            ExpectPolicy(OperatorConfig(native).GetUbPolicy(), expected);
            check(native, query, expected);
        }
        const config::QueryConfig rejectSpill(std::unordered_map<std::string, std::string>{
            {"spark.omni.ub.pool.size", "4m"}, {"spark.omni.ub.spill.operators", name}});
        EXPECT_THROW(rejectSpill.ubPolicy(kind), std::invalid_argument);
        EXPECT_EQ(provider->attempts.load(), 0);
    }

    template <typename T>
    OperatorPtr<T> Create(op::OperatorFactory& factory, mem::OmniTaskMemoryPool* task = nullptr)
    {
        OperatorPtr<T> node(static_cast<T*>(factory.CreateOperator(task ? task : pool())),
                            op::Operator::DeleteOperator);
        node->setNoMoreInput(false);
        return node;
    }

    VectorBatch* Pairs(std::initializer_list<std::pair<int64_t, int64_t>> rows, mem::OmniTaskMemoryPool* task = nullptr)
    {
        if (!task) {
            task = pool();
        }
        const auto size = static_cast<int32_t>(rows.size());
        auto batch = std::make_unique<VectorBatch>(size);
        auto* keys = new Vector<int64_t>(size, task);
        batch->Append(keys);
        auto* values = new Vector<int64_t>(size, task);
        batch->Append(values);
        int32_t row = 0;
        for (const auto& [key, value] : rows) {
            keys->SetValue(row, key);
            values->SetValue(row++, value);
        }
        return batch.release();
    }

    static std::unique_ptr<VectorBatch> Next(op::Operator& node)
    {
        VectorBatch* out = nullptr;
        node.GetOutput(&out);
        return std::unique_ptr<VectorBatch>(out);
    }

    static int64_t Value(VectorBatch& batch, int32_t col, int32_t row)
    {
        return static_cast<Vector<int64_t>*>(batch.Get(col))->GetValue(row);
    }

    std::string path;
    std::shared_ptr<TestBlockProvider> provider = std::make_shared<TestBlockProvider>();
    type::DataTypesPtr types =
        std::make_shared<type::DataTypes>(std::vector<type::DataTypePtr>{type::LongType(), type::LongType()});
    PlanNodePtr input = std::make_shared<ValueStreamNode>("input", types, nullptr);
};
} // namespace omniruntime::test::ubspill
#endif // OMNI_RUNTIME_UB_SORT_SPILL_TEST_UTIL_H
