/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 */
#include <gtest/gtest.h>

#include <sys/mman.h>
#include <unistd.h>
#include <atomic>
#include <csignal>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#include "memory/remote_memory/ordinary_remote_allocator.h"
#include "memory/remote_memory/remote_spill_memory.h"
#include "memory/remote_memory/shared_memory.h"
#include "memory/remote_memory/ub_block_provider.h"
#include "memory/remote_memory/ub_dynamic_shmem_provider.h"

namespace omniruntime::mem::test {
namespace {
constexpr uint64_t Block = 128ULL << 20;
constexpr uint64_t SixGiB = 6ULL << 30;

// Exercise the real executor budget in both build modes without loading the SDK.
class RegistryBlocks final : public UbBlockProvider {
public:
    const char* Name() const noexcept override
    {
        return "ub-registry-test";
    }
    uint64_t UnitBytes() const noexcept override
    {
        return Block;
    }
    UbBlockAcquireResult AcquireBlock(size_t bytes, bool, bool dedicated) override
    {
        UbBlockAcquireResult result;
        auto* base = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (base == MAP_FAILED) {
            result.status = -1;
            return result;
        }
        result.handle.ptr = base;
        result.handle.bytes = bytes;
        result.handle.dedicated = dedicated;
        result.handle.locality = UbBlockLocality::LocalOsMmap;
        return result;
    }
    int ReleaseBlock(UbBlockHandle&& block) override
    {
        return ::munmap(block.ptr, block.bytes);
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
    UbBlockProviderStats GetStats() const override
    {
        return {};
    }
    void SetHugePageEnabled(bool) override {}
};

uint64_t Held()
{
    return GetRemoteLeaseStats().broadcastHeldBytes;
}

class UbSharedRegistryTest : public ::testing::Test {
protected:
    // Mappings are only used as identities. The tests never touch their payload.
    uint8_t address = 0;
    SharedMemoryTestHooks hooks;
    int allocations = 0;
    int maps = 0;
    int unmaps = 0;
    std::atomic<int> deletes{0};

    void SetUp() override
    {
        ResetSharedMemoryForTest();
        ResetRemoteLeasePoolForTest();
        SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
        SetUbBlockProviderForTest(std::make_shared<RegistryBlocks>());
        RemoteLeaseTestHooks sdk;
        sdk.initFn = [] {
            return 0;
        };
        sdk.finalizeFn = [] {
            return 0;
        };
        SetRemoteLeaseTestHooksForTest(std::move(sdk));
        hooks.allocateFn = [this](const char*, size_t, bool) {
            ++allocations;
            return 0;
        };
        hooks.mapFn = [this](const char*, size_t, int, void** out) {
            ++maps;
            *out = &address;
            return 0;
        };
        hooks.setOwnershipFn = [](const char*, void*, size_t, int) {
            return 0;
        };
        hooks.unmapFn = [this](void*, size_t) {
            ++unmaps;
            return 0;
        };
        hooks.deallocateFn = [this](const char*) {
            ++deletes;
            return 0;
        };
        SetSharedMemoryTestHooksForTest(hooks);
    }

    void TearDown() override
    {
        ResetSharedMemoryForTest();
        ClearIdleRemoteSpill();
        EXPECT_FALSE(HasSharedMemoryObjects());
        EXPECT_EQ(Held(), 0U);
        ResetRemoteLeasePoolForTest();
    }
};

TEST_F(UbSharedRegistryTest, NoPublicationBeforeExplicitPoolAdmission)
{
    EXPECT_THROW(AllocateSharedMemory(1), std::logic_error);
    EXPECT_THROW(AllocateNonCacheSharedMemory(1), std::logic_error);
    EXPECT_FALSE(HasSharedMemoryObjects());
    EXPECT_FALSE(NeedsRemoteMemoryShutdownOnExit());
    EXPECT_EQ(allocations, 0);
    EXPECT_EQ(maps, 0);
    EXPECT_EQ(Held(), 0U);
    ConfigureTaskUbPool(Block);
    const auto name = AllocateSharedMemory(1);
    EXPECT_TRUE(HasSharedMemoryObjects());
    EXPECT_EQ(GetSharedMemorySize(name), Block);
    EXPECT_EQ(Held(), Block);
    EXPECT_TRUE(ReleaseSharedMemory(name));
    EXPECT_FALSE(HasSharedMemoryObjects());
    EXPECT_EQ(Held(), 0U);
}

TEST_F(UbSharedRegistryTest, CreatorSharesPhysicalCapWithOrdinaryButReaderDoesNotPay)
{
    ConfigureTaskUbPool(3 * Block);
    auto ordinary1 = AcquireOrdinaryLease(1);
    auto ordinary2 = AcquireOrdinaryLease(1);
    ASSERT_NE(ordinary1, nullptr);
    ASSERT_NE(ordinary2, nullptr);
    EXPECT_THROW(AllocateSharedMemory(Block + 1), SharedMemoryUnavailable);
    EXPECT_EQ(allocations, 0);
    EXPECT_FALSE(HasSharedMemoryObjects());

    const auto name = AllocateSharedMemory(1);
    EXPECT_EQ(Held(), Block);
    EXPECT_EQ(AcquireOrdinaryLease(1), nullptr);
    EXPECT_THROW(AllocateSharedMemory(1), std::runtime_error);
    EXPECT_EQ(allocations, 1);
    auto reader = MapPublishedSharedMemory("import", Block);
    auto pin = PinSharedMemoryForRead("import", reader);
    reader.reset();
    EXPECT_FALSE(UnmapSharedMemory("import"));
    EXPECT_FALSE(ReleaseSharedMemory("import"));
    pin.reset();
    EXPECT_TRUE(UnmapAllSharedMemory());
    EXPECT_EQ(Held(), Block);
    EXPECT_TRUE(HasSharedMemoryObjects());
    EXPECT_TRUE(ReleaseSharedMemory(name));
    EXPECT_FALSE(ReleaseSharedMemory(name));
    EXPECT_EQ(deletes.load(), 1);
    EXPECT_EQ(Held(), 0U);
    EXPECT_FALSE(HasSharedMemoryObjects());
    EXPECT_NE(AcquireOrdinaryLease(1), nullptr);
}

TEST_F(UbSharedRegistryTest, SixGiBRoundsBeforeAdmissionAndFailedAllocationRollsBack)
{
    ConfigureTaskUbPool(SixGiB);
    EXPECT_THROW(AllocateSharedMemory(SixGiB + 1), std::runtime_error);
    EXPECT_EQ(allocations, 0);
    hooks.allocateFn = [this](const char*, size_t bytes, bool) {
        EXPECT_EQ(bytes, SixGiB);
        if (++allocations == 1)
            return -1;
        if (allocations == 2)
            throw std::bad_alloc();
        return 0;
    };
    SetSharedMemoryTestHooksForTest(hooks);
    EXPECT_THROW(AllocateSharedMemory(SixGiB - 1), std::runtime_error);
    EXPECT_FALSE(HasSharedMemoryObjects());
    EXPECT_EQ(Held(), 0U);
    EXPECT_THROW(AllocateSharedMemory(SixGiB), std::bad_alloc);
    EXPECT_EQ(Held(), 0U);
    EXPECT_EQ(deletes.load(), 0);
    const auto name = AllocateSharedMemory(SixGiB);
    EXPECT_EQ(Held(), SixGiB);
    EXPECT_TRUE(ReleaseSharedMemory(name));
    EXPECT_EQ(Held(), 0U);
}

TEST_F(UbSharedRegistryTest, SessionFailureReturnsReservationBeforePhysicalAllocation)
{
    ConfigureTaskUbPool(Block);
    RemoteLeaseTestHooks sdk;
    sdk.initFn = [] {
        return -1;
    };
    SetRemoteLeaseTestHooksForTest(std::move(sdk));
    EXPECT_THROW(AllocateSharedMemory(1), std::runtime_error);
    EXPECT_EQ(allocations, 0);
    EXPECT_EQ(Held(), 0U);
    EXPECT_FALSE(HasSharedMemoryObjects());
}

TEST_F(UbSharedRegistryTest, PmdAllocationFailureRetriesWithinOneBlock)
{
    ConfigureTaskUbPool(Block);
    hooks.tryPmd = true;
    hooks.allocateFn = [this](const char*, size_t bytes, bool pmd) {
        EXPECT_EQ(bytes, Block);
        EXPECT_EQ(pmd, ++allocations == 1);
        return pmd ? -1 : 0;
    };
    SetSharedMemoryTestHooksForTest(hooks);
    const auto name = AllocateSharedMemory(1);
    EXPECT_EQ(allocations, 2);
    EXPECT_EQ(maps, 1);
    EXPECT_EQ(deletes.load(), 0);
    EXPECT_EQ(Held(), Block);
    EXPECT_TRUE(ReleaseSharedMemory(name));
    EXPECT_EQ(Held(), 0U);
}

TEST_F(UbSharedRegistryTest, PmdMapFailureMustDeleteBeforeRetryAndReuseOneCharge)
{
    ConfigureTaskUbPool(Block);
    hooks.tryPmd = true;
    hooks.allocateFn = [this](const char*, size_t, bool pmd) {
        EXPECT_EQ(deletes.load(), allocations);
        EXPECT_EQ(pmd, ++allocations == 1);
        return 0;
    };
    hooks.mapFn = [this](const char*, size_t, int, void** out) {
        if (++maps == 1)
            return -1;
        *out = &address;
        return 0;
    };
    SetSharedMemoryTestHooksForTest(hooks);
    const auto name = AllocateSharedMemory(1);
    EXPECT_EQ(allocations, 2);
    EXPECT_EQ(deletes.load(), 1);
    EXPECT_EQ(Held(), Block);
    EXPECT_TRUE(ReleaseSharedMemory(name));
    EXPECT_EQ(deletes.load(), 2);
    EXPECT_EQ(Held(), 0U);
}

// The worker may retry an unpublished object at any time. Keep the failure
// active until the assertions are done, then drain outstanding retries.
TEST_F(UbSharedRegistryTest, FailedPmdRollbackBlocksRetryAndRetainsUnpublishedDebt)
{
    ConfigureTaskUbPool(Block);
    hooks.tryPmd = true;
    hooks.mapFn = [](const char*, size_t, int, void**) {
        return -1;
    };
    hooks.deallocateFn = [](const char*) {
        return -1;
    };
    SetSharedMemoryTestHooksForTest(hooks);
    EXPECT_THROW(AllocateSharedMemory(1), SharedMemoryCleanupError);
    EXPECT_TRUE(HasSharedMemoryObjects());
    EXPECT_EQ(PendingSharedMemoryCleanupBytes(), Block);
    EXPECT_EQ(Held(), Block);
    EXPECT_FALSE(RetryPendingSharedMemoryCleanup());
    EXPECT_THROW(AllocateSharedMemory(1), std::runtime_error);
    EXPECT_EQ(allocations, 1);
    hooks.deallocateFn = [this](const char*) {
        ++deletes;
        return 0;
    };
    SetSharedMemoryTestHooksForTest(hooks);
    EXPECT_TRUE(RetryPendingSharedMemoryCleanup());
    ClearIdleRemoteSpill();
    EXPECT_EQ(deletes.load(), 1);
    EXPECT_EQ(PendingSharedMemoryCleanupBytes(), 0U);
    EXPECT_EQ(Held(), 0U);
    EXPECT_FALSE(HasSharedMemoryObjects());
}

TEST_F(UbSharedRegistryTest, ThrowingMapDoesNotLeavePhantomRecords)
{
    ConfigureTaskUbPool(Block);
    hooks.tryPmd = true; // an exception is not a PMD rejection
    hooks.mapFn = [](const char*, size_t, int, void**) -> int {
        throw std::bad_alloc();
    };
    SetSharedMemoryTestHooksForTest(hooks);
    EXPECT_THROW(MapPublishedSharedMemory("consumer", Block), std::bad_alloc);
    EXPECT_FALSE(HasSharedMemoryObjects());
    EXPECT_EQ(deletes.load(), 0);
    EXPECT_THROW(AllocateSharedMemory(1), std::bad_alloc);
    EXPECT_FALSE(HasSharedMemoryObjects());
    EXPECT_EQ(allocations, 1);
    EXPECT_EQ(deletes.load(), 1);
    EXPECT_EQ(Held(), 0U);
}

TEST_F(UbSharedRegistryTest, ThrowingUnpublishedCleanupSurvivesUntilConfirmedDeletion)
{
    ConfigureTaskUbPool(Block);
    hooks.tryPmd = true;
    hooks.mapFn = [](const char*, size_t, int, void** out) {
        *out = MAP_FAILED;
        return -1;
    };
    hooks.deallocateFn = [](const char*) -> int {
        throw std::runtime_error("delete");
    };
    SetSharedMemoryTestHooksForTest(hooks);
    EXPECT_THROW(AllocateSharedMemory(1), SharedMemoryCleanupError);
    EXPECT_EQ(allocations, 1);
    EXPECT_EQ(unmaps, 0);
    EXPECT_TRUE(HasSharedMemoryObjects());
    EXPECT_EQ(PendingSharedMemoryCleanupBytes(), Block);
    EXPECT_EQ(Held(), Block);
    hooks.deallocateFn = [this](const char*) {
        ++deletes;
        return 0;
    };
    SetSharedMemoryTestHooksForTest(hooks);
    EXPECT_TRUE(RetryPendingSharedMemoryCleanup());
    ClearIdleRemoteSpill();
    EXPECT_EQ(deletes.load(), 1);
    EXPECT_EQ(Held(), 0U);
    EXPECT_FALSE(HasSharedMemoryObjects());
}

TEST_F(UbSharedRegistryTest, UnmapAndDeleteFailuresRetainChargeAndRetryOnlyRemainingSteps)
{
    ConfigureTaskUbPool(Block);
    hooks.unmapFn = [this](void*, size_t) {
        if (++unmaps == 1)
            throw std::runtime_error("unmap");
        return unmaps == 2 ? -1 : 0;
    };
    hooks.deallocateFn = [this](const char*) {
        const int attempt = ++deletes;
        if (attempt == 1)
            throw std::runtime_error("delete");
        return attempt == 2 ? -1 : 0;
    };
    SetSharedMemoryTestHooksForTest(hooks);
    const auto name = AllocateSharedMemory(1);
    EXPECT_THROW(ReleaseSharedMemory(name), std::runtime_error);
    EXPECT_THROW(MapSharedMemory(name), std::runtime_error);
    EXPECT_FALSE(ReleaseSharedMemory(name));
    EXPECT_EQ(deletes.load(), 0);
    EXPECT_TRUE(HasSharedMemoryObjects());
    EXPECT_EQ(Held(), Block);
    EXPECT_THROW(ReleaseSharedMemory(name), std::runtime_error);
    EXPECT_FALSE(ReleaseSharedMemory(name));
    EXPECT_THROW(MapSharedMemory(name), std::runtime_error);
    EXPECT_TRUE(RetryPendingSharedMemoryCleanup()); // published objects require explicit release
    EXPECT_EQ(deletes.load(), 2);
    EXPECT_EQ(Held(), Block);
    EXPECT_THROW(AllocateSharedMemory(1), std::runtime_error);
    EXPECT_TRUE(ReleaseSharedMemory(name));
    EXPECT_EQ(unmaps, 3);
    EXPECT_EQ(deletes.load(), 3);
    EXPECT_EQ(Held(), 0U);
    EXPECT_FALSE(HasSharedMemoryObjects());
}

TEST_F(UbSharedRegistryTest, NonCacheSealAndReadPinKeepOneCreatorCharge)
{
    ConfigureTaskUbPool(Block);
    hooks.mapFn = [this](const char*, size_t, int protection, void** out) {
        EXPECT_EQ(protection, ++maps == 1 ? (PROT_READ | PROT_WRITE) : PROT_READ);
        *out = &address;
        return 0;
    };
    SetSharedMemoryTestHooksForTest(hooks);
    const auto name = AllocateNonCacheSharedMemory(1);
    SealNonCacheSharedMemory(name);
    EXPECT_EQ(maps, 2);
    EXPECT_EQ(unmaps, 1);
    auto mapping = MapPublishedSharedMemory(name, Block);
    auto pin = PinSharedMemoryForRead(name, mapping);
    mapping.reset();
    EXPECT_FALSE(ReleaseSharedMemory(name));
    EXPECT_EQ(Held(), Block);
    pin.reset();
    EXPECT_TRUE(ReleaseSharedMemory(name));
    EXPECT_EQ(unmaps, 2);
    EXPECT_EQ(Held(), 0U);
}

// The SDK callback is intentionally still running when a different thread
// takes the pool mutex and queries the registry. Neither direction can wait.
void CheckPoolDuringSdkCall()
{
    std::thread observer([] {
        std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
        EXPECT_TRUE(HasSharedMemoryObjects());
        EXPECT_EQ(Held(), Block);
    });
    observer.join();
}

void CheckRegistryConcurrency(SharedMemoryTestHooks hooks)
{
    ConfigureTaskUbPool(Block);
    hooks.allocateFn = [](const char*, size_t, bool) {
        CheckPoolDuringSdkCall();
        return 0;
    };
    hooks.mapFn = [](const char*, size_t, int, void** out) {
        CheckPoolDuringSdkCall();
        static uint8_t identity;
        *out = &identity;
        return 0;
    };
    hooks.setOwnershipFn = [](const char*, void*, size_t, int) {
        CheckPoolDuringSdkCall();
        return 0;
    };
    hooks.unmapFn = [](void*, size_t) {
        CheckPoolDuringSdkCall();
        return 0;
    };
    hooks.deallocateFn = [](const char*) {
        CheckPoolDuringSdkCall();
        return 0;
    };
    SetSharedMemoryTestHooksForTest(std::move(hooks));
    const auto name = AllocateSharedMemory(1);
    EXPECT_TRUE(SetSharedMemoryAccess(name, PROT_READ));
    std::atomic<int> released{0};
    auto release = [&] {
        if (ReleaseSharedMemory(name))
            ++released;
    };
    std::thread first(release);
    std::thread second(release);
    first.join();
    second.join();
    EXPECT_EQ(released.load(), 1);
    EXPECT_EQ(Held(), 0U);
    EXPECT_FALSE(HasSharedMemoryObjects());
}

TEST_F(UbSharedRegistryTest, DeleteRetryTreatsNotFoundAsIdempotentButKeepsInUsePending)
{
    ConfigureTaskUbPool(Block);

    // 1. Unpublished cleanupPending path: fail -> 6024 (stays pending) -> 6020 (refunds once + finalizes).
    int step = 0;
    hooks.mapFn = [](const char*, size_t, int, void**) {
        return -1;
    };
    hooks.deallocateFn = [this, &step](const char*) {
        ++deletes;
        ++step;
        if (step == 1)
            return -1;
        if (step == 2)
            return kUbShmemErrInUsing;
        return kUbShmemErrNotFound;
    };
    SetSharedMemoryTestHooksForTest(hooks);
    EXPECT_THROW(AllocateSharedMemory(1), SharedMemoryCleanupError);
    EXPECT_EQ(PendingSharedMemoryCleanupBytes(), Block);
    EXPECT_EQ(Held(), Block);
    EXPECT_FALSE(RetryPendingSharedMemoryCleanup());
    EXPECT_EQ(PendingSharedMemoryCleanupBytes(), Block);
    EXPECT_EQ(Held(), Block);
    EXPECT_TRUE(RetryPendingSharedMemoryCleanup());
    EXPECT_EQ(PendingSharedMemoryCleanupBytes(), 0U);
    EXPECT_EQ(Held(), 0U);
    EXPECT_FALSE(HasSharedMemoryObjects());
    EXPECT_TRUE(FinalizeRemoteMemory());

    // 2. Published explicit delete path: fail -> 6024 (retained) -> 6020 (refunded once, repeat no-op).
    step = 0;
    hooks.mapFn = [this](const char*, size_t, int, void** out) {
        ++maps;
        *out = &address;
        return 0;
    };
    SetSharedMemoryTestHooksForTest(hooks);
    const auto name = AllocateSharedMemory(1);
    EXPECT_EQ(Held(), Block);
    EXPECT_FALSE(ReleaseSharedMemory(name));
    EXPECT_EQ(Held(), Block);
    EXPECT_FALSE(ReleaseSharedMemory(name));
    EXPECT_EQ(Held(), Block);
    EXPECT_TRUE(ReleaseSharedMemory(name));
    EXPECT_EQ(Held(), 0U);
    EXPECT_FALSE(ReleaseSharedMemory(name));
    EXPECT_EQ(Held(), 0U);
    EXPECT_FALSE(HasSharedMemoryObjects());
    EXPECT_TRUE(FinalizeRemoteMemory());
}

TEST_F(UbSharedRegistryTest, SdkCallsLeavePoolUnlockedAndConcurrentDeleteRefundsOnce)
{
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
    ASSERT_EXIT(
        {
            std::signal(SIGALRM, SIG_DFL);
            ::alarm(20);
            CheckRegistryConcurrency(hooks);
            ::_exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}
} // namespace
} // namespace omniruntime::mem::test
