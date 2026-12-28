#include "remote_spill_memory.h"
#include "ordinary_remote_allocator.h"
#include "shared_memory.h"
#include "ub_block_provider.h"

#include <pthread.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <list>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef ENABLE_REMOTE_MEMORY
#include "ub_sdk.h"
#endif

namespace omniruntime::mem {
std::recursive_mutex& RemoteMemoryMutex()
{
    static auto* mutex = new std::recursive_mutex();
    return *mutex;
}
namespace {
constexpr size_t Alignment = 4ULL << 20;
constexpr uint64_t DefaultIdleTimeoutMs = 0;
// -1: uninitialized, >=0: effective value loaded from env or default
std::atomic<int64_t> gEffectiveEmptyTlsArenaIdleMs{-1};

bool ParseNonNegativeEnvValue(const char* envName, const char* raw, uint64_t fallback, uint64_t& out)
{
    if (raw == nullptr)
        return false;
    std::string_view sv(raw);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())))
        sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())))
        sv.remove_suffix(1);
    if (sv.empty()) {
        std::fprintf(stderr, "remote-memory: ignoring empty env %s; using default=%llu\n", envName,
                     static_cast<unsigned long long>(fallback));
        return false;
    }
    auto parseTarget = sv;
    bool okPrefix = true;
    if (parseTarget.front() == '+') {
        parseTarget.remove_prefix(1);
        okPrefix = !parseTarget.empty() && parseTarget.front() >= '0' && parseTarget.front() <= '9';
    }
    int64_t val = -1;
    const auto res = okPrefix ? std::from_chars(parseTarget.data(), parseTarget.data() + parseTarget.size(), val, 10) :
                                std::from_chars_result{nullptr, std::errc::invalid_argument};
    if (!okPrefix || res.ec != std::errc{} || res.ptr != parseTarget.data() + parseTarget.size() || val < 0) {
        std::fprintf(stderr, "remote-memory: ignoring invalid env %s='%s'; using default=%llu\n", envName, raw,
                     static_cast<unsigned long long>(fallback));
        return false;
    }
    out = static_cast<uint64_t>(val);
    return true;
}

uint64_t LoadNonNegativeEnvOrDefault(const char* envName, uint64_t fallback, std::atomic<int64_t>& cache,
                                     const char* legacyEnvName = nullptr)
{
    if (const int64_t cached = cache.load(std::memory_order_acquire); cached >= 0) {
        return static_cast<uint64_t>(cached);
    }
    uint64_t resolved = fallback;
    if (const char* raw = std::getenv(envName)) {
        (void)ParseNonNegativeEnvValue(envName, raw, fallback, resolved);
    } else if (legacyEnvName != nullptr) {
        if (const char* legacyRaw = std::getenv(legacyEnvName)) {
            (void)ParseNonNegativeEnvValue(legacyEnvName, legacyRaw, fallback, resolved);
        }
    }
    cache.store(static_cast<int64_t>(resolved), std::memory_order_release);
    return resolved;
}

uint64_t GetEmptyTlsArenaIdleMs()
{
    return LoadNonNegativeEnvOrDefault("OMNI_UB_SHMEM_EMPTY_TLS_ARENA_IDLE_MS", kUbDynShmemDefaultEmptyTlsArenaIdleMs,
                                       gEffectiveEmptyTlsArenaIdleMs, "OMNI_UB_EMPTY_TLS_ARENA_IDLE_MS");
}

const char* LocalityName(UbBlockLocality locality) noexcept
{
    switch (locality) {
        case UbBlockLocality::LocalOsMmap:
            return "os_mmap";
        case UbBlockLocality::LocalUbShmem:
            return "ub_local";
        case UbBlockLocality::RemoteUbShmem:
            return "remote_ub";
    }
    return "unknown";
}

const char* LocalModeName(UbShmemLocalMode mode) noexcept
{
    switch (mode) {
        case UbShmemLocalMode::OsMmap:
            return "os_mmap";
        case UbShmemLocalMode::UbLocal:
            return "ub_local";
        case UbShmemLocalMode::RemoteOnly:
            return "remote_only";
    }
    return "unknown";
}

const char* CacheModeName(UbShmemCacheMode mode) noexcept
{
    switch (mode) {
        case UbShmemCacheMode::Auto:
            return "auto";
        case UbShmemCacheMode::Cc:
            return "cc";
        case UbShmemCacheMode::NcCc:
            return "nc_cc";
        case UbShmemCacheMode::Nc:
            return "nc";
    }
    return "unknown";
}
constexpr int64_t RetryDelayNs = 5LL * 1000 * 1000 * 1000;
using Clock = std::chrono::steady_clock;

std::atomic<void (*)(uint64_t)> gOrdinaryIdleCleanupHook{nullptr};

enum class LifecycleState : uint8_t {
    Running = 0,
    Closing = 1,
    Closed = 2,
};

enum class BorrowHealth : uint8_t {
    Healthy = 0,
    Degraded = 1,
};

enum class ReclaimOutcome : uint8_t {
    NotAttempted = 0,
    Succeeded = 1,
    Failed = 2,
    Uncertain = 3,
};

enum class QuarantineState : uint8_t {
    None = 0,
    RetryableFailed = 1,
    Uncertain = 2,
};
} // namespace

void RegisterOrdinaryIdleCleanupHook(void (*hook)(uint64_t)) noexcept
{
    gOrdinaryIdleCleanupHook.store(hook, std::memory_order_release);
}

void RunOrdinaryIdleCleanupHook(uint64_t maxIdleMs)
{
    if (auto* fn = gOrdinaryIdleCleanupHook.load(std::memory_order_acquire)) {
        fn(maxIdleMs);
    }
}

class RemoteSpillPool {
public:
    static RemoteSpillPool& Instance()
    {
        // Pool mutex/metadata stay alive across process teardown; worker is explicitly stopped and joined
        // by ShutdownForExit() before native unloading.
        static auto* pool = new RemoteSpillPool();
        return *pool;
    }

    struct DynamicShmemSummarySnapshot {
        bool active = false;
        UbShmemLocalMode localMode = UbShmemLocalMode::UbLocal;
        UbShmemCacheMode cacheMode = UbShmemCacheMode::Auto;
        UbBlockProviderStats providerStats{};
        uint64_t localIdleReuse = 0;
        uint64_t remoteIdleReuse = 0;
        bool localPressured = false;
    };

    void SetBackendModeForTest(UbBlockBackendMode mode)
    {
        if (mode != UbBlockBackendMode::DynamicShmem) {
            throw std::invalid_argument("Only DynamicShmem backend mode is supported");
        }
        std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
        backendModeTestPinned = true;
    }

    void ClearBackendModeOverrideForTest()
    {
        std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
        backendModeTestPinned = false;
    }

    UbBlockBackendMode ActiveBackendMode() const noexcept
    {
        return UbBlockBackendMode::DynamicShmem;
    }

    void SetBlockProviderForTest(std::shared_ptr<UbBlockProvider> provider)
    {
        std::shared_ptr<UbBlockProvider> oldProvider;
        {
            std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
            oldProvider = std::move(testProviderOverride);
            testProviderOverride = std::move(provider);
        }
        oldProvider.reset();
    }

    std::shared_ptr<UbBlockProvider> ActiveBlockProviderForTest() const
    {
        std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
        return ActiveProviderLocked();
    }

    void SetDynamicShmemConfigForTest(const UbDynamicShmemConfig& config)
    {
        std::shared_ptr<UbBlockProvider> oldDefaultProvider;
        UbDynamicShmemConfig normalized = config;
        if (normalized.localMode == UbShmemLocalMode::OsMmap) {
            normalized.localMode = UbShmemLocalMode::UbLocal;
        }
        {
            std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
            dynamicShmemConfigOverridden = true;
            dynamicShmemConfigOverride = normalized;
            dynamicShmemConfigCached = true;
            cachedDynamicShmemConfig = normalized;
            if (!testProviderOverride && activeLeases.empty() && retiringLeases.empty() && inFlightSdkOps == 0) {
                oldDefaultProvider = std::move(dynamicShmemProvider);
            }
            pressureProbeNextAllowedNs = 0;
            MarkIdleWorkLocked(/*notify=*/true);
        }
        ShutdownReplacedDefaultProvider(std::move(oldDefaultProvider));
    }

    void ClearDynamicShmemConfigOverrideForTest()
    {
        std::shared_ptr<UbBlockProvider> oldDefaultProvider;
        {
            std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
            dynamicShmemConfigOverridden = false;
            dynamicShmemConfigCached = false;
            if (!testProviderOverride && activeLeases.empty() && retiringLeases.empty() && inFlightSdkOps == 0) {
                oldDefaultProvider = std::move(dynamicShmemProvider);
            }
            pressureProbeNextAllowedNs = 0;
        }
        ShutdownReplacedDefaultProvider(std::move(oldDefaultProvider));
    }

    bool AcquireProcessUbSdkInitUnlocked(const std::function<int()>& initFn, int* outStatus, bool* outCalledSdk)
    {
        if (outStatus != nullptr)
            *outStatus = 0;
        if (outCalledSdk != nullptr)
            *outCalledSdk = false;
        std::unique_lock<std::recursive_mutex> lock(RemoteMemoryMutex());
        // The caller may already own an inFlightSdkOps reservation. A session
        // finalizer drains that reservation, so waiting for it here would deadlock.
        opCv.wait(lock, [this] {
            return sessionFinalizing || !IsAcceptingAllocations() || (!sdkInitInProgress && !sdkFinalizeInProgress);
        });
        if (sessionFinalizing || !IsAcceptingAllocations()) {
            if (outStatus != nullptr)
                *outStatus = ESHUTDOWN;
            return false;
        }
        if (!InitializeSession(lock, initFn, outStatus, outCalledSdk))
            return false;
        ++sdkProviderUsers;
        return true;
    }

    // Caller owns the pool lock and has passed the session admission gate.
    // Initialization is single-flight, including the first named BHJ mapping.
    bool InitializeSession(std::unique_lock<std::recursive_mutex>& lock, const std::function<int()>& initFn = {},
                           int* outStatus = nullptr, bool* outCalledSdk = nullptr)
    {
        if (initialized)
            return true;
        OpScope guard(*this, lock, &sdkInitInProgress);
        const auto hookInitFn = testHooks.initFn;
        lock.unlock();
        int status = -1;
        try {
            status = initFn ? initFn() : (hookInitFn ? hookInitFn() : InvokeDefaultUbSdkInit());
        } catch (...) {
            if (outCalledSdk != nullptr)
                *outCalledSdk = true;
            if (outStatus != nullptr)
                *outStatus = -1;
            throw;
        }
        lock.lock();
        if (outCalledSdk != nullptr)
            *outCalledSdk = true;
        if (outStatus != nullptr)
            *outStatus = status;
        if (status == 0) {
            initialized = true;
            initializedAtomic.store(true, std::memory_order_release);
            // An initialized SDK still needs finalizing if starting its worker fails.
            everInitialized.store(true, std::memory_order_release);
            EnsureWorkerStartedLocked();
            return true;
        }
        return false;
    }

    void DropProviderSession() noexcept
    {
        std::lock_guard<std::recursive_mutex> lock(RemoteMemoryMutex());
        if (sdkProviderUsers != 0)
            --sdkProviderUsers;
    }

    void StopForProcessExit(Clock::time_point deadline)
    {
        // Only the C runtime exit handler uses this path. The pool is process
        // lifetime storage. Explicit JVM shutdown still drains and joins.
        auto running = static_cast<uint8_t>(LifecycleState::Running);
        lifecycleState.compare_exchange_strong(running, static_cast<uint8_t>(LifecycleState::Closing));
        wake.notify_all();
        opCv.notify_all();
        // An external SDK call can hold the recursive mutex. Neither taking
        // that lock nor joining a stuck worker should block atexit forever.
        bool done = false;
        do {
            bool retryImmediately = false;
            {
                std::unique_lock<std::recursive_mutex> lock(RemoteMemoryMutex(), std::try_to_lock);
                if (lock.owns_lock()) {
                    if (!workerStopRequested) {
                        workerStopRequested = true;
                        wake.notify_all();
                        opCv.notify_all();
                    }
                    if (worker && !workerJoining) {
                        // The worker can still be in SDK code or TLS destructors. Never
                        // depend on a library's at-thread-exit callbacks during atexit.
#if defined(__linux__) && defined(__GLIBC__)
                        if (pthread_tryjoin_np(*worker, nullptr) == 0)
                            worker.reset();
#else
                        if (workerTlsDone.load(std::memory_order_acquire)) {
                            const pthread_t finished = *worker;
                            workerJoining = true;
                            worker.reset();
                            lock.unlock();
                            pthread_join(finished, nullptr);
                            // The SDK may now own the pool lock. Publish completion
                            // without acquiring it again on the bounded exit path.
                            workerJoining = false;
                            opCv.notify_all();
                            retryImmediately = true;
                        }
#endif
                    }
                    if (!retryImmediately && !worker && !workerJoining && !inFlightSdkOps && !sdkInitInProgress &&
                        !sdkFinalizeInProgress) {
                        done = true;
                    }
                }
            }
            if (!done && !retryImmediately) {
                if (Clock::now() >= deadline)
                    break;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        } while (!done);
    }

    bool IsProcessUbSdkInitializedFast() const noexcept
    {
        return initializedAtomic.load(std::memory_order_acquire);
    }

    int ReleaseProcessUbSdkIfUnusedUnlocked(const std::function<int()>& finalizeFn, bool force, bool* outDetached)
    {
        if (outDetached != nullptr)
            *outDetached = false;
        std::unique_lock<std::recursive_mutex> lock(RemoteMemoryMutex());
        opCv.wait(lock, [this] { return !sdkInitInProgress && !sdkFinalizeInProgress; });
        if (!initialized) {
            return 0;
        }
        if (sdkProviderUsers > 1) {
            --sdkProviderUsers;
            if (outDetached != nullptr)
                *outDetached = true;
            return 0;
        }
        if (inFlightSdkOps != providerShutdownOps || !activeLeases.empty() || !retiringLeases.empty() ||
            (!force && HasSharedMemoryObjects())) {
            return 0;
        }
        const auto effectiveFinalize = finalizeFn ? finalizeFn : testHooks.finalizeFn;
        OpScope guard(*this, lock, &sdkFinalizeInProgress, nullptr, /*inFlight=*/false);
        lock.unlock();
        const int status = effectiveFinalize ? effectiveFinalize() : InvokeDefaultUbSdkFinalize();
        lock.lock();
        if (status == 0) {
            initialized = false;
            initializedAtomic.store(false, std::memory_order_release);
            sdkProviderUsers = 0;
            if (outDetached != nullptr)
                *outDetached = true;
        }
        return status;
    }

    bool GuardUsesRemoteOnly() const
    {
        std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
        return ResolveDynamicShmemConfigLocked().localMode == UbShmemLocalMode::RemoteOnly;
    }

    DynamicShmemSummarySnapshot GetDynamicShmemSummarySnapshot() const
    {
        DynamicShmemSummarySnapshot snap;
        std::shared_ptr<UbBlockProvider> provider;
        {
            std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
            const UbDynamicShmemConfig cfg = ResolveDynamicShmemConfigLocked();
            snap.active = true;
            snap.localMode = cfg.localMode;
            snap.cacheMode = cfg.cacheMode;
            snap.localIdleReuse = localIdleReuseCount.load(std::memory_order_relaxed);
            snap.remoteIdleReuse = remoteIdleReuseCount.load(std::memory_order_relaxed);
            snap.localPressured = localMemoryPressured.load(std::memory_order_acquire);
            provider = ActiveProviderLocked();
        }
        if (provider) {
            snap.providerStats = provider->GetStats();
            if (snap.providerStats.resolvedCacheMode != UbShmemCacheMode::Auto) {
                snap.cacheMode = snap.providerStats.resolvedCacheMode;
            }
            snap.localPressured = snap.localPressured || snap.providerStats.localPressured;
        }
        return snap;
    }

    bool IsSupported() const noexcept
    {
        return true;
    }

    // Internal callers already hold the pool mutex. A test clock must be
    // nonblocking here, just like the other locked test hooks.
    int64_t CurrentNs() const noexcept
    {
        if (testHooks.clockNowNsFn) {
            try {
                return testHooks.clockNowNsFn();
            } catch (...) {
                // A failing test clock must not prevent a destructor returning a lease.
            }
        }
        return SteadyCurrentNs();
    }

    static int64_t SteadyCurrentNs() noexcept
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
    }

    int64_t SampleClockOutsidePool() const
    {
        if (hasCustomClock.load(std::memory_order_acquire)) {
            std::function<int64_t()> customClock;
            {
                std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
                customClock = testHooks.clockNowNsFn;
            }
            if (customClock) {
                return customClock();
            }
        }
        return SteadyCurrentNs();
    }

    void SetTestHooks(RemoteLeaseTestHooks hooks)
    {
        std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
        testHooks = std::move(hooks);
        hasCustomClock.store(static_cast<bool>(testHooks.clockNowNsFn), std::memory_order_release);
    }

    void ResetForTest()
    {
        std::shared_ptr<UbBlockProvider> oldDefaultProvider;
        std::shared_ptr<UbBlockProvider> oldTestProvider;
        std::list<std::shared_ptr<UbBlockProvider>> droppedProviders;
        {
            std::unique_lock<std::recursive_mutex> lock(RemoteMemoryMutex());
            StopWorkerUnlocked(lock);
            opCv.wait(lock, [this] {
                return inFlightSdkOps == 0 && !sessionFinalizing && !sdkInitInProgress && !sdkFinalizeInProgress;
            });
            for (auto* leases : {&activeLeases, &retiringLeases}) {
                for (auto& kv : *leases)
                    droppedProviders.splice(droppedProviders.end(), kv.second.providerSlot);
                leases->clear();
            }
            nextLeaseId = 1;

            limit = unitBytes = borrowed = peakBorrowed = 0;
            ordinaryUsable = reservedOrdinary = 0;
            sdkProviderUsers = ordinaryFailureGen = reclaimEpoch = 0;
            pressureProbeNextAllowedNs = 0;
            unifiedBudget = initialized = sessionFinalizing = sdkInitInProgress = sdkFinalizeInProgress = false;
            workerStopRequested = ordinaryRetryProbeInFlight = false;
            idleTimeoutExplicitlySet = idleWorkPending = hugePageExplicit = false;
            backendModeTestPinned = dynamicShmemConfigOverridden = dynamicShmemConfigCached = false;
            dynamicShmemConfigOverride = cachedDynamicShmemConfig = {};
            detail::PublishOrdinaryLimit(0);
            broadcastHeld.store(0);
            for (auto* a : {&limitAtomic, &unitBytesAtomic, &totalBorrowedAtomic, &ordinaryUsableAtomic,
                            &pendingBytesAtomic, &pendingOrdinaryAtomic}) {
                a->store(0, std::memory_order_release);
            }
            for (auto* a : {&borrowDowngradeCount, &leaseMallocCount, &idleReuseCount, &localIdleReuseCount,
                            &remoteIdleReuseCount, &leaseFreeCount, &leaseFailCount}) {
                a->store(0, std::memory_order_relaxed);
            }
            for (auto* b : {&everInitialized, &initializedAtomic, &hasCustomClock, &localMemoryPressured}) {
                b->store(false, std::memory_order_release);
            }
            lifecycleState.store(static_cast<uint8_t>(LifecycleState::Running), std::memory_order_release);
            ordinaryBorrowHealth.store(static_cast<uint8_t>(BorrowHealth::Healthy), std::memory_order_release);
            ordinaryRetryAfterNs.store(0, std::memory_order_release);
            idleTimeoutMs.store(DefaultIdleTimeoutMs, std::memory_order_release);
            hugePageEnabled.store(true, std::memory_order_release);
            testHooks = {};
            oldDefaultProvider = std::move(dynamicShmemProvider);
            oldTestProvider = std::move(testProviderOverride);
            wake.notify_all();
        }
        // Release/shutdown providers OUTSIDE RemoteMemoryMutex.
        droppedProviders.clear();
        if (oldDefaultProvider) {
            (void)oldDefaultProvider->Shutdown();
            oldDefaultProvider.reset();
        }
        oldTestProvider.reset();
    }

    uint64_t ReserveBroadcast(uint64_t bytes)
    {
        std::unique_lock<std::recursive_mutex> lock(RemoteMemoryMutex());
        auto available = [&] {
            if (!unifiedBudget) {
                throw std::logic_error("Configure spark.omni.ub.pool.size before creating a shared UB object");
            }
            if (!IsAcceptingAllocations() || sessionFinalizing) {
                throw std::logic_error("UB session is closing");
            }
            const auto remaining = AfterPending(limit, borrowed + reservedOrdinary);
            return AfterPending(AfterPending(remaining, broadcastHeld.load()), PendingBytesLocked());
        };
        auto maxWithoutBorrowed = [&] {
            const auto afterReserved = AfterPending(limit, reservedOrdinary);
            return AfterPending(AfterPending(afterReserved, broadcastHeld.load()), PendingBytesLocked());
        };
        // An idle mapping must not exclude a broadcast creator. Release outside
        // the pool lock, then check lifecycle and the entire budget again.
        const auto remaining = available();
        if (bytes > remaining) {
            if (bytes <= maxWithoutBorrowed()) {
                ReclaimUnlocked(lock, /*force=*/false, bytes - remaining);
                const auto afterFirst = available();
                if (bytes > afterFirst && unifiedBudget && limit > 0 && bytes <= maxWithoutBorrowed()) {
                    uint64_t activeOrdinary = 0;
                    uint64_t idleReclaimable = 0;
                    for (const auto& kv : activeLeases) {
                        if (kv.second.releasingInFlight)
                            continue;
                        if (kv.second.active) {
                            activeOrdinary += kv.second.bytes;
                        } else {
                            idleReclaimable += kv.second.bytes;
                        }
                    }
                    if (activeOrdinary > 0 && bytes - afterFirst <= activeOrdinary + idleReclaimable) {
                        lock.unlock();
                        RunOrdinaryIdleCleanupHook(0);
                        lock.lock();
                        const auto afterCleanup = available();
                        if (bytes > afterCleanup && bytes <= maxWithoutBorrowed()) {
                            ReclaimUnlocked(lock, /*force=*/false, bytes - afterCleanup);
                        }
                    }
                }
            }
            if (bytes > available()) {
                throw SharedMemoryUnavailable("UB broadcast exceeds the remaining process pool capacity");
            }
        }
        broadcastHeld.fetch_add(bytes, std::memory_order_release);
        return bytes;
    }

    void ReleaseBroadcast(uint64_t bytes) noexcept
    {
        if (!bytes)
            return;
        std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
        if (bytes > broadcastHeld.load()) {
            std::fprintf(stderr, "UB broadcast accounting underflow, refusing release\n");
            return;
        }
        broadcastHeld.fetch_sub(bytes, std::memory_order_release);
        detail::NotifyUbCapacityReturned();
    }

    void EnableTaskPool(uint64_t bytes)
    {
        std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
        if (!IsAcceptingAllocations())
            throw std::logic_error("UB pool is closed");
#ifndef ENABLE_REMOTE_MEMORY
        if (!testProviderOverride) {
            throw std::logic_error("UB support was not compiled in");
        }
#endif
        if (unifiedBudget && limit == bytes)
            return;
        if (limit || unifiedBudget) {
            throw std::invalid_argument("Conflicting Executor UB pool sizes");
        }
        if (!backendModeTestPinned) {
            (void)LoadUbBlockBackendModeFromEnv(/*taskPool=*/true);
        }
        const auto unit = GetEffectiveUnitBytesLocked(ActiveProviderLocked());
        if (unit < Alignment || unit % Alignment || bytes < unit) {
            throw std::invalid_argument("UB pool is smaller than one physical block");
        }
        // No Task, writer or BHJ creator may observe a partly configured pool.
        // The new worker takes this mutex before inspecting any of these fields.
        detail::PrepareOrdinaryAllocator();
        EnsureWorkerStartedLocked();
        unitBytes = unit;
        unitBytesAtomic.store(unit, std::memory_order_release);
        unifiedBudget = true;
        limit = bytes;
        limitAtomic.store(bytes, std::memory_order_release);
        detail::PublishOrdinaryLimit(bytes);
        wake.notify_all();
    }

    void ConfigurePoolLimit(uint64_t bytes, bool publish = true)
    {
        std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
        if (unifiedBudget && bytes != limit) {
            throw std::invalid_argument("Cannot override the Executor UB pool size");
        }
        if (!IsAcceptingAllocations()) {
            throw std::logic_error("Cannot configure UB pool budget after shutdown");
        }
        if (bytes != 0 && !backendModeTestPinned) {
            (void)LoadUbBlockBackendModeFromEnv(/*taskPool=*/false);
        }
        const uint64_t quantum = GetEffectiveUnitBytesLocked(ActiveProviderLocked());
        if (bytes != 0 && (quantum == 0 || bytes < quantum || bytes < Alignment)) {
            throw std::invalid_argument("UB pool budget must be at least one physical block");
        }
        if (!FitsBudgetLocked(bytes)) {
            throw std::invalid_argument("Invalid UB pool budget or budget below outstanding leases");
        }
        if (publish)
            detail::PrepareOrdinaryAllocator();
        unitBytes = quantum;
        unitBytesAtomic.store(quantum, std::memory_order_release);
        limit = bytes;
        limitAtomic.store(bytes, std::memory_order_release);
        if (bytes == 0 && borrowed == 0) {
            ordinaryBorrowHealth.store(static_cast<uint8_t>(BorrowHealth::Healthy), std::memory_order_release);
            ordinaryRetryAfterNs.store(0, std::memory_order_release);
        }
        if (bytes > 0) {
            EnsureWorkerStartedLocked();
            wake.notify_all();
        }
        if (publish)
            detail::PublishOrdinaryLimit(bytes);
    }

    void ConfigureIdleTimeoutMs(uint64_t timeoutMs)
    {
        std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
        idleTimeoutMs.store(timeoutMs, std::memory_order_release);
        idleTimeoutExplicitlySet = true;
        MarkIdleWorkLocked(/*notify=*/true);
    }

    uint64_t IdleTimeoutMs() const
    {
        return idleTimeoutMs.load(std::memory_order_acquire);
    }

    void ConfigureHugePage(bool enabled)
    {
        std::shared_ptr<UbBlockProvider> provider;
        {
            std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
            hugePageExplicit = true;
            hugePageEnabled.store(enabled, std::memory_order_release);
            provider = ActiveProviderLocked();
        }
        if (provider) {
            provider->SetHugePageEnabled(enabled);
        }
    }

    uint64_t OrdinaryBorrowed()
    {
        std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
        return borrowed;
    }

    bool IsMultiUnitBorrow(size_t bytes) const noexcept
    {
        const auto unit = unitBytesAtomic.load(std::memory_order_acquire);
        return unit && bytes > unit;
    }

    uint64_t Borrowed()
    {
        std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
        return borrowed;
    }

    bool IsOrdinaryBorrowUnavailable() const noexcept
    {
        return ordinaryBorrowHealth.load(std::memory_order_acquire) == static_cast<uint8_t>(BorrowHealth::Degraded);
    }

    uint64_t EffectiveOrdinaryCapacity(uint64_t configuredOrdinaryLimit) const
    {
        if (configuredOrdinaryLimit == 0)
            return 0;
        if (!IsAcceptingAllocations()) {
            return std::min(configuredOrdinaryLimit, ordinaryUsableAtomic.load(std::memory_order_acquire));
        }
        const uint64_t ordUsable = ordinaryUsableAtomic.load(std::memory_order_acquire);
        if (IsOrdinaryBorrowUnavailable()) {
            return std::min(configuredOrdinaryLimit, ordUsable);
        }
        const uint64_t phys = totalBorrowedAtomic.load(std::memory_order_acquire);
        const uint64_t totalLimit = limitAtomic.load(std::memory_order_acquire);
        const uint64_t unit = unitBytesAtomic.load(std::memory_order_acquire);

        const uint64_t ordRemain = configuredOrdinaryLimit > phys ? (configuredOrdinaryLimit - phys) : 0;
        const uint64_t totRemain =
            AfterPending(AfterPending(totalLimit, phys), broadcastHeld.load(std::memory_order_acquire));
        const uint64_t rawRemain =
            std::min(AfterPending(ordRemain, pendingOrdinaryAtomic.load(std::memory_order_acquire)),
                     AfterPending(totRemain, pendingBytesAtomic.load(std::memory_order_acquire)));
        const uint64_t borrowableNew = unit > 0 ? (rawRemain / unit * unit) : 0;
        const uint64_t capacity = ordUsable <= std::numeric_limits<uint64_t>::max() - borrowableNew ?
                                      (ordUsable + borrowableNew) :
                                      configuredOrdinaryLimit;
        return std::min(configuredOrdinaryLimit, capacity);
    }

    void RefreshClusterBorrowabilityNow()
    {
        std::unique_lock<std::recursive_mutex> lock(RemoteMemoryMutex());
        ProbeLocalMemoryPressureUnlocked(lock, /*ignoreInterval=*/true);
    }

    bool IsAcceptingAllocations() const
    {
        return lifecycleState.load(std::memory_order_acquire) == static_cast<uint8_t>(LifecycleState::Running);
    }

    std::shared_ptr<RemoteSpillBlock> Allocate(size_t bytes)
    {
        if (!IsAcceptingAllocations()) {
            return {};
        }
        if (bytes == 0 || bytes > std::numeric_limits<size_t>::max() - (Alignment - 1)) {
            return {};
        }
        auto block = std::make_shared<RemoteSpillBlock>();
        std::shared_ptr<UbBlockProvider> provider;
        std::list<std::shared_ptr<UbBlockProvider>> droppedProviders;
        std::unique_lock<std::recursive_mutex> lock(RemoteMemoryMutex());
        WaitSessionGateLocked(lock);
        if (!IsAcceptingAllocations())
            return {};
        if (auto reused = TryReuseIdleLocked(bytes, block)) {
            return reused;
        }
        if (limit == 0 || bytes > limit) {
            return {};
        }

        const int64_t entryNowNs = CurrentNs();
        uint64_t startFailureGen = ordinaryFailureGen;
        struct RetryProbeGuard {
            RemoteSpillPool& pool;
            std::unique_lock<std::recursive_mutex>& lock;
            bool active = false;

            void Release() noexcept
            {
                if (!active)
                    return;
                if (!lock.owns_lock()) {
                    lock.lock();
                }
                pool.ordinaryRetryProbeInFlight = false;
                active = false;
            }

            ~RetryProbeGuard()
            {
                Release();
            }
        } retryProbeGuard{*this, lock};

        auto admitBorrowAttempt = [&](int64_t checkNowNs) -> bool {
            if (!IsAcceptingAllocations() || sessionFinalizing) {
                return false;
            }
            if (ordinaryBorrowHealth.load(std::memory_order_acquire) == static_cast<uint8_t>(BorrowHealth::Degraded)) {
                if (checkNowNs < ordinaryRetryAfterNs.load(std::memory_order_acquire) ||
                    (!retryProbeGuard.active && ordinaryRetryProbeInFlight)) {
                    return false;
                }
                if (!retryProbeGuard.active) {
                    ordinaryRetryProbeInFlight = true;
                    retryProbeGuard.active = true;
                    startFailureGen = ordinaryFailureGen;
                }
            }
            return true;
        };

        if (!admitBorrowAttempt(entryNowNs))
            return {};

        provider = ActiveProviderLocked();
        const bool needsCreation = !provider;
        if (needsCreation)
            provider = CreateDynamicShmemProviderUnlocked(lock);
        if (!provider) {
            MarkBorrowFailureLocked();
            leaseFailCount.fetch_add(1, std::memory_order_relaxed);
            return {};
        }
        if (!admitBorrowAttempt(CurrentNs()))
            return {};
        // Only creation dropped the lock since the first idle scan. Always
        // recheck admission above, since process exit can close it without the lock.
        if (needsCreation) {
            if (auto reused = TryReuseIdleLocked(bytes, block))
                return reused;
        }

        const uint64_t unit = GetEffectiveUnitBytesLocked(provider);
        if (unit == 0 || bytes > std::numeric_limits<size_t>::max() - (unit - 1))
            return {};
        const size_t aligned = (bytes + unit - 1) / unit * unit;
        const bool dedicated = aligned > unit;
        const size_t capacity = dedicated ? aligned : static_cast<size_t>(unit);

        auto available = [&] {
            const uint64_t used = borrowed + reservedOrdinary;
            const uint64_t poolAvail = AfterPending(limit, used);
            const uint64_t totalAvail = AfterPending(poolAvail, broadcastHeld.load());
            return std::min(AfterPending(poolAvail, provider->PendingCategoryBytes(UbBlockCategory::Ordinary)),
                            AfterPending(totalAvail, provider->PendingReleaseBytes()));
        };

        // Deferred deletions can return quota even while we hold the pool mutex.
        // Compare and subtract the same reading, then resample after each unlock.
        auto recheckOrReuse = [&](std::shared_ptr<RemoteSpillBlock>& reusedOut) -> bool {
            if (!admitBorrowAttempt(CurrentNs()))
                return false;
            reusedOut = TryReuseIdleLocked(bytes, block);
            return true;
        };
        if (const auto remaining = available(); capacity > remaining) {
            std::shared_ptr<RemoteSpillBlock> reused;
            ReclaimUnlocked(lock, /*force=*/false, capacity - remaining);
            if (!recheckOrReuse(reused))
                return {};
            if (reused)
                return reused;
            if (capacity > available() && limit > 0) {
                // Reclaim empty TLS 4 MiB arenas pinned by long-lived idle threads before denying ordinary quota.
                lock.unlock();
                RunOrdinaryIdleCleanupHook(0);
                lock.lock();
                if (!recheckOrReuse(reused))
                    return {};
                if (reused)
                    return reused;
                if (const auto afterCleanup = available(); capacity > afterCleanup) {
                    ReclaimUnlocked(lock, /*force=*/false, capacity - afterCleanup);
                    if (!recheckOrReuse(reused))
                        return {};
                    if (reused)
                        return reused;
                }
            }
            if (capacity > available()) {
                return {};
            }
        }
        if (!IsAcceptingAllocations() || sessionFinalizing) {
            return {};
        }
        EnsureWorkerStartedLocked();

        // Pre-allocate map/list nodes and capture callbacks BEFORE touching reservations or in-flight counts (P1-5).
        const uint64_t leaseId = nextLeaseId++;
        std::map<uint64_t, Lease> staged;
        Lease stagedLease;
        stagedLease.bytes = capacity;
        stagedLease.active = true;
        stagedLease.dedicated = dedicated;
        stagedLease.providerSlot.emplace_back(provider);
        staged.emplace(leaseId, std::move(stagedLease));
        auto node = staged.extract(leaseId);
        // Ensure node's provider reference is detached to droppedProviders (destroyed after lock) on any early exit.
        struct NodeProviderDetachGuard {
            decltype(node)& leaseNode;
            std::list<std::shared_ptr<UbBlockProvider>>& dropped;
            ~NodeProviderDetachGuard() noexcept
            {
                if (!leaseNode.empty()) {
                    dropped.splice(dropped.end(), leaseNode.mapped().providerSlot);
                }
            }
        } nodeDetachGuard{node, droppedProviders};

        const auto onBeforeReserve = testHooks.onBeforeReserveCommitFn;
        const auto afterSdkMallocFn = testHooks.afterSdkMallocBeforeRelockFn;

        reservedOrdinary += capacity;
        ++inFlightSdkOps;

        struct AllocGuard {
            RemoteSpillPool& pool;
            std::unique_lock<std::recursive_mutex>& lock;
            size_t capacity;
            RetryProbeGuard& retry;
            bool active = true;

            void Release() noexcept
            {
                if (!active)
                    return;
                if (!lock.owns_lock())
                    lock.lock();
                pool.reservedOrdinary -= capacity;
                retry.Release();
                --pool.inFlightSdkOps;
                pool.opCv.notify_all();
                active = false;
            }

            ~AllocGuard()
            {
                Release();
            }
        } guard{*this, lock, capacity, retryProbeGuard};

        if (onBeforeReserve) {
            onBeforeReserve();
        }

        lock.unlock();
        void* address = nullptr;
        int status = -1;
        std::exception_ptr sdkException;
        UbBlockHandle acquiredHandle;
        std::string acquireFailureReason;
        try {
            UbBlockAcquireResult res =
                provider->AcquireBlockForPool(capacity, /*preferLocal=*/true, dedicated, UbBlockCategory::Ordinary);
            status = res.status;
            if (res.Ok() && res.handle.bytes == capacity) {
                acquiredHandle = std::move(res.handle);
                address = acquiredHandle.ptr;
            } else {
                if (res.Ok() && res.handle.bytes != capacity) {
                    acquireFailureReason = "unexpected block size";
                    status = -1;
                } else {
                    acquireFailureReason = std::move(res.failureReason);
                    if (status == 0) {
                        status = -1;
                    }
                }
                if (res.handle.Valid()) {
                    (void)provider->ReleaseBlock(std::move(res.handle));
                }
            }
            if (afterSdkMallocFn) {
                afterSdkMallocFn();
            }
        } catch (...) {
            sdkException = std::current_exception();
        }
        lock.lock();

        RefreshPendingBytesLocked();
        // A complete dynamic handle means AcquireBlockForPool succeeded and
        // only the post-acquire hook threw. Give the block its normal owner
        // before rethrowing, so unwinding can return it outside the lock.
        if (sdkException && !acquiredHandle.Valid()) {
            MarkBorrowFailureLocked();
            leaseFailCount.fetch_add(1, std::memory_order_relaxed);
            std::rethrow_exception(sdkException);
        }

        if (status != 0 || address == nullptr) {
            leaseFailCount.fetch_add(1, std::memory_order_relaxed);
            // A rejected entrance during session close is not a provider outage.
            if (status != ESHUTDOWN)
                MarkBorrowFailureLocked();
            guard.Release();
            lock.unlock();
            std::fprintf(stderr, "remote-memory: dynamic_shmem acquire failed bytes=%zu status=%d reason=%s\n",
                         capacity, status, acquireFailureReason.c_str());
            return {};
        }

        const UbBlockLocality logLocality = acquiredHandle.locality;
        char logHost[256]{};
        std::snprintf(logHost, sizeof(logHost), "%s", acquiredHandle.hostName.c_str());
        node.mapped().address = address;
        node.mapped().bytes = capacity;
        node.mapped().dedicated = dedicated || acquiredHandle.dedicated;
        node.mapped().blockHandle = std::move(acquiredHandle);
        auto inserted = activeLeases.insert(std::move(node));
        if (!inserted.inserted) {
            // Defensive rollback (leaseId is strictly monotonic, so this should never occur).
            UbBlockHandle rollbackHandle;
            if (!inserted.node.empty()) {
                rollbackHandle = std::move(inserted.node.mapped().blockHandle);
                droppedProviders.splice(droppedProviders.end(), inserted.node.mapped().providerSlot);
            }
            lock.unlock();
            if (provider && rollbackHandle.Valid()) {
                (void)provider->ReleaseBlock(std::move(rollbackHandle));
            }
            lock.lock();
            leaseFailCount.fetch_add(1, std::memory_order_relaxed);
            return {};
        }

        AddBorrowedLocked(capacity, /*addUsable=*/true);
        // Only clear degraded health if no newer failure happened while this acquire was in flight.
        if (startFailureGen == ordinaryFailureGen) {
            ordinaryBorrowHealth.store(static_cast<uint8_t>(BorrowHealth::Healthy), std::memory_order_release);
            ordinaryRetryAfterNs.store(0, std::memory_order_release);
        }
        leaseMallocCount.fetch_add(1, std::memory_order_relaxed);
        block->address = static_cast<uint8_t*>(address);
        block->capacity = capacity;
        block->leaseId = leaseId;
        block->local = logLocality != UbBlockLocality::RemoteUbShmem;

        guard.Release();
        const auto loggedBorrowed = borrowed;
        lock.unlock();

        std::fprintf(stderr,
                     "remote-memory: acquired %zu MiB id=%llu at %p, borrowed now %llu MiB category=ordinary "
                     "locality=%s host=%s%s\n",
                     capacity >> 20, static_cast<unsigned long long>(leaseId), address,
                     static_cast<unsigned long long>(loggedBorrowed >> 20), LocalityName(logLocality),
                     logHost[0] == '\0' ? "local" : logHost, dedicated ? " dedicated=true" : "");
        if (sdkException)
            std::rethrow_exception(sdkException);
        return block;
    }

    void Return(void* address, uint64_t leaseId)
    {
        bool notifyNow = false;
        bool reclaimDedicatedNow = false;
        std::shared_ptr<UbBlockProvider> dedicatedProvider;
        UbBlockHandle dedicatedHandle;
        {
            std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
            auto lease = activeLeases.find(leaseId);
            if (lease != activeLeases.end() && lease->second.address == address) {
                lease->second.active = false;
                lease->second.idleSinceNs = CurrentNs();
                if (lease->second.dedicated && DedicatedIdleMsLocked(lease->second) == 0) {
                    if (!lease->second.releasingInFlight) {
                        bool stagedCopyOk = false;
                        try {
                            dedicatedProvider = lease->second.Provider();
                            dedicatedHandle = lease->second.blockHandle;
                            stagedCopyOk = true;
                        } catch (...) {
                            dedicatedProvider.reset();
                            dedicatedHandle = {};
                            stagedCopyOk = false;
                        }
                        if (stagedCopyOk) {
                            auto node = activeLeases.extract(lease);
                            if (!node.empty()) {
                                node.mapped().releasingInFlight = true;
                                ordinaryUsable -= node.mapped().bytes;
                                ordinaryUsableAtomic.store(ordinaryUsable, std::memory_order_release);
                                retiringLeases.insert(std::move(node));
                                ++inFlightSdkOps;
                                reclaimDedicatedNow = true;
                            }
                        } else {
                            // Fall back to worker reclamation if copying handle metadata hit OOM.
                            notifyNow = true;
                            MarkIdleWorkLocked();
                        }
                    }
                } else if (ShouldWakeWorkerOnReturnLocked(lease->second)) {
                    notifyNow = true;
                    MarkIdleWorkLocked();
                }
            }
        }
        if (reclaimDedicatedNow) {
            int status = -1;
            const ReclaimOutcome outcome =
                ReleaseSingleProviderBlockUnlocked(dedicatedProvider, std::move(dedicatedHandle), status, leaseId);
            dedicatedProvider.reset();
            std::list<std::shared_ptr<UbBlockProvider>> droppedProviders;
            {
                std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
                auto it = retiringLeases.find(leaseId);
                if (it != retiringLeases.end()) {
                    bool usableChanged = false;
                    bool needWake = false;
                    SettleReleasedLeaseLocked(it, outcome, /*fromQuarantine=*/false, droppedProviders, usableChanged,
                                              needWake);
                    if (usableChanged) {
                        ordinaryUsableAtomic.store(ordinaryUsable, std::memory_order_release);
                    }
                    if (needWake && !workerStopRequested && IsAcceptingAllocations()) {
                        notifyNow = true;
                        MarkIdleWorkLocked();
                    }
                }
                --inFlightSdkOps;
                opCv.notify_all();
            }
            droppedProviders.clear();
        }
        if (notifyNow) {
            wake.notify_all();
        }
    }

    void EnsureInitialized()
    {
        std::unique_lock<std::recursive_mutex> lock(RemoteMemoryMutex());
        EnterSessionLocked(lock, /*countOp=*/false);
    }

    void BeginExternalSdkSessionOp()
    {
        std::unique_lock<std::recursive_mutex> lock(RemoteMemoryMutex());
        if (sessionFinalizing && IsAcceptingAllocations() && testHooks.onSessionFinalizeWaitFn) {
            auto fn = testHooks.onSessionFinalizeWaitFn;
            fn();
        }
        EnterSessionLocked(lock, /*countOp=*/true);
    }

    void EndExternalSdkSessionOp() noexcept
    {
        std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
        --inFlightSdkOps;
        opCv.notify_all();
    }

    // Session-level finalize: cleans current idle leases/shared objects while allowing future sessions.
    bool Finalize()
    {
        return FinalizePoolInternal(/*terminalExit=*/false);
    }

    // Terminal JVM shutdown: permanently stops new allocations/init/reconfig, stops & joins worker outside lock,
    // drains in-flight SDK operations, cleans idle leases, and calls detail::UbSdk().finalize().
    bool ShutdownForExit()
    {
        return FinalizePoolInternal(/*terminalExit=*/true);
    }

    void ClearIdle()
    {
        std::unique_lock<std::recursive_mutex> lock(RemoteMemoryMutex());
        opCv.wait(lock, [this] { return inFlightSdkOps == 0; });
        ReclaimUnlocked(lock, /*force=*/true, 0);
        opCv.wait(lock, [this] { return inFlightSdkOps == 0; });
    }

    RemoteLeaseStats Stats()
    {
        RemoteLeaseStats stats;
        std::shared_ptr<UbBlockProvider> provider;
        {
            std::lock_guard<std::recursive_mutex> guard(RemoteMemoryMutex());
            provider = ActiveProviderLocked();
            stats.leaseMallocCount = leaseMallocCount.load(std::memory_order_relaxed);
            stats.idleReuseCount = idleReuseCount.load(std::memory_order_relaxed);
            stats.leaseFreeCount = leaseFreeCount.load(std::memory_order_relaxed);
            stats.leaseFailCount = leaseFailCount.load(std::memory_order_relaxed);
            stats.borrowedBytes = borrowed;
            stats.peakBorrowedBytes = peakBorrowed;
            stats.ordinaryBorrowedBytes = borrowed;
            stats.broadcastHeldBytes = broadcastHeld.load();
            stats.ordinaryUsableBytes = ordinaryUsable;
            stats.ordinaryLiveBytes = GetOrdinaryRemoteLiveBytes();
            stats.peakOrdinaryLiveBytes = GetOrdinaryRemotePeakLiveBytes();
            stats.idleTimeoutMs = idleTimeoutMs.load(std::memory_order_relaxed);
            const bool req = !hugePageExplicit ? ResolveDynamicShmemConfigLocked().hugePageEnabled :
                                                 hugePageEnabled.load(std::memory_order_acquire);
            stats.hugePageRequested = req;
            stats.hugePageActive = req;
            stats.borrowUnavailable = IsOrdinaryBorrowUnavailable();
            stats.borrowDowngradeCount = borrowDowngradeCount.load(std::memory_order_relaxed);
            stats.quarantineLeaseCount = retiringLeases.size();
            stats.reservedOrdinaryBytes = reservedOrdinary;
            stats.inFlightSdkOps = inFlightSdkOps;
        }
        if (provider) {
            stats.hugePageActive = provider->GetStats().hugePageActive;
        }
        return stats;
    }

    bool NeedsExitShutdown() const noexcept
    {
        return everInitialized.load(std::memory_order_acquire) || HasSharedMemoryObjects();
    }

private:
    struct Lease {
        void* address = nullptr;
        size_t bytes = 0;
        bool active = false;
        bool releasingInFlight = false;
        QuarantineState quarantine = QuarantineState::None;
        int64_t idleSinceNs = 0;
        bool dedicated = false;
        UbBlockHandle blockHandle;
        // Single-element list enables O(1) noexcept zero-allocation splice() into lock-external drop lists.
        std::list<std::shared_ptr<UbBlockProvider>> providerSlot;

        std::shared_ptr<UbBlockProvider> Provider() const noexcept
        {
            return providerSlot.empty() ? std::shared_ptr<UbBlockProvider>{} : providerSlot.front();
        }
    };

    RemoteSpillPool() = default;

    // RAII guard for unlocked SDK/provider operations: restores lock, clears flag, decrements counters, notifies opCv.
    struct OpScope {
        RemoteSpillPool& pool;
        std::unique_lock<std::recursive_mutex>& lock;
        bool* flag = nullptr;
        uint64_t* extraCounter = nullptr;
        bool countInFlight = true;
        bool active = true;

        OpScope(RemoteSpillPool& p, std::unique_lock<std::recursive_mutex>& l, bool* f = nullptr,
                uint64_t* extra = nullptr, bool inFlight = true, bool enabled = true) noexcept
            : pool(p),
              lock(l),
              flag(f),
              extraCounter(extra),
              countInFlight(inFlight),
              active(enabled)
        {
            if (!active)
                return;
            if (flag)
                *flag = true;
            if (countInFlight)
                ++pool.inFlightSdkOps;
            if (extraCounter)
                ++(*extraCounter);
        }
        OpScope(const OpScope&) = delete;
        OpScope& operator=(const OpScope&) = delete;
        ~OpScope() noexcept
        {
            if (!active)
                return;
            if (!lock.owns_lock())
                lock.lock();
            if (flag)
                *flag = false;
            if (extraCounter)
                --(*extraCounter);
            if (countInFlight)
                --pool.inFlightSdkOps;
            pool.opCv.notify_all();
        }
    };

    void WaitSessionGateLocked(std::unique_lock<std::recursive_mutex>& lock)
    {
        opCv.wait(lock, [this] {
            return (!sessionFinalizing && !sdkInitInProgress && !sdkFinalizeInProgress) || !IsAcceptingAllocations();
        });
    }

    void EnterSessionLocked(std::unique_lock<std::recursive_mutex>& lock, bool countOp)
    {
        WaitSessionGateLocked(lock);
        if (!IsAcceptingAllocations())
            throw std::runtime_error("UB remote memory is shutting down");
        if (!InitializeSession(lock) || !IsAcceptingAllocations() || sessionFinalizing) {
            throw std::runtime_error("UB SDK initialization failed or session closing");
        }
        if (countOp)
            ++inFlightSdkOps;
    }

    void AddBorrowedLocked(size_t bytes, bool addUsable) noexcept
    {
        borrowed += bytes;
        totalBorrowedAtomic.store(borrowed, std::memory_order_release);
        if (borrowed > peakBorrowed)
            peakBorrowed = borrowed;
        if (addUsable) {
            ordinaryUsable += bytes;
            ordinaryUsableAtomic.store(ordinaryUsable, std::memory_order_release);
        }
    }

    void SubBorrowedLocked(size_t bytes) noexcept
    {
        borrowed -= bytes;
        totalBorrowedAtomic.store(borrowed, std::memory_order_release);
    }

    void MarkIdleWorkLocked(bool notify = false) noexcept
    {
        idleWorkPending = true;
        ++reclaimEpoch;
        if (notify)
            wake.notify_all();
    }

    static int InvokeDefaultUbSdkInit()
    {
#ifdef ENABLE_REMOTE_MEMORY
        // C stdio is safe for SDK threads that have never attached to the JVM.
        int status = detail::UbSdk().set_extern_logger([](int level, const char* message) {
            if (message != nullptr)
                std::fprintf(stderr, "ubs-mem: level=%d %s\n", level, message);
        });
        if (status != 0) {
            std::fprintf(stderr, "remote-memory: SDK logger setup failed status=%d\n", status);
            return status;
        }
        ubsmem_options_t options{};
        status = detail::UbSdk().init_attributes(&options);
        if (status == 0)
            status = detail::UbSdk().initialize(&options);
        if (status != 0) {
            std::fprintf(stderr, "remote-memory: SDK initialization failed status=%d\n", status);
        }
        return status;
#else
        return -1;
#endif
    }

    static int InvokeDefaultUbSdkFinalize()
    {
#ifdef ENABLE_REMOTE_MEMORY
        return detail::UbSdk().finalize();
#else
        return 0;
#endif
    }

    void ShutdownReplacedDefaultProvider(std::shared_ptr<UbBlockProvider>&& oldDefaultProvider)
    {
        if (!oldDefaultProvider) {
            return;
        }
        // The coordinator alone owns the process-wide initialized flag.
        (void)oldDefaultProvider->Shutdown();
        oldDefaultProvider.reset();
    }

    bool FinalizePoolInternal(bool terminalExit)
    {
        std::unique_lock<std::recursive_mutex> lock(RemoteMemoryMutex());
        auto checkTerminal = [&]() -> std::pair<bool, bool> {
            const auto state = static_cast<LifecycleState>(lifecycleState.load(std::memory_order_acquire));
            if (state == LifecycleState::Closed)
                return {true, true};
            if (!terminalExit && state == LifecycleState::Closing) {
                lock.unlock();
                const bool res = FinalizePoolInternal(/*terminalExit=*/true);
                lock.lock();
                return {true, res};
            }
            return {false, false};
        };

        if (terminalExit) {
            if (lifecycleState.load(std::memory_order_acquire) == static_cast<uint8_t>(LifecycleState::Closed)) {
                return true;
            }
            lifecycleState.store(static_cast<uint8_t>(LifecycleState::Closing), std::memory_order_release);
            workerStopRequested = true;
            opCv.notify_all();
            wake.notify_all();
            StopWorkerUnlocked(lock);
        } else {
            if (auto early = checkTerminal(); early.first)
                return early.second;
            opCv.wait(lock, [this] { return !sessionFinalizing || !IsAcceptingAllocations(); });
            if (auto early = checkTerminal(); early.first)
                return early.second;
        }

        OpScope sfGuard(*this, lock, &sessionFinalizing, nullptr, /*inFlight=*/false, /*enabled=*/!terminalExit);
        if (!terminalExit)
            opCv.notify_all();

        lock.unlock();
        RunOrdinaryIdleCleanupHook(0);
        lock.lock();

        if (!terminalExit) {
            if (auto early = checkTerminal(); early.first)
                return early.second;
            if (testHooks.onBeforeFinalizeIdleCheckFn) {
                auto hook = testHooks.onBeforeFinalizeIdleCheckFn;
                lock.unlock();
                hook();
                lock.lock();
                if (auto early = checkTerminal(); early.first)
                    return early.second;
            }
        }

        auto waitIdle = [&] {
            opCv.wait(lock, [this] { return inFlightSdkOps == 0 && !sdkInitInProgress && !sdkFinalizeInProgress; });
        };
        waitIdle();
        ReclaimUnlocked(lock, /*force=*/true, 0);
        waitIdle();

        if (terminalExit &&
            lifecycleState.load(std::memory_order_acquire) == static_cast<uint8_t>(LifecycleState::Closed)) {
            return true;
        }
        if (!activeLeases.empty() || !retiringLeases.empty() || HasSharedMemoryObjects()) {
            return false;
        }

        auto provider = ActiveProviderLocked();
        bool providerOk = true;
        if (provider) {
            OpScope psg(*this, lock, nullptr, &providerShutdownOps);
            lock.unlock();
            providerOk = provider->Shutdown();
            provider.reset();
            lock.lock();
            RefreshPendingBytesLocked();
        }
        if (!providerOk || HasSharedMemoryObjects()) {
            return false;
        }

        if (sdkProviderUsers != 0)
            return false;
        if (initialized) {
            const auto finalizeFn = testHooks.finalizeFn;
            OpScope fg(*this, lock, &sdkFinalizeInProgress);
            lock.unlock();
            const int status = finalizeFn ? finalizeFn() : InvokeDefaultUbSdkFinalize();
            lock.lock();
            if (status != 0)
                return false;
        }

        initialized = false;
        initializedAtomic.store(false, std::memory_order_release);
        localMemoryPressured.store(false, std::memory_order_release);
        pressureProbeNextAllowedNs = 0;
        if (terminalExit) {
            lifecycleState.store(static_cast<uint8_t>(LifecycleState::Closed), std::memory_order_release);
        } else {
            ordinaryBorrowHealth.store(static_cast<uint8_t>(BorrowHealth::Healthy), std::memory_order_release);
            ordinaryRetryAfterNs.store(0, std::memory_order_release);
        }
        return true;
    }

    UbDynamicShmemConfig ResolveDynamicShmemConfigLocked() const
    {
        UbDynamicShmemConfig cfg;
        if (dynamicShmemConfigOverridden) {
            cfg = dynamicShmemConfigOverride;
        } else {
            if (!dynamicShmemConfigCached) {
                cachedDynamicShmemConfig = LoadUbDynamicShmemConfigFromEnv();
                dynamicShmemConfigCached = true;
            }
            cfg = cachedDynamicShmemConfig;
        }
        if (cfg.localMode == UbShmemLocalMode::OsMmap) {
            cfg.localMode = UbShmemLocalMode::UbLocal;
        }
        return cfg;
    }

    std::shared_ptr<UbBlockProvider> ActiveProviderLocked() const
    {
        return testProviderOverride ? testProviderOverride : dynamicShmemProvider;
    }

    static uint64_t AfterPending(uint64_t available, uint64_t pending) noexcept
    {
        return available > pending ? available - pending : 0;
    }

    bool FitsBudgetLocked(uint64_t cap) const noexcept
    {
        const auto& provider = testProviderOverride ? testProviderOverride : dynamicShmemProvider;
        const auto fits = [](uint64_t budget, uint64_t used, uint64_t pending) {
            return used <= budget && pending <= budget - used;
        };
        const uint64_t used = borrowed + reservedOrdinary;
        return cap >= broadcastHeld.load() && fits(cap - broadcastHeld.load(), used, PendingBytesLocked()) &&
               fits(cap, used, provider ? provider->PendingCategoryBytes(UbBlockCategory::Ordinary) : 0);
    }

    uint64_t PendingBytesLocked() const noexcept
    {
        const auto& provider = testProviderOverride ? testProviderOverride : dynamicShmemProvider;
        return provider ? provider->PendingReleaseBytes() : 0;
    }

    void RefreshPendingBytesLocked() noexcept
    {
        const auto& provider = testProviderOverride ? testProviderOverride : dynamicShmemProvider;
        const auto pending = PendingBytesLocked();
        const auto previous = pendingBytesAtomic.exchange(pending, std::memory_order_acq_rel);
        if (unifiedBudget && pending < previous)
            detail::NotifyUbCapacityReturned();
        pendingOrdinaryAtomic.store(provider ? provider->PendingCategoryBytes(UbBlockCategory::Ordinary) : 0,
                                    std::memory_order_release);
    }

    uint64_t GetEffectiveUnitBytesLocked(const std::shared_ptr<UbBlockProvider>& provider) const
    {
        auto validUnit = [](uint64_t u) {
            return u >= Alignment && u % Alignment == 0;
        };
        if (provider) {
            const uint64_t pUnit = provider->UnitBytes();
            if (validUnit(pUnit))
                return pUnit;
        }
        const UbDynamicShmemConfig cfg = ResolveDynamicShmemConfigLocked();
        if (validUnit(cfg.unitBytes))
            return cfg.unitBytes;
        return kUbDynShmemDefaultUnitBytes;
    }

    std::shared_ptr<UbBlockProvider> CreateDynamicShmemProviderUnlocked(std::unique_lock<std::recursive_mutex>& lock)
    {
        UbDynamicShmemConfig cfg = ResolveDynamicShmemConfigLocked();
        if (hugePageExplicit)
            cfg.hugePageEnabled = hugePageEnabled.load(std::memory_order_acquire);
        lock.unlock();
        std::shared_ptr<UbBlockProvider> created;
        try {
            created = CreateDynamicShmemBlockProvider(cfg);
        } catch (...) {
            lock.lock();
            throw;
        }
        lock.lock();
        opCv.wait(lock, [this] { return !sessionFinalizing || !IsAcceptingAllocations(); });
        std::shared_ptr<UbBlockProvider> result;
        if (IsAcceptingAllocations()) {
            if (testProviderOverride) {
                result = testProviderOverride;
            } else {
                if (!dynamicShmemProvider) {
                    dynamicShmemProvider = std::move(created);
                    // Reconcile a concurrent explicit update across construction.
                    if (hugePageExplicit && cfg.hugePageEnabled != hugePageEnabled.load(std::memory_order_acquire)) {
                        auto published = dynamicShmemProvider;
                        lock.unlock();
                        published->SetHugePageEnabled(hugePageEnabled.load(std::memory_order_acquire));
                        published.reset();
                        lock.lock();
                    }
                }
                result = dynamicShmemProvider;
            }
        }
        if (created) {
            lock.unlock();
            created.reset();
            lock.lock();
        }
        return result;
    }

    // Large ordinary mappings are short-lived size classes, not extra hot
    // slots. They stay fully charged and are first to go on a quota miss.
    uint64_t DedicatedIdleMsLocked(const Lease& lease) const
    {
        const uint64_t unit = unitBytes ? unitBytes : GetEffectiveUnitBytesLocked(ActiveProviderLocked());
        if (!unifiedBudget || lease.bytes <= unit || !IsAcceptingAllocations() || sessionFinalizing) {
            return 0;
        }
        const bool local = lease.blockHandle.IsLocal();
        if (local && localMemoryPressured.load(std::memory_order_acquire))
            return 0;
        const auto cfg = ResolveDynamicShmemConfigLocked();
        const auto ms = local ? cfg.localIdleMs : cfg.remoteIdleMs;
        return idleTimeoutExplicitlySet ? std::min(ms, idleTimeoutMs.load(std::memory_order_acquire)) : ms;
    }

    bool ShouldWakeWorkerOnReturnLocked(const Lease& lease) const
    {
        const UbDynamicShmemConfig cfg = ResolveDynamicShmemConfigLocked();
        if (idleTimeoutExplicitlySet && idleTimeoutMs.load(std::memory_order_acquire) == 0) {
            return true;
        }
        if (lease.blockHandle.IsRemote() && cfg.remoteIdleMs == 0) {
            return true;
        }
        if (lease.blockHandle.IsLocal() &&
            (localMemoryPressured.load(std::memory_order_acquire) || cfg.localIdleMs == 0)) {
            return true;
        }
        return false;
    }

    void ProbeLocalMemoryPressureUnlocked(std::unique_lock<std::recursive_mutex>& lock, bool ignoreInterval)
    {
        if (sessionFinalizing || !IsAcceptingAllocations())
            return;
        auto provider = ActiveProviderLocked();
        if (!provider) {
            localMemoryPressured.store(false, std::memory_order_release);
            return;
        }
        const UbDynamicShmemConfig cfg = ResolveDynamicShmemConfigLocked();
        const uint64_t intervalMs = std::clamp<uint64_t>(
            cfg.localMemSampleIntervalMs == 0 ? 1000ULL : cfg.localMemSampleIntervalMs, 100ULL, 2000ULL);
        const int64_t curNs = CurrentNs();
        if (!ignoreInterval && curNs < pressureProbeNextAllowedNs) {
            lock.unlock();
            provider.reset();
            lock.lock();
            return;
        }
        OpScope guard(*this, lock);
        lock.unlock();
        bool pressured = false;
        try {
            pressured = provider->IsLocalMemoryPressured();
        } catch (...) {
            pressured = false;
        }
        provider.reset();
        lock.lock();
        if (!IsAcceptingAllocations())
            return;
        localMemoryPressured.store(pressured, std::memory_order_release);
        pressureProbeNextAllowedNs = CurrentNs() + static_cast<int64_t>(intervalMs) * 1000000LL;
    }

    void RunProviderBackgroundMaintenanceUnlocked(std::unique_lock<std::recursive_mutex>& lock)
    {
        if (sessionFinalizing || !IsAcceptingAllocations())
            return;
        auto provider = ActiveProviderLocked();
        if (!provider)
            return;
        OpScope guard(*this, lock);
        lock.unlock();
        try {
            provider->RunBackgroundMaintenance();
        } catch (...) {
        }
        provider.reset();
        lock.lock();
        RefreshPendingBytesLocked();
    }

    void EnsureWorkerStartedLocked()
    {
        if (!IsAcceptingAllocations() || workerStopRequested || worker || workerJoining)
            return;
        if (testHooks.beforeWorkerStartFn)
            testHooks.beforeWorkerStartFn();
#if !defined(__linux__) || !defined(__GLIBC__)
        workerTlsDone.store(false, std::memory_order_relaxed);
#endif
        pthread_t thread;
        const int rc = pthread_create(
            &thread, nullptr,
            [](void* arg) -> void* {
                auto* pool = static_cast<RemoteSpillPool*>(arg);
#if !defined(__linux__) || !defined(__GLIBC__)
                // Platforms without tryjoin: construct first so worker-local C++ objects
                // finish destruction before the process-exit handler can join.
                struct Completion {
                    std::atomic<bool>& done;
                    ~Completion()
                    {
                        done.store(true, std::memory_order_release);
                    }
                };
                thread_local Completion completion{pool->workerTlsDone};
#endif
                pool->WorkerLoop();
                return nullptr;
            },
            this);
        if (rc != 0)
            throw std::system_error(rc, std::generic_category(), "starting remote memory worker");
        worker = thread;
        everInitialized.store(true, std::memory_order_release);
    }

    void StopWorkerUnlocked(std::unique_lock<std::recursive_mutex>& lock)
    {
        workerStopRequested = true;
        wake.notify_all();
        if (worker && !workerJoining) {
            workerJoining = true;
            const pthread_t toJoin = *worker;
            lock.unlock();
            const int rc = pthread_join(toJoin, nullptr);
            lock.lock();
            workerJoining = false;
            if (rc == 0)
                worker.reset();
            opCv.notify_all();
            if (rc != 0)
                throw std::system_error(rc, std::generic_category(), "joining remote memory worker");
        } else if (workerJoining) {
#if defined(__linux__) && defined(__GLIBC__)
            opCv.wait(lock, [this] { return !workerJoining; });
#else
            // An exit join can notify between our predicate check and the wait.
            while (workerJoining)
                opCv.wait_for(lock, std::chrono::milliseconds(5));
#endif
        }
    }

    void WorkerLoop()
    {
        std::unique_lock<std::recursive_mutex> lock(RemoteMemoryMutex());
        uint64_t seenEpoch = reclaimEpoch;
        uint64_t lastIdleSummaryMallocs = 0;
        int64_t lastIdleSummaryNs = 0;
        constexpr int64_t kIdleSummaryMinIntervalNs = 60LL * 1000LL * 1000LL * 1000LL;
        auto stopping = [this] {
            return workerStopRequested || !IsAcceptingAllocations();
        };
        while (!stopping()) {
            const uint64_t timeoutMs = idleTimeoutMs.load(std::memory_order_acquire);
            if (!idleWorkPending && reclaimEpoch == seenEpoch) {
                const UbDynamicShmemConfig cfg = ResolveDynamicShmemConfigLocked();
                uint64_t minInterval = std::clamp<uint64_t>(
                    cfg.localMemSampleIntervalMs == 0 ? 1000ULL : cfg.localMemSampleIntervalMs, 100ULL, 2000ULL);
                if (cfg.remoteIdleMs > 0)
                    minInterval = std::min(minInterval, cfg.remoteIdleMs);
                if (cfg.localIdleMs > 0)
                    minInterval = std::min(minInterval, cfg.localIdleMs);
                if (idleTimeoutExplicitlySet && timeoutMs > 0)
                    minInterval = std::min(minInterval, timeoutMs);
                const uint64_t pollMs = std::clamp<uint64_t>(minInterval / 2, 20ULL, 1000ULL);
                wake.wait_for(lock, std::chrono::milliseconds(pollMs),
                              [&] { return stopping() || idleWorkPending || reclaimEpoch != seenEpoch; });
            }
            if (stopping())
                break;
            seenEpoch = reclaimEpoch;
            idleWorkPending = false;
            const uint64_t curTimeoutMs = idleTimeoutMs.load(std::memory_order_acquire);
            const bool cleanEmptyArenas = limit > 0;
            try {
                ProbeLocalMemoryPressureUnlocked(lock, /*ignoreInterval=*/false);
                if (stopping())
                    break;
                if (cleanEmptyArenas) {
                    uint64_t arenaIdleMs = 0;
                    if (!localMemoryPressured.load(std::memory_order_acquire)) {
                        const UbDynamicShmemConfig cfg = ResolveDynamicShmemConfigLocked();
                        arenaIdleMs = std::min(GetEmptyTlsArenaIdleMs(), cfg.remoteIdleMs);
                        if (idleTimeoutExplicitlySet)
                            arenaIdleMs = std::min(arenaIdleMs, curTimeoutMs);
                    }
                    lock.unlock();
                    RunOrdinaryIdleCleanupHook(arenaIdleMs);
                    lock.lock();
                }
                if (stopping())
                    break;
                ReclaimUnlocked(lock, /*force=*/false, 0, /*fromWorker=*/true);
                if (!stopping()) {
                    RunProviderBackgroundMaintenanceUnlocked(lock);
                }
                auto idle = [&] {
                    return !workerStopRequested && IsAcceptingAllocations() && !sessionFinalizing && borrowed == 0 &&
                           activeLeases.empty() && retiringLeases.empty() && inFlightSdkOps == 0 &&
                           reservedOrdinary == 0 && PendingBytesLocked() == 0;
                };
                if (idle()) {
                    const uint64_t curMallocs = leaseMallocCount.load(std::memory_order_relaxed);
                    const int64_t nowSummaryNs = CurrentNs();
                    const bool rateLimitOk = (lastIdleSummaryMallocs == 0) ||
                                             (nowSummaryNs >= lastIdleSummaryNs &&
                                              (nowSummaryNs - lastIdleSummaryNs) >= kIdleSummaryMinIntervalNs);
                    if (curMallocs > lastIdleSummaryMallocs && rateLimitOk) {
                        const auto failures = leaseFailCount.load(std::memory_order_relaxed);
                        lock.unlock();
                        const std::string summary = FormatRemoteLeaseStatsSummary();
                        lock.lock();
                        if (!idle() || curMallocs != leaseMallocCount.load(std::memory_order_relaxed) ||
                            failures != leaseFailCount.load(std::memory_order_relaxed))
                            continue;
                        lastIdleSummaryMallocs = curMallocs;
                        lastIdleSummaryNs = CurrentNs();
                        lock.unlock();
                        std::fprintf(stderr, "remote-memory: idle-summary %s\n", summary.c_str());
                        lock.lock();
                    }
                }
            } catch (const std::exception& failure) {
                if (!lock.owns_lock()) {
                    lock.lock();
                }
                std::fprintf(stderr, "remote-memory: worker caught recoverable exception: %s\n", failure.what());
            } catch (...) {
                if (!lock.owns_lock()) {
                    lock.lock();
                }
                std::fprintf(stderr, "remote-memory: worker caught recoverable unknown exception\n");
            }
        }
    }

    void MarkBorrowFailureLocked()
    {
        const int64_t until = CurrentNs() + RetryDelayNs;
        const bool wasUnavailable = IsOrdinaryBorrowUnavailable();
        ++ordinaryFailureGen;
        ordinaryBorrowHealth.store(static_cast<uint8_t>(BorrowHealth::Degraded), std::memory_order_release);
        ordinaryRetryAfterNs.store(until, std::memory_order_release);
        if (!wasUnavailable) {
            borrowDowngradeCount.fetch_add(1, std::memory_order_relaxed);
        }
    }

    std::shared_ptr<RemoteSpillBlock> TryReuseIdleLocked(size_t bytes, const std::shared_ptr<RemoteSpillBlock>& block)
    {
        const uint64_t unit = unitBytes ? unitBytes : GetEffectiveUnitBytesLocked(ActiveProviderLocked());
        auto bestLocal = activeLeases.end();
        auto bestRemote = activeLeases.end();
        for (auto it = activeLeases.begin(); it != activeLeases.end(); ++it) {
            const auto& lease = it->second;
            if (lease.active || lease.releasingInFlight || lease.quarantine != QuarantineState::None ||
                lease.bytes < bytes) {
                continue;
            }
            // For a multiple of the unit, this is ceil(bytes / unit) * unit
            // without overflow. Do not let small allocations pin a large block.
            if (lease.dedicated && (lease.bytes - bytes >= unit || DedicatedIdleMsLocked(lease) == 0)) {
                continue;
            }
            auto& slot = lease.blockHandle.IsLocal() ? bestLocal : bestRemote;
            if (slot == activeLeases.end() || lease.idleSinceNs > slot->second.idleSinceNs)
                slot = it;
        }
        auto best = (bestLocal != activeLeases.end()) ? bestLocal : bestRemote;
        if (best == activeLeases.end())
            return {};
        idleReuseCount.fetch_add(1, std::memory_order_relaxed);
        const bool isLocal = best->second.blockHandle.IsLocal();
        (isLocal ? localIdleReuseCount : remoteIdleReuseCount).fetch_add(1, std::memory_order_relaxed);
        best->second.active = true;
        block->address = static_cast<uint8_t*>(best->second.address);
        block->capacity = best->second.bytes;
        block->leaseId = best->first;
        block->local = isLocal;
        return block;
    }

    static ReclaimOutcome ReleaseSingleProviderBlockUnlocked(const std::shared_ptr<UbBlockProvider>& provider,
                                                             UbBlockHandle&& handle, int& outStatus,
                                                             uint64_t leaseId) noexcept
    {
        outStatus = -1;
        if (!provider)
            return ReclaimOutcome::Failed;
        const auto address = handle.ptr;
        const auto bytes = handle.bytes;
        const auto locality = handle.locality;
        const bool dedicated = handle.dedicated;
        char host[256]{};
        std::snprintf(host, sizeof(host), "%s", handle.hostName.empty() ? "local" : handle.hostName.c_str());
        ReclaimOutcome outcome;
        try {
            outStatus = provider->ReleaseBlock(std::move(handle));
            outcome = (outStatus == 0) ? ReclaimOutcome::Succeeded : ReclaimOutcome::Failed;
        } catch (...) {
            outcome = ReclaimOutcome::Uncertain;
        }
        const char* action = outcome == ReclaimOutcome::Succeeded ?
                                 "freed" :
                                 (outcome == ReclaimOutcome::Failed ? "free failed" : "free uncertain");
        std::fprintf(stderr,
                     "remote-memory: %s %zu MiB id=%llu at %p category=ordinary locality=%s host=%s%s status=%d\n",
                     action, bytes >> 20, static_cast<unsigned long long>(leaseId), address, LocalityName(locality),
                     host, dedicated ? " dedicated=true" : "", outStatus);
        return outcome;
    }

    struct ReclaimTarget {
        uint64_t leaseId = 0;
        void* address = nullptr;
        bool fromQuarantine = false;
        std::shared_ptr<UbBlockProvider> provider;
        UbBlockHandle blockHandle;
    };

    // Unified settlement for both ReclaimUnlocked() and Return() dedicated direct releases.
    // Must be called with RemoteMemoryMutex() held; never destroys UbBlockProvider inside lock.
    void SettleReleasedLeaseLocked(std::map<uint64_t, Lease>::iterator it, ReclaimOutcome outcome, bool fromQuarantine,
                                   std::list<std::shared_ptr<UbBlockProvider>>& droppedProviders, bool& usableChanged,
                                   bool& needWake) noexcept
    {
        RefreshPendingBytesLocked();
        if (outcome == ReclaimOutcome::Succeeded) {
            SubBorrowedLocked(it->second.bytes);
            if (unifiedBudget)
                detail::NotifyUbCapacityReturned();
            leaseFreeCount.fetch_add(1, std::memory_order_relaxed);
            droppedProviders.splice(droppedProviders.end(), it->second.providerSlot);
            retiringLeases.erase(it);
        } else if (outcome == ReclaimOutcome::NotAttempted) {
            if (!fromQuarantine) {
                auto node = retiringLeases.extract(it);
                if (!node.empty()) {
                    node.mapped().releasingInFlight = false;
                    ordinaryUsable += node.mapped().bytes;
                    usableChanged = true;
                    activeLeases.insert(std::move(node));
                }
            } else {
                it->second.releasingInFlight = false;
                it->second.quarantine = QuarantineState::RetryableFailed;
            }
        } else {
            it->second.releasingInFlight = false;
            it->second.quarantine = (outcome == ReclaimOutcome::Uncertain) ? QuarantineState::Uncertain :
                                                                             QuarantineState::RetryableFailed;
            if (it->second.quarantine == QuarantineState::RetryableFailed) {
                needWake = true;
            }
        }
    }

    void ReclaimUnlocked(std::unique_lock<std::recursive_mutex>& lock, bool force, uint64_t targetBytes,
                         bool fromWorker = false)
    {
        struct IdleCandidate {
            uint64_t leaseId;
            const Lease* lease;
        };

        // Ensure any last std::shared_ptr<UbBlockProvider> references extracted from erased leases or
        // ReclaimTarget entries are strictly destroyed OUTSIDE RemoteMemoryMutex().
        std::list<std::shared_ptr<UbBlockProvider>> droppedProviders;
        std::vector<ReclaimTarget> targets;
        bool notifyWake = false;
        struct DroppedProvidersGuard {
            RemoteSpillPool& pool;
            std::unique_lock<std::recursive_mutex>& lock;
            std::list<std::shared_ptr<UbBlockProvider>>& providers;
            std::vector<ReclaimTarget>& targets;
            bool& notifyWake;

            ~DroppedProvidersGuard() noexcept
            {
                const bool hasProviderRefs = !providers.empty() ||
                                             std::any_of(targets.begin(), targets.end(), [](const ReclaimTarget& t) {
                                                 return static_cast<bool>(t.provider);
                                             });
                if (!hasProviderRefs && !notifyWake)
                    return;
                const bool wasLocked = lock.owns_lock();
                if (wasLocked)
                    lock.unlock();
                for (auto& t : targets)
                    t.provider.reset();
                providers.clear();
                if (notifyWake)
                    pool.wake.notify_all();
                if (wasLocked)
                    lock.lock();
            }
        } droppedGuard{*this, lock, droppedProviders, targets, notifyWake};

        // Phase 1: Select candidates and allocate all working vectors BEFORE mutating any lease state (P1-5).
        const auto onSelectTarget = testHooks.onSelectReclaimTargetFn;
        auto pushTarget = [&](uint64_t leaseId, const Lease& lease, bool fromQuarantine) {
            if (onSelectTarget) {
                onSelectTarget(leaseId);
            }
            ReclaimTarget target;
            target.leaseId = leaseId;
            target.address = lease.address;
            target.fromQuarantine = fromQuarantine;
            target.provider = lease.Provider();
            target.blockHandle = lease.blockHandle;
            targets.push_back(std::move(target));
        };

        // Only explicitly retryable non-zero provider release failures are auto-retried;
        // Uncertain stays quarantined until explicit reset.
        for (const auto& kv : retiringLeases) {
            if (!kv.second.active && !kv.second.releasingInFlight &&
                kv.second.quarantine == QuarantineState::RetryableFailed) {
                pushTarget(kv.first, kv.second, true);
            }
        }

        auto byOldest = [](const IdleCandidate& a, const IdleCandidate& b) {
            return a.lease->idleSinceNs < b.lease->idleSinceNs;
        };
        auto byNewest = [](const IdleCandidate& a, const IdleCandidate& b) {
            return a.lease->idleSinceNs > b.lease->idleSinceNs;
        };

        if (force || targetBytes > 0) {
            // Remote-First bucket order: [0]=dedicated, [1]=remoteIdle, [2]=localIdle.
            std::vector<IdleCandidate> buckets[3];
            for (const auto& kv : activeLeases) {
                if (kv.second.active || kv.second.releasingInFlight)
                    continue;
                const int bucket = kv.second.dedicated ? 0 : (kv.second.blockHandle.IsLocal() ? 2 : 1);
                buckets[bucket].push_back({kv.first, &kv.second});
            }
            uint64_t scheduled = 0;
            for (auto& vec : buckets) {
                if (!force) {
                    std::sort(vec.begin(), vec.end(), byOldest);
                }
                for (const auto& c : vec) {
                    if (!force && scheduled >= targetBytes)
                        break;
                    pushTarget(c.leaseId, *c.lease, false);
                    scheduled += c.lease->bytes;
                }
                if (!force && scheduled >= targetBytes)
                    break;
            }
        } else {
            const int64_t curNs = CurrentNs();
            auto elapsedMsOf = [curNs](int64_t idleSinceNs) noexcept {
                return static_cast<uint64_t>((curNs > idleSinceNs ? (curNs - idleSinceNs) : 0) / 1000000LL);
            };
            const uint64_t hotMs = idleTimeoutMs.load(std::memory_order_acquire);
            const UbDynamicShmemConfig cfg = ResolveDynamicShmemConfigLocked();
            const bool forceZeroTimeout = idleTimeoutExplicitlySet && hotMs == 0;
            const uint64_t remoteLimitMs =
                forceZeroTimeout ? 0ULL :
                                   (idleTimeoutExplicitlySet ? std::min(cfg.remoteIdleMs, hotMs) : cfg.remoteIdleMs);
            const uint64_t localLimitMs =
                forceZeroTimeout ? 0ULL :
                                   (idleTimeoutExplicitlySet ? std::min(cfg.localIdleMs, hotMs) : cfg.localIdleMs);
            const bool pressured = localMemoryPressured.load(std::memory_order_acquire);
            const size_t localKeep =
                forceZeroTimeout ?
                    0U :
                    static_cast<size_t>(pressured ? cfg.pressuredLocalHotKeepBlocks : cfg.localHotKeepBlocks);

            std::vector<IdleCandidate> remoteIdle;
            std::vector<IdleCandidate> localIdle;
            for (const auto& kv : activeLeases) {
                if (kv.second.active || kv.second.releasingInFlight)
                    continue;
                if (kv.second.dedicated) {
                    if (elapsedMsOf(kv.second.idleSinceNs) >= DedicatedIdleMsLocked(kv.second)) {
                        pushTarget(kv.first, kv.second, false);
                    }
                    continue;
                }
                (kv.second.blockHandle.IsLocal() ? localIdle : remoteIdle).push_back({kv.first, &kv.second});
            }
            // 1. Remote-First Eviction: aggressively return remoteIdle blocks older than remoteLimitMs.
            std::sort(remoteIdle.begin(), remoteIdle.end(), byOldest);
            for (const auto& c : remoteIdle) {
                if (elapsedMsOf(c.lease->idleSinceNs) >= remoteLimitMs)
                    pushTarget(c.leaseId, *c.lease, false);
            }
            // 2. Local idle queue: keep hot blocks briefly, bounded by 4x localIdleMs (60s default).
            const uint64_t hotKeepLimitMs = idleTimeoutExplicitlySet ?
                                                hotMs :
                                                ((localLimitMs <= (std::numeric_limits<uint64_t>::max() / 4ULL)) ?
                                                     (localLimitMs * 4ULL) :
                                                     std::numeric_limits<uint64_t>::max());
            std::sort(localIdle.begin(), localIdle.end(), byNewest);
            for (size_t i = 0; i < localIdle.size(); ++i) {
                const uint64_t elapsedMs = elapsedMsOf(localIdle[i].lease->idleSinceNs);
                const bool shouldEvict = (i >= localKeep) ?
                                             (pressured || forceZeroTimeout || elapsedMs >= localLimitMs) :
                                             (forceZeroTimeout || elapsedMs >= hotKeepLimitMs);
                if (shouldEvict)
                    pushTarget(localIdle[i].leaseId, *localIdle[i].lease, false);
            }
        }

        if (!targets.empty()) {
            std::vector<ReclaimOutcome> outcomes(targets.size(), ReclaimOutcome::NotAttempted);
            const auto afterFreeFn = testHooks.afterSdkFreeBeforeRelockFn;
            const auto beforeWritebackFn = testHooks.onBeforeReclaimWritebackFn;

            // Phase 2: noexcept state transition into retiringLeases BEFORE releasing lock.
            for (const auto& t : targets) {
                if (!t.fromQuarantine) {
                    auto node = activeLeases.extract(t.leaseId);
                    if (!node.empty()) {
                        node.mapped().releasingInFlight = true;
                        ordinaryUsable -= node.mapped().bytes;
                        retiringLeases.insert(std::move(node));
                    }
                } else {
                    auto it = retiringLeases.find(t.leaseId);
                    if (it != retiringLeases.end()) {
                        it->second.releasingInFlight = true;
                    }
                }
            }
            ordinaryUsableAtomic.store(ordinaryUsable, std::memory_order_release);

            ++inFlightSdkOps;

            struct ReclaimGuard {
                RemoteSpillPool& pool;
                std::unique_lock<std::recursive_mutex>& lock;
                const std::vector<ReclaimTarget>& targets;
                std::vector<ReclaimOutcome>& outcomes;
                std::list<std::shared_ptr<UbBlockProvider>>& droppedProviders;
                bool fromWorker;
                bool& notifyWake;
                bool settled = false;

                void SettleNoexcept() noexcept
                {
                    if (settled)
                        return;
                    settled = true;
                    if (!lock.owns_lock()) {
                        lock.lock();
                    }
                    bool usableChanged = false;
                    bool needWake = false;
                    for (size_t i = 0; i < targets.size(); ++i) {
                        const auto& t = targets[i];
                        auto it = pool.retiringLeases.find(t.leaseId);
                        if (it == pool.retiringLeases.end())
                            continue;
                        pool.SettleReleasedLeaseLocked(it, outcomes[i], t.fromQuarantine, droppedProviders,
                                                       usableChanged, needWake);
                    }
                    if (usableChanged) {
                        pool.ordinaryUsableAtomic.store(pool.ordinaryUsable, std::memory_order_release);
                    }
                    if (needWake && !fromWorker && !pool.workerStopRequested && pool.IsAcceptingAllocations()) {
                        pool.MarkIdleWorkLocked();
                        notifyWake = true;
                    }
                    --pool.inFlightSdkOps;
                    pool.opCv.notify_all();
                }

                ~ReclaimGuard()
                {
                    SettleNoexcept();
                }
            } rguard{*this, lock, targets, outcomes, droppedProviders, fromWorker, notifyWake};

            lock.unlock();
            std::exception_ptr freeException;
            for (size_t i = 0; i < targets.size(); ++i) {
                outcomes[i] = ReclaimOutcome::Uncertain;
                try {
                    int st = -1;
                    ReclaimOutcome out = ReleaseSingleProviderBlockUnlocked(
                        targets[i].provider, std::move(targets[i].blockHandle), st, targets[i].leaseId);
                    if (afterFreeFn) {
                        afterFreeFn(targets[i].address);
                    }
                    outcomes[i] = out;
                } catch (...) {
                    freeException = std::current_exception();
                    break;
                }
            }
            for (size_t i = 0; i < targets.size(); ++i) {
                targets[i].provider.reset();
            }
            lock.lock();
            if (!freeException && beforeWritebackFn) {
                beforeWritebackFn();
            }
            rguard.SettleNoexcept();
            if (freeException) {
                std::rethrow_exception(freeException);
            }
        }

        // Registry operations may block in the SDK and can release creator quota.
        // Never enter the registry while holding the pool lock or on an allocation.
        if ((force || targetBytes == 0) && HasSharedMemoryObjects()) {
            ++inFlightSdkOps;
            lock.unlock();
            try {
                RetryPendingSharedMemoryCleanup();
            } catch (...) {
                std::fprintf(stderr, "shared-memory: pending cleanup will retry\n");
            }
            lock.lock();
            --inFlightSdkOps;
            opCv.notify_all();
        }
    }

    std::condition_variable_any wake;
    std::condition_variable_any opCv;
    std::atomic<bool> everInitialized{false};
    std::optional<pthread_t> worker;
    bool workerStopRequested = false;
#if defined(__linux__) && defined(__GLIBC__)
    bool workerJoining = false;
#else
    std::atomic<bool> workerJoining{false};
    std::atomic<bool> workerTlsDone{false};
#endif

    std::map<uint64_t, Lease> activeLeases;
    std::map<uint64_t, Lease> retiringLeases;
    uint64_t nextLeaseId = 1;

    uint64_t limit = 0;
    std::atomic<uint64_t> limitAtomic{0};
    uint64_t unitBytes = 0;
    std::atomic<uint64_t> unitBytesAtomic{0};
    uint64_t borrowed = 0;
    std::atomic<uint64_t> totalBorrowedAtomic{0};
    uint64_t peakBorrowed = 0;
    bool unifiedBudget = false;
    std::atomic<uint64_t> broadcastHeld{0}; // includes unpublished and pending-delete creator objects
    uint64_t ordinaryUsable = 0;
    std::atomic<uint64_t> ordinaryUsableAtomic{0};
    uint64_t reservedOrdinary = 0;
    uint64_t inFlightSdkOps = 0;
    uint64_t sdkProviderUsers = 0;
    uint64_t providerShutdownOps = 0;
    bool initialized = false;
    std::atomic<bool> initializedAtomic{false};
    bool sessionFinalizing = false;
    bool sdkInitInProgress = false;
    bool sdkFinalizeInProgress = false;
    std::atomic<uint8_t> lifecycleState{static_cast<uint8_t>(LifecycleState::Running)};

    std::atomic<uint8_t> ordinaryBorrowHealth{static_cast<uint8_t>(BorrowHealth::Healthy)};
    std::atomic<int64_t> ordinaryRetryAfterNs{0};
    uint64_t ordinaryFailureGen = 0;
    bool ordinaryRetryProbeInFlight = false;

    std::atomic<uint64_t> borrowDowngradeCount{0};
    std::atomic<uint64_t> idleTimeoutMs{DefaultIdleTimeoutMs};
    bool idleTimeoutExplicitlySet = false;
    uint64_t reclaimEpoch = 0;
    bool idleWorkPending = false;
    bool hugePageExplicit = false;
    std::atomic<bool> hugePageEnabled{true};
    std::atomic<uint64_t> pendingBytesAtomic{0};
    std::atomic<uint64_t> pendingOrdinaryAtomic{0};
    std::atomic<uint64_t> leaseMallocCount{0};
    std::atomic<uint64_t> idleReuseCount{0};
    std::atomic<uint64_t> localIdleReuseCount{0};
    std::atomic<uint64_t> remoteIdleReuseCount{0};
    std::atomic<uint64_t> leaseFreeCount{0};
    std::atomic<uint64_t> leaseFailCount{0};
    std::atomic<bool> hasCustomClock{false};
    RemoteLeaseTestHooks testHooks;

    // DynamicShmem backend state (mutable cache fields allow const Resolve*Locked helpers under RemoteMemoryMutex).
    bool backendModeTestPinned = false;
    bool dynamicShmemConfigOverridden = false;
    UbDynamicShmemConfig dynamicShmemConfigOverride{};
    mutable bool dynamicShmemConfigCached = false;
    mutable UbDynamicShmemConfig cachedDynamicShmemConfig{};
    std::shared_ptr<UbBlockProvider> testProviderOverride;
    std::shared_ptr<UbBlockProvider> dynamicShmemProvider;
    std::atomic<bool> localMemoryPressured{false};
    int64_t pressureProbeNextAllowedNs = 0;
};

RemoteSpillBlock::~RemoteSpillBlock()
{
    if (address != nullptr)
        RemoteSpillPool::Instance().Return(address, leaseId);
}

void EnsureRemoteMemoryInitialized()
{
    RemoteSpillPool::Instance().EnsureInitialized();
}

ScopedRemoteSdkSessionOp::ScopedRemoteSdkSessionOp()
{
    RemoteSpillPool::Instance().BeginExternalSdkSessionOp();
}

ScopedRemoteSdkSessionOp::~ScopedRemoteSdkSessionOp()
{
    RemoteSpillPool::Instance().EndExternalSdkSessionOp();
}

namespace {
bool RunFinalizeAndLog(bool terminalExit, const char* label)
{
    auto& pool = RemoteSpillPool::Instance();
    const bool ok = terminalExit ? pool.ShutdownForExit() : pool.Finalize();
    const auto stats = pool.Stats();
    const auto dyn = pool.GetDynamicShmemSummarySnapshot();
    if (stats.leaseMallocCount > 0 || stats.leaseFailCount > 0 || stats.borrowedBytes > 0 ||
        stats.ordinaryLiveBytes > 0 || (dyn.active && dyn.providerStats.acquireFailures > 0) || (terminalExit && !ok)) {
        std::fprintf(stderr, "remote-memory: %s clean=%s %s\n", label, ok ? "true" : "false",
                     FormatRemoteLeaseStatsSummary().c_str());
    }
    return ok;
}
} // namespace

bool FinalizeRemoteMemory()
{
    return RunFinalizeAndLog(/*terminalExit=*/false, "finalize");
}
bool ShutdownRemoteMemoryForExit()
{
    return RunFinalizeAndLog(/*terminalExit=*/true, "shutdown");
}
bool NeedsRemoteMemoryShutdownOnExit()
{
    return RemoteSpillPool::Instance().NeedsExitShutdown();
}
bool IsRemoteMemoryAcceptingAllocations()
{
    return RemoteSpillPool::Instance().IsAcceptingAllocations();
}
bool RemoteSpillSupported()
{
    return RemoteSpillPool::Instance().IsSupported();
}
uint64_t ReserveUbBroadcastBytes(uint64_t bytes)
{
    return RemoteSpillPool::Instance().ReserveBroadcast(bytes);
}
void ReleaseUbBroadcastBytes(uint64_t bytes) noexcept
{
    RemoteSpillPool::Instance().ReleaseBroadcast(bytes);
}
void ConfigureTaskUbPool(uint64_t bytes)
{
    RemoteSpillPool::Instance().EnableTaskPool(bytes);
}
void ConfigureOrdinaryRemoteAllocator(uint64_t limit)
{
    if (limit == 0 && GetOrdinaryRemoteLimit() == 0)
        return;
    RemoteSpillPool::Instance().ConfigurePoolLimit(limit, /*publish=*/true);
}
bool detail::IsMultiUnitBorrow(size_t bytes) noexcept
{
    return RemoteSpillPool::Instance().IsMultiUnitBorrow(bytes);
}
void ConfigureRemoteLeaseIdleTimeoutMs(uint64_t timeoutMs)
{
    RemoteSpillPool::Instance().ConfigureIdleTimeoutMs(timeoutMs);
}
uint64_t GetRemoteLeaseIdleTimeoutMs()
{
    return RemoteSpillPool::Instance().IdleTimeoutMs();
}
int64_t GetRemoteLeaseCurrentNs()
{
    return RemoteSpillPool::Instance().SampleClockOutsidePool();
}
void ConfigureRemoteLeaseHugePage(bool enabled)
{
    RemoteSpillPool::Instance().ConfigureHugePage(enabled);
}
std::shared_ptr<RemoteSpillBlock> AcquireOrdinaryLease(size_t bytes)
{
    return RemoteSpillPool::Instance().Allocate(bytes);
}
uint64_t GetOrdinaryLeaseBorrowed()
{
    return RemoteSpillPool::Instance().OrdinaryBorrowed();
}
uint64_t GetRemoteSpillBorrowed()
{
    return RemoteSpillPool::Instance().Borrowed();
}
bool IsOrdinaryLeaseBorrowUnavailable()
{
    return RemoteSpillPool::Instance().IsOrdinaryBorrowUnavailable();
}
uint64_t GetEffectiveOrdinaryLeaseCapacity(uint64_t configuredOrdinaryLimit)
{
    return RemoteSpillPool::Instance().EffectiveOrdinaryCapacity(configuredOrdinaryLimit);
}
void ClearIdleRemoteSpill()
{
    RunOrdinaryIdleCleanupHook(0);
    RemoteSpillPool::Instance().ClearIdle();
}
RemoteLeaseStats GetRemoteLeaseStats()
{
    return RemoteSpillPool::Instance().Stats();
}

std::string FormatRemoteLeaseStatsSummary()
{
    const auto stats = GetRemoteLeaseStats();
    std::ostringstream out;
    out << "leaseMallocCount=" << stats.leaseMallocCount << " idleReuseCount=" << stats.idleReuseCount
        << " leaseFreeCount=" << stats.leaseFreeCount << " leaseFailCount=" << stats.leaseFailCount
        << " borrowedMiB=" << (stats.borrowedBytes >> 20) << " broadcastHeldMiB=" << (stats.broadcastHeldBytes >> 20)
        << " peakBorrowedMiB=" << (stats.peakBorrowedBytes >> 20)
        << " ordinaryBorrowedMiB=" << (stats.ordinaryBorrowedBytes >> 20)
        << " ordinaryUsableMiB=" << (stats.ordinaryUsableBytes >> 20)
        << " ordinaryLiveMiB=" << (stats.ordinaryLiveBytes >> 20)
        << " peakOrdinaryLiveMiB=" << (stats.peakOrdinaryLiveBytes >> 20) << " idleTimeoutMs=" << stats.idleTimeoutMs
        << " hugePageRequested=" << (stats.hugePageRequested ? "true" : "false")
        << " hugePageActive=" << (stats.hugePageActive ? "true" : "false")
        << " borrowUnavailable=" << (stats.borrowUnavailable ? "true" : "false")
        << " borrowDowngradeCount=" << stats.borrowDowngradeCount
        << " quarantineLeaseCount=" << stats.quarantineLeaseCount;

    const auto dyn = RemoteSpillPool::Instance().GetDynamicShmemSummarySnapshot();
    const auto& ps = dyn.providerStats;
    out << " backend=dynamic_shmem"
        << " localMode=" << LocalModeName(dyn.localMode) << " cacheMode=" << CacheModeName(dyn.cacheMode)
        << " acq(osMmap=" << ps.acquireLocalOsMmapOk << ",ubLocal=" << ps.acquireLocalUbShmemOk
        << ",remote=" << ps.acquireRemoteUbShmemOk << ",dedicated=" << ps.acquireDedicatedOk
        << ",skipWm=" << ps.acquireSkippedWatermark << ",fail=" << ps.acquireFailures << ")"
        << " rel(osMmap=" << ps.releaseLocalOsMmapOk << ",ubLocal=" << ps.releaseLocalUbShmemOk
        << ",remote=" << ps.releaseRemoteUbShmemOk << ",fail=" << ps.releaseFailures << ")"
        << " pendingReleases=" << ps.pendingReleases << " pendingReleaseBytes=" << ps.pendingReleaseBytes
        << " pendingOrdinaryBytes=" << ps.pendingOrdinaryBytes
        << " activeMiB(osMmap=" << (ps.activeLocalOsMmapBytes >> 20)
        << ",ubLocal=" << (ps.activeLocalUbShmemBytes >> 20) << ",remote=" << (ps.activeRemoteUbShmemBytes >> 20) << ")"
        << " idleReuse(local=" << dyn.localIdleReuse << ",remote=" << dyn.remoteIdleReuse << ")"
        << " ubSdkInit=" << ps.ubSdkInitCount << " localPressured=" << (dyn.localPressured ? "true" : "false")
        << " scavenger(runs=" << ps.scavengerRuns << ",reclaimed=" << ps.scavengerReclaimed << ")";
    return out.str();
}

void SetRemoteLeaseTestHooksForTest(RemoteLeaseTestHooks hooks)
{
    RemoteSpillPool::Instance().SetTestHooks(std::move(hooks));
}
void ResetRemoteLeasePoolForTest()
{
    gEffectiveEmptyTlsArenaIdleMs.store(-1, std::memory_order_release);
    RemoteSpillPool::Instance().ResetForTest();
}
void RefreshRemoteClusterBorrowabilityNowForTest()
{
    RemoteSpillPool::Instance().RefreshClusterBorrowabilityNow();
}
bool AcquireProcessUbSdkInit(const std::function<int()>& initFn, int* outStatus, bool* outCalledSdk)
{
    return RemoteSpillPool::Instance().AcquireProcessUbSdkInitUnlocked(initFn, outStatus, outCalledSdk);
}
void DropProcessUbSdkUser() noexcept
{
    RemoteSpillPool::Instance().DropProviderSession();
}
void StopRemoteWorkerForProcessExit(std::chrono::steady_clock::time_point deadline)
{
    RemoteSpillPool::Instance().StopForProcessExit(deadline);
}
bool IsProcessUbSdkInitialized() noexcept
{
    return RemoteSpillPool::Instance().IsProcessUbSdkInitializedFast();
}
int ReleaseProcessUbSdkIfUnused(const std::function<int()>& finalizeFn, bool force, bool* outDetached)
{
    return RemoteSpillPool::Instance().ReleaseProcessUbSdkIfUnusedUnlocked(finalizeFn, force, outDetached);
}
void SetUbBlockBackendModeForTest(UbBlockBackendMode mode)
{
    RemoteSpillPool::Instance().SetBackendModeForTest(mode);
}
void ClearUbBlockBackendModeOverrideForTest()
{
    RemoteSpillPool::Instance().ClearBackendModeOverrideForTest();
}
UbBlockBackendMode GetActiveUbBlockBackendMode()
{
    return RemoteSpillPool::Instance().ActiveBackendMode();
}

namespace detail {
bool GuardBackendRemoteOnly() noexcept
{
    try {
        return GetOrdinaryRemoteLimit() != 0 && RemoteSpillPool::Instance().GuardUsesRemoteOnly();
    } catch (...) {
        return false;
    }
}
} // namespace detail

void SetUbBlockProviderForTest(std::shared_ptr<UbBlockProvider> provider)
{
    RemoteSpillPool::Instance().SetBlockProviderForTest(std::move(provider));
}
std::shared_ptr<UbBlockProvider> GetActiveUbBlockProviderForTest()
{
    return RemoteSpillPool::Instance().ActiveBlockProviderForTest();
}
void SetUbDynamicShmemConfigForTest(const UbDynamicShmemConfig& config)
{
    RemoteSpillPool::Instance().SetDynamicShmemConfigForTest(config);
}
void ClearUbDynamicShmemConfigOverrideForTest()
{
    RemoteSpillPool::Instance().ClearDynamicShmemConfigOverrideForTest();
}
} // namespace omniruntime::mem
