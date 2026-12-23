/*
 * Executor cache ownership and lifetime tests.
 */
#include <atomic>
#include <chrono>
#include <future>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "gtest/gtest.h"
#include "compute/task.h"
#include "expression/expressions.h"
#include "memory/omni_task_memory_pool.h"
#include "memory/pool_listener.h"
#include "memory/reservation_denied.h"
#include "operator/join/broadcast_hash_table_cache.h"
#include "operator/join/hash_builder.h"
#include "plannode/RowVectorStream.h"
#include "plannode/planFragment.h"
#include "plannode/planNode.h"
#include "util/config/QueryConfig.h"
#include "util/test_util.h"
#include "vector/vector.h"
#include "vector/vector_batch.h"
#include "vector/vector_helper.h"

using omniruntime::op::BroadcastHashTableCache;
using omniruntime::op::BroadcastCacheLeaseSlot;
using omniruntime::op::BroadcastEntryMemory;
using omniruntime::op::HashBuilderOperatorFactory;
using omniruntime::op::HashTableVariants;
using omniruntime::type::DataTypePtr;
using omniruntime::type::DataTypes;
using omniruntime::vec::Vector;
using omniruntime::vec::VectorBatch;
using omniruntime::vec::VectorHelper;

namespace BHJCacheTest {

// Entry memory created while gDenyNewEntryMemory is set gets a listener that
// refuses growth whenever gDenyEntryGrowth is set, the way Spark refuses
// storage memory that execution is using.
static std::atomic<bool> gDenyNewEntryMemory{false};
static std::atomic<bool> gDenyEntryGrowth{true};

class DenyingListener final : public omniruntime::mem::PoolListener {
public:
    void allocationChanged(int64_t diff) override
    {
        if (diff > 0 && gDenyEntryGrowth.load()) {
            throw omniruntime::mem::ReservationDenied("test storage denied");
        }
    }
};

class TestEntryMemory final : public BroadcastEntryMemory {
public:
    TestEntryMemory()
        : listener_(gDenyNewEntryMemory.load() ? std::make_unique<DenyingListener>() : nullptr),
          pool_(std::make_unique<omniruntime::mem::OmniTaskMemoryPool>(listener_.get())) {}
    omniruntime::mem::OmniTaskMemoryPool* pool() const override { return pool_.get(); }

private:
    std::unique_ptr<DenyingListener> listener_;
    std::unique_ptr<omniruntime::mem::OmniTaskMemoryPool> pool_;
};

static std::string makeId(const char* label)
{
    static std::once_flag configured;
    std::call_once(configured, [] {
        BroadcastHashTableCache::getInstance().configureMemoryFactory(
            [] { return std::make_shared<TestEntryMemory>(); });
    });
    static std::atomic<int> counter{0};
    return std::string("test-") + label + "-" + std::to_string(counter.fetch_add(1));
}

static BroadcastHashTableCache::Lease publishTestVariants(
    const std::shared_ptr<BroadcastHashTableCache::BuildTicket>& ticket,
    bool initializePool = true)
{
    if (initializePool) {
        ticket->pool();
    }
    DataTypes buildTypes(std::vector<DataTypePtr>({LongType(), LongType()}));
    int32_t buildHashCols[1] = {0};
    auto* factory = HashBuilderOperatorFactory::CreateHashBuilderOperatorFactory(
        OMNI_JOIN_TYPE_INNER, buildTypes, buildHashCols, 1, 1);
    auto lease = ticket->prepare();
    auto* variants = factory->ReleaseVariants();
    factory->MarkCachePinned();
    ticket->publish(lease, variants, factory);
    return lease;
}

TEST(BroadcastHashTableCacheTest, AbandonedBuilderWakesWaiters)
{
    auto& cache = BroadcastHashTableCache::getInstance();
    auto id = makeId("abandon");
    auto first = cache.acquire(id);
    ASSERT_NE(nullptr, first.builder);
    auto next = std::async(std::launch::async, [&] { return cache.acquire(id); });
    EXPECT_EQ(std::future_status::timeout, next.wait_for(std::chrono::milliseconds(20)));
    first.builder.reset();
    auto second = next.get();
    ASSERT_NE(nullptr, second.builder);
    second.builder->fail();
    EXPECT_EQ(0u, cache.size());
}

TEST(BroadcastHashTableCacheTest, PublishAndReuseKeepsSameTable)
{
    auto& cache = BroadcastHashTableCache::getInstance();
    auto id = makeId("publish");
    auto builder = cache.acquire(id).builder;
    ASSERT_NE(nullptr, builder);
    auto firstLease = publishTestVariants(builder);
    auto reader = cache.acquire(id);
    ASSERT_TRUE(reader.reader);
    EXPECT_EQ(firstLease.get(), reader.reader.get());
    cache.invalidate(id);
    EXPECT_EQ(firstLease.get(), reader.reader.get());
}

TEST(BroadcastHashTableCacheTest, ConcurrentWaitersGetOwningLeases)
{
    auto& cache = BroadcastHashTableCache::getInstance();
    auto id = makeId("waiters");
    auto builder = cache.acquire(id).builder;
    ASSERT_NE(nullptr, builder);
    std::vector<std::future<BroadcastHashTableCache::Lease>> futures;
    for (int i = 0; i < 8; ++i) {
        futures.push_back(std::async(std::launch::async, [&] { return cache.acquire(id).reader; }));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    auto built = publishTestVariants(builder);
    for (auto& future : futures) {
        auto reader = future.get();
        EXPECT_EQ(built.get(), reader.get());
    }
    cache.invalidate(id);
}

TEST(BroadcastHashTableCacheTest, InvalidationDefersDeletionUntilReadersFinish)
{
    auto& cache = BroadcastHashTableCache::getInstance();
    auto id = makeId("retire");
    auto builder = cache.acquire(id).builder;
    ASSERT_NE(nullptr, builder);
    auto built = publishTestVariants(builder);
    auto reader = cache.acquire(id).reader;
    auto* address = built.get();
    cache.invalidate(id);
    EXPECT_EQ(0u, cache.size());
    EXPECT_EQ(address, reader.get());
    EXPECT_EQ(address, built.get());
    auto replacement = cache.acquire(id);
    ASSERT_NE(nullptr, replacement.builder);
    replacement.builder->fail();
    EXPECT_EQ(address, reader.get());
}

TEST(BroadcastHashTableCacheTest, OldGenerationCannotPublishIntoReplacement)
{
    auto& cache = BroadcastHashTableCache::getInstance();
    auto id = makeId("generation");
    auto oldTicket = cache.acquire(id).builder;
    ASSERT_NE(nullptr, oldTicket);
    oldTicket->pool();
    cache.invalidate(id);
    auto newTicket = cache.acquire(id).builder;
    ASSERT_NE(nullptr, newTicket);
    auto oldLease = publishTestVariants(oldTicket, false);
    auto newLease = publishTestVariants(newTicket);
    auto reader = cache.acquire(id).reader;
    ASSERT_TRUE(reader);
    EXPECT_EQ(newLease.get(), reader.get());
    EXPECT_NE(oldLease.get(), reader.get());
    cache.invalidate(id);
}

TEST(BroadcastHashTableCacheTest, SizeTracksReadyAndBuildingEntries)
{
    auto& cache = BroadcastHashTableCache::getInstance();
    auto firstId = makeId("size-a");
    auto secondId = makeId("size-b");
    auto baseline = cache.size();
    auto first = cache.acquire(firstId).builder;
    auto second = cache.acquire(secondId).builder;
    ASSERT_NE(nullptr, first);
    ASSERT_NE(nullptr, second);
    EXPECT_EQ(baseline + 2, cache.size());
    auto lease = publishTestVariants(first);
    EXPECT_EQ(baseline + 2, cache.size());
    second->fail();
    EXPECT_EQ(baseline + 1, cache.size());
    cache.invalidate(firstId);
    EXPECT_EQ(baseline, cache.size());
}

TEST(BroadcastHashTableCacheTest, ExchangeRetiresEveryTableSignature)
{
    auto& cache = BroadcastHashTableCache::getInstance();
    auto exchange = makeId("exchange");
    auto firstId = exchange + "#join-a";
    auto secondId = exchange + "#join-b";
    auto firstBuilder = cache.acquire(firstId).builder;
    auto secondBuilder = cache.acquire(secondId).builder;
    ASSERT_NE(nullptr, firstBuilder);
    ASSERT_NE(nullptr, secondBuilder);
    auto firstLease = publishTestVariants(firstBuilder);
    auto secondLease = publishTestVariants(secondBuilder);
    auto* first = firstLease.get();
    auto* second = secondLease.get();
    cache.invalidatePrefix(exchange);
    EXPECT_EQ(first, firstLease.get());
    EXPECT_EQ(second, secondLease.get());
    EXPECT_EQ(0u, cache.size());
    EXPECT_TRUE(cache.acquire(firstId).retired);
    EXPECT_TRUE(cache.acquire(secondId).retired);
}

TEST(BroadcastHashTableCacheTest, PoollessCopySurvivesSourceTaskPool)
{
    auto pool = std::make_unique<omniruntime::mem::OmniTaskMemoryPool>(nullptr);
    auto *source = new VectorBatch(3);
    auto *keys = new Vector<int64_t>(3, pool.get());
    auto *values = new Vector<omniruntime::vec::LargeStringContainer<std::string_view>>(
        3, pool.get());
    for (int32_t row = 0; row < 3; ++row) {
        keys->SetValue(row, 10 + row);
    }
    values->SetValue(0, std::string_view("alpha"));
    values->SetNull(1);
    values->SetValue(2, std::string_view("a-value-long-enough-to-require-owned-storage"));
    source->Append(keys);
    source->Append(values);
    ASSERT_GT(pool->currentBytes(), 0);

    auto copy = VectorHelper::CopyVectorBatchToPool(source, nullptr);
    ASSERT_EQ(copy->Get(0)->GetPool(), nullptr);
    ASSERT_EQ(copy->Get(1)->GetPool(), nullptr);

    VectorHelper::FreeVecBatch(source);
    EXPECT_EQ(pool->currentBytes(), 0);
    pool.reset();

    auto *copiedKeys = static_cast<Vector<int64_t> *>(copy->Get(0));
    auto *copiedValues = static_cast<
        Vector<omniruntime::vec::LargeStringContainer<std::string_view>> *>(copy->Get(1));
    EXPECT_EQ(copiedKeys->GetValue(2), 12);
    EXPECT_EQ(copiedValues->GetValue(0), "alpha");
    EXPECT_TRUE(copiedValues->IsNull(1));
    EXPECT_EQ(copiedValues->GetValue(2), "a-value-long-enough-to-require-owned-storage");
    VectorHelper::FreeVecBatch(copy.release());
}

TEST(BroadcastHashTableCacheTest, CachedBuilderDoesNotRetainTaskPoolMemory)
{
    auto& cache = BroadcastHashTableCache::getInstance();
    const std::string id = makeId("poolless-builder");
    auto ticket = cache.acquire(id).builder;
    ASSERT_NE(nullptr, ticket);

    DataTypes buildTypes(std::vector<DataTypePtr>({LongType(), LongType()}));
    int32_t buildHashCols[1] = {0};
    auto *factory = HashBuilderOperatorFactory::CreateHashBuilderOperatorFactory(
        OMNI_JOIN_TYPE_INNER, buildTypes, buildHashCols, 1, 1);
    factory->SetBroadcastHashTableId(id);
    factory->SetDynamicFilterPushdownEnabled(false);
    auto slot = std::make_shared<BroadcastCacheLeaseSlot>();
    factory->SetCacheBuildTicket(ticket);
    factory->SetCacheLeaseSlot(slot);
    auto* cachePool = ticket->pool();

    auto pool = std::make_unique<omniruntime::mem::OmniTaskMemoryPool>(nullptr);
    auto *builder = static_cast<omniruntime::op::HashBuilderOperator *>(
        factory->CreateOperator(pool.get()));
    const int64_t operatorBaseline = pool->currentBytes();

    auto *batch = new VectorBatch(4);
    auto *keys = new Vector<int64_t>(4, pool.get());
    auto *values = new Vector<int64_t>(4, pool.get());
    for (int32_t row = 0; row < 4; ++row) {
        keys->SetValue(row, row);
        values->SetValue(row, 100 + row);
    }
    batch->Append(keys);
    batch->Append(values);
    ASSERT_GT(pool->currentBytes(), operatorBaseline);

    // The input waits in the task pool for one merged copy into the cache at build time.
    ASSERT_EQ(builder->AddInput(batch), 0);

    builder->noMoreInput();
    VectorBatch *unused = nullptr;
    ASSERT_EQ(builder->GetOutput(&unused), 0);
    ASSERT_TRUE(slot->lease);
    // A reader may enable DFP even when the publishing task did not. Shared
    // metadata must already exist before any reader attaches to this lease.
    std::visit([](const auto &table) {
        EXPECT_EQ(table.GetStatus(), OMNI_STATUS_FINISHED);
        EXPECT_EQ(table.GetDynamicFilters().size(), 1U);
        EXPECT_NE(table.GetDynamicFilters().find(0), table.GetDynamicFilters().end());
    }, *slot->lease.get());
    EXPECT_GT(cachePool->currentBytes(), 0);
    EXPECT_EQ(pool->currentBytes(), operatorBaseline)
        << "cache-owned hash table and arena must remain outside the source task pool";

    omniruntime::op::Operator::DeleteOperator(builder);
    pool.reset();
    auto *cached = slot->lease.get();
    cache.invalidate(id);
    EXPECT_EQ(cached, slot->lease.get());
    EXPECT_GT(cachePool->currentBytes(), 0);
}

TEST(BroadcastHashTableCacheTest, NonWaitingAcquireDoesNotBlockOnBuild)
{
    // q44: one plan joins the same broadcast twice. Its second acquire must not
    // wait on the ticket the plan itself holds.
    auto& cache = BroadcastHashTableCache::getInstance();
    auto id = makeId("no-wait");
    auto first = cache.acquire(id, false);
    ASSERT_NE(nullptr, first.builder);
    auto second = std::async(std::launch::async, [&] { return cache.acquire(id, false); });
    ASSERT_EQ(std::future_status::ready, second.wait_for(std::chrono::seconds(5)));
    auto contended = second.get();
    EXPECT_EQ(nullptr, contended.builder);
    EXPECT_FALSE(contended.reader);
    EXPECT_TRUE(contended.contended);
    first.builder->fail();
    EXPECT_EQ(0u, cache.size());
}

TEST(BroadcastHashTableCacheTest, DeniedBuildMakesLaterTasksBuildLocally)
{
    auto& cache = BroadcastHashTableCache::getInstance();
    auto id = makeId("denied");
    auto builder = cache.acquire(id).builder;
    ASSERT_NE(nullptr, builder);
    auto waiter = std::async(std::launch::async, [&] { return cache.acquire(id); });
    EXPECT_EQ(std::future_status::timeout, waiter.wait_for(std::chrono::milliseconds(20)));
    builder->abandonDenied();
    auto woken = waiter.get();
    EXPECT_EQ(nullptr, woken.builder);
    EXPECT_FALSE(woken.reader);
    EXPECT_TRUE(woken.denied);
    EXPECT_TRUE(cache.acquire(id).denied);
    EXPECT_EQ(0u, cache.size());
    // A new broadcast generation may try the cache again.
    cache.invalidate(id);
    auto retry = cache.acquire(id);
    ASSERT_NE(nullptr, retry.builder);
    retry.builder->fail();
}

TEST(BroadcastHashTableCacheTest, CachedBuilderFallsBackWhenStorageDenied)
{
    // q24b: Spark refused storage for the cached table. The task must finish
    // with a task-local table instead of failing.
    auto& cache = BroadcastHashTableCache::getInstance();
    const std::string id = makeId("storage-denied");
    auto ticket = cache.acquire(id).builder;
    ASSERT_NE(nullptr, ticket);

    DataTypes buildTypes(std::vector<DataTypePtr>({LongType(), LongType()}));
    int32_t buildHashCols[1] = {0};
    auto *factory = HashBuilderOperatorFactory::CreateHashBuilderOperatorFactory(
        OMNI_JOIN_TYPE_INNER, buildTypes, buildHashCols, 1, 1);
    factory->SetBroadcastHashTableId(id);
    factory->SetDynamicFilterPushdownEnabled(false);
    auto slot = std::make_shared<BroadcastCacheLeaseSlot>();
    factory->SetCacheBuildTicket(ticket);
    factory->SetCacheLeaseSlot(slot);
    gDenyNewEntryMemory = true;
    auto* cachePool = ticket->pool();
    gDenyNewEntryMemory = false;
    ticket.reset();

    auto waiter = std::async(std::launch::async, [&] { return cache.acquire(id); });
    auto pool = std::make_unique<omniruntime::mem::OmniTaskMemoryPool>(nullptr);
    auto *builder = static_cast<omniruntime::op::HashBuilderOperator *>(
        factory->CreateOperator(pool.get()));
    const int64_t operatorBaseline = pool->currentBytes();

    auto *batch = new VectorBatch(4);
    auto *keys = new Vector<int64_t>(4, pool.get());
    auto *values = new Vector<int64_t>(4, pool.get());
    for (int32_t row = 0; row < 4; ++row) {
        keys->SetValue(row, row);
        values->SetValue(row, 100 + row);
    }
    batch->Append(keys);
    batch->Append(values);

    ASSERT_EQ(builder->AddInput(batch), 0);
    EXPECT_GT(pool->currentBytes(), operatorBaseline) << "the input waits in the task pool";
    EXPECT_EQ(cachePool->currentBytes(), 0);

    builder->noMoreInput();
    VectorBatch *unused = nullptr;
    ASSERT_EQ(builder->GetOutput(&unused), 0);
    EXPECT_GT(pool->currentBytes(), operatorBaseline) << "the fallback build owns its input in the task pool";
    // The abandoned ticket woke the waiter, which now builds its own copy.
    ASSERT_EQ(std::future_status::ready, waiter.wait_for(std::chrono::seconds(5)));
    EXPECT_TRUE(waiter.get().denied);
    EXPECT_TRUE(builder->isFinished());
    EXPECT_FALSE(slot->lease) << "a task-local table is never published";
    EXPECT_EQ(builder->GetHashTableSize(), 1u);
    EXPECT_EQ(cachePool->currentBytes(), 0);

    omniruntime::op::Operator::DeleteOperator(builder);
    delete factory;
    EXPECT_EQ(pool->currentBytes(), 0);
    cache.invalidate(id);
}

TEST(BroadcastHashTableCacheTest, FallbackKeepsCachedInputInEntryMemory)
{
    // q24b with a 2g cache cap: the refusal came after ~2 GB of input was
    // already cached. Copying that input to the task pool exceeded the task's
    // execution share, so the fallback must leave it in the entry memory.
    auto& cache = BroadcastHashTableCache::getInstance();
    const std::string id = makeId("denied-midway");
    auto ticket = cache.acquire(id).builder;
    ASSERT_NE(nullptr, ticket);

    DataTypes buildTypes(std::vector<DataTypePtr>({LongType(), LongType()}));
    int32_t buildHashCols[1] = {0};
    auto *factory = HashBuilderOperatorFactory::CreateHashBuilderOperatorFactory(
        OMNI_JOIN_TYPE_INNER, buildTypes, buildHashCols, 1, 1);
    factory->SetBroadcastHashTableId(id);
    factory->SetDynamicFilterPushdownEnabled(false);
    auto slot = std::make_shared<BroadcastCacheLeaseSlot>();
    factory->SetCacheBuildTicket(ticket);
    factory->SetCacheLeaseSlot(slot);
    gDenyNewEntryMemory = true;
    gDenyEntryGrowth = false;
    auto* cachePool = ticket->pool();
    gDenyNewEntryMemory = false;
    ticket.reset();

    auto pool = std::make_unique<omniruntime::mem::OmniTaskMemoryPool>(nullptr);
    auto *builder = static_cast<omniruntime::op::HashBuilderOperator *>(
        factory->CreateOperator(pool.get()));
    // Each batch reaches the merge threshold, so AddInput copies it into the cache at once.
    constexpr int32_t kRows = 4096;
    auto makeBatch = [&](int64_t base) {
        auto *batch = new VectorBatch(kRows);
        auto *keys = new Vector<int64_t>(kRows, pool.get());
        auto *values = new Vector<int64_t>(kRows, pool.get());
        for (int32_t row = 0; row < kRows; ++row) {
            keys->SetValue(row, base + row);
            values->SetValue(row, 100 + base + row);
        }
        batch->Append(keys);
        batch->Append(values);
        return batch;
    };
    const int64_t operatorBaseline = pool->currentBytes();
    ASSERT_EQ(builder->AddInput(makeBatch(0)), 0);
    EXPECT_EQ(pool->currentBytes(), operatorBaseline) << "first batch is cached";
    const int64_t cachedInput = cachePool->currentBytes();
    ASSERT_GT(cachedInput, 0);

    gDenyEntryGrowth = true;
    auto *second = makeBatch(kRows);
    const int64_t withSecond = pool->currentBytes();
    ASSERT_EQ(builder->AddInput(second), 0);
    EXPECT_TRUE(cache.acquire(id).denied);
    EXPECT_EQ(pool->currentBytes(), withSecond) << "only the refused batch stays in the task pool";
    EXPECT_GT(cachePool->currentBytes(), 0) << "cached input is not copied out";

    builder->noMoreInput();
    VectorBatch *unused = nullptr;
    ASSERT_EQ(builder->GetOutput(&unused), 0);
    EXPECT_TRUE(builder->isFinished());
    EXPECT_FALSE(slot->lease);
    EXPECT_EQ(builder->GetHashTableSize(), 1u);

    omniruntime::op::Operator::DeleteOperator(builder);
    delete factory;
    gDenyEntryGrowth = true;
    EXPECT_EQ(pool->currentBytes(), 0);
    cache.invalidate(id);
}

TEST(BroadcastHashTableCacheTest, EvictIdleKeepsLeasedTables)
{
    // A task short of execution memory makes the cache give back tables no
    // task is using; a table a task holds a lease on must stay.
    auto& cache = BroadcastHashTableCache::getInstance();
    const auto idleId = makeId("evict-idle");
    const auto leasedId = makeId("evict-leased");
    auto idleBuilder = cache.acquire(idleId).builder;
    auto leasedBuilder = cache.acquire(leasedId).builder;
    ASSERT_NE(nullptr, idleBuilder);
    ASSERT_NE(nullptr, leasedBuilder);
    publishTestVariants(idleBuilder);
    auto lease = publishTestVariants(leasedBuilder);
    ASSERT_TRUE(lease);
    const size_t before = cache.size();

    EXPECT_GE(cache.evictIdle(std::numeric_limits<int64_t>::max()), 0);
    EXPECT_LT(cache.size(), before);  // other tests may leave idle tables too
    auto rebuilt = cache.acquire(idleId);
    ASSERT_NE(nullptr, rebuilt.builder) << "an evicted table is rebuilt by the next task";
    rebuilt.builder->fail();
    auto reader = cache.acquire(leasedId);
    ASSERT_TRUE(reader.reader) << "a leased table stays cached";
    EXPECT_EQ(lease.get(), reader.reader.get());
    EXPECT_EQ(0, cache.evictIdle(0));
    cache.invalidate(leasedId);
}

TEST(BroadcastHashTableCacheTest, PoolCopySizesStringArenasToTheirBytes)
{
    // q24b: broadcast relations of one-row batches; every copied string column took the
    // default 32 KB arena, ~10.7 GB for ~58K rows in the cache. The copy must size the arena
    // to the bytes it holds.
    auto source = std::make_unique<omniruntime::mem::OmniTaskMemoryPool>(nullptr);
    auto *batch = new VectorBatch(1);
    auto *inlineSv = new Vector<omniruntime::vec::StringView>(1, source.get(), 16);
    inlineSv->SetValue(0, omniruntime::vec::StringView("short"));
    const std::string longValue(40, 'x');
    auto *longSv = new Vector<omniruntime::vec::StringView>(1, source.get(), 64);
    longSv->SetValue(0, omniruntime::vec::StringView(longValue.data(), static_cast<int32_t>(longValue.size())));
    auto *varchar = new Vector<omniruntime::vec::LargeStringContainer<std::string_view>>(1, source.get(), 16);
    varchar->SetValue(0, std::string_view("abc"));
    batch->Append(inlineSv);
    batch->Append(longSv);
    batch->Append(varchar);

    auto target = std::make_unique<omniruntime::mem::OmniTaskMemoryPool>(nullptr);
    auto copy = VectorHelper::CopyVectorBatchToPool(batch, target.get());
    EXPECT_LT(target->currentBytes(), 4096) << "no 32 KB default arenas for a one-row batch";
    auto *copiedInline = static_cast<Vector<omniruntime::vec::StringView> *>(copy->Get(0));
    auto *copiedLong = static_cast<Vector<omniruntime::vec::StringView> *>(copy->Get(1));
    auto *copiedVarchar = static_cast<Vector<omniruntime::vec::LargeStringContainer<std::string_view>> *>(copy->Get(2));
    EXPECT_EQ(copiedInline->GetValue(0).size(), 5u);
    EXPECT_EQ(copiedLong->GetValue(0).size(), longValue.size());
    EXPECT_LE(copiedLong->GetStringBuffer()->Capacity(), 64u);
    EXPECT_EQ(copiedVarchar->GetValue(0), "abc");
    VectorHelper::FreeVecBatch(copy.release());
    VectorHelper::FreeVecBatch(batch);
    EXPECT_EQ(target->currentBytes(), 0);
}

TEST(BroadcastHashTableCacheTest, CachedBuilderMergesSmallBatches)
{
    // q24b: ~74K one-row broadcast batches were copied into the cache one by one while
    // the other tasks of the executor waited. They must be copied as merged batches.
    auto& cache = BroadcastHashTableCache::getInstance();
    const std::string id = makeId("merge-small");
    auto ticket = cache.acquire(id).builder;
    ASSERT_NE(nullptr, ticket);

    DataTypes buildTypes(std::vector<DataTypePtr>({LongType(), LongType()}));
    int32_t buildHashCols[1] = {0};
    auto *factory = HashBuilderOperatorFactory::CreateHashBuilderOperatorFactory(
        OMNI_JOIN_TYPE_INNER, buildTypes, buildHashCols, 1, 1);
    factory->SetBroadcastHashTableId(id);
    factory->SetDynamicFilterPushdownEnabled(false);
    auto slot = std::make_shared<BroadcastCacheLeaseSlot>();
    factory->SetCacheBuildTicket(ticket);
    factory->SetCacheLeaseSlot(slot);
    ticket->pool();
    ticket.reset();

    auto pool = std::make_unique<omniruntime::mem::OmniTaskMemoryPool>(nullptr);
    auto *builder = static_cast<omniruntime::op::HashBuilderOperator *>(
        factory->CreateOperator(pool.get()));
    const int64_t operatorBaseline = pool->currentBytes();
    constexpr int32_t kBatches = 10;
    for (int32_t i = 0; i < kBatches; ++i) {
        auto *batch = new VectorBatch(1);
        auto *keys = new Vector<int64_t>(1, pool.get());
        auto *values = new Vector<int64_t>(1, pool.get());
        keys->SetValue(0, i);
        values->SetValue(0, 100 + i);
        batch->Append(keys);
        batch->Append(values);
        ASSERT_EQ(builder->AddInput(batch), 0);
    }
    builder->noMoreInput();
    VectorBatch *unused = nullptr;
    ASSERT_EQ(builder->GetOutput(&unused), 0);
    ASSERT_TRUE(slot->lease);
    std::visit([&](const auto &table) {
        const auto &batches = table.GetResidentInputVecBatches(0);
        ASSERT_EQ(batches.size(), 1U) << "ten one-row batches are cached as one";
        EXPECT_EQ(batches[0]->GetRowCount(), kBatches);
    }, *slot->lease.get());
    EXPECT_EQ(pool->currentBytes(), operatorBaseline) << "merged input is freed from the task pool";

    omniruntime::op::Operator::DeleteOperator(builder);
    pool.reset();
    cache.invalidate(id);
}

// Counts every pull a plan makes from a ValueStream's iterator.
class CountingBatchIterator final : public omniruntime::ColumnarBatchIterator {
public:
    CountingBatchIterator(std::vector<VectorBatch*> batches, std::shared_ptr<std::atomic<int>> pulls)
        : batches_(std::move(batches)), pulls_(std::move(pulls)) {}
    ~CountingBatchIterator() override
    {
        for (size_t i = next_; i < batches_.size(); ++i) {
            VectorHelper::FreeVecBatch(batches_[i]);
        }
    }
    VectorBatch* Next() override
    {
        pulls_->fetch_add(1);
        return next_ < batches_.size() ? batches_[next_++] : nullptr;
    }

private:
    std::vector<VectorBatch*> batches_;
    std::shared_ptr<std::atomic<int>> pulls_;
    size_t next_ = 0;
};

// Join keys of the broadcast join fixture fall in 0..JOIN_KEY_MODULO-1.
static constexpr int64_t JOIN_KEY_MODULO = 1000;

static VectorBatch* MakeKeyValueBatch(int64_t start, int32_t rows, int64_t valueScale)
{
    DataTypes types(std::vector<DataTypePtr>{omniruntime::type::LongType(), omniruntime::type::LongType()});
    std::vector<int64_t> keys(rows);
    std::vector<int64_t> values(rows);
    for (int32_t r = 0; r < rows; ++r) {
        keys[r] = (start + r) % JOIN_KEY_MODULO;
        values[r] = (start + r) * valueScale;
    }
    return omniruntime::TestUtil::CreateVectorBatch(types, rows, keys.data(), values.data());
}

struct BroadcastJoinRun {
    int64_t rows = 0;
    int64_t buildValueSum = 0;
    int buildPulls = 0;
};

// One task of an inner broadcast hash join (probe 5000 rows over keys 0..999, build 1000 rows
// with distinct keys) whose build input comes from a counted ValueStream.
static BroadcastJoinRun RunBroadcastJoinTask(const std::string& htId, bool buildOncePerExecutor)
{
    using namespace omniruntime;
    std::vector<VectorBatch*> probe;
    std::vector<VectorBatch*> build;
    for (int b = 0; b < 5; ++b) {
        probe.push_back(MakeKeyValueBatch(b * 1000, 1000, 1));
    }
    for (int b = 0; b < 2; ++b) {
        build.push_back(MakeKeyValueBatch(b * 500, 500, 10));
    }
    auto buildPulls = std::make_shared<std::atomic<int>>(0);
    auto probePulls = std::make_shared<std::atomic<int>>(0);
    auto twoLong = std::make_shared<DataTypes>(
        std::vector<DataTypePtr>{type::LongType(), type::LongType()});
    auto probeNode = std::make_shared<const ValueStreamNode>("0", twoLong,
        std::make_shared<ResultIterator>(std::make_unique<CountingBatchIterator>(probe, probePulls)));
    auto buildNode = std::make_shared<const ValueStreamNode>("1", twoLong,
        std::make_shared<ResultIterator>(std::make_unique<CountingBatchIterator>(build, buildPulls)));
    std::vector<expressions::ExprPtr> leftKeys{new expressions::FieldExpr(0, type::LongType())};
    std::vector<expressions::ExprPtr> rightKeys{new expressions::FieldExpr(0, type::LongType())};
    std::vector<expressions::Expr*> outCols{new expressions::FieldExpr(0, type::LongType()),
        new expressions::FieldExpr(1, type::LongType()), new expressions::FieldExpr(2, type::LongType()),
        new expressions::FieldExpr(3, type::LongType())};
    PlanNodePtr join = std::make_shared<const HashJoinNode>("2", OMNI_JOIN_TYPE_INNER,
        BuildSide::OMNI_BUILD_RIGHT, false, /*isShuffle=*/false, leftKeys, rightKeys, nullptr, probeNode,
        buildNode, twoLong, twoLong, outCols, /*isBHJ=*/true, htId);

    std::unordered_map<std::string, std::string> cfg;
    cfg["build_hash_table_once_per_executor"] = buildOncePerExecutor ? "true" : "false";
    std::unordered_set<PlanNodeId> noScanNodes;
    PlanFragment fragment{join, ExecutionStrategy::K_UNGROUPED, 1, noScanNodes};
    mem::OmniTaskMemoryPool pool(nullptr);
    BroadcastJoinRun run;
    {
        auto task = std::make_shared<compute::OmniTask>(fragment, config::QueryConfig(cfg), &pool);
        bool finished = false;
        while (!finished) {
            auto future = compute::OmniFuture::makeEmpty();
            VectorBatch* out = task->Next(&future);
            if (out != nullptr) {
                run.rows += out->GetRowCount();
                auto* values = reinterpret_cast<Vector<int64_t>*>(out->Get(3));
                for (int32_t r = 0; r < out->GetRowCount(); ++r) {
                    run.buildValueSum += values->GetValue(r);
                }
                VectorHelper::FreeVecBatch(out);
            }
            if (future.valid()) {
                future.wait();
            } else if (out == nullptr) {
                // No batch and nothing to wait for: the task is drained.
                finished = true;
            }
        }
    }
    // HashJoinNode does not own its key expressions.
    expressions::Expr::DeleteExprs(leftKeys);
    expressions::Expr::DeleteExprs(rightKeys);
    run.buildPulls = buildPulls->load();
    return run;
}

// A task that reads the table from the executor cache must not pull its broadcast input:
// Gluten deserializes each broadcast batch when it is pulled, and the prebuilt builder would
// only free it. The task that builds the table, and a task with the cache off, still read it.
TEST(BroadcastHashTableCacheTest, CachedReaderSkipsBroadcastInput)
{
    const auto expected = RunBroadcastJoinTask(makeId("skip-input-off"), /*buildOncePerExecutor=*/false);
    ASSERT_EQ(expected.rows, 5000);
    ASSERT_GT(expected.buildPulls, 0);

    const std::string id = makeId("skip-input");
    const auto builder = RunBroadcastJoinTask(id, true);
    EXPECT_GT(builder.buildPulls, 0);
    EXPECT_EQ(builder.rows, expected.rows);
    EXPECT_EQ(builder.buildValueSum, expected.buildValueSum);

    for (int reader = 0; reader < 2; ++reader) {
        const auto cached = RunBroadcastJoinTask(id, true);
        EXPECT_EQ(cached.buildPulls, 0) << "reader " << reader << " pulled its broadcast input";
        EXPECT_EQ(cached.rows, expected.rows);
        EXPECT_EQ(cached.buildValueSum, expected.buildValueSum);
    }
    BroadcastHashTableCache::getInstance().invalidate(id);
}

} // namespace BHJCacheTest
