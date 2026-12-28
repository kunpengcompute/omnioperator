#include "shared_memory.h"
#include <sys/mman.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <exception>
#include <limits>
#include <map>
#include <random>
#include <stdexcept>
#include <utility>
#include "remote_spill_memory.h"
#include "ub_dynamic_shmem_provider.h"
#ifdef ENABLE_REMOTE_MEMORY
#include "ub_sdk.h"
#endif

namespace omniruntime::mem {
namespace {
// New NC objects use a reserved prefix plus the usual UUID. UBSM lookup exposes
// size but not cache mode. The entire name travels in the existing descriptor.
constexpr char NonCachePrefix[] = "nc-bhj-";
constexpr size_t PrefixLength = sizeof(NonCachePrefix) - 1;
constexpr size_t UuidLength = 36;
std::string NewObjectId()
{
    static constexpr char digits[] = "0123456789abcdef";
    std::random_device random;
    std::string id(UuidLength, '-');
    for (size_t i = 0; i < id.size(); ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23)
            continue;
        id[i] = digits[random() & 15];
    }
    id[14] = '4';
    id[19] = digits[8 | (random() & 3)];
    return id;
}

enum class MappingMode {
    Cache,
    NonCacheWriter,
    NonCacheReader
};

struct Record {
    std::shared_ptr<SharedMemoryMapping> mapping;
    bool creator;
    bool cleanupPending = false;
    MappingMode mode = MappingMode::Cache;
    int currentProtection = PROT_NONE;
    uint64_t chargedBytes = 0; // Only creators admitted under the unified budget pay.
};

// Session entry and budget changes take the pool lock. Do both outside this
// lock, including during exception unwinding. The registry outlives SDK users.
std::mutex& RegistryMutex()
{
    static auto* mutex = new std::mutex;
    return *mutex;
}

using Registry = std::map<std::string, Record>;
Registry& Records()
{
    static auto* records = new Registry;
    return *records;
}

// Finalization can call HasSharedMemoryObjects while holding the pool lock.
// Publish the first entry before its SDK call and erase only after the last
// SDK operation. A failed unmap or delete remains visible to finalization.
static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<bool> hasObjects{false};

Registry::iterator InsertLocked(const std::string& name, Record record)
{
    auto inserted = Records().emplace(name, std::move(record));
    if (!inserted.second)
        throw std::runtime_error("Shared-memory name collision");
    hasObjects.store(true, std::memory_order_release);
    return inserted.first;
}

void EraseLocked(Registry::iterator it)
{
    Records().erase(it);
    if (Records().empty())
        hasObjects.store(false, std::memory_order_release);
}

// Declare before the registry guard. On failure this returns an uncommitted
// reservation. On successful deletion it returns the removed records' charges.
struct DeferredRelease {
    DeferredRelease() = default;
    DeferredRelease(const DeferredRelease&) = delete;
    DeferredRelease& operator=(const DeferredRelease&) = delete;
    ~DeferredRelease() noexcept
    {
        if (bytes != 0)
            ReleaseUbBroadcastBytes(bytes);
    }
    uint64_t bytes = 0;
};

SharedMemoryTestHooks& ShmTestHooks()
{
    static auto* hooks = new SharedMemoryTestHooks();
    return *hooks;
}

void Check(int status, const char* operation)
{
    if (status != 0) {
        throw SharedMemoryUnavailable(std::string(operation) + " failed, SDK status=" + std::to_string(status));
    }
}

bool pmdDisabled = false; // guarded by RegistryMutex

void LogPmdFallbackOnce(const char* stage) noexcept
{
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true, std::memory_order_relaxed)) {
        std::fprintf(stderr,
                     "[OmniOperator][shared_memory] UBSM_FLAG_MMAP_HUGETLB_PMD %s, "
                     "falling back to UBSM_FLAG_MEM_ANONYMOUS\n",
                     stage);
    }
}
} // namespace

bool HasSharedMemoryObjects()
{
    return hasObjects.load(std::memory_order_acquire);
}

static size_t GetSharedMemorySizeLocked(const std::string& name)
{
    auto record = Records().find(name);
    if (record != Records().end())
        return record->second.mapping->bytes;
    if (auto& fn = ShmTestHooks().lookupFn) {
        size_t sz = 0;
        Check(fn(name.c_str(), &sz), "shared-memory lookup");
        return sz;
    }
#ifdef ENABLE_REMOTE_MEMORY
    ubsmem_shmem_info_t info{};
    Check(detail::UbSdk().shmem_lookup(name.c_str(), &info), "shared-memory lookup");
    return info.size;
#else
    return 0;
#endif
}

size_t GetSharedMemorySize(const std::string& name)
{
    ScopedRemoteSdkSessionOp sessionOp;
    std::lock_guard<std::mutex> guard(RegistryMutex());
    return GetSharedMemorySizeLocked(name);
}

static std::shared_ptr<SharedMemoryMapping> MapObjectLocked(const std::string& name, size_t expectedBytes,
                                                            bool publishedDescriptor, bool* sdkMapRejected = nullptr)
{
    if (name.empty())
        throw std::invalid_argument("Empty shared-memory name");
    auto existing = Records().find(name);
    if (existing != Records().end() && (existing->second.cleanupPending || !existing->second.mapping->usable)) {
        throw std::runtime_error("Shared mapping is quarantined pending cleanup");
    }
    const bool nonCache = name.size() == PrefixLength + UuidLength &&
                          name.compare(0, PrefixLength, NonCachePrefix) == 0;
    const bool exactLength = publishedDescriptor;
    if (exactLength && (expectedBytes == 0 || SharedMemoryAllocationSize(expectedBytes) != expectedBytes)) {
        throw std::invalid_argument("Invalid descriptor mapping length");
    }
    // On a new node, the first SDK map imports the object. Lookup can return
    // NOT_FOUND until then. The SDK rejects maps of anything but the whole object.
    const auto bytes = exactLength && existing == Records().end() ? expectedBytes : GetSharedMemorySizeLocked(name);
    if (bytes == 0 || (exactLength ? expectedBytes != bytes : expectedBytes > bytes)) {
        throw std::invalid_argument("Invalid shared-memory length");
    }
    if (existing != Records().end() && existing->second.mapping->address != nullptr) {
        return existing->second.mapping;
    }
    auto mapping = existing == Records().end() ? std::make_shared<SharedMemoryMapping>() : existing->second.mapping;
    mapping->bytes = bytes;
    // Allocate registry metadata before mapping the resource.
    if (existing == Records().end()) {
        const auto mode = nonCache ? MappingMode::NonCacheReader : MappingMode::Cache;
        existing = InsertLocked(name, Record{mapping, false, false, mode, PROT_NONE});
    }
    void* address = nullptr;
    int protection = PROT_NONE;
    if (existing->second.mode == MappingMode::NonCacheWriter)
        protection = PROT_READ | PROT_WRITE;
    if (existing->second.mode == MappingMode::NonCacheReader)
        protection = PROT_READ;
    try {
        int status;
        if (auto& fn = ShmTestHooks().mapFn) {
            status = fn(name.c_str(), bytes, protection, &address);
        } else {
#ifdef ENABLE_REMOTE_MEMORY
            status = detail::UbSdk().shmem_map(nullptr, bytes, protection, MAP_SHARED, name.c_str(), 0, &address);
#else
            throw std::runtime_error("Native build has no UB shared-memory mapping support");
#endif
        }
        if (status != 0 || address == nullptr || address == MAP_FAILED) {
            if (sdkMapRejected)
                *sdkMapRejected = true;
            throw SharedMemoryUnavailable("Shared-memory map failed, SDK status=" + std::to_string(status));
        }
        mapping->address = static_cast<uint8_t*>(address);
        existing->second.currentProtection = protection;
    } catch (...) {
        if (address && address != MAP_FAILED) {
            // A failing hook may already have handed us a mapping. Keep it
            // quarantined until cleanup confirms that it has been unmapped.
            mapping->address = static_cast<uint8_t*>(address);
            mapping->usable = false;
        } else if (!existing->second.creator) {
            EraseLocked(existing);
        }
        throw;
    }
    return mapping;
}

static std::shared_ptr<SharedMemoryMapping> MapObject(const std::string& name, size_t expectedBytes,
                                                      bool publishedDescriptor)
{
    if (name.empty())
        throw std::invalid_argument("Empty shared-memory name");
    ScopedRemoteSdkSessionOp sessionOp;
    std::lock_guard<std::mutex> guard(RegistryMutex());
    return MapObjectLocked(name, expectedBytes, publishedDescriptor);
}

std::shared_ptr<SharedMemoryMapping> MapSharedMemory(const std::string& name, size_t expectedBytes)
{
    return MapObject(name, expectedBytes, false);
}
std::shared_ptr<SharedMemoryMapping> MapPublishedSharedMemory(const std::string& name, size_t mappedBytes)
{
    return MapObject(name, mappedBytes, true);
}

size_t SharedMemoryAllocationSize(size_t bytes)
{
    constexpr size_t BlockSize = 128ULL << 20;
    if (bytes == 0 || bytes > std::numeric_limits<size_t>::max() - (BlockSize - 1)) {
        throw std::invalid_argument("Invalid shared-memory allocation size");
    }
    return (bytes + BlockSize - 1) / BlockSize * BlockSize;
}

// Cleanup must also work while the session is draining. An existing record
// itself prevents finalization until all SDK calls against it have completed.
static int UnmapAddressLocked(SharedMemoryMapping& mapping)
{
    mapping.usable = false; // also quarantine on exceptions
    if (auto& fn = ShmTestHooks().unmapFn)
        return fn(mapping.address, mapping.bytes);
#ifdef ENABLE_REMOTE_MEMORY
    return detail::UbSdk().shmem_unmap(mapping.address, mapping.bytes);
#else
    return 0;
#endif
}

static bool UnmapLocked(Registry::iterator record)
{
    auto& mapping = record->second.mapping;
    if (mapping.use_count() != 1)
        return false;
    if (mapping->address != nullptr) {
        if (UnmapAddressLocked(*mapping) != 0)
            return false;
        mapping->address = nullptr;
        mapping->usable = true;
        record->second.currentProtection = PROT_NONE;
    }
    if (!record->second.creator)
        EraseLocked(record);
    return true;
}

static bool DeleteCreatorLocked(Registry::iterator record, DeferredRelease& refund)
{
    if (!record->second.creator || !UnmapLocked(record))
        return false;
    // A delete with an uncertain outcome must not let another reader remap.
    record->second.mapping->usable = false;
    const char* name = record->first.c_str();
    int rc = 0;
    if (auto& fn = ShmTestHooks().deallocateFn) {
        rc = fn(name);
    } else {
#ifdef ENABLE_REMOTE_MEMORY
        rc = detail::UbSdk().shmem_deallocate(name);
#endif
    }
    if (rc != 0 && rc != kUbShmemErrNotFound)
        return false;
    refund.bytes += record->second.chargedBytes;
    EraseLocked(record);
    return true;
}

static bool DeleteUnpublishedLocked(Registry::iterator record, DeferredRelease& refund)
{
    record->second.cleanupPending = true;
    try {
        return DeleteCreatorLocked(record, refund);
    } catch (...) {
        // JNI distinguishes pending cleanup from a recoverable publication failure.
        std::throw_with_nested(
            SharedMemoryCleanupError("Unpublished shared-memory cleanup pending name=" + record->first));
    }
}

static bool TryPmdLocked(MappingMode mode)
{
    if (mode != MappingMode::Cache || pmdDisabled)
        return false;
    if (ShmTestHooks().allocateFn)
        return ShmTestHooks().tryPmd;
#if defined(ENABLE_REMOTE_MEMORY) && defined(UBSM_FLAG_MMAP_HUGETLB_PMD)
    return true;
#else
    return false;
#endif
}

static int AllocatePhysicalLocked(const std::string& name, size_t bytes, MappingMode mode, bool pmd)
{
    if (auto& fn = ShmTestHooks().allocateFn)
        return fn(name.c_str(), bytes, pmd);
#ifdef ENABLE_REMOTE_MEMORY
    uint64_t flags = UBSM_FLAG_MEM_ANONYMOUS;
    if (mode == MappingMode::NonCacheWriter) {
#if defined(UBSM_FLAG_NONCACHE) && defined(UBSM_FLAG_WR_DELAY_COMP)
        flags |= UBSM_FLAG_NONCACHE | UBSM_FLAG_WR_DELAY_COMP;
#else
        throw std::runtime_error("SDK headers lack non-cache shared memory with write completion");
#endif
    }
#ifdef UBSM_FLAG_MMAP_HUGETLB_PMD
    if (pmd)
        flags |= UBSM_FLAG_MMAP_HUGETLB_PMD;
#endif
    return detail::UbSdk().shmem_allocate("default", name.c_str(), bytes, 0600, flags);
#else
    (void)mode;
    return 0; // Legacy OFF mocks supply the mapping on first access.
#endif
}

static std::string AllocateObject(size_t bytes, MappingMode mode)
{
    bytes = SharedMemoryAllocationSize(bytes);
    DeferredRelease reservation;
    reservation.bytes = ReserveUbBroadcastBytes(bytes);
    ScopedRemoteSdkSessionOp sessionOp;
    std::lock_guard<std::mutex> guard(RegistryMutex());
    bool pmd = TryPmdLocked(mode);
    const char* fallback = nullptr;
    for (int attempt = 0; attempt < 2; ++attempt) {
        auto name = NewObjectId();
        if (mode == MappingMode::NonCacheWriter)
            name.insert(0, NonCachePrefix);
        // Stage all registry metadata before creating anything in the SDK.
        auto record = InsertLocked(name, Record{std::make_shared<SharedMemoryMapping>(), true, false, mode});
        record->second.mapping->bytes = bytes;
        int status;
        try {
            status = AllocatePhysicalLocked(name, bytes, mode, pmd);
        } catch (...) {
            EraseLocked(record);
            throw;
        }
        if (status != 0) {
            EraseLocked(record);
            if (!pmd)
                Check(status, "shared-memory allocation");
            pmd = false;
            fallback = "allocate failed";
            continue;
        }

        record->second.chargedBytes = std::exchange(reservation.bytes, 0);
        bool sdkMapRejected = false;
        try {
#ifndef ENABLE_REMOTE_MEMORY
            if (!ShmTestHooks().allocateFn)
                return name;
#endif
            MapObjectLocked(name, 0, false, &sdkMapRejected);
        } catch (...) {
            // Only a confirmed deletion can transfer this same reservation to
            // a retry. Otherwise the unpublished record owns both debt and name.
            if (!DeleteUnpublishedLocked(record, reservation)) {
                throw SharedMemoryCleanupError("Unpublished shared-memory cleanup pending name=" + name);
            }
            if (!pmd || !sdkMapRejected)
                throw;
            pmd = false;
            fallback = "map failed";
            continue;
        }
        if (fallback) {
            pmdDisabled = true;
            LogPmdFallbackOnce(fallback);
        }
        return name;
    }
    throw std::logic_error("Unexpected shared-memory allocation fallback exhaustion");
}

std::string AllocateSharedMemory(size_t bytes)
{
    return AllocateObject(bytes, MappingMode::Cache);
}
std::string AllocateNonCacheSharedMemory(size_t bytes)
{
    return AllocateObject(bytes, MappingMode::NonCacheWriter);
}

void SealNonCacheSharedMemory(const std::string& name)
{
    ScopedRemoteSdkSessionOp sessionOp;
    std::lock_guard<std::mutex> guard(RegistryMutex());
    auto record = Records().find(name);
    if (record == Records().end() || !record->second.creator || record->second.cleanupPending ||
        record->second.mode != MappingMode::NonCacheWriter) {
        throw std::logic_error("Only an unpublished non-cache BHJ writer can seal its mapping");
    }
    auto& mapping = *record->second.mapping;
    if (!mapping.usable || !mapping.address || mapping.directViews != 0) {
        throw std::logic_error("Cannot seal an unavailable or pinned BHJ mapping");
    }
#ifndef ENABLE_REMOTE_MEMORY
    if (!ShmTestHooks().unmapFn || !ShmTestHooks().mapFn) {
        throw std::runtime_error("Native build has no UB shared-memory support");
    }
#endif
    // Complete stores to the non-relayed NC segment before publishing its name.
#if defined(__aarch64__)
    asm volatile("dsb sy" ::: "memory");
#else
    std::atomic_thread_fence(std::memory_order_seq_cst);
#endif
    Check(UnmapAddressLocked(mapping), "non-cache shared-memory writer unmap");
    mapping.address = nullptr;
    mapping.usable = true;
    record->second.currentProtection = PROT_NONE;
    record->second.mode = MappingMode::NonCacheReader;
    // The SDK permits one mapping per object per process. Keep a read-only
    // mapping alive for the driver and any subsequent in-process readers.
    MapObjectLocked(name, 0, false);
}

static std::shared_ptr<void> PinViewLocked(const std::shared_ptr<SharedMemoryMapping>& mapping)
{
    if (!mapping || !mapping->usable || !mapping->address) {
        throw std::invalid_argument("Unavailable shared-memory mapping");
    }
    struct Pin {
        std::shared_ptr<SharedMemoryMapping> mapping;
        explicit Pin(std::shared_ptr<SharedMemoryMapping> value) : mapping(std::move(value))
        {
            ++mapping->directViews;
        }
        ~Pin()
        {
            std::lock_guard<std::mutex> lock(RegistryMutex());
            --mapping->directViews;
        }
    };
    return std::make_shared<Pin>(mapping);
}

std::shared_ptr<void> PinSharedMemoryView(const std::shared_ptr<SharedMemoryMapping>& mapping)
{
    std::lock_guard<std::mutex> guard(RegistryMutex());
    return PinViewLocked(mapping);
}

static bool SetSharedMemoryAccessLocked(const std::string& name, int protection);

std::shared_ptr<void> PinSharedMemoryForRead(const std::string& name,
                                             const std::shared_ptr<SharedMemoryMapping>& mapping)
{
    if (!mapping) {
        throw std::invalid_argument("Null shared-memory mapping");
    }
    std::lock_guard<std::mutex> access(mapping->access);
    ScopedRemoteSdkSessionOp sessionOp;
    std::lock_guard<std::mutex> control(RegistryMutex());
    auto record = Records().find(name);
    if (record == Records().end() || record->second.mapping != mapping || record->second.cleanupPending) {
        throw std::invalid_argument("Shared-memory mapping does not match a live object");
    }
    // In CC mode (snoop disabled), keep the node's local CPU cache warm across repeated
    // read-only pins once PROT_READ ownership has been established for this process.
    const bool reuseCacheReadMapping = record->second.mode == MappingMode::Cache && mapping->usable &&
                                       mapping->address != nullptr && record->second.currentProtection == PROT_READ;
    if (!reuseCacheReadMapping && !SetSharedMemoryAccessLocked(name, PROT_READ)) {
        throw SharedMemoryUnavailable("Shared-memory ownership change failed");
    }
    return PinViewLocked(mapping);
}

static bool SetSharedMemoryAccessLocked(const std::string& name, int protection)
{
    auto mapping = MapObjectLocked(name, 0, false);
    if (mapping->directViews != 0 && protection != PROT_READ)
        return false;
    auto& record = Records().at(name);
    if (auto& fn = ShmTestHooks().setOwnershipFn) {
        if (fn(name.c_str(), mapping->address, mapping->bytes, protection) != 0)
            return false;
    } else {
#ifdef ENABLE_REMOTE_MEMORY
        if (record.mode == MappingMode::NonCacheReader) {
            if (protection != PROT_READ)
                return false;
        } else if (record.mode == MappingMode::NonCacheWriter) {
            if (protection != (PROT_READ | PROT_WRITE))
                return false;
        } else if (detail::UbSdk().shmem_set_ownership(name.c_str(), mapping->address, mapping->bytes, protection) !=
                   0) {
            return false;
        }
#else
        return false;
#endif
    }
    record.currentProtection = protection;
    return true;
}

bool SetSharedMemoryAccess(const std::string& name, int protection)
{
    ScopedRemoteSdkSessionOp sessionOp;
    std::lock_guard<std::mutex> guard(RegistryMutex());
    return SetSharedMemoryAccessLocked(name, protection);
}

bool UnmapSharedMemory(const std::string& name)
{
    std::lock_guard<std::mutex> guard(RegistryMutex());
    auto record = Records().find(name);
    return record == Records().end() || UnmapLocked(record);
}

bool UnmapAllSharedMemory()
{
    std::lock_guard<std::mutex> guard(RegistryMutex());
    bool success = true;
    for (auto it = Records().begin(); it != Records().end();) {
        auto current = it++;
        if (!UnmapLocked(current))
            success = false;
    }
    return success;
}

bool ReleaseSharedMemory(const std::string& name)
{
    DeferredRelease refund;
    std::lock_guard<std::mutex> guard(RegistryMutex());
    auto record = Records().find(name);
    return record != Records().end() && DeleteCreatorLocked(record, refund);
}

bool ReleaseUnpublishedSharedMemory(const std::string& name)
{
    if (name.empty())
        throw std::invalid_argument("Empty unpublished shared-memory name");
    DeferredRelease refund;
    std::lock_guard<std::mutex> guard(RegistryMutex());
    auto record = Records().find(name);
    if (record == Records().end())
        return true; // Repeat/late cleanup after successful deletion.
    if (!record->second.creator)
        throw std::invalid_argument("Cannot delete a consumer shared-memory mapping");
    return DeleteUnpublishedLocked(record, refund);
}

void CleanupUnpublishedSharedMemory(const std::string& name)
{
    if (ReleaseUnpublishedSharedMemory(name))
        return;
    std::string message = "Unpublished shared-memory cleanup pending name=" + name;
    if (auto original = std::current_exception()) {
        try {
            std::rethrow_exception(original);
        } catch (const std::exception& failure) {
            message += "; original=";
            message += failure.what();
        } catch (...) {
            message += "; original=non-standard exception";
        }
    }
    std::fprintf(stderr, "shared-memory: %s\n", message.c_str());
    throw SharedMemoryCleanupError(message);
}

size_t PendingSharedMemoryCleanupBytes()
{
    std::lock_guard<std::mutex> guard(RegistryMutex());
    size_t bytes = 0;
    for (const auto& record : Records()) {
        if (record.second.cleanupPending) {
            if (record.second.mapping->bytes > std::numeric_limits<size_t>::max() - bytes) {
                throw std::overflow_error("Pending shared-memory cleanup bytes overflow");
            }
            bytes += record.second.mapping->bytes;
        }
    }
    return bytes;
}

bool RetryPendingSharedMemoryCleanup()
{
    if (!HasSharedMemoryObjects())
        return true;
    DeferredRelease refund;
    std::lock_guard<std::mutex> guard(RegistryMutex());
    bool complete = true;
    for (auto it = Records().begin(); it != Records().end();) {
        auto current = it++;
        if (current->second.cleanupPending) {
            // Release can erase current; do not retain a mapping shared_ptr here.
            if (!DeleteCreatorLocked(current, refund))
                complete = false;
        }
    }
    return complete;
}

std::vector<std::string> RemoteMemoryTopology()
{
    ScopedRemoteSdkSessionOp sessionOp;
    std::vector<std::string> hosts;
#ifdef ENABLE_REMOTE_MEMORY
    ubsmem_regions_t regions{};
    Check(detail::UbSdk().lookup_regions(&regions), "shared-memory regions");
    for (int region = 0; region < regions.num; ++region) {
        for (int host = 0; host < regions.region[region].host_num; ++host) {
            hosts.emplace_back(regions.region[region].hosts[host].host_name);
        }
    }
#endif
    std::sort(hosts.begin(), hosts.end());
    hosts.erase(std::unique(hosts.begin(), hosts.end()), hosts.end());
    return hosts;
}

void SetSharedMemoryTestHooksForTest(SharedMemoryTestHooks hooks)
{
    std::lock_guard<std::mutex> guard(RegistryMutex());
    std::swap(ShmTestHooks(), hooks);
}

void RegisterSharedMemoryForTest(const std::string& name, std::shared_ptr<SharedMemoryMapping> mapping, bool creator,
                                 bool nonCache)
{
    std::lock_guard<std::mutex> guard(RegistryMutex());
    const auto mode = nonCache ? (creator ? MappingMode::NonCacheWriter : MappingMode::NonCacheReader) :
                                 MappingMode::Cache;
    int initialProtection = PROT_NONE;
    if (mapping && mapping->address != nullptr) {
        if (mode == MappingMode::NonCacheWriter)
            initialProtection = PROT_READ | PROT_WRITE;
        if (mode == MappingMode::NonCacheReader)
            initialProtection = PROT_READ;
    }
    InsertLocked(name, Record{std::move(mapping), creator, false, mode, initialProtection});
}

void ResetSharedMemoryForTest()
{
    DeferredRelease refund;
    Registry old;
    SharedMemoryTestHooks hooks;
    std::lock_guard<std::mutex> guard(RegistryMutex());
    old.swap(Records());
    hasObjects.store(false, std::memory_order_release);
    for (const auto& item : old)
        refund.bytes += item.second.chargedBytes;
    std::swap(ShmTestHooks(), hooks);
    pmdDisabled = false;
}
} // namespace omniruntime::mem
