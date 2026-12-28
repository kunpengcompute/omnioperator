#ifndef OMNI_RUNTIME_UB_DYNAMIC_SHMEM_PROVIDER_H
#define OMNI_RUNTIME_UB_DYNAMIC_SHMEM_PROVIDER_H

#include "ub_block_provider.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace omniruntime::mem {

// Mirrors ubs_mem_def.h constants so the provider compiles and tests cleanly
// both with and without ENABLE_REMOTE_MEMORY.
inline constexpr uint64_t kUbShmemFlagCache = 0x0ULL;
inline constexpr uint64_t kUbShmemFlagNonCache = 0x2ULL;
inline constexpr uint64_t kUbShmemFlagWrDelayComp = 0x4ULL;
inline constexpr uint64_t kUbShmemFlagOnlyImportNonCache = 0x8ULL;
inline constexpr uint64_t kUbShmemFlagMemAnonymous = 0x10ULL;
inline constexpr uint64_t kUbShmemFlagMmapHugetlbPmd = 0x20ULL;

inline constexpr int kUbShmemErrParamInvalid = 6010;
inline constexpr int kUbShmemErrNotFound = 6020;
inline constexpr int kUbShmemErrAlreadyExist = 6021;
inline constexpr int kUbShmemErrMallocFail = 6022;
inline constexpr int kUbShmemErrInUsing = 6024;
inline constexpr int kUbShmemErrNotSupported = 6025;

struct UbClusterHostStat {
    std::string hostName;
    uint32_t slotId = std::numeric_limits<uint32_t>::max();
    bool hasSlotId = false;
    uint64_t totalBytes = 0;
    uint64_t freeBytes = 0;
    uint64_t borrowBytes = 0;
    uint64_t lendBytes = 0;
    bool healthy = true;
    uint64_t lendableBytes = 0;
    bool hasLendableCap = false;
    bool statsInvalid = false;
    std::vector<uint32_t> slotIds;

    bool HasAnySlotId() const noexcept
    {
        return hasSlotId || !slotIds.empty();
    }
    bool MatchesSlotId(uint32_t nid) const noexcept
    {
        if (hasSlotId && slotId == nid)
            return true;
        for (uint32_t id : slotIds) {
            if (id == nid)
                return true;
        }
        return false;
    }
};

struct UbRawNumaStat {
    uint32_t slotId = std::numeric_limits<uint32_t>::max();
    uint64_t memTotal = 0;
    uint64_t memFree = 0;
    uint64_t memBorrow = 0;
    uint64_t memLend = 0;
    uint32_t memLendRatio = 0;
};

UbClusterHostStat BuildClusterHostStatFromRawNuma(std::string hostName, const UbRawNumaStat* numas, size_t numaCount);

struct UbShmemObjectDesc {
    std::string name;
    size_t size = 0;
};

struct UbLocalMemSnapshot {
    uint64_t totalBytes = 0;
    uint64_t availableBytes = 0;
    bool valid = false;
    uint64_t hostTotalBytes = 0;
    uint64_t hostAvailableBytes = 0;
};

enum class UbProcessState : uint8_t {
    Unknown = 0,
    Alive = 1,
    Dead = 2,
};

struct UbProcessProbe {
    UbProcessState state = UbProcessState::Unknown;
    uint64_t startTime = 0;
};

struct ParsedDynamicShmemName {
    uint32_t host24 = 0;
    uint32_t pidNs24 = 0;
    uint32_t pid = 0;
    uint32_t start32 = 0;
    uint32_t epoch32 = 0;
    uint16_t seq16 = 0;
};

struct UbScavengerRunResult {
    bool executed = false;
    uint64_t scanned = 0;
    uint64_t reclaimed = 0;
    uint64_t skipped = 0;
    int status = 0;
};

// All UB SDK interactions abstracted behind a function table for hardware-free testing.
// Empty callbacks automatically fall back to MakeDefaultUbDynamicShmemSdkOps().
struct UbDynamicShmemSdkOps {
    std::function<int()> initializeFn;
    std::function<int()> finalizeFn;
    std::function<int(uint32_t& outLocalNid)> queryLocalNidFn;
    std::function<int(std::vector<UbClusterHostStat>&)> lookupClusterStatsFn;
    std::function<int(const std::string& providerHost, const std::string& name, size_t size, uint32_t mode,
                      uint64_t flags)>
        allocateWithProviderFn;
    std::function<int(const std::string& name, size_t size, int prot, int mapFlags, void** outPtr)> mapFn;
    std::function<int(const std::string& name, void* ptr, size_t size, int prot)> setOwnershipFn;
    std::function<int(void* ptr, size_t size)> unmapFn;
    std::function<int(const std::string& name)> deallocateFn;
    std::function<int(const std::string& prefix, std::vector<UbShmemObjectDesc>& outList)> listLookupFn;
    std::function<bool()> hasSharedMemoryObjectsFn;
    // When true, lazy init/finalize coordinates with the authoritative process-wide UB SDK session
    // in remote_spill_memory.cpp. Default-constructed production SdkOps enables this automatically;
    // isolated unit tests with custom initializeFn/finalizeFn default to false unless opted in.
    bool useProcessSdkCoordinator = false;
};

// All OS interactions abstracted behind a function table for deterministic testing.
// Empty callbacks automatically fall back to MakeDefaultUbDynamicShmemHostOps().
struct UbDynamicShmemHostOps {
    std::function<std::string()> getHostNameFn;
    std::function<uint64_t()> getPidNamespaceInodeFn;
    std::function<uint32_t()> getSelfPidFn;
    std::function<UbProcessProbe(uint32_t pid)> probeProcessFn;
    std::function<int64_t()> monotonicNowMsFn;
    std::function<uint64_t()> wallEpochSecFn;
    std::function<UbLocalMemSnapshot()> readLocalMemSnapshotFn;
    std::function<bool(bool& outCcSupported)> readUbFeatureCcFn;
    std::function<uint64_t()> randomU64Fn;
};

UbDynamicShmemSdkOps MakeDefaultUbDynamicShmemSdkOps();
UbDynamicShmemHostOps MakeDefaultUbDynamicShmemHostOps();

uint32_t ComputeDynamicShmemHostHash24(const std::string& hostName) noexcept;
std::string FormatDynamicShmemPrefix(const std::string& hostName, uint64_t pidNsInode);
std::string FormatDynamicShmemName(const std::string& hostName, uint64_t pidNsInode, uint32_t pid, uint64_t startTime,
                                   uint64_t epochSec, uint16_t seq);
bool ParseDynamicShmemName(const std::string& name, ParsedDynamicShmemName& out) noexcept;
bool ParseUbFeatureCcHex(const std::string& raw, bool& outCcSupported) noexcept;
bool UbHostNamesMatch(const std::string& a, const std::string& b) noexcept;
uint64_t SaturatingAdd(uint64_t a, uint64_t b) noexcept;
uint64_t ComputeFloorRatioBytes(uint64_t totalBytes, uint32_t ratioPct) noexcept;

// Phase 1 dynamic whole-chunk exclusive UB shmem provider.
//
// Lock discipline:
// - Single internal mutex_ guards only in-memory state transitions and statistics.
// - mutex_ is NEVER held across any blocking OS or UB SDK callback (/proc or sysfs
//   I/O, ubsmem_*, process SDK coordinator calls).
// - Process-exit registry uses a separate mutex that is NEVER held simultaneously
//   with mutex_.
class DynamicShmemBlockProvider final : public UbBlockProvider {
public:
    explicit DynamicShmemBlockProvider(UbDynamicShmemConfig config, UbDynamicShmemSdkOps sdkOps = {},
                                       UbDynamicShmemHostOps hostOps = {});
    ~DynamicShmemBlockProvider() override;

    DynamicShmemBlockProvider(const DynamicShmemBlockProvider&) = delete;
    DynamicShmemBlockProvider& operator=(const DynamicShmemBlockProvider&) = delete;

    static std::shared_ptr<DynamicShmemBlockProvider> Create(const UbDynamicShmemConfig& config,
                                                             UbDynamicShmemSdkOps sdkOps = {},
                                                             UbDynamicShmemHostOps hostOps = {});

    const char* Name() const noexcept override
    {
        return "dynamic_shmem";
    }

    uint64_t UnitBytes() const noexcept override
    {
        return config_.unitBytes;
    }

    UbBlockAcquireResult AcquireBlock(size_t bytes, bool preferLocal, bool dedicated) override;
    UbBlockAcquireResult AcquireBlockForPool(size_t bytes, bool preferLocal, bool dedicated,
                                             UbBlockCategory category) override;
    int ReleaseBlock(UbBlockHandle&& handle) override;
    bool IsLocalMemoryPressured() override;
    void RunBackgroundMaintenance() override;
    bool Shutdown() override;
    void ForceCleanupOnProcessExit() noexcept override;
    void ForceCleanupUntil(std::chrono::steady_clock::time_point deadline) noexcept;
    UbBlockProviderStats GetStats() const override;
    void SetHugePageEnabled(bool enabled) override;

    // Exposed for tests and operational diagnostics.
    UbScavengerRunResult RunScavenger(bool force = false);
    size_t PendingDeallocCount() const;
    uint64_t PendingReleaseBytes() const noexcept override
    {
        return pendingBytes_.load(std::memory_order_acquire);
    }
    uint64_t PendingCategoryBytes(UbBlockCategory category) const noexcept override
    {
        return category == UbBlockCategory::Ordinary ? pendingOrdinary_.load(std::memory_order_acquire) : 0;
    }
    std::string BuildObjectPrefix() const;
    const UbDynamicShmemConfig& Config() const noexcept
    {
        return config_;
    }

private:
    enum class SdkInitState : uint8_t {
        Uninitialized = 0,
        Initializing = 1,
        Initialized = 2,
        Finalizing = 3,
    };

    enum class AcquireFailureKind : uint8_t {
        None = 0,
        SdkInitFailed = 1,
    };

    struct HostHeadroom {
        bool valid;
        bool pressured;
        uint64_t allocatableBytes;
    };
    class LocalReservation;
    class RemoteReservation;

    struct ActiveBlockRecord {
        void* ptr = nullptr;
        size_t bytes = 0;
        UbBlockLocality locality = UbBlockLocality::RemoteUbShmem;
        bool nonCache = false;
        bool ccOwnershipApplied = false;
        bool releasing = false;
        UbBlockCategory category = UbBlockCategory::Direct;
        uint64_t allocSampleGen = 0;
        std::string objectName;
    };

    struct ProcessIdentity {
        std::string hostName;
        uint32_t host24 = 0;
        uint64_t pidNsInode = 0;
        uint32_t pidNs24 = 0;
        uint32_t pid = 0;
        uint64_t startTime = 0;
        std::string prefix;
        bool initialized = false;
    };

    static UbDynamicShmemConfig SanitizeConfig(UbDynamicShmemConfig config);
    ProcessIdentity EnsureProcessIdentity();
    bool RefreshLocalMemSnapshot(); // Returns the pressure state for the updated snapshot.
    HostHeadroom GetHostHeadroomLocked() const noexcept;
    bool FitsLocalElasticCapLocked(size_t bytes) const noexcept;
    int EnsureUbSdkInitializedAndEnterOp(UbShmemCacheMode* outCacheMode);
    void LeaveUbAcquireOp();
    UbShmemCacheMode ResolveCacheModeUnlocked();
    uint64_t BuildShmemCreateFlags(UbShmemCacheMode mode, bool remoteAnonymous, bool usePmd) const noexcept;
    bool IsNonCacheForMapping(UbShmemCacheMode mode, UbBlockLocality locality) const noexcept;
    std::string GenerateNextObjectName(const ProcessIdentity& id);

    UbBlockAcquireResult TryAcquireUbShmemFromHost(const std::string& providerHost, size_t alignedBytes,
                                                   UbBlockLocality locality, bool dedicated,
                                                   UbShmemCacheMode& cacheMode, const ProcessIdentity& id,
                                                   UbBlockCategory category, bool* outHostFailed,
                                                   LocalReservation* reservation = nullptr);
    UbBlockAcquireResult TryAcquireLocalUbShmem(size_t alignedBytes, bool dedicated, UbBlockCategory category,
                                                AcquireFailureKind* outFailureKind = nullptr);
    UbBlockAcquireResult TryAcquireRemoteUbShmem(size_t alignedBytes, bool dedicated, UbBlockCategory category);
    UbScavengerRunResult RunScavengerInternal(bool force, uint64_t maxDeallocs);
    void MaybeTriggerThrottledScavenger();
    // Splice preallocated nodes on rollback, including when allocation of metadata failed.
    using BlockList = std::list<ActiveBlockRecord>;
    void PublishPendingBytesLocked() noexcept;
    void UnchargePendingLocked(const ActiveBlockRecord& rec) noexcept;
    void UnchargeActiveLocked(const ActiveBlockRecord& rec) noexcept;
    void DeferReleaseLocked(BlockList& records) noexcept;
    bool RollbackBlock(BlockList& records) noexcept;
    void RetryPendingDeallocs(size_t maxAttempts);
    void RecordHostCooldown(const std::string& hostName, int64_t nowMs);
    int ReleasePhysicalBlockUnlocked(ActiveBlockRecord& record) noexcept;
    void DeductLocalSampleAllocLocked(uint64_t allocSampleGen, size_t bytes) noexcept;
    uint64_t LocalAllocatedSinceSampleLocked() const noexcept;
    uint64_t GetInFlightRemoteBytesLocked(const std::string& hostName) const noexcept;
    uint64_t ComputeRemoteHostSafeFreeLocked(const UbClusterHostStat& host, uint64_t inFlightBytes) const noexcept;

    const UbDynamicShmemConfig config_;
    UbDynamicShmemSdkOps sdkOps_;
    UbDynamicShmemHostOps hostOps_;

    mutable std::mutex mutex_;
    std::condition_variable sdkInitCv_;

    SdkInitState sdkInitState_ = SdkInitState::Uninitialized;
    bool shuttingDown_ = false;
    bool draining_ = false;
    uint64_t inFlightUbAcquires_ = 0;
    uint64_t inFlightReleases_ = 0;
    uint64_t inFlightLocalBytes_ = 0;
    uint64_t memSampleGen_ = 1;
    bool memSampleInFlight_ = false;
    uint64_t localAllocCurrentGenBytes_ = 0;
    uint64_t localAllocPrevGenBytes_ = 0;

    bool hugePageRequested_ = true;
    bool pmdFallbackTriggered_ = false;
    UbShmemCacheMode resolvedCacheMode_ = UbShmemCacheMode::Auto;

    ProcessIdentity identity_;
    std::string cachedLocalProviderHost_;

    int64_t lastMemSampleMs_ = -1;
    UbLocalMemSnapshot cachedMemSnapshot_{};

    int64_t lastScavengerMs_ = -1;
    bool scavengerRunning_ = false;

    std::unordered_map<std::string, int64_t> remoteCooldownUntilMs_;
    std::unordered_map<std::string, uint64_t> inFlightRemoteBytesByHost_;
    std::unordered_map<uint64_t, BlockList> activeBlocks_;
    BlockList pendingReleases_;
    std::atomic<uint64_t> pendingBytes_{0};
    std::atomic<uint64_t> pendingOrdinary_{0};
    uint64_t pendingLocalBytes_ = 0;
    uint64_t nextCookie_ = 1;
    std::atomic<uint64_t> nameSeq_{0};
    UbBlockProviderStats stats_{};
};

std::shared_ptr<DynamicShmemBlockProvider> CreateDynamicShmemBlockProviderWithOps(const UbDynamicShmemConfig& config,
                                                                                  UbDynamicShmemSdkOps sdkOps,
                                                                                  UbDynamicShmemHostOps hostOps);

} // namespace omniruntime::mem

#endif // OMNI_RUNTIME_UB_DYNAMIC_SHMEM_PROVIDER_H
