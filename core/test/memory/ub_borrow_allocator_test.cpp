/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 */
#include <gtest/gtest.h>

#include <sys/mman.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "memory/aligned_buffer.h"
#include "memory/allocator.h"
#include "memory/pool_listener.h"
#include "memory/remote_memory/ordinary_remote_allocator.h"
#include "memory/remote_memory/remote_spill_memory.h"
#include "memory/remote_memory/ub_block_provider.h"
#include "memory/ub_policy.h"
#include "operator/operator.h"
#include "operator/reclaim_context.h"
#include "operator/spillable_operator.h"
#include "vector/large_string_container.h"
#include "vector/vector.h"

namespace omniruntime::mem::test {
namespace {
constexpr int64_t MiB = int64_t{1} << 20;
constexpr int64_t GiB = int64_t{1} << 30;
constexpr int64_t Unit = 4 * MiB;

// Re-exec the selected test so neither worker threads nor terminal shutdown
// state can leak between cases. A hung child must fail the test, not the suite.
void InChild(void (*body)())
{
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
    ASSERT_EXIT(
        {
            std::signal(SIGALRM, SIG_DFL);
            ::alarm(30);
            body();
            // ASSERT_EXIT captures stderr, while the child skips normal GTest reporting.
            if (::testing::Test::HasFailure()) {
                const auto* report = ::testing::UnitTest::GetInstance()->current_test_info()->result();
                for (int i = 0; i < report->total_part_count(); ++i) {
                    const auto& part = report->GetTestPartResult(i);
                    if (part.failed())
                        std::fprintf(stderr, "line %d: %s\n", part.line_number(), part.message());
                }
            }
            ::_exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

// Real, page-aligned, sparsely touched mappings. This exercises the actual
// shared budget, including a 6 GiB request, without requiring a UB SDK.
class MappedBlocks final : public UbBlockProvider {
public:
    explicit MappedBlocks(uint64_t unit) : unit_(unit) {}
    const char* Name() const noexcept override
    {
        return "ub-borrow-test";
    }
    uint64_t UnitBytes() const noexcept override
    {
        return unit_;
    }
    UbBlockAcquireResult AcquireBlock(size_t bytes, bool, bool dedicated) override
    {
        ++calls;
        UbBlockAcquireResult result;
        void* base = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (base == MAP_FAILED) {
            result.status = -1;
            return result;
        }
        mapped += bytes;
        result.handle.ptr = base;
        result.handle.bytes = bytes;
        result.handle.locality = UbBlockLocality::LocalOsMmap;
        result.handle.dedicated = dedicated;
        return result;
    }
    int ReleaseBlock(UbBlockHandle&& block) override
    {
        if (::munmap(block.ptr, block.bytes) != 0)
            return -1;
        mapped -= block.bytes;
        return 0;
    }
    bool IsLocalMemoryPressured() override
    {
        return false;
    }
    bool Shutdown() override
    {
        return mapped.load() == 0;
    }
    void ForceCleanupOnProcessExit() noexcept override {}
    UbBlockProviderStats GetStats() const override
    {
        return {};
    }
    void SetHugePageEnabled(bool) override {}

    std::atomic<uint64_t> calls{0};
    std::atomic<uint64_t> mapped{0};

private:
    const uint64_t unit_;
};

class BorrowPool {
public:
    explicit BorrowPool(uint64_t bytes, uint64_t unit = Unit) : blocks(std::make_shared<MappedBlocks>(unit))
    {
        SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
        SetUbBlockProviderForTest(blocks);
        ConfigureRemoteLeaseIdleTimeoutMs(60000);
        ConfigureTaskUbPool(bytes);
    }
    ~BorrowPool()
    {
        EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 0U);
        EXPECT_TRUE(ShutdownRemoteMemoryForExit());
        // Background maintenance shares this count with allocations until the worker stops.
        EXPECT_EQ(GetRemoteLeaseStats().inFlightSdkOps, 0U);
        EXPECT_EQ(GetOrdinaryLeaseBorrowed(), 0U);
        EXPECT_EQ(blocks->mapped.load(), 0U);
    }
    std::shared_ptr<MappedBlocks> blocks;
};

class LimitedListener final : public PoolListener {
public:
    bool wouldSpill(int64_t delta) override
    {
        if (!predictPressure)
            return false;
        ++probes;
        lastProbe = delta;
        return delta > limit - billed;
    }

    void allocationChanged(int64_t diff) override
    {
        if (diff > 0 && fail)
            fail();
        if (diff > limit - billed) {
            ++denied;
            throw ReservationDenied("test Spark limit");
        }
        billed += diff;
        if (diff < 0)
            repaid -= diff;
    }

    int64_t limit = 0;
    int64_t billed = 0;
    int64_t repaid = 0;
    int denied = 0;
    int probes = 0;
    int64_t lastProbe = 0;
    bool predictPressure = false;
    std::function<void()> fail;
};

class TestOperator final : public op::Operator {
public:
    explicit TestOperator(OmniTaskMemoryPool* pool) : op::Operator(pool) {}
    int32_t AddInput(vec::VectorBatch*) override
    {
        return 0;
    }
    int32_t GetOutput(vec::VectorBatch**) override
    {
        return 0;
    }
};

TEST(UbBorrow, DefaultOffDoesNotInstallAnIdleHookOrStartThePool)
{
    InChild([] {
        static bool sentinel = false;
        RegisterOrdinaryIdleCleanupHook([](uint64_t) { sentinel = true; });
        ConfigureOrdinaryRemoteAllocator(0);
        EXPECT_EQ(GetOrdinaryRemoteLimit(), 0U);
        EXPECT_EQ(TryBorrowOrdinaryRemote(1, false), nullptr);
        LimitedListener listener;
        OmniTaskMemoryPool task(&listener);
        Allocator allocator(&task);
        EXPECT_THROW(allocator.Alloc(64), ReservationDenied);
        listener.limit = 64;
        auto* local = allocator.Alloc(64, true);
        EXPECT_FALSE(FreeOrdinaryRemote(local));
        allocator.Free(local, 64);
        EXPECT_EQ(listener.billed, 0);
        EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 0U);
        EXPECT_EQ(GetOrdinaryRemotePeakLiveBytes(), 0U);
        RunOrdinaryIdleCleanupHook(0);
        EXPECT_TRUE(sentinel);
        EXPECT_FALSE(NeedsRemoteMemoryShutdownOnExit());
        RegisterOrdinaryIdleCleanupHook(nullptr);
    });
}

TEST(UbBorrow, SixGiBTaskUsesLocalFirstThenBorrowsAfterRollbackInBothOverloads)
{
    InChild([] {
        BorrowPool pool(2 * Unit);
        LimitedListener listener;
        listener.limit = 6 * GiB;
        OmniTaskMemoryPool task(&listener);
        Allocator allocator(&task);
        TestOperator enabled(&task);
        enabled.setUbBorrowEnabled(true);
        TestOperator disabled(&task);
        task.AddMemory(listener.limit - 64);
        void* local = nullptr;
        void* plain = nullptr;
        void* scoped = nullptr;
        {
            op::ActiveOperatorCallSection active(&enabled, "GetOutput");
            local = allocator.Alloc(64, true);
            EXPECT_EQ(pool.blocks->calls.load(), 0U);
            EXPECT_EQ(task.currentBytes(), listener.limit);
            EXPECT_FALSE(task.maybeReserve(Unit));
            EXPECT_EQ(task.availableReservation(), 0);
            plain = allocator.Alloc(65, true);
            {
                auto scope = task.accountingScope();
                scoped = allocator.Alloc(2 * MiB, scope, true);
            }
            ASSERT_NE(plain, nullptr);
            ASSERT_NE(scoped, nullptr);
            EXPECT_EQ(reinterpret_cast<uintptr_t>(plain) % 64, 0U);
            EXPECT_EQ(reinterpret_cast<uintptr_t>(scoped) % 64, 0U);
            EXPECT_EQ(static_cast<char*>(plain)[64], 0);
            EXPECT_EQ(static_cast<char*>(scoped)[2 * MiB - 1], 0);
            EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 2 * MiB + 128);
            EXPECT_EQ(task.currentBytes(), listener.limit);
            EXPECT_EQ(task.peakBytes(), listener.limit);
            EXPECT_EQ(listener.billed, listener.limit);
            EXPECT_EQ(listener.repaid, 0);
            {
                op::ActiveOperatorCallSection nested(&disabled, "AddInput");
                EXPECT_THROW(allocator.Alloc(64), ReservationDenied);
            }
            LimitedListener otherListener;
            OmniTaskMemoryPool other(&otherListener);
            Allocator otherAllocator(&other);
            EXPECT_THROW(otherAllocator.Alloc(64), ReservationDenied);
            const auto wrongScope = other.accountingScope();
            EXPECT_THROW(allocator.Alloc(64, wrongScope), std::logic_error);
            EXPECT_THROW(allocator.Alloc(16 * MiB), ReservationDenied);
        }
        EXPECT_THROW(allocator.Alloc(64), ReservationDenied);
        std::thread consumer([&] {
            op::ActiveOperatorCallSection active(&disabled, "GetOutput");
            allocator.Free(plain, 65);
            allocator.Free(scoped, 2 * MiB);
        });
        consumer.join();
        EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 0U);
        EXPECT_EQ(listener.repaid, 0);
        EXPECT_EQ(task.currentBytes(), listener.limit);
        allocator.Free(local, 64);
        task.SubMemory(listener.limit - 64);
        task.releaseUnusedReservation();
        EXPECT_EQ(listener.billed, 0);
        EXPECT_EQ(listener.repaid, listener.limit);
    });
}

TEST(UbBorrow, SixGiBPressureUsesRealBackingBeforeReclaimAndReleasesUnusedSpace)
{
    InChild([] {
        BorrowPool pool(6 * GiB);
        LimitedListener listener;
        listener.limit = 6 * GiB;
        listener.predictPressure = true;
        OmniTaskMemoryPool task(&listener);
        TestOperator enabled(&task), disabled(&task);
        enabled.setUbBorrowEnabled(true);
        Allocator alloc(&task);
        task.AddMemory(listener.limit - 2 * MiB);
        void* escaped = nullptr;
        {
            op::ActiveOperatorCallSection active(&enabled, "AddInput");
            // Growth rounding alone must not displace an allocation that fits locally.
            ASSERT_TRUE(task.maybeReserveForOperator(2 * MiB));
            EXPECT_EQ(pool.blocks->calls.load(), 0U);
            void* local = alloc.Alloc(2 * MiB);
            ASSERT_EQ(task.currentBytes(), listener.limit);
            ASSERT_TRUE(task.maybeReserveForOperator(6 * GiB));
            EXPECT_EQ(GetOrdinaryLeaseBorrowed(), 6 * GiB);
            EXPECT_EQ(task.availableReservation(), 0);
            EXPECT_EQ(task.availableForOperator(), 6 * GiB);
            EXPECT_EQ(task.ubBorrowedBytes(), 0U);
            EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 0U);
            {
                op::ActiveOperatorCallSection nested(&disabled, "AddInput");
                EXPECT_EQ(task.availableForOperator(), 0);
                const auto probes = listener.probes;
                EXPECT_FALSE(task.maybeReserveForOperator(1024));
                EXPECT_EQ(listener.probes, probes);
            }
            const int denials = listener.denied;
            escaped = alloc.Alloc(65, true);
            ASSERT_NE(escaped, nullptr);
            EXPECT_EQ(static_cast<unsigned char*>(escaped)[64], 0);
            {
                auto scope = task.accountingScope();
                auto* second = alloc.Alloc(2 * MiB, scope);
                ASSERT_NE(second, nullptr);
                EXPECT_EQ(task.availableForOperator(), 6 * GiB - 128 - 2 * MiB);
                alloc.Free(second, 2 * MiB);
            }
            EXPECT_EQ(listener.denied, denials);
            EXPECT_EQ(task.ubBorrowedBytes(), 2 * MiB + 65);
            EXPECT_EQ(enabled.stats().ubBeforeReclaimBytes, task.ubBorrowedBytes());
            EXPECT_EQ(disabled.stats().ubBorrowedBytes, 0U);
            alloc.Free(local, 2 * MiB);
            task.releaseUnusedReservation();
            EXPECT_EQ(task.availableForOperator(), 0);
        }
        EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 128U);
        std::thread reader([&] { alloc.Free(escaped, 65); });
        reader.join();
        task.SubMemory(listener.limit - 2 * MiB);
        // Freeing local data leaves the Task's reservation available for reuse.
        EXPECT_EQ(task.availableReservation(), listener.limit - 2 * MiB);
        task.releaseUnusedReservation();
        EXPECT_EQ(listener.repaid, listener.limit);
        EXPECT_EQ(listener.billed, 0);
        ClearIdleRemoteSpill();
        EXPECT_EQ(GetOrdinaryLeaseBorrowed(), 0U);
    });
}

TEST(UbBorrow, ResidentGrowthProtectsLocalInputAcrossTaskSizes)
{
    InChild([] {
        BorrowPool pool(6 * GiB);
        // Local usage near the execution share with 8 slots and over-acquire.
        for (const auto& [billedMiB, marginMiB] :
             std::vector<std::pair<int, int>>{{63, 0}, {64, 8}, {180, 16}, {192, 24}, {256, 32}, {552, 32}}) {
            SCOPED_TRACE(billedMiB);
            LimitedListener listener;
            listener.predictPressure = true;
            const int64_t billed = billedMiB * MiB;
            const int64_t margin = marginMiB * MiB;
            listener.limit = billed + (margin ? margin - 1 : 0);
            OmniTaskMemoryPool task(&listener);
            TestOperator owner(&task);
            owner.setUbBorrowEnabled(true);
            Allocator alloc(&task);
            task.AddMemory(billed - 8 * MiB);
            ASSERT_TRUE(task.maybeReserve(8 * MiB));
            void* payload = nullptr;
            {
                op::ActiveOperatorCallSection active(&owner, "addInput");
                op::ResidentGrowthSection growth(true);
                ASSERT_TRUE(task.maybeReserveForOperator(8 * MiB));
                EXPECT_EQ(listener.lastProbe, margin);
                {
                    op::ActiveOperatorCallSection nested(&owner, "getOutput");
                    EXPECT_FALSE(op::ResidentGrowthSection::Active());
                }
                EXPECT_TRUE(op::ResidentGrowthSection::Active());
                payload = alloc.Alloc(8 * MiB);
                EXPECT_EQ(detail::IsOrdinaryAllocation(payload), margin != 0);
                EXPECT_EQ(task.availableReservation(), margin ? 8 * MiB : 0);
                EXPECT_EQ(listener.billed, billed);
            }
            if (margin) {
                auto* input = alloc.Alloc(8 * MiB);
                EXPECT_FALSE(detail::IsOrdinaryAllocation(input));
                EXPECT_EQ(listener.billed, billed);
                alloc.Free(input, 8 * MiB);
            }
            EXPECT_EQ(task.reclaimDiagnostics().calls, 0U);
            EXPECT_EQ(listener.denied, 0);
            alloc.Free(payload, 8 * MiB);
            task.SubMemory(billed - 8 * MiB);
            task.releaseUnusedReservation();
            EXPECT_EQ(listener.billed, 0);
        }
    });
}

TEST(UbBorrow, TwoGiBFullPoolRetriesExactLocalSizeWithoutSoftMargin)
{
    InChild([] {
        BorrowPool pool(2 * GiB);
        const auto held = ReserveUbBroadcastBytes(2 * GiB);
        LimitedListener listener;
        listener.limit = 183 * MiB;
        listener.predictPressure = true;
        OmniTaskMemoryPool task(&listener);
        TestOperator owner(&task);
        owner.setUbBorrowEnabled(true);
        Allocator alloc(&task);
        task.AddMemory(180 * MiB);
        {
            op::ActiveOperatorCallSection active(&owner, "addInput");
            op::ResidentGrowthSection growth(true);
            // 8 MiB rounding would be denied, the exact 3 MiB still fit.
            ASSERT_TRUE(task.maybeReserveForOperator(3 * MiB));
            EXPECT_EQ(task.availableReservation(), 3 * MiB);
            auto* local = alloc.Alloc(3 * MiB);
            EXPECT_FALSE(detail::IsOrdinaryAllocation(local));
            EXPECT_TRUE(task.maybeReserveForOperator(0));
            alloc.Free(local, 3 * MiB);
            ASSERT_TRUE(task.maybeReserveForOperator(3 * MiB));
            EXPECT_EQ(listener.denied, 0);
        }
        ReleaseUbBroadcastBytes(held);
        EXPECT_EQ(task.ubBorrowedBytes(), 0U);
        task.SubMemory(180 * MiB);
        task.releaseUnusedReservation();
        EXPECT_EQ(listener.billed, 0);
    });
}

TEST(UbBorrow, MultiUnitAddInputUnwindReturnsHeadroomAndRespectsZeroTimeout)
{
    InChild([] {
        constexpr int64_t unit = 128 * MiB;
        constexpr int64_t request = unit + 64;
        BorrowPool pool(2 * unit, unit);
        LimitedListener listener;
        listener.predictPressure = true;
        OmniTaskMemoryPool task(&listener);
        TestOperator owner(&task);
        owner.setUbBorrowEnabled(true);
        auto addInput = [&](bool fail) {
            op::ActiveOperatorCallSection active(&owner, "AddInput");
            ASSERT_TRUE(task.maybeReserveForOperator(request));
            EXPECT_EQ(task.availableForOperator(), request);
            if (fail)
                throw std::runtime_error("aborted input");
        };

        RemoteLeaseTestHooks hooks;
        hooks.onBeforeReserveCommitFn = [] {
            throw std::bad_alloc();
        };
        SetRemoteLeaseTestHooksForTest(std::move(hooks));
        EXPECT_THROW(addInput(false), std::bad_alloc);
        SetRemoteLeaseTestHooksForTest({});
        EXPECT_EQ(GetRemoteLeaseStats().reservedOrdinaryBytes, 0U);
        EXPECT_EQ(pool.blocks->mapped.load(), 0U);
        EXPECT_THROW(addInput(true), std::runtime_error);
        EXPECT_EQ(task.availableForOperator(), 0);
        addInput(false);
        EXPECT_EQ(pool.blocks->calls.load(), 1U);
        EXPECT_EQ(GetOrdinaryLeaseBorrowed(), 2 * unit);
        EXPECT_EQ(task.ubBorrowedBytes(), 0U);
        EXPECT_EQ(task.reservedBytes(), 0);
        EXPECT_EQ(listener.denied, 0);
        ClearIdleRemoteSpill();
        EXPECT_EQ(pool.blocks->mapped.load(), 0U);
        ConfigureRemoteLeaseIdleTimeoutMs(0);
        RemoteLeaseTestHooks after;
        after.afterSdkMallocBeforeRelockFn = [] {
            throw std::bad_alloc();
        };
        SetRemoteLeaseTestHooksForTest(std::move(after));
        EXPECT_THROW(addInput(false), std::bad_alloc);
        SetRemoteLeaseTestHooksForTest({});
        EXPECT_EQ(pool.blocks->calls.load(), 2U);
        EXPECT_EQ(GetRemoteLeaseStats().quarantineLeaseCount, 0U);
        EXPECT_EQ(GetRemoteLeaseStats().reservedOrdinaryBytes, 0U);
        EXPECT_EQ(pool.blocks->mapped.load(), 0U);
        addInput(false);
        EXPECT_EQ(pool.blocks->calls.load(), 3U);
        EXPECT_EQ(GetOrdinaryLeaseBorrowed(), 0U);
        EXPECT_EQ(pool.blocks->mapped.load(), 0U);
    });
}

TEST(UbBorrow, OperatorScopeCannotStealHeadroomAndQuotaMissReturnsToListener)
{
    InChild([] {
        BorrowPool pool(Unit);
        LimitedListener listener;
        listener.predictPressure = true;
        OmniTaskMemoryPool task(&listener);
        TestOperator owner(&task), peer(&task);
        owner.setUbBorrowEnabled(true);
        peer.setUbBorrowEnabled(true);
        Allocator alloc(&task);
        try {
            op::ActiveOperatorCallSection outer(&owner, "AddInput");
            ASSERT_TRUE(task.maybeReserveForOperator(Unit));
            std::thread sibling([&] {
                op::ActiveOperatorCallSection inner(&peer, "AddInput");
                EXPECT_EQ(task.availableForOperator(), 0);
                EXPECT_FALSE(task.maybeReserveForOperator(Unit));
                EXPECT_THROW(alloc.Alloc(Unit), ReservationDenied);
                EXPECT_EQ(peer.stats().ubBorrowedBytes, 0U);
            });
            sibling.join();
            EXPECT_EQ(listener.denied, 2);
            EXPECT_EQ(task.availableForOperator(), Unit);
            throw std::runtime_error("abort active call");
        } catch (const std::runtime_error& failure) {
            EXPECT_STREQ(failure.what(), "abort active call");
        }
        ClearIdleRemoteSpill();
        EXPECT_EQ(GetOrdinaryLeaseBorrowed(), 0U);
        EXPECT_EQ(task.currentBytes(), 0);
        EXPECT_EQ(task.reservedBytes(), 0);
        op::ActiveOperatorCallSection next(&peer, "GetOutput");
        auto* payload = alloc.Alloc(Unit);
        EXPECT_EQ(listener.denied, 2);
        EXPECT_EQ(peer.stats().ubBeforeReclaimBytes, Unit);
        EXPECT_EQ(peer.stats().ubBorrowedBytes, Unit);
        alloc.Free(payload, Unit);
    });
}

TEST(UbBorrow, OperatorHandlesStalePressureAndFailedGrowthWithoutLosingItsReservation)
{
    InChild([] {
        BorrowPool pool(Unit);
        LimitedListener listener;
        OmniTaskMemoryPool task(&listener);
        TestOperator owner(&task);
        owner.setUbBorrowEnabled(true);
        Allocator alloc(&task);
        op::ActiveOperatorCallSection active(&owner, "AddInput");
        listener.fail = [] {
            throw std::runtime_error("JNI failure");
        };
        EXPECT_THROW(task.maybeReserveForOperator(MiB), std::runtime_error);
        EXPECT_EQ(pool.blocks->calls.load(), 0U);
        listener.fail = {};
        ASSERT_TRUE(task.maybeReserveForOperator(3 * MiB));
        EXPECT_EQ(listener.denied, 1);
        EXPECT_EQ(task.reservedBytes(), 0);
        EXPECT_EQ(task.availableForOperator(), 3 * MiB);
        listener.predictPressure = true;
        ASSERT_TRUE(task.maybeReserveForOperator(Unit));
        EXPECT_EQ(pool.blocks->calls.load(), 1U);
        auto* tail = static_cast<char*>(alloc.Alloc(MiB));
        tail[0] = 42;
        EXPECT_FALSE(task.maybeReserveForOperator(Unit));
        EXPECT_THROW(alloc.Alloc(Unit), ReservationDenied);
        EXPECT_EQ(task.availableForOperator(), 3 * MiB);
        auto* head = alloc.Alloc(3 * MiB, true);
        EXPECT_EQ(tail[0], 42);
        EXPECT_EQ(task.availableForOperator(), 0);
        EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), Unit);
        alloc.Free(head, 3 * MiB);
        alloc.Free(tail, MiB);
        EXPECT_EQ(listener.billed, 0);
    });
}

TEST(UbBorrow, FatalListenerErrorsAndQuotaMissPreserveTheOriginalException)
{
    InChild([] {
        BorrowPool pool(Unit);
        LimitedListener listener;
        OmniTaskMemoryPool task(&listener);
        Allocator allocator(&task);
        TestOperator enabled(&task);
        enabled.setUbBorrowEnabled(true);
        op::ActiveOperatorCallSection active(&enabled, "GetOutput");
        listener.fail = [] {
            throw std::runtime_error("cancelled in JNI");
        };
        try {
            allocator.Alloc(1024);
            FAIL() << "unexpected allocation";
        } catch (const std::runtime_error& error) {
            EXPECT_STREQ(error.what(), "cancelled in JNI");
        }
        {
            auto scope = task.accountingScope();
            listener.fail = [] {
                throw std::bad_alloc();
            };
            EXPECT_THROW(allocator.Alloc(1024, scope), std::bad_alloc);
        }
        EXPECT_THROW(vec::LargeStringBuffer::Create(Unit, &task), std::bad_alloc);
        EXPECT_EQ(pool.blocks->calls.load(), 0U);
        EXPECT_EQ(task.currentBytes(), 0);
        listener.fail = nullptr;
        void* full = allocator.Alloc(Unit);
        ASSERT_NE(full, nullptr);
        try {
            allocator.Alloc(64);
            FAIL() << "UB must not exceed the shared cap";
        } catch (const ReservationDenied& error) {
            EXPECT_STREQ(error.what(), "test Spark limit");
        }
        EXPECT_EQ(task.currentBytes(), 0);
        EXPECT_EQ(listener.repaid, 0);
        allocator.Free(full, Unit);
    });
}

TEST(UbBorrow, ExistingHeadroomAndSynchronousRepaymentSurviveFallback)
{
    InChild([] {
        class LocalDonor final : public op::SpillableOperator {
        public:
            explicit LocalDonor(Allocator& allocator)
                : buffer(std::make_unique<AlignedBuffer<uint8_t>>(2 * MiB, &allocator))
            {
            }
            uint64_t reclaimableBytes() const override
            {
                return buffer ? 2 * MiB : 0;
            }
            int64_t reclaim(int64_t target) override
            {
                EXPECT_EQ(target, MiB);
                const auto bytes = reclaimableBytes();
                buffer.reset();
                return static_cast<int64_t>(bytes);
            }
            bool isInNonReclaimableSection() const noexcept override
            {
                return false;
            }
            op::Operator* operatorBase() noexcept override
            {
                return nullptr;
            }
            const char* reclaimableName() const noexcept override
            {
                return "ub-borrow-local-donor";
            }

        private:
            std::unique_ptr<AlignedBuffer<uint8_t>> buffer;
        };

        BorrowPool pool(16 * MiB);
        for (bool headroom : {true, false}) {
            for (int64_t repaid : {int64_t{0}, MiB, 2 * MiB}) {
                SCOPED_TRACE(::testing::Message() << "headroom=" << headroom << " repaid=" << repaid);
                LimitedListener listener;
                listener.limit = 8 * MiB;
                OmniTaskMemoryPool task(&listener);
                Allocator allocator(&task);
                if (headroom) {
                    ASSERT_TRUE(task.maybeReserve(1));
                }
                task.AddMemory(2 * MiB);
                LocalDonor donor(allocator);
                const auto original = headroom ? 8 * MiB : 4 * MiB;
                ASSERT_EQ(task.currentBytes(), 4 * MiB);
                ASSERT_EQ(listener.billed, original);
                ASSERT_EQ(task.availableReservation(), original - 4 * MiB);
                TestOperator enabled(&task);
                enabled.setUbBorrowEnabled(true);
                op::ActiveOperatorCallSection active(&enabled, "AddInput");
                task.registerSpillable(&donor);
                listener.fail = [&] {
                    // The donor frees 2 MiB under reclaim's billing shield. Spark
                    // acknowledges none, part or all of that amount separately.
                    const auto freed = task.reclaim(MiB);
                    EXPECT_EQ(freed, 2 * MiB);
                    EXPECT_EQ(listener.billed, original);
                    EXPECT_EQ(listener.repaid, 0);
                    listener.billed -= repaid;
                    task.restoreUnrepaidReservation(freed - repaid);
                    throw ReservationDenied("denied after reclaim");
                };
                void* borrowed = allocator.Alloc(8 * MiB);
                task.unregisterSpillable(&donor);
                listener.fail = nullptr;
                ASSERT_NE(borrowed, nullptr);
                EXPECT_EQ(donor.reclaimableBytes(), 0U);
                EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 8 * MiB);
                EXPECT_EQ(task.currentBytes(), 2 * MiB);
                EXPECT_EQ(task.reservedBytes(), original - repaid);
                EXPECT_EQ(listener.billed, original - repaid);
                allocator.Free(borrowed, 8 * MiB);
                EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 0U);
                EXPECT_EQ(task.currentBytes(), 2 * MiB);
                EXPECT_EQ(task.reservedBytes(), original - repaid);
                EXPECT_EQ(listener.billed, original - repaid);
                EXPECT_EQ(listener.repaid, 0);
                task.SubMemory(2 * MiB);
                task.releaseUnusedReservation();
                EXPECT_EQ(task.currentBytes(), 0);
                EXPECT_EQ(task.reservedBytes(), 0);
                EXPECT_EQ(listener.billed, 0);
                EXPECT_EQ(listener.repaid + repaid, original);
            }
        }
    });
}

TEST(UbBorrow, StringPayloadGrowsWithoutLosingPoolOrOldDataOnFailure)
{
    InChild([] {
        BorrowPool pool(Unit);
        LimitedListener listener;
        listener.limit = 4096;
        OmniTaskMemoryPool task(&listener);
        TestOperator enabled(&task);
        enabled.setUbBorrowEnabled(true);
        using Strings = vec::LargeStringContainer<std::string_view>;
        auto strings = std::make_unique<Strings>(3, 64, &task);
        strings->SetValue(0, "local");
        const std::string big(32768, 'x');
        EXPECT_THROW(strings->SetValue(1, big), ReservationDenied);
        EXPECT_EQ(strings->GetValue(0), "local");
        EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 0U);
        {
            op::ActiveOperatorCallSection active(&enabled, "GetOutput");
            strings->SetValue(1, big);
            ASSERT_EQ(strings->GetValue(0), "local");
            ASSERT_EQ(strings->GetValue(1), big);
            const auto borrowed = (65536U + sizeof(vec::LargeStringBuffer) + 63) & ~size_t(63);
            EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), borrowed);
            const auto local = task.currentBytes();
            EXPECT_GT(local, 0);
            EXPECT_LT(local, listener.limit);
            EXPECT_EQ(listener.billed, local);
            const std::string tooLarge(Unit, 'y');
            EXPECT_THROW(strings->SetValue(2, tooLarge), ReservationDenied);
            EXPECT_EQ(task.currentBytes(), local);
            EXPECT_EQ(listener.billed, local);
            EXPECT_EQ(strings->GetValue(1), big);
            EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), borrowed);
        }
        std::thread consumer([owner = std::move(strings)]() mutable { owner.reset(); });
        consumer.join();
        EXPECT_EQ(task.currentBytes(), 0);
        EXPECT_EQ(listener.billed, 0);
    });
}

TEST(UbBorrow, StringGrowthAtHardLimitUsesOneAdmissionAndNoLocalHeader)
{
    InChild([] {
        BorrowPool pool(Unit);
        LimitedListener listener;
        listener.limit = 4096;
        OmniTaskMemoryPool task(&listener);
        TestOperator enabled(&task);
        enabled.setUbBorrowEnabled(true);
        op::ActiveOperatorCallSection active(&enabled, "AddInput");
        using Strings = vec::LargeStringContainer<std::string_view>;
        auto strings = std::make_unique<Strings>(2, 64, &task);
        strings->SetValue(0, "kept");
        listener.limit = listener.billed;
        const std::string large(32768, 's');
        strings->SetValue(1, large);
        EXPECT_EQ(listener.denied, 1);
        EXPECT_EQ(strings->GetValue(0), "kept");
        EXPECT_EQ(strings->GetValue(1), large);
        EXPECT_EQ(listener.billed, listener.limit - 64 - static_cast<int64_t>(sizeof(vec::LargeStringBuffer)));
        EXPECT_EQ(task.currentBytes(), listener.billed);
        EXPECT_GT(GetOrdinaryRemoteLiveBytes(), large.size());
        listener.limit = listener.billed;
        const auto beforeTiny = GetOrdinaryRemoteLiveBytes();
        {
            // A zero-size VARCHAR allocates one addressable byte for an empty string.
            auto tiny = vec::LargeStringBuffer::Create(0, &task);
            EXPECT_EQ(tiny->Capacity(), 1U);
            tiny->Data()[0] = 'x';
            EXPECT_EQ(tiny->Data()[0], 'x');
            EXPECT_EQ(listener.denied, 2);
            EXPECT_EQ(listener.billed, listener.limit);
            EXPECT_GT(GetOrdinaryRemoteLiveBytes(), beforeTiny);
        }
        EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), beforeTiny);
        std::thread consumer([owner = std::move(strings)]() mutable { owner.reset(); });
        consumer.join();
        EXPECT_EQ(listener.billed, 0);
        EXPECT_EQ(task.currentBytes(), 0);
        EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 0U);
    });
}

TEST(UbBorrow, StringViewGrowthUsesOneBorrowAndReleasesAcrossThreads)
{
    static_assert(!std::is_copy_constructible_v<vec::LargeStringBuffer>);
    static_assert(!std::is_move_constructible_v<vec::LargeStringBuffer>);
    InChild([] {
        BorrowPool pool(Unit);
        LimitedListener listener;
        listener.limit = 4096;
        OmniTaskMemoryPool task(&listener);
        TestOperator enabled(&task);
        enabled.setUbBorrowEnabled(true);
        op::ActiveOperatorCallSection active(&enabled, "AddInput");
        auto column = std::make_unique<vec::Vector<vec::StringView>>(2, &task, 64);
        column->SetValue(0, vec::StringView("first-out-of-line-value"));
        listener.limit = listener.billed;
        std::string large(65536, 'v');
        column->SetValue(1, vec::StringView(large.data(), static_cast<int32_t>(large.size())));
        EXPECT_EQ(listener.denied, 1);
        EXPECT_EQ(static_cast<std::string_view>(column->GetValueRef(0)), "first-out-of-line-value");
        EXPECT_EQ(static_cast<std::string_view>(column->GetValueRef(1)), large);
        EXPECT_GT(GetOrdinaryRemoteLiveBytes(), large.size());
        EXPECT_EQ(task.currentBytes(), listener.billed);
        std::thread consumer([owner = std::move(column)]() mutable { owner.reset(); });
        consumer.join();
        EXPECT_EQ(listener.billed, 0);
        EXPECT_EQ(task.currentBytes(), 0);
        EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 0U);
    });
}

TEST(UbBorrow, SixGiBPhysicalCapIncludesWholeLeasesAndBroadcast)
{
    InChild([] {
        constexpr size_t limit = 6ULL << 30;
        BorrowPool pool(limit);
        EXPECT_EQ(TryBorrowOrdinaryRemote(0, false), nullptr);
        EXPECT_EQ(TryBorrowOrdinaryRemote(std::numeric_limits<size_t>::max(), false), nullptr);
        EXPECT_EQ(TryBorrowOrdinaryRemote(limit + 1, false), nullptr);
        EXPECT_EQ(pool.blocks->calls.load(), 0U);
        auto* full = static_cast<unsigned char*>(TryBorrowOrdinaryRemote(limit, false));
        ASSERT_NE(full, nullptr);
        full[0] = 17;
        full[limit - 1] = 23;
        EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), limit);
        EXPECT_EQ(GetOrdinaryLeaseBorrowed(), limit);
        EXPECT_TRUE(MayOrdinaryRemoteContainAddressForTest(full + limit - 1));
        EXPECT_EQ(TryBorrowOrdinaryRemote(64, false), nullptr);
        EXPECT_THROW(ConfigureOrdinaryRemoteAllocator(0), std::invalid_argument);
        EXPECT_EQ(GetOrdinaryRemoteLimit(), limit);
        EXPECT_THROW(ReserveUbBroadcastBytes(Unit), std::runtime_error);
        EXPECT_EQ(full[0], 17);
        EXPECT_EQ(full[limit - 1], 23);
        ASSERT_TRUE(FreeOrdinaryRemote(full));
        const auto held = ReserveUbBroadcastBytes(Unit);
        EXPECT_EQ(held, Unit);
        EXPECT_EQ(TryBorrowOrdinaryRemote(limit, false), nullptr);
        void* rest = TryBorrowOrdinaryRemote(limit - Unit, false);
        ASSERT_NE(rest, nullptr);
        EXPECT_EQ(GetRemoteSpillBorrowed(), limit - Unit);
        EXPECT_TRUE(FreeOrdinaryRemote(rest));
        ReleaseUbBroadcastBytes(held);
        ClearIdleRemoteSpill();
        EXPECT_EQ(GetRemoteSpillBorrowed(), 0U);
        EXPECT_EQ(GetOrdinaryRemotePeakLiveBytes(), limit);
        EXPECT_THROW(ConfigureOrdinaryRemoteAllocator(0), std::invalid_argument);
        EXPECT_EQ(GetOrdinaryRemoteLimit(), limit);
        ResetRemoteLeasePoolForTest();
        EXPECT_EQ(GetOrdinaryRemoteLimit(), 0U);
        EXPECT_EQ(TryBorrowOrdinaryRemote(1, false), nullptr);
    });
}

TEST(UbBorrow, ReleasedBroadcastRestoresOrdinaryAdmissionWithFrozenClock)
{
    InChild([] {
        RemoteLeaseTestHooks hooks;
        hooks.clockNowNsFn = [] {
            return int64_t{1000000000};
        };
        SetRemoteLeaseTestHooksForTest(std::move(hooks));
        BorrowPool pool(Unit);
        OperatorUbReservation slot;
        ASSERT_EQ(ReserveUbBroadcastBytes(Unit), Unit);
        ASSERT_FALSE(slot.reserve(Unit));
        ReleaseUbBroadcastBytes(Unit);
        ASSERT_TRUE(slot.reserve(Unit));
        auto* actual = slot.allocate(Unit, true);
        ASSERT_NE(actual, nullptr);
        EXPECT_TRUE(FreeOrdinaryRemote(actual));
    });
}

TEST(UbBorrow, FullPoolBacksOffAndReusesReturnedCapacityWithoutWaitingForClock)
{
    InChild([] {
        RemoteLeaseTestHooks hooks;
        hooks.clockNowNsFn = [] {
            return int64_t{1000000000};
        };
        SetRemoteLeaseTestHooksForTest(std::move(hooks));
        BorrowPool pool(Unit);
        void* full = TryBorrowOrdinaryRemote(Unit, false);
        ASSERT_NE(full, nullptr);
        ASSERT_EQ(TryBorrowOrdinaryRemote(64, false), nullptr);
        std::atomic<int> surprises{0};
        std::array<std::thread, 8> threads;
        for (auto& worker : threads) {
            worker = std::thread([&] {
                int local = 0;
                for (int i = 0; i < 20000; ++i) {
                    if (auto* ptr = TryBorrowOrdinaryRemote(64, false)) {
                        ++surprises;
                        FreeOrdinaryRemote(ptr);
                    }
                    if (FreeOrdinaryRemote(&local))
                        ++surprises;
                }
            });
        }
        for (auto& worker : threads)
            worker.join();
        EXPECT_EQ(surprises.load(), 0);
        EXPECT_EQ(pool.blocks->calls.load(), 1U);
        ASSERT_TRUE(FreeOrdinaryRemote(full));
        auto* p = static_cast<unsigned char*>(TryBorrowOrdinaryRemote(64, false));
        ASSERT_NE(p, nullptr);
        std::memset(p, 0x55, 64);
        ASSERT_TRUE(FreeOrdinaryRemote(p));
        auto* again = static_cast<unsigned char*>(TryBorrowOrdinaryRemote(64, true));
        ASSERT_EQ(again, p);
        EXPECT_TRUE(std::all_of(again, again + 64, [](unsigned char c) { return c == 0; }));
        ASSERT_TRUE(FreeOrdinaryRemote(again));
        EXPECT_EQ(pool.blocks->calls.load(), 1U);
    });
}

TEST(UbBorrow, FragmentedLeaseCanServeSmallFallbackAndCoalesceAfterFree)
{
    InChild([] {
        BorrowPool pool(8 * MiB, 8 * MiB);
        auto* a = TryBorrowOrdinaryRemote(2 * MiB, false);
        auto* b = TryBorrowOrdinaryRemote(2 * MiB, false);
        auto* c = TryBorrowOrdinaryRemote(2 * MiB, false);
        ASSERT_NE(a, nullptr);
        ASSERT_NE(b, nullptr);
        ASSERT_NE(c, nullptr);
        auto* tiny = TryBorrowOrdinaryRemote(64, true);
        ASSERT_NE(tiny, nullptr); // only 2 MiB left, less than an arena
        EXPECT_EQ(pool.blocks->calls.load(), 1U);
        EXPECT_TRUE(FreeOrdinaryRemote(b));
        EXPECT_TRUE(FreeOrdinaryRemote(c));
        auto* joined = TryBorrowOrdinaryRemote(4 * MiB, false);
        ASSERT_EQ(joined, b);
        EXPECT_TRUE(FreeOrdinaryRemote(joined));
        EXPECT_TRUE(FreeOrdinaryRemote(tiny));
        EXPECT_TRUE(FreeOrdinaryRemote(a));
        EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 0U);
    });
}

TEST(UbBorrow, ConcurrentCrossThreadFreesSurviveArenaRetirementAndSweeps)
{
    InChild([] {
        constexpr size_t workers = 8;
        constexpr size_t count = 512;
        BorrowPool pool(128 * MiB, 16 * MiB);
        std::array<std::array<uint8_t*, count>, workers> buffers{};
        std::array<std::thread, workers> threads;
        std::atomic<bool> stop{false};
        std::atomic<size_t> ready{0};
        std::atomic<size_t> errors{0};
        std::thread cleanup([&] {
            while (!stop.load()) {
                ReleaseIdleOrdinaryThreadArenas(0);
                std::this_thread::yield();
            }
        });
        for (size_t t = 0; t < workers; ++t) {
            threads[t] = std::thread([&, t] {
                for (size_t i = 0; i < count; ++i) {
                    auto* p = static_cast<uint8_t*>(TryBorrowOrdinaryRemote(8192, false));
                    buffers[t][i] = p;
                    if (!p) {
                        ++errors;
                        continue;
                    }
                    p[0] = static_cast<uint8_t>(t);
                    p[8191] = static_cast<uint8_t>(i);
                }
                ++ready;
                while (ready.load() != workers)
                    std::this_thread::yield();
                const auto from = (t + 1) % workers;
                for (size_t i = 0; i < count; ++i) {
                    auto* p = buffers[from][i];
                    if (!p || p[0] != from || p[8191] != static_cast<uint8_t>(i))
                        ++errors;
                    if (p && !FreeOrdinaryRemote(p))
                        ++errors;
                    if (auto* temp = TryBorrowOrdinaryRemote(128, true)) {
                        if (!FreeOrdinaryRemote(temp))
                            ++errors;
                    } else {
                        ++errors;
                    }
                }
            });
        }
        for (auto& thread : threads)
            thread.join();
        stop = true;
        cleanup.join();
        EXPECT_EQ(errors.load(), 0U);
        EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 0U);
        EXPECT_GE(GetOrdinaryRemotePeakLiveBytes(), workers * count * 8192);
        EXPECT_LE(pool.blocks->mapped.load(), 128 * MiB);
    });
}

TEST(UbBorrow, FreeAfterOwnerExitAndLateTlsDestructor)
{
    InChild([] {
        BorrowPool pool(2 * Unit);
        std::atomic<bool> lateFree{false};
        void* escaped = nullptr;
        std::thread owner([&] {
            struct EarlyHolder {
                void* ptr = nullptr;
                std::atomic<bool>* ok = nullptr;
                ~EarlyHolder()
                {
                    ok->store(FreeOrdinaryRemote(ptr));
                }
            };
            thread_local EarlyHolder holder;
            holder.ok = &lateFree;
            holder.ptr = TryBorrowOrdinaryRemote(64, true);
            escaped = TryBorrowOrdinaryRemote(128, false);
        });
        owner.join();
        EXPECT_TRUE(lateFree.load());
        ASSERT_NE(escaped, nullptr);
        ReleaseIdleOrdinaryThreadArenas(0);
        EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 128U);
        EXPECT_TRUE(FreeOrdinaryRemote(escaped));
        ClearIdleRemoteSpill();
        EXPECT_EQ(GetOrdinaryLeaseBorrowed(), 0U);
    });
}

TEST(UbBorrow, LiveAllocationDefersIdleExpiryAndReentrantClockCanSweep)
{
    InChild([] {
        auto now = std::make_shared<std::atomic<int64_t>>(1000000000);
        auto reenter = std::make_shared<std::atomic<bool>>(false);
        const auto caller = std::this_thread::get_id();
        RemoteLeaseTestHooks hooks;
        hooks.clockNowNsFn = [now, reenter, caller] {
            if (caller == std::this_thread::get_id() && reenter->exchange(false)) {
                ReleaseIdleOrdinaryThreadArenas(0);
            }
            return now->load();
        };
        SetRemoteLeaseTestHooksForTest(std::move(hooks));
        BorrowPool pool(Unit);
        auto* first = TryBorrowOrdinaryRemote(64, false);
        ASSERT_NE(first, nullptr);
        auto* second = TryBorrowOrdinaryRemote(1024, false);
        ASSERT_NE(second, nullptr);
        EXPECT_TRUE(FreeOrdinaryRemote(first));
        ReleaseIdleOrdinaryThreadArenas(0);
        EXPECT_TRUE(MayOrdinaryRemoteContainAddressForTest(first));
        EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 1024U);
        EXPECT_TRUE(FreeOrdinaryRemote(second));
        *now += 9000000;
        ReleaseIdleOrdinaryThreadArenas(10);
        EXPECT_TRUE(MayOrdinaryRemoteContainAddressForTest(first));
        *now += 2000000;
        ReleaseIdleOrdinaryThreadArenas(10);
        EXPECT_FALSE(MayOrdinaryRemoteContainAddressForTest(first));

        auto* next = TryBorrowOrdinaryRemote(64, true);
        ASSERT_NE(next, nullptr);
        *reenter = true;
        EXPECT_TRUE(FreeOrdinaryRemote(next));
        EXPECT_FALSE(reenter->load());
        EXPECT_FALSE(MayOrdinaryRemoteContainAddressForTest(next));
        // A stale TLS arena at the same base must not read the direct payload as a header.
        void* reuse = TryBorrowOrdinaryRemote(Unit, false);
        ASSERT_NE(reuse, nullptr);
        ASSERT_TRUE(FreeOrdinaryRemote(reuse));
    });
}

TEST(UbBorrow, FullDirectLeaseIsExclusiveUntilCrossThreadFree)
{
    InChild([] {
        BorrowPool pool(2 * Unit, 2 * Unit);
        auto* full = TryBorrowOrdinaryRemote(2 * Unit, false);
        ASSERT_NE(full, nullptr);
        EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 2 * Unit);
        EXPECT_EQ(GetOrdinaryLeaseBorrowed(), 2 * Unit);
        std::thread other([&] {
            EXPECT_EQ(TryBorrowOrdinaryRemote(64, false), nullptr);
            EXPECT_TRUE(FreeOrdinaryRemote(full));
        });
        other.join();
        EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 0U);
        ClearIdleRemoteSpill();
        EXPECT_EQ(GetOrdinaryLeaseBorrowed(), 0U);
        auto* small = TryBorrowOrdinaryRemote(64, true);
        ASSERT_NE(small, nullptr);
        EXPECT_TRUE(FreeOrdinaryRemote(small));
    });
}

TEST(UbBorrow, OomDuringLeaseLeavesNoPendingChargeAndAllowsRetry)
{
    InChild([] {
        BorrowPool pool(Unit);
        auto oom = [] {
            throw std::bad_alloc();
        };
        RemoteLeaseTestHooks hooks;
        hooks.onBeforeReserveCommitFn = oom;
        SetRemoteLeaseTestHooksForTest(std::move(hooks));
        EXPECT_THROW(TryBorrowOrdinaryRemote(Unit, false), std::bad_alloc);
        SetRemoteLeaseTestHooksForTest({});
        EXPECT_EQ(GetRemoteLeaseStats().reservedOrdinaryBytes, 0U);
        EXPECT_EQ(GetOrdinaryLeaseBorrowed(), 0U);
        EXPECT_EQ(pool.blocks->calls.load(), 0U);
        EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 0U);
        auto* small = TryBorrowOrdinaryRemote(64, false);
        ASSERT_NE(small, nullptr);
        EXPECT_TRUE(FreeOrdinaryRemote(small));
        ClearIdleRemoteSpill();
        EXPECT_EQ(GetOrdinaryLeaseBorrowed(), 0U);
        EXPECT_EQ(pool.blocks->mapped.load(), 0U);
        auto* recovered = TryBorrowOrdinaryRemote(Unit, false);
        ASSERT_NE(recovered, nullptr);
        EXPECT_TRUE(FreeOrdinaryRemote(recovered));
    });
}

TEST(UbBorrow, ClosingRejectsNewAllocationsButRetainsLiveOwners)
{
    InChild([] {
        BorrowPool pool(2 * Unit);
        auto* small = TryBorrowOrdinaryRemote(128, false);
        auto* direct = TryBorrowOrdinaryRemote(2 * MiB, false);
        ASSERT_NE(small, nullptr);
        ASSERT_NE(direct, nullptr);
        EXPECT_FALSE(ShutdownRemoteMemoryForExit());
        EXPECT_EQ(TryBorrowOrdinaryRemote(64, false), nullptr);
        EXPECT_EQ(TryBorrowOrdinaryRemote(2 * MiB, false), nullptr);
        EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 2 * MiB + 128);
        Allocator unbound(nullptr);
        std::thread consumer([&] {
            unbound.Free(small, 128);
            unbound.Free(direct, 2 * MiB);
        });
        consumer.join();
        EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 0U);
        EXPECT_TRUE(ShutdownRemoteMemoryForExit());
        EXPECT_EQ(pool.blocks->mapped.load(), 0U);
    });
}
} // namespace
} // namespace omniruntime::mem::test
