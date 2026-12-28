#ifndef OMNI_RUNTIME_REMOTE_SPILL_MEMORY_H
#define OMNI_RUNTIME_REMOTE_SPILL_MEMORY_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace omniruntime::mem {
class RemoteSpillPool;

// One SDK lease. Its last owner returns it to the idle pool.
class RemoteSpillBlock {
public:
    RemoteSpillBlock() = default;
    ~RemoteSpillBlock();
    RemoteSpillBlock(const RemoteSpillBlock&) = delete;
    RemoteSpillBlock& operator=(const RemoteSpillBlock&) = delete;
    uint8_t* Data() const
    {
        return address;
    }
    size_t Capacity() const
    {
        return capacity;
    }
    uint64_t LeaseId() const
    {
        return leaseId;
    }
    bool IsLocal() const noexcept
    {
        return local;
    }

private:
    friend class RemoteSpillPool;
    uint8_t* address = nullptr;
    size_t capacity = 0;
    uint64_t leaseId = 0;
    bool local = false;
};

std::recursive_mutex& RemoteMemoryMutex();
void EnsureRemoteMemoryInitialized();
// Acquires outermost session entrance for shared-memory SDK ops (releases mutex during finalize wait).
class ScopedRemoteSdkSessionOp {
public:
    ScopedRemoteSdkSessionOp();
    ~ScopedRemoteSdkSessionOp();
    ScopedRemoteSdkSessionOp(const ScopedRemoteSdkSessionOp&) = delete;
    ScopedRemoteSdkSessionOp& operator=(const ScopedRemoteSdkSessionOp&) = delete;
};
// Ends the current SDK session when idle; allows subsequent callers to start a new session.
bool FinalizeRemoteMemory();
// Terminal JVM shutdown: blocks new operations, joins background worker, drains in-flight SDK calls, and finalizes.
bool ShutdownRemoteMemoryForExit();
bool NeedsRemoteMemoryShutdownOnExit();
bool IsRemoteMemoryAcceptingAllocations();
bool HasSharedMemoryObjects();
bool RemoteSpillSupported();
// Application startup cap shared by ordinary borrow buffers and shared BHJ objects.
// Repeated calls from concurrent query planners must agree on the cap.
void ConfigureTaskUbPool(uint64_t bytes);
uint64_t ReserveUbBroadcastBytes(uint64_t bytes);
void ReleaseUbBroadcastBytes(uint64_t bytes) noexcept;
void ConfigureRemoteLeaseIdleTimeoutMs(uint64_t timeoutMs);
uint64_t GetRemoteLeaseIdleTimeoutMs();
void ConfigureRemoteLeaseHugePage(bool enabled);
std::shared_ptr<RemoteSpillBlock> AcquireOrdinaryLease(size_t bytes);
uint64_t GetOrdinaryLeaseBorrowed();
uint64_t GetRemoteSpillBorrowed();
bool IsOrdinaryLeaseBorrowUnavailable();
uint64_t GetEffectiveOrdinaryLeaseCapacity(uint64_t configuredOrdinaryLimit);
void ClearIdleRemoteSpill();
void RegisterOrdinaryIdleCleanupHook(void (*hook)(uint64_t)) noexcept;
void RunOrdinaryIdleCleanupHook(uint64_t maxIdleMs);
int64_t GetRemoteLeaseCurrentNs();

struct RemoteLeaseStats {
    uint64_t broadcastHeldBytes = 0;
    uint64_t leaseMallocCount = 0;
    uint64_t idleReuseCount = 0;
    uint64_t leaseFreeCount = 0;
    uint64_t leaseFailCount = 0;
    uint64_t borrowedBytes = 0;
    uint64_t peakBorrowedBytes = 0;
    uint64_t ordinaryBorrowedBytes = 0;
    uint64_t ordinaryUsableBytes = 0;
    uint64_t ordinaryLiveBytes = 0;
    uint64_t peakOrdinaryLiveBytes = 0;
    uint64_t idleTimeoutMs = 0;
    bool hugePageRequested = true;
    bool hugePageActive = false;
    bool borrowUnavailable = false;
    uint64_t borrowDowngradeCount = 0;
    uint64_t quarantineLeaseCount = 0;
    uint64_t reservedOrdinaryBytes = 0;
    uint64_t inFlightSdkOps = 0;
};

RemoteLeaseStats GetRemoteLeaseStats();
std::string FormatRemoteLeaseStatsSummary();

struct RemoteLeaseTestHooks {
    std::function<void()> beforeWorkerStartFn;
    std::function<int()> initFn;
    std::function<int()> finalizeFn;
    std::function<int64_t()> clockNowNsFn;
    std::function<void()> afterSdkMallocBeforeRelockFn;
    std::function<void(void*)> afterSdkFreeBeforeRelockFn;
    std::function<void()> onBeforeReserveCommitFn;
    std::function<void()> onSessionFinalizeWaitFn;
    std::function<void()> onBeforeFinalizeIdleCheckFn;
    std::function<void(uint64_t)> onSelectReclaimTargetFn;
    std::function<void()> onBeforeReclaimWritebackFn;
};

void SetRemoteLeaseTestHooksForTest(RemoteLeaseTestHooks hooks);
void ResetRemoteLeasePoolForTest();
void RefreshRemoteClusterBorrowabilityNowForTest();
} // namespace omniruntime::mem
#endif
