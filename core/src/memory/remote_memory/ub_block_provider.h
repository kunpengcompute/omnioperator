#ifndef OMNI_RUNTIME_UB_BLOCK_PROVIDER_H
#define OMNI_RUNTIME_UB_BLOCK_PROVIDER_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>

namespace omniruntime::mem {

// Physical block backend used by RemoteSpillPool.
// Legacy UB 1.9 Lease mode has been removed; DynamicShmem is the sole backend.
enum class UbBlockBackendMode : uint8_t {
    DynamicShmem = 1,
};

// Category is carried from admission through rollback and deferred deletion.
enum class UbBlockCategory : uint8_t {
    Direct,
    Ordinary
};

// Physical placement and allocation tier of an acquired block.
// LocalOsMmap is retained for source/ABI compatibility only: the os_mmap path is
// disabled and any request for it is normalized to LocalUbShmem at runtime.
enum class UbBlockLocality : uint8_t {
    LocalOsMmap = 0,
    LocalUbShmem = 1,
    RemoteUbShmem = 2,
};

// Local-First tier strategy for DynamicShmemBlockProvider:
// - OsMmap: DEPRECATED and disabled; automatically normalized to UbLocal at runtime.
// - UbLocal: Form II (explicit provider=localHost UB shmem for dedicated UB pools / hard anon cgroups)
// - RemoteOnly: skip local tier and allocate directly from remote UB providers
enum class UbShmemLocalMode : uint8_t {
    OsMmap = 0,
    UbLocal = 1,
    RemoteOnly = 2,
};

// UB shmem cacheability mode. Auto probes /sys/bus/ub/ub_feature Bit3 (CC vs NC-CC).
enum class UbShmemCacheMode : uint8_t {
    Auto = 0,
    Cc = 1,
    NcCc = 2,
    Nc = 3,
};

// Fixed 42-byte (< 47B SDK hard limit) object naming constants:
//   u1-<host6><pidNs6>-<pid6><start8><epoch8><seq4>
inline constexpr size_t kUbDynShmemMaxNameLen = 47;
inline constexpr size_t kUbDynShmemFixedNameLen = 42;
inline constexpr uint64_t kUbDynShmemMinUnitBytes = 4ULL << 20;
inline constexpr uint64_t kUbDynShmemDefaultUnitBytes = 128ULL << 20;
inline constexpr uint64_t kUbDynShmemDefaultEmptyTlsArenaIdleMs = 5000;

struct UbBlockHandle {
    void* ptr = nullptr;
    size_t bytes = 0;
    UbBlockLocality locality = UbBlockLocality::RemoteUbShmem;
    bool dedicated = false;
    bool nonCache = false;
    bool hugePage = false;
    std::string hostName;
    std::string objectName;
    uint64_t releaseCookie = 0;

    bool Valid() const noexcept
    {
        return ptr != nullptr && bytes > 0;
    }

    bool IsLocal() const noexcept
    {
        return locality == UbBlockLocality::LocalOsMmap || locality == UbBlockLocality::LocalUbShmem;
    }

    bool IsRemote() const noexcept
    {
        return locality == UbBlockLocality::RemoteUbShmem;
    }
};

struct UbBlockAcquireResult {
    UbBlockHandle handle;
    int status = 0;
    std::string failureReason;

    bool Ok() const noexcept
    {
        return status == 0 && handle.Valid();
    }
};

struct UbBlockProviderStats {
    uint64_t acquireAttempts = 0;
    uint64_t acquireLocalOsMmapOk = 0;
    uint64_t acquireLocalUbShmemOk = 0;
    uint64_t acquireRemoteUbShmemOk = 0;
    uint64_t acquireDedicatedOk = 0;
    uint64_t acquireFailures = 0;

    uint64_t releaseLocalOsMmapOk = 0;
    uint64_t releaseLocalUbShmemOk = 0;
    uint64_t releaseRemoteUbShmemOk = 0;
    uint64_t releaseFailures = 0;
    uint64_t pendingReleases = 0;
    uint64_t pendingReleaseBytes = 0;
    uint64_t pendingOrdinaryBytes = 0;

    uint64_t ubSdkInitCount = 0;
    uint64_t activeLocalOsMmapBytes = 0;
    uint64_t activeLocalUbShmemBytes = 0;
    uint64_t activeRemoteUbShmemBytes = 0;

    uint64_t scavengerRuns = 0;
    uint64_t scavengerReclaimed = 0;
    uint64_t scavengerSkipped = 0;

    bool ubSdkInitialized = false;
    bool hugePageActive = false;
    bool localPressured = false;
    UbShmemCacheMode resolvedCacheMode = UbShmemCacheMode::Auto;
    uint64_t acquireSkippedWatermark = 0;
};

struct UbDynamicShmemConfig {
    UbShmemLocalMode localMode = UbShmemLocalMode::UbLocal;
    uint32_t localReservePct = 15;
    uint32_t remoteReservePct = 15;
    uint64_t localElasticMaxBytes = 16ULL << 30;
    uint64_t unitBytes = kUbDynShmemDefaultUnitBytes;
    bool unitBytesExplicit = false;
    uint64_t remoteIdleMs = 5000;
    uint64_t localIdleMs = 15000;
    uint64_t localHotKeepBlocks = 4;
    uint64_t pressuredLocalHotKeepBlocks = 1;
    UbShmemCacheMode cacheMode = UbShmemCacheMode::Auto;
    bool ccOwnership = false;
    bool scavengerEnabled = true;
    uint64_t scavengerIntervalMs = 30000;
    uint64_t scavengerGraceSec = 60;
    uint64_t remoteFailBackoffMs = 5000;
    uint64_t localMemSampleIntervalMs = 1000;
    bool hugePageEnabled = true;
};

// Minimal pluggable block provider boundary between RemoteSpillPool and physical backends
// (Phase 1: Direct OS/OBMM dynamic whole-chunk provider; Phase 2: optional local proxy).
//
// Concurrency contract:
// - All methods must be thread-safe.
// - Callers (RemoteSpillPool) MUST NOT hold RemoteMemoryMutex while calling AcquireBlock,
//   ReleaseBlock, IsLocalMemoryPressured, or Shutdown.
// - Implementations MUST NOT hold internal mutexes across blocking OS/SDK calls
//   (mmap/munmap, /proc I/O, ubsmem_*).
class UbBlockProvider {
public:
    virtual ~UbBlockProvider() = default;

    virtual const char* Name() const noexcept = 0;
    virtual uint64_t UnitBytes() const noexcept = 0;

    // Allocates one whole-chunk block aligned to UnitBytes().
    // Dedicated blocks never serve single-unit requests. The unified task pool
    // may reuse an ordinary mapping for the same rounded size before release.
    virtual UbBlockAcquireResult AcquireBlock(size_t bytes, bool preferLocal, bool dedicated) = 0;
    virtual UbBlockAcquireResult AcquireBlockForPool(size_t bytes, bool preferLocal, bool dedicated,
                                                     UbBlockCategory /*category*/)
    {
        return AcquireBlock(bytes, preferLocal, dedicated);
    }

    // Releases a previously acquired block. Returns 0 on success, non-zero on failure.
    virtual int ReleaseBlock(UbBlockHandle&& handle) = 0;

    // Lightweight periodic check (called by background worker every 1~2s) to indicate whether
    // local memory headroom is below the configured safety reserve threshold.
    virtual bool IsLocalMemoryPressured() = 0;

    // Periodic background maintenance hook (called by RemoteSpillPool::WorkerLoop outside
    // RemoteMemoryMutex) to retry deferred deallocations and run rate-limited scavenging
    // without blocking foreground allocation hot paths.
    virtual void RunBackgroundMaintenance() {}

    // Lock-free like UnitBytes(). The pool includes these bytes in new admissions.
    virtual uint64_t PendingReleaseBytes() const noexcept
    {
        return 0;
    }
    virtual uint64_t PendingCategoryBytes(UbBlockCategory) const noexcept
    {
        return 0;
    }

    // Gracefully shuts down provider state (e.g., finalizes lazily-initialized UB SDK when idle).
    // Returns true if cleanly converged, false if blocks are still active or finalize failed.
    virtual bool Shutdown() = 0;

    // Best-effort process-exit safety net (invoked from std::atexit / terminal shutdown).
    virtual void ForceCleanupOnProcessExit() noexcept = 0;

    virtual UbBlockProviderStats GetStats() const = 0;
    virtual void SetHugePageEnabled(bool enabled) = 0;
};

// --- Implemented in ub_dynamic_shmem_provider.cpp ---
UbBlockBackendMode LoadUbBlockBackendModeFromEnv(bool taskPool = false);
UbDynamicShmemConfig LoadUbDynamicShmemConfigFromEnv();
std::shared_ptr<UbBlockProvider> CreateDynamicShmemBlockProvider(const UbDynamicShmemConfig& config);
inline constexpr auto kUbExitDrainTimeout = std::chrono::seconds(2);
void ForceCleanupAllDynamicShmemProvidersOnExit(
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + kUbExitDrainTimeout) noexcept;

// --- Authoritative process-wide UB SDK session coordinator (implemented in remote_spill_memory.cpp) ---
// Single source of truth shared by RemoteSpillPool, shared_memory.cpp (BHJ), and
// DynamicShmemBlockProvider to prevent duplicate ubsmem_initialize() / double ubsmem_finalize().
// Concurrency contract: callers MUST NOT hold RemoteMemoryMutex or any internal provider mutex.
bool AcquireProcessUbSdkInit(const std::function<int()>& initFn, int* outStatus = nullptr,
                             bool* outCalledSdk = nullptr);
bool IsProcessUbSdkInitialized() noexcept;
int ReleaseProcessUbSdkIfUnused(const std::function<int()>& finalizeFn, bool force = false,
                                bool* outDetached = nullptr);
// A coordinated provider holds one reference from successful init until
// shutdown. Destruction can drop the reference without calling into the SDK.
void DropProcessUbSdkUser() noexcept;
void StopRemoteWorkerForProcessExit(std::chrono::steady_clock::time_point deadline);

// --- Implemented in remote_spill_memory.cpp (internal/test hooks, zero ABI impact on public headers) ---
void SetUbBlockBackendModeForTest(UbBlockBackendMode mode);
void ClearUbBlockBackendModeOverrideForTest();
UbBlockBackendMode GetActiveUbBlockBackendMode();
namespace detail {
// Lock-free hint for the ordinary chunk directory, not a quota grant.
bool IsMultiUnitBorrow(size_t bytes) noexcept;
} // namespace detail
void SetUbBlockProviderForTest(std::shared_ptr<UbBlockProvider> provider);
std::shared_ptr<UbBlockProvider> GetActiveUbBlockProviderForTest();
void SetUbDynamicShmemConfigForTest(const UbDynamicShmemConfig& config);
void ClearUbDynamicShmemConfigOverrideForTest();

} // namespace omniruntime::mem

#endif // OMNI_RUNTIME_UB_BLOCK_PROVIDER_H
