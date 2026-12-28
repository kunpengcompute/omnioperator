/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#include "broadcast_hash_table_cache.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <utility>
#include <vector>

#include "hash_builder.h"
#include "memory/omni_task_memory_pool.h"

namespace omniruntime {
namespace op {
namespace {
std::chrono::seconds SharedWaitTimeout()
{
    const char* raw = std::getenv("OMNI_SHARED_BHJ_WAIT_TIMEOUT_SEC");
    if (raw == nullptr || *raw == '\0') {
        return std::chrono::seconds::zero();
    }
    char* end = nullptr;
    const auto value = std::strtoll(raw, &end, 10);
    return std::chrono::seconds(*end == '\0' && value > 0 && value <= INT32_MAX ? value : 0);
}
} // namespace

BroadcastHashTableCache::Payload::~Payload() = default;

HashTableVariants* BroadcastHashTableCache::Lease::get() const
{
    return payload_ == nullptr ? nullptr : payload_->variants.get();
}

BroadcastHashTableCache::BuildTicket::~BuildTicket()
{
    fail();
}

BroadcastHashTableCache::Lease BroadcastHashTableCache::BuildTicket::prepare()
{
    if (!active_) {
        throw std::logic_error("Broadcast build ticket has already completed");
    }
    return Lease(std::make_shared<Payload>());
}

mem::OmniTaskMemoryPool* BroadcastHashTableCache::BuildTicket::pool()
{
    if (!active_) {
        throw std::logic_error("Completed broadcast build ticket has no mutable pool");
    }
    if (entry_->memory != nullptr) {
        return entry_->memory->pool();
    }
    try {
        {
            std::lock_guard<std::mutex> lock(cache_->mutex_);
            if (entry_->state != EntryState::BUILDING || cache_->draining_) {
                throw std::logic_error("Retired broadcast build cannot create entry memory");
            }
        }
        // The entry owns its immutable factory even across retirement. Invoke
        // it without holding the cache lock (it may call the Spark listener).
        if (!entry_->memoryFactory) {
            throw std::logic_error("Broadcast cache memory factory is not configured");
        }
        auto memory = entry_->memoryFactory();
        auto* pool = memory ? memory->pool() : nullptr;
        if (pool == nullptr) {
            throw std::logic_error("Broadcast cache memory factory returned no pool");
        }
        entry_->memory = std::move(memory);
        return pool;
    } catch (...) {
        // Planning can fail before the driver has registered the factory
        // owning this ticket. Release shared waiters immediately in that case.
        if (entry_->sharedBhj()) {
            fail();
        }
        throw;
    }
}

void BroadcastHashTableCache::BuildTicket::publish(Lease& prepared, HashTableVariants* variants,
                                                   HashBuilderOperatorFactory* pinningFactory)
{
    if (!active_ || !prepared || prepared.get() != nullptr) {
        throw std::logic_error("Invalid broadcast cache publish");
    }
    prepared.payload_->variants.reset(variants);
    prepared.payload_->pinningFactory.reset(pinningFactory);
    prepared.payload_->memory = std::move(entry_->memory);
    active_ = false;
    cache_->publish(entry_, prepared);
}

void BroadcastHashTableCache::BuildTicket::fail()
{
    if (active_) {
        active_ = false;
        cache_->fail(entry_);
    }
}

std::shared_ptr<BroadcastEntryMemory> BroadcastHashTableCache::BuildTicket::memory() const
{
    return entry_->memory;
}

void BroadcastHashTableCache::BuildTicket::abandonDenied()
{
    if (active_) {
        active_ = false;
        cache_->abandonDenied(entry_);
    }
}

BroadcastHashTableCache& BroadcastHashTableCache::getInstance()
{
    static BroadcastHashTableCache cache;
    return cache;
}

void BroadcastHashTableCache::configureMemoryFactory(MemoryFactory factory)
{
    if (!factory) {
        throw std::invalid_argument("Broadcast cache requires an entry memory factory");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (memoryFactory_ || !entries_.empty()) {
        throw std::logic_error("Broadcast cache memory factory already configured or cache active");
    }
    memoryFactory_ = std::move(factory);
    // A prior SparkContext may have drained this process-local cache. Old
    // leases still own their retired payloads; they cannot republish because
    // their entry state is RETIRED. A new executor incarnation may now admit.
    draining_ = false;
}

bool BroadcastHashTableCache::wouldCycleLocked(std::thread::id caller, const Entry& target) const
{
    // Each thread blocks on at most one builder. Edges are inserted under
    // this lock only after this walk, so the existing graph is acyclic.
    const Entry* entry = &target;
    while (entry->state == EntryState::BUILDING) {
        if (entry->builderThread == caller) {
            return true;
        }
        auto it = waitingOn_.find(entry->builderThread);
        if (it == waitingOn_.end()) {
            return false;
        }
        entry = it->second;
    }
    return false;
}

BroadcastHashTableCache::Acquisition BroadcastHashTableCache::acquire(const std::string& id, bool mayWait,
                                                                      bool sharedBhj)
{
    Acquisition result{};
    if (id.empty()) {
        return result;
    }
    const auto exchangeKey = id.substr(0, id.find('#'));
    const auto caller = sharedBhj ? std::this_thread::get_id() : std::thread::id{};
    const auto timeout = sharedBhj ? SharedWaitTimeout() : std::chrono::seconds::zero();
    bool resolved = false;
    while (!resolved) {
        // Release the last reference outside mutex_: a retired entry may
        // destroy a mapping pin and its Spark-accounted pool on this thread.
        std::shared_ptr<Entry> entry;
        std::unique_lock<std::mutex> lock(mutex_);
        if (draining_ || !memoryFactory_ || retiredExchangeKeys_.count(exchangeKey) != 0) {
            result.retired = true;
            resolved = true;
            continue;
        }
        if (deniedIds_.count(id) != 0) {
            // Spark refused storage for this table: every task builds its own copy.
            result.denied = true;
            resolved = true;
            continue;
        }
        auto it = entries_.find(id);
        if (it == entries_.end()) {
            entry = std::make_shared<Entry>(id, memoryFactory_, caller);
            auto ticket = std::shared_ptr<BuildTicket>(new BuildTicket(this, entry));
            entries_.emplace(id, entry);
            ticket->active_ = true;
            ++builds_;
            result.builder = std::move(ticket);
            resolved = true;
            continue;
        }
        entry = it->second;
        if (sharedBhj != entry->sharedBhj()) {
            // Identical exchange/signature across policies must not let an
            // ordinary task acquire a table backed by a shared mapping.
            resolved = true;
            continue;
        }
        if (entry->state == EntryState::BUILDING) {
            if (!mayWait) {
                // The caller holds a build ticket it only redeems after planning.
                // Waiting here could wait on itself (one plan joins the same
                // broadcast twice) or on a task that waits on the caller.
                result.contended = true;
                resolved = true;
                continue;
            }
            auto done = [&] {
                return draining_ || entry->state != EntryState::BUILDING;
            };
            if (!sharedBhj) {
                cv_.wait(lock, done);
            } else {
                if (wouldCycleLocked(caller, *entry)) {
                    resolved = true;
                    continue;
                }
                bool timedOut = false;
                {
                    struct WaitGuard {
                        std::unordered_map<std::thread::id, const Entry*>& map;
                        std::thread::id id;
                        ~WaitGuard()
                        {
                            map.erase(id);
                        }
                    } waitGuard{waitingOn_, caller};
                    waitingOn_.emplace(caller, entry.get());
                    if (timeout.count() == 0)
                        cv_.wait(lock, done);
                    else
                        timedOut = !cv_.wait_for(lock, timeout, done);
                }
                if (timedOut) {
                    lock.unlock();
                    throw std::runtime_error("Timed out waiting for Shared BHJ hash table build: " + id);
                }
            }
        }
        if (entry->state == EntryState::READY) {
            ++hits_;
            result.reader = Lease(entry->payload);
            resolved = true;
            continue;
        }
        if (entry->state == EntryState::FAILED || entry->state == EntryState::RETIRED) {
            auto cur = entries_.find(id);
            if (cur != entries_.end() && cur->second == entry) {
                entries_.erase(cur);
            }
        }
        // fail/invalidate removed this generation. Recheck the exchange
        // tombstone and elect at most one replacement under the same lock.
    }
    return result;
}

void BroadcastHashTableCache::publish(const std::shared_ptr<Entry>& entry, const Lease& prepared)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (entry->state == EntryState::BUILDING && !draining_) {
            entry->payload = prepared.payload_;
            entry->state = EntryState::READY;
        }
    }
    cv_.notify_all();
}

void BroadcastHashTableCache::fail(const std::shared_ptr<Entry>& entry)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (entry->state == EntryState::BUILDING) {
            entry->state = EntryState::FAILED;
            auto it = entries_.find(entry->id);
            if (it != entries_.end() && it->second == entry) {
                entries_.erase(it);
            }
        }
    }
    cv_.notify_all();
}

void BroadcastHashTableCache::abandonDenied(const std::shared_ptr<Entry>& entry)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (entry->state == EntryState::BUILDING) {
            entry->state = EntryState::FAILED;
            auto it = entries_.find(entry->id);
            if (it != entries_.end() && it->second == entry) {
                entries_.erase(it);
            }
            // Keep waiters from taking turns at a build Spark will refuse again.
            // Invalidation of the broadcast clears the mark.
            deniedIds_.insert(entry->id);
        }
    }
    cv_.notify_all();
}

void BroadcastHashTableCache::invalidate(const std::string& id)
{
    std::shared_ptr<Entry> retired;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        deniedIds_.erase(id);
        auto it = entries_.find(id);
        if (it != entries_.end()) {
            retired = std::move(it->second);
            entries_.erase(it);
            retired->state = EntryState::RETIRED;
            ++retirements_;
        }
    }
    cv_.notify_all();
    // Retired payload is released outside the map lock.
}

void BroadcastHashTableCache::invalidatePrefix(const std::string& key)
{
    if (key.empty()) {
        return;
    }
    const std::string exchangeKey = key.substr(0, key.find('#'));
    if (exchangeKey.empty()) {
        return;
    }
    const std::string prefix = exchangeKey + "#";
    std::vector<std::shared_ptr<Entry>> retired;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Finish allocations before the first state change so all waiting
        // builders are notified even if retirement runs under memory pressure.
        retired.reserve(entries_.size());
        // Retirement is a tombstone, not just an index removal. An already
        // admitted task may reach native planning after the driver ACKs SQL
        // cleanup, and must not create an unowned entry at that point.
        retiredExchangeKeys_.insert(exchangeKey);
        for (auto it = deniedIds_.begin(); it != deniedIds_.end();) {
            if (*it == exchangeKey || it->compare(0, prefix.size(), prefix) == 0) {
                it = deniedIds_.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (it->first == exchangeKey || it->first.compare(0, prefix.size(), prefix) == 0) {
                retired.push_back(std::move(it->second));
                it = entries_.erase(it);
                retired.back()->state = EntryState::RETIRED;
                ++retirements_;
            } else {
                ++it;
            }
        }
    }
    cv_.notify_all();
}

void BroadcastHashTableCache::retireAll()
{
    std::unordered_map<std::string, std::shared_ptr<Entry>> retired;
    MemoryFactory oldFactory;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        draining_ = true;
        oldFactory.swap(memoryFactory_);
        deniedIds_.clear();
        retired.swap(entries_);
        for (auto& item : retired) {
            item.second->state = EntryState::RETIRED;
        }
        retirements_ += retired.size();
    }
    cv_.notify_all();
}

int64_t BroadcastHashTableCache::evictIdle(int64_t targetBytes)
{
    if (targetBytes <= 0) {
        return 0;
    }
    std::vector<std::shared_ptr<Entry>> evicted;
    int64_t released = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = entries_.begin(); it != entries_.end() && released < targetBytes;) {
            auto& entry = it->second;
            // Only the entry itself references an idle payload; every lease
            // holds another reference.
            if (entry->state != EntryState::READY || entry->payload == nullptr || entry->payload.use_count() != 1) {
                ++it;
                continue;
            }
            const auto& memory = entry->payload->memory;
            if (memory != nullptr && memory->pool() != nullptr) {
                released += std::max(memory->pool()->reservedBytes(), memory->pool()->currentBytes());
            }
            entry->state = EntryState::RETIRED;
            evicted.push_back(std::move(entry));
            it = entries_.erase(it);
            ++retirements_;
        }
    }
    if (!evicted.empty()) {
        std::fprintf(stderr,
                     "[OmniRuntime][BroadcastCache] evicted %zu idle table(s), %ld bytes, for a task short of "
                     "execution memory (requested %ld)\n",
                     evicted.size(), static_cast<long>(released), static_cast<long>(targetBytes));
    }
    // The payloads, and with them the Spark storage reservations, are released
    // here, outside the cache lock.
    evicted.clear();
    return released;
}

size_t BroadcastHashTableCache::size() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

BroadcastHashTableCache::Stats BroadcastHashTableCache::stats() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return {entries_.size(), builds_, hits_, retirements_};
}

void ConfigureBroadcastCacheMemoryFactory(BroadcastEntryMemoryFactory factory)
{
    BroadcastHashTableCache::getInstance().configureMemoryFactory(std::move(factory));
}

void InvalidateBroadcastCachePrefix(const std::string& exchangeKey)
{
    BroadcastHashTableCache::getInstance().invalidatePrefix(exchangeKey);
}

void RetireAllBroadcastCacheEntries()
{
    BroadcastHashTableCache::getInstance().retireAll();
}

BroadcastCacheStats GetBroadcastCacheStats()
{
    return BroadcastHashTableCache::getInstance().stats();
}

int64_t EvictIdleBroadcastCacheEntries(int64_t targetBytes)
{
    return BroadcastHashTableCache::getInstance().evictIdle(targetBytes);
}

} // namespace op
} // namespace omniruntime
