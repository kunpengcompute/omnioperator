/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Executor-local broadcast hash table cache.
 */
#pragma once

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "broadcast_hash_table_cache_control.h"
#include "join_hash_table_variants.h"

namespace omniruntime {
namespace op {

class HashBuilderOperatorFactory;

class BroadcastHashTableCache {
private:
    struct Payload;
    struct Entry;

public:
    // A reader keeps the table and pinned build metadata alive after
    // invalidate() removes the entry from the cache index.
    class Lease {
    public:
        Lease() = default;
        HashTableVariants* get() const;
        explicit operator bool() const
        {
            return payload_ != nullptr;
        }

    private:
        friend class BroadcastHashTableCache;
        explicit Lease(std::shared_ptr<Payload> payload) : payload_(std::move(payload)) {}
        std::shared_ptr<Payload> payload_;
    };

    // The first arriving task owns this token until it publishes or fails.
    // Abandoning a token wakes waiters and permits a fresh builder to claim.
    class BuildTicket {
    public:
        ~BuildTicket();
        BuildTicket(const BuildTicket&) = delete;
        BuildTicket& operator=(const BuildTicket&) = delete;

        // Allocate the owning handle while the factory still owns the table.
        // publish() then performs only non-allocating ownership transfers.
        Lease prepare();
        mem::OmniTaskMemoryPool* pool();
        void publish(Lease& prepared, HashTableVariants* variants, HashBuilderOperatorFactory* pinningFactory);
        void fail();
        // The entry memory backing pool(); null until pool() first runs.
        std::shared_ptr<BroadcastEntryMemory> memory() const;
        // Spark refused storage for this table: end the build like fail(), and
        // make later acquire() calls for the id build task-local copies until
        // the broadcast is invalidated.
        void abandonDenied();

    private:
        friend class BroadcastHashTableCache;
        BuildTicket(BroadcastHashTableCache* cache, std::shared_ptr<Entry> entry)
            : cache_(cache),
              entry_(std::move(entry))
        {
        }
        BroadcastHashTableCache* cache_;
        std::shared_ptr<Entry> entry_;
        // Arm only after insertion. An allocation failure under mutex_ must
        // not call fail() recursively from this ticket's destructor.
        bool active_{false};
    };

    // At most one of builder / reader is set. With neither, the caller builds a
    // task-local table; retired, denied or contended says why.
    struct Acquisition {
        std::shared_ptr<BuildTicket> builder;
        Lease reader;
        bool retired{false};
        bool denied{false};    // Spark refused storage for this table earlier
        bool contended{false}; // another build is running and mayWait was false
    };

    static BroadcastHashTableCache& getInstance();

    BroadcastHashTableCache(const BroadcastHashTableCache&) = delete;
    BroadcastHashTableCache& operator=(const BroadcastHashTableCache&) = delete;

    // One atomic claim-or-wait operation. There is no raw-pointer handoff.
    // mayWait=false never blocks on a build in progress. A caller that holds a
    // build ticket it redeems only later (a plan being made) must pass false.
    // Enable sharedBhj only for shared BHJ planning; a wait cycle returns no
    // ticket and no reader so the planner falls back to a task-private build.
    Acquisition acquire(const std::string& id, bool mayWait = true, bool sharedBhj = false);
    using MemoryFactory = BroadcastEntryMemoryFactory;
    void configureMemoryFactory(MemoryFactory factory);
    void invalidate(const std::string& id);
    // The broadcast relation owns all table signatures for its exchange key.
    void invalidatePrefix(const std::string& exchangeKey);
    void retireAll();
    // Spark storage memory that a cached table holds cannot be evicted by
    // Spark itself (it is a reservation, not a block). When a task runs out of
    // execution memory, give back READY tables no task holds a lease on.
    // Leased tables stay. Returns the entry-pool bytes released (an estimate of
    // the storage given back). A later task rebuilds an evicted table.
    int64_t evictIdle(int64_t targetBytes);
    size_t size() const;
    using Stats = BroadcastCacheStats;
    Stats stats() const;

private:
    BroadcastHashTableCache() = default;

    struct Payload {
        ~Payload();

        // Destruction is in reverse order: table, then pinned metadata.
        std::shared_ptr<BroadcastEntryMemory> memory;
        std::unique_ptr<HashBuilderOperatorFactory> pinningFactory;
        std::unique_ptr<HashTableVariants> variants;
    };

    enum class EntryState {
        BUILDING,
        READY,
        FAILED,
        RETIRED
    };
    struct Entry {
        Entry(std::string id, MemoryFactory factory, std::thread::id builder)
            : id(std::move(id)),
              memoryFactory(std::move(factory)),
              builderThread(builder)
        {
        }
        std::string id;
        EntryState state{EntryState::BUILDING};
        MemoryFactory memoryFactory;
        // Empty for an ordinary V2 cache entry. Planning and initial build
        // claims for one OmniTask run on its calling thread.
        const std::thread::id builderThread;
        bool sharedBhj() const noexcept
        {
            return builderThread != std::thread::id{};
        }
        std::shared_ptr<BroadcastEntryMemory> memory;
        std::shared_ptr<Payload> payload;
    };

    void publish(const std::shared_ptr<Entry>& entry, const Lease& prepared);
    void fail(const std::shared_ptr<Entry>& entry);
    void abandonDenied(const std::shared_ptr<Entry>& entry);
    bool wouldCycleLocked(std::thread::id caller, const Entry& target) const;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::unordered_map<std::string, std::shared_ptr<Entry>> entries_;
    // Guarded by mutex_. A waiter pins its exact entry generation until
    // after it removes the edge, even if invalidation removes the index.
    std::unordered_map<std::thread::id, const Entry*> waitingOn_;
    std::unordered_set<std::string> retiredExchangeKeys_;
    std::unordered_set<std::string> deniedIds_;
    MemoryFactory memoryFactory_;
    bool draining_{false};
    uint64_t builds_{0};
    uint64_t hits_{0};
    uint64_t retirements_{0};
};

// Kept by a task's probe factory. The cache-owned builder factory holds only
// a weak reference, avoiding a cycle through the pinned factory metadata.
struct BroadcastCacheLeaseSlot {
    BroadcastHashTableCache::Lease lease;
};

} // namespace op
} // namespace omniruntime
