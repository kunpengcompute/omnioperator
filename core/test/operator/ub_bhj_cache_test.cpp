/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 */
#include <gtest/gtest.h>
#include <sys/mman.h>
#include <unistd.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "memory/pool_listener.h"
#include "memory/remote_memory/remote_spill_memory.h"
#include "memory/remote_memory/shared_memory.h"
#include "operator/join/hash_builder.h"
#include "vector/vector_helper.h"

namespace omniruntime::op {
namespace {
using Cache = BroadcastHashTableCache;
using Ticket = std::shared_ptr<Cache::BuildTicket>;
using namespace std::chrono_literals;

class EntryMemory final : public BroadcastEntryMemory {
public:
    explicit EntryMemory(mem::PoolListener* listener = nullptr)
        : pool_(std::make_unique<mem::OmniTaskMemoryPool>(listener))
    {
    }

    mem::OmniTaskMemoryPool* pool() const override
    {
        return pool_.get();
    }
    ~EntryMemory() override
    {
        // A last lease must drop the table and release Spark memory outside
        // the cache lock. Re-entering stats() would hang if that changed.
        EXPECT_EQ(pool_->currentBytes(), 0);
        Cache::getInstance().stats();
    }

private:
    std::unique_ptr<mem::OmniTaskMemoryPool> pool_;
};

std::unique_ptr<HashBuilderOperatorFactory> MakeFactory()
{
    type::DataTypes schema(std::vector<type::DataTypePtr>{type::LongType(), type::LongType()});
    int32_t keys[] = {0};
    return std::unique_ptr<HashBuilderOperatorFactory>(
        HashBuilderOperatorFactory::CreateHashBuilderOperatorFactory(OMNI_JOIN_TYPE_INNER, schema, keys, 1, 1));
}

Cache::Lease Publish(const Ticket& ticket)
{
    ticket->pool();
    auto factory = MakeFactory();
    auto lease = ticket->prepare();
    auto* variants = factory->ReleaseVariants();
    factory->MarkCachePinned();
    ticket->publish(lease, variants, factory.release());
    return lease;
}

void CheckBuildLifetime(Cache& cache, bool shared)
{
    const std::string id = shared ? "ub-lifetime#inner" : "ordinary-lifetime#inner";
    auto slot = std::make_shared<BroadcastCacheLeaseSlot>();
    std::weak_ptr<std::array<int64_t, 4>> alive;
    {
        mem::OmniTaskMemoryPool task(nullptr);
        auto ticket = cache.acquire(id, true, shared).builder;
        ASSERT_NE(ticket, nullptr);
        auto factory = MakeFactory();
        factory->SetSharedUbBuild(shared);
        factory->SetBroadcastHashTableId(id);
        factory->SetDynamicFilterPushdownEnabled(false);
        factory->SetCacheBuildTicket(ticket);
        factory->SetCacheLeaseSlot(slot);
        auto* op = static_cast<HashBuilderOperator*>(factory->CreateOperator(&task));
        const auto baseline = task.currentBytes();
        auto batch = std::make_unique<vec::VectorBatch>(4);
        auto* keys = new vec::Vector<int64_t>(4, &task);
        batch->Append(keys);
        {
            auto storage = std::make_shared<std::array<int64_t, 4>>();
            alive = storage;
            for (int i = 0; i < 4; ++i) {
                keys->SetValue(i, i);
                (*storage)[i] = 10 + i;
            }
            auto values = mem::AlignedBuffer<int64_t>::Borrow(storage->data(), 4, storage);
            // A shared payload with a task-local bitmap must not retain the task.
            vec::NullsBuffer nulls(4, nullptr, 0, task.getBoundAllocator());
            auto* payload = new vec::Vector<int64_t>(4, vec::OMNI_FLAT, &nulls, values, nullptr, type::OMNI_LONG);
            payload->SetSliced(true);
            batch->Append(payload);
            EXPECT_FALSE(payload->GetNullsBuffer()->IsBorrowed());
            EXPECT_THROW(payload->SetNull(0), std::logic_error);
        }
        ASSERT_EQ(op->AddInput(batch.release()), 0);
        if (shared) {
            EXPECT_EQ(task.currentBytes(), baseline);
            EXPECT_FALSE(alive.expired());
        }
        op->noMoreInput();
        vec::VectorBatch* unused = nullptr;
        ASSERT_EQ(op->GetOutput(&unused), 0);
        EXPECT_EQ(task.currentBytes(), baseline);
        EXPECT_EQ(!alive.expired(), shared);
        ASSERT_TRUE(slot->lease);
        factory.release(); // published table pins the factory
        Operator::DeleteOperator(op);
    }
    auto reader = cache.acquire(id, true, shared).reader;
    ASSERT_TRUE(reader);
    EXPECT_EQ(reader.get(), slot->lease.get());
    EXPECT_FALSE(cache.acquire(id, true, !shared).reader);
    cache.invalidatePrefix(id);
    slot.reset();
    EXPECT_TRUE(cache.acquire(id, true, shared).retired);
    EXPECT_EQ(!alive.expired(), shared);
    reader = {};
    EXPECT_TRUE(alive.expired());
}

void CheckAddInputDenial(Cache& cache)
{
    using LongVector = vec::Vector<int64_t>;
    constexpr int32_t rows = 32;
    constexpr int64_t bitmapBytes = vec::NullsBuffer::CalculateNbytes(rows);
    constexpr int64_t valueBytes = rows * sizeof(int64_t);
    constexpr size_t valueOffset = 64;
    static_assert(bitmapBytes <= valueOffset);

    struct CacheLimit final : mem::PoolListener {
        int64_t balance = 0;
        int64_t limit = INT64_MAX;
        int64_t rejected = 0;
        long ownersAtDenial = 0;
        std::weak_ptr<mem::AlignedBuffer<int64_t>> sharedValues;

        void allocationChanged(int64_t delta) override
        {
            if (delta > limit - balance) {
                rejected = delta;
                ownersAtDenial = sharedValues.use_count();
                throw mem::ReservationDenied("second BHJ column exceeds cache budget");
            }
            balance += delta;
        }
    } listener;
    cache.retireAll();
    auto memory = std::make_shared<EntryMemory>(&listener);
    cache.configureMemoryFactory([weak = std::weak_ptr<EntryMemory>(memory)] { return weak.lock(); });
    auto* cachePool = memory->pool();
    mem::OmniTaskMemoryPool task(nullptr);
    const std::string id = "ub-denied#inner";
    auto slot = std::make_shared<BroadcastCacheLeaseSlot>();
    auto factory = MakeFactory();
    factory->SetSharedUbBuild(true);
    factory->SetBroadcastHashTableId(id);
    factory->SetDynamicFilterPushdownEnabled(false);
    factory->SetCacheBuildTicket(cache.acquire(id, true, true).builder);
    factory->SetCacheLeaseSlot(slot);
    std::unique_ptr<Operator, decltype(&Operator::DeleteOperator)> builder(factory->CreateOperator(&task),
                                                                           Operator::DeleteOperator);
    const auto taskBaseline = task.currentBytes();
    const auto cacheBaseline = cachePool->currentBytes();
    ASSERT_EQ(listener.balance, cacheBaseline);

    // Exercise the real mapping reference count and unmap path without a UB
    // service. This process is a reader, never the owner of the named object.
    const std::string name = "ub-denied-mapping";
    int unmaps = 0;
    mem::SharedMemoryTestHooks hooks;
    hooks.unmapFn = [&unmaps](void* address, size_t bytes) {
        ++unmaps;
        return munmap(address, bytes);
    };
    mem::SetSharedMemoryTestHooksForTest(std::move(hooks));
    std::weak_ptr<mem::SharedMemoryMapping> mappingRef;
    std::weak_ptr<void> pinRef;
    auto batch = std::make_unique<vec::VectorBatch>(rows);
    {
        auto mapping = std::make_shared<mem::SharedMemoryMapping>();
        mapping->bytes = mem::SharedMemoryAllocationSize(valueOffset + valueBytes);
        void* address = mmap(nullptr, mapping->bytes, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        ASSERT_NE(address, MAP_FAILED);
        mapping->address = static_cast<uint8_t*>(address);
        mem::RegisterSharedMemoryForTest(name, mapping, false);
        EXPECT_TRUE(mem::HasSharedMemoryObjects());
        mappingRef = mapping;
        auto pin = mem::PinSharedMemoryView(mapping);
        pinRef = pin;
        auto bits = mem::AlignedBuffer<uint8_t>::Borrow(mapping->address, bitmapBytes, pin);
        vec::NullsBuffer nulls(rows, bits);
        auto values =
            mem::AlignedBuffer<int64_t>::Borrow(reinterpret_cast<int64_t*>(mapping->address + valueOffset), rows, pin);
        listener.sharedValues = values;
        auto* shared = new LongVector(rows, vec::OMNI_FLAT, &nulls, values, nullptr, type::OMNI_LONG);
        shared->SetSliced(true);
        batch->Append(shared);
    }
    auto* local = new LongVector(rows, &task);
    for (int i = 0; i < rows; ++i)
        local->SetValue(i, 100 + i);
    batch->Append(local);
    ASSERT_GT(task.currentBytes(), taskBaseline);
    ASSERT_EQ(listener.sharedValues.use_count(), 1);
    ASSERT_FALSE(mem::UnmapSharedMemory(name));
    ASSERT_EQ(unmaps, 0);

    // Admit the first view's metadata and the second column's local bitmap.
    // Reject only the subsequent values allocation, after both owners exist.
    listener.limit = cacheBaseline + sizeof(LongVector) + sizeof(vec::NullsBuffer) + bitmapBytes;
    builder->SetInputVecBatch(batch.get());
    EXPECT_THROW(builder->AddInput(batch.release()), mem::ReservationDenied);
    EXPECT_EQ(listener.rejected, valueBytes);
    EXPECT_EQ(listener.ownersAtDenial, 2);
    EXPECT_EQ(builder->GetInputVecBatch(), nullptr);
    EXPECT_FALSE(slot->lease);
    std::visit([](const auto& table) { EXPECT_EQ(table.GetTotalRowCount(0), 0u); }, *factory->GetHashTablesVariants());

    // Verify both references were released before closing the builder.
    EXPECT_EQ(task.currentBytes(), taskBaseline);
    EXPECT_EQ(cachePool->currentBytes(), cacheBaseline);
    EXPECT_EQ(listener.balance, cacheBaseline);
    EXPECT_TRUE(listener.sharedValues.expired());
    EXPECT_TRUE(pinRef.expired());
    EXPECT_TRUE(mem::UnmapSharedMemory(name));
    EXPECT_EQ(unmaps, 1);
    EXPECT_TRUE(mappingRef.expired());
    EXPECT_FALSE(mem::HasSharedMemoryObjects());
    mem::SetSharedMemoryTestHooksForTest({});

    builder.reset();
    factory.reset();
    EXPECT_EQ(cache.size(), 0u);
    EXPECT_EQ(task.currentBytes(), 0);
    EXPECT_EQ(task.reservedBytes(), 0);
    EXPECT_EQ(cachePool->currentBytes(), 0);
    EXPECT_EQ(cachePool->reservedBytes(), 0);
    EXPECT_EQ(listener.balance, 0);
}

void CheckCycle(Cache& cache, int workers)
{
    ASSERT_GT(workers, 0);
    if (workers <= 0) {
        return;
    }
    const std::string prefix = "ub-cycle-" + std::to_string(workers);
    const auto before = cache.stats();
    std::atomic<int> claimed{0};
    std::atomic<int> privateBuilds{0};
    std::vector<std::future<void>> tasks;
    for (int i = 0; i < workers; ++i) {
        tasks.emplace_back(std::async(std::launch::async, [&, i] {
            auto ticket = cache.acquire(prefix + "#" + std::to_string(i), true, true).builder;
            ASSERT_NE(ticket, nullptr);
            ++claimed;
            while (claimed.load() != workers)
                std::this_thread::yield();
            const int divisor = workers > 0 ? workers : 1;
            auto next = cache.acquire(prefix + "#" + std::to_string((i + 1) % divisor), true, true);
            EXPECT_FALSE(next.retired);
            EXPECT_EQ(next.builder, nullptr);
            if (!next.reader)
                ++privateBuilds;
            Publish(ticket);
        }));
    }
    for (auto& task : tasks)
        task.get();
    EXPECT_EQ(privateBuilds.load(), 1);
    EXPECT_EQ(cache.stats().builds - before.builds, static_cast<uint64_t>(workers));
    EXPECT_EQ(cache.stats().hits - before.hits, static_cast<uint64_t>(workers - 1));
    cache.invalidatePrefix(prefix);
}

void CheckAbandonmentAndRetirement(Cache& cache)
{
    const std::string id = "ub-retry#inner";
    auto before = cache.stats();
    auto builder = cache.acquire(id, true, true).builder;
    ASSERT_NE(builder, nullptr);
    std::vector<std::future<Cache::Lease>> waiters;
    for (int i = 0; i < 8; ++i) {
        waiters.emplace_back(std::async(std::launch::async, [&cache, &id] {
            auto result = cache.acquire(id, true, true);
            return result.builder ? Publish(result.builder) : result.reader;
        }));
    }
    EXPECT_EQ(waiters.front().wait_for(20ms), std::future_status::timeout);
    builder.reset();
    auto first = waiters.front().get();
    ASSERT_TRUE(first);
    for (size_t i = 1; i < waiters.size(); ++i) {
        EXPECT_EQ(waiters[i].get().get(), first.get());
    }
    EXPECT_EQ(cache.stats().builds - before.builds, 2u);
    EXPECT_EQ(cache.stats().hits - before.hits, 7u);
    auto pending = cache.acquire("ub-retry#second", true, true).builder;
    ASSERT_NE(pending, nullptr);
    // Waiting on this builder while owning an unrelated table is acyclic.
    auto blocked = std::async(std::launch::async, [&cache] {
        auto separate = cache.acquire("ub-other#inner", true, true).builder;
        auto result = cache.acquire("ub-retry#second", true, true);
        return separate && result.retired && !result.reader && !result.builder;
    });
    EXPECT_EQ(blocked.wait_for(20ms), std::future_status::timeout);
    cache.invalidatePrefix("ub-retry");
    EXPECT_TRUE(blocked.get());
    EXPECT_TRUE(cache.acquire(id, true, true).retired);
    EXPECT_NE(first.get(), nullptr);
    EXPECT_EQ(cache.size(), 0u);
}

void CheckTimeout(Cache& cache)
{
    const std::string id = "ub-timeout#inner";
    auto builder = cache.acquire(id, true, true).builder;
    ASSERT_NE(builder, nullptr);
    ASSERT_EQ(setenv("OMNI_SHARED_BHJ_WAIT_TIMEOUT_SEC", "1", 1), 0);
    auto waiter = std::async(std::launch::async, [&cache, &id] { return cache.acquire(id, true, true); });
    EXPECT_THROW((void)waiter.get(), std::runtime_error);
    unsetenv("OMNI_SHARED_BHJ_WAIT_TIMEOUT_SEC");
    auto lease = Publish(builder);
    EXPECT_EQ(cache.acquire(id, true, true).reader.get(), lease.get());
    cache.invalidatePrefix(id);
}

void CheckFactoryFailure(Cache& cache)
{
    cache.retireAll();
    cache.configureMemoryFactory([&cache, attempts = std::make_shared<std::atomic<int>>(0)] {
        cache.stats();
        if (attempts->fetch_add(1) == 0) {
            throw mem::ReservationDenied("entry memory denied");
        }
        return std::make_shared<EntryMemory>();
    });
    const std::string id = "ub-factory-failure#inner";
    auto ticket = cache.acquire(id, true, true).builder;
    ASSERT_NE(ticket, nullptr);
    auto waiter = std::async(std::launch::async, [&] { return cache.acquire(id, true, true); });
    EXPECT_EQ(waiter.wait_for(20ms), std::future_status::timeout);
    EXPECT_THROW(ticket->pool(), mem::ReservationDenied);
    // Keep the failed ticket alive to check that failure itself wakes waiters.
    auto replacement = waiter.get();
    ASSERT_NE(replacement.builder, nullptr);
    EXPECT_THROW(ticket->prepare(), std::logic_error);
    auto lease = Publish(replacement.builder);
    EXPECT_EQ(lease.get(), cache.acquire(id, true, true).reader.get());
    cache.invalidatePrefix(id);
    EXPECT_EQ(cache.size(), 0u);
}

// Isolate the process-wide cache from existing V2 suites and bound deadlocks,
// including failures during async future teardown or pool destruction.
void RunIsolated(void (*test)(Cache&))
{
    alarm(20);
    unsetenv("OMNI_SHARED_BHJ_WAIT_TIMEOUT_SEC");
    auto& cache = Cache::getInstance();
    cache.retireAll();
    cache.configureMemoryFactory([] { return std::make_shared<EntryMemory>(); });
    test(cache);
    cache.retireAll();
    _exit(::testing::Test::HasFailure() ? 1 : 0);
}

TEST(UbBhjCacheTest, SharedBuildKeepsPayloadUntilLastLeaseAndOrdinaryBuildCopies)
{
    ASSERT_EXIT(RunIsolated([](Cache& cache) {
                    CheckBuildLifetime(cache, true);
                    CheckBuildLifetime(cache, false);
                }),
                ::testing::ExitedWithCode(0), "");
}

TEST(UbBhjCacheTest, ReentryAndTwoAndThreeThreadCyclesBreakOnlyOneEdge)
{
    ASSERT_EXIT(RunIsolated([](Cache& cache) {
                    for (int workers = 1; workers <= 3; ++workers)
                        CheckCycle(cache, workers);
                }),
                ::testing::ExitedWithCode(0), "");
}

TEST(UbBhjCacheTest, AddInputDenialAfterSharedColumnReleasesMappingAndAccounting)
{
    ASSERT_EXIT(RunIsolated(CheckAddInputDenial), ::testing::ExitedWithCode(0), "");
}

TEST(UbBhjCacheTest, CancelledBuilderElectsOneReplacementAndRetirementWakesWaiters)
{
    ASSERT_EXIT(RunIsolated(CheckAbandonmentAndRetirement), ::testing::ExitedWithCode(0), "");
}

TEST(UbBhjCacheTest, TimeoutDoesNotStartAnotherBuildOrCancelOwner)
{
    ASSERT_EXIT(RunIsolated(CheckTimeout), ::testing::ExitedWithCode(0), "");
}

TEST(UbBhjCacheTest, EntryCreationFailureWakesWaiterBeforePlannerDropsTicket)
{
    ASSERT_EXIT(RunIsolated(CheckFactoryFailure), ::testing::ExitedWithCode(0), "");
}
} // namespace
} // namespace omniruntime::op
