/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 */
#include "ordinary_remote_allocator.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>

#include "remote_spill_memory.h"
#include "ub_block_provider.h"

namespace omniruntime::mem {
namespace {
constexpr size_t Alignment = 64;
constexpr size_t ArenaBytes = 4ULL << 20;
constexpr size_t SmallLimit = 1ULL << 20;
constexpr size_t LargeThreshold = 16ULL << 20;
constexpr int64_t RetryNs = 50LL * 1000 * 1000;

std::atomic<uint64_t> ordinaryLimit{0};
std::atomic<uint64_t> liveBytes{0};
std::atomic<uint64_t> peakBytes{0};
std::atomic<uint64_t> capacityReturns{0};

bool Accepting()
{
    return ordinaryLimit.load(std::memory_order_acquire) != 0 && IsRemoteMemoryAcceptingAllocations();
}

size_t Align(size_t bytes)
{
    if (bytes > std::numeric_limits<size_t>::max() - (Alignment - 1)) {
        return 0;
    }
    return (bytes + Alignment - 1) & ~(Alignment - 1);
}

// Updated only for user payloads. Arena backing and unused lease tails
// are already accounted for as physical leases in RemoteSpillPool.
void RecordAllocation(size_t aligned) noexcept
{
    const uint64_t live = liveBytes.fetch_add(aligned, std::memory_order_release) + aligned;
    auto peak = peakBytes.load(std::memory_order_relaxed);
    for (uint32_t attempt = 0; attempt < 1024U && peak < live; ++attempt) {
        if (peakBytes.compare_exchange_weak(peak, live, std::memory_order_relaxed)) {
            break;
        }
    }
}

// A counting page filter rejects ordinary jemalloc pointers before any lock or
// TLS construction. Collisions only cause an extra lookup. Publication precedes
// handing out the first address, removal follows the last free.
class AddressFilter {
public:
    void Update(uintptr_t base, size_t bytes, bool add) noexcept
    {
        const auto last = (base + bytes - 1) / ArenaBytes;
        const auto first = base / ArenaBytes;
        // Limit work even for a lease covering the entire hash table.
        const auto pages = std::min<size_t>(last - first + 1, Slots);
        for (size_t i = 0; i < pages; ++i) {
            auto& count = counts[(first + i) % Slots];
            if (add) {
                count.fetch_add(1, std::memory_order_release);
            } else {
                count.fetch_sub(1, std::memory_order_release);
            }
        }
    }

    bool MayContain(uintptr_t address) const noexcept
    {
        return counts[(address / ArenaBytes) % Slots].load(std::memory_order_acquire) != 0;
    }

private:
    static constexpr size_t Slots = 32768;
    std::array<std::atomic<uint32_t>, Slots> counts{};
};

AddressFilter addresses;

enum class Kind {
    Direct,
    Arena,
    OperatorHeadroom
};
struct Range {
    size_t bytes;
    Kind kind;
};

struct Chunk {
    using Ranges = std::map<size_t, Range>;

    Chunk(const std::shared_ptr<RemoteSpillBlock>& lease, bool large)
        : owner(lease),
          dedicatedLarge(large),
          largest(lease->Capacity())
    {
        gaps.emplace(0, Range{largest, Kind::Direct});
    }

    std::shared_ptr<RemoteSpillBlock> owner;
    bool dedicatedLarge;
    size_t largest;
    Ranges used;
    Ranges gaps;

    uintptr_t Take(size_t bytes, Kind kind)
    {
        if (largest < bytes)
            return 0;
        auto gap =
            std::find_if(gaps.begin(), gaps.end(), [bytes](const auto& item) { return item.second.bytes >= bytes; });
        if (gap == gaps.end())
            return 0;
        const size_t offset = gap->first;
        // Stage the only throwing operation before touching the gap.
        if (!used.emplace(offset, Range{bytes, kind}).second) {
            throw std::logic_error("Duplicate ordinary allocation offset");
        }
        UseGap(gap, bytes);
        return reinterpret_cast<uintptr_t>(owner->Data()) + offset;
    }

    void UseGap(Ranges::iterator gap, size_t bytes) noexcept
    {
        auto node = gaps.extract(gap);
        const auto original = node.mapped().bytes;
        if (original > bytes) {
            node.key() += bytes;
            node.mapped().bytes -= bytes;
            gaps.insert(std::move(node));
        }
        if (original == largest) {
            largest = 0;
            for (const auto& entry : gaps)
                largest = std::max(largest, entry.second.bytes);
        }
    }

    // Reuse the returned node as a gap. Free and TLS teardown must not allocate.
    void Put(Ranges::iterator it) noexcept
    {
        auto node = used.extract(it);
        auto next = gaps.lower_bound(node.key());
        if (next != gaps.begin()) {
            auto prev = std::prev(next);
            if (prev->first + prev->second.bytes == node.key()) {
                node.key() = prev->first;
                node.mapped().bytes += prev->second.bytes;
                gaps.erase(prev);
            }
        }
        if (next != gaps.end() && node.key() + node.mapped().bytes == next->first) {
            node.mapped().bytes += next->second.bytes;
            gaps.erase(next);
        }
        largest = std::max(largest, node.mapped().bytes);
        gaps.insert(std::move(node));
    }
};

// Only refills, operator headroom and direct allocations enter this directory.
// Serialize refills that can share a unit. A multi-unit request leaves less
// than one unit of tail, so another such request need not wait for publication.
class Chunks {
public:
    uintptr_t Take(size_t bytes, Kind kind, bool existingOnly = false)
    {
        // Neither a clock hook nor a provider callback may re-enter a refill
        // or wait for the one it is running inside. Cleanup can still Put().
        static thread_local bool inRefill = false;
        if (inRefill)
            return 0;
        struct RefillScope {
            RefillScope()
            {
                inRefill = true;
            }
            ~RefillScope()
            {
                inRefill = false;
            }
        } scope;
        if (largestGap.load(std::memory_order_acquire) < bytes && (existingOnly || BackingOff(bytes))) {
            return 0;
        }
        const bool shareable = !detail::IsMultiUnitBorrow(bytes);
        // The caller retains a reference through any failed map insertion.
        // It must be destroyed after lock, including during stack unwinding.
        std::shared_ptr<RemoteSpillBlock> block;
        std::unique_lock<std::mutex> lock(mutex);
        while (Accepting()) {
            if (auto address = Reuse(bytes, kind, false))
                return address;
            if (existingOnly)
                return Reuse(bytes, kind, true);
            if (!shareable || !acquiring)
                break;
            changed.wait(lock);
        }
        if (!Accepting())
            return 0;

        // No SDK calls, clock hooks or last block releases under the directory lock.
        if (shareable)
            acquiring = true;
        struct Complete {
            Chunks& self;
            std::unique_lock<std::mutex>& lock;
            bool shareable;
            ~Complete()
            {
                if (!shareable)
                    return;
                if (!lock.owns_lock())
                    lock.lock();
                self.acquiring = false;
                self.changed.notify_all();
            }
        } complete{*this, lock, shareable};
        const auto epoch = capacityReturns.load(std::memory_order_acquire);
        lock.unlock();
        const bool retryLater = BackingOff(bytes);
        if (!retryLater)
            block = AcquireOrdinaryLease(bytes);
        const int64_t now = (retryLater || block) ? 0 : GetRemoteLeaseCurrentNs();
        lock.lock();
        if (!Accepting())
            return 0;
        if (!block) {
            if (!retryLater) {
                // A return can race the failed request or publication of the
                // backoff. Only suppress retries while capacity is unchanged.
                failedEpoch.store(epoch, std::memory_order_relaxed);
                failedSize.store(bytes, std::memory_order_relaxed);
                retryAt.store(std::min(now, std::numeric_limits<int64_t>::max() - RetryNs) + RetryNs,
                              std::memory_order_release);
            }
            if (auto address = Reuse(bytes, kind, false))
                return address;
            return Reuse(bytes, kind, true);
        }
        return Insert(block, bytes, kind);
    }

    // Only extend into a free neighbour. A consumed slice may still be live
    // on a different thread, so it must never be moved or coalesced here.
    bool Extend(uintptr_t base, size_t bytes)
    {
        std::lock_guard<std::mutex> guard(mutex);
        const auto owner = Find(base);
        if (owner == chunks.end() || !Accepting())
            return false;
        auto& chunk = owner->second;
        const auto it = chunk.used.find(base - owner->first);
        if (it == chunk.used.end() || it->second.kind != Kind::OperatorHeadroom)
            return false;
        if (bytes <= it->second.bytes)
            return true;
        const auto extra = bytes - it->second.bytes;
        const auto gap = chunk.gaps.find(it->first + it->second.bytes);
        if (gap == chunk.gaps.end() || gap->second.bytes < extra)
            return false;
        chunk.UseGap(gap, extra);
        it->second.bytes = bytes;
        RefreshLargest();
        return true;
    }

    // Carve from the high end so the unconsumed headroom keeps its identity.
    // On metadata OOM the original range remains intact for the scope guard.
    uintptr_t Consume(uintptr_t base, size_t bytes)
    {
        std::lock_guard<std::mutex> guard(mutex);
        const auto owner = Find(base);
        if (owner == chunks.end() || !Accepting())
            return 0;
        auto& used = owner->second.used;
        auto it = used.find(base - owner->first);
        if (it == used.end() || it->second.kind != Kind::OperatorHeadroom || it->second.bytes < bytes)
            return 0;
        const size_t left = it->second.bytes - bytes;
        if (left == 0) {
            it->second.kind = Kind::Direct;
        } else {
            if (!used.emplace(it->first + left, Range{bytes, Kind::Direct}).second) {
                throw std::logic_error("Overlapping UB operator allocation");
            }
            it->second.bytes = left;
        }
        return base + left;
    }

    bool Put(uintptr_t address, Kind kind) noexcept
    {
        std::shared_ptr<RemoteSpillBlock> released;
        {
            std::lock_guard<std::mutex> guard(mutex);
            auto it = Find(address);
            if (it == chunks.end())
                return false;
            auto& chunk = it->second;
            auto range = chunk.used.find(address - it->first);
            // An interior or stale address inside an owned lease must never
            // reach jemalloc or decrement another allocation's counters.
            if (range == chunk.used.end() || range->second.kind != kind)
                return true;
            if (kind == Kind::Direct) {
                liveBytes.fetch_sub(range->second.bytes, std::memory_order_release);
            }
            if (chunk.used.size() > 1) {
                chunk.Put(range);
                if (chunk.largest > largestGap.load(std::memory_order_relaxed)) {
                    largestGap.store(chunk.largest, std::memory_order_release);
                }
                return true;
            }
            released = std::move(chunk.owner);
            addresses.Update(it->first, released->Capacity(), false);
            chunks.erase(it);
            RefreshLargest();
        }
        released.reset();
        // A failed request racing this return must not mask the newly available lease.
        detail::NotifyUbCapacityReturned();
        return true;
    }

    bool Owns(uintptr_t address)
    {
        std::lock_guard<std::mutex> guard(mutex);
        return Find(address) != chunks.end();
    }

    void ResetBackoff() noexcept
    {
        retryAt.store(0, std::memory_order_release);
    }

private:
    using Directory = std::map<uintptr_t, Chunk>;

    bool BackingOff(size_t bytes) const
    {
        const auto until = retryAt.load(std::memory_order_acquire);
        return until != 0 && bytes >= failedSize.load(std::memory_order_relaxed) &&
               failedEpoch.load(std::memory_order_relaxed) == capacityReturns.load(std::memory_order_acquire) &&
               GetRemoteLeaseCurrentNs() < until;
    }

    Directory::iterator Find(uintptr_t address)
    {
        auto next = chunks.upper_bound(address);
        if (next == chunks.begin())
            return chunks.end();
        auto it = std::prev(next);
        return address - it->first < it->second.owner->Capacity() ? it : chunks.end();
    }

    void RefreshLargest() noexcept
    {
        size_t largest = 0;
        for (const auto& entry : chunks)
            largest = std::max(largest, entry.second.largest);
        largestGap.store(largest, std::memory_order_release);
    }

    uintptr_t Reuse(size_t bytes, Kind kind, bool otherSizeClass)
    {
        if (largestGap.load(std::memory_order_relaxed) < bytes)
            return 0;
        for (auto& entry : chunks) {
            auto& chunk = entry.second;
            if ((chunk.dedicatedLarge != (bytes >= LargeThreshold)) != otherSizeClass)
                continue;
            if (auto address = chunk.Take(bytes, kind)) {
                RefreshLargest();
                return address;
            }
        }
        return 0;
    }

    uintptr_t Insert(const std::shared_ptr<RemoteSpillBlock>& block, size_t bytes, Kind kind)
    {
        const auto base = reinterpret_cast<uintptr_t>(block->Data());
        const auto capacity = block->Capacity();
        if (!base || base % Alignment != 0 || capacity < bytes ||
            capacity > std::numeric_limits<uintptr_t>::max() - base) {
            return 0;
        }
        auto next = chunks.lower_bound(base);
        if ((next != chunks.end() && next->first < base + capacity) ||
            (next != chunks.begin() && base - std::prev(next)->first < std::prev(next)->second.owner->Capacity())) {
            throw std::logic_error("Overlapping ordinary UB leases");
        }
        Chunk staged(block, bytes >= LargeThreshold);
        const auto address = staged.Take(bytes, kind);
        chunks.emplace_hint(next, base, std::move(staged));
        addresses.Update(base, capacity, true);
        RefreshLargest();
        ResetBackoff();
        return address;
    }

    std::mutex mutex;
    std::condition_variable changed;
    bool acquiring = false;
    std::atomic<uint64_t> failedEpoch{0};
    Directory chunks;
    std::atomic<size_t> largestGap{0};
    std::atomic<size_t> failedSize{0};
    std::atomic<int64_t> retryAt{0};
};

// The immutable base can be tested without a lock. An arena may outlive its
// lease in the allocating thread's cache. Never read a header after close.
struct Arena {
    struct Header {
        uintptr_t cookie;
        size_t bytes;
    };
    static_assert(sizeof(Header) <= Alignment);
    static constexpr uintptr_t Magic = 0x55424C4541534531ULL;
    enum class Result {
        Stale,
        Handled,
        Empty
    };

    explicit Arena(uintptr_t address) : base(address) {}

    bool Contains(uintptr_t address) const noexcept
    {
        return address >= base && address - base < ArenaBytes;
    }

    uintptr_t Take(size_t bytes)
    {
        std::lock_guard<std::mutex> guard(mutex);
        const auto total = bytes + Alignment;
        if (closed || retired || !Accepting() || total > ArenaBytes - used)
            return 0;
        const auto address = base + used + Alignment;
        const Header header{Magic ^ address, bytes};
        std::memcpy(reinterpret_cast<void*>(address - Alignment), &header, sizeof(header));
        used += total;
        ++active;
        idle = false;
        return address;
    }

    Result Free(uintptr_t address) noexcept
    {
        std::lock_guard<std::mutex> guard(mutex);
        if (closed)
            return Result::Stale;
        if (address - base < Alignment || address - base >= used || address % Alignment != 0) {
            return Result::Handled;
        }
        Header header{};
        auto* slot = reinterpret_cast<void*>(address - Alignment);
        std::memcpy(&header, slot, sizeof(header));
        if (header.cookie != (Magic ^ address) || !header.bytes || header.bytes > used - (address - base)) {
            return Result::Handled;
        }
        header.cookie = 0;
        std::memcpy(slot, &header, sizeof(header));
        liveBytes.fetch_sub(header.bytes, std::memory_order_release);
        if (address + header.bytes == base + used) {
            used -= header.bytes + Alignment;
        }
        --active;
        if (active == 0)
            used = 0;
        return Empty() ? Result::Empty : Result::Handled;
    }

    bool Empty() const noexcept
    {
        return active == 0;
    }

    const uintptr_t base;
    std::mutex mutex;
    size_t used = 0;
    size_t active = 0;
    int64_t idleSince = 0;
    bool idle = false;
    bool retired = false;
    bool closed = false;
};

// Cross-thread frees look up only the two possible base pages. The shard lock
// protects the index, never an arena or the chunk directory. Holding a shared_ptr
// during lookup prevents ABA even if a new mapping reuses the same address.
class ArenaIndex {
public:
    void Insert(const std::shared_ptr<Arena>& arena)
    {
        auto& shard = ShardFor(arena->base);
        std::lock_guard<std::mutex> guard(shard.mutex);
        if (!shard.arenas.emplace(arena->base, arena).second) {
            throw std::logic_error("Duplicate ordinary arena base");
        }
    }

    std::shared_ptr<Arena> Find(uintptr_t address)
    {
        for (size_t i = 0; i < 2; ++i) {
            auto& shard = ShardFor(address - i * ArenaBytes);
            std::lock_guard<std::mutex> guard(shard.mutex);
            auto it = shard.arenas.upper_bound(address);
            if (it != shard.arenas.begin() && (--it)->second->Contains(address))
                return it->second;
        }
        return {};
    }

    bool Erase(const Arena& arena) noexcept
    {
        auto& shard = ShardFor(arena.base);
        std::lock_guard<std::mutex> guard(shard.mutex);
        auto it = shard.arenas.find(arena.base);
        if (it == shard.arenas.end() || it->second.get() != &arena)
            return false;
        shard.arenas.erase(it);
        return true;
    }

    template <typename Visitor>
    void Visit(Visitor visit)
    {
        for (auto& shard : shards) {
            uintptr_t next = 0;
            bool more = true;
            while (more) {
                std::shared_ptr<Arena> arena;
                {
                    std::lock_guard<std::mutex> guard(shard.mutex);
                    auto it = shard.arenas.lower_bound(next);
                    if (it == shard.arenas.end()) {
                        more = false;
                    } else {
                        arena = it->second;
                        next = it->first + 1;
                    }
                }
                if (arena)
                    visit(*arena);
            }
        }
    }

private:
    struct Shard {
        std::mutex mutex;
        std::map<uintptr_t, std::shared_ptr<Arena>> arenas;
    };
    std::array<Shard, 64> shards;
    Shard& ShardFor(uintptr_t address)
    {
        return shards[(address / ArenaBytes) % shards.size()];
    }
};

// Process lifetime matches RemoteSpillPool. Merely freeing local memory, querying
// stats or configuring zero must not construct this object or install a hook.
struct AllocatorState {
    Chunks chunks;
    ArenaIndex index;
};

AllocatorState& State()
{
    static auto* state = new AllocatorState;
    return *state;
}

void ReturnArena(const Arena& arena) noexcept
{
    if (State().index.Erase(arena)) {
        State().chunks.Put(arena.base, Kind::Arena);
    }
}

void FinishArena(std::shared_ptr<Arena> arena, bool retire) noexcept
{
    if (!arena)
        return;
    // The clock may be a reentrant test callback. Sample without any allocator
    // locks and recheck the state afterwards, including a concurrent refill.
    int64_t now = 0;
    bool immediate = retire || !Accepting();
    if (!immediate) {
        try {
            now = GetRemoteLeaseCurrentNs();
        } catch (...) {
            immediate = true; // Free cannot throw if a diagnostic hook fails.
        }
    }
    {
        std::lock_guard<std::mutex> guard(arena->mutex);
        if (arena->closed)
            return;
        if (retire)
            arena->retired = true;
        if (!arena->Empty())
            return;
        if (!arena->retired && !immediate) {
            if (!arena->idle) {
                arena->idleSince = now;
                arena->idle = true;
            }
            return;
        }
        arena->closed = true;
    }
    ReturnArena(*arena);
}

struct ThreadState;
// Trivial TLS remains usable by destructors running after ThreadState. Free
// never initializes a new ThreadState or dereferences a destroyed one.
thread_local ThreadState* current = nullptr;
thread_local bool exiting = false;

struct ThreadState {
    std::shared_ptr<Arena> arena;
    ThreadState()
    {
        current = this;
    }
    ~ThreadState() noexcept
    {
        current = nullptr;
        exiting = true;
        FinishArena(std::move(arena), true);
    }

    uintptr_t Take(size_t bytes)
    {
        if (bytes > SmallLimit)
            return State().chunks.Take(bytes, Kind::Direct);

        if (arena) {
            if (auto address = arena->Take(bytes))
                return address;
        }
        auto& state = State();
        const auto base = state.chunks.Take(ArenaBytes, Kind::Arena);
        if (!base) {
            // A smaller hole may be the last available storage at the hard
            // boundary. Keep the current arena for subsequent LIFO frees.
            return state.chunks.Take(bytes, Kind::Direct, true);
        }
        std::shared_ptr<Arena> next;
        uintptr_t result = 0;
        try {
            next = std::make_shared<Arena>(base);
            result = next->Take(bytes);
            if (result)
                state.index.Insert(next);
        } catch (...) {
            state.chunks.Put(base, Kind::Arena);
            throw;
        }
        if (!result) {
            state.chunks.Put(base, Kind::Arena);
            return 0;
        }
        FinishArena(std::exchange(arena, std::move(next)), true);
        return result;
    }
};

void* FinalizeBorrowed(uintptr_t address, size_t size, size_t aligned, bool zeroFill) noexcept
{
    auto* ptr = reinterpret_cast<void*>(address);
    if (zeroFill)
        std::memset(ptr, 0, size);
    RecordAllocation(aligned);
    return ptr;
}

ThreadState& Local()
{
    thread_local ThreadState state;
    return state;
}
} // namespace

void detail::PrepareOrdinaryAllocator()
{
    State().chunks.ResetBackoff();
}

void detail::NotifyUbCapacityReturned() noexcept
{
    capacityReturns.fetch_add(1, std::memory_order_release);
}

bool detail::IsOrdinaryAllocation(const void* address)
{
    // A live suballocation (including an arena slice) pins its entire lease.
    // The page filter alone can collide with unrelated local allocations.
    const auto ptr = reinterpret_cast<uintptr_t>(address);
    return ptr && addresses.MayContain(ptr) && State().chunks.Owns(ptr);
}

void detail::PublishOrdinaryLimit(uint64_t limit) noexcept
{
    RegisterOrdinaryIdleCleanupHook(limit ? &ReleaseIdleOrdinaryThreadArenas : nullptr);
    ordinaryLimit.store(limit, std::memory_order_release);
}

uint64_t GetOrdinaryRemoteLimit()
{
    return ordinaryLimit.load(std::memory_order_acquire);
}

bool OperatorUbReservation::reserve(size_t size)
{
    const auto bytes = Align(size);
    if (!bytes || exiting || bytes > GetOrdinaryRemoteLimit() || !Accepting())
        return false;
    if (remaining_ >= bytes)
        return true;
    if (base_ && State().chunks.Extend(base_, bytes)) {
        remaining_ = bytes;
        return true;
    }
    const auto next = State().chunks.Take(bytes, Kind::OperatorHeadroom);
    if (!next)
        return false;
    release();
    base_ = next;
    remaining_ = bytes;
    return true;
}

void OperatorUbReservation::release() noexcept
{
    remaining_ = 0;
    if (base_)
        State().chunks.Put(std::exchange(base_, 0), Kind::OperatorHeadroom);
}

void* OperatorUbReservation::allocate(size_t size, bool zeroFill)
{
    const auto bytes = Align(size);
    if (!bytes || exiting || !Accepting())
        return nullptr;
    if (bytes > remaining_ && (!base_ || !State().chunks.Extend(base_, bytes))) {
        return TryBorrowOrdinaryRemote(size, zeroFill);
    }
    remaining_ = std::max(remaining_, bytes);
    const auto address = State().chunks.Consume(base_, bytes);
    if (!address)
        return nullptr;
    remaining_ -= bytes;
    if (!remaining_)
        base_ = 0;
    return FinalizeBorrowed(address, size, bytes, zeroFill);
}

void* TryBorrowOrdinaryRemote(size_t size, bool zeroFill)
{
    const auto bytes = Align(size);
    if (!bytes || exiting || bytes > GetOrdinaryRemoteLimit() || !Accepting())
        return nullptr;
    const auto address = Local().Take(bytes);
    return address ? FinalizeBorrowed(address, size, bytes, zeroFill) : nullptr;
}

bool FreeOrdinaryRemote(void* address) noexcept
{
    if (!address || liveBytes.load(std::memory_order_acquire) == 0)
        return false;
    const auto ptr = reinterpret_cast<uintptr_t>(address);
    if (!addresses.MayContain(ptr))
        return false;

    auto tryArena = [ptr](const std::shared_ptr<Arena>& arena) noexcept {
        const auto result = arena->Free(ptr);
        if (result == Arena::Result::Empty)
            FinishArena(arena, false);
        return result != Arena::Result::Stale;
    };
    if (current && current->arena && current->arena->Contains(ptr) && tryArena(current->arena))
        return true;
    if (auto arena = State().index.Find(ptr); arena && tryArena(arena))
        return true;
    return State().chunks.Put(ptr, Kind::Direct);
}

uint64_t GetOrdinaryRemoteLiveBytes()
{
    return liveBytes.load(std::memory_order_acquire);
}

uint64_t GetOrdinaryRemotePeakLiveBytes()
{
    return peakBytes.load(std::memory_order_relaxed);
}

void ReleaseIdleOrdinaryThreadArenas(uint64_t maxIdleMs)
{
    if (!GetOrdinaryRemoteLimit())
        return;
    const auto now = maxIdleMs ? GetRemoteLeaseCurrentNs() : 0;
    State().index.Visit([=](Arena& arena) {
        {
            std::lock_guard<std::mutex> guard(arena.mutex);
            if (arena.closed || !arena.Empty())
                return;
            if (maxIdleMs && !arena.retired) {
                if (!arena.idle || now < arena.idleSince)
                    return;
                const auto elapsedNs = static_cast<uint64_t>(now) - static_cast<uint64_t>(arena.idleSince);
                if (elapsedNs / 1000000 < maxIdleMs)
                    return;
            }
            arena.closed = true;
        }
        ReturnArena(arena);
    });
}

void ResetOrdinaryRemoteStatsForTest()
{
    ReleaseIdleOrdinaryThreadArenas(0);
    peakBytes.store(GetOrdinaryRemoteLiveBytes(), std::memory_order_relaxed);
    if (GetOrdinaryRemoteLimit())
        State().chunks.ResetBackoff();
}

bool MayOrdinaryRemoteContainAddressForTest(void* address)
{
    return address && addresses.MayContain(reinterpret_cast<uintptr_t>(address));
}
} // namespace omniruntime::mem
