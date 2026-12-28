// Regression suite ported from the dynamic shared-memory backend at 5b95a1a2.
#include <gtest/gtest.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include "memory/ub_policy.h"
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "memory/remote_memory/ordinary_remote_allocator.h"
#include "memory/remote_memory/remote_spill_memory.h"
#include "memory/remote_memory/shared_memory.h"
#include "memory/remote_memory/ub_block_provider.h"
#include "memory/remote_memory/ub_dynamic_shmem_provider.h"

namespace omniruntime::mem::test {
namespace {

constexpr uint64_t kMiB = 1024ULL << 10;
constexpr uint64_t kGiB = 1024ULL << 20;

template <typename Fn>
class ScopeExit {
public:
    explicit ScopeExit(Fn fn) : fn_(std::move(fn)) {}
    ~ScopeExit()
    {
        fn_();
    }
    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;

private:
    Fn fn_;
};

class ScopedEnvGuard {
public:
    explicit ScopedEnvGuard(std::string name) : name_(std::move(name))
    {
        const char* val = std::getenv(name_.c_str());
        if (val != nullptr) {
            hadOld_ = true;
            oldVal_ = val;
        }
    }
    ScopedEnvGuard(std::string name, const char* newVal) : ScopedEnvGuard(std::move(name))
    {
        Set(newVal);
    }
    ~ScopedEnvGuard()
    {
        if (hadOld_) {
            setenv(name_.c_str(), oldVal_.c_str(), 1);
        } else {
            unsetenv(name_.c_str());
        }
    }
    void Set(const char* val)
    {
        if (val == nullptr) {
            unsetenv(name_.c_str());
        } else {
            setenv(name_.c_str(), val, 1);
        }
    }
    ScopedEnvGuard(const ScopedEnvGuard&) = delete;
    ScopedEnvGuard& operator=(const ScopedEnvGuard&) = delete;

private:
    std::string name_;
    bool hadOld_ = false;
    std::string oldVal_;
};

UbClusterHostStat MakeHostStat(const std::string& name, uint32_t slotId, bool hasSlot, uint64_t totalBytes,
                               uint64_t freeBytes, bool healthy = true)
{
    UbClusterHostStat st;
    st.hostName = name;
    st.slotId = slotId;
    st.hasSlotId = hasSlot;
    st.totalBytes = totalBytes;
    st.freeBytes = freeBytes;
    st.healthy = healthy;
    return st;
}

// Thread-safe deterministic Mock SDK + Host environment for DynamicShmemBlockProvider.
struct MockShmemObject {
    std::string host;
    std::string name;
    size_t size = 0;
    uint64_t flags = 0;
    void* ptr = nullptr;
    int mapCount = 0;
    bool forceInUsingOnDealloc = false;
};

struct MockUbEnv {
    mutable std::mutex mu;

    // Host state
    std::string localHost = "node-a";
    uint32_t localNid = 0;
    bool localNidSupported = true;
    uint64_t pidNsInode = 0x123456ULL;
    uint32_t selfPid = 1000;
    uint64_t selfStartTime = 0x00ABCDEFULL;
    std::unordered_map<uint32_t, UbProcessProbe> processTable;
    std::atomic<int64_t> monoNowMs{100000};
    std::atomic<uint64_t> wallEpochSec{1700000000ULL};
    UbLocalMemSnapshot localMem{100ULL * kGiB, 50ULL * kGiB, true};
    bool ubFeatureAvailable = true;
    bool ubFeatureCc = true;
    std::atomic<uint64_t> rngCounter{0};

    // Cluster & SDK state
    std::vector<UbClusterHostStat> clusterHosts;
    bool accountLiveObjects = false;
    std::unordered_set<std::string> failAllocHosts;
    std::unordered_map<std::string, int> hostAllocRemainingFailures;
    bool failPmdHugePage = false;
    bool failPmdMap = false;
    bool failDeallocTransient = false;
    bool hasSharedMemObjects = false;
    bool sdkInitialized = false;
    std::unordered_map<std::string, MockShmemObject> objects;
    std::unordered_map<void*, std::string> ptrToName;

    // Call counters & audit traces
    std::atomic<uint64_t> initCalls{0};
    std::atomic<uint64_t> finalizeCalls{0};
    std::atomic<uint64_t> allocCalls{0};
    std::atomic<uint64_t> mapCalls{0};
    std::atomic<uint64_t> deallocCalls{0};
    std::atomic<uint64_t> setOwnershipCalls{0};
    std::vector<std::string> allocHostLog;
    std::vector<uint64_t> allocFlagsLog;
    std::vector<int> setOwnershipProtLog;
    std::vector<std::string> deallocNameLog;
    std::vector<std::string> listLookupPrefixLog;

    MockUbEnv()
    {
        processTable[selfPid] = UbProcessProbe{UbProcessState::Alive, selfStartTime};
        clusterHosts = {
            MakeHostStat("node-a", 0, true, 256ULL * kGiB, 128ULL * kGiB, true),
            MakeHostStat("node-b", 1, true, 256ULL * kGiB, 200ULL * kGiB, true),
            MakeHostStat("node-c", 2, true, 256ULL * kGiB, 180ULL * kGiB, true),
            MakeHostStat("node-d", 3, true, 256ULL * kGiB, 40ULL * kGiB, true),
        };
    }

    ~MockUbEnv()
    {
        std::lock_guard<std::mutex> lock(mu);
        for (const auto& kv : objects) {
            if (kv.second.ptr != nullptr) {
                munmap(kv.second.ptr, kv.second.size);
            }
        }
        objects.clear();
        ptrToName.clear();
    }

    UbDynamicShmemSdkOps BuildSdkOps(const std::shared_ptr<MockUbEnv>& self) const
    {
        UbDynamicShmemSdkOps ops;
        ops.initializeFn = [self]() -> int {
            std::lock_guard<std::mutex> lock(self->mu);
            self->initCalls.fetch_add(1, std::memory_order_relaxed);
            self->sdkInitialized = true;
            return 0;
        };
        ops.finalizeFn = [self]() -> int {
            std::lock_guard<std::mutex> lock(self->mu);
            self->finalizeCalls.fetch_add(1, std::memory_order_relaxed);
            self->sdkInitialized = false;
            return 0;
        };
        ops.queryLocalNidFn = [self](uint32_t& outNid) -> int {
            std::lock_guard<std::mutex> lock(self->mu);
            if (!self->localNidSupported)
                return kUbShmemErrNotSupported;
            outNid = self->localNid;
            return 0;
        };
        ops.lookupClusterStatsFn = [self](std::vector<UbClusterHostStat>& out) -> int {
            std::lock_guard<std::mutex> lock(self->mu);
            out = self->clusterHosts;
            // Model physical consumption through successful deletion, not just until unmap.
            if (self->accountLiveObjects) {
                for (auto& host : out) {
                    for (const auto& entry : self->objects) {
                        const auto& obj = entry.second;
                        if (obj.host == host.hostName)
                            host.freeBytes -= std::min<uint64_t>(host.freeBytes, obj.size);
                    }
                }
            }
            return 0;
        };
        ops.allocateWithProviderFn = [self](const std::string& host, const std::string& name, size_t size, uint32_t,
                                            uint64_t flags) -> int {
            std::lock_guard<std::mutex> lock(self->mu);
            self->allocCalls.fetch_add(1, std::memory_order_relaxed);
            self->allocHostLog.push_back(host);
            self->allocFlagsLog.push_back(flags);
            if (name.size() > kUbDynShmemMaxNameLen) {
                return kUbShmemErrParamInvalid;
            }
            if (self->failPmdHugePage && (flags & kUbShmemFlagMmapHugetlbPmd) != 0) {
                return kUbShmemErrNotSupported;
            }
            if (self->failAllocHosts.count(host) > 0) {
                return kUbShmemErrMallocFail;
            }
            auto fit = self->hostAllocRemainingFailures.find(host);
            if (fit != self->hostAllocRemainingFailures.end() && fit->second > 0) {
                fit->second--;
                return kUbShmemErrMallocFail;
            }
            if (self->objects.count(name) > 0) {
                return kUbShmemErrAlreadyExist;
            }
            MockShmemObject obj;
            obj.host = host;
            obj.name = name;
            obj.size = size;
            obj.flags = flags;
            self->objects.emplace(name, std::move(obj));
            return 0;
        };
        ops.mapFn = [self](const std::string& name, size_t size, int, int, void** outPtr) -> int {
            std::lock_guard<std::mutex> lock(self->mu);
            self->mapCalls.fetch_add(1, std::memory_order_relaxed);
            auto it = self->objects.find(name);
            if (it == self->objects.end())
                return kUbShmemErrNotFound;
            if (self->failPmdMap && (it->second.flags & kUbShmemFlagMmapHugetlbPmd) != 0) {
                return kUbShmemErrNotSupported;
            }
            void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p == MAP_FAILED)
                return 6012;
            it->second.ptr = p;
            it->second.mapCount++;
            self->ptrToName[p] = name;
            *outPtr = p;
            return 0;
        };
        ops.setOwnershipFn = [self](const std::string& name, void*, size_t, int prot) -> int {
            std::lock_guard<std::mutex> lock(self->mu);
            auto it = self->objects.find(name);
            if (it == self->objects.end())
                return kUbShmemErrNotFound;
            self->setOwnershipCalls.fetch_add(1, std::memory_order_relaxed);
            self->setOwnershipProtLog.push_back(prot);
            return 0;
        };
        ops.unmapFn = [self](void* ptr, size_t size) -> int {
            std::lock_guard<std::mutex> lock(self->mu);
            auto pit = self->ptrToName.find(ptr);
            if (pit == self->ptrToName.end())
                return kUbShmemErrNotFound;
            auto oit = self->objects.find(pit->second);
            if (oit != self->objects.end()) {
                if (oit->second.mapCount > 0)
                    oit->second.mapCount--;
                oit->second.ptr = nullptr;
            }
            self->ptrToName.erase(pit);
            munmap(ptr, size);
            return 0;
        };
        ops.deallocateFn = [self](const std::string& name) -> int {
            std::lock_guard<std::mutex> lock(self->mu);
            self->deallocCalls.fetch_add(1, std::memory_order_relaxed);
            self->deallocNameLog.push_back(name);
            auto it = self->objects.find(name);
            if (it == self->objects.end())
                return kUbShmemErrNotFound;
            if (it->second.mapCount > 0 || it->second.forceInUsingOnDealloc) {
                return kUbShmemErrInUsing;
            }
            if (self->failDeallocTransient) {
                return 6040; // transient UBSM_ERR_NET
            }
            self->objects.erase(it);
            return 0;
        };
        ops.listLookupFn = [self](const std::string& prefix, std::vector<UbShmemObjectDesc>& outList) -> int {
            std::lock_guard<std::mutex> lock(self->mu);
            self->listLookupPrefixLog.push_back(prefix);
            outList.clear();
            for (const auto& kv : self->objects) {
                if (kv.first.rfind(prefix, 0) == 0) {
                    outList.push_back(UbShmemObjectDesc{kv.first, kv.second.size});
                }
            }
            return 0;
        };
        ops.hasSharedMemoryObjectsFn = [self]() -> bool {
            std::lock_guard<std::mutex> lock(self->mu);
            return self->hasSharedMemObjects;
        };
        return ops;
    }

    UbDynamicShmemHostOps BuildHostOps(const std::shared_ptr<MockUbEnv>& self) const
    {
        UbDynamicShmemHostOps ops;
        ops.getHostNameFn = [self]() -> std::string {
            std::lock_guard<std::mutex> lock(self->mu);
            return self->localHost;
        };
        ops.getPidNamespaceInodeFn = [self]() -> uint64_t {
            std::lock_guard<std::mutex> lock(self->mu);
            return self->pidNsInode;
        };
        ops.getSelfPidFn = [self]() -> uint32_t {
            std::lock_guard<std::mutex> lock(self->mu);
            return self->selfPid;
        };
        ops.probeProcessFn = [self](uint32_t pid) -> UbProcessProbe {
            std::lock_guard<std::mutex> lock(self->mu);
            auto it = self->processTable.find(pid);
            if (it == self->processTable.end()) {
                return UbProcessProbe{UbProcessState::Dead, 0};
            }
            return it->second;
        };
        ops.monotonicNowMsFn = [self]() -> int64_t {
            return self->monoNowMs.load(std::memory_order_acquire);
        };
        ops.wallEpochSecFn = [self]() -> uint64_t {
            return self->wallEpochSec.load(std::memory_order_acquire);
        };
        ops.readLocalMemSnapshotFn = [self]() -> UbLocalMemSnapshot {
            std::lock_guard<std::mutex> lock(self->mu);
            return self->localMem;
        };
        ops.readUbFeatureCcFn = [self](bool& outCc) -> bool {
            std::lock_guard<std::mutex> lock(self->mu);
            if (!self->ubFeatureAvailable)
                return false;
            outCc = self->ubFeatureCc;
            return true;
        };
        ops.randomU64Fn = [self]() -> uint64_t {
            return self->rngCounter.fetch_add(1, std::memory_order_relaxed);
        };
        return ops;
    }
};

struct ScopedPoolResetGuard {
    ScopedPoolResetGuard()
    {
        ResetAll();
    }
    ~ScopedPoolResetGuard()
    {
        ResetAll();
    }

    static void ResetAll()
    {
        ReleaseIdleOrdinaryThreadArenas(0);
        ClearIdleRemoteSpill();
        ResetRemoteLeasePoolForTest();
        ResetOrdinaryRemoteStatsForTest();
    }
};

template <class Pred>
bool WaitUntil(Pred ready, int timeoutMs = 3000)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!ready()) {
        if (std::chrono::steady_clock::now() >= end)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

class StderrCapture {
public:
    StderrCapture()
    {
        std::fflush(stderr);
        if (file_ && saved_ >= 0)
            active_ = dup2(fileno(file_), STDERR_FILENO) >= 0;
    }
    ~StderrCapture()
    {
        std::fflush(stderr);
        if (active_)
            (void)dup2(saved_, STDERR_FILENO);
        if (saved_ >= 0)
            close(saved_);
        if (file_)
            std::fclose(file_);
    }
    std::string Read() const
    {
        if (!active_)
            return {};
        std::fflush(stderr);
        char buf[16384];
        const auto n = pread(fileno(file_), buf, sizeof(buf), 0);
        return n > 0 ? std::string(buf, n) : std::string{};
    }

private:
    FILE* file_ = std::tmpfile();
    int saved_ = dup(STDERR_FILENO);
    bool active_ = false;
};

bool WaitPidWithTimeout(pid_t pid, int timeoutMs, int& outStatus)
{
    outStatus = 0;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        pid_t r = waitpid(pid, &outStatus, WNOHANG);
        if (r == pid) {
            return true;
        }
        if (r < 0 && errno != EINTR) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

// ============================================================================
// 1. Production Quota Boundary (6 GiB AGENTS.md Red Line) & High Concurrency
// ============================================================================
TEST(UbDynamicShmemPoolTest, ProductionQuota6GiBBoundaryAndConcurrentStress)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::UbLocal;
    cfg.unitBytes = 128 * kMiB;
    cfg.localElasticMaxBytes = 2 * kGiB; // First 2 GiB local ub_local, remaining 4 GiB spills to remote UB
    cfg.localReservePct = 15;
    cfg.remoteIdleMs = 60000;
    cfg.localIdleMs = 60000;
    cfg.scavengerEnabled = false;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
    SetUbDynamicShmemConfigForTest(cfg);
    SetUbBlockProviderForTest(provider);

    constexpr uint64_t kSixGiB = 6ULL * kGiB;
    ConfigureOrdinaryRemoteAllocator(kSixGiB);

    // 1. Acquire exactly 6 GiB (48 x 128 MiB) via AcquireOrdinaryLease
    std::vector<std::shared_ptr<RemoteSpillBlock>> blocks;
    blocks.reserve(48);
    for (int i = 0; i < 48; ++i) {
        auto blk = AcquireOrdinaryLease(128 * kMiB);
        ASSERT_NE(blk, nullptr);
        ASSERT_NE(blk->Data(), nullptr);
        ASSERT_GE(blk->Capacity(), 128 * kMiB);
        blk->Data()[0] = static_cast<uint8_t>(i);
        blk->Data()[blk->Capacity() - 1] = static_cast<uint8_t>(i ^ 0x5A);
        blocks.push_back(std::move(blk));
    }

    auto statsFull = GetRemoteLeaseStats();
    EXPECT_EQ(statsFull.borrowedBytes, kSixGiB);
    EXPECT_EQ(statsFull.ordinaryBorrowedBytes, kSixGiB);

    auto pStats = provider->GetStats();
    EXPECT_EQ(pStats.activeLocalOsMmapBytes, 0ULL);
    EXPECT_EQ(pStats.activeLocalUbShmemBytes, 2 * kGiB);
    EXPECT_EQ(pStats.activeRemoteUbShmemBytes, 4 * kGiB);
    EXPECT_EQ(pStats.ubSdkInitCount, 1ULL);

    // 2. Exceeding 6 GiB must fail cleanly and return nullptr
    auto overflowBlk = AcquireOrdinaryLease(128 * kMiB);
    EXPECT_EQ(overflowBlk, nullptr);
    EXPECT_EQ(GetRemoteLeaseStats().borrowedBytes, kSixGiB);

    // 3. Drain idle pool completely so concurrent stress actually hits localElasticMaxBytes -> remote overflow & 6 GiB cap!
    blocks.clear();
    ClearIdleRemoteSpill();
    uint64_t remoteBeforeStress = provider->GetStats().acquireRemoteUbShmemOk;

    // 4. High-concurrency stress: 8 threads each hold up to 7 blocks (56 x 128 MiB = 7 GiB > 6 GiB cap!)
    constexpr int kThreads = 8;
    constexpr int kHoldPerThread = 7;
    constexpr int kRoundsPerThread = 4;
    std::atomic<uint64_t> successAcquires{0};
    std::atomic<uint64_t> capExhaustedHits{0};
    std::mutex barrierMu;
    std::condition_variable barrierCv;
    int arrived = 0;

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            for (int r = 0; r < kRoundsPerThread; ++r) {
                std::vector<std::shared_ptr<RemoteSpillBlock>> held;
                held.reserve(kHoldPerThread);
                for (int k = 0; k < kHoldPerThread; ++k) {
                    auto b = AcquireOrdinaryLease(128 * kMiB);
                    if (b) {
                        b->Data()[0] = static_cast<uint8_t>(t + r + k);
                        successAcquires.fetch_add(1, std::memory_order_relaxed);
                        held.push_back(std::move(b));
                    } else {
                        capExhaustedHits.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                if (r == 0) {
                    // Synchronize round 0 so all 8 threads hold simultaneously and guaranteedly hit 6 GiB cap!
                    std::unique_lock<std::mutex> lk(barrierMu);
                    if (++arrived == kThreads) {
                        EXPECT_EQ(successAcquires.load(), 48ULL);
                        EXPECT_EQ(capExhaustedHits.load(), 8ULL);
                        const auto atBarrier = GetRemoteLeaseStats();
                        EXPECT_EQ(atBarrier.borrowedBytes, kSixGiB);
                        EXPECT_LE(atBarrier.peakBorrowedBytes, kSixGiB);
                        EXPECT_EQ(atBarrier.leaseFailCount, 0ULL);
                        barrierCv.notify_all();
                    } else {
                        EXPECT_TRUE(
                            barrierCv.wait_for(lk, std::chrono::seconds(10), [&]() { return arrived >= kThreads; }));
                    }
                }
                held.clear();
                std::this_thread::yield();
            }
        });
    }
    for (auto& w : workers)
        w.join();
    EXPECT_GT(successAcquires.load(), 0ULL);
    EXPECT_GT(capExhaustedHits.load(), 0ULL);
    EXPECT_GT(provider->GetStats().acquireRemoteUbShmemOk, remoteBeforeStress);

    ClearIdleRemoteSpill();
    EXPECT_TRUE(FinalizeRemoteMemory());
    auto finalPStats = provider->GetStats();
    EXPECT_EQ(finalPStats.activeLocalOsMmapBytes, 0ULL);
    EXPECT_EQ(finalPStats.activeLocalUbShmemBytes, 0ULL);
    EXPECT_EQ(finalPStats.activeRemoteUbShmemBytes, 0ULL);
}

// ============================================================================
// 2. Three Local-First Modes: os_mmap (Form I), ub_local (Form II), remote_only
// ============================================================================
TEST(UbDynamicShmemPoolTest, Mode1OsMmapZeroUbInitThenLazyOverflowOnCapAndPressure)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::OsMmap;
    cfg.localReservePct = 15;
    cfg.localElasticMaxBytes = 32 * kMiB;
    cfg.unitBytes = 16 * kMiB;
    cfg.localMemSampleIntervalMs = 1000;
    cfg.scavengerEnabled = false;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));

    // Phase A: Headroom 50% (> 15%) -> pure native os_mmap, ZERO UB SDK init!
    auto r1 = provider->AcquireBlock(16 * kMiB, true, false);
    auto r2 = provider->AcquireBlock(16 * kMiB, true, false);
    ASSERT_TRUE(r1.Ok());
    ASSERT_TRUE(r2.Ok());
    // os_mmap is disabled and normalized to ub_local, so acquiring locally initializes the SDK.
    EXPECT_EQ(r1.handle.locality, UbBlockLocality::LocalUbShmem);
    EXPECT_EQ(r2.handle.locality, UbBlockLocality::LocalUbShmem);
    EXPECT_EQ(r1.handle.hostName, "node-a");
    EXPECT_EQ(r2.handle.hostName, "node-a");
    EXPECT_EQ(provider->GetStats().acquireLocalOsMmapOk, 0ULL);
    EXPECT_EQ(env->initCalls.load(), 1ULL);
    EXPECT_TRUE(provider->GetStats().ubSdkInitialized);
    EXPECT_FALSE(provider->IsLocalMemoryPressured());

    // Phase B: Hit per-executor cap (32 MiB) -> lazy init UB SDK & overflow to Top-2 remote hosts (node-b, node-c)
    std::set<std::string> remoteHostsChosen;
    std::vector<UbBlockHandle> remoteHandles;
    for (int i = 0; i < 6; ++i) {
        auto rr = provider->AcquireBlock(16 * kMiB, true, false);
        ASSERT_TRUE(rr.Ok());
        EXPECT_EQ(rr.handle.locality, UbBlockLocality::RemoteUbShmem);
        EXPECT_NE(rr.handle.hostName, "node-a");
        EXPECT_NE(rr.handle.hostName, "node-d");
        remoteHostsChosen.insert(rr.handle.hostName);
        remoteHandles.push_back(std::move(rr.handle));
    }
    EXPECT_EQ(env->initCalls.load(), 1ULL);
    EXPECT_TRUE(provider->GetStats().ubSdkInitialized);
    EXPECT_TRUE(remoteHostsChosen.count("node-b") > 0);
    EXPECT_TRUE(remoteHostsChosen.count("node-c") > 0);

    for (auto& h : remoteHandles)
        EXPECT_EQ(provider->ReleaseBlock(std::move(h)), 0);
    EXPECT_EQ(provider->ReleaseBlock(std::move(r1.handle)), 0);
    EXPECT_EQ(provider->ReleaseBlock(std::move(r2.handle)), 0);

    // Phase C: Drop local available memory to 10% (< 15% reserve) & advance clock past 1s sample interval
    {
        std::lock_guard<std::mutex> lock(env->mu);
        env->localMem = UbLocalMemSnapshot{100ULL * kGiB, 10ULL * kGiB, true};
    }
    env->monoNowMs.fetch_add(1500);
    EXPECT_TRUE(provider->IsLocalMemoryPressured());

    auto rPressured = provider->AcquireBlock(16 * kMiB, true, false);
    ASSERT_TRUE(rPressured.Ok());
    EXPECT_EQ(rPressured.handle.locality, UbBlockLocality::RemoteUbShmem);
    EXPECT_EQ(provider->ReleaseBlock(std::move(rPressured.handle)), 0);
    EXPECT_TRUE(provider->Shutdown());
    EXPECT_EQ(env->finalizeCalls.load(), 1ULL);
}

TEST(UbDynamicShmemPoolTest, Mode2UbLocalPreferLocalThenFallbackAndCooldown)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::UbLocal;
    cfg.unitBytes = 16 * kMiB;
    cfg.remoteFailBackoffMs = 5000;
    cfg.scavengerEnabled = false;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));

    auto r1 = provider->AcquireBlock(16 * kMiB, true, false);
    ASSERT_TRUE(r1.Ok());
    EXPECT_EQ(r1.handle.locality, UbBlockLocality::LocalUbShmem);
    EXPECT_EQ(r1.handle.hostName, "node-a");
    EXPECT_EQ(provider->GetStats().acquireLocalOsMmapOk, 0ULL);

    // Fail local host and node-b -> failover to node-c and put node-b in cooldown
    {
        std::lock_guard<std::mutex> lock(env->mu);
        env->failAllocHosts.insert("node-a");
        env->failAllocHosts.insert("node-b");
        env->rngCounter.store(0);
    }
    auto r2 = provider->AcquireBlock(16 * kMiB, true, false);
    ASSERT_TRUE(r2.Ok());
    EXPECT_EQ(r2.handle.locality, UbBlockLocality::RemoteUbShmem);
    EXPECT_EQ(r2.handle.hostName, "node-c");

    // Clear node-b failure injection; during cooldown window, node-b must STILL not be attempted
    size_t logBefore = 0;
    {
        std::lock_guard<std::mutex> lock(env->mu);
        env->failAllocHosts.erase("node-b");
        logBefore = env->allocHostLog.size();
        env->rngCounter.store(0);
    }
    auto r3 = provider->AcquireBlock(16 * kMiB, true, false);
    ASSERT_TRUE(r3.Ok());
    EXPECT_EQ(r3.handle.locality, UbBlockLocality::RemoteUbShmem);
    EXPECT_NE(r3.handle.hostName, "node-b");
    {
        std::lock_guard<std::mutex> lock(env->mu);
        for (size_t i = logBefore; i < env->allocHostLog.size(); ++i) {
            EXPECT_NE(env->allocHostLog[i], "node-b");
        }
    }

    // Advance past cooldown -> node-b becomes eligible again
    env->monoNowMs.fetch_add(6000);
    {
        std::lock_guard<std::mutex> lock(env->mu);
        env->rngCounter.store(0);
    }
    bool sawNodeB = false;
    std::vector<UbBlockHandle> postCool;
    for (int i = 0; i < 4; ++i) {
        auto rc = provider->AcquireBlock(16 * kMiB, true, false);
        ASSERT_TRUE(rc.Ok());
        if (rc.handle.hostName == "node-b")
            sawNodeB = true;
        postCool.push_back(std::move(rc.handle));
    }
    EXPECT_TRUE(sawNodeB);

    for (auto& h : postCool)
        EXPECT_EQ(provider->ReleaseBlock(std::move(h)), 0);
    EXPECT_EQ(provider->ReleaseBlock(std::move(r3.handle)), 0);
    EXPECT_EQ(provider->ReleaseBlock(std::move(r2.handle)), 0);
    EXPECT_EQ(provider->ReleaseBlock(std::move(r1.handle)), 0);
    EXPECT_TRUE(provider->Shutdown());
}

TEST(UbDynamicShmemPoolTest, Mode3RemoteOnlySkipsLocalAndDetectsCacheModesAndPmdFallback)
{
    ScopedPoolResetGuard guard;
    const size_t pmdBytes = (::sysconf(_SC_PAGESIZE) == 65536 ? 512 : 16) * kMiB;
    auto env = std::make_shared<MockUbEnv>();
    env->ubFeatureAvailable = true;
    env->ubFeatureCc = false;
    env->failPmdHugePage = true;

    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::RemoteOnly;
    cfg.cacheMode = UbShmemCacheMode::Auto;
    cfg.unitBytes = pmdBytes;
    cfg.hugePageEnabled = true;
    cfg.scavengerEnabled = false;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));

    auto r1 = provider->AcquireBlock(pmdBytes, true, false);
    ASSERT_TRUE(r1.Ok());
    EXPECT_EQ(r1.handle.locality, UbBlockLocality::RemoteUbShmem);
    EXPECT_TRUE(r1.handle.nonCache);
    EXPECT_FALSE(r1.handle.hugePage);
    EXPECT_EQ(provider->GetStats().acquireLocalOsMmapOk, 0ULL);
    EXPECT_EQ(provider->GetStats().acquireLocalUbShmemOk, 0ULL);
    EXPECT_EQ(provider->GetStats().resolvedCacheMode, UbShmemCacheMode::NcCc);

    size_t flagsBefore = 0;
    {
        std::lock_guard<std::mutex> lock(env->mu);
        flagsBefore = env->allocFlagsLog.size();
    }
    auto r2 = provider->AcquireBlock(pmdBytes, true, false);
    ASSERT_TRUE(r2.Ok());
    {
        std::lock_guard<std::mutex> lock(env->mu);
        ASSERT_EQ(env->allocFlagsLog.size(), flagsBefore + 1);
        uint64_t f = env->allocFlagsLog.back();
        EXPECT_EQ(f & kUbShmemFlagMmapHugetlbPmd, 0ULL);
        EXPECT_NE(f & kUbShmemFlagOnlyImportNonCache, 0ULL);
        EXPECT_NE(f & kUbShmemFlagMemAnonymous, 0ULL);
    }

    EXPECT_EQ(provider->ReleaseBlock(std::move(r2.handle)), 0);
    EXPECT_EQ(provider->ReleaseBlock(std::move(r1.handle)), 0);
    EXPECT_TRUE(provider->Shutdown());

    // CC + ccOwnership=true calls set_ownership(RW) on acquire and set_ownership(NONE) on release
    auto envCc = std::make_shared<MockUbEnv>();
    envCc->ubFeatureAvailable = true;
    envCc->ubFeatureCc = true;
    UbDynamicShmemConfig ccCfg;
    ccCfg.localMode = UbShmemLocalMode::RemoteOnly;
    ccCfg.cacheMode = UbShmemCacheMode::Auto;
    ccCfg.ccOwnership = true;
    ccCfg.unitBytes = pmdBytes;
    ccCfg.scavengerEnabled = false;
    auto ccProv = CreateDynamicShmemBlockProviderWithOps(ccCfg, envCc->BuildSdkOps(envCc), envCc->BuildHostOps(envCc));
    auto rCc = ccProv->AcquireBlock(pmdBytes, true, false);
    ASSERT_TRUE(rCc.Ok());
    EXPECT_FALSE(rCc.handle.nonCache);
    EXPECT_EQ(envCc->setOwnershipCalls.load(), 1ULL);
    EXPECT_EQ(ccProv->ReleaseBlock(std::move(rCc.handle)), 0);
    EXPECT_EQ(envCc->setOwnershipCalls.load(), 2ULL);
    {
        std::lock_guard<std::mutex> lock(envCc->mu);
        ASSERT_EQ(envCc->setOwnershipProtLog.size(), 2ULL);
        EXPECT_EQ(envCc->setOwnershipProtLog[0], PROT_READ | PROT_WRITE);
        EXPECT_EQ(envCc->setOwnershipProtLog[1], PROT_NONE);
    }
    EXPECT_TRUE(ccProv->Shutdown());
}

// ============================================================================
// 3. Idle reuse, pressure trim and multi-unit requests
// ============================================================================
TEST(UbDynamicShmemPoolTest, DualIdleQueuesLocalFirstRemoteFirstAndPressureTrim)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();

    auto poolClockNs = std::make_shared<std::atomic<int64_t>>(1000LL * 1000 * 1000 * 1000LL);
    RemoteLeaseTestHooks hooks;
    hooks.clockNowNsFn = [poolClockNs]() -> int64_t {
        return poolClockNs->load(std::memory_order_acquire);
    };
    SetRemoteLeaseTestHooksForTest(hooks);

    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::UbLocal;
    cfg.unitBytes = 16 * kMiB;
    cfg.localElasticMaxBytes = 48 * kMiB;
    cfg.localReservePct = 15;
    cfg.remoteIdleMs = 200; // Short deterministic window for fast non-flaky worker wakeup
    cfg.localIdleMs = 15000;
    cfg.localHotKeepBlocks = 4;
    cfg.pressuredLocalHotKeepBlocks = 1;
    cfg.localMemSampleIntervalMs = 100;
    cfg.scavengerEnabled = false;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
    SetUbDynamicShmemConfigForTest(cfg);
    SetUbBlockProviderForTest(provider);
    ConfigureOrdinaryRemoteAllocator(128 * kMiB);

    auto b1 = AcquireOrdinaryLease(16 * kMiB);
    auto b2 = AcquireOrdinaryLease(16 * kMiB);
    auto b3 = AcquireOrdinaryLease(16 * kMiB);
    auto b4 = AcquireOrdinaryLease(16 * kMiB); // overflows to remote
    ASSERT_NE(b1, nullptr);
    ASSERT_NE(b2, nullptr);
    ASSERT_NE(b3, nullptr);
    ASSERT_NE(b4, nullptr);
    uint8_t* localAddr1 = b1->Data();
    uint8_t* localAddr2 = b2->Data();
    uint8_t* localAddr3 = b3->Data();
    uint8_t* remoteAddr4 = b4->Data();

    EXPECT_EQ(provider->GetStats().acquireLocalOsMmapOk, 0ULL);
    EXPECT_EQ(provider->GetStats().acquireLocalUbShmemOk, 3ULL);
    EXPECT_EQ(provider->GetStats().acquireRemoteUbShmemOk, 1ULL);

    b4.reset();
    b3.reset();
    b2.reset();
    b1.reset();

    // Must prefer localIdle over remoteIdle
    auto reuse1 = AcquireOrdinaryLease(16 * kMiB);
    ASSERT_NE(reuse1, nullptr);
    bool isLocalAddr = (reuse1->Data() == localAddr1 || reuse1->Data() == localAddr2 || reuse1->Data() == localAddr3);
    EXPECT_TRUE(isLocalAddr);
    EXPECT_NE(reuse1->Data(), remoteAddr4);
    reuse1.reset();

    // Advance mock clock by 500ms (> 200ms remoteIdleMs, < 15s localIdleMs)
    poolClockNs->fetch_add(500LL * 1000 * 1000LL, std::memory_order_acq_rel);
    env->monoNowMs.fetch_add(500, std::memory_order_acq_rel);

    auto waitUntil = [](auto pred, int maxMs) -> bool {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(maxMs);
        while (std::chrono::steady_clock::now() < deadline) {
            if (pred())
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return pred();
    };

    bool remoteEvicted = waitUntil([&]() { return provider->GetStats().releaseRemoteUbShmemOk >= 1; }, 3000);
    EXPECT_TRUE(remoteEvicted);
    EXPECT_EQ(provider->GetStats().activeRemoteUbShmemBytes, 0ULL);
    EXPECT_EQ(provider->GetStats().activeLocalUbShmemBytes, 48 * kMiB);

    // Trigger local memory pressure (< 15%) -> background monitor must trim localIdle to <= 1 block
    {
        std::lock_guard<std::mutex> lock(env->mu);
        env->localMem = UbLocalMemSnapshot{100ULL * kGiB, 10ULL * kGiB, true};
    }
    poolClockNs->fetch_add(500LL * 1000 * 1000LL, std::memory_order_acq_rel);
    env->monoNowMs.fetch_add(500, std::memory_order_acq_rel);

    bool localTrimmed = waitUntil([&]() { return provider->GetStats().activeLocalUbShmemBytes <= 16 * kMiB; }, 3000);
    EXPECT_TRUE(localTrimmed);
    EXPECT_LE(provider->GetStats().activeLocalUbShmemBytes, 16 * kMiB);

    ClearIdleRemoteSpill();
    EXPECT_TRUE(FinalizeRemoteMemory());
}

TEST(UbDynamicShmemPoolTest, DedicatedOversizedBlockDirectAcquireAndReleaseNoIdleCaching)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::UbLocal;
    cfg.unitBytes = 16 * kMiB;
    cfg.localElasticMaxBytes = 256 * kMiB;
    cfg.scavengerEnabled = false;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
    SetUbDynamicShmemConfigForTest(cfg);
    SetUbBlockProviderForTest(provider);
    ConfigureOrdinaryRemoteAllocator(256 * kMiB);

    auto big1 = AcquireOrdinaryLease(24 * kMiB);
    ASSERT_NE(big1, nullptr);
    EXPECT_GE(big1->Capacity(), 32 * kMiB);
    EXPECT_EQ(provider->GetStats().acquireDedicatedOk, 1ULL);
    EXPECT_EQ(provider->GetStats().activeLocalUbShmemBytes, 32 * kMiB);

    big1.reset();
    EXPECT_EQ(provider->GetStats().releaseLocalUbShmemOk, 1ULL);
    EXPECT_EQ(provider->GetStats().activeLocalUbShmemBytes, 0ULL);

    auto big2 = AcquireOrdinaryLease(32 * kMiB);
    ASSERT_NE(big2, nullptr);
    EXPECT_EQ(provider->GetStats().acquireDedicatedOk, 2ULL);
    big2.reset();
    EXPECT_EQ(provider->GetStats().releaseLocalUbShmemOk, 2ULL);
    EXPECT_EQ(provider->GetStats().activeLocalUbShmemBytes, 0ULL);
    EXPECT_TRUE(FinalizeRemoteMemory());
}

static auto ConfigureBorrowTestPool(const std::shared_ptr<MockUbEnv>& env, const UbDynamicShmemConfig& cfg,
                                    uint64_t limit)
{
    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
    SetUbDynamicShmemConfigForTest(cfg);
    SetUbBlockProviderForTest(provider);
    ConfigureTaskUbPool(limit);
    return provider;
}

TEST(UbDynamicShmemPoolTest, MultiUnitReservationsReuseOneMappingAcrossBackends)
{
    for (auto mode : {UbShmemLocalMode::OsMmap, UbShmemLocalMode::UbLocal, UbShmemLocalMode::RemoteOnly}) {
        SCOPED_TRACE(static_cast<int>(mode));
        ScopedPoolResetGuard guard;
        auto env = std::make_shared<MockUbEnv>();
        UbDynamicShmemConfig cfg;
        cfg.localMode = mode;
        cfg.unitBytes = 128 * kMiB;
        cfg.scavengerEnabled = false;
        auto provider = ConfigureBorrowTestPool(env, cfg, 6 * kGiB);
        const auto capacity = 2 * cfg.unitBytes;
        for (int i = 0; i < 64; ++i) {
            OperatorUbReservation grant;
            ASSERT_TRUE(grant.reserve(i % 2 ? capacity : cfg.unitBytes + 1));
            if (i % 2)
                grant.release(); // Also exercise call-scope destruction.
        }
        EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 0U);
        EXPECT_EQ(GetOrdinaryLeaseBorrowed(), capacity);
        EXPECT_EQ(GetRemoteLeaseStats().idleReuseCount, 63U);
        EXPECT_EQ(provider->GetStats().acquireDedicatedOk, 1U);
        // OsMmap is normalized to UbLocal, so only RemoteOnly skips the local tier.
        EXPECT_EQ(provider->GetStats().acquireLocalOsMmapOk, 0U);
        EXPECT_EQ(provider->GetStats().acquireLocalUbShmemOk, mode == UbShmemLocalMode::RemoteOnly ? 0U : 1U);
        EXPECT_EQ(provider->GetStats().acquireRemoteUbShmemOk, mode == UbShmemLocalMode::RemoteOnly ? 1U : 0U);

        OperatorUbReservation grant;
        ASSERT_TRUE(grant.reserve(capacity));
        auto* payload = static_cast<uint8_t*>(grant.allocate(64, false));
        ASSERT_NE(payload, nullptr);
        payload[0] = 42;
        grant.release();
        ClearIdleRemoteSpill();
        EXPECT_EQ(GetOrdinaryLeaseBorrowed(), capacity);
        EXPECT_EQ(payload[0], 42);
        std::thread consumer([payload] { EXPECT_TRUE(FreeOrdinaryRemote(payload)); });
        consumer.join();
        ASSERT_TRUE(grant.reserve(capacity));
        auto* clean = static_cast<uint8_t*>(grant.allocate(64, true));
        ASSERT_NE(clean, nullptr);
        EXPECT_EQ(clean, payload);
        EXPECT_EQ(clean[0], 0);
        EXPECT_TRUE(FreeOrdinaryRemote(clean));
        grant.release();
        EXPECT_EQ(GetRemoteLeaseStats().leaseMallocCount, 1U);
        EXPECT_EQ(GetRemoteLeaseStats().leaseFreeCount, 0U);
        EXPECT_TRUE(FinalizeRemoteMemory());
        EXPECT_EQ(GetRemoteLeaseStats().leaseFreeCount, 1U);
        EXPECT_EQ(GetRemoteSpillBorrowed(), 0U);
        EXPECT_EQ(provider->GetStats().releaseLocalOsMmapOk, 0U);
        EXPECT_EQ(env->deallocCalls.load(), 1U);
    }
}

TEST(UbDynamicShmemPoolTest, MultiUnitIdleIsSizeMatchedAndYieldsToSharedQuota)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    UbDynamicShmemConfig cfg;
    cfg.unitBytes = 4 * kMiB;
    const auto unit = cfg.unitBytes;
    auto provider = ConfigureBorrowTestPool(env, cfg, 3 * unit);
    OperatorUbReservation grant;
    ASSERT_TRUE(grant.reserve(2 * unit));
    grant.release();
    auto small = AcquireOrdinaryLease(unit);
    ASSERT_NE(small, nullptr);
    EXPECT_EQ(small->Capacity(), unit);
    EXPECT_EQ(GetRemoteSpillBorrowed(), 3 * unit);
    ASSERT_TRUE(grant.reserve(unit + 1));
    EXPECT_FALSE(grant.reserve(3 * unit));
    EXPECT_EQ(grant.available(), unit + 64);
    grant.release();
    const auto held = ReserveUbBroadcastBytes(2 * unit);
    EXPECT_EQ(GetRemoteSpillBorrowed(), unit);
    EXPECT_FALSE(grant.reserve(2 * unit));
    ReleaseUbBroadcastBytes(held);
    ASSERT_TRUE(grant.reserve(2 * unit));
    grant.release();
    small.reset();
    EXPECT_LE(GetRemoteLeaseStats().peakBorrowedBytes, 3 * unit);
    ClearIdleRemoteSpill();
    EXPECT_EQ(provider->GetStats().activeLocalOsMmapBytes, 0U);
    EXPECT_EQ(provider->GetStats().activeLocalUbShmemBytes, 0U);
    EXPECT_EQ(GetRemoteSpillBorrowed(), 0U);
}

TEST(UbDynamicShmemPoolTest, MultiUnitColdRefillsOverlapAndRespectInFlightBudget)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    UbDynamicShmemConfig cfg;
    cfg.unitBytes = 4 * kMiB;
    constexpr int threads = 8;
    const auto bytes = 2 * cfg.unitBytes;
    auto provider = ConfigureBorrowTestPool(env, cfg, threads * bytes);
    std::atomic<int> entered{0};
    std::atomic<bool> resume{false};
    RemoteLeaseTestHooks hooks;
    hooks.afterSdkMallocBeforeRelockFn = [&] {
        ++entered;
        OperatorUbReservation nested;
        EXPECT_FALSE(nested.reserve(bytes));
        EXPECT_TRUE(WaitUntil([&] { return resume.load(); }, 10000));
    };
    SetRemoteLeaseTestHooksForTest(hooks);
    OperatorUbReservation grants[threads];
    std::vector<std::thread> workers;
    for (int i = 0; i < threads; ++i) {
        workers.emplace_back([&, i] { EXPECT_TRUE(grants[i].reserve(bytes)); });
    }
    const bool overlapping = WaitUntil([&] { return entered.load() == threads; });
    EXPECT_TRUE(overlapping);
    if (overlapping) {
        EXPECT_EQ(GetRemoteLeaseStats().reservedOrdinaryBytes, threads * bytes);
        EXPECT_EQ(AcquireOrdinaryLease(bytes), nullptr);
    }
    resume = true;
    for (auto& worker : workers)
        worker.join();
    SetRemoteLeaseTestHooksForTest({});
    EXPECT_EQ(GetRemoteLeaseStats().reservedOrdinaryBytes, 0U);
    for (auto& grant : grants)
        grant.release();
    for (auto& grant : grants)
        ASSERT_TRUE(grant.reserve(bytes));
    EXPECT_EQ(provider->GetStats().acquireAttempts, static_cast<uint64_t>(threads));
    for (auto& grant : grants)
        grant.release();
    EXPECT_TRUE(ShutdownRemoteMemoryForExit());
    EXPECT_EQ(GetRemoteSpillBorrowed(), 0U);
    EXPECT_EQ(provider->GetStats().releaseLocalOsMmapOk, 0ULL);
    EXPECT_EQ(env->deallocCalls.load(), static_cast<uint64_t>(threads));
}

TEST(UbDynamicShmemPoolTest, MultiUnitIdleHonorsLocalPressureAndRemoteExpiry)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    RemoteLeaseTestHooks hooks;
    hooks.clockNowNsFn = [env] {
        return env->monoNowMs.load() * 1000000LL;
    };
    SetRemoteLeaseTestHooksForTest(hooks);
    UbDynamicShmemConfig cfg;
    cfg.unitBytes = 4 * kMiB;
    cfg.localElasticMaxBytes = 2 * cfg.unitBytes;
    cfg.localMemSampleIntervalMs = 100;
    cfg.remoteIdleMs = 1000;
    cfg.scavengerEnabled = false;
    auto provider = ConfigureBorrowTestPool(env, cfg, 4 * cfg.unitBytes);
    OperatorUbReservation local, remote;
    ASSERT_TRUE(local.reserve(2 * cfg.unitBytes));
    ASSERT_TRUE(remote.reserve(2 * cfg.unitBytes));
    local.release();
    remote.release();
    ASSERT_EQ(provider->GetStats().activeRemoteUbShmemBytes, 2 * cfg.unitBytes);
    {
        std::lock_guard<std::mutex> lock(env->mu);
        env->localMem = UbLocalMemSnapshot{100 * kGiB, 10 * kGiB, true};
    }
    env->monoNowMs += 200;
    RefreshRemoteClusterBorrowabilityNowForTest();
    ASSERT_TRUE(WaitUntil([&] { return provider->GetStats().activeLocalUbShmemBytes == 0; }));
    EXPECT_EQ(provider->GetStats().activeLocalOsMmapBytes, 0U);
    EXPECT_EQ(provider->GetStats().activeRemoteUbShmemBytes, 2 * cfg.unitBytes);
    env->monoNowMs += 1000;
    EXPECT_TRUE(WaitUntil([] { return GetRemoteSpillBorrowed() == 0; }));
    EXPECT_EQ(provider->GetStats().activeRemoteUbShmemBytes, 0U);
}

// ============================================================================
// 4. Fixed 42-Byte Naming & Scavenger Anti-False-Kill Precision Tests
// ============================================================================
TEST(UbDynamicShmemPoolTest, Fixed42ByteNamingFormatAndRoundTrip)
{
    const std::string host = "super-long-compute-hostname-node-26.cluster.internal";
    const uint64_t pidNs = 0xF02600001234ULL;
    const uint32_t pid = 0x1A2B3C;
    const uint64_t startTime = 0xDEADBEEFCAFEULL;
    const uint64_t epochSec = 0x1700123456ULL;
    const uint16_t seq = 0x9F0E;

    std::string prefix = FormatDynamicShmemPrefix(host, pidNs);
    std::string name = FormatDynamicShmemName(host, pidNs, pid, startTime, epochSec, seq);

    EXPECT_EQ(name.size(), kUbDynShmemFixedNameLen);
    EXPECT_LT(name.size(), kUbDynShmemMaxNameLen);
    EXPECT_EQ(name.rfind(prefix, 0), 0ULL);
    for (char c : name) {
        EXPECT_FALSE(c >= 'A' && c <= 'Z');
    }

    ParsedDynamicShmemName parsed{};
    ASSERT_TRUE(ParseDynamicShmemName(name, parsed));
    EXPECT_EQ(parsed.host24, ComputeDynamicShmemHostHash24(host));
    EXPECT_EQ(parsed.pidNs24, static_cast<uint32_t>(pidNs & 0xFFFFFFULL));
    EXPECT_EQ(parsed.pid, pid & 0xFFFFFFU);
    EXPECT_EQ(parsed.start32, static_cast<uint32_t>(startTime & 0xFFFFFFFFULL));
    EXPECT_EQ(parsed.epoch32, static_cast<uint32_t>(epochSec & 0xFFFFFFFFULL));
    EXPECT_EQ(parsed.seq16, seq);

    ParsedDynamicShmemName bad{};
    EXPECT_FALSE(ParseDynamicShmemName("u1-short", bad));
    EXPECT_FALSE(ParseDynamicShmemName(name + "0", bad));
    std::string badHex = name;
    badHex[5] = 'g';
    EXPECT_FALSE(ParseDynamicShmemName(badHex, bad));
    std::string badDash = name;
    badDash[2] = '_';
    EXPECT_FALSE(ParseDynamicShmemName(badDash, bad));
}

TEST(UbDynamicShmemPoolTest, ScavengerAntiFalseKillAndPrecisionCleanup)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    const uint64_t nowEpoch = 1700001000ULL;
    env->wallEpochSec.store(nowEpoch);
    env->localHost = "node-a";
    env->pidNsInode = 0xABCDEFULL;
    env->selfPid = 1000;
    env->selfStartTime = 50000;

    env->processTable[1000] = UbProcessProbe{UbProcessState::Alive, 50000};
    env->processTable[2001] = UbProcessProbe{UbProcessState::Alive, 77777};
    env->processTable[2002] = UbProcessProbe{UbProcessState::Dead, 0};
    env->processTable[2003] = UbProcessProbe{UbProcessState::Alive, 99999};
    env->processTable[2004] = UbProcessProbe{UbProcessState::Dead, 0};
    env->processTable[2005] = UbProcessProbe{UbProcessState::Dead, 0};
    env->processTable[2006] = UbProcessProbe{UbProcessState::Dead, 0};

    auto addObj = [&](const std::string& name, bool inUsing = false) {
        std::lock_guard<std::mutex> lock(env->mu);
        MockShmemObject obj;
        obj.host = "node-b";
        obj.name = name;
        obj.size = 16 * kMiB;
        obj.forceInUsingOnDealloc = inUsing;
        env->objects.emplace(name, std::move(obj));
    };

    const std::string nOtherNs = FormatDynamicShmemName("node-a", 0x999999ULL, 2002, 11111, nowEpoch - 300, 1);
    const std::string nSelf = FormatDynamicShmemName("node-a", 0xABCDEFULL, 1000, 50000, nowEpoch - 300, 2);
    const std::string nNtpRollback = FormatDynamicShmemName("node-a", 0xABCDEFULL, 2006, 22222, nowEpoch + 120, 3);
    const std::string nGrace = FormatDynamicShmemName("node-a", 0xABCDEFULL, 2005, 33333, nowEpoch - 30, 4);
    const std::string nAlive = FormatDynamicShmemName("node-a", 0xABCDEFULL, 2001, 77777, nowEpoch - 300, 5);
    const std::string nDead = FormatDynamicShmemName("node-a", 0xABCDEFULL, 2002, 44444, nowEpoch - 300, 6);
    const std::string nPidWrap = FormatDynamicShmemName("node-a", 0xABCDEFULL, 2003, 88888, nowEpoch - 300, 7);
    const std::string nInUsing = FormatDynamicShmemName("node-a", 0xABCDEFULL, 2004, 55555, nowEpoch - 300, 8);

    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::RemoteOnly;
    cfg.unitBytes = 16 * kMiB;
    cfg.scavengerEnabled = true;
    cfg.scavengerGraceSec = 60;
    cfg.scavengerIntervalMs = 30000;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));

    auto warm = provider->AcquireBlock(16 * kMiB, false, false);
    ASSERT_TRUE(warm.Ok());
    EXPECT_EQ(provider->ReleaseBlock(std::move(warm.handle)), 0);

    addObj(nOtherNs);
    addObj(nSelf);
    addObj(nNtpRollback);
    addObj(nGrace);
    addObj(nAlive);
    addObj(nDead);
    addObj(nPidWrap);
    addObj(nInUsing, true);

    auto res = provider->RunScavenger(true);
    EXPECT_TRUE(res.executed);
    EXPECT_EQ(res.status, 0);
    EXPECT_EQ(res.scanned, 7ULL);
    EXPECT_EQ(res.reclaimed, 2ULL);
    EXPECT_EQ(res.skipped, 5ULL);

    {
        std::lock_guard<std::mutex> lock(env->mu);
        EXPECT_EQ(env->objects.count(nOtherNs), 1ULL);
        EXPECT_EQ(env->objects.count(nSelf), 1ULL);
        EXPECT_EQ(env->objects.count(nNtpRollback), 1ULL);
        EXPECT_EQ(env->objects.count(nGrace), 1ULL);
        EXPECT_EQ(env->objects.count(nAlive), 1ULL);
        EXPECT_EQ(env->objects.count(nInUsing), 1ULL);
        EXPECT_EQ(env->objects.count(nDead), 0ULL);
        EXPECT_EQ(env->objects.count(nPidWrap), 0ULL);
    }

    EXPECT_TRUE(provider->Shutdown());
}

// ============================================================================
// 5. Empty TLS 4 MiB Arena Active Reclaim + Concurrent Anti-ABA Stress
// ============================================================================
TEST(UbDynamicShmemPoolTest, EmptyTls4MiBArenaActiveReclaimUnpinsBackingBlock)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::UbLocal;
    cfg.unitBytes = 16 * kMiB;
    cfg.localElasticMaxBytes = 128 * kMiB;
    cfg.scavengerEnabled = false;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
    SetUbDynamicShmemConfigForTest(cfg);
    SetUbBlockProviderForTest(provider);
    ConfigureOrdinaryRemoteAllocator(128 * kMiB);

    std::mutex syncMu;
    std::condition_variable syncCv;
    int phase = 0;
    std::atomic<bool> workerError{false};

    std::thread longLived([&]() {
        // ScopeExit guarantees parent wait_for wakes promptly even on error
        ScopeExit notifyOnExit([&]() {
            std::lock_guard<std::mutex> lk(syncMu);
            if (phase < 1)
                phase = 1;
            if (phase < 3)
                phase = 3;
            syncCv.notify_all();
        });

        std::vector<void*> ptrs;
        for (int i = 0; i < 16; ++i) {
            void* p = TryBorrowOrdinaryRemote(4096, true);
            EXPECT_NE(p, nullptr);
            if (!p) {
                workerError.store(true, std::memory_order_release);
                return;
            }
            std::memset(p, 0xAB, 4096);
            ptrs.push_back(p);
        }
        for (void* p : ptrs) {
            EXPECT_TRUE(FreeOrdinaryRemote(p));
        }

        {
            std::lock_guard<std::mutex> lk(syncMu);
            phase = 1;
        }
        syncCv.notify_all();

        {
            std::unique_lock<std::mutex> lk(syncMu);
            bool ok = syncCv.wait_for(lk, std::chrono::seconds(10), [&]() { return phase >= 2; });
            EXPECT_TRUE(ok);
            if (!ok) {
                workerError.store(true, std::memory_order_release);
                return;
            }
        }

        void* p2 = TryBorrowOrdinaryRemote(4096, true);
        EXPECT_NE(p2, nullptr);
        if (p2) {
            std::memset(p2, 0xCD, 4096);
            EXPECT_TRUE(FreeOrdinaryRemote(p2));
        } else {
            workerError.store(true, std::memory_order_release);
        }

        {
            std::lock_guard<std::mutex> lk(syncMu);
            phase = 3;
        }
        syncCv.notify_all();
    });

    {
        std::unique_lock<std::mutex> lk(syncMu);
        bool reached1 = syncCv.wait_for(lk, std::chrono::seconds(10), [&]() { return phase >= 1; });
        EXPECT_TRUE(reached1);
    }

    if (!workerError.load(std::memory_order_acquire)) {
        EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 0ULL);
        ReleaseIdleOrdinaryThreadArenas(0);
        ClearIdleRemoteSpill();

        auto stAfterReclaim = provider->GetStats();
        EXPECT_GE(stAfterReclaim.releaseLocalUbShmemOk, 1ULL);
        EXPECT_EQ(stAfterReclaim.activeLocalOsMmapBytes, 0ULL);
        EXPECT_EQ(stAfterReclaim.activeLocalUbShmemBytes, 0ULL);
    }

    {
        std::lock_guard<std::mutex> lk(syncMu);
        phase = 2;
    }
    syncCv.notify_all();
    longLived.join();

    EXPECT_FALSE(workerError.load());
    ReleaseIdleOrdinaryThreadArenas(0);
    ClearIdleRemoteSpill();
    EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 0ULL);
    EXPECT_EQ(provider->GetStats().activeLocalOsMmapBytes, 0ULL);
    EXPECT_EQ(provider->GetStats().activeLocalUbShmemBytes, 0ULL);
    EXPECT_TRUE(FinalizeRemoteMemory());
}

TEST(UbDynamicShmemPoolTest, ConcurrentCrossThreadFreeAndArenaRetireAntiAbaStress)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::UbLocal;
    cfg.unitBytes = 16 * kMiB;
    cfg.localElasticMaxBytes = 256 * kMiB;
    cfg.scavengerEnabled = false;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
    SetUbDynamicShmemConfigForTest(cfg);
    SetUbBlockProviderForTest(provider);
    ConfigureOrdinaryRemoteAllocator(256 * kMiB);

    constexpr int kProducers = 4;
    constexpr int kConsumers = 4;
    constexpr int kAllocsPerProducer = 250;

    std::mutex qMu;
    std::condition_variable qCv;
    std::vector<void*> queue;
    std::atomic<int> activeProducers{kProducers};
    std::atomic<bool> stopReclaim{false};
    std::atomic<uint64_t> allocatedCount{0};
    std::atomic<uint64_t> freedCount{0};

    std::vector<std::thread> reclaimers;
    for (int r = 0; r < 2; ++r) {
        reclaimers.emplace_back([&]() {
            while (!stopReclaim.load(std::memory_order_acquire)) {
                ReleaseIdleOrdinaryThreadArenas(0);
                std::this_thread::yield();
            }
        });
    }

    std::vector<std::thread> consumers;
    for (int c = 0; c < kConsumers; ++c) {
        consumers.emplace_back([&]() {
            while (true) {
                void* ptr = nullptr;
                {
                    std::unique_lock<std::mutex> lk(qMu);
                    qCv.wait_for(lk, std::chrono::seconds(10), [&]() {
                        return !queue.empty() || activeProducers.load(std::memory_order_acquire) == 0;
                    });
                    if (queue.empty())
                        break;
                    ptr = queue.back();
                    queue.pop_back();
                }
                EXPECT_TRUE(FreeOrdinaryRemote(ptr));
                freedCount.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p) {
        producers.emplace_back([&, p]() {
            ScopeExit doneGuard([&]() {
                if (activeProducers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    std::lock_guard<std::mutex> lk(qMu);
                    qCv.notify_all();
                }
            });
            for (int i = 0; i < kAllocsPerProducer; ++i) {
                size_t sz = (i % 25 == 0) ? (64 * 1024) : (1024 + (i % 7) * 512);
                void* ptr = TryBorrowOrdinaryRemote(static_cast<int64_t>(sz), false);
                EXPECT_NE(ptr, nullptr);
                if (!ptr)
                    break;
                allocatedCount.fetch_add(1, std::memory_order_relaxed);
                std::memset(ptr, static_cast<int>((p + i) & 0xFF), std::min<size_t>(sz, 64));
                if (i % 3 == 0) {
                    EXPECT_TRUE(FreeOrdinaryRemote(ptr));
                    freedCount.fetch_add(1, std::memory_order_relaxed);
                } else {
                    {
                        std::lock_guard<std::mutex> lk(qMu);
                        queue.push_back(ptr);
                    }
                    qCv.notify_one();
                }
            }
        });
    }

    for (auto& t : producers)
        t.join();
    for (auto& t : consumers)
        t.join();
    stopReclaim.store(true, std::memory_order_release);
    for (auto& t : reclaimers)
        t.join();

    EXPECT_EQ(allocatedCount.load(), static_cast<uint64_t>(kProducers * kAllocsPerProducer));
    EXPECT_EQ(freedCount.load(), allocatedCount.load());
    EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 0ULL);

    ReleaseIdleOrdinaryThreadArenas(0);
    ClearIdleRemoteSpill();
    EXPECT_TRUE(FinalizeRemoteMemory());
    EXPECT_EQ(provider->GetStats().activeLocalOsMmapBytes, 0ULL);
    EXPECT_EQ(provider->GetStats().activeLocalUbShmemBytes, 0ULL);
}

// ============================================================================
// 6. Timeout-Protected Subprocess Regression (AGENTS.md Red Line)
// ============================================================================
TEST(UbDynamicShmemPoolTest, SubprocessWithTimeoutAtexitCleanupAndCrashScavenger)
{
    ScopedPoolResetGuard guard;
    FinalizeRemoteMemory();

    // --- Part A: ForceCleanupAllDynamicShmemProvidersOnExit() in fork()+_exit(0) child (safe inside omtest!) ---
    {
        char markerPath[] = "/tmp/ub_dyn_atexit_XXXXXX";
        int fd = mkstemp(markerPath);
        ASSERT_GE(fd, 0);
        close(fd);
        ScopeExit unlinkGuard([&]() { unlink(markerPath); });

        std::fflush(nullptr);
        pid_t child = fork();
        ASSERT_GE(child, 0);
        if (child == 0) {
            auto cEnv = std::make_shared<MockUbEnv>();
            UbDynamicShmemConfig cfg;
            cfg.localMode = UbShmemLocalMode::RemoteOnly;
            cfg.unitBytes = 16 * kMiB;
            cfg.scavengerEnabled = false;

            auto sdkOps = cEnv->BuildSdkOps(cEnv);
            std::string outPath(markerPath);
            auto origDealloc = sdkOps.deallocateFn;
            sdkOps.deallocateFn = [origDealloc, outPath](const std::string& name) -> int {
                int rc = origDealloc(name);
                if (rc == 0) {
                    std::ofstream ofs(outPath, std::ios::app);
                    ofs << name << "\n";
                }
                return rc;
            };

            auto prov = CreateDynamicShmemBlockProviderWithOps(cfg, sdkOps, cEnv->BuildHostOps(cEnv));
            std::vector<std::thread> threads;
            for (int t = 0; t < 4; ++t) {
                threads.emplace_back([&]() {
                    for (int r = 0; r < 5; ++r) {
                        auto res = prov->AcquireBlock(16 * kMiB, false, false);
                        if (res.Ok()) {
                            prov->ReleaseBlock(std::move(res.handle));
                        }
                    }
                });
            }
            for (auto& t : threads)
                t.join();

            // Leave 2 active blocks un-released and invoke the exact atexit handler before _exit(0)
            auto leak1 = prov->AcquireBlock(16 * kMiB, false, false);
            auto leak2 = prov->AcquireBlock(16 * kMiB, false, false);
            if (!leak1.Ok() || !leak2.Ok())
                _exit(10);
            ForceCleanupAllDynamicShmemProvidersOnExit();
            // Verify zero active bytes remain
            if (prov->GetStats().activeRemoteUbShmemBytes != 0)
                _exit(11);
            _exit(0);
        }

        int status = 0;
        bool finished = WaitPidWithTimeout(child, 10000, status);
        EXPECT_TRUE(finished);
        EXPECT_TRUE(WIFEXITED(status));
        EXPECT_EQ(WEXITSTATUS(status), 0);

        int deallocLines = 0;
        {
            std::ifstream ifs(markerPath);
            std::string line;
            while (std::getline(ifs, line)) {
                if (!line.empty())
                    deallocLines++;
            }
        }
        EXPECT_EQ(deallocLines, 22);
    }

    // --- Part B: Subprocess SIGKILL + parent scavenger takeover ---
    {
        int pfd[2];
        ASSERT_EQ(pipe(pfd), 0);
        std::fflush(nullptr);
        pid_t child = fork();
        ASSERT_GE(child, 0);
        if (child == 0) {
            close(pfd[0]);
            uint32_t myPid = static_cast<uint32_t>(getpid());
            ssize_t ignored = write(pfd[1], &myPid, sizeof(myPid));
            (void)ignored;
            close(pfd[1]);
            (void)raise(SIGKILL);
            _exit(0);
        }
        close(pfd[1]);
        uint32_t deadChildPid = 0;
        ssize_t n = read(pfd[0], &deadChildPid, sizeof(deadChildPid));
        close(pfd[0]);
        ASSERT_EQ(n, static_cast<ssize_t>(sizeof(deadChildPid)));
        ASSERT_EQ(deadChildPid, static_cast<uint32_t>(child));

        int status = 0;
        bool finished = WaitPidWithTimeout(child, 5000, status);
        EXPECT_TRUE(finished);
        EXPECT_TRUE(WIFSIGNALED(status));
        EXPECT_EQ(WTERMSIG(status), SIGKILL);

        auto env = std::make_shared<MockUbEnv>();
        env->localHost = "node-a";
        env->pidNsInode = 0x555555ULL;
        env->selfPid = static_cast<uint32_t>(getpid());
        const uint64_t nowEpoch = 1700002000ULL;
        env->wallEpochSec.store(nowEpoch);

        std::string orphanName = FormatDynamicShmemName("node-a", 0x555555ULL, deadChildPid, 123456, nowEpoch - 120, 1);

        auto hostOps = env->BuildHostOps(env);
#if defined(__linux__)
        // On Linux, exercise real /proc/<pid>/stat probeProcessFn!
        hostOps.probeProcessFn = MakeDefaultUbDynamicShmemHostOps().probeProcessFn;
#else
        hostOps.probeProcessFn = [](uint32_t pid) -> UbProcessProbe {
            if (kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH) {
                return UbProcessProbe{UbProcessState::Dead, 0};
            }
            return UbProcessProbe{UbProcessState::Alive, 123456};
        };
#endif

        UbDynamicShmemConfig cfg;
        cfg.localMode = UbShmemLocalMode::RemoteOnly;
        cfg.unitBytes = 16 * kMiB;
        cfg.scavengerEnabled = true;
        cfg.scavengerGraceSec = 60;

        auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), hostOps);
        auto warm = provider->AcquireBlock(16 * kMiB, false, false);
        ASSERT_TRUE(warm.Ok());
        EXPECT_EQ(provider->ReleaseBlock(std::move(warm.handle)), 0);

        {
            std::lock_guard<std::mutex> lock(env->mu);
            MockShmemObject obj;
            obj.host = "node-b";
            obj.name = orphanName;
            obj.size = 16 * kMiB;
            env->objects.emplace(orphanName, std::move(obj));
        }

        auto res = provider->RunScavenger(true);
        EXPECT_TRUE(res.executed);
        EXPECT_EQ(res.reclaimed, 1ULL);
        {
            std::lock_guard<std::mutex> lock(env->mu);
            EXPECT_EQ(env->objects.count(orphanName), 0ULL);
        }
        EXPECT_TRUE(provider->Shutdown());
    }
}

// ============================================================================
// 8. Critic P1-1 & P1-3 Regression Tests
// ============================================================================
TEST(UbDynamicShmemPoolTest, AutoCacheModeFlipPreservesPmdHugePage)
{
    ScopedPoolResetGuard guard;
    const size_t pmdBytes = (::sysconf(_SC_PAGESIZE) == 65536 ? 512 : 16) * kMiB;
    auto env = std::make_shared<MockUbEnv>();
    env->ubFeatureAvailable = false;
    env->failPmdHugePage = false;

    auto sdkOps = env->BuildSdkOps(env);
    auto baseAlloc = sdkOps.allocateWithProviderFn;
    sdkOps.allocateWithProviderFn = [env, baseAlloc](const std::string& host, const std::string& name, size_t size,
                                                     uint32_t mode, uint64_t flags) -> int {
        const bool isNcCc = (flags & kUbShmemFlagOnlyImportNonCache) != 0;
        if (!isNcCc) {
            std::lock_guard<std::mutex> lock(env->mu);
            env->allocFlagsLog.push_back(flags);
            return kUbShmemErrNotSupported;
        }
        return baseAlloc(host, name, size, mode, flags);
    };

    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::RemoteOnly;
    cfg.cacheMode = UbShmemCacheMode::Auto;
    cfg.unitBytes = pmdBytes;
    cfg.hugePageEnabled = true;
    cfg.scavengerEnabled = false;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, sdkOps, env->BuildHostOps(env));

    auto r1 = provider->AcquireBlock(pmdBytes, false, false);
    ASSERT_TRUE(r1.Ok());
    EXPECT_TRUE(r1.handle.nonCache);
    EXPECT_TRUE(r1.handle.hugePage);
    EXPECT_EQ(provider->GetStats().resolvedCacheMode, UbShmemCacheMode::NcCc);
    EXPECT_TRUE(provider->GetStats().hugePageActive);

    size_t logBefore = 0;
    {
        std::lock_guard<std::mutex> lock(env->mu);
        logBefore = env->allocFlagsLog.size();
    }
    auto r2 = provider->AcquireBlock(pmdBytes, false, false);
    ASSERT_TRUE(r2.Ok());
    EXPECT_TRUE(r2.handle.hugePage);
    {
        std::lock_guard<std::mutex> lock(env->mu);
        ASSERT_EQ(env->allocFlagsLog.size(), logBefore + 1);
        EXPECT_NE(env->allocFlagsLog.back() & kUbShmemFlagMmapHugetlbPmd, 0ULL);
        EXPECT_NE(env->allocFlagsLog.back() & kUbShmemFlagOnlyImportNonCache, 0ULL);
    }

    EXPECT_EQ(provider->ReleaseBlock(std::move(r2.handle)), 0);
    EXPECT_EQ(provider->ReleaseBlock(std::move(r1.handle)), 0);
    EXPECT_TRUE(provider->Shutdown());
}

TEST(UbDynamicShmemPoolTest, DynamicShmemBhjCoexistenceFinalizeFallback)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();

    auto leaseInitCount = std::make_shared<std::atomic<uint64_t>>(0);
    auto leaseFinalizeCount = std::make_shared<std::atomic<uint64_t>>(0);
    RemoteLeaseTestHooks hooks;
    hooks.initFn = [leaseInitCount]() -> int {
        leaseInitCount->fetch_add(1, std::memory_order_relaxed);
        return 0;
    };
    hooks.finalizeFn = [leaseFinalizeCount]() -> int {
        leaseFinalizeCount->fetch_add(1, std::memory_order_relaxed);
        return 0;
    };
    SetRemoteLeaseTestHooksForTest(hooks);

    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::UbLocal;
    cfg.unitBytes = 16 * kMiB;
    cfg.localElasticMaxBytes = 128 * kMiB;
    cfg.scavengerEnabled = false;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
    SetUbDynamicShmemConfigForTest(cfg);
    SetUbBlockProviderForTest(provider);
    ConfigureOrdinaryRemoteAllocator(64 * kMiB);

    auto blk = AcquireOrdinaryLease(16 * kMiB);
    ASSERT_NE(blk, nullptr);
    // ub_local initializes the provider SDK eagerly on the first local acquire.
    EXPECT_EQ(provider->GetStats().ubSdkInitCount, 1ULL);

    EnsureRemoteMemoryInitialized();
    EXPECT_EQ(leaseInitCount->load(), 1ULL);

    blk.reset();
    ClearIdleRemoteSpill();
    EXPECT_TRUE(FinalizeRemoteMemory());
    EXPECT_EQ(leaseFinalizeCount->load(), 1ULL);
}

// ============================================================================
// 9. EGM P0/P1 Targeted Regression Tests (#32 Items 1..8)
// ============================================================================
TEST(UbDynamicShmemPoolTest, MapPmdFailureFallsBackWithoutBlacklistingHealthyHost)
{
    ScopedPoolResetGuard guard;
    const size_t pmdBytes = (::sysconf(_SC_PAGESIZE) == 65536 ? 512 : 16) * kMiB;
    auto env = std::make_shared<MockUbEnv>();
    // A second candidate makes a mistaken cooldown observable on the next request.
    env->clusterHosts = {
        MakeHostStat("node-a", 0, true, 256ULL * kGiB, 128ULL * kGiB, true),
        MakeHostStat("node-b", 1, true, 256ULL * kGiB, 200ULL * kGiB, true),
        MakeHostStat("node-c", 2, true, 256ULL * kGiB, 64ULL * kGiB, true),
    };
    env->failPmdMap = true;

    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::RemoteOnly;
    cfg.unitBytes = pmdBytes;
    cfg.hugePageEnabled = true;
    cfg.remoteFailBackoffMs = 60000;
    cfg.scavengerEnabled = false;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));

    // Must fall back from PMD on map failure, deallocate the orphan PMD object, succeed on node-b without cooldown
    auto r1 = provider->AcquireBlock(pmdBytes, false, false);
    ASSERT_TRUE(r1.Ok());
    EXPECT_EQ(r1.handle.hostName, "node-b");
    EXPECT_FALSE(r1.handle.hugePage);
    EXPECT_FALSE(provider->GetStats().hugePageActive);
    EXPECT_GE(env->deallocCalls.load(), 1ULL); // Rolled back failed PMD object

    // Immediate second acquire must still pick node-b (NOT blacklisted!) and skip PMD
    size_t flagsBefore = 0;
    {
        std::lock_guard<std::mutex> lock(env->mu);
        flagsBefore = env->allocFlagsLog.size();
    }
    auto r2 = provider->AcquireBlock(pmdBytes, false, false);
    ASSERT_TRUE(r2.Ok());
    EXPECT_EQ(r2.handle.hostName, "node-b");
    EXPECT_FALSE(r2.handle.hugePage);
    {
        std::lock_guard<std::mutex> lock(env->mu);
        ASSERT_EQ(env->allocFlagsLog.size(), flagsBefore + 1);
        EXPECT_EQ(env->allocFlagsLog.back() & kUbShmemFlagMmapHugetlbPmd, 0ULL);
    }

    EXPECT_EQ(provider->ReleaseBlock(std::move(r2.handle)), 0);
    EXPECT_EQ(provider->ReleaseBlock(std::move(r1.handle)), 0);
    EXPECT_TRUE(provider->Shutdown());
}

TEST(UbDynamicShmemPoolTest, ReleaseBlockUnmapOkDeallocFailDefersAndNeverKillsLiveBlock)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::RemoteOnly;
    cfg.unitBytes = 16 * kMiB;
    cfg.scavengerEnabled = false;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));

    auto r1 = provider->AcquireBlock(16 * kMiB, false, false);
    ASSERT_TRUE(r1.Ok());
    UbBlockHandle staleCopy = r1.handle; // Save old cookie/ptr to test no cross-cookie UAF
    std::string deferredObjName = r1.handle.objectName;

    // Make deallocate fail transiently while unmap succeeds
    {
        std::lock_guard<std::mutex> lock(env->mu);
        env->failDeallocTransient = true;
    }
    EXPECT_EQ(provider->ReleaseBlock(std::move(r1.handle)), 0); // VA unmapped -> returns 0 immediately!
    EXPECT_EQ(provider->GetStats().activeRemoteUbShmemBytes, 0ULL);
    EXPECT_EQ(provider->PendingDeallocCount(), 1ULL);

    // Acquire a fresh live block (OS may even reuse the exact same VA!)
    auto r2 = provider->AcquireBlock(16 * kMiB, false, false);
    ASSERT_TRUE(r2.Ok());
    reinterpret_cast<uint64_t*>(r2.handle.ptr)[0] = 0xCAFEBABE12345678ULL;

    // Releasing the stale handle with old cookie MUST NOT kill the new live block r2!
    UbBlockHandle staleAttempt = staleCopy;
    staleAttempt.ptr = r2.handle.ptr; // Even if VA matches r2's VA!
    EXPECT_NE(provider->ReleaseBlock(std::move(staleAttempt)), 0);
    EXPECT_EQ(provider->GetStats().activeRemoteUbShmemBytes, 16 * kMiB);
    EXPECT_EQ(reinterpret_cast<uint64_t*>(r2.handle.ptr)[0], 0xCAFEBABE12345678ULL);

    // Now deallocate recovers -> RunBackgroundMaintenance() must drain pendingDeallocNames_!
    {
        std::lock_guard<std::mutex> lock(env->mu);
        env->failDeallocTransient = false;
    }
    provider->RunBackgroundMaintenance();
    EXPECT_EQ(provider->PendingDeallocCount(), 0ULL);
    {
        std::lock_guard<std::mutex> lock(env->mu);
        EXPECT_EQ(env->objects.count(deferredObjName), 0ULL);
    }

    EXPECT_EQ(provider->ReleaseBlock(std::move(r2.handle)), 0);
    EXPECT_TRUE(provider->Shutdown());
}

TEST(UbDynamicShmemPoolTest, ConcurrentForceCleanupOnProcessExitAndShutdownRaceFree)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::RemoteOnly;
    cfg.unitBytes = 16 * kMiB;
    cfg.scavengerEnabled = false;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));

    // Acquire a few active blocks first
    std::vector<UbBlockHandle> active;
    for (int i = 0; i < 4; ++i) {
        auto r = provider->AcquireBlock(16 * kMiB, false, false);
        ASSERT_TRUE(r.Ok());
        active.push_back(std::move(r.handle));
    }

    // Concurrently race ForceCleanupOnProcessExit(), Shutdown(), and another AcquireBlock()
    std::atomic<bool> start{false};
    std::atomic<bool> shutdownResult{false};
    std::atomic<bool> finalizedWithObjects{false};

    std::thread tExit([&]() {
        while (!start.load(std::memory_order_acquire))
            std::this_thread::yield();
        provider->ForceCleanupOnProcessExit();
    });
    std::thread tShutdown([&]() {
        while (!start.load(std::memory_order_acquire))
            std::this_thread::yield();
        shutdownResult.store(provider->Shutdown(), std::memory_order_release);
        if (shutdownResult.load()) {
            std::lock_guard<std::mutex> lock(env->mu);
            finalizedWithObjects.store(!env->objects.empty());
        }
    });
    std::thread tAcq([&]() {
        while (!start.load(std::memory_order_acquire))
            std::this_thread::yield();
        auto r = provider->AcquireBlock(16 * kMiB, false, false);
        if (r.Ok()) {
            provider->ReleaseBlock(std::move(r.handle));
        }
    });

    start.store(true, std::memory_order_release);
    tExit.join();
    tShutdown.join();
    tAcq.join();
    EXPECT_FALSE(finalizedWithObjects.load());
    EXPECT_FALSE(provider->AcquireBlock(16 * kMiB, false, false).Ok());

    // After ForceCleanup + Shutdown complete, active bytes must be 0 and a follow-up Shutdown converges cleanly
    EXPECT_TRUE(provider->Shutdown());
    EXPECT_EQ(provider->GetStats().activeRemoteUbShmemBytes, 0ULL);
    {
        std::lock_guard<std::mutex> lock(env->mu);
        EXPECT_TRUE(env->objects.empty());
    }
}

TEST(UbDynamicShmemPoolTest, FormIOsMmap1sWindowBurstRespectsReservePctRedline)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    // 100 GiB total, 15% reserve = 15 GiB. Available = 15 GiB + 32 MiB (exactly 2 x 16 MiB headroom!).
    // Within the 1s cached sample window, readLocalMemSnapshotFn returns the SAME stale snapshot,
    // so the provider must track localOsMmapAllocatedSinceSampleBytes_ to stop block #3 from breaching 15%!
    env->localMem = UbLocalMemSnapshot{100ULL * kGiB, 15ULL * kGiB + 32ULL * kMiB, true};

    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::UbLocal;
    cfg.localReservePct = 15;
    cfg.localElasticMaxBytes = 4ULL * kGiB; // Huge cap so only 15% reserve redline limits local mmap
    cfg.unitBytes = 16 * kMiB;
    cfg.localMemSampleIntervalMs = 1000;
    cfg.scavengerEnabled = false;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));

    auto r1 = provider->AcquireBlock(16 * kMiB, true, false);
    auto r2 = provider->AcquireBlock(16 * kMiB, true, false);
    auto r3 = provider->AcquireBlock(16 * kMiB, true, false);
    ASSERT_TRUE(r1.Ok());
    ASSERT_TRUE(r2.Ok());
    ASSERT_TRUE(r3.Ok());

    // First 2 blocks fit in the 32 MiB headroom above 15% reserve; 3rd block MUST overflow to remote!
    EXPECT_EQ(r1.handle.locality, UbBlockLocality::LocalUbShmem);
    EXPECT_EQ(r2.handle.locality, UbBlockLocality::LocalUbShmem);
    EXPECT_EQ(r3.handle.locality, UbBlockLocality::RemoteUbShmem);
    EXPECT_EQ(provider->GetStats().acquireLocalOsMmapOk, 0ULL);

    EXPECT_EQ(provider->ReleaseBlock(std::move(r3.handle)), 0);
    EXPECT_EQ(provider->ReleaseBlock(std::move(r2.handle)), 0);
    EXPECT_EQ(provider->ReleaseBlock(std::move(r1.handle)), 0);
    EXPECT_TRUE(provider->Shutdown());
}

TEST(UbDynamicShmemPoolTest, UbFeatureHexParsingWithoutPrefix)
{
    bool cc = false;
    // Bit 3 = 0x8 -> CC supported
    EXPECT_TRUE(ParseUbFeatureCcHex("8", cc));
    EXPECT_TRUE(cc);
    EXPECT_TRUE(ParseUbFeatureCcHex("0f\n", cc));
    EXPECT_TRUE(cc);
    EXPECT_TRUE(ParseUbFeatureCcHex("1a", cc)); // 0x1a has Bit3=1
    EXPECT_TRUE(cc);
    EXPECT_TRUE(ParseUbFeatureCcHex("0x08", cc));
    EXPECT_TRUE(cc);

    // Bit 3 = 0 -> NC-CC
    EXPECT_TRUE(ParseUbFeatureCcHex("0", cc));
    EXPECT_FALSE(cc);
    EXPECT_TRUE(
        ParseUbFeatureCcHex("10", cc)); // 0x10 (16) has Bit3=0; decimal parsing would get 10 (0xA, Bit3=1) WRONG!
    EXPECT_FALSE(cc);
    EXPECT_TRUE(ParseUbFeatureCcHex("0x17", cc)); // 0x17 = 10111b -> Bit3=0
    EXPECT_FALSE(cc);

    // Malformed strings rejected
    EXPECT_FALSE(ParseUbFeatureCcHex("", cc));
    EXPECT_FALSE(ParseUbFeatureCcHex("   ", cc));
    EXPECT_FALSE(ParseUbFeatureCcHex("xyz", cc));
}

TEST(UbDynamicShmemPoolTest, ClusterSlotIdAndFqdnLocalHostFiltering)
{
    ScopedPoolResetGuard guard;

    // Case 1: Hostname boundary match prevents "node-2" from falsely matching "node-26"
    EXPECT_TRUE(UbHostNamesMatch("node-2", "node-2"));
    EXPECT_TRUE(UbHostNamesMatch("node-2", "node-2.cluster.internal"));
    EXPECT_TRUE(UbHostNamesMatch("node-2.cluster.internal", "node-2"));
    EXPECT_FALSE(UbHostNamesMatch("node-2", "node-26"));
    EXPECT_FALSE(UbHostNamesMatch("node-2", "node-26.cluster.internal"));

    // Case 2: slot_id matches local host even if OS hostname differs from cluster FQDN
    auto env = std::make_shared<MockUbEnv>();
    env->localHost = "short-local-name";
    env->localNid = 42;
    env->localNidSupported = true;
    env->clusterHosts = {
        MakeHostStat("canonical-local.cluster.local", 42, true, 256ULL * kGiB, 250ULL * kGiB, true),
        MakeHostStat("node-26.cluster.local", 99, true, 256ULL * kGiB, 100ULL * kGiB, true),
    };

    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::RemoteOnly;
    cfg.unitBytes = 16 * kMiB;
    cfg.scavengerEnabled = false;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));

    // RemoteOnly MUST exclude canonical-local (matched via slotId==42) even though it has the most free bytes!
    auto rRemote = provider->AcquireBlock(16 * kMiB, false, false);
    ASSERT_TRUE(rRemote.Ok());
    EXPECT_EQ(rRemote.handle.hostName, "node-26.cluster.local");
    EXPECT_EQ(provider->ReleaseBlock(std::move(rRemote.handle)), 0);
    EXPECT_TRUE(provider->Shutdown());

    // Case 3: Without slotId, FQDN/short-name boundary matching excludes "node-2.cluster.local" but keeps "node-26"
    auto env2 = std::make_shared<MockUbEnv>();
    env2->localHost = "node-2";
    env2->localNidSupported = false;
    env2->clusterHosts = {
        MakeHostStat("node-2.cluster.local", 0, false, 256ULL * kGiB, 250ULL * kGiB, true),
        MakeHostStat("node-26", 1, false, 256ULL * kGiB, 100ULL * kGiB, true),
    };
    auto provider2 = CreateDynamicShmemBlockProviderWithOps(cfg, env2->BuildSdkOps(env2), env2->BuildHostOps(env2));
    auto rRemote2 = provider2->AcquireBlock(16 * kMiB, false, false);
    ASSERT_TRUE(rRemote2.Ok());
    EXPECT_EQ(rRemote2.handle.hostName, "node-26");
    EXPECT_EQ(provider2->ReleaseBlock(std::move(rRemote2.handle)), 0);
    EXPECT_TRUE(provider2->Shutdown());
}

TEST(UbDynamicShmemPoolTest, FormatRemoteLeaseStatsSummaryDynamicShmemTieredStats)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::UbLocal;
    cfg.unitBytes = 16 * kMiB;
    cfg.localElasticMaxBytes = 16 * kMiB; // 1 local block, 2nd overflows to remote
    cfg.remoteIdleMs = 60000;
    cfg.localIdleMs = 60000;
    cfg.scavengerEnabled = false;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
    SetUbDynamicShmemConfigForTest(cfg);
    SetUbBlockProviderForTest(provider);
    ConfigureOrdinaryRemoteAllocator(64 * kMiB);

    auto b1 = AcquireOrdinaryLease(16 * kMiB);
    auto b2 = AcquireOrdinaryLease(16 * kMiB);
    ASSERT_NE(b1, nullptr);
    ASSERT_NE(b2, nullptr);
    b1.reset();
    b2.reset();

    // Reuse both local and remote idle blocks so idleReuse(local,remote) counters are populated
    auto r1 = AcquireOrdinaryLease(16 * kMiB);
    auto r2 = AcquireOrdinaryLease(16 * kMiB);
    ASSERT_NE(r1, nullptr);
    ASSERT_NE(r2, nullptr);

    std::string summary = FormatRemoteLeaseStatsSummary();
    EXPECT_NE(summary.find("backend=dynamic_shmem"), std::string::npos);
    EXPECT_NE(summary.find("localMode=ub_local"), std::string::npos);
    EXPECT_NE(summary.find("cacheMode="), std::string::npos);
    EXPECT_NE(summary.find("acq(osMmap=0,ubLocal=1,remote=1"), std::string::npos);
    EXPECT_NE(summary.find(",skipWm=0,fail=0)"), std::string::npos);
    EXPECT_NE(summary.find("activeMiB(osMmap=0,ubLocal=16,remote=16)"), std::string::npos);
    EXPECT_NE(summary.find("idleReuse(local=1,remote=1)"), std::string::npos);
    EXPECT_NE(summary.find("ubSdkInit=1"), std::string::npos);
    EXPECT_NE(summary.find("localPressured="), std::string::npos);
    EXPECT_NE(summary.find("scavenger("), std::string::npos);

    r1.reset();
    r2.reset();
    ClearIdleRemoteSpill();
    EXPECT_TRUE(FinalizeRemoteMemory());
}

TEST(UbDynamicShmemPoolTest, EnvConfigLoaderAndInvalidValueFallback)
{
    ScopedPoolResetGuard guard;
    ScopedEnvGuard gBackend("OMNI_UB_BLOCK_BACKEND");
    ScopedEnvGuard gLocalMode("OMNI_UB_SHMEM_LOCAL_MODE");
    ScopedEnvGuard gReserve("OMNI_UB_SHMEM_LOCAL_RESERVE_PCT");
    ScopedEnvGuard gRemoteReserve("OMNI_UB_SHMEM_REMOTE_RESERVE_PCT");
    ScopedEnvGuard gElastic("OMNI_UB_SHMEM_LOCAL_ELASTIC_MAX_MB");
    ScopedEnvGuard gUnit("OMNI_UB_SHMEM_UNIT_MB");
    ScopedEnvGuard gCache("OMNI_UB_SHMEM_CACHE_MODE");
    ScopedEnvGuard gOwn("OMNI_UB_SHMEM_CC_OWNERSHIP");
    ScopedEnvGuard gScav("OMNI_UB_SHMEM_SCAVENGER");

    // 1. Valid custom configuration
    gBackend.Set("dynamic_shmem");
    gLocalMode.Set("ub_local");
    gReserve.Set("20");
    gRemoteReserve.Set("25");
    gElastic.Set("4096");
    gUnit.Set("64");
    gCache.Set("nc_cc");
    gOwn.Set("on");
    gScav.Set("0");

    EXPECT_EQ(LoadUbBlockBackendModeFromEnv(), UbBlockBackendMode::DynamicShmem);
    EXPECT_EQ(GetActiveUbBlockBackendMode(), UbBlockBackendMode::DynamicShmem);
    auto cfg1 = LoadUbDynamicShmemConfigFromEnv();
    EXPECT_EQ(cfg1.localMode, UbShmemLocalMode::UbLocal);
    EXPECT_EQ(cfg1.localReservePct, 20U);
    EXPECT_EQ(cfg1.remoteReservePct, 25U);
    EXPECT_EQ(cfg1.localElasticMaxBytes, 4096ULL * kMiB);
    EXPECT_EQ(cfg1.unitBytes, 64ULL * kMiB);
    EXPECT_TRUE(cfg1.unitBytesExplicit);
    EXPECT_EQ(cfg1.cacheMode, UbShmemCacheMode::NcCc);
    EXPECT_TRUE(cfg1.ccOwnership);
    EXPECT_FALSE(cfg1.scavengerEnabled);
    // Legacy OMNI_UB_BLOCK_BACKEND=lease must be explicitly rejected across all entry points.
    gBackend.Set("  LeAsE  ");
    EXPECT_THROW(LoadUbBlockBackendModeFromEnv(false), std::invalid_argument);
    EXPECT_THROW(LoadUbBlockBackendModeFromEnv(true), std::invalid_argument);
    EXPECT_THROW(ConfigureOrdinaryRemoteAllocator(128 * kMiB), std::invalid_argument);
    {
        auto mockEnv = std::make_shared<MockUbEnv>();
        UbDynamicShmemConfig mockCfg;
        mockCfg.unitBytes = 16 * kMiB;
        SetUbBlockProviderForTest(CreateDynamicShmemBlockProviderWithOps(mockCfg, mockEnv->BuildSdkOps(mockEnv),
                                                                         mockEnv->BuildHostOps(mockEnv)));
        ClearUbBlockBackendModeOverrideForTest();
        EXPECT_THROW(ConfigureTaskUbPool(16 * kMiB), std::invalid_argument);
        SetUbBlockProviderForTest(nullptr);
    }
    gBackend.Set("   ");
    EXPECT_EQ(LoadUbBlockBackendModeFromEnv(true), UbBlockBackendMode::DynamicShmem);
    EXPECT_EQ(LoadUbBlockBackendModeFromEnv(false), UbBlockBackendMode::DynamicShmem);

    // 2. Invalid / overflowing / unknown values must fall back cleanly to safe defaults
    gBackend.Set("invalid_backend");
    gLocalMode.Set("unknown_mode");
    gReserve.Set("999999999999999999999999999"); // ERANGE overflow
    gRemoteReserve.Set("not-a-number");
    gElastic.Set("-100");
    gUnit.Set(nullptr);
    gCache.Set("bogus");
    gOwn.Set("invalid_bool");
    gScav.Set("1");

    EXPECT_THROW(LoadUbBlockBackendModeFromEnv(false), std::invalid_argument);
    EXPECT_THROW(LoadUbBlockBackendModeFromEnv(true), std::invalid_argument);
    gBackend.Set(nullptr);
    auto cfg2 = LoadUbDynamicShmemConfigFromEnv();
    EXPECT_EQ(cfg2.localMode, UbShmemLocalMode::UbLocal);
    EXPECT_EQ(cfg2.localReservePct, 15U);
    EXPECT_EQ(cfg2.remoteReservePct, 15U);
    EXPECT_EQ(cfg2.localElasticMaxBytes, 16ULL * kGiB);
    EXPECT_EQ(cfg2.unitBytes, kUbDynShmemDefaultUnitBytes);
    EXPECT_FALSE(cfg2.unitBytesExplicit);
    EXPECT_EQ(cfg2.cacheMode, UbShmemCacheMode::Auto);
    EXPECT_FALSE(cfg2.ccOwnership);
    EXPECT_TRUE(cfg2.scavengerEnabled);

    // Remote reserve pct clamps > 95 and keeps default 15 for negative/invalid values.
    gRemoteReserve.Set("200");
    EXPECT_EQ(LoadUbDynamicShmemConfigFromEnv().remoteReservePct, 95U);
    gRemoteReserve.Set("-5");
    EXPECT_EQ(LoadUbDynamicShmemConfigFromEnv().remoteReservePct, 15U);
    gRemoteReserve.Set("0");
    EXPECT_EQ(LoadUbDynamicShmemConfigFromEnv().remoteReservePct, 0U);

    // Leading single '+' compatibility and strict rejection of malformed '+' / overflow inputs.
    gReserve.Set("+30");
    gRemoteReserve.Set("  +0  ");
    auto cfgPlus = LoadUbDynamicShmemConfigFromEnv();
    EXPECT_EQ(cfgPlus.localReservePct, 30U);
    EXPECT_EQ(cfgPlus.remoteReservePct, 0U);
    for (const char* bad : {"+", "++1", "+-0", "+ 1", "+18446744073709551616", "18446744073709551616"}) {
        gReserve.Set(bad);
        gRemoteReserve.Set(bad);
        auto cfgBad = LoadUbDynamicShmemConfigFromEnv();
        EXPECT_EQ(cfgBad.localReservePct, 15U) << "input=" << bad;
        EXPECT_EQ(cfgBad.remoteReservePct, 15U) << "input=" << bad;
    }
    bool ccSupported = false;
    EXPECT_FALSE(ParseUbFeatureCcHex("+0x8", ccSupported));

    // Empty TLS arena idle env parsing (ParseNonNegativeEnvValue): +30, padded +0, -0 accepted;
    // malformed '+' and signed int64 overflow rejected with fallback to default 5000ms.
    auto checkEmptyArenaIdleEnv = [](const char* idleVal, bool expectReclaimedAfter50ms, bool expectWarn) {
        ResetRemoteLeasePoolForTest();
        ScopedEnvGuard gEmptyArena("OMNI_UB_SHMEM_EMPTY_TLS_ARENA_IDLE_MS", idleVal);
        auto env = std::make_shared<MockUbEnv>();
        UbDynamicShmemConfig cfg;
        cfg.localMode = UbShmemLocalMode::UbLocal;
        cfg.unitBytes = 16 * kMiB;
        cfg.localIdleMs = 0;
        cfg.localHotKeepBlocks = 0;
        cfg.remoteIdleMs = 60000;
        cfg.localMemSampleIntervalMs = 100;
        cfg.scavengerEnabled = false;
        auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
        std::atomic<int64_t> fakeNowNs{1000LL * 1000 * 1000 * 1000LL};
        RemoteLeaseTestHooks hooks;
        hooks.clockNowNsFn = [&]() {
            return fakeNowNs.load(std::memory_order_acquire);
        };
        StderrCapture logs;
        SetRemoteLeaseTestHooksForTest(std::move(hooks));
        SetUbDynamicShmemConfigForTest(cfg);
        SetUbBlockProviderForTest(provider);
        ScopeExit stopPool([&]() { ResetRemoteLeasePoolForTest(); });
        ConfigureOrdinaryRemoteAllocator(32 * kMiB);
        void* p = TryBorrowOrdinaryRemote(4096, true);
        ASSERT_NE(p, nullptr);
        EXPECT_TRUE(FreeOrdinaryRemote(p));
        fakeNowNs.fetch_add(50LL * 1000 * 1000LL, std::memory_order_release);
        ConfigureRemoteLeaseIdleTimeoutMs(60000); // Wake worker immediately.
        if (expectReclaimedAfter50ms) {
            ASSERT_TRUE(WaitUntil([&]() { return GetRemoteLeaseStats().borrowedBytes == 0ULL; }, 1500))
                << "idleVal=" << idleVal;
        } else {
            ASSERT_TRUE(
                WaitUntil([&]() { return logs.Read().find("ignoring invalid env") != std::string::npos; }, 1500))
                << "idleVal=" << idleVal;
            EXPECT_EQ(GetRemoteLeaseStats().borrowedBytes, 16 * kMiB) << "idleVal=" << idleVal;
            // Advancing past the 5000ms default empty TLS arena idle timeout must reclaim the block.
            fakeNowNs.fetch_add(6LL * 1000 * 1000 * 1000LL, std::memory_order_release);
            ConfigureRemoteLeaseIdleTimeoutMs(60000);
            ASSERT_TRUE(WaitUntil([&]() { return GetRemoteLeaseStats().borrowedBytes == 0ULL; }, 1500))
                << "idleVal=" << idleVal;
        }
        if (expectWarn) {
            EXPECT_NE(logs.Read().find("ignoring invalid env"), std::string::npos);
        } else {
            EXPECT_EQ(logs.Read().find("ignoring invalid env"), std::string::npos);
        }
        EXPECT_TRUE(FinalizeRemoteMemory());
    };
    checkEmptyArenaIdleEnv("+30", /*expectReclaimedAfter50ms=*/true, /*expectWarn=*/false);
    checkEmptyArenaIdleEnv("  +0  ", /*expectReclaimedAfter50ms=*/true, /*expectWarn=*/false);
    checkEmptyArenaIdleEnv("-0", /*expectReclaimedAfter50ms=*/true, /*expectWarn=*/false);
    for (const char* bad : {"+", "++1", "+-0", "+ 1", "9223372036854775808", "+9223372036854775808"}) {
        checkEmptyArenaIdleEnv(bad, /*expectReclaimedAfter50ms=*/false, /*expectWarn=*/true);
    }
}

// ============================================================================
// 9. Post-Verify & 4-Way EGM Hardened Regression Tests
// ============================================================================
TEST(UbDynamicShmemPoolTest, OsMmapEnforcesBothHostAndCgroupReservesWithoutSilentUbLocalEscape)
{
    auto env = std::make_shared<MockUbEnv>();
    env->localHost = "node-a";
    env->localNid = 1;
    env->clusterHosts = {
        UbClusterHostStat{"node-a", 1, true, 128 * kGiB, 96 * kGiB, 0, 0, true},
        UbClusterHostStat{"node-b", 2, true, 128 * kGiB, 96 * kGiB, 0, 0, true},
    };

    auto hostOps = env->BuildHostOps(env);
    UbLocalMemSnapshot activeSnap{};
    activeSnap.valid = true;
    // Case A (P0 regression): Host 128 GiB has only 16 GiB free (12.5% < 15% = 19.2 GiB),
    // while container cgroup is 64 GiB with 62 GiB free. Container limit MUST NOT dilute host reserve!
    activeSnap.totalBytes = 64 * kGiB;
    activeSnap.availableBytes = 62 * kGiB;
    activeSnap.hostTotalBytes = 128 * kGiB;
    activeSnap.hostAvailableBytes = 16 * kGiB;

    hostOps.readLocalMemSnapshotFn = [&]() {
        return activeSnap;
    };

    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::UbLocal;
    cfg.unitBytes = 16 * kMiB;
    cfg.localReservePct = 15;
    cfg.localElasticMaxBytes = 64 * kMiB;
    cfg.localMemSampleIntervalMs = 100;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), hostOps);

    // 1. Host reserve breached -> ub_local MUST reject and overflow directly to remote.
    auto b1 = provider->AcquireBlock(16 * kMiB, true, false);
    ASSERT_TRUE(b1.Ok());
    EXPECT_EQ(b1.handle.locality, UbBlockLocality::RemoteUbShmem);
    EXPECT_EQ(b1.handle.hostName, "node-b");
    EXPECT_TRUE(provider->GetStats().localPressured);
    EXPECT_EQ(provider->GetStats().acquireLocalOsMmapOk, 0ULL);
    EXPECT_EQ(provider->GetStats().acquireLocalUbShmemOk, 0ULL);
    EXPECT_EQ(provider->ReleaseBlock(std::move(b1.handle)), 0);

    // 2. Case B: Host is healthy (48/64 GiB) but cgroup is tight (64 MiB / 1 GiB).
    // With os_mmap disabled, ub_local is an explicit host-budget policy and ignores the cgroup cap.
    activeSnap.totalBytes = 1 * kGiB;
    activeSnap.availableBytes = 64 * kMiB;
    activeSnap.hostTotalBytes = 64 * kGiB;
    activeSnap.hostAvailableBytes = 48 * kGiB;
    env->monoNowMs.fetch_add(200);

    auto b2 = provider->AcquireBlock(16 * kMiB, true, false);
    ASSERT_TRUE(b2.Ok());
    EXPECT_EQ(b2.handle.locality, UbBlockLocality::LocalUbShmem);
    EXPECT_EQ(b2.handle.hostName, "node-a");
    EXPECT_EQ(provider->GetStats().acquireLocalUbShmemOk, 1ULL);
    EXPECT_EQ(provider->ReleaseBlock(std::move(b2.handle)), 0);

    // 3. Both host and cgroup healthy -> ub_local succeeds locally.
    activeSnap.totalBytes = 4 * kGiB;
    activeSnap.availableBytes = 3 * kGiB;
    env->monoNowMs.fetch_add(200);

    auto b3 = provider->AcquireBlock(16 * kMiB, true, false);
    ASSERT_TRUE(b3.Ok());
    EXPECT_EQ(b3.handle.locality, UbBlockLocality::LocalUbShmem);
    EXPECT_EQ(provider->GetStats().acquireLocalOsMmapOk, 0ULL);
    EXPECT_EQ(provider->GetStats().acquireLocalUbShmemOk, 2ULL);
    EXPECT_FALSE(provider->GetStats().localPressured);
    EXPECT_EQ(provider->ReleaseBlock(std::move(b3.handle)), 0);
    EXPECT_TRUE(provider->Shutdown());
}

TEST(UbDynamicShmemPoolTest, UbLocalEnforcesHostReserveElasticCapCachesAndInvalidatesOnFailure)
{
    auto env = std::make_shared<MockUbEnv>();
    env->localHost = "node-a";
    env->localNid = 1;
    env->clusterHosts = {
        UbClusterHostStat{"node-a-canonical", 1, true, 64 * kGiB, 48 * kGiB, 0, 0, true},
        UbClusterHostStat{"node-b", 2, true, 64 * kGiB, 48 * kGiB, 0, 0, true},
    };
    auto sdkOps = env->BuildSdkOps(env);
    sdkOps.queryLocalNidFn = [](uint32_t& outNid) -> int {
        outNid = 1;
        return 0;
    };
    std::atomic<uint64_t> lookupCalls{0};
    auto origLookup = sdkOps.lookupClusterStatsFn;
    sdkOps.lookupClusterStatsFn = [origLookup, &lookupCalls](std::vector<UbClusterHostStat>& out) -> int {
        lookupCalls.fetch_add(1, std::memory_order_relaxed);
        return origLookup(out);
    };

    auto hostOps = env->BuildHostOps(env);
    std::atomic<uint64_t> hostAvail{48 * kGiB};
    hostOps.readLocalMemSnapshotFn = [&]() {
        UbLocalMemSnapshot snap{};
        snap.valid = true;
        snap.totalBytes = 1 * kGiB; // Tight cgroup must NOT block explicit ub_local
        snap.availableBytes = 32 * kMiB;
        snap.hostTotalBytes = 64 * kGiB;
        snap.hostAvailableBytes = hostAvail.load();
        return snap;
    };

    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::UbLocal;
    cfg.unitBytes = 16 * kMiB;
    cfg.localReservePct = 15;
    cfg.localElasticMaxBytes = 32 * kMiB;
    cfg.localMemSampleIntervalMs = 100;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, sdkOps, hostOps);

    // 1. Two ub_local acquires reuse cached canonical host name (lookupCalls == 1).
    auto b1 = provider->AcquireBlock(16 * kMiB, true, false);
    auto b2 = provider->AcquireBlock(16 * kMiB, true, false);
    ASSERT_TRUE(b1.Ok());
    ASSERT_TRUE(b2.Ok());
    EXPECT_EQ(b1.handle.locality, UbBlockLocality::LocalUbShmem);
    EXPECT_EQ(b2.handle.locality, UbBlockLocality::LocalUbShmem);
    EXPECT_EQ(b1.handle.hostName, "node-a-canonical");
    EXPECT_EQ(b2.handle.hostName, "node-a-canonical");
    EXPECT_EQ(lookupCalls.load(), 1ULL);

    // 2. Third block exceeds localElasticMaxBytes (32 MiB) -> overflows to remote node-b.
    auto b3 = provider->AcquireBlock(16 * kMiB, true, false);
    ASSERT_TRUE(b3.Ok());
    EXPECT_EQ(b3.handle.locality, UbBlockLocality::RemoteUbShmem);
    EXPECT_EQ(b3.handle.hostName, "node-b");

    EXPECT_EQ(provider->ReleaseBlock(std::move(b1.handle)), 0);
    EXPECT_EQ(provider->ReleaseBlock(std::move(b2.handle)), 0);
    EXPECT_EQ(provider->ReleaseBlock(std::move(b3.handle)), 0);

    // 3. Same-window repeated ub_local acquire/release must symmetrically deduct window budget
    // (regression for ReleaseBlock missing DeductLocalSampleAllocLocked on LocalUbShmem).
    hostAvail.store(10000 *
                    kMiB); // reserve = 9830.4 MiB -> headroom = 169.6 MiB -> fits 15x16 MiB only if release refunds!
    env->monoNowMs.fetch_add(200);
    for (int i = 0; i < 15; ++i) {
        auto loopBlk = provider->AcquireBlock(16 * kMiB, true, false);
        ASSERT_TRUE(loopBlk.Ok());
        EXPECT_EQ(loopBlk.handle.locality, UbBlockLocality::LocalUbShmem);
        EXPECT_EQ(provider->ReleaseBlock(std::move(loopBlk.handle)), 0);
    }

    // 4. Host memory below 15% reserve -> ub_local refuses & overflows remote.
    hostAvail.store(4 * kGiB);
    env->monoNowMs.fetch_add(200);
    auto b4 = provider->AcquireBlock(16 * kMiB, true, false);
    ASSERT_TRUE(b4.Ok());
    EXPECT_EQ(b4.handle.locality, UbBlockLocality::RemoteUbShmem);
    EXPECT_TRUE(provider->GetStats().localPressured);
    EXPECT_EQ(provider->ReleaseBlock(std::move(b4.handle)), 0);

    // 5. Simulate local host failure -> cachedLocalProviderHost_ must invalidate and re-lookup after recovery.
    hostAvail.store(48 * kGiB);
    env->monoNowMs.fetch_add(200);
    {
        std::lock_guard<std::mutex> lk(env->mu);
        env->failAllocHosts.insert("node-a-canonical");
    }
    const uint64_t lookupsBeforeFail = lookupCalls.load();
    auto b5 = provider->AcquireBlock(16 * kMiB, true, false);
    ASSERT_TRUE(b5.Ok());
    EXPECT_EQ(b5.handle.locality, UbBlockLocality::RemoteUbShmem);
    EXPECT_EQ(provider->ReleaseBlock(std::move(b5.handle)), 0);

    // Rename canonical local host after simulated topology restart and allow allocation.
    {
        std::lock_guard<std::mutex> lk(env->mu);
        env->failAllocHosts.erase("node-a-canonical");
        env->clusterHosts[0].hostName = "node-a-reborn";
    }
    auto b6 = provider->AcquireBlock(16 * kMiB, true, false);
    ASSERT_TRUE(b6.Ok());
    EXPECT_EQ(b6.handle.locality, UbBlockLocality::LocalUbShmem);
    EXPECT_EQ(b6.handle.hostName, "node-a-reborn");
    EXPECT_GT(lookupCalls.load(), lookupsBeforeFail);
    EXPECT_EQ(provider->ReleaseBlock(std::move(b6.handle)), 0);

    EXPECT_TRUE(provider->Shutdown());
}

TEST(UbDynamicShmemPoolTest, LocalHotKeepBlocksRetainedBrieflyThenReclaimedWithoutExplicitLeaseTimeout)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    env->localHost = "node-a";
    env->localMem = UbLocalMemSnapshot{64 * kGiB, 48 * kGiB, true, 64 * kGiB, 48 * kGiB};

    auto fakeClockNs = std::make_shared<std::atomic<int64_t>>(1000LL * 1000LL * 1000LL);
    RemoteLeaseTestHooks hooks;
    hooks.clockNowNsFn = [fakeClockNs]() {
        return fakeClockNs->load();
    };
    SetRemoteLeaseTestHooksForTest(hooks);

    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::UbLocal;
    cfg.unitBytes = 16 * kMiB;
    cfg.localIdleMs = 100; // Fallback hot-keep timeout = 4 * 100ms = 400ms
    cfg.remoteIdleMs = 50;
    cfg.localHotKeepBlocks = 4;
    cfg.localMemSampleIntervalMs = 100;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
    SetUbDynamicShmemConfigForTest(cfg);
    SetUbBlockProviderForTest(provider);
    ConfigureOrdinaryRemoteAllocator(128 * kMiB);
    // Intentionally DO NOT call ConfigureRemoteLeaseIdleTimeout(): idleTimeoutExplicitlySet stays false.

    {
        auto b1 = AcquireOrdinaryLease(16 * kMiB);
        auto b2 = AcquireOrdinaryLease(16 * kMiB);
        ASSERT_NE(b1, nullptr);
        ASSERT_NE(b2, nullptr);
    }

    // At t = 250ms (> localIdleMs=100ms, < 4*localIdleMs=400ms), hot-keep blocks MUST still be retained.
    fakeClockNs->fetch_add(250LL * 1000LL * 1000LL, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    EXPECT_EQ(GetRemoteLeaseStats().borrowedBytes, 32ULL * kMiB);
    EXPECT_EQ(provider->GetStats().activeLocalOsMmapBytes, 0ULL);
    EXPECT_EQ(provider->GetStats().activeLocalUbShmemBytes, 32ULL * kMiB);

    // Advance past 4*localIdleMs (400ms) -> hot-keep blocks MUST be reclaimed to zero.
    fakeClockNs->fetch_add(200LL * 1000LL * 1000LL, std::memory_order_release);
    bool reclaimedToZero = false;
    for (int i = 0; i < 40; ++i) {
        if (GetRemoteLeaseStats().borrowedBytes == 0 && provider->GetStats().activeLocalUbShmemBytes == 0) {
            reclaimedToZero = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    EXPECT_TRUE(reclaimedToZero);
    EXPECT_TRUE(FinalizeRemoteMemory());
}

TEST(UbDynamicShmemPoolTest, DualGenerationRefreshPreservesMidSampleAllocAcrossConcurrentRelease)
{
    auto env = std::make_shared<MockUbEnv>();
    env->localHost = "node-a";
    env->localNid = 1;
    env->clusterHosts = {
        UbClusterHostStat{"node-a", 1, true, 1000 * kMiB, 300 * kMiB, 0, 0, true},
        UbClusterHostStat{"node-b", 2, true, 64 * kGiB, 64 * kGiB, 0, 0, true},
    };
    // Reserve = 150 MiB, headroom above reserve = 150 MiB -> room for at most ONE 128 MiB block.
    std::atomic<int> snapshotCalls{0};
    std::atomic<bool> holdSecondSnapshot{true};
    std::atomic<bool> secondSnapshotEntered{false};
    auto hostOps = env->BuildHostOps(env);
    hostOps.readLocalMemSnapshotFn = [&]() {
        const int idx = snapshotCalls.fetch_add(1, std::memory_order_acq_rel);
        UbLocalMemSnapshot snap{1000 * kMiB, 300 * kMiB, true, 1000 * kMiB, 300 * kMiB};
        if (idx == 1) {
            // Second sample (after interval expires): hold mid-flight while A is released and B is allocated.
            secondSnapshotEntered.store(true, std::memory_order_release);
            EXPECT_TRUE(WaitUntil([&]() { return !holdSecondSnapshot.load(); }, 5000));
        }
        return snap;
    };

    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::UbLocal;
    cfg.unitBytes = 128 * kMiB;
    cfg.localReservePct = 15;
    cfg.localElasticMaxBytes = 512 * kMiB;
    cfg.localMemSampleIntervalMs = 100;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), hostOps);

    // T0: Cold sample (idx=0) + acquire block A (128 MiB) in generation G1.
    auto blockA = provider->AcquireBlock(128 * kMiB, true, false);
    ASSERT_TRUE(blockA.Ok());
    EXPECT_EQ(blockA.handle.locality, UbBlockLocality::LocalUbShmem);

    // T1: Advance clock past sample interval and launch slow refresh (idx=1) which rotates gen G1 -> G2.
    env->monoNowMs.fetch_add(200);
    std::thread sampler([&]() { (void)provider->IsLocalMemoryPressured(); });
    ScopeExit joinSampler([&]() {
        holdSecondSnapshot.store(false, std::memory_order_release);
        if (sampler.joinable())
            sampler.join();
    });
    ASSERT_TRUE(WaitUntil([&]() { return secondSnapshotEntered.load(std::memory_order_acquire); }));

    // T2: Mid-sample, release block A (deducts prevGen) and acquire block B (adds 128 MiB to currentGen).
    EXPECT_EQ(provider->ReleaseBlock(std::move(blockA.handle)), 0);
    auto blockB = provider->AcquireBlock(128 * kMiB, true, false);
    ASSERT_TRUE(blockB.Ok());
    EXPECT_EQ(blockB.handle.locality, UbBlockLocality::LocalUbShmem);

    // T3: Complete slow snapshot -> prevGen discarded, block B's 128 MiB in currentGen MUST stay intact!
    holdSecondSnapshot.store(false, std::memory_order_release);
    sampler.join();

    // T4: Next 128 MiB acquire in same window sees 300 - 128 = 172 MiB (< 150 + 128) -> MUST overflow remote.
    auto blockC = provider->AcquireBlock(128 * kMiB, true, false);
    ASSERT_TRUE(blockC.Ok());
    EXPECT_EQ(blockC.handle.locality, UbBlockLocality::RemoteUbShmem);

    EXPECT_EQ(provider->ReleaseBlock(std::move(blockB.handle)), 0);
    EXPECT_EQ(provider->ReleaseBlock(std::move(blockC.handle)), 0);
    EXPECT_TRUE(provider->Shutdown());
}

TEST(UbDynamicShmemPoolTest, RemoteSelectionSkipsNearEmptySecondHostInTop2)
{
    auto env = std::make_shared<MockUbEnv>();
    env->localHost = "node-a";
    env->localNid = 1;
    env->clusterHosts = {
        UbClusterHostStat{"node-a", 1, true, 64 * kGiB, 64 * kGiB, 0, 0, true},
        UbClusterHostStat{"node-rich", 2, true, 512 * kGiB, 500 * kGiB, 0, 0, true},
        UbClusterHostStat{"node-edge", 3, true, 512 * kGiB, 128 * kMiB, 0, 0, true},
    };
    auto hostOps = env->BuildHostOps(env);
    hostOps.randomU64Fn = []() -> uint64_t {
        return 1ULL;
    };

    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::RemoteOnly;
    cfg.unitBytes = 128 * kMiB;
    cfg.remoteReservePct = 0; // Isolate Top-2 ranking semantics from watermark filtering.

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), hostOps);

    // 1. node-edge (128 MiB) << 50% of node-rich (500 GiB) -> MUST pick node-rich directly.
    auto b1 = provider->AcquireBlock(128 * kMiB, false, false);
    ASSERT_TRUE(b1.Ok());
    EXPECT_EQ(b1.handle.hostName, "node-rich");
    EXPECT_EQ(provider->ReleaseBlock(std::move(b1.handle)), 0);

    auto checkChoice = [&](uint64_t first, uint64_t second, const char* expected) {
        {
            std::lock_guard<std::mutex> lock(env->mu);
            env->clusterHosts[1].freeBytes = first;
            env->clusterHosts[2].freeBytes = second;
        }
        auto choice = provider->AcquireBlock(128 * kMiB, false, false);
        ASSERT_TRUE(choice.Ok());
        EXPECT_EQ(choice.handle.hostName, expected);
        EXPECT_EQ(provider->ReleaseBlock(std::move(choice.handle)), 0);
    };
    checkChoice(512 * kMiB + 1, 256 * kMiB, "node-rich");
    checkChoice(384 * kMiB, 256 * kMiB - 1, "node-rich");
    checkChoice(512 * kMiB, 256 * kMiB, "node-edge");

    // 2. Balanced #2 (400 GiB >= 50% of 500 GiB and >= 256 MiB) -> Top-2 random swap works.
    {
        std::lock_guard<std::mutex> lk(env->mu);
        env->clusterHosts[1].freeBytes = 500 * kGiB;
        env->clusterHosts[2].freeBytes = 400 * kGiB;
    }
    auto b2 = provider->AcquireBlock(128 * kMiB, false, false);
    ASSERT_TRUE(b2.Ok());
    EXPECT_EQ(b2.handle.hostName, "node-edge");
    EXPECT_EQ(provider->ReleaseBlock(std::move(b2.handle)), 0);
    EXPECT_TRUE(provider->Shutdown());
}

TEST(UbDynamicShmemPoolTest, SummaryReportsAcquireFailuresAndZeroLeakOnFailurePath)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    env->localHost = "node-a";
    env->localNid = 1;
    env->clusterHosts = {
        UbClusterHostStat{"node-a", 1, true, 64 * kGiB, 64 * kGiB, 0, 0, true},
        UbClusterHostStat{"node-b", 2, true, 64 * kGiB, 64 * kGiB, 0, 0, true},
    };
    auto sdkOps = env->BuildSdkOps(env);
    // Inject post-allocate mapFn failure to exercise full rollback and zero-leak invariants.
    sdkOps.mapFn = [](const std::string&, size_t, int, int, void**) -> int {
        return ENOMEM;
    };

    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::RemoteOnly;
    cfg.unitBytes = 16 * kMiB;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, sdkOps, env->BuildHostOps(env));
    SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
    SetUbDynamicShmemConfigForTest(cfg);
    SetUbBlockProviderForTest(provider);
    ConfigureOrdinaryRemoteAllocator(64 * kMiB);

    StderrCapture logs;
    auto failed = AcquireOrdinaryLease(16 * kMiB);
    EXPECT_EQ(failed, nullptr);

    const auto leaseStats = GetRemoteLeaseStats();
    const auto provStats = provider->GetStats();
    EXPECT_EQ(leaseStats.borrowedBytes, 0ULL);
    EXPECT_EQ(leaseStats.ordinaryLiveBytes, 0ULL);
    EXPECT_EQ(leaseStats.quarantineLeaseCount, 0ULL);
    EXPECT_GE(leaseStats.leaseFailCount, 1ULL);
    EXPECT_EQ(provStats.activeLocalOsMmapBytes, 0ULL);
    EXPECT_EQ(provStats.activeLocalUbShmemBytes, 0ULL);
    EXPECT_EQ(provStats.activeRemoteUbShmemBytes, 0ULL);
    EXPECT_EQ(provStats.acquireFailures, 1ULL);
    {
        std::lock_guard<std::mutex> lk(env->mu);
        EXPECT_TRUE(env->objects.empty());
    }

    const std::string summary = FormatRemoteLeaseStatsSummary();
    EXPECT_NE(summary.find("backend=dynamic_shmem"), std::string::npos);
    EXPECT_NE(summary.find(",fail=1)"), std::string::npos);
    EXPECT_TRUE(FinalizeRemoteMemory());
    EXPECT_NE(logs.Read().find("finalize clean=true leaseMallocCount=0"), std::string::npos);
    EXPECT_NE(logs.Read().find("leaseFailCount=1"), std::string::npos);
    EXPECT_EQ(logs.Read().find("idle-summary"), std::string::npos);
}

TEST(UbDynamicShmemPoolTest, CoordinatedLazyInitDoesNotWaitForItsOwnFinalize)
{
    ScopedPoolResetGuard guard;
    const pid_t child = fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        auto env = std::make_shared<MockUbEnv>();
        auto sdk = env->BuildSdkOps(env);
        sdk.useProcessSdkCoordinator = true;
        std::atomic<bool> sampling{false}, closing{false};
        auto host = env->BuildHostOps(env);
        host.readLocalMemSnapshotFn = [&]() {
            sampling.store(true);
            if (!WaitUntil([&] { return closing.load(); }))
                _exit(20);
            return UbLocalMemSnapshot{100 * kGiB, 1 * kGiB, true};
        };
        RemoteLeaseTestHooks hooks;
        hooks.onBeforeFinalizeIdleCheckFn = [&]() {
            closing.store(true);
        };
        SetRemoteLeaseTestHooksForTest(hooks);
        UbDynamicShmemConfig cfg;
        cfg.unitBytes = 16 * kMiB;
        auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, sdk, host);
        SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
        SetUbDynamicShmemConfigForTest(cfg);
        SetUbBlockProviderForTest(provider);
        ConfigureOrdinaryRemoteAllocator(32 * kMiB);
        std::shared_ptr<RemoteSpillBlock> block;
        std::thread acquire([&] { block = AcquireOrdinaryLease(16 * kMiB); });
        if (!WaitUntil([&] { return sampling.load() && GetRemoteLeaseStats().reservedOrdinaryBytes != 0; }))
            _exit(21);
        const bool clean = FinalizeRemoteMemory();
        acquire.join();
        const auto stats = GetRemoteLeaseStats();
        if (!clean || block || stats.reservedOrdinaryBytes || stats.inFlightSdkOps || stats.borrowedBytes ||
            env->initCalls.load() != 0)
            _exit(22);
        block = AcquireOrdinaryLease(16 * kMiB);
        if (!block || env->initCalls.load() != 1)
            _exit(23);
        block.reset();
        if (!FinalizeRemoteMemory() || env->finalizeCalls.load() != 1)
            _exit(24);
        _exit(0);
    }
    int status = 0;
    ASSERT_TRUE(WaitPidWithTimeout(child, 10000, status));
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
}

TEST(UbDynamicShmemPoolTest, CoordinatedProvidersShareSessionWithExternalOps)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    auto sdk = env->BuildSdkOps(env);
    sdk.useProcessSdkCoordinator = true;
    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::RemoteOnly;
    cfg.unitBytes = 16 * kMiB;
    auto a = CreateDynamicShmemBlockProviderWithOps(cfg, sdk, env->BuildHostOps(env));
    auto b = CreateDynamicShmemBlockProviderWithOps(cfg, sdk, env->BuildHostOps(env));
    auto first = a->AcquireBlock(16 * kMiB, false, false);
    auto second = b->AcquireBlock(16 * kMiB, false, false);
    ASSERT_TRUE(first.Ok() && second.Ok());
    EXPECT_EQ(env->initCalls.load(), 1ULL);
    EXPECT_EQ(a->ReleaseBlock(std::move(first.handle)), 0);
    EXPECT_TRUE(a->Shutdown());
    EXPECT_TRUE(IsProcessUbSdkInitialized());
    EXPECT_EQ(env->finalizeCalls.load(), 0ULL);
    EXPECT_FALSE(FinalizeRemoteMemory());
    EXPECT_EQ(b->ReleaseBlock(std::move(second.handle)), 0);
    {
        ScopedRemoteSdkSessionOp external;
        EXPECT_FALSE(b->Shutdown());
        EXPECT_EQ(env->finalizeCalls.load(), 0ULL);
    }
    EXPECT_TRUE(b->Shutdown());
    EXPECT_EQ(env->finalizeCalls.load(), 1ULL);
    EXPECT_FALSE(IsProcessUbSdkInitialized());
}

TEST(UbDynamicShmemPoolTest, InFlightReservationSurvivesSampleBeforeCommit)
{
    for (const auto mode : {UbShmemLocalMode::OsMmap, UbShmemLocalMode::UbLocal}) {
        auto env = std::make_shared<MockUbEnv>();
        env->localMem = {1000 * kMiB, 300 * kMiB, true};
        auto sdk = env->BuildSdkOps(env);
        auto host = env->BuildHostOps(env);
        std::atomic<bool> entered{false}, resume{false};
        auto pause = [&] {
            entered.store(true);
            EXPECT_TRUE(WaitUntil([&] { return resume.load(); }, 5000));
        };
        auto alloc = sdk.allocateWithProviderFn;
        sdk.allocateWithProviderFn = [&](const std::string& node, const std::string& name, size_t n,
                                         uint32_t permissions, uint64_t flags) {
            if (node == "node-a")
                pause();
            return alloc(node, name, n, permissions, flags);
        };
        UbDynamicShmemConfig cfg;
        cfg.localMode = mode;
        cfg.localElasticMaxBytes = 512 * kMiB;
        auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, sdk, host);
        UbBlockAcquireResult a;
        std::thread owner([&] { a = provider->AcquireBlock(128 * kMiB, true, false); });
        ScopeExit cleanup([&] {
            resume.store(true);
            if (owner.joinable())
                owner.join();
        });
        ASSERT_TRUE(WaitUntil([&] { return entered.load(); }));
        env->monoNowMs.fetch_add(1500);
        (void)provider->IsLocalMemoryPressured();
        auto b = provider->AcquireBlock(128 * kMiB, true, false);
        resume.store(true);
        owner.join();
        ASSERT_TRUE(a.Ok() && b.Ok());
        EXPECT_TRUE(a.handle.IsLocal());
        EXPECT_TRUE(b.handle.IsRemote());
        auto c = provider->AcquireBlock(128 * kMiB, true, false);
        ASSERT_TRUE(c.Ok());
        EXPECT_TRUE(c.handle.IsRemote());
        EXPECT_EQ(provider->ReleaseBlock(std::move(a.handle)), 0);
        EXPECT_EQ(provider->ReleaseBlock(std::move(b.handle)), 0);
        EXPECT_EQ(provider->ReleaseBlock(std::move(c.handle)), 0);
        auto again = provider->AcquireBlock(128 * kMiB, true, false);
        ASSERT_TRUE(again.Ok());
        EXPECT_TRUE(again.handle.IsLocal());
        EXPECT_EQ(provider->ReleaseBlock(std::move(again.handle)), 0);
        EXPECT_TRUE(provider->Shutdown());
    }
}

TEST(UbDynamicShmemPoolTest, DeleteExceptionCannotUnmapReusedAddress)
{
    auto env = std::make_shared<MockUbEnv>();
    auto sdk = env->BuildSdkOps(env);
    uint64_t address = 0;
    int unmaps = 0;
    bool fail = true;
    sdk.mapFn = [&](const std::string&, size_t, int, int, void** out) {
        *out = &address; // Deterministically give every new mapping the same address.
        return 0;
    };
    sdk.unmapFn = [&](void*, size_t) {
        ++unmaps;
        return 0;
    };
    auto remove = sdk.deallocateFn;
    sdk.deallocateFn = [&](const std::string& name) {
        if (fail)
            throw std::bad_alloc();
        return remove(name);
    };
    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::RemoteOnly;
    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, sdk, env->BuildHostOps(env));
    auto a = provider->AcquireBlock(128 * kMiB, false, false);
    ASSERT_TRUE(a.Ok());
    auto stale = a.handle;
    EXPECT_EQ(provider->ReleaseBlock(std::move(a.handle)), 0);
    EXPECT_EQ(provider->PendingReleaseBytes(), 128 * kMiB);
    auto b = provider->AcquireBlock(128 * kMiB, false, false);
    ASSERT_TRUE(b.Ok());
    ASSERT_EQ(b.handle.ptr, stale.ptr);
    *static_cast<uint64_t*>(b.handle.ptr) = 42;
    fail = false;
    provider->RunBackgroundMaintenance();
    EXPECT_NE(provider->ReleaseBlock(std::move(stale)), 0);
    EXPECT_EQ(unmaps, 1);
    EXPECT_EQ(*static_cast<uint64_t*>(b.handle.ptr), 42ULL);
    EXPECT_EQ(provider->ReleaseBlock(std::move(b.handle)), 0);
    EXPECT_EQ(unmaps, 2);
    EXPECT_TRUE(provider->Shutdown());
    EXPECT_TRUE(env->objects.empty());
}

TEST(UbDynamicShmemPoolTest, MapFailureRetainsDebtAndSessionUntilDeletionSucceeds)
{
    auto env = std::make_shared<MockUbEnv>();
    env->failDeallocTransient = true;
    auto sdk = env->BuildSdkOps(env);
    sdk.mapFn = [](const std::string&, size_t, int, int, void**) {
        return ENOMEM;
    };
    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::RemoteOnly;
    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, sdk, env->BuildHostOps(env));
    EXPECT_FALSE(provider->AcquireBlock(128 * kMiB, false, false).Ok());
    EXPECT_EQ(env->objects.size(), 1ULL);
    EXPECT_EQ(provider->PendingDeallocCount(), 1ULL);
    EXPECT_EQ(provider->PendingReleaseBytes(), 128 * kMiB);
    EXPECT_FALSE(provider->Shutdown());
    EXPECT_EQ(env->finalizeCalls.load(), 0ULL);
    env->failDeallocTransient = false;
    EXPECT_TRUE(provider->Shutdown());
    EXPECT_TRUE(env->objects.empty());
    EXPECT_EQ(provider->PendingReleaseBytes(), 0ULL);
    const auto calls = env->deallocCalls.load();
    provider->RunBackgroundMaintenance();
    EXPECT_EQ(env->deallocCalls.load(), calls);
}

TEST(UbDynamicShmemPoolTest, PendingDeletionKeepsPhysicalQuotaCharged)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    env->failDeallocTransient = true;
    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::RemoteOnly;
    cfg.unitBytes = 16 * kMiB;
    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
    SetUbDynamicShmemConfigForTest(cfg);
    SetUbBlockProviderForTest(provider);
    ConfigureOrdinaryRemoteAllocator(16 * kMiB);
    auto block = AcquireOrdinaryLease(16 * kMiB);
    ASSERT_NE(block, nullptr);
    block.reset();
    ClearIdleRemoteSpill();
    EXPECT_EQ(provider->PendingReleaseBytes(), 16 * kMiB);
    EXPECT_EQ(GetEffectiveOrdinaryLeaseCapacity(16 * kMiB), 0ULL);
    EXPECT_EQ(AcquireOrdinaryLease(16 * kMiB), nullptr);
    EXPECT_FALSE(FinalizeRemoteMemory());
    EXPECT_NE(FormatRemoteLeaseStatsSummary().find("pendingReleases=1"), std::string::npos);
    {
        std::lock_guard<std::mutex> lock(env->mu);
        env->failDeallocTransient = false;
    }
    EXPECT_TRUE(FinalizeRemoteMemory());
    EXPECT_EQ(GetEffectiveOrdinaryLeaseCapacity(16 * kMiB), 16 * kMiB);
    EXPECT_EQ(provider->PendingReleaseBytes(), 0ULL);
    EXPECT_EQ(env->finalizeCalls.load(), 1ULL);
}

TEST(UbDynamicShmemPoolTest, LifecycleExceptionsAllowRetry)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    auto sdk = env->BuildSdkOps(env);
    sdk.useProcessSdkCoordinator = true;
    auto init = sdk.initializeFn;
    auto finish = sdk.finalizeFn;
    sdk.initializeFn = [init, first = true]() mutable {
        if (std::exchange(first, false))
            throw std::bad_alloc();
        return init();
    };
    auto failFinalize = std::make_shared<std::atomic<bool>>(true);
    sdk.finalizeFn = [finish, failFinalize] {
        if (failFinalize->exchange(false))
            throw std::bad_alloc();
        return finish();
    };
    auto provider = CreateDynamicShmemBlockProviderWithOps({}, sdk, env->BuildHostOps(env));
    bool caught = false;
    try {
        (void)provider->AcquireBlock(128 * kMiB, false, false);
    } catch (const std::bad_alloc&) {
        caught = true;
    }
    EXPECT_TRUE(caught);
    auto block = provider->AcquireBlock(128 * kMiB, false, false);
    ASSERT_TRUE(block.Ok());
    EXPECT_EQ(provider->ReleaseBlock(std::move(block.handle)), 0);
    EXPECT_FALSE(provider->Shutdown());
    EXPECT_TRUE(provider->Shutdown());
    EXPECT_EQ(env->finalizeCalls.load(), 1ULL);
}

TEST(UbDynamicShmemPoolTest, CachedLocalAliasIsExcludedWhenNidQueryFails)
{
    auto env = std::make_shared<MockUbEnv>();
    env->clusterHosts[0].hostName = "node-physical";
    env->clusterHosts[0].freeBytes = 250 * kGiB;
    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::UbLocal;
    cfg.localElasticMaxBytes = cfg.unitBytes;
    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    auto a = provider->AcquireBlock(cfg.unitBytes, true, false);
    ASSERT_TRUE(a.Ok());
    EXPECT_EQ(a.handle.hostName, "node-physical");
    env->localNidSupported = false;
    auto b = provider->AcquireBlock(cfg.unitBytes, true, false);
    ASSERT_TRUE(b.Ok());
    EXPECT_NE(b.handle.hostName, "node-physical");
    EXPECT_EQ(provider->ReleaseBlock(std::move(a.handle)), 0);
    EXPECT_EQ(provider->ReleaseBlock(std::move(b.handle)), 0);
    EXPECT_TRUE(provider->Shutdown());
}

TEST(UbDynamicShmemPoolTest, ExplicitProviderUnitAndHugePageEnvApplyAtPoolEntry)
{
    ScopedEnvGuard backend("OMNI_UB_BLOCK_BACKEND", "dynamic_shmem");
    ScopedEnvGuard unit("OMNI_UB_SHMEM_UNIT_MB", "128");
    ScopedEnvGuard huge("OMNI_UB_SHMEM_HUGEPAGE", "0");
    ScopedPoolResetGuard guard;
    ConfigureOrdinaryRemoteAllocator(192 * kMiB);
    EXPECT_EQ(GetEffectiveOrdinaryLeaseCapacity(192 * kMiB), 128 * kMiB);
    EXPECT_FALSE(GetRemoteLeaseStats().hugePageRequested);
#ifndef ENABLE_REMOTE_MEMORY
    auto block = AcquireOrdinaryLease(1);
    const auto provider = GetActiveUbBlockProviderForTest();
    ASSERT_NE(provider, nullptr);
    EXPECT_FALSE(provider->GetStats().hugePageActive);
    EXPECT_FALSE(GetRemoteLeaseStats().hugePageRequested);
    if (block) {
        EXPECT_EQ(block->Capacity(), 128 * kMiB);
        EXPECT_EQ(AcquireOrdinaryLease(1), nullptr);
    }
    block.reset();
#endif
    EXPECT_TRUE(FinalizeRemoteMemory());
}

TEST(UbDynamicShmemPoolTest, BackgroundArenaEvictionWaitsForLastLiveAllocation)
{
    ScopedEnvGuard timeout("OMNI_UB_SHMEM_EMPTY_TLS_ARENA_IDLE_MS", "50");
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    UbDynamicShmemConfig cfg;
    cfg.unitBytes = 16 * kMiB;
    cfg.localMemSampleIntervalMs = 100;
    cfg.localIdleMs = 0;
    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
    SetUbDynamicShmemConfigForTest(cfg);
    SetUbBlockProviderForTest(provider);
    ConfigureOrdinaryRemoteAllocator(32 * kMiB);
    void* ptr = TryBorrowOrdinaryRemote(4096, true);
    ASSERT_NE(ptr, nullptr);
    void* other = TryBorrowOrdinaryRemote(4096, true);
    ASSERT_NE(other, nullptr);
    EXPECT_TRUE(FreeOrdinaryRemote(ptr));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_EQ(provider->GetStats().activeLocalOsMmapBytes, 0ULL);
    EXPECT_EQ(provider->GetStats().activeLocalUbShmemBytes, 16 * kMiB);
    EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 4096U);
    EXPECT_TRUE(FreeOrdinaryRemote(other));
    ASSERT_TRUE(WaitUntil([&] { return GetRemoteLeaseStats().borrowedBytes == 0; }));
    EXPECT_EQ(provider->GetStats().releaseLocalUbShmemOk, 1ULL);
    EXPECT_EQ(provider->GetStats().activeLocalUbShmemBytes, 0ULL);
    EXPECT_TRUE(FinalizeRemoteMemory());
}

TEST(UbDynamicShmemPoolTest, WorkerSummaryAtZeroClockAndSixtySecondBoundary)
{
    ScopedPoolResetGuard guard;
    StderrCapture logs;
    auto env = std::make_shared<MockUbEnv>();
    auto clock = std::make_shared<std::atomic<int64_t>>(0);
    RemoteLeaseTestHooks hooks;
    hooks.clockNowNsFn = [clock] {
        return clock->load();
    };
    SetRemoteLeaseTestHooksForTest(hooks);
    UbDynamicShmemConfig cfg;
    cfg.unitBytes = 16 * kMiB;
    cfg.localIdleMs = 0;
    cfg.localMemSampleIntervalMs = 100;
    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
    SetUbDynamicShmemConfigForTest(cfg);
    SetUbBlockProviderForTest(provider);
    ConfigureOrdinaryRemoteAllocator(32 * kMiB);
    auto count = [&] {
        auto text = logs.Read();
        size_t found = 0;
        for (size_t pos = 0; (pos = text.find("idle-summary", pos)) != std::string::npos; ++pos)
            ++found;
        return found;
    };
    auto first = AcquireOrdinaryLease(1);
    ASSERT_NE(first, nullptr);
    first.reset();
    ASSERT_TRUE(WaitUntil([&] { return count() == 1; }));
    clock->store(59999999999LL);
    auto second = AcquireOrdinaryLease(1);
    ASSERT_NE(second, nullptr);
    second.reset();
    ASSERT_TRUE(WaitUntil([&] { return GetRemoteLeaseStats().borrowedBytes == 0; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    EXPECT_EQ(count(), 1ULL);
    clock->store(60000000000LL);
    ASSERT_TRUE(WaitUntil([&] { return count() == 2; }));
    EXPECT_NE(logs.Read().find("idle-summary leaseMallocCount=2"), std::string::npos);
    EXPECT_TRUE(FinalizeRemoteMemory());
}

TEST(UbDynamicShmemPoolTest, NormalExitDrainsBeforeSdkDestruction)
{
    constexpr const char* markerEnv = "OMNI_TEST_UB_EXIT_MARKER";
    if (const char* path = std::getenv(markerEnv)) {
        static std::chrono::steady_clock::time_point exitStart;
        auto env = std::make_shared<MockUbEnv>();
        auto sdk = env->BuildSdkOps(env);
        sdk.useProcessSdkCoordinator = true;
        const auto init = sdk.initializeFn;
        sdk.initializeFn = [init] {
            static struct SdkExitMarker {
                ~SdkExitMarker() noexcept
                {
                    if (const char* markerPath = std::getenv("OMNI_TEST_UB_EXIT_MARKER")) {
                        std::ofstream(markerPath, std::ios::app) << "sdk-exit\n";
                    }
                }
            } sdkExitMarker;
            (void)sdkExitMarker;
            return init();
        };
        const auto remove = sdk.deallocateFn;
        sdk.deallocateFn = [remove, path](const std::string& name) {
            // An idle worker must drain without consuming the entire fallback deadline.
            // Cleanup order alone also passes when atexit silently skips the join.
            if (std::chrono::steady_clock::now() - exitStart >= kUbExitDrainTimeout)
                _exit(22);
            const int rc = remove(name);
            if (rc == 0)
                std::ofstream(path, std::ios::app) << "delete\n";
            return rc;
        };
        auto provider = CreateDynamicShmemBlockProviderWithOps({}, sdk, env->BuildHostOps(env));
        const auto block = provider->AcquireBlock(128 * kMiB, false, false);
        if (!block.Ok())
            _exit(21);
        // Leave the automatic provider reference alive for the actual atexit handlers.
        exitStart = std::chrono::steady_clock::now();
        std::exit(0);
    }
    ScopedPoolResetGuard guard;
    char path[] = "/tmp/omni_exit_order_XXXXXX";
    int fd = mkstemp(path);
    ASSERT_GE(fd, 0);
    close(fd);
    ScopeExit cleanup([&] { unlink(path); });
    ScopedEnvGuard marker(markerEnv, path);
#if defined(__APPLE__)
    char exe[4096];
    uint32_t size = sizeof(exe);
    ASSERT_EQ(_NSGetExecutablePath(exe, &size), 0);
#else
    const char* exe = "/proc/self/exe";
#endif
    const pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        execl(exe, exe, "--gtest_filter=UbDynamicShmemPoolTest.NormalExitDrainsBeforeSdkDestruction",
              static_cast<char*>(nullptr));
        _exit(127);
    }
    int status;
    ASSERT_TRUE(WaitPidWithTimeout(pid, 10000, status));
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
    std::ifstream f(path);
    std::string order((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    EXPECT_EQ(order, "delete\nsdk-exit\n");
}

TEST(UbDynamicShmemPoolTest, BhjRegistryAndDynamicProviderShareOneRealSessionGate)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    auto sdk = env->BuildSdkOps(env);
    sdk.useProcessSdkCoordinator = true;
    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::RemoteOnly;
    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, sdk, env->BuildHostOps(env));
    SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
    SetUbDynamicShmemConfigForTest(cfg);
    SetUbBlockProviderForTest(provider);
    ConfigureOrdinaryRemoteAllocator(192 * kMiB);
    EXPECT_EQ(GetEffectiveOrdinaryLeaseCapacity(192 * kMiB), 128 * kMiB);
    auto block = AcquireOrdinaryLease(1);
    ASSERT_NE(block, nullptr);
    EXPECT_EQ(block->Capacity(), 128 * kMiB);
    const std::string name = "dyn-session-bhj-consumer";
    auto mapping = std::make_shared<SharedMemoryMapping>();
    mapping->bytes = 128 * kMiB;
    RegisterSharedMemoryForTest(name, std::move(mapping), false);
    ScopeExit cleanup([&] { (void)UnmapSharedMemory(name); });
    EXPECT_EQ(GetSharedMemorySize(name), 128 * kMiB);
    block.reset();
    ClearIdleRemoteSpill();
    EXPECT_FALSE(FinalizeRemoteMemory());
    EXPECT_FALSE(provider->Shutdown());
    EXPECT_EQ(env->initCalls.load(), 1ULL);
    EXPECT_EQ(env->finalizeCalls.load(), 0ULL);
    EXPECT_TRUE(UnmapSharedMemory(name));
    EXPECT_TRUE(FinalizeRemoteMemory());
    EXPECT_EQ(env->finalizeCalls.load(), 1ULL);
}

TEST(UbDynamicShmemPoolTest, FailedMapOutputDoesNotBecomeAnUnmapTarget)
{
    for (bool throws : {false, true}) {
        auto env = std::make_shared<MockUbEnv>();
        auto sdk = env->BuildSdkOps(env);
        uint64_t unrelated = 123;
        int unmaps = 0;
        sdk.mapFn = [&](const std::string&, size_t, int, int, void** out) {
            *out = &unrelated;
            if (throws)
                throw std::bad_alloc();
            return EIO;
        };
        sdk.unmapFn = [&](void*, size_t) {
            ++unmaps;
            return EINVAL;
        };
        UbDynamicShmemConfig cfg;
        cfg.localMode = UbShmemLocalMode::RemoteOnly;
        auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, sdk, env->BuildHostOps(env));
        bool caught = false;
        try {
            EXPECT_FALSE(provider->AcquireBlock(cfg.unitBytes, false, false).Ok());
        } catch (const std::bad_alloc&) {
            caught = true;
        }
        EXPECT_EQ(caught, throws);
        EXPECT_EQ(unmaps, 0);
        EXPECT_GT(env->deallocCalls.load(), 0ULL);
        EXPECT_TRUE(env->objects.empty());
        EXPECT_EQ(provider->PendingReleaseBytes(), 0ULL);
        EXPECT_TRUE(provider->Shutdown());
    }
}

TEST(UbDynamicShmemPoolTest, OwnershipAndUnmapFailuresRetryTogether)
{
    auto env = std::make_shared<MockUbEnv>();
    auto sdk = env->BuildSdkOps(env);
    auto unmap = sdk.unmapFn;
    int resets = 0;
    int unmaps = 0;
    sdk.setOwnershipFn = [&](const std::string&, void*, size_t, int prot) {
        return prot == PROT_NONE && ++resets == 1 ? EIO : 0;
    };
    sdk.unmapFn = [&](void* ptr, size_t size) {
        return ++unmaps == 1 ? EBUSY : unmap(ptr, size);
    };
    UbDynamicShmemConfig cfg;
    cfg.cacheMode = UbShmemCacheMode::Cc;
    cfg.ccOwnership = true;
    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, sdk, env->BuildHostOps(env));
    auto block = provider->AcquireBlock(cfg.unitBytes, false, false);
    ASSERT_TRUE(block.Ok());
    EXPECT_EQ(provider->ReleaseBlock(std::move(block.handle)), EBUSY);
    EXPECT_EQ(provider->ReleaseBlock(std::move(block.handle)), 0);
    EXPECT_EQ(resets, 2);
    EXPECT_EQ(unmaps, 2);
    EXPECT_TRUE(provider->Shutdown());
}

TEST(UbDynamicShmemPoolTest, DeferredDeleteChargesOrdinaryAndTotalBudget)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    env->failDeallocTransient = true;
    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::RemoteOnly;
    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
    SetUbDynamicShmemConfigForTest(cfg);
    SetUbBlockProviderForTest(provider);
    ConfigureOrdinaryRemoteAllocator(256 * kMiB);
    {
        auto block = AcquireOrdinaryLease(256 * kMiB);
        ASSERT_NE(block, nullptr);
    }
    const auto stats = provider->GetStats();
    EXPECT_EQ(stats.pendingReleaseBytes, 256 * kMiB);
    EXPECT_EQ(stats.pendingOrdinaryBytes, 256 * kMiB);
    EXPECT_EQ(GetEffectiveOrdinaryLeaseCapacity(256 * kMiB), 0ULL);
    EXPECT_EQ(AcquireOrdinaryLease(1), nullptr);
    EXPECT_THROW(ConfigureOrdinaryRemoteAllocator(128 * kMiB), std::invalid_argument);
    ConfigureOrdinaryRemoteAllocator(512 * kMiB);
    {
        auto second = AcquireOrdinaryLease(256 * kMiB);
        ASSERT_NE(second, nullptr);
    }
    EXPECT_EQ(provider->PendingReleaseBytes(), 512 * kMiB);
    EXPECT_EQ(provider->PendingCategoryBytes(UbBlockCategory::Ordinary), 512 * kMiB);
    EXPECT_EQ(GetEffectiveOrdinaryLeaseCapacity(512 * kMiB), 0ULL);
    EXPECT_THROW(ConfigureOrdinaryRemoteAllocator(256 * kMiB), std::invalid_argument);
    {
        std::lock_guard<std::mutex> lock(env->mu);
        env->failDeallocTransient = false;
    }
    EXPECT_TRUE(FinalizeRemoteMemory());
    EXPECT_EQ(provider->PendingReleaseBytes(), 0ULL);
    EXPECT_EQ(provider->PendingCategoryBytes(UbBlockCategory::Ordinary), 0ULL);
    EXPECT_EQ(GetEffectiveOrdinaryLeaseCapacity(512 * kMiB), 512 * kMiB);
    ConfigureOrdinaryRemoteAllocator(256 * kMiB);
    EXPECT_EQ(GetEffectiveOrdinaryLeaseCapacity(256 * kMiB), 256 * kMiB);
}

TEST(UbDynamicShmemPoolTest, ExitDeadlinePreservesReleasingNodeAndCleansOtherBlocks)
{
    auto env = std::make_shared<MockUbEnv>();
    auto sdk = env->BuildSdkOps(env);
    auto unmap = sdk.unmapFn;
    std::atomic<bool> entered{false}, resume{false};
    void* slow = nullptr;
    sdk.unmapFn = [&](void* ptr, size_t bytes) {
        if (ptr == slow) {
            entered.store(true);
            EXPECT_TRUE(WaitUntil([&] { return resume.load(); }, 5000));
        }
        return unmap(ptr, bytes);
    };
    auto provider = CreateDynamicShmemBlockProviderWithOps({}, sdk, env->BuildHostOps(env));
    auto a = provider->AcquireBlock(128 * kMiB, false, false);
    auto b = provider->AcquireBlock(128 * kMiB, false, false);
    ASSERT_TRUE(a.Ok() && b.Ok());
    slow = a.handle.ptr;
    std::thread releasing([&] { EXPECT_EQ(provider->ReleaseBlock(std::move(a.handle)), 0); });
    ScopeExit cleanup([&] {
        resume.store(true);
        if (releasing.joinable())
            releasing.join();
    });
    ASSERT_TRUE(WaitUntil([&] { return entered.load(); }));
    const auto start = std::chrono::steady_clock::now();
    provider->ForceCleanupUntil(start + std::chrono::milliseconds(50));
    EXPECT_TRUE(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
    EXPECT_EQ(provider->GetStats().activeRemoteUbShmemBytes, 128 * kMiB);
    EXPECT_EQ(env->deallocCalls.load(), 1ULL);
    resume.store(true);
    releasing.join();
    EXPECT_EQ(env->deallocCalls.load(), 2ULL);
    EXPECT_EQ(provider->GetStats().activeRemoteUbShmemBytes, 0ULL);
    EXPECT_TRUE(provider->Shutdown());
}

TEST(UbDynamicShmemPoolTest, ExitDeadlineCoversWorkerTlsDestruction)
{
    ScopedPoolResetGuard guard;
    const pid_t child = fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        std::atomic<bool> armed{false}, destroying{false}, resume{false}, destroyed{false};
        auto env = std::make_shared<MockUbEnv>();
        auto host = env->BuildHostOps(env);
        host.readLocalMemSnapshotFn = [&]() {
            thread_local ScopeExit onExit([&] {
                destroying.store(true);
                if (!WaitUntil([&] { return resume.load(); }, 4500))
                    _exit(41);
                destroyed.store(true);
            });
            armed.store(true);
            return env->localMem;
        };
        UbDynamicShmemConfig cfg;
        cfg.unitBytes = 4 * kMiB;
        cfg.localMemSampleIntervalMs = 100;
        auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), host);
        SetUbDynamicShmemConfigForTest(cfg);
        SetUbBlockProviderForTest(provider);
        ConfigureOrdinaryRemoteAllocator(4 * kMiB);
        ConfigureRemoteLeaseIdleTimeoutMs(0);
        if (!WaitUntil([&] { return armed.load(); }))
            _exit(42);
        const auto start = std::chrono::steady_clock::now();
        StopRemoteWorkerForProcessExit(start + std::chrono::milliseconds(100));
        if (std::chrono::steady_clock::now() - start > std::chrono::seconds(2))
            _exit(43);
        if (!WaitUntil([&] { return destroying.load(); }))
            _exit(44);
        resume.store(true);
        if (!ShutdownRemoteMemoryForExit() || !destroyed.load())
            _exit(45);
        _exit(0);
    }
    int status;
    ASSERT_TRUE(WaitPidWithTimeout(child, 9000, status));
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
}

TEST(UbDynamicShmemPoolTest, ExitDeadlineDoesNotJoinBlockedWorkerOrWaitForExternalOp)
{
    ScopedPoolResetGuard guard;
    const pid_t child = fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        auto env = std::make_shared<MockUbEnv>();
        auto host = env->BuildHostOps(env);
        std::atomic<bool> entered{false}, resume{false};
        host.readLocalMemSnapshotFn = [&] {
            entered.store(true);
            if (!WaitUntil([&] { return resume.load(); }, 4500))
                _exit(31);
            return env->localMem;
        };
        UbDynamicShmemConfig cfg;
        cfg.localMemSampleIntervalMs = 100;
        auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), host);
        SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
        SetUbDynamicShmemConfigForTest(cfg);
        SetUbBlockProviderForTest(provider);
        RemoteLeaseTestHooks hooks;
        hooks.initFn = [] {
            return 0;
        };
        hooks.finalizeFn = [] {
            return 0;
        };
        SetRemoteLeaseTestHooksForTest(hooks);
        ConfigureOrdinaryRemoteAllocator(256 * kMiB);
        {
            ScopedRemoteSdkSessionOp external;
            if (!WaitUntil([&] { return entered.load(); }))
                _exit(32);
            const auto start = std::chrono::steady_clock::now();
            const auto deadline = start + std::chrono::milliseconds(100);
            StopRemoteWorkerForProcessExit(deadline);
            ForceCleanupAllDynamicShmemProvidersOnExit(deadline);
            if (std::chrono::steady_clock::now() - start > std::chrono::seconds(2))
                _exit(33);
            if (IsRemoteMemoryAcceptingAllocations())
                _exit(34);
            resume.store(true);
        }
        if (!ShutdownRemoteMemoryForExit())
            _exit(35);
        _exit(0);
    }
    int status;
    ASSERT_TRUE(WaitPidWithTimeout(child, 8500, status));
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
}

TEST(UbDynamicShmemPoolTest, ReclaimUsesOneAvailabilityReadingAcrossConcurrentDeletion)
{
    // Keep the real provider's pending ledger. Pause the requesting thread after it reads
    // the old total so maintenance can retire the debt before a second read.
    struct Provider : UbBlockProvider {
        std::shared_ptr<DynamicShmemBlockProvider> inner;
        const std::thread::id caller = std::this_thread::get_id();
        mutable std::atomic<bool> startDrain{false};
        mutable bool armed = false;
        mutable bool timedOut = false;

        const char* Name() const noexcept override
        {
            return inner->Name();
        }
        uint64_t UnitBytes() const noexcept override
        {
            return inner->UnitBytes();
        }
        UbBlockAcquireResult AcquireBlock(size_t bytes, bool local, bool dedicated) override
        {
            return inner->AcquireBlockForPool(bytes, local, dedicated, UbBlockCategory::Ordinary);
        }
        int ReleaseBlock(UbBlockHandle&& h) override
        {
            return inner->ReleaseBlock(std::move(h));
        }
        bool IsLocalMemoryPressured() override
        {
            return false;
        }
        bool Shutdown() override
        {
            return inner->Shutdown();
        }
        void ForceCleanupOnProcessExit() noexcept override
        {
            inner->ForceCleanupOnProcessExit();
        }
        UbBlockProviderStats GetStats() const override
        {
            return inner->GetStats();
        }
        void SetHugePageEnabled(bool enabled) override
        {
            inner->SetHugePageEnabled(enabled);
        }
        uint64_t PendingCategoryBytes(UbBlockCategory category) const noexcept override
        {
            return inner->PendingCategoryBytes(category);
        }
        uint64_t PendingReleaseBytes() const noexcept override
        {
            const auto pending = inner->PendingReleaseBytes();
            if (std::this_thread::get_id() == caller && std::exchange(armed, false)) {
                startDrain.store(true);
                // The total and the category are published separately.
                timedOut = !WaitUntil([&] {
                    return inner->PendingReleaseBytes() == 0 &&
                           inner->PendingCategoryBytes(UbBlockCategory::Ordinary) == 0;
                });
            }
            return pending;
        }
    };

    for (bool afterArenaCleanup : {false, true}) {
        ScopedPoolResetGuard guard;
        auto env = std::make_shared<MockUbEnv>();
        env->failDeallocTransient = true;
        UbDynamicShmemConfig cfg;
        cfg.localMode = UbShmemLocalMode::RemoteOnly;
        cfg.unitBytes = 4 * kMiB;
        cfg.remoteIdleMs = 60000;
        cfg.scavengerEnabled = false;
        auto provider = std::make_shared<Provider>();
        provider->inner = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
        SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
        SetUbDynamicShmemConfigForTest(cfg);
        SetUbBlockProviderForTest(provider);
        ConfigureOrdinaryRemoteAllocator(5 * cfg.unitBytes);
        auto a = AcquireOrdinaryLease(cfg.unitBytes);
        auto b = AcquireOrdinaryLease(cfg.unitBytes);
        auto debt = AcquireOrdinaryLease(2 * cfg.unitBytes);
        ASSERT_TRUE(a && b && debt);
        debt.reset();
        ASSERT_EQ(provider->PendingReleaseBytes(), 2 * cfg.unitBytes);

        // Two idle units cannot serve one two-unit request. Expose them either before
        // the initial check or only when the pool asks to drain empty thread arenas.
        auto makeIdle = [&] {
            a.reset();
            b.reset();
            provider->armed = true;
        };
        static thread_local std::function<void()> cleanup;
        ScopeExit restore([&] {
            RegisterOrdinaryIdleCleanupHook(&ReleaseIdleOrdinaryThreadArenas);
            cleanup = {};
        });
        if (afterArenaCleanup) {
            cleanup = makeIdle;
            RegisterOrdinaryIdleCleanupHook([](uint64_t ms) {
                if (ms == 0 && cleanup)
                    cleanup();
            });
        } else {
            makeIdle();
        }
        const auto before = GetRemoteLeaseStats().leaseFreeCount;
        std::thread maintenance([&] {
            if (!WaitUntil([&] { return provider->startDrain.load(); }))
                return;
            {
                std::lock_guard<std::mutex> lock(env->mu);
                env->failDeallocTransient = false;
            }
            provider->inner->RunBackgroundMaintenance();
        });
        ScopeExit join([&] {
            if (maintenance.joinable())
                maintenance.join();
        });
        auto result = AcquireOrdinaryLease(2 * cfg.unitBytes);
        maintenance.join();
        cleanup = {};
        EXPECT_TRUE(provider->startDrain.load());
        EXPECT_FALSE(provider->timedOut);
        ASSERT_NE(result, nullptr);
        EXPECT_EQ(provider->PendingReleaseBytes(), 0ULL);
        // Availability went from one to three units. The original deficit was one;
        // unsigned wraparound would have evicted both idle blocks.
        EXPECT_EQ(GetRemoteLeaseStats().leaseFreeCount - before, 1ULL);
        result.reset();
        EXPECT_TRUE(FinalizeRemoteMemory());
    }
}

TEST(UbDynamicShmemPoolTest, LocalReservationRollsBackOnThrowAndDistinguishesPressure)
{
    for (auto mode : {UbShmemLocalMode::OsMmap, UbShmemLocalMode::UbLocal}) {
        auto env = std::make_shared<MockUbEnv>();
        auto host = env->BuildHostOps(env);
        auto sdk = env->BuildSdkOps(env);
        bool fail = false;
        sdk.allocateWithProviderFn = [&, alloc = sdk.allocateWithProviderFn](const std::string& node,
                                                                             const std::string& name, size_t bytes,
                                                                             uint32_t permissions, uint64_t flags) {
            if (fail && node == env->localHost)
                throw std::bad_alloc();
            return alloc(node, name, bytes, permissions, flags);
        };
        UbDynamicShmemConfig cfg;
        cfg.localMode = mode;
        cfg.unitBytes = 16 * kMiB;
        cfg.localElasticMaxBytes = cfg.unitBytes;
        cfg.localReservePct = 15;
        auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, sdk, host);
        // The host is 8 MiB above its reserve. A 16 MiB block must go remote
        // without triggering pressure-based eviction of local idle blocks.
        env->localMem = {1000 * kMiB, 158 * kMiB, true};
        auto remote = provider->AcquireBlock(cfg.unitBytes, true, false);
        ASSERT_TRUE(remote.Ok() && remote.handle.IsRemote());
        EXPECT_FALSE(provider->GetStats().localPressured);
        EXPECT_EQ(provider->ReleaseBlock(std::move(remote.handle)), 0);

        env->localMem.availableBytes = 166 * kMiB;
        env->monoNowMs.fetch_add(cfg.localMemSampleIntervalMs + 1);
        fail = true;
        bool caught = false;
        try {
            (void)provider->AcquireBlock(cfg.unitBytes, true, false);
        } catch (const std::bad_alloc&) {
            caught = true;
        }
        EXPECT_TRUE(caught);
        fail = false;
        // Both the host headroom and the elastic cap fit exactly one block.
        auto local = provider->AcquireBlock(cfg.unitBytes, true, false);
        ASSERT_TRUE(local.Ok() && local.handle.IsLocal());
        EXPECT_FALSE(provider->IsLocalMemoryPressured());
        EXPECT_EQ(provider->ReleaseBlock(std::move(local.handle)), 0);
        EXPECT_TRUE(provider->Shutdown());
    }
}

TEST(UbTaskPolicy, DefaultOffAndErrorsHaveNoSideEffects)
{
    ScopedPoolResetGuard guard;
    for (auto op : {UbOperator::HashJoin, UbOperator::HashAgg}) {
        EXPECT_FALSE(ResolveUbPolicy(op, "", "", "16g").borrow);
        EXPECT_FALSE(ResolveUbPolicy(op, " \t\r\n ", " \t\r\n ", "16g").borrow);
    }
    EXPECT_NO_THROW(ValidateUbPolicyConfig("", ""));
    EXPECT_NO_THROW(ValidateUbPolicyConfig(" \t\r\n ", " \t\r\n "));
    EXPECT_NO_THROW(ValidateUbPolicyConfig(" hashjoin , HASHAGG ", ""));
    EXPECT_THROW(ResolveUbPolicy(UbOperator::HashJoin, "hashjoin,unknown", "", "16g"), std::invalid_argument);
    EXPECT_THROW(ResolveUbPolicy(UbOperator::HashJoin, "hashjoin", "", "0"), std::invalid_argument);
    EXPECT_THROW(ResolveUbPolicy(UbOperator::HashJoin, "hashjoin", "", "18446744073709551615g"), std::invalid_argument);
    // Removed Sort/Window borrow operators and malformed CSV segments must be explicitly rejected.
    for (const char* badBorrow :
         {"sort", "window", "Sort,hashagg", "hashjoin,WINDOW", "hashjoin,unknown", ",", "hashjoin,", ",hashagg"}) {
        EXPECT_THROW(ValidateUbPolicyConfig(badBorrow, ""), std::invalid_argument);
    }
    EXPECT_THROW(ResolveUbPolicy(UbOperator::HashJoin, "sort", "", "16g"), std::invalid_argument);
    EXPECT_THROW(ResolveUbPolicy(UbOperator::HashJoin, "window", "", "16g"), std::invalid_argument);
    EXPECT_THROW(ResolveUbPolicy(UbOperator::HashAgg, "Sort,hashagg", "", "16g"), std::invalid_argument);
    EXPECT_THROW(ResolveUbPolicy(UbOperator::HashAgg, "hashjoin,WINDOW", "", "16g"), std::invalid_argument);
    // Legacy spark.omni.ub.spill.operators must be explicitly rejected (including none/off), never silently ignored.
    for (const char* badSpill : {"none", " OFF ", "off", "hashjoin", "unknown", ","}) {
        EXPECT_THROW(ValidateUbPolicyConfig("", badSpill), std::invalid_argument);
        EXPECT_THROW(ValidateUbPolicyConfig("hashjoin", badSpill), std::invalid_argument);
        EXPECT_THROW(ResolveUbPolicy(UbOperator::HashJoin, "", badSpill, "16g"), std::invalid_argument);
    }
    EXPECT_THROW(ResolveUbPolicy(UbOperator::HashAgg, "hashagg", "hashagg", "16g"), std::invalid_argument);
    if (!UbBackendCompiled()) {
        EXPECT_THROW(ResolveUbPolicy(UbOperator::HashJoin, "hashjoin", "", "16g"), std::logic_error);
    }
    EXPECT_FALSE(IsProcessUbSdkInitialized());
    EXPECT_FALSE(NeedsRemoteMemoryShutdownOnExit());
    EXPECT_EQ(GetOrdinaryRemoteLimit(), 0ULL);
    EXPECT_EQ(GetRemoteSpillBorrowed(), 0ULL);
}

TEST(UbTaskPolicy, FailedFirstStartupPublishesNeitherBudgetAndConcurrentRetryAgrees)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    UbDynamicShmemConfig cfg;
    cfg.unitBytes = 4 * kMiB;
    SetUbBlockProviderForTest(
        CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env)));
    SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
    RemoteLeaseTestHooks hooks;
    hooks.beforeWorkerStartFn = [] {
        throw std::bad_alloc();
    };
    SetRemoteLeaseTestHooksForTest(std::move(hooks));
    EXPECT_THROW(ConfigureTaskUbPool(kMiB), std::invalid_argument);
    EXPECT_THROW(ConfigureTaskUbPool(8 * kMiB), std::bad_alloc);
    EXPECT_FALSE(NeedsRemoteMemoryShutdownOnExit());
    EXPECT_EQ(GetOrdinaryRemoteLimit(), 0ULL);
    EXPECT_EQ(GetEffectiveOrdinaryLeaseCapacity(8 * kMiB), 0ULL);
    EXPECT_THROW(ReserveUbBroadcastBytes(1), std::logic_error);
    EXPECT_EQ(AcquireOrdinaryLease(1), nullptr);
    EXPECT_EQ(GetRemoteLeaseStats().broadcastHeldBytes, 0ULL);

    SetRemoteLeaseTestHooksForTest({});
    std::atomic<int> accepted{0};
    std::atomic<int> failed{0};
    std::vector<std::thread> planners;
    for (int i = 0; i < 8; ++i) {
        planners.emplace_back([&] {
            try {
                ConfigureTaskUbPool(12 * kMiB);
                if (GetOrdinaryRemoteLimit() == 12 * kMiB && GetEffectiveOrdinaryLeaseCapacity(12 * kMiB) == 12 * kMiB)
                    ++accepted;
            } catch (...) {
                ++failed;
            }
        });
    }
    for (auto& planner : planners)
        planner.join();
    EXPECT_EQ(accepted.load(), 8);
    EXPECT_EQ(failed.load(), 0);
    EXPECT_THROW(ConfigureTaskUbPool(8 * kMiB), std::invalid_argument);
    EXPECT_THROW(ConfigureOrdinaryRemoteAllocator(4 * kMiB), std::invalid_argument);
    EXPECT_THROW(ConfigureOrdinaryRemoteAllocator(0), std::invalid_argument);
    EXPECT_EQ(GetOrdinaryRemoteLimit(), 12 * kMiB);
    EXPECT_TRUE(NeedsRemoteMemoryShutdownOnExit());
}

TEST(UbTaskPolicy, EachOperatorHasIndependentPermissionsAndOneExecutorLimit)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    UbDynamicShmemConfig cfg;
    cfg.unitBytes = 4 * kMiB;
    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    SetUbBlockProviderForTest(provider);
    SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
    ConfigureRemoteLeaseIdleTimeoutMs(60000);
    auto policy = [](UbOperator op) {
        return ResolveUbPolicy(op, " hashjoin ", "", "8m");
    };
    auto shj = policy(UbOperator::HashJoin);
    auto agg = policy(UbOperator::HashAgg);
    EXPECT_TRUE(shj.borrow);
    EXPECT_FALSE(agg.borrow);
    auto next = ResolveUbPolicy(UbOperator::HashAgg, "hashjoin, HASHAGG", "   ", "8388608");
    EXPECT_TRUE(next.borrow);
    EXPECT_TRUE(ResolveUbPolicy(UbOperator::HashJoin, "hashjoin, HASHAGG", "", "8388608").borrow);
    EXPECT_THROW(ResolveUbPolicy(UbOperator::HashAgg, "hashagg", "", "16m"), std::invalid_argument);
    EXPECT_THROW(ResolveUbPolicy(UbOperator::HashAgg, "hashagg", "hashagg", "8m"), std::invalid_argument);
    EXPECT_THROW(ResolveUbPolicy(UbOperator::HashAgg, "hashagg", "off", "8m"), std::invalid_argument);
    EXPECT_THROW(ResolveUbPolicy(UbOperator::HashAgg, "sort,hashagg", "", "8m"), std::invalid_argument);
    EXPECT_THROW(ResolveUbPolicy(UbOperator::HashJoin, "window", "", "8m"), std::invalid_argument);
    EXPECT_EQ(provider->GetStats().acquireAttempts, 0ULL);
    EXPECT_EQ(GetRemoteSpillBorrowed(), 0ULL);
    auto first = AcquireOrdinaryLease(1);
    auto second = AcquireOrdinaryLease(1);
    ASSERT_TRUE(first && second);
    EXPECT_EQ(AcquireOrdinaryLease(1), nullptr);
    second.reset();
    auto replacement = AcquireOrdinaryLease(1);
    ASSERT_NE(replacement, nullptr);
    EXPECT_EQ(GetOrdinaryLeaseBorrowed(), 8 * kMiB);
    EXPECT_EQ(GetRemoteLeaseStats().peakBorrowedBytes, 8 * kMiB);
    EXPECT_EQ(env->initCalls.load(), 1ULL);
    replacement.reset();
    first.reset();
    ClearIdleRemoteSpill();
    EXPECT_EQ(GetRemoteSpillBorrowed(), 0ULL);
    EXPECT_TRUE(FinalizeRemoteMemory());
}

// ============================================================================
// 10. os_mmap removal, 85% remote watermark and in-flight reservation guards
// ============================================================================
TEST(UbDynamicShmemPoolTest, OsMmapDisabledEnvAndConfigFallbackToUbLocal)
{
    ScopedPoolResetGuard guard;
    ScopedEnvGuard localModeEnv("OMNI_UB_SHMEM_LOCAL_MODE", "os_mmap");
    {
        StderrCapture logs;
        const auto envCfg = LoadUbDynamicShmemConfigFromEnv();
        EXPECT_EQ(envCfg.localMode, UbShmemLocalMode::UbLocal);
        EXPECT_EQ(envCfg.remoteReservePct, 15U);
        const std::string text = logs.Read();
        EXPECT_NE(text.find("os_mmap"), std::string::npos);
        EXPECT_NE(text.find("ub_local"), std::string::npos);
    }

    auto env = std::make_shared<MockUbEnv>();
    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::OsMmap;
    cfg.unitBytes = 16 * kMiB;
    cfg.scavengerEnabled = false;

    std::shared_ptr<DynamicShmemBlockProvider> provider;
    {
        StderrCapture logs;
        provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
        EXPECT_EQ(provider->Config().localMode, UbShmemLocalMode::UbLocal);
        EXPECT_NE(logs.Read().find("os_mmap is disabled"), std::string::npos);
    }

    SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
    SetUbDynamicShmemConfigForTest(cfg);
    SetUbBlockProviderForTest(provider);
    ConfigureOrdinaryRemoteAllocator(64 * kMiB);

    auto block = AcquireOrdinaryLease(16 * kMiB);
    ASSERT_NE(block, nullptr);
    const auto stats = provider->GetStats();
    EXPECT_EQ(stats.acquireLocalOsMmapOk, 0ULL);
    EXPECT_EQ(stats.acquireLocalUbShmemOk, 1ULL);
    EXPECT_EQ(stats.activeLocalOsMmapBytes, 0ULL);
    EXPECT_EQ(stats.activeLocalUbShmemBytes, 16 * kMiB);

    const std::string summary = FormatRemoteLeaseStatsSummary();
    EXPECT_NE(summary.find("localMode=ub_local"), std::string::npos);
    EXPECT_NE(summary.find("acq(osMmap=0,ubLocal=1"), std::string::npos);

    block.reset();
    ClearIdleRemoteSpill();
    EXPECT_EQ(provider->GetStats().releaseLocalOsMmapOk, 0ULL);
    EXPECT_TRUE(FinalizeRemoteMemory());
}

TEST(UbDynamicShmemPoolTest, RemoteWatermark85PctFiltersLowHeadroomAndFallsBackToDiskSpill)
{
    ScopedPoolResetGuard guard;
    auto poolClockNs = std::make_shared<std::atomic<int64_t>>(1000LL * 1000 * 1000 * 1000LL);
    RemoteLeaseTestHooks clockHooks;
    clockHooks.clockNowNsFn = [poolClockNs]() {
        return poolClockNs->load(std::memory_order_acquire);
    };
    SetRemoteLeaseTestHooksForTest(clockHooks);
    auto env = std::make_shared<MockUbEnv>();
    env->localHost = "node-a";
    env->localNid = 0;
    env->localNidSupported = true;
    env->clusterHosts = {
        MakeHostStat("node-a", 0, true, 100 * kGiB, 50 * kGiB, true),
        MakeHostStat("node-b", 1, true, 100 * kGiB, 15 * kGiB, true),
    };

    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::RemoteOnly;
    cfg.unitBytes = 16 * kMiB;
    cfg.remoteReservePct = 15;
    cfg.scavengerEnabled = false;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
    SetUbDynamicShmemConfigForTest(cfg);
    SetUbBlockProviderForTest(provider);
    ConfigureOrdinaryRemoteAllocator(128 * kMiB);

    const uint64_t aligned = 16 * kMiB;
    auto setRemote = [&](uint64_t total, uint64_t freeBytes) {
        std::lock_guard<std::mutex> lock(env->mu);
        env->clusterHosts[1].totalBytes = total;
        env->clusterHosts[1].freeBytes = freeBytes;
    };

    // Exactly at the 15% reserve line (100 GiB total -> 15 GiB reserve): no borrow headroom.
    setRemote(100 * kGiB, 15 * kGiB);
    uint64_t skippedBefore = provider->GetStats().acquireSkippedWatermark;
    StderrCapture logs;
    auto atLine = provider->AcquireBlock(aligned, false, false);
    EXPECT_FALSE(atLine.Ok());
    EXPECT_EQ(atLine.status, ENOMEM);
    EXPECT_EQ(atLine.failureReason, "no healthy remote UB provider within safe watermark");
    EXPECT_EQ(provider->GetStats().acquireSkippedWatermark, skippedBefore + 1);
    EXPECT_NE(FormatRemoteLeaseStatsSummary().find(",skipWm=1,fail=1)"), std::string::npos);

    // One byte short of one aligned block above the reserve line must still be rejected.
    setRemote(100 * kGiB, 15 * kGiB + aligned - 1);
    auto oneByteShort = provider->AcquireBlock(aligned, false, false);
    EXPECT_FALSE(oneByteShort.Ok());

    // Invalid statistics (zero total, free > total) must be rejected conservatively.
    setRemote(0, 0);
    EXPECT_FALSE(provider->AcquireBlock(aligned, false, false).Ok());
    setRemote(100 * kGiB, 101 * kGiB);
    EXPECT_FALSE(provider->AcquireBlock(aligned, false, false).Ok());

    // The pool fails closed and lets callers fall back to local disk spill.
    setRemote(100 * kGiB, 15 * kGiB + aligned - 1);
    const uint64_t skippedBeforeAlloc = provider->GetStats().acquireSkippedWatermark;
    EXPECT_EQ(AcquireOrdinaryLease(aligned), nullptr);
    EXPECT_GT(provider->GetStats().acquireSkippedWatermark, skippedBeforeAlloc);

    // A watermark rejection must never cool the host down.
    EXPECT_EQ(logs.Read().find("cooling down"), std::string::npos);

    // Restoring remote headroom recovers immediately (no cooldown wait required).
    setRemote(100 * kGiB, 30 * kGiB);
    auto recovered = provider->AcquireBlock(aligned, false, false);
    ASSERT_TRUE(recovered.Ok());
    EXPECT_EQ(recovered.handle.hostName, "node-b");
    EXPECT_EQ(provider->ReleaseBlock(std::move(recovered.handle)), 0);
    // Advance past the pool's 5s borrow-failure backoff before re-attempting through the pool.
    poolClockNs->fetch_add(6LL * 1000 * 1000 * 1000, std::memory_order_acq_rel);
    {
        auto blk = AcquireOrdinaryLease(aligned);
        ASSERT_NE(blk, nullptr);
        EXPECT_GE(blk->Capacity(), aligned);
    }
    ClearIdleRemoteSpill();
    EXPECT_TRUE(provider->Shutdown());
}

TEST(UbDynamicShmemPoolTest, RemoteWatermarkBlocksCooledProbeBypass)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    env->localHost = "node-a";
    env->localNid = 0;
    env->localNidSupported = true;
    env->clusterHosts = {
        MakeHostStat("node-a", 0, true, 100 * kGiB, 50 * kGiB, true),
        MakeHostStat("node-b", 1, true, 100 * kGiB, 50 * kGiB, true),
    };

    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::RemoteOnly;
    cfg.unitBytes = 16 * kMiB;
    cfg.remoteReservePct = 15;
    cfg.remoteFailBackoffMs = 60000;
    cfg.scavengerEnabled = false;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));

    StderrCapture logs;
    {
        std::lock_guard<std::mutex> lock(env->mu);
        env->failAllocHosts.insert("node-b");
    }
    auto failed = provider->AcquireBlock(16 * kMiB, false, false);
    ASSERT_FALSE(failed.Ok());
    const uint64_t allocCallsAfterCooldown = env->allocCalls.load();
    EXPECT_GE(allocCallsAfterCooldown, 1ULL);

    {
        std::lock_guard<std::mutex> lock(env->mu);
        env->failAllocHosts.erase("node-b");
        env->clusterHosts[1].freeBytes = 14 * kGiB; // 14% < 15% reserve, host is in cooldown
    }
    const uint64_t skippedBefore = provider->GetStats().acquireSkippedWatermark;
    auto blocked = provider->AcquireBlock(16 * kMiB, false, false);
    EXPECT_FALSE(blocked.Ok());
    EXPECT_EQ(blocked.status, ENOMEM);
    EXPECT_EQ(blocked.failureReason, "no healthy remote UB provider within safe watermark");
    EXPECT_EQ(provider->GetStats().acquireSkippedWatermark, skippedBefore + 1);
    EXPECT_EQ(env->allocCalls.load(), allocCallsAfterCooldown);

    // At 30% free (> 15%) the same cooled host is eligible as a cooled-probe recovery attempt.
    {
        std::lock_guard<std::mutex> lock(env->mu);
        env->clusterHosts[1].freeBytes = 30 * kGiB;
    }
    auto cooledProbe = provider->AcquireBlock(16 * kMiB, false, false);
    ASSERT_TRUE(cooledProbe.Ok());
    EXPECT_EQ(cooledProbe.handle.hostName, "node-b");
    EXPECT_GT(env->allocCalls.load(), allocCallsAfterCooldown);
    EXPECT_NE(logs.Read().find("cooling down remote host 'node-b'"), std::string::npos);
    EXPECT_EQ(provider->ReleaseBlock(std::move(cooledProbe.handle)), 0);
    EXPECT_TRUE(provider->Shutdown());
}

TEST(UbDynamicShmemPoolTest, RemoteWatermarkLendRatioAndMultiNumaCap)
{
    EXPECT_EQ(SaturatingAdd(std::numeric_limits<uint64_t>::max(), 1ULL), std::numeric_limits<uint64_t>::max());
    EXPECT_EQ(SaturatingAdd(7ULL, 9ULL), 16ULL);
    EXPECT_EQ(ComputeFloorRatioBytes(1000ULL, 33U), 330ULL);
    EXPECT_EQ(ComputeFloorRatioBytes(5ULL, 50U), 2ULL);
    EXPECT_EQ(ComputeFloorRatioBytes(100ULL, 0U), 0ULL);

    ScopedPoolResetGuard guard;
    auto check = [&](const UbClusterHostStat& remoteStat, uint64_t requestBytes, bool expectOk, const char* label) {
        SCOPED_TRACE(label);
        auto env = std::make_shared<MockUbEnv>();
        env->localHost = "node-a";
        env->localNid = 0;
        env->localNidSupported = true;
        env->clusterHosts = {
            MakeHostStat("node-a", 0, true, 512 * kGiB, 256 * kGiB, true),
            remoteStat,
        };
        UbDynamicShmemConfig cfg;
        cfg.localMode = UbShmemLocalMode::RemoteOnly;
        cfg.unitBytes = 4 * kMiB;
        cfg.remoteReservePct = 15;
        cfg.scavengerEnabled = false;
        auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
        auto res = provider->AcquireBlock(requestBytes, false, false);
        if (expectOk) {
            EXPECT_TRUE(res.Ok());
            EXPECT_EQ(res.handle.hostName, "node-b");
            EXPECT_EQ(provider->GetStats().acquireSkippedWatermark, 0ULL);
            EXPECT_EQ(provider->ReleaseBlock(std::move(res.handle)), 0);
        } else {
            EXPECT_FALSE(res.Ok());
            EXPECT_EQ(res.status, ENOMEM);
            EXPECT_GE(provider->GetStats().acquireSkippedWatermark, 1ULL);
        }
        EXPECT_TRUE(provider->Shutdown());
    };

    auto makeRemote = [](uint64_t total, uint64_t freeBytes, bool hasLendableCap, uint64_t lendableBytes,
                         bool statsInvalid) {
        UbClusterHostStat stat = MakeHostStat("node-b", 1, true, total, freeBytes, true);
        stat.hasLendableCap = hasLendableCap;
        stat.lendableBytes = lendableBytes;
        stat.statsInvalid = statsInvalid;
        return stat;
    };

    // Raw physical safeFree is huge (70 GiB), but the NUMA lend-ratio cap is only 32 MiB.
    check(makeRemote(200 * kGiB, 100 * kGiB, true, 32 * kMiB, false), 32 * kMiB, true,
          "lendable cap allows exactly 32 MiB");
    check(makeRemote(200 * kGiB, 100 * kGiB, true, 32 * kMiB, false), 36 * kMiB, false, "lendable cap rejects 36 MiB");
    check(makeRemote(200 * kGiB, 100 * kGiB, true, 0, false), 4 * kMiB, false, "zero lendable cap forbids borrowing");
    check(makeRemote(200 * kGiB, 100 * kGiB, false, 0, true), 4 * kMiB, false, "statsInvalid always rejects");

    // Multi-NUMA skew aggregate: total 200 GiB, reserve 15% = 30 GiB.
    // Even with a large NUMA lendable cap, the whole-host 85% redline is not exceeded.
    check(makeRemote(200 * kGiB, 30 * kGiB, true, 100 * kGiB, false), 4 * kMiB, false,
          "whole-host reserve line rejects despite large lendable cap");
    check(makeRemote(200 * kGiB, 30 * kGiB + 4 * kMiB, true, 100 * kGiB, false), 4 * kMiB, true,
          "whole-host headroom allows exactly 4 MiB");
    check(makeRemote(200 * kGiB, 30 * kGiB + 4 * kMiB, true, 100 * kGiB, false), 8 * kMiB, false,
          "whole-host headroom rejects 8 MiB");
}

TEST(UbDynamicShmemPoolTest, RemoteSelectionRanksAndTop2BySafeFreeNotRawFree)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    env->localHost = "node-a";
    env->localNid = 0;
    env->localNidSupported = true;
    env->clusterHosts = {
        MakeHostStat("node-a", 0, true, 64 * kGiB, 64 * kGiB, true),
        // Host A: raw free 80 GiB, 512 GiB total -> reserve 76.8 GiB -> safeFree ~3.2 GiB.
        MakeHostStat("host-a", 1, true, 512 * kGiB, 80 * kGiB, true),
        // Host B: raw free 60 GiB, 128 GiB total -> reserve 19.2 GiB -> safeFree ~40.8 GiB.
        MakeHostStat("host-b", 2, true, 128 * kGiB, 60 * kGiB, true),
    };
    auto hostOps = env->BuildHostOps(env);
    // Would swap Top-2 if host-a were mistakenly ranked into the same tier as host-b.
    hostOps.randomU64Fn = []() -> uint64_t {
        return 1ULL;
    };

    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::RemoteOnly;
    cfg.unitBytes = 128 * kMiB;
    cfg.remoteReservePct = 15;
    cfg.scavengerEnabled = false;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), hostOps);

    for (int i = 0; i < 4; ++i) {
        auto chosen = provider->AcquireBlock(128 * kMiB, false, false);
        ASSERT_TRUE(chosen.Ok());
        EXPECT_EQ(chosen.handle.hostName, "host-b");
        EXPECT_EQ(provider->ReleaseBlock(std::move(chosen.handle)), 0);
    }

    // host-a remains eligible when host-b falls below the watermark.
    {
        std::lock_guard<std::mutex> lock(env->mu);
        env->clusterHosts[2].freeBytes = 15 * kGiB;
    }
    auto fallback = provider->AcquireBlock(128 * kMiB, false, false);
    ASSERT_TRUE(fallback.Ok());
    EXPECT_EQ(fallback.handle.hostName, "host-a");
    EXPECT_EQ(provider->ReleaseBlock(std::move(fallback.handle)), 0);
    EXPECT_TRUE(provider->Shutdown());
}

// Park the first caller (B) after it has copied the old statistics. The test
// thread (A) runs a complete acquire before B can use its snapshot again.
class RemoteSnapshotGate {
public:
    void PauseFirst()
    {
        std::unique_lock<std::mutex> lock(mu_);
        if (paused_)
            return;
        paused_ = true;
        cv_.notify_all();
        EXPECT_TRUE(cv_.wait_for(lock, std::chrono::seconds(10), [&] { return resume_; }));
    }

    bool WaitForSnapshot()
    {
        std::unique_lock<std::mutex> lock(mu_);
        return cv_.wait_for(lock, std::chrono::seconds(5), [&] { return paused_; });
    }

    void Resume()
    {
        std::lock_guard<std::mutex> lock(mu_);
        resume_ = true;
        cv_.notify_all();
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool paused_ = false;
    bool resume_ = false;
};

enum class RemoteOutcome {
    Committed,
    RolledBack,
    PendingMap,
    PendingOwnership,
    PendingException
};

void CheckRemoteSnapshotRace(RemoteOutcome outcome)
{
    SCOPED_TRACE(static_cast<int>(outcome));
    constexpr uint64_t block = 128 * kMiB;
    auto env = std::make_shared<MockUbEnv>();
    env->accountLiveObjects = true;
    env->clusterHosts = {
        MakeHostStat("node-a", 0, true, 100 * kGiB, 50 * kGiB),
        MakeHostStat("node-b", 1, true, 100 * kGiB, 15 * kGiB + block),
    };
    const bool pending = outcome != RemoteOutcome::Committed && outcome != RemoteOutcome::RolledBack;
    env->failDeallocTransient = pending;
    auto sdk = env->BuildSdkOps(env);
    RemoteSnapshotGate gate;
    const auto lookup = sdk.lookupClusterStatsFn;
    sdk.lookupClusterStatsFn = [&, lookup](std::vector<UbClusterHostStat>& hosts) {
        const auto rc = lookup(hosts);
        gate.PauseFirst(); // No mock or provider lock is held.
        return rc;
    };
    std::atomic<bool> failOnce{outcome != RemoteOutcome::Committed};
    if (outcome == RemoteOutcome::PendingOwnership) {
        sdk.setOwnershipFn = [&, own = sdk.setOwnershipFn](const std::string& name, void* ptr, size_t size, int prot) {
            if (failOnce.exchange(false))
                return EIO;
            return own(name, ptr, size, prot);
        };
    } else {
        sdk.mapFn = [&, map = sdk.mapFn](const std::string& name, size_t size, int prot, int flags, void** ptr) {
            if (failOnce.exchange(false)) {
                if (outcome == RemoteOutcome::PendingException)
                    throw std::bad_alloc();
                return ENOMEM;
            }
            return map(name, size, prot, flags, ptr);
        };
    }

    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::RemoteOnly;
    cfg.unitBytes = block;
    cfg.remoteFailBackoffMs = 0;
    cfg.hugePageEnabled = false; // One physical attempt per request, no PMD retry.
    cfg.scavengerEnabled = false;
    cfg.cacheMode = UbShmemCacheMode::Cc;
    cfg.ccOwnership = outcome == RemoteOutcome::PendingOwnership;
    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, sdk, env->BuildHostOps(env));
    UbBlockAcquireResult a, b;
    {
        std::thread stale([&] { EXPECT_NO_THROW(b = provider->AcquireBlock(block, false, false)); });
        ScopeExit join([&] {
            gate.Resume();
            stale.join();
        });
        ASSERT_TRUE(gate.WaitForSnapshot());
        if (outcome == RemoteOutcome::PendingException) {
            EXPECT_THROW(provider->AcquireBlock(block, false, false), std::bad_alloc);
        } else {
            a = provider->AcquireBlock(block, false, false);
            if (outcome == RemoteOutcome::Committed) {
                EXPECT_TRUE(a.Ok());
            } else {
                EXPECT_EQ(a.status, pending ? EINPROGRESS : ENOMEM);
            }
        }
        EXPECT_EQ(env->allocCalls.load(), 1ULL);
        EXPECT_EQ(provider->PendingReleaseBytes(), pending ? block : 0ULL);
    }

    if (outcome == RemoteOutcome::RolledBack) {
        EXPECT_TRUE(b.Ok());
        EXPECT_EQ(env->allocCalls.load(), 2ULL);
        EXPECT_EQ(provider->GetStats().acquireSkippedWatermark, 0ULL);
    } else {
        EXPECT_FALSE(b.Ok());
        EXPECT_EQ(b.status, ENOMEM);
        EXPECT_EQ(b.failureReason, "no healthy remote UB provider within safe watermark");
        EXPECT_EQ(env->allocCalls.load(), 1ULL);
        EXPECT_EQ(provider->GetStats().acquireSkippedWatermark, 1ULL);
    }
    env->failDeallocTransient = false;
    if (a.Ok()) {
        EXPECT_EQ(provider->ReleaseBlock(std::move(a.handle)), 0);
    }
    if (b.Ok()) {
        EXPECT_EQ(provider->ReleaseBlock(std::move(b.handle)), 0);
    }
    provider->RunBackgroundMaintenance();
    EXPECT_EQ(provider->PendingReleaseBytes(), 0ULL);
    EXPECT_TRUE(env->objects.empty());
    // A new snapshot already includes earlier commits and must not deduct them again.
    auto fresh = provider->AcquireBlock(block, false, false);
    ASSERT_TRUE(fresh.Ok());
    EXPECT_EQ(provider->ReleaseBlock(std::move(fresh.handle)), 0);
    EXPECT_TRUE(provider->Shutdown());
}

TEST(UbDynamicShmemPoolTest, RemoteCommitInvalidatesOverlappingOneBlockSnapshot)
{
    CheckRemoteSnapshotRace(RemoteOutcome::Committed);
}

TEST(UbDynamicShmemPoolTest, RemoteSnapshotDistinguishesCompleteAndDeferredRollbacks)
{
    CheckRemoteSnapshotRace(RemoteOutcome::RolledBack);
    CheckRemoteSnapshotRace(RemoteOutcome::PendingMap);
    CheckRemoteSnapshotRace(RemoteOutcome::PendingOwnership);
    CheckRemoteSnapshotRace(RemoteOutcome::PendingException);
}

TEST(UbDynamicShmemPoolTest, RemoteRecheckAfterSixGiBCommitAndReleaseWithTimeout)
{
    constexpr auto marker = "OMNI_TEST_REMOTE_RECHECK_CHILD";
    if (!std::getenv(marker)) {
        ScopedEnvGuard childMode(marker, "1");
#if defined(__APPLE__)
        char exe[4096];
        uint32_t size = sizeof(exe);
        ASSERT_EQ(_NSGetExecutablePath(exe, &size), 0);
#else
        const char* exe = "/proc/self/exe";
#endif
        const pid_t pid = fork();
        ASSERT_GE(pid, 0);
        if (pid == 0) {
            execl(exe, exe, "--gtest_filter=UbDynamicShmemPoolTest.RemoteRecheckAfterSixGiBCommitAndReleaseWithTimeout",
                  static_cast<char*>(nullptr));
            _exit(127);
        }
        int status;
        ASSERT_TRUE(WaitPidWithTimeout(pid, 15000, status));
        ASSERT_TRUE(WIFEXITED(status));
        ASSERT_EQ(WEXITSTATUS(status), 0);
        return;
    }

    constexpr uint64_t block = 128 * kMiB;
    auto env = std::make_shared<MockUbEnv>();
    env->accountLiveObjects = true;
    env->clusterHosts = {
        MakeHostStat("node-a", 0, true, 100 * kGiB, 50 * kGiB),
        MakeHostStat("node-b", 1, true, 100 * kGiB, 21 * kGiB),
        MakeHostStat("node-c", 2, true, 100 * kGiB, 18 * kGiB),
    };
    RemoteSnapshotGate gate;
    auto host = env->BuildHostOps(env);
    // B ranked both hosts. A fits only on node-b, so it bypasses Top-2 selection.
    host.randomU64Fn = [&] {
        gate.PauseFirst();
        return 0ULL;
    };
    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::RemoteOnly;
    cfg.unitBytes = block;
    cfg.scavengerEnabled = false;
    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), host);
    UbBlockAcquireResult b;
    {
        std::thread stale([&] { EXPECT_NO_THROW(b = provider->AcquireBlock(block, false, false)); });
        ScopeExit join([&] {
            gate.Resume();
            stale.join();
        });
        ASSERT_TRUE(gate.WaitForSnapshot());
        auto a = provider->AcquireBlock(6 * kGiB, false, true);
        ASSERT_TRUE(a.Ok());
        EXPECT_EQ(a.handle.hostName, "node-b");
        EXPECT_EQ(provider->ReleaseBlock(std::move(a.handle)), 0);
    }
    // Even after A released, B's old snapshot must skip node-b, but not node-c.
    ASSERT_TRUE(b.Ok());
    EXPECT_EQ(b.handle.hostName, "node-c");
    EXPECT_EQ(provider->GetStats().acquireSkippedWatermark, 1ULL);
    EXPECT_EQ(env->allocCalls.load(), 2ULL);
    EXPECT_EQ(provider->ReleaseBlock(std::move(b.handle)), 0);
    EXPECT_TRUE(provider->Shutdown());
}

TEST(UbDynamicShmemPoolTest, ConcurrentRemoteAcquiresHonorPerHostInFlightWatermark)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    env->accountLiveObjects = true;
    env->localHost = "node-a";
    env->localNid = 0;
    env->localNidSupported = true;
    const uint64_t block = 16 * kMiB;
    env->clusterHosts = {
        MakeHostStat("node-a", 0, true, 100 * kGiB, 50 * kGiB, true),
        // Reserve = 15 GiB, free = 15 GiB + exactly 2 blocks -> safeFree == 2 blocks.
        MakeHostStat("node-b", 1, true, 100 * kGiB, 15 * kGiB + 2 * block, true),
    };

    auto sdk = env->BuildSdkOps(env);
    auto baseAlloc = sdk.allocateWithProviderFn;
    std::mutex gateMu;
    std::condition_variable gateCv;
    bool gateAlloc = false;
    bool releaseAlloc = false;
    int allocEntered = 0;
    std::atomic<bool> throwOnce{false};
    sdk.allocateWithProviderFn = [&, baseAlloc](const std::string& host, const std::string& name, size_t size,
                                                uint32_t mode, uint64_t flags) -> int {
        if (host == "node-b") {
            if (throwOnce.exchange(false)) {
                throw std::bad_alloc();
            }
            std::unique_lock<std::mutex> lk(gateMu);
            if (gateAlloc) {
                ++allocEntered;
                gateCv.notify_all();
                gateCv.wait(lk, [&]() { return releaseAlloc; });
            }
        }
        return baseAlloc(host, name, size, mode, flags);
    };

    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::RemoteOnly;
    cfg.unitBytes = block;
    cfg.remoteReservePct = 15;
    cfg.remoteFailBackoffMs = 60000;
    cfg.scavengerEnabled = false;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, sdk, env->BuildHostOps(env));
    StderrCapture logs;

    auto runPhase = [&](int threads, int expectedSuccess, int expectedSkipped) {
        const uint64_t skippedBase = provider->GetStats().acquireSkippedWatermark;
        {
            std::lock_guard<std::mutex> lk(gateMu);
            gateAlloc = true;
            releaseAlloc = false;
            allocEntered = 0;
        }
        std::mutex barrierMu;
        std::condition_variable barrierCv;
        int arrived = 0;
        std::vector<UbBlockAcquireResult> results(static_cast<size_t>(threads));
        std::vector<std::thread> workers;
        workers.reserve(static_cast<size_t>(threads));
        for (int i = 0; i < threads; ++i) {
            workers.emplace_back([&, i]() {
                {
                    std::unique_lock<std::mutex> lk(barrierMu);
                    if (++arrived == threads) {
                        barrierCv.notify_all();
                    } else {
                        barrierCv.wait(lk, [&]() { return arrived >= threads; });
                    }
                }
                results[static_cast<size_t>(i)] = provider->AcquireBlock(block, false, false);
            });
        }
        const int expectedEntrants = expectedSuccess;
        const uint64_t neededSkipped = static_cast<uint64_t>(expectedSkipped);
        const bool reached = WaitUntil(
            [&]() {
                int enteredNow = 0;
                {
                    std::lock_guard<std::mutex> lk(gateMu);
                    enteredNow = allocEntered;
                }
                const uint64_t skipped = provider->GetStats().acquireSkippedWatermark - skippedBase;
                return enteredNow >= expectedEntrants && skipped >= neededSkipped;
            },
            5000);
        EXPECT_TRUE(reached);
        {
            std::lock_guard<std::mutex> lk(gateMu);
            releaseAlloc = true;
        }
        gateCv.notify_all();
        for (auto& worker : workers)
            worker.join();
        {
            std::lock_guard<std::mutex> lk(gateMu);
            gateAlloc = false;
            releaseAlloc = false;
        }
        int successes = 0;
        for (auto& res : results) {
            if (res.Ok()) {
                ++successes;
                EXPECT_EQ(provider->ReleaseBlock(std::move(res.handle)), 0);
            } else {
                EXPECT_EQ(res.status, ENOMEM);
            }
        }
        EXPECT_EQ(successes, expectedSuccess);
        EXPECT_EQ(provider->GetStats().acquireSkippedWatermark - skippedBase, static_cast<uint64_t>(expectedSkipped));
    };

    // 8 concurrent threads against safeFree == 2 blocks: exactly 2 succeed, 6 revalidation skips.
    runPhase(8, 2, 6);
    EXPECT_EQ(env->allocCalls.load(), 2ULL);
    EXPECT_EQ(env->deallocCalls.load(), 2ULL);
    EXPECT_EQ(logs.Read().find("cooling down"), std::string::npos);

    // Exception while the in-flight reservation is held must roll back the per-host ledger.
    throwOnce.store(true, std::memory_order_release);
    bool threw = false;
    try {
        (void)provider->AcquireBlock(block, false, false);
    } catch (const std::bad_alloc&) {
        threw = true;
    }
    EXPECT_TRUE(threw);
    throwOnce.store(false, std::memory_order_release);

    // Two concurrent acquires still both fit only if the aborted reservation was fully released.
    runPhase(2, 2, 0);
    EXPECT_EQ(env->allocCalls.load(), 4ULL);
    EXPECT_EQ(env->deallocCalls.load(), 4ULL);
    EXPECT_EQ(provider->GetStats().activeRemoteUbShmemBytes, 0ULL);
    EXPECT_TRUE(provider->Shutdown());
    {
        std::lock_guard<std::mutex> lock(env->mu);
        EXPECT_TRUE(env->objects.empty());
    }
}

TEST(UbDynamicShmemPoolTest, Local16PctBoundaryAllowsOnePctThenOverflowsRemoteOrEnoMem)
{
    ScopedPoolResetGuard guard;
    constexpr uint64_t kBlock = 128 * kMiB;
    constexpr uint64_t kOnePercent = kGiB; // 1% of 100 GiB = 8 x 128 MiB

    auto makeProvider = [](const std::shared_ptr<MockUbEnv>& env, const UbDynamicShmemConfig& cfg) {
        return CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    };

    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::UbLocal;
    cfg.unitBytes = kBlock;
    cfg.localElasticMaxBytes = 4 * kGiB;
    cfg.localReservePct = 15;
    cfg.remoteReservePct = 15;
    cfg.scavengerEnabled = false;

    // Phase A: 100 GiB host with 16 GiB free -> 1 GiB above the 15% reserve line.
    // The first 8 blocks fit ub_local; the 9th overflows to remote without localPressured.
    auto env = std::make_shared<MockUbEnv>();
    env->localHost = "node-a";
    env->localNid = 0;
    env->localNidSupported = true;
    env->localMem = UbLocalMemSnapshot{100 * kGiB, 16 * kGiB, true};
    auto provider = makeProvider(env, cfg);

    std::vector<UbBlockHandle> localHandles;
    for (int i = 0; i < 8; ++i) {
        auto res = provider->AcquireBlock(kBlock, true, false);
        ASSERT_TRUE(res.Ok());
        EXPECT_EQ(res.handle.locality, UbBlockLocality::LocalUbShmem);
        EXPECT_EQ(res.handle.hostName, "node-a");
        EXPECT_FALSE(provider->GetStats().localPressured);
        localHandles.push_back(std::move(res.handle));
    }
    EXPECT_EQ(provider->GetStats().activeLocalUbShmemBytes, kOnePercent);

    auto ninth = provider->AcquireBlock(kBlock, true, false);
    ASSERT_TRUE(ninth.Ok());
    EXPECT_EQ(ninth.handle.locality, UbBlockLocality::RemoteUbShmem);
    EXPECT_FALSE(provider->GetStats().localPressured);
    EXPECT_FALSE(provider->IsLocalMemoryPressured());
    EXPECT_EQ(provider->GetStats().activeLocalUbShmemBytes, kOnePercent);
    EXPECT_EQ(provider->GetStats().releaseLocalUbShmemOk, 0ULL);

    EXPECT_EQ(provider->ReleaseBlock(std::move(ninth.handle)), 0);
    for (auto& handle : localHandles) {
        EXPECT_EQ(provider->ReleaseBlock(std::move(handle)), 0);
    }
    EXPECT_TRUE(provider->Shutdown());

    // Phase B: all remote hosts also sit at their 85% watermark -> 9th block returns ENOMEM.
    auto envFull = std::make_shared<MockUbEnv>();
    envFull->localHost = "node-a";
    envFull->localNid = 0;
    envFull->localNidSupported = true;
    envFull->localMem = UbLocalMemSnapshot{100 * kGiB, 16 * kGiB, true};
    envFull->clusterHosts = {
        MakeHostStat("node-a", 0, true, 100 * kGiB, 50 * kGiB, true),
        MakeHostStat("node-b", 1, true, 100 * kGiB, 15 * kGiB, true),
        MakeHostStat("node-c", 2, true, 100 * kGiB, 15 * kGiB, true),
    };
    auto providerFull = makeProvider(envFull, cfg);

    std::vector<UbBlockHandle> handlesFull;
    for (int i = 0; i < 8; ++i) {
        auto res = providerFull->AcquireBlock(kBlock, true, false);
        ASSERT_TRUE(res.Ok());
        EXPECT_EQ(res.handle.locality, UbBlockLocality::LocalUbShmem);
        handlesFull.push_back(std::move(res.handle));
    }
    const uint64_t skippedBefore = providerFull->GetStats().acquireSkippedWatermark;
    auto blocked = providerFull->AcquireBlock(kBlock, true, false);
    EXPECT_FALSE(blocked.Ok());
    EXPECT_EQ(blocked.status, ENOMEM);
    EXPECT_NE(blocked.failureReason.find("safe watermark"), std::string::npos);
    EXPECT_EQ(providerFull->GetStats().acquireSkippedWatermark, skippedBefore + 1);
    EXPECT_FALSE(providerFull->GetStats().localPressured);
    EXPECT_FALSE(providerFull->IsLocalMemoryPressured());
    EXPECT_EQ(providerFull->GetStats().activeLocalUbShmemBytes, kOnePercent);

    for (auto& handle : handlesFull) {
        EXPECT_EQ(providerFull->ReleaseBlock(std::move(handle)), 0);
    }
    EXPECT_TRUE(providerFull->Shutdown());
}

TEST(UbDynamicShmemPoolTest, RemoteOnlyIgnoresHostAndCgroupLocalPressure)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    env->localMem = UbLocalMemSnapshot{10ULL * kGiB, 100ULL * kMiB, true, 100ULL * kGiB, 5ULL * kGiB};

    UbDynamicShmemConfig remoteCfg;
    remoteCfg.localMode = UbShmemLocalMode::RemoteOnly;
    remoteCfg.unitBytes = 16 * kMiB;
    remoteCfg.scavengerEnabled = false;
    auto remoteProvider =
        CreateDynamicShmemBlockProviderWithOps(remoteCfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    EXPECT_FALSE(remoteProvider->IsLocalMemoryPressured());
    EXPECT_FALSE(remoteProvider->GetStats().localPressured);
    EXPECT_TRUE(remoteProvider->Shutdown());

    // UbLocal still follows host headroom while ignoring cgroup-only pressure.
    UbDynamicShmemConfig localCfg;
    localCfg.localMode = UbShmemLocalMode::UbLocal;
    localCfg.unitBytes = 16 * kMiB;
    localCfg.scavengerEnabled = false;
    auto localProvider =
        CreateDynamicShmemBlockProviderWithOps(localCfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    EXPECT_TRUE(localProvider->IsLocalMemoryPressured());
    EXPECT_TRUE(localProvider->GetStats().localPressured);

    {
        std::lock_guard<std::mutex> lock(env->mu);
        env->localMem = UbLocalMemSnapshot{10ULL * kGiB, 100ULL * kMiB, true, 100ULL * kGiB, 50ULL * kGiB};
    }
    env->monoNowMs.fetch_add(2000);
    EXPECT_FALSE(localProvider->IsLocalMemoryPressured());
    EXPECT_FALSE(localProvider->GetStats().localPressured);
    EXPECT_TRUE(localProvider->Shutdown());
}

TEST(UbDynamicShmemPoolTest, ReserveBroadcastReclaimsEmptyTlsArenaUnderUnifiedBudget)
{
    ScopedPoolResetGuard guard;
    auto env = std::make_shared<MockUbEnv>();
    UbDynamicShmemConfig cfg;
    cfg.localMode = UbShmemLocalMode::UbLocal;
    cfg.unitBytes = 16 * kMiB;
    cfg.localElasticMaxBytes = 16 * kMiB;
    cfg.scavengerEnabled = false;

    auto provider = CreateDynamicShmemBlockProviderWithOps(cfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    SetUbBlockBackendModeForTest(UbBlockBackendMode::DynamicShmem);
    SetUbDynamicShmemConfigForTest(cfg);
    SetUbBlockProviderForTest(provider);
    ConfigureTaskUbPool(16 * kMiB);

    std::mutex syncMu;
    std::condition_variable syncCv;
    int phase = 0;
    std::atomic<bool> workerErr{false};
    std::thread holder([&]() {
        ScopeExit notifyOnExit([&]() {
            std::lock_guard<std::mutex> lk(syncMu);
            if (phase < 1)
                phase = 1;
            if (phase < 3)
                phase = 3;
            syncCv.notify_all();
        });
        void* p = TryBorrowOrdinaryRemote(4096, true);
        if (!p) {
            workerErr.store(true);
            return;
        }
        EXPECT_TRUE(FreeOrdinaryRemote(p));
        {
            std::lock_guard<std::mutex> lk(syncMu);
            phase = 1;
        }
        syncCv.notify_all();

        std::unique_lock<std::mutex> lk(syncMu);
        if (!syncCv.wait_for(lk, std::chrono::seconds(10), [&]() { return phase >= 2; }) || phase >= 4) {
            return;
        }
        lk.unlock();

        // Phase 2: hold an active allocation; broadcast must NOT evict an active arena.
        void* live = TryBorrowOrdinaryRemote(4096, true);
        if (!live) {
            workerErr.store(true);
            return;
        }
        std::memset(live, 0x5A, 4096);
        {
            std::lock_guard<std::mutex> g(syncMu);
            phase = 3;
        }
        syncCv.notify_all();

        lk.lock();
        syncCv.wait_for(lk, std::chrono::seconds(10), [&]() { return phase >= 4; });
        lk.unlock();
        EXPECT_EQ(static_cast<uint8_t*>(live)[0], 0x5A);
        EXPECT_TRUE(FreeOrdinaryRemote(live));
    });
    ScopeExit joinHolder([&]() {
        {
            std::lock_guard<std::mutex> lk(syncMu);
            phase = 4;
        }
        syncCv.notify_all();
        if (holder.joinable())
            holder.join();
    });

    {
        std::unique_lock<std::mutex> lk(syncMu);
        ASSERT_TRUE(syncCv.wait_for(lk, std::chrono::seconds(10), [&]() { return phase >= 1; }));
    }
    ASSERT_FALSE(workerErr.load());
    EXPECT_EQ(GetOrdinaryRemoteLiveBytes(), 0ULL);

    // 1. Concurrent boundary: another request claims the budget while cleanup hook runs -> no charge on loser.
    {
        static std::thread::id sCallerTid;
        static std::atomic<bool> sInjected{false};
        static uint64_t sCompetitorHeld{0};
        sCallerTid = std::this_thread::get_id();
        sInjected.store(false, std::memory_order_release);
        sCompetitorHeld = 0;
        ScopeExit restoreHook([]() { RegisterOrdinaryIdleCleanupHook(&ReleaseIdleOrdinaryThreadArenas); });
        RegisterOrdinaryIdleCleanupHook([](uint64_t maxIdleMs) {
            ReleaseIdleOrdinaryThreadArenas(maxIdleMs);
            if (maxIdleMs == 0 && std::this_thread::get_id() == sCallerTid &&
                !sInjected.exchange(true, std::memory_order_acq_rel)) {
                RegisterOrdinaryIdleCleanupHook(&ReleaseIdleOrdinaryThreadArenas);
                sCompetitorHeld = ReserveUbBroadcastBytes(16 * kMiB);
            }
        });
        EXPECT_THROW(ReserveUbBroadcastBytes(16 * kMiB), SharedMemoryUnavailable);
        EXPECT_TRUE(sInjected.load());
        EXPECT_EQ(sCompetitorHeld, 16 * kMiB);
        EXPECT_EQ(GetRemoteLeaseStats().broadcastHeldBytes, 16 * kMiB);
        ReleaseUbBroadcastBytes(sCompetitorHeld);
        EXPECT_EQ(GetRemoteLeaseStats().broadcastHeldBytes, 0ULL);
    }

    // 2. Normal empty TLS arena reclaim succeeds after repinning an empty arena on the main thread.
    void* tmp = TryBorrowOrdinaryRemote(4096, true);
    ASSERT_NE(tmp, nullptr);
    EXPECT_TRUE(FreeOrdinaryRemote(tmp));
    EXPECT_EQ(ReserveUbBroadcastBytes(16 * kMiB), 16 * kMiB);
    EXPECT_EQ(GetRemoteLeaseStats().broadcastHeldBytes, 16 * kMiB);
    ReleaseUbBroadcastBytes(16 * kMiB);
    EXPECT_EQ(GetRemoteLeaseStats().broadcastHeldBytes, 0ULL);

    // 3. Active arena must NOT be evicted.
    {
        std::lock_guard<std::mutex> lk(syncMu);
        phase = 2;
    }
    syncCv.notify_all();
    {
        std::unique_lock<std::mutex> lk(syncMu);
        ASSERT_TRUE(syncCv.wait_for(lk, std::chrono::seconds(10), [&]() { return phase >= 3; }));
    }
    ASSERT_FALSE(workerErr.load());
    EXPECT_GT(GetOrdinaryRemoteLiveBytes(), 0ULL);
    EXPECT_THROW(ReserveUbBroadcastBytes(16 * kMiB), SharedMemoryUnavailable);
    EXPECT_EQ(GetRemoteLeaseStats().broadcastHeldBytes, 0ULL);

    {
        std::lock_guard<std::mutex> lk(syncMu);
        phase = 4;
    }
    syncCv.notify_all();
    holder.join();
    EXPECT_FALSE(workerErr.load());

    // 4. Concurrent boundary: session shuts down while cleanup hook runs -> throws logic_error and adds 0 charge.
    void* tmp2 = TryBorrowOrdinaryRemote(4096, true);
    ASSERT_NE(tmp2, nullptr);
    EXPECT_TRUE(FreeOrdinaryRemote(tmp2));
    {
        static std::thread::id sShutdownTid;
        static std::atomic<bool> sClosedInHook{false};
        sShutdownTid = std::this_thread::get_id();
        sClosedInHook.store(false, std::memory_order_release);
        ScopeExit restoreHook([]() { RegisterOrdinaryIdleCleanupHook(&ReleaseIdleOrdinaryThreadArenas); });
        RegisterOrdinaryIdleCleanupHook([](uint64_t maxIdleMs) {
            ReleaseIdleOrdinaryThreadArenas(maxIdleMs);
            if (maxIdleMs == 0 && std::this_thread::get_id() == sShutdownTid &&
                !sClosedInHook.exchange(true, std::memory_order_acq_rel)) {
                RegisterOrdinaryIdleCleanupHook(&ReleaseIdleOrdinaryThreadArenas);
                EXPECT_TRUE(ShutdownRemoteMemoryForExit());
            }
        });
        EXPECT_THROW(ReserveUbBroadcastBytes(16 * kMiB), std::logic_error);
        EXPECT_TRUE(sClosedInHook.load());
        EXPECT_EQ(GetRemoteLeaseStats().broadcastHeldBytes, 0ULL);
    }
}

TEST(UbDynamicShmemPoolTest, NonFirstNumaSlotIdAndStructuredSdkInitFailure)
{
    ScopedPoolResetGuard guard;

    // 1. Raw multi-NUMA conversion decouples slot identity from memTotal == 0 and filters sentinel slot IDs.
    const UbRawNumaStat rawLocalNumas[] = {
        {std::numeric_limits<uint32_t>::max(), 0ULL, 0ULL, 0ULL, 0ULL, 0U},
        {42U, 0ULL, 0ULL, 0ULL, 0ULL, 0U}, // zero-capacity NUMA still carries localNid=42
        {10U, 256ULL * kGiB, 250ULL * kGiB, 0ULL, 0ULL, 80U},
    };
    const UbClusterHostStat localHost = BuildClusterHostStatFromRawNuma("canonical-local.cluster", rawLocalNumas, 3);
    EXPECT_TRUE(localHost.HasAnySlotId());
    EXPECT_TRUE(localHost.MatchesSlotId(42U));
    EXPECT_TRUE(localHost.MatchesSlotId(10U));
    EXPECT_FALSE(localHost.MatchesSlotId(std::numeric_limits<uint32_t>::max()));
    EXPECT_EQ(localHost.totalBytes, 256ULL * kGiB);
    EXPECT_EQ(localHost.freeBytes, 250ULL * kGiB);
    EXPECT_TRUE(localHost.hasLendableCap);
    EXPECT_FALSE(localHost.statsInvalid);

    // Invalid lend ratio marks statsInvalid while still preserving NUMA slot identity for local exclusion.
    const UbRawNumaStat rawInvalidNumas[] = {
        {42U, 64ULL * kGiB, 32ULL * kGiB, 0ULL, 0ULL, 101U},
    };
    const UbClusterHostStat invalidHost = BuildClusterHostStatFromRawNuma("invalid-local.cluster", rawInvalidNumas, 1);
    EXPECT_TRUE(invalidHost.statsInvalid);
    EXPECT_FALSE(invalidHost.hasLendableCap);
    EXPECT_EQ(invalidHost.lendableBytes, 0ULL);
    EXPECT_TRUE(invalidHost.MatchesSlotId(42U));

    auto env = std::make_shared<MockUbEnv>();
    env->localHost = "short-local";
    env->localNid = 42;
    env->localNidSupported = true;
    const UbRawNumaStat rawRemoteNumas[] = {
        {99U, 256ULL * kGiB, 100ULL * kGiB, 0ULL, 0ULL, 80U},
    };
    env->clusterHosts = {
        localHost,
        BuildClusterHostStatFromRawNuma("remote-peer.cluster", rawRemoteNumas, 1),
    };

    UbDynamicShmemConfig remoteCfg;
    remoteCfg.localMode = UbShmemLocalMode::RemoteOnly;
    remoteCfg.unitBytes = 16 * kMiB;
    remoteCfg.scavengerEnabled = false;
    auto remoteProvider =
        CreateDynamicShmemBlockProviderWithOps(remoteCfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    auto r = remoteProvider->AcquireBlock(16 * kMiB, false, false);
    ASSERT_TRUE(r.Ok());
    EXPECT_EQ(r.handle.hostName, "remote-peer.cluster");
    EXPECT_EQ(remoteProvider->ReleaseBlock(std::move(r.handle)), 0);
    EXPECT_TRUE(remoteProvider->Shutdown());

    UbDynamicShmemConfig localCfg;
    localCfg.localMode = UbShmemLocalMode::UbLocal;
    localCfg.unitBytes = 16 * kMiB;
    localCfg.scavengerEnabled = false;
    auto localProvider =
        CreateDynamicShmemBlockProviderWithOps(localCfg, env->BuildSdkOps(env), env->BuildHostOps(env));
    auto l = localProvider->AcquireBlock(16 * kMiB, true, false);
    ASSERT_TRUE(l.Ok());
    EXPECT_EQ(l.handle.locality, UbBlockLocality::LocalUbShmem);
    EXPECT_EQ(l.handle.hostName, "canonical-local.cluster");
    EXPECT_EQ(localProvider->ReleaseBlock(std::move(l.handle)), 0);
    EXPECT_TRUE(localProvider->Shutdown());

    // 2. SDK init failure in UbLocal must not retry initialization through remote overflow.
    auto failEnv = std::make_shared<MockUbEnv>();
    auto failSdk = failEnv->BuildSdkOps(failEnv);
    failSdk.initializeFn = [failEnv]() -> int {
        failEnv->initCalls.fetch_add(1, std::memory_order_relaxed);
        return EIO;
    };
    auto failProvider =
        CreateDynamicShmemBlockProviderWithOps(localCfg, std::move(failSdk), failEnv->BuildHostOps(failEnv));
    auto bad = failProvider->AcquireBlock(16 * kMiB, true, false);
    EXPECT_FALSE(bad.Ok());
    EXPECT_EQ(bad.status, EIO);
    EXPECT_EQ(failEnv->initCalls.load(), 1ULL);
    EXPECT_TRUE(failProvider->Shutdown());
}

TEST(UbDynamicShmemPoolTest, ExternalReclaimRetryableFailureWakesWorkerImmediatelyWithBackoff)
{
    ScopedPoolResetGuard guard;

    struct RetryableReleaseProvider final : public UbBlockProvider {
        std::mutex mapMu;
        std::unordered_map<void*, size_t> mappedSizes;
        std::atomic<int> freeAttempts{0};
        std::atomic<bool> failAll{false};
        std::atomic<bool> failOnce{true};

        ~RetryableReleaseProvider() override
        {
            std::lock_guard<std::mutex> lk(mapMu);
            for (const auto& kv : mappedSizes)
                ::munmap(kv.first, kv.second);
            mappedSizes.clear();
        }
        const char* Name() const noexcept override
        {
            return "retryable-release-mock";
        }
        uint64_t UnitBytes() const noexcept override
        {
            return 4 * kMiB;
        }
        UbBlockAcquireResult AcquireBlock(size_t bytes, bool, bool dedicated) override
        {
            UbBlockAcquireResult res;
            void* ptr = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (ptr == MAP_FAILED) {
                res.status = ENOMEM;
                return res;
            }
            {
                std::lock_guard<std::mutex> lk(mapMu);
                mappedSizes[ptr] = bytes;
            }
            res.handle.ptr = ptr;
            res.handle.bytes = bytes;
            res.handle.dedicated = dedicated;
            res.handle.locality = UbBlockLocality::RemoteUbShmem;
            return res;
        }
        int ReleaseBlock(UbBlockHandle&& handle) override
        {
            const int n = freeAttempts.fetch_add(1, std::memory_order_acq_rel) + 1;
            if (failAll.load(std::memory_order_acquire))
                return EAGAIN;
            if (failOnce.exchange(false, std::memory_order_acq_rel) && n == 1)
                return EAGAIN;
            size_t sz = 0;
            {
                std::lock_guard<std::mutex> lk(mapMu);
                auto it = mappedSizes.find(handle.ptr);
                if (it == mappedSizes.end())
                    return EINVAL;
                sz = it->second;
                mappedSizes.erase(it);
            }
            return ::munmap(handle.ptr, sz);
        }
        bool IsLocalMemoryPressured() override
        {
            return false;
        }
        bool Shutdown() override
        {
            std::lock_guard<std::mutex> lk(mapMu);
            return mappedSizes.empty();
        }
        void ForceCleanupOnProcessExit() noexcept override {}
        UbBlockProviderStats GetStats() const override
        {
            return {};
        }
        void SetHugePageEnabled(bool) override {}
    };

    auto provider = std::make_shared<RetryableReleaseProvider>();
    const std::thread::id mainTid = std::this_thread::get_id();
    std::atomic<int> workerClockTicks{0};
    RemoteLeaseTestHooks hooks;
    hooks.clockNowNsFn = [&]() -> int64_t {
        if (std::this_thread::get_id() != mainTid) {
            workerClockTicks.fetch_add(1, std::memory_order_release);
        }
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
    };
    UbDynamicShmemConfig cfg;
    cfg.unitBytes = 4 * kMiB;
    cfg.localMemSampleIntervalMs = 2000;
    cfg.localIdleMs = 60000;
    cfg.remoteIdleMs = 60000;
    cfg.scavengerEnabled = false;
    SetRemoteLeaseTestHooksForTest(std::move(hooks));
    SetUbDynamicShmemConfigForTest(cfg);
    SetUbBlockProviderForTest(provider);
    ScopeExit stopWorkerBeforeLocalsDie([&]() {
        provider->failAll.store(false, std::memory_order_release);
        ResetRemoteLeasePoolForTest();
    });
    ConfigureOrdinaryRemoteAllocator(16 * kMiB);
    ConfigureRemoteLeaseIdleTimeoutMs(60000);

    // Synchronization point: confirm the worker has completed its initial cycle and parked on wake.wait_for(1s).
    ASSERT_TRUE(WaitUntil([&]() { return workerClockTicks.load(std::memory_order_acquire) >= 1; }, 2000));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    {
        auto blk = AcquireOrdinaryLease(4 * kMiB);
        ASSERT_NE(blk, nullptr);
    }

    // External thread hits RetryableFailed once -> worker wakes immediately (well under the 1s poll interval).
    const auto t0 = std::chrono::steady_clock::now();
    ClearIdleRemoteSpill();
    ASSERT_TRUE(WaitUntil(
        [&]() {
            auto st = GetRemoteLeaseStats();
            return st.borrowedBytes == 0ULL && st.quarantineLeaseCount == 0ULL;
        },
        1000));
    const auto elapsedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    EXPECT_LT(elapsedMs, 800);
    EXPECT_EQ(provider->freeAttempts.load(), 2);

    // Persistent RetryableFailed must NOT spin the worker in a busy loop.
    provider->freeAttempts.store(0, std::memory_order_release);
    provider->failAll.store(true, std::memory_order_release);
    {
        auto blk = AcquireOrdinaryLease(4 * kMiB);
        ASSERT_NE(blk, nullptr);
    }
    ClearIdleRemoteSpill();
    ASSERT_TRUE(WaitUntil([&]() { return provider->freeAttempts.load(std::memory_order_acquire) >= 2; }, 1000));
    const int countAfterWake = provider->freeAttempts.load(std::memory_order_acquire);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const int countAfterBackoff = provider->freeAttempts.load(std::memory_order_acquire);
    EXPECT_LE(countAfterBackoff - countAfterWake, 1);

    // Allow final cleanup so Shutdown converges cleanly without restarting worker.
    provider->failAll.store(false, std::memory_order_release);
    EXPECT_TRUE(FinalizeRemoteMemory());
}
} // namespace
} // namespace omniruntime::mem::test
