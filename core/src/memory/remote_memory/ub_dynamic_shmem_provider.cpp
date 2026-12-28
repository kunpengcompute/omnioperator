#include "ub_dynamic_shmem_provider.h"
#include "remote_spill_memory.h"

#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <utility>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <sys/sysctl.h>
#endif

#ifdef ENABLE_REMOTE_MEMORY
#include "ub_sdk.h"
#endif

namespace omniruntime::mem {
namespace {

constexpr uint32_t kDefaultShmemUnixMode = 0600U;
constexpr size_t kMaxRemoteCandidatesToTry = 4;
constexpr int kMaxAlreadyExistRetries = 3;
constexpr size_t kMaxPendingDeallocQueueSize = 4096;
constexpr uint64_t kMaxForegroundScavengerDeallocs = 16;
constexpr uint64_t kMaxBackgroundScavengerDeallocs = 64;
constexpr uint64_t kMinLocalMemSampleIntervalMs = 100;
constexpr uint64_t kMinScavengerIntervalMs = 1000;
#ifdef ENABLE_REMOTE_MEMORY
constexpr uint32_t kMaxListLookupCap = 65536;
#endif

template <typename Fn>
struct ScopeGuard {
    Fn fn;
    ~ScopeGuard()
    {
        fn();
    }
};
template <typename Fn>
ScopeGuard<Fn> MakeScopeGuard(Fn&& fn)
{
    return {std::forward<Fn>(fn)};
}

uint64_t GetSystemPmdAlignmentBytes() noexcept
{
    return (::sysconf(_SC_PAGESIZE) == 65536L) ? (512ULL << 20) : (2ULL << 20);
}

const char* LocalModeToString(UbShmemLocalMode mode) noexcept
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

const char* CacheModeToString(UbShmemCacheMode mode) noexcept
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

std::string_view TrimAsciiView(std::string_view raw) noexcept
{
    size_t start = 0;
    while (start < raw.size() && std::isspace(static_cast<unsigned char>(raw[start])))
        ++start;
    size_t end = raw.size();
    while (end > start && std::isspace(static_cast<unsigned char>(raw[end - 1])))
        --end;
    return raw.substr(start, end - start);
}

std::string ToLowerTrimmed(std::string_view raw)
{
    const auto trimmed = TrimAsciiView(raw);
    std::string out(trimmed);
    for (char& ch : out)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

bool ParseUint64Strict(std::string_view raw, uint64_t& out) noexcept
{
    auto trimmed = TrimAsciiView(raw);
    if (!trimmed.empty() && trimmed.front() == '+')
        trimmed.remove_prefix(1);
    if (trimmed.empty() || trimmed.front() < '0' || trimmed.front() > '9')
        return false;
    uint64_t parsed = 0;
    const auto res = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), parsed, 10);
    if (res.ec != std::errc{} || res.ptr != trimmed.data() + trimmed.size())
        return false;
    out = parsed;
    return true;
}

bool ParseBoolEnvWithWarn(const char* envName, const char* raw, bool defaultValue)
{
    if (raw == nullptr)
        return defaultValue;
    const std::string lower = ToLowerTrimmed(raw);
    if (lower == "1" || lower == "true" || lower == "on" || lower == "yes")
        return true;
    if (lower == "0" || lower == "false" || lower == "off" || lower == "no")
        return false;
    std::fprintf(stderr, "[OmniUbDynShmem] WARN: ignoring invalid boolean env %s='%s', keeping default=%s\n", envName,
                 raw, defaultValue ? "true" : "false");
    return defaultValue;
}

uint64_t SaturatingSub(uint64_t a, uint64_t b) noexcept
{
    return (a > b) ? (a - b) : 0ULL;
}

uint64_t AlignUpChecked(uint64_t value, uint64_t alignment, bool& overflow) noexcept
{
    if (alignment == 0) {
        overflow = true;
        return 0;
    }
    const uint64_t rem = value % alignment;
    if (rem == 0) {
        overflow = false;
        return value;
    }
    const uint64_t add = alignment - rem;
    overflow = (value > std::numeric_limits<uint64_t>::max() - add);
    return overflow ? 0 : (value + add);
}

uint64_t ComputeReserveBytes(uint64_t totalBytes, uint32_t reservePct) noexcept
{
    if (totalBytes == 0 || reservePct == 0)
        return 0;
    if (reservePct >= 100)
        return totalBytes;
    // Round up so at least reservePct% is always reserved.
    return static_cast<uint64_t>((static_cast<__uint128_t>(totalBytes) * reservePct + 99U) / 100U);
}

bool ParseHexField(const char* ptr, size_t len, uint64_t& out) noexcept
{
    uint64_t val = 0;
    for (size_t i = 0; i < len; ++i) {
        const char c = ptr[i];
        uint64_t digit = 0;
        if (c >= '0' && c <= '9')
            digit = static_cast<uint64_t>(c - '0');
        else if (c >= 'a' && c <= 'f')
            digit = static_cast<uint64_t>(10 + (c - 'a'));
        else
            return false;
        val = (val << 4) | digit;
    }
    out = val;
    return true;
}

std::string DefaultGetHostName()
{
    char buf[256] = {};
    if (::gethostname(buf, sizeof(buf) - 1) == 0) {
        buf[sizeof(buf) - 1] = '\0';
        return std::string(buf);
    }
    return "localhost";
}

uint64_t DefaultGetPidNamespaceInode()
{
#if defined(__linux__)
    struct stat st {};
    if (::stat("/proc/self/ns/pid", &st) == 0) {
        return static_cast<uint64_t>(st.st_ino);
    }
#endif
    return 1ULL;
}

uint32_t DefaultGetSelfPid()
{
    return static_cast<uint32_t>(::getpid());
}

UbProcessProbe DefaultProbeProcess(uint32_t pid)
{
    UbProcessProbe result{};
    if (pid == 0) {
        result.state = UbProcessState::Dead;
        return result;
    }

#if defined(__linux__)
    std::string statPath = "/proc/" + std::to_string(pid) + "/stat";
    std::ifstream ifs(statPath);
    if (!ifs.is_open()) {
        const int savedErr = errno;
        if (savedErr == ENOENT) {
            if (::kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH) {
                result.state = UbProcessState::Dead;
                return result;
            }
        }
        result.state = UbProcessState::Unknown;
        return result;
    }
    std::string line;
    std::getline(ifs, line);
    const size_t rparen = line.rfind(')');
    if (rparen == std::string::npos || rparen + 2 >= line.size()) {
        result.state = UbProcessState::Unknown;
        return result;
    }
    // Field 3 (state) starts right after ") ". Field 22 (starttime) is index 19 (0-based) after ") ".
    std::istringstream iss(line.substr(rparen + 2));
    std::string token;
    for (int idx = 0; idx <= 19; ++idx) {
        if (!(iss >> token))
            return result;
    }
    uint64_t parsedStart = 0;
    if (!ParseUint64Strict(token, parsedStart))
        return result;
    return {UbProcessState::Alive, parsedStart};
#elif defined(__APPLE__)
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, static_cast<int>(pid)};
    struct kinfo_proc kp {};
    size_t len = sizeof(kp);
    if (::sysctl(mib, 4, &kp, &len, nullptr, 0) == 0 && len > 0) {
        const uint64_t startUs = static_cast<uint64_t>(kp.kp_proc.p_starttime.tv_sec) * 1000000ULL +
                                 static_cast<uint64_t>(kp.kp_proc.p_starttime.tv_usec);
        return {UbProcessState::Alive, startUs};
    }
    if (::kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH)
        return {UbProcessState::Dead, 0};
    return result;
#else
    if (::kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH)
        return {UbProcessState::Dead, 0};
    return result;
#endif
}

int64_t DefaultMonotonicNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

uint64_t DefaultWallEpochSec()
{
    const auto sec =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    return sec > 0 ? static_cast<uint64_t>(sec) : 0ULL;
}

UbLocalMemSnapshot DefaultReadLocalMemSnapshot()
{
    UbLocalMemSnapshot snapshot{};
#if defined(__linux__)
    std::ifstream ifs("/proc/meminfo");
    if (!ifs.is_open())
        return snapshot;
    uint64_t memTotalKb = 0, memAvailKb = 0, memFreeKb = 0, buffersKb = 0, cachedKb = 0;
    bool hasTotal = false, hasAvail = false;
    std::string line;
    while (std::getline(ifs, line)) {
        std::istringstream iss(line);
        std::string key;
        uint64_t val = 0;
        if (!(iss >> key >> val))
            continue;
        if (key == "MemTotal:") {
            memTotalKb = val;
            hasTotal = true;
        } else if (key == "MemAvailable:") {
            memAvailKb = val;
            hasAvail = true;
        } else if (key == "MemFree:")
            memFreeKb = val;
        else if (key == "Buffers:")
            buffersKb = val;
        else if (key == "Cached:")
            cachedKb = val;
    }
    if (!hasTotal || memTotalKb == 0)
        return snapshot;
    snapshot.totalBytes = memTotalKb * 1024ULL;
    snapshot.availableBytes =
        std::min<uint64_t>(snapshot.totalBytes, (hasAvail ? memAvailKb : (memFreeKb + buffersKb + cachedKb)) * 1024ULL);
    snapshot.hostTotalBytes = snapshot.totalBytes;
    snapshot.hostAvailableBytes = snapshot.availableBytes;
    snapshot.valid = true;
    return snapshot;
#elif defined(__APPLE__)
    uint64_t totalBytes = 0;
    size_t len = sizeof(totalBytes);
    if (::sysctlbyname("hw.memsize", &totalBytes, &len, nullptr, 0) != 0 || totalBytes == 0) {
        return snapshot;
    }
    snapshot.totalBytes = totalBytes;
    vm_size_t pageSize = 4096;
    mach_port_t hostPort = ::mach_host_self();
    ::host_page_size(hostPort, &pageSize);
    vm_statistics64_data_t vmStat{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    if (::host_statistics64(hostPort, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vmStat), &count) ==
        KERN_SUCCESS) {
        uint64_t availPages = static_cast<uint64_t>(vmStat.free_count) + static_cast<uint64_t>(vmStat.inactive_count) +
                              static_cast<uint64_t>(vmStat.speculative_count);
        snapshot.availableBytes = std::min(totalBytes, availPages * static_cast<uint64_t>(pageSize));
    } else {
        snapshot.availableBytes = totalBytes / 2;
    }
    snapshot.hostTotalBytes = snapshot.totalBytes;
    snapshot.hostAvailableBytes = snapshot.availableBytes;
    snapshot.valid = true;
    return snapshot;
#else
    return snapshot;
#endif
}

bool DefaultReadUbFeatureCc(bool& outCcSupported)
{
    std::ifstream ifs("/sys/bus/ub/ub_feature");
    std::string raw;
    return ifs.is_open() && std::getline(ifs, raw) && ParseUbFeatureCcHex(raw, outCcSupported);
}

uint64_t DefaultRandomU64()
{
    static std::atomic<uint64_t> sequence{0};
    thread_local std::mt19937_64 engine(
        (static_cast<uint64_t>(::getpid()) << 32) ^
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) ^
        sequence.fetch_add(1, std::memory_order_relaxed));
    return engine();
}

void ExecuteNonCacheMemoryBarrier() noexcept
{
#if defined(__aarch64__)
    asm volatile("dsb sy" ::: "memory");
#else
    std::atomic_thread_fence(std::memory_order_seq_cst);
#endif
}

#ifdef ENABLE_REMOTE_MEMORY
void DefaultUbSdkStderrLogger(int level, const char* msg)
{
    // Forward warning/error/critical ubs-mem messages to stderr so stdout is never polluted.
    if (level >= 2 && msg != nullptr) {
        std::fprintf(stderr, "[ubs-mem][L%d] %s\n", level, msg);
    }
}
#endif

struct ProcessExitProviderRegistry {
    std::mutex mutex;
    std::vector<std::weak_ptr<DynamicShmemBlockProvider>> providers;
};

ProcessExitProviderRegistry& GetProviderExitRegistry()
{
    static auto* registry = new ProcessExitProviderRegistry();
    return *registry;
}

void CleanupAtExit() noexcept
{
    // A late registration after SDK init must win over the mmap-only handler.
    static std::atomic<bool> started{false};
    if (started.exchange(true))
        return;
    try {
        const auto deadline = std::chrono::steady_clock::now() + kUbExitDrainTimeout;
        StopRemoteWorkerForProcessExit(deadline);
        ForceCleanupAllDynamicShmemProvidersOnExit(deadline);
    } catch (...) {
        // Never unwind into the C runtime.
    }
}

void RegisterProviderForProcessExit(const std::shared_ptr<DynamicShmemBlockProvider>& provider)
{
    static struct EarlyProcessExitCleanup {
        ~EarlyProcessExitCleanup() noexcept
        {
            CleanupAtExit();
        }
    } earlyCleanup;
    (void)earlyCleanup;

    auto& reg = GetProviderExitRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    reg.providers.erase(std::remove_if(reg.providers.begin(), reg.providers.end(),
                                       [](const std::weak_ptr<DynamicShmemBlockProvider>& wp) { return wp.expired(); }),
                        reg.providers.end());
    reg.providers.emplace_back(provider);
}

} // namespace

uint64_t SaturatingAdd(uint64_t a, uint64_t b) noexcept
{
    if (b > std::numeric_limits<uint64_t>::max() - a) {
        return std::numeric_limits<uint64_t>::max();
    }
    return a + b;
}

uint64_t ComputeFloorRatioBytes(uint64_t totalBytes, uint32_t ratioPct) noexcept
{
    if (totalBytes == 0 || ratioPct == 0) {
        return 0;
    }
    if (ratioPct >= 100) {
        return totalBytes;
    }
    return static_cast<uint64_t>((static_cast<__uint128_t>(totalBytes) * ratioPct) / 100U);
}

bool ParseUbFeatureCcHex(const std::string& raw, bool& outCcSupported) noexcept
{
    const auto trimmed = TrimAsciiView(raw);
    if (trimmed.empty() || trimmed.front() == '-' || trimmed.front() == '+')
        return false;
    auto hex = trimmed;
    if (hex.size() >= 2 && hex[0] == '0' && (hex[1] == 'x' || hex[1] == 'X')) {
        hex.remove_prefix(2);
    }
    if (hex.empty())
        return false;
    uint64_t flags = 0;
    const auto res = std::from_chars(hex.data(), hex.data() + hex.size(), flags, 16);
    if (res.ec != std::errc{} || res.ptr != hex.data() + hex.size())
        return false;
    // Per ubs-mem design_snoop_cache_mode_validation.md: Bit3 == 1 means BIOS snoop off -> CC supported.
    outCcSupported = ((flags & (1ULL << 3)) != 0ULL);
    return true;
}

bool UbHostNamesMatch(const std::string& a, const std::string& b) noexcept
{
    if (a.empty() || b.empty())
        return false;
    auto eqCi = [](std::string_view x, std::string_view y) noexcept {
        return x.size() == y.size() && std::equal(x.begin(), x.end(), y.begin(), [](char c1, char c2) {
                   return std::tolower(static_cast<unsigned char>(c1)) == std::tolower(static_cast<unsigned char>(c2));
               });
    };
    if (eqCi(a, b))
        return true;
    const std::string_view shortA = std::string_view(a).substr(0, a.find('.'));
    const std::string_view shortB = std::string_view(b).substr(0, b.find('.'));
    return !shortA.empty() && eqCi(shortA, shortB);
}

uint32_t ComputeDynamicShmemHostHash24(const std::string& hostName) noexcept
{
    // Stable 64-bit FNV-1a hash folded to low 24 bits.
    uint64_t hash = 14695981039346656037ULL;
    for (unsigned char ch : hostName) {
        hash ^= static_cast<uint64_t>(ch);
        hash *= 1099511628211ULL;
    }
    return static_cast<uint32_t>(hash & 0xFFFFFFULL);
}

std::string FormatDynamicShmemPrefix(const std::string& hostName, uint64_t pidNsInode)
{
    const uint32_t host24 = ComputeDynamicShmemHostHash24(hostName);
    const uint32_t pidNs24 = static_cast<uint32_t>(pidNsInode & 0xFFFFFFULL);
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "u1-%06x%06x-", host24, pidNs24);
    return std::string(buf);
}

std::string FormatDynamicShmemName(const std::string& hostName, uint64_t pidNsInode, uint32_t pid, uint64_t startTime,
                                   uint64_t epochSec, uint16_t seq)
{
    const uint32_t host24 = ComputeDynamicShmemHostHash24(hostName);
    const uint32_t pidNs24 = static_cast<uint32_t>(pidNsInode & 0xFFFFFFULL);
    const uint32_t pid24 = static_cast<uint32_t>(pid & 0xFFFFFFU);
    const uint32_t start32 = static_cast<uint32_t>(startTime & 0xFFFFFFFFULL);
    const uint32_t epoch32 = static_cast<uint32_t>(epochSec & 0xFFFFFFFFULL);
    char buf[64] = {};
    std::snprintf(buf, sizeof(buf), "u1-%06x%06x-%06x%08x%08x%04x", host24, pidNs24, pid24, start32, epoch32,
                  static_cast<unsigned int>(seq));
    return std::string(buf);
}

bool ParseDynamicShmemName(const std::string& name, ParsedDynamicShmemName& out) noexcept
{
    if (name.size() != kUbDynShmemFixedNameLen || name[0] != 'u' || name[1] != '1' || name[2] != '-' ||
        name[15] != '-') {
        return false;
    }
    uint64_t host24 = 0, pidNs24 = 0, pid = 0, start32 = 0, epoch32 = 0, seq16 = 0;
    if (!ParseHexField(name.data() + 3, 6, host24) || !ParseHexField(name.data() + 9, 6, pidNs24) ||
        !ParseHexField(name.data() + 16, 6, pid) || !ParseHexField(name.data() + 22, 8, start32) ||
        !ParseHexField(name.data() + 30, 8, epoch32) || !ParseHexField(name.data() + 38, 4, seq16)) {
        return false;
    }
    out = {static_cast<uint32_t>(host24),  static_cast<uint32_t>(pidNs24), static_cast<uint32_t>(pid),
           static_cast<uint32_t>(start32), static_cast<uint32_t>(epoch32), static_cast<uint16_t>(seq16)};
    return true;
}

UbClusterHostStat BuildClusterHostStatFromRawNuma(std::string hostName, const UbRawNumaStat* numas, size_t numaCount)
{
    UbClusterHostStat stat{};
    stat.hostName = std::move(hostName);
    stat.healthy = !stat.hostName.empty();
    auto recordSlotId = [&](uint32_t sid) {
        if (sid == std::numeric_limits<uint32_t>::max())
            return;
        if (!stat.hasSlotId) {
            stat.slotId = sid;
            stat.hasSlotId = true;
        }
        if (!stat.MatchesSlotId(sid)) {
            stat.slotIds.push_back(sid);
        }
    };
    const auto wouldOverflow = [](uint64_t acc, uint64_t add) {
        return add > std::numeric_limits<uint64_t>::max() - acc;
    };
    for (size_t j = 0; j < numaCount; ++j) {
        const auto& numa = numas[j];
        // Collect NUMA slot identity independently of memTotal == 0 so a local host
        // whose localNid appears on a zero-capacity NUMA entry is still identified.
        recordSlotId(numa.slotId);
        if (numa.memTotal == 0 || stat.statsInvalid) {
            continue;
        }
        if (numa.memFree > numa.memTotal || numa.memLendRatio > 100U) {
            stat.statsInvalid = true;
            continue;
        }
        if (wouldOverflow(stat.totalBytes, numa.memTotal) || wouldOverflow(stat.freeBytes, numa.memFree) ||
            wouldOverflow(stat.borrowBytes, numa.memBorrow) || wouldOverflow(stat.lendBytes, numa.memLend)) {
            stat.statsInvalid = true;
            continue;
        }
        stat.totalBytes += numa.memTotal;
        stat.freeBytes += numa.memFree;
        stat.borrowBytes += numa.memBorrow;
        stat.lendBytes += numa.memLend;
        const uint64_t numaLendCap = ComputeFloorRatioBytes(numa.memTotal, numa.memLendRatio);
        const uint64_t numaLendRemain = SaturatingSub(numaLendCap, numa.memLend);
        stat.lendableBytes = SaturatingAdd(stat.lendableBytes, std::min(numa.memFree, numaLendRemain));
        stat.hasLendableCap = true;
    }
    if (stat.statsInvalid) {
        stat.hasLendableCap = false;
        stat.lendableBytes = 0;
    }
    return stat;
}

UbDynamicShmemSdkOps MakeDefaultUbDynamicShmemSdkOps()
{
    UbDynamicShmemSdkOps ops{};
#ifdef ENABLE_REMOTE_MEMORY
    ops.initializeFn = []() -> int {
        (void)detail::UbSdk().set_extern_logger(&DefaultUbSdkStderrLogger);
        ubsmem_options_t opts{};
        int rc = detail::UbSdk().init_attributes(&opts);
        if (rc != UBSM_OK) {
            return rc;
        }
        return detail::UbSdk().initialize(&opts);
    };
    ops.finalizeFn = []() -> int {
        return detail::UbSdk().finalize();
    };
    ops.queryLocalNidFn = [](uint32_t& outLocalNid) -> int {
        uint32_t nid = UINT32_MAX;
        int rc = detail::UbSdk().local_nid_query(&nid);
        if (rc == UBSM_OK) {
            outLocalNid = nid;
        }
        return rc;
    };
    ops.lookupClusterStatsFn = [](std::vector<UbClusterHostStat>& outHosts) -> int {
        outHosts.clear();
        ubsmem_cluster_info_t info{};
        int rc = detail::UbSdk().lookup_cluster_statistic(&info);
        if (rc != UBSM_OK) {
            return rc;
        }
        const int hostCount = std::min(std::max(info.host_num, 0), MAX_HOST_NUM);
        outHosts.reserve(static_cast<size_t>(hostCount));
        for (int i = 0; i < hostCount; ++i) {
            const auto& src = info.host[i];
            const int numaCount = std::min(std::max(src.numa_num, 0), MAX_NUMA_NUM);
            UbRawNumaStat rawNumas[MAX_NUMA_NUM]{};
            for (int j = 0; j < numaCount; ++j) {
                rawNumas[j] = UbRawNumaStat{src.numa[j].slot_id,    src.numa[j].mem_total, src.numa[j].mem_free,
                                            src.numa[j].mem_borrow, src.numa[j].mem_lend,  src.numa[j].mem_lend_ratio};
            }
            UbClusterHostStat stat = BuildClusterHostStatFromRawNuma(
                std::string(src.host_name, strnlen(src.host_name, MAX_HOST_NAME_DESC_LENGTH)), rawNumas,
                static_cast<size_t>(numaCount));
            if (!stat.hostName.empty()) {
                outHosts.push_back(std::move(stat));
            }
        }
        return UBSM_OK;
    };
    ops.allocateWithProviderFn = [](const std::string& providerHost, const std::string& name, size_t size,
                                    uint32_t mode, uint64_t flags) -> int {
#if defined(__ELF__) && defined(__GNUC__)
        if (!detail::UbSdk().shmem_allocate_with_provider)
            return ENOTSUP;
#endif
        if (providerHost.empty() || providerHost.size() >= MAX_HOST_NAME_DESC_LENGTH || name.empty() ||
            name.size() >= MAX_SHM_NAME_LENGTH) {
            return UBSM_ERR_PARAM_INVALID;
        }
        ubs_mem_provider_t provider{};
        std::memcpy(provider.host_name, providerHost.data(), providerHost.size());
        provider.host_name[providerHost.size()] = '\0';
        // Explicitly set unspecified topology IDs to UINT32_MAX per ubs_mem.h contract.
        provider.socket_id = UINT32_MAX;
        provider.numa_id = UINT32_MAX;
        provider.port_id = UINT32_MAX;
        return detail::UbSdk().shmem_allocate_with_provider(&provider, name.c_str(), size, static_cast<mode_t>(mode),
                                                            flags);
    };
    ops.mapFn = [](const std::string& name, size_t size, int prot, int mapFlags, void** outPtr) -> int {
        return detail::UbSdk().shmem_map(nullptr, size, prot, mapFlags, name.c_str(), 0, outPtr);
    };
    ops.setOwnershipFn = [](const std::string& name, void* ptr, size_t size, int prot) -> int {
        return detail::UbSdk().shmem_set_ownership(name.c_str(), ptr, size, prot);
    };
    ops.unmapFn = [](void* ptr, size_t size) -> int {
        return detail::UbSdk().shmem_unmap(ptr, size);
    };
    ops.deallocateFn = [](const std::string& name) -> int {
        return detail::UbSdk().shmem_deallocate(name.c_str());
    };
    ops.listLookupFn = [](const std::string& prefix, std::vector<UbShmemObjectDesc>& outList) -> int {
        outList.clear();
#if defined(__ELF__) && defined(__GNUC__)
        if (!detail::UbSdk().shmem_list_lookup)
            return ENOTSUP;
#endif
        uint32_t cap = 256;
        std::vector<ubsmem_shmem_desc_t> buf(cap);
        uint32_t count = cap;
        int rc = detail::UbSdk().shmem_list_lookup(prefix.c_str(), buf.data(), &count);
        if (rc == UBSM_ERR_PARAM_INVALID && count > cap) {
            cap = std::min(count, kMaxListLookupCap);
            buf.resize(cap);
            count = cap;
            rc = detail::UbSdk().shmem_list_lookup(prefix.c_str(), buf.data(), &count);
        }
        if (rc == UBSM_ERR_NOT_FOUND) {
            return UBSM_OK;
        }
        if (rc != UBSM_OK) {
            return rc;
        }
        const uint32_t actual = std::min(count, static_cast<uint32_t>(buf.size()));
        outList.reserve(actual);
        for (uint32_t i = 0; i < actual; ++i) {
            UbShmemObjectDesc desc{};
            desc.name = std::string(buf[i].name, strnlen(buf[i].name, MAX_SHM_NAME_LENGTH));
            desc.size = buf[i].size;
            outList.push_back(std::move(desc));
        }
        return UBSM_OK;
    };
#else
    ops.initializeFn = []() {
        return ENOTSUP;
    };
    ops.finalizeFn = []() {
        return 0;
    };
    ops.queryLocalNidFn = [](uint32_t&) {
        return ENOTSUP;
    };
    ops.lookupClusterStatsFn = [](std::vector<UbClusterHostStat>& outHosts) {
        outHosts.clear();
        return ENOTSUP;
    };
    ops.allocateWithProviderFn = [](const std::string&, const std::string&, size_t, uint32_t, uint64_t) {
        return ENOTSUP;
    };
    ops.mapFn = [](const std::string&, size_t, int, int, void** outPtr) {
        if (outPtr != nullptr)
            *outPtr = nullptr;
        return ENOTSUP;
    };
    ops.setOwnershipFn = [](const std::string&, void*, size_t, int) {
        return ENOTSUP;
    };
    ops.unmapFn = [](void*, size_t) {
        return ENOTSUP;
    };
    ops.deallocateFn = [](const std::string&) {
        return ENOTSUP;
    };
    ops.listLookupFn = [](const std::string&, std::vector<UbShmemObjectDesc>& outList) {
        outList.clear();
        return ENOTSUP;
    };
#endif
    ops.hasSharedMemoryObjectsFn = &HasSharedMemoryObjects;
    ops.useProcessSdkCoordinator = true;
    return ops;
}

UbDynamicShmemHostOps MakeDefaultUbDynamicShmemHostOps()
{
    UbDynamicShmemHostOps ops{};
    ops.getHostNameFn = &DefaultGetHostName;
    ops.getPidNamespaceInodeFn = &DefaultGetPidNamespaceInode;
    ops.getSelfPidFn = &DefaultGetSelfPid;
    ops.probeProcessFn = &DefaultProbeProcess;
    ops.monotonicNowMsFn = &DefaultMonotonicNowMs;
    ops.wallEpochSecFn = &DefaultWallEpochSec;
    ops.readLocalMemSnapshotFn = &DefaultReadLocalMemSnapshot;
    ops.readUbFeatureCcFn = &DefaultReadUbFeatureCc;
    ops.randomU64Fn = &DefaultRandomU64;
    return ops;
}

UbBlockBackendMode LoadUbBlockBackendModeFromEnv(bool /*taskPool*/)
{
    const char* raw = std::getenv("OMNI_UB_BLOCK_BACKEND");
    const auto val = raw ? ToLowerTrimmed(raw) : std::string{};
    if (val.empty() || val == "dynamic_shmem") {
        return UbBlockBackendMode::DynamicShmem;
    }
    if (val == "lease") {
        throw std::invalid_argument("OMNI_UB_BLOCK_BACKEND=lease is no longer supported; use dynamic_shmem");
    }
    throw std::invalid_argument("Invalid OMNI_UB_BLOCK_BACKEND='" + std::string(raw) +
                                "'; only dynamic_shmem is supported");
}

UbDynamicShmemConfig LoadUbDynamicShmemConfigFromEnv()
{
    UbDynamicShmemConfig cfg{};

    if (const char* raw = std::getenv("OMNI_UB_SHMEM_LOCAL_MODE")) {
        const std::string val = ToLowerTrimmed(raw);
        if (val == "os_mmap") {
            std::fprintf(stderr, "[OmniUbDynShmem] WARN: OMNI_UB_SHMEM_LOCAL_MODE=os_mmap is disabled; "
                                 "falling back to ub_local\n");
            cfg.localMode = UbShmemLocalMode::UbLocal;
        } else if (val == "ub_local") {
            cfg.localMode = UbShmemLocalMode::UbLocal;
        } else if (val == "remote_only") {
            cfg.localMode = UbShmemLocalMode::RemoteOnly;
        } else if (!val.empty()) {
            std::fprintf(stderr,
                         "[OmniUbDynShmem] WARN: invalid OMNI_UB_SHMEM_LOCAL_MODE='%s', keeping default=ub_local\n",
                         raw);
        }
    }

    auto parseUintEnv = [](const char* name, uint64_t& out) -> bool {
        const char* raw = std::getenv(name);
        if (raw == nullptr)
            return false;
        if (ParseUint64Strict(raw, out))
            return true;
        std::fprintf(stderr, "[OmniUbDynShmem] WARN: ignoring invalid uint env %s='%s'\n", name, raw);
        return false;
    };
    auto parseMaxUint = [&](const char* name, uint32_t& dst, uint64_t maxVal) {
        uint64_t parsed = 0;
        if (!parseUintEnv(name, parsed))
            return;
        if (parsed > maxVal) {
            std::fprintf(stderr, "[OmniUbDynShmem] WARN: clamping %s=%llu to %llu\n", name,
                         static_cast<unsigned long long>(parsed), static_cast<unsigned long long>(maxVal));
            parsed = maxVal;
        }
        dst = static_cast<uint32_t>(parsed);
    };
    auto parseMinUint = [&](const char* name, uint64_t& dst, uint64_t minVal) {
        uint64_t parsed = 0;
        if (!parseUintEnv(name, parsed))
            return;
        if (parsed < minVal) {
            std::fprintf(stderr, "[OmniUbDynShmem] WARN: clamping %s=%llu to %llu\n", name,
                         static_cast<unsigned long long>(parsed), static_cast<unsigned long long>(minVal));
            parsed = minVal;
        }
        dst = parsed;
    };

    parseMaxUint("OMNI_UB_SHMEM_LOCAL_RESERVE_PCT", cfg.localReservePct, 95ULL);
    parseMaxUint("OMNI_UB_SHMEM_REMOTE_RESERVE_PCT", cfg.remoteReservePct, 95ULL);

    uint64_t parsed = 0;
    if (parseUintEnv("OMNI_UB_SHMEM_LOCAL_ELASTIC_MAX_MB", parsed)) {
        cfg.localElasticMaxBytes = std::min(parsed, std::numeric_limits<uint64_t>::max() >> 20) << 20;
    }

    if (parseUintEnv("OMNI_UB_SHMEM_UNIT_MB", parsed)) {
        if (parsed == 0) {
            std::fprintf(stderr, "[OmniUbDynShmem] WARN: ignoring OMNI_UB_SHMEM_UNIT_MB=0, keeping default=%llu MiB\n",
                         static_cast<unsigned long long>(cfg.unitBytes >> 20));
        } else {
            constexpr uint64_t kMaxUnitMb = 16384ULL;
            uint64_t clampedMb = parsed;
            if (clampedMb > kMaxUnitMb) {
                std::fprintf(stderr, "[OmniUbDynShmem] WARN: clamping OMNI_UB_SHMEM_UNIT_MB=%llu to %llu\n",
                             static_cast<unsigned long long>(clampedMb), static_cast<unsigned long long>(kMaxUnitMb));
                clampedMb = kMaxUnitMb;
            }
            bool overflow = false;
            const uint64_t aligned = AlignUpChecked(clampedMb << 20, kUbDynShmemMinUnitBytes, overflow);
            if (!overflow && aligned >= kUbDynShmemMinUnitBytes) {
                if ((aligned >> 20) != clampedMb) {
                    std::fprintf(
                        stderr,
                        "[OmniUbDynShmem] WARN: rounding OMNI_UB_SHMEM_UNIT_MB=%llu up to 4 MiB multiple (%llu MiB)\n",
                        static_cast<unsigned long long>(clampedMb), static_cast<unsigned long long>(aligned >> 20));
                }
                cfg.unitBytes = aligned;
                cfg.unitBytesExplicit = true;
            }
        }
    }

    const std::pair<const char*, uint64_t*> directUints[] = {
        {"OMNI_UB_SHMEM_REMOTE_IDLE_MS", &cfg.remoteIdleMs},
        {"OMNI_UB_SHMEM_LOCAL_IDLE_MS", &cfg.localIdleMs},
        {"OMNI_UB_SHMEM_LOCAL_HOT_KEEP", &cfg.localHotKeepBlocks},
        {"OMNI_UB_SHMEM_PRESSURED_LOCAL_HOT_KEEP", &cfg.pressuredLocalHotKeepBlocks},
        {"OMNI_UB_SHMEM_SCAVENGER_GRACE_SEC", &cfg.scavengerGraceSec},
        {"OMNI_UB_SHMEM_REMOTE_BACKOFF_MS", &cfg.remoteFailBackoffMs},
    };
    for (const auto& [name, dst] : directUints) {
        if (parseUintEnv(name, parsed))
            *dst = parsed;
    }

    if (const char* raw = std::getenv("OMNI_UB_SHMEM_CACHE_MODE")) {
        const std::string val = ToLowerTrimmed(raw);
        if (val == "auto")
            cfg.cacheMode = UbShmemCacheMode::Auto;
        else if (val == "cc")
            cfg.cacheMode = UbShmemCacheMode::Cc;
        else if (val == "nc_cc")
            cfg.cacheMode = UbShmemCacheMode::NcCc;
        else if (val == "nc")
            cfg.cacheMode = UbShmemCacheMode::Nc;
        else if (!val.empty()) {
            std::fprintf(stderr, "[OmniUbDynShmem] WARN: invalid OMNI_UB_SHMEM_CACHE_MODE='%s', keeping default=auto\n",
                         raw);
        }
    }

    parseMinUint("OMNI_UB_SHMEM_SCAVENGER_INTERVAL_MS", cfg.scavengerIntervalMs, kMinScavengerIntervalMs);
    parseMinUint("OMNI_UB_SHMEM_LOCAL_SAMPLE_MS", cfg.localMemSampleIntervalMs, kMinLocalMemSampleIntervalMs);

    const std::pair<const char*, bool*> boolEnvs[] = {
        {"OMNI_UB_SHMEM_CC_OWNERSHIP", &cfg.ccOwnership},
        {"OMNI_UB_SHMEM_SCAVENGER", &cfg.scavengerEnabled},
        {"OMNI_UB_SHMEM_HUGEPAGE", &cfg.hugePageEnabled},
    };
    for (const auto& [name, dst] : boolEnvs) {
        *dst = ParseBoolEnvWithWarn(name, std::getenv(name), *dst);
    }
    return cfg;
}

UbDynamicShmemConfig DynamicShmemBlockProvider::SanitizeConfig(UbDynamicShmemConfig config)
{
    if (config.localMode == UbShmemLocalMode::OsMmap) {
        std::fprintf(stderr, "[OmniUbDynShmem] WARN: localMode=os_mmap is disabled; normalizing to ub_local\n");
        config.localMode = UbShmemLocalMode::UbLocal;
    }
    config.localReservePct = std::min(config.localReservePct, 95U);
    config.remoteReservePct = std::min(config.remoteReservePct, 95U);
    if (config.unitBytes < kUbDynShmemMinUnitBytes) {
        config.unitBytes = kUbDynShmemMinUnitBytes;
    } else {
        bool overflow = false;
        const uint64_t aligned = AlignUpChecked(config.unitBytes, kUbDynShmemMinUnitBytes, overflow);
        config.unitBytes = overflow ? kUbDynShmemDefaultUnitBytes : aligned;
    }
    config.localMemSampleIntervalMs = std::max(config.localMemSampleIntervalMs, kMinLocalMemSampleIntervalMs);
    config.scavengerIntervalMs = std::max(config.scavengerIntervalMs, kMinScavengerIntervalMs);
    return config;
}

DynamicShmemBlockProvider::DynamicShmemBlockProvider(UbDynamicShmemConfig config, UbDynamicShmemSdkOps sdkOps,
                                                     UbDynamicShmemHostOps hostOps)
    : config_(SanitizeConfig(config)),
      sdkOps_(std::move(sdkOps)),
      hostOps_(std::move(hostOps)),
      hugePageRequested_(config_.hugePageEnabled),
      resolvedCacheMode_(config_.cacheMode)
{
    const bool hasCustomLifecycleHooks = static_cast<bool>(sdkOps_.initializeFn) ||
                                         static_cast<bool>(sdkOps_.finalizeFn);
    auto fill = [](auto& dst, auto&& src) {
        if (!dst)
            dst = std::move(src);
    };

    UbDynamicShmemSdkOps defaultSdk = MakeDefaultUbDynamicShmemSdkOps();
    fill(sdkOps_.initializeFn, defaultSdk.initializeFn);
    fill(sdkOps_.finalizeFn, defaultSdk.finalizeFn);
    fill(sdkOps_.queryLocalNidFn, defaultSdk.queryLocalNidFn);
    fill(sdkOps_.lookupClusterStatsFn, defaultSdk.lookupClusterStatsFn);
    fill(sdkOps_.allocateWithProviderFn, defaultSdk.allocateWithProviderFn);
    fill(sdkOps_.mapFn, defaultSdk.mapFn);
    fill(sdkOps_.setOwnershipFn, defaultSdk.setOwnershipFn);
    fill(sdkOps_.unmapFn, defaultSdk.unmapFn);
    fill(sdkOps_.deallocateFn, defaultSdk.deallocateFn);
    fill(sdkOps_.listLookupFn, defaultSdk.listLookupFn);
    fill(sdkOps_.hasSharedMemoryObjectsFn, defaultSdk.hasSharedMemoryObjectsFn);
    if (!hasCustomLifecycleHooks && !sdkOps_.useProcessSdkCoordinator) {
        sdkOps_.useProcessSdkCoordinator = defaultSdk.useProcessSdkCoordinator;
    }

    UbDynamicShmemHostOps defaultHost = MakeDefaultUbDynamicShmemHostOps();
    fill(hostOps_.getHostNameFn, defaultHost.getHostNameFn);
    fill(hostOps_.getPidNamespaceInodeFn, defaultHost.getPidNamespaceInodeFn);
    fill(hostOps_.getSelfPidFn, defaultHost.getSelfPidFn);
    fill(hostOps_.probeProcessFn, defaultHost.probeProcessFn);
    fill(hostOps_.monotonicNowMsFn, defaultHost.monotonicNowMsFn);
    fill(hostOps_.wallEpochSecFn, defaultHost.wallEpochSecFn);
    fill(hostOps_.readLocalMemSnapshotFn, defaultHost.readLocalMemSnapshotFn);
    fill(hostOps_.readUbFeatureCcFn, defaultHost.readUbFeatureCcFn);
    fill(hostOps_.randomU64Fn, defaultHost.randomU64Fn);

    stats_.hugePageActive = hugePageRequested_;
    stats_.resolvedCacheMode = resolvedCacheMode_;

    static std::once_flag configLogOnce;
    std::call_once(configLogOnce, [this]() {
        std::fprintf(stderr,
                     "[OmniUbDynShmem] initialized: localMode=%s unitMiB=%llu localReservePct=%u remoteReservePct=%u "
                     "localElasticMaxMiB=%llu cacheMode=%s ccOwnership=%s scavenger=%s hugePage=%s\n",
                     LocalModeToString(config_.localMode), static_cast<unsigned long long>(config_.unitBytes >> 20),
                     config_.localReservePct, config_.remoteReservePct,
                     static_cast<unsigned long long>(config_.localElasticMaxBytes >> 20),
                     CacheModeToString(config_.cacheMode), config_.ccOwnership ? "on" : "off",
                     config_.scavengerEnabled ? "on" : "off", config_.hugePageEnabled ? "on" : "off");
    });
}

DynamicShmemBlockProvider::~DynamicShmemBlockProvider()
{
    ForceCleanupOnProcessExit();
    if (sdkOps_.useProcessSdkCoordinator && sdkInitState_ == SdkInitState::Initialized) {
        DropProcessUbSdkUser();
    }
}

std::shared_ptr<DynamicShmemBlockProvider> DynamicShmemBlockProvider::Create(const UbDynamicShmemConfig& config,
                                                                             UbDynamicShmemSdkOps sdkOps,
                                                                             UbDynamicShmemHostOps hostOps)
{
    auto provider = std::make_shared<DynamicShmemBlockProvider>(config, std::move(sdkOps), std::move(hostOps));
    RegisterProviderForProcessExit(provider);
    return provider;
}

DynamicShmemBlockProvider::ProcessIdentity DynamicShmemBlockProvider::EnsureProcessIdentity()
{
    const uint32_t currentPid = hostOps_.getSelfPidFn();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (identity_.initialized && identity_.pid == currentPid) {
            return identity_;
        }
    }

    // Perform OS queries completely outside mutex_.
    ProcessIdentity fresh{};
    fresh.hostName = hostOps_.getHostNameFn();
    fresh.host24 = ComputeDynamicShmemHostHash24(fresh.hostName);
    fresh.pidNsInode = hostOps_.getPidNamespaceInodeFn();
    fresh.pidNs24 = static_cast<uint32_t>(fresh.pidNsInode & 0xFFFFFFULL);
    fresh.pid = currentPid;
    const UbProcessProbe selfProbe = hostOps_.probeProcessFn(currentPid);
    fresh.startTime = (selfProbe.state == UbProcessState::Alive) ? selfProbe.startTime : 0ULL;
    fresh.prefix = FormatDynamicShmemPrefix(fresh.hostName, fresh.pidNsInode);
    fresh.initialized = true;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        identity_ = fresh;
    }
    return fresh;
}

std::string DynamicShmemBlockProvider::BuildObjectPrefix() const
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (identity_.initialized) {
            return identity_.prefix;
        }
    }
    return FormatDynamicShmemPrefix(hostOps_.getHostNameFn(), hostOps_.getPidNamespaceInodeFn());
}

uint64_t DynamicShmemBlockProvider::LocalAllocatedSinceSampleLocked() const noexcept
{
    // Reserve all new, in-flight, and pending local allocations with saturating additions.
    uint64_t total = SaturatingAdd(localAllocPrevGenBytes_, localAllocCurrentGenBytes_);
    total = SaturatingAdd(total, inFlightLocalBytes_);
    total = SaturatingAdd(total, pendingLocalBytes_);
    return total;
}

DynamicShmemBlockProvider::HostHeadroom DynamicShmemBlockProvider::GetHostHeadroomLocked() const noexcept
{
    const auto& snapshot = cachedMemSnapshot_;
    const bool hasHost = snapshot.hostTotalBytes != 0;
    const uint64_t total = hasHost ? snapshot.hostTotalBytes : snapshot.totalBytes;
    if (!snapshot.valid || total == 0)
        return {false, true, 0};
    const uint64_t available = hasHost ? snapshot.hostAvailableBytes : snapshot.availableBytes;
    const uint64_t left = SaturatingSub(available, LocalAllocatedSinceSampleLocked());
    const uint64_t reserve = ComputeReserveBytes(total, config_.localReservePct);
    // A request can exceed headroom even when the host is still above its reserve.
    return {true, left < reserve, SaturatingSub(left, reserve)};
}

bool DynamicShmemBlockProvider::FitsLocalElasticCapLocked(size_t bytes) const noexcept
{
    // The per-provider cap includes the full mapping, even pages already charged by the OS.
    uint64_t used = SaturatingAdd(stats_.activeLocalUbShmemBytes, inFlightLocalBytes_);
    used = SaturatingAdd(used, pendingLocalBytes_);
    return bytes <= config_.localElasticMaxBytes && used <= config_.localElasticMaxBytes - bytes;
}

void DynamicShmemBlockProvider::DeductLocalSampleAllocLocked(uint64_t allocSampleGen, size_t bytes) noexcept
{
    if (allocSampleGen == memSampleGen_) {
        localAllocCurrentGenBytes_ = SaturatingSub(localAllocCurrentGenBytes_, bytes);
    } else if (memSampleInFlight_ && allocSampleGen + 1ULL == memSampleGen_) {
        localAllocPrevGenBytes_ = SaturatingSub(localAllocPrevGenBytes_, bytes);
    }
}

bool DynamicShmemBlockProvider::RefreshLocalMemSnapshot()
{
    if (config_.localMode == UbShmemLocalMode::RemoteOnly) {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.localPressured = false;
        return false;
    }

    auto updatePressureLocked = [&] {
        const auto host = GetHostHeadroomLocked();
        stats_.localPressured = host.pressured;
        return stats_.localPressured;
    };

    int64_t nowMs = hostOps_.monotonicNowMsFn();
    {
        std::unique_lock<std::mutex> lock(mutex_);
        bool claimed = false;
        while (!claimed) {
            const bool cacheFresh = (lastMemSampleMs_ >= 0 &&
                                     (nowMs <= lastMemSampleMs_ || static_cast<uint64_t>(nowMs - lastMemSampleMs_) <
                                                                       config_.localMemSampleIntervalMs));
            if (cacheFresh || (memSampleInFlight_ && lastMemSampleMs_ >= 0)) {
                return updatePressureLocked();
            }
            if (!memSampleInFlight_) {
                memSampleInFlight_ = true;
                ++memSampleGen_;
                localAllocPrevGenBytes_ += localAllocCurrentGenBytes_;
                localAllocCurrentGenBytes_ = 0;
                claimed = true;
            } else {
                // Cold-start contention (lastMemSampleMs_ < 0): wait for the in-flight sampler instead of herding /proc.
                sdkInitCv_.wait(lock, [this]() { return !memSampleInFlight_; });
                lock.unlock();
                nowMs = hostOps_.monotonicNowMsFn();
                lock.lock();
            }
        }
    }

    bool sampleCommitted = false;
    auto sampleGuard = MakeScopeGuard([&] {
        if (sampleCommitted)
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        memSampleInFlight_ = false;
        sdkInitCv_.notify_all();
    });

    // Perform /proc/meminfo & cgroup I/O without holding mutex_.
    const UbLocalMemSnapshot snapshot = hostOps_.readLocalMemSnapshotFn();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (lastMemSampleMs_ < 0 || nowMs >= lastMemSampleMs_) {
            lastMemSampleMs_ = nowMs;
            cachedMemSnapshot_ = snapshot;
            // Discard only allocations made BEFORE this sample started; allocations made during
            // /proc I/O live in localAllocCurrentGenBytes_ and remain intact.
            localAllocPrevGenBytes_ = 0;
        }
        memSampleInFlight_ = false;
        sampleCommitted = true;
        sdkInitCv_.notify_all();

        return updatePressureLocked();
    }
}

bool DynamicShmemBlockProvider::IsLocalMemoryPressured()
{
    return RefreshLocalMemSnapshot();
}

UbShmemCacheMode DynamicShmemBlockProvider::ResolveCacheModeUnlocked()
{
    if (config_.cacheMode != UbShmemCacheMode::Auto) {
        return config_.cacheMode;
    }
    bool ccSupported = true;
    if (hostOps_.readUbFeatureCcFn(ccSupported)) {
        return ccSupported ? UbShmemCacheMode::Cc : UbShmemCacheMode::NcCc;
    }
    // Conservative fallback when sysfs node is unavailable (can auto-flip on 6025).
    return UbShmemCacheMode::Cc;
}

int DynamicShmemBlockProvider::EnsureUbSdkInitializedAndEnterOp(UbShmemCacheMode* outCacheMode)
{
    std::unique_lock<std::mutex> lock(mutex_);
    while (!shuttingDown_ && !draining_) {
        if (sdkInitState_ == SdkInitState::Initialized) {
            if (!sdkOps_.useProcessSdkCoordinator || IsProcessUbSdkInitialized()) {
                ++inFlightUbAcquires_;
                if (outCacheMode != nullptr) {
                    *outCacheMode = resolvedCacheMode_;
                }
                return 0;
            }
            // Authoritative process session was finalized externally; re-initialize cleanly.
            sdkInitState_ = SdkInitState::Uninitialized;
            stats_.ubSdkInitialized = false;
            cachedLocalProviderHost_.clear();
        }
        if (sdkInitState_ == SdkInitState::Initializing || sdkInitState_ == SdkInitState::Finalizing) {
            sdkInitCv_.wait(lock, [this]() {
                return shuttingDown_ ||
                       (sdkInitState_ != SdkInitState::Initializing && sdkInitState_ != SdkInitState::Finalizing);
            });
            continue;
        }
        // Transition Uninitialized -> Initializing and run initializeFn without holding mutex_.
        sdkInitState_ = SdkInitState::Initializing;
        lock.unlock();

        int rc = 0;
        bool calledSdk = false;
        UbShmemCacheMode detectedMode = config_.cacheMode;
        try {
            detectedMode = ResolveCacheModeUnlocked();
            if (sdkOps_.useProcessSdkCoordinator) {
                if (!AcquireProcessUbSdkInit(sdkOps_.initializeFn, &rc, &calledSdk) && rc == 0) {
                    rc = ESHUTDOWN;
                }
            } else {
                rc = sdkOps_.initializeFn();
                calledSdk = (rc == 0);
            }
        } catch (...) {
            lock.lock();
            sdkInitState_ = SdkInitState::Uninitialized;
            sdkInitCv_.notify_all();
            throw;
        }
        if (rc == 0) {
            // Register after the SDK has constructed its process-local metadata so LIFO
            // static destruction drains active providers before SDK exit handlers run.
            static struct PostSdkProcessExitCleanup {
                ~PostSdkProcessExitCleanup() noexcept
                {
                    CleanupAtExit();
                }
            } postSdkCleanup;
            (void)postSdkCleanup;
        }

        lock.lock();
        if (rc == 0) {
            sdkInitState_ = SdkInitState::Initialized;
            resolvedCacheMode_ = detectedMode;
            if (calledSdk) {
                stats_.ubSdkInitCount += 1;
            }
            stats_.ubSdkInitialized = true;
            stats_.resolvedCacheMode = detectedMode;
            if (shuttingDown_ || draining_) {
                sdkInitCv_.notify_all();
                return ESHUTDOWN;
            }
            ++inFlightUbAcquires_;
            if (outCacheMode != nullptr) {
                *outCacheMode = resolvedCacheMode_;
            }
            sdkInitCv_.notify_all();
            lock.unlock();
            std::fprintf(stderr,
                         "[OmniUbDynShmem] UB SDK ready (calledInit=%s resolvedCacheMode=%s pmdAlignMiB=%llu)\n",
                         calledSdk ? "true" : "false", CacheModeToString(detectedMode),
                         static_cast<unsigned long long>(GetSystemPmdAlignmentBytes() >> 20));
            return 0;
        }

        sdkInitState_ = SdkInitState::Uninitialized;
        sdkInitCv_.notify_all();
        lock.unlock();
        std::fprintf(stderr, "[OmniUbDynShmem] WARN: lazy ubsmem_initialize failed rc=%d\n", rc);
        return rc;
    }
    return ESHUTDOWN;
}

void DynamicShmemBlockProvider::LeaveUbAcquireOp()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (inFlightUbAcquires_ > 0) {
        --inFlightUbAcquires_;
        if (inFlightUbAcquires_ == 0) {
            sdkInitCv_.notify_all();
        }
    }
}

uint64_t DynamicShmemBlockProvider::BuildShmemCreateFlags(UbShmemCacheMode mode, bool remoteAnonymous,
                                                          bool usePmd) const noexcept
{
    uint64_t flags =
        (mode == UbShmemCacheMode::NcCc) ?
            (kUbShmemFlagOnlyImportNonCache | kUbShmemFlagWrDelayComp) :
            (mode == UbShmemCacheMode::Nc ? (kUbShmemFlagNonCache | kUbShmemFlagWrDelayComp) : kUbShmemFlagCache);
    if (remoteAnonymous)
        flags |= kUbShmemFlagMemAnonymous;
    if (usePmd)
        flags |= kUbShmemFlagMmapHugetlbPmd;
    return flags;
}

bool DynamicShmemBlockProvider::IsNonCacheForMapping(UbShmemCacheMode mode, UbBlockLocality locality) const noexcept
{
    return mode == UbShmemCacheMode::Nc ||
           (mode == UbShmemCacheMode::NcCc && locality == UbBlockLocality::RemoteUbShmem);
}

std::string DynamicShmemBlockProvider::GenerateNextObjectName(const ProcessIdentity& id)
{
    const uint64_t epochSec = hostOps_.wallEpochSecFn();
    const uint16_t seq = static_cast<uint16_t>(nameSeq_.fetch_add(1, std::memory_order_relaxed) & 0xFFFFU);
    return FormatDynamicShmemName(id.hostName, id.pidNsInode, id.pid, id.startTime, epochSec, seq);
}

// Use the existing reservation argument for both placements. The accounting
// handoff itself must not allocate, even during exception unwinding.
class DynamicShmemBlockProvider::LocalReservation {
public:
    explicit LocalReservation(DynamicShmemBlockProvider& owner) noexcept
        : owner_(owner),
          inFlight_(&owner.inFlightLocalBytes_)
    {
    }
    LocalReservation(const LocalReservation&) = delete;
    LocalReservation& operator=(const LocalReservation&) = delete;

    void ReserveLocked(size_t bytes) noexcept
    {
        bytes_ = bytes;
        *inFlight_ = SaturatingAdd(*inFlight_, bytes);
    }

    void CommitLocked() noexcept
    {
        if (committed_)
            *committed_ = SaturatingAdd(*committed_, bytes_);
        ReleaseLocked();
    }

    static bool Rollback(DynamicShmemBlockProvider& owner, BlockList& records, LocalReservation* reservation) noexcept
    {
        if (owner.ReleasePhysicalBlockUnlocked(records.front()) == 0)
            return true;
        std::lock_guard<std::mutex> lock(owner.mutex_);
        owner.DeferReleaseLocked(records);
        // A failed rollback still consumes remote capacity, including on exception unwind.
        if (reservation)
            reservation->CommitLocked();
        ++owner.stats_.releaseFailures;
        return false;
    }

    void Release() noexcept
    {
        if (bytes_ == 0)
            return;
        std::lock_guard<std::mutex> lock(owner_.mutex_);
        ReleaseLocked();
    }

    ~LocalReservation()
    {
        Release();
    }

protected:
    DynamicShmemBlockProvider& owner_;
    uint64_t* inFlight_;
    uint64_t* committed_ = nullptr;

private:
    void ReleaseLocked() noexcept
    {
        *inFlight_ = SaturatingSub(*inFlight_, bytes_);
        bytes_ = 0;
        if (!committed_ && *inFlight_ == 0)
            owner_.sdkInitCv_.notify_all();
    }

    size_t bytes_ = 0;
};

// Keep the installed provider layout unchanged. Store the two counters for
// each host in the existing map, with disjoint key tags private to this class.
class DynamicShmemBlockProvider::RemoteReservation final : public LocalReservation {
public:
    using LocalReservation::LocalReservation;
    using Ledger = std::unordered_map<std::string, uint64_t>;

    static Ledger SnapshotLocked(const DynamicShmemBlockProvider& owner)
    {
        Ledger baseline;
        for (const auto& entry : owner.inFlightRemoteBytesByHost_) {
            if (entry.first.back() == kCommitted && entry.second)
                baseline.insert(entry);
        }
        return baseline;
    }

    static uint64_t DeductedLocked(const DynamicShmemBlockProvider& owner, const std::string& hostName,
                                   const Ledger& baseline)
    {
        auto key = hostName + kCommitted;
        const auto current = owner.inFlightRemoteBytesByHost_.find(key);
        const auto before = baseline.find(key);
        const uint64_t committed = current == owner.inFlightRemoteBytesByHost_.end() ? 0 : current->second;
        // A saturated counter can no longer distinguish commits. Fail closed until shutdown.
        if (committed == std::numeric_limits<uint64_t>::max())
            return committed;
        const uint64_t delta = SaturatingSub(committed, before == baseline.end() ? 0 : before->second);
        key.back() = kInFlight;
        return SaturatingAdd(owner.GetInFlightRemoteBytesLocked(key), delta);
    }

    void ReserveLocked(const std::string& hostName, size_t bytes)
    {
        // References survive unordered_map rehash. Shutdown drains every SDK operation
        // before clearing the ledger. Do all potentially throwing work before charging.
        auto& ledger = owner_.inFlightRemoteBytesByHost_;
        auto key = hostName + kCommitted;
        const auto entry = ledger.try_emplace(key, 0);
        auto* committed = &entry.first->second;
        key.back() = kInFlight;
        try {
            inFlight_ = &ledger.try_emplace(key, 0).first->second;
        } catch (...) {
            if (entry.second) {
                key.back() = kCommitted;
                ledger.erase(key);
            }
            throw;
        }
        committed_ = committed;
        LocalReservation::ReserveLocked(bytes);
    }

private:
    static constexpr char kCommitted = 'C';
    static constexpr char kInFlight = 'I';
};

UbBlockAcquireResult DynamicShmemBlockProvider::TryAcquireUbShmemFromHost(const std::string& providerHost,
                                                                          size_t alignedBytes, UbBlockLocality locality,
                                                                          bool dedicated, UbShmemCacheMode& cacheMode,
                                                                          const ProcessIdentity& id,
                                                                          UbBlockCategory category, bool* outHostFailed,
                                                                          LocalReservation* reservation)
{
    UbBlockAcquireResult result{};
    if (outHostFailed != nullptr) {
        *outHostFailed = false;
    }
    if (providerHost.empty()) {
        result.status = EINVAL;
        result.failureReason = "empty provider host";
        return result;
    }

    const uint64_t pmdAlignBytes = GetSystemPmdAlignmentBytes();
    bool tryPmd = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tryPmd = hugePageRequested_ && !pmdFallbackTriggered_ && pmdAlignBytes != 0 &&
                 ((alignedBytes % pmdAlignBytes) == 0);
    }

    // Always attach UBSM_FLAG_MEM_ANONYMOUS as the crash-reclaim backstop for dynamic exclusive chunks.
    constexpr bool kUseAnonymous = true;

    struct AllocMapOutcome {
        int rc = -1;
        bool mapStageFailed = false;
        std::string objectName;
        void* mappedPtr = nullptr;
    };

    BlockList staged(1);
    auto& physical = staged.front();
    physical.bytes = alignedBytes;
    physical.locality = locality;
    physical.category = category;
    struct MappingGuard {
        DynamicShmemBlockProvider* self;
        BlockList& records;
        LocalReservation* remote;
        bool armed = false;
        bool Rollback() noexcept
        {
            armed = false;
            return remote ? LocalReservation::Rollback(*self, records, remote) : self->RollbackBlock(records);
        }
        ~MappingGuard()
        {
            if (armed)
                Rollback();
        }
    } shmemGuard{this, staged, locality == UbBlockLocality::RemoteUbShmem ? reservation : nullptr};
    bool cleanupPending = false;
    auto tryAllocAndMapOnce = [&](UbShmemCacheMode mode, bool usePmd) -> AllocMapOutcome {
        AllocMapOutcome out{};
        if (cleanupPending) {
            out.rc = EBUSY;
            return out;
        }
        for (int attempt = 0; attempt < kMaxAlreadyExistRetries; ++attempt) {
            out.objectName = GenerateNextObjectName(id);
            physical.objectName = out.objectName;
            physical.nonCache = IsNonCacheForMapping(mode, locality);
            const uint64_t flags = BuildShmemCreateFlags(mode, kUseAnonymous, usePmd);
            out.rc = sdkOps_.allocateWithProviderFn(providerHost, out.objectName, alignedBytes, kDefaultShmemUnixMode,
                                                    flags);
            if (out.rc != kUbShmemErrAlreadyExist) {
                break;
            }
        }
        if (out.rc != 0) {
            return out;
        }
        shmemGuard.armed = true;
        // Output arguments are unspecified on error. Never record or unmap
        // a value supplied by a failed (or throwing) SDK call.
        physical.ptr = nullptr;
        void* mapped = nullptr;
        const int mapRc = sdkOps_.mapFn(out.objectName, alignedBytes, PROT_READ | PROT_WRITE, MAP_SHARED, &mapped);
        if (mapRc != 0 || mapped == nullptr || mapped == MAP_FAILED) {
            cleanupPending = !shmemGuard.Rollback();
            out.mapStageFailed = true;
            out.rc = (mapRc != 0) ? mapRc : ENOMEM;
            return out;
        }
        physical.ptr = mapped;
        out.mappedPtr = mapped;
        out.rc = 0;
        return out;
    };

    auto latchPmdFallback = [&](const char* reason) {
        bool shouldLog = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!pmdFallbackTriggered_) {
                pmdFallbackTriggered_ = true;
                stats_.hugePageActive = false;
                shouldLog = true;
            }
        }
        if (shouldLog) {
            std::fprintf(stderr, "[OmniUbDynShmem] session PMD fallback activated (%s, host=%s)\n", reason,
                         providerHost.c_str());
        }
    };

    bool usedPmd = tryPmd;
    AllocMapOutcome outcome = tryAllocAndMapOnce(cacheMode, usedPmd);

    if (outcome.rc != 0) {
        struct FallbackStep {
            UbShmemCacheMode mode;
            bool usePmd;
            const char* pmdReason;
        };
        std::array<FallbackStep, 3> steps{};
        size_t stepCount = 0;
        const bool canAutoFlip = !outcome.mapStageFailed && outcome.rc == kUbShmemErrNotSupported &&
                                 config_.cacheMode == UbShmemCacheMode::Auto;
        if (canAutoFlip) {
            const UbShmemCacheMode altMode = (cacheMode == UbShmemCacheMode::Cc) ? UbShmemCacheMode::NcCc :
                                                                                   UbShmemCacheMode::Cc;
            steps[stepCount++] = {altMode, tryPmd, nullptr};
            if (tryPmd) {
                steps[stepCount++] = {cacheMode, false, "allocate/map succeeded without PMD"};
                steps[stepCount++] = {altMode, false, "auto-flipped cacheMode succeeded without PMD"};
            }
        } else if (tryPmd) {
            const char* stage = outcome.mapStageFailed ? "mapFn PMD failure" : "allocateFn PMD failure";
            steps[stepCount++] = {cacheMode, false, stage};
        }

        for (size_t i = 0; i < stepCount; ++i) {
            const auto& step = steps[i];
            outcome = tryAllocAndMapOnce(step.mode, step.usePmd);
            if (outcome.rc != 0)
                continue;
            usedPmd = step.usePmd;
            if (step.mode != cacheMode) {
                const UbShmemCacheMode oldMode = cacheMode;
                cacheMode = step.mode;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    resolvedCacheMode_ = step.mode;
                    stats_.resolvedCacheMode = step.mode;
                }
                if (step.pmdReason != nullptr)
                    latchPmdFallback(step.pmdReason);
                std::fprintf(stderr, "[OmniUbDynShmem] auto cacheMode flipped %s -> %s on 6025 (host=%s, pmd=%s)\n",
                             CacheModeToString(oldMode), CacheModeToString(step.mode), providerHost.c_str(),
                             usedPmd ? "on" : "off");
            } else if (step.pmdReason != nullptr) {
                latchPmdFallback(step.pmdReason);
            }
            break;
        }
    }

    if (cleanupPending) {
        result.status = EINPROGRESS;
        result.failureReason = "map rollback pending";
        return result;
    }
    if (outcome.rc != 0 || outcome.mappedPtr == nullptr) {
        if (outHostFailed != nullptr) {
            *outHostFailed = true;
        }
        result.status = (outcome.rc != 0) ? outcome.rc : ENOMEM;
        result.failureReason = outcome.mapStageFailed ?
                                   ("ubsmem_shmem_map failed on host " + providerHost) :
                                   ("ubsmem_shmem_allocate_with_provider failed on host " + providerHost);
        return result;
    }

    if (config_.ccOwnership && cacheMode == UbShmemCacheMode::Cc) {
        const int ownRc =
            sdkOps_.setOwnershipFn(outcome.objectName, outcome.mappedPtr, alignedBytes, PROT_READ | PROT_WRITE);
        if (ownRc != 0) {
            if (!shmemGuard.Rollback()) {
                result.status = EINPROGRESS;
                result.failureReason = "ownership rollback pending";
                return result;
            }
            if (outHostFailed != nullptr) {
                *outHostFailed = true;
            }
            result.status = ownRc;
            result.failureReason = "ubsmem_shmem_set_ownership(RW) failed on host " + providerHost;
            return result;
        }
        physical.ccOwnershipApplied = true;
    }

    // Pre-allocate result strings BEFORE committing under lock for strong exception safety.
    std::string handleHost = providerHost;
    const bool nonCache = physical.nonCache;
    uint64_t cookie = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shuttingDown_ || draining_) {
            result.status = ESHUTDOWN;
            result.failureReason = "provider entered shutdown during ub shmem acquire";
            return result;
        }
        cookie = nextCookie_++;
        auto& slot = activeBlocks_.try_emplace(cookie).first->second;
        slot.splice(slot.end(), staged);
        shmemGuard.armed = false;

        if (locality == UbBlockLocality::LocalUbShmem) {
            physical.allocSampleGen = memSampleGen_;
            localAllocCurrentGenBytes_ += alignedBytes;
            stats_.activeLocalUbShmemBytes += alignedBytes;
            stats_.acquireLocalUbShmemOk += 1;
        } else {
            stats_.activeRemoteUbShmemBytes += alignedBytes;
            stats_.acquireRemoteUbShmemOk += 1;
        }
        if (reservation != nullptr)
            reservation->CommitLocked();
        if (dedicated) {
            stats_.acquireDedicatedOk += 1;
        }
    }

    result.status = 0;
    result.handle = {outcome.mappedPtr,
                     alignedBytes,
                     locality,
                     dedicated,
                     nonCache,
                     usedPmd,
                     std::move(handleHost),
                     std::move(outcome.objectName),
                     cookie};
    return result;
}

void DynamicShmemBlockProvider::RecordHostCooldown(const std::string& hostName, int64_t nowMs)
{
    if (hostName.empty() || config_.remoteFailBackoffMs == 0)
        return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        remoteCooldownUntilMs_[hostName] = nowMs + static_cast<int64_t>(config_.remoteFailBackoffMs);
    }
    std::fprintf(stderr, "[OmniUbDynShmem] cooling down remote host '%s' for %llu ms\n", hostName.c_str(),
                 static_cast<unsigned long long>(config_.remoteFailBackoffMs));
}

void DynamicShmemBlockProvider::MaybeTriggerThrottledScavenger()
{
    if (config_.scavengerEnabled)
        (void)RunScavengerInternal(false, kMaxForegroundScavengerDeallocs);
}

void DynamicShmemBlockProvider::PublishPendingBytesLocked() noexcept
{
    pendingBytes_.store(stats_.pendingReleaseBytes, std::memory_order_release);
    pendingOrdinary_.store(stats_.pendingOrdinaryBytes, std::memory_order_release);
}

void DynamicShmemBlockProvider::UnchargePendingLocked(const ActiveBlockRecord& rec) noexcept
{
    if (rec.locality != UbBlockLocality::RemoteUbShmem)
        pendingLocalBytes_ -= rec.bytes;
    --stats_.pendingReleases;
    stats_.pendingReleaseBytes -= rec.bytes;
    if (rec.category == UbBlockCategory::Ordinary)
        stats_.pendingOrdinaryBytes -= rec.bytes;
    PublishPendingBytesLocked();
}

void DynamicShmemBlockProvider::DeferReleaseLocked(BlockList& records) noexcept
{
    const auto& rec = records.front();
    if (rec.locality != UbBlockLocality::RemoteUbShmem)
        pendingLocalBytes_ += rec.bytes;
    ++stats_.pendingReleases;
    stats_.pendingReleaseBytes += rec.bytes;
    if (rec.category == UbBlockCategory::Ordinary)
        stats_.pendingOrdinaryBytes += rec.bytes;
    PublishPendingBytesLocked();
    pendingReleases_.splice(pendingReleases_.end(), records);
}

bool DynamicShmemBlockProvider::RollbackBlock(BlockList& records) noexcept
{
    return LocalReservation::Rollback(*this, records, nullptr);
}

void DynamicShmemBlockProvider::RetryPendingDeallocs(size_t maxAttempts)
{
    BlockList batch;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shuttingDown_ || draining_ || sdkInitState_ != SdkInitState::Initialized || pendingReleases_.empty() ||
            maxAttempts == 0)
            return;
        const size_t count = std::min(maxAttempts, pendingReleases_.size());
        auto end = std::next(pendingReleases_.begin(), count);
        batch.splice(batch.end(), pendingReleases_, pendingReleases_.begin(), end);
        ++inFlightReleases_;
    }
    // Keep both the charge and the preallocated node until deletion is confirmed.
    BlockList failed;
    while (!batch.empty()) {
        auto& rec = batch.front();
        if (ReleasePhysicalBlockUnlocked(rec) != 0) {
            failed.splice(failed.end(), batch, batch.begin());
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            UnchargePendingLocked(rec);
        }
        batch.pop_front();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    pendingReleases_.splice(pendingReleases_.end(), failed);
    --inFlightReleases_;
    sdkInitCv_.notify_all();
}

void DynamicShmemBlockProvider::RunBackgroundMaintenance()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shuttingDown_ || draining_) {
            return;
        }
    }
    RetryPendingDeallocs(32);
    if (config_.scavengerEnabled) {
        (void)RunScavengerInternal(false, kMaxBackgroundScavengerDeallocs);
    }
}

size_t DynamicShmemBlockProvider::PendingDeallocCount() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_.pendingReleases;
}

UbBlockAcquireResult DynamicShmemBlockProvider::TryAcquireLocalUbShmem(size_t alignedBytes, bool dedicated,
                                                                       UbBlockCategory category,
                                                                       AcquireFailureKind* outFailureKind)
{
    if (outFailureKind != nullptr) {
        *outFailureKind = AcquireFailureKind::None;
    }
    UbBlockAcquireResult result{};
    (void)RefreshLocalMemSnapshot();

    auto checkHostAndCapLocked = [&]() -> int {
        if (shuttingDown_ || draining_) {
            result.failureReason = "provider is shutting down";
            return ESHUTDOWN;
        }
        const auto host = GetHostHeadroomLocked();
        if (!host.valid) {
            result.failureReason = "local memory snapshot unavailable";
            return ENOMEM;
        }
        if (!FitsLocalElasticCapLocked(alignedBytes)) {
            result.failureReason = "local elastic cap reached for ub_local";
            return ENOMEM;
        }
        // ub_local is an explicit host-budget policy. Verify actual cgroup
        // charging on the deployment before opting in to this mode.
        if (host.allocatableBytes < alignedBytes) {
            stats_.localPressured = host.pressured;
            result.failureReason = "host memory headroom below reserve threshold for ub_local";
            return ENOMEM;
        }
        return 0;
    };

    // Fast read-only pre-check BEFORE lazy SDK init (never hold inFlightLocalBytes_ across
    // EnsureUbSdkInitializedAndEnterOp so direct AcquireBlock + Finalize cannot AB-BA deadlock).
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const int preRc = checkHostAndCapLocked();
        if (preRc != 0) {
            result.status = preRc;
            return result;
        }
    }

    UbShmemCacheMode cacheMode = config_.cacheMode;
    const int initRc = EnsureUbSdkInitializedAndEnterOp(&cacheMode);
    if (initRc != 0) {
        if (outFailureKind != nullptr) {
            *outFailureKind = AcquireFailureKind::SdkInitFailed;
        }
        result.status = initRc;
        result.failureReason = "lazy ubsmem_initialize failed for ub_local";
        return result;
    }

    auto opGuard = MakeScopeGuard([this] { LeaveUbAcquireOp(); });

    // Authoritative reservation after entering UB SDK op.
    LocalReservation reservation(*this);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const int rc = checkHostAndCapLocked();
        if (rc != 0) {
            result.status = rc;
            return result;
        }
        reservation.ReserveLocked(alignedBytes);
    }

    MaybeTriggerThrottledScavenger();
    const ProcessIdentity id = EnsureProcessIdentity();

    std::string localProviderHost;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        localProviderHost = cachedLocalProviderHost_;
    }

    if (localProviderHost.empty()) {
        // Resolve canonical cluster host name for local node via local_nid_query + slotId once and cache it.
        localProviderHost = id.hostName;
        uint32_t localNid = std::numeric_limits<uint32_t>::max();
        const bool hasLocalNid = (sdkOps_.queryLocalNidFn && sdkOps_.queryLocalNidFn(localNid) == 0);
        std::vector<UbClusterHostStat> clusterHosts;
        if (sdkOps_.lookupClusterStatsFn(clusterHosts) == 0) {
            for (const auto& host : clusterHosts) {
                if (!host.healthy || host.hostName.empty()) {
                    continue;
                }
                const bool isLocalHost = (hasLocalNid && host.HasAnySlotId()) ?
                                             host.MatchesSlotId(localNid) :
                                             UbHostNamesMatch(host.hostName, id.hostName);
                if (isLocalHost) {
                    localProviderHost = host.hostName;
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (!shuttingDown_) {
                        cachedLocalProviderHost_ = localProviderHost;
                    }
                    break;
                }
            }
        }
    }

    bool hostFailed = false;
    UbBlockAcquireResult acquireRes = TryAcquireUbShmemFromHost(localProviderHost, alignedBytes,
                                                                UbBlockLocality::LocalUbShmem, dedicated, cacheMode, id,
                                                                category, &hostFailed, &reservation);
    if (!acquireRes.Ok() && hostFailed) {
        // Invalidate cached canonical host name on provider failure so topology/host restarts self-heal.
        std::lock_guard<std::mutex> lock(mutex_);
        if (cachedLocalProviderHost_ == localProviderHost) {
            cachedLocalProviderHost_.clear();
        }
    }
    return acquireRes;
}

uint64_t DynamicShmemBlockProvider::GetInFlightRemoteBytesLocked(const std::string& key) const noexcept
{
    const auto it = inFlightRemoteBytesByHost_.find(key);
    return (it == inFlightRemoteBytesByHost_.end()) ? 0ULL : it->second;
}

uint64_t DynamicShmemBlockProvider::ComputeRemoteHostSafeFreeLocked(const UbClusterHostStat& host,
                                                                    uint64_t deductedBytes) const noexcept
{
    if (!host.healthy || host.statsInvalid || host.hostName.empty() || host.totalBytes == 0 ||
        host.freeBytes > host.totalBytes) {
        return 0;
    }
    // Whole-host 85% watermark redline (reserve rounded up).
    const uint64_t hostReserve = ComputeReserveBytes(host.totalBytes, config_.remoteReservePct);
    const uint64_t physicalSafeFree = SaturatingSub(host.freeBytes, hostReserve);
    // Combine with the NUMA-level mem_lend_ratio cap when the SDK provided it.
    const uint64_t rawSafeFree = host.hasLendableCap ? std::min(physicalSafeFree, host.lendableBytes) :
                                                       physicalSafeFree;
    return SaturatingSub(rawSafeFree, deductedBytes);
}

UbBlockAcquireResult DynamicShmemBlockProvider::TryAcquireRemoteUbShmem(size_t alignedBytes, bool dedicated,
                                                                        UbBlockCategory category)
{
    UbBlockAcquireResult result{};
    UbShmemCacheMode cacheMode = config_.cacheMode;
    const int initRc = EnsureUbSdkInitializedAndEnterOp(&cacheMode);
    if (initRc != 0) {
        result.status = initRc;
        result.failureReason = "lazy ubsmem_initialize failed for remote overflow";
        return result;
    }

    auto opGuard = MakeScopeGuard([this] { LeaveUbAcquireOp(); });

    MaybeTriggerThrottledScavenger();
    const ProcessIdentity id = EnsureProcessIdentity();

    // Snapshot before querying the SDK. Only commits since this point are deducted
    // from this lookup, even if an intervening release has already freed the block.
    RemoteReservation::Ledger baseline;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        baseline = RemoteReservation::SnapshotLocked(*this);
    }
    std::vector<UbClusterHostStat> clusterHosts;
    const int statRc = sdkOps_.lookupClusterStatsFn(clusterHosts);
    if (statRc != 0) {
        result.status = statRc;
        result.failureReason = "ubsmem_lookup_cluster_statistic failed";
        return result;
    }

    uint32_t localNid = std::numeric_limits<uint32_t>::max();
    const bool hasLocalNid = (sdkOps_.queryLocalNidFn && sdkOps_.queryLocalNidFn(localNid) == 0);

    struct RemoteCandidate {
        UbClusterHostStat host;
        uint64_t safeFree = 0;
    };

    const int64_t nowMs = hostOps_.monotonicNowMsFn();
    std::vector<RemoteCandidate> candidates;
    candidates.reserve(clusterHosts.size());

    bool hasCooledProbe = false;
    int64_t earliestCooldownUntilMs = std::numeric_limits<int64_t>::max();
    UbClusterHostStat earliestCooledHost{};
    uint64_t earliestCooledSafeFree = 0;
    bool skippedByWatermark = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Prune expired cooldown entries opportunistically.
        for (auto it = remoteCooldownUntilMs_.begin(); it != remoteCooldownUntilMs_.end();) {
            if (nowMs >= it->second) {
                it = remoteCooldownUntilMs_.erase(it);
            } else {
                ++it;
            }
        }
        const auto matchesLocalName = [&](const UbClusterHostStat& host) {
            return UbHostNamesMatch(host.hostName, id.hostName) ||
                   UbHostNamesMatch(host.hostName, cachedLocalProviderHost_);
        };
        if (!hasLocalNid && std::none_of(clusterHosts.begin(), clusterHosts.end(), matchesLocalName)) {
            result.status = EAGAIN;
            result.failureReason = "cannot identify the local UB provider";
            return result;
        }
        for (const auto& host : clusterHosts) {
            if (!host.healthy || host.hostName.empty()) {
                continue;
            }
            if (matchesLocalName(host) || (hasLocalNid && host.MatchesSlotId(localNid))) {
                continue;
            }
            const uint64_t deducted = RemoteReservation::DeductedLocked(*this, host.hostName, baseline);
            const uint64_t safeFree = ComputeRemoteHostSafeFreeLocked(host, deducted);
            // Watermark filter MUST run before cooldown handling: an over-watermark
            // host must never enter the cooled-probe fallback or the cooldown table.
            if (safeFree < alignedBytes) {
                skippedByWatermark = true;
                continue;
            }
            auto coolIt = remoteCooldownUntilMs_.find(host.hostName);
            if (coolIt != remoteCooldownUntilMs_.end() && nowMs < coolIt->second) {
                if (!hasCooledProbe || coolIt->second < earliestCooldownUntilMs ||
                    (coolIt->second == earliestCooldownUntilMs && safeFree > earliestCooledSafeFree)) {
                    hasCooledProbe = true;
                    earliestCooldownUntilMs = coolIt->second;
                    earliestCooledHost = host;
                    earliestCooledSafeFree = safeFree;
                }
                continue;
            }
            candidates.push_back(RemoteCandidate{host, safeFree});
        }
        // If all healthy remote providers were filtered solely by cooldown, probe the single
        // soonest-expiring cooled host as a last-resort recovery attempt.
        if (candidates.empty() && hasCooledProbe) {
            candidates.push_back(RemoteCandidate{std::move(earliestCooledHost), earliestCooledSafeFree});
        }
        if (candidates.empty()) {
            if (skippedByWatermark) {
                stats_.acquireSkippedWatermark += 1;
            }
            result.status = ENOMEM;
            result.failureReason = "no healthy remote UB provider within safe watermark";
            return result;
        }
    }

    std::sort(candidates.begin(), candidates.end(), [](const RemoteCandidate& a, const RemoteCandidate& b) {
        if (a.safeFree != b.safeFree) {
            return a.safeFree > b.safeFree;
        }
        return a.host.hostName < b.host.hostName;
    });

    // Randomly pick between Top-2 healthy remote hosts only when #2 is within the same headroom tier
    // (>= 50% of #1 and at least 2x alignedBytes) to avoid herding while not picking near-empty edge nodes.
    if (candidates.size() >= 2 && static_cast<__uint128_t>(candidates[1].safeFree) * 2 >= candidates[0].safeFree &&
        candidates[1].safeFree / 2 >= alignedBytes && ((hostOps_.randomU64Fn() & 1ULL) != 0ULL)) {
        std::swap(candidates[0], candidates[1]);
    }

    const size_t tryCount = std::min(candidates.size(), kMaxRemoteCandidatesToTry);
    UbBlockAcquireResult lastErr{};
    lastErr.status = ENOMEM;
    lastErr.failureReason = "all remote UB candidates failed";

    for (size_t i = 0; i < tryCount; ++i) {
        const RemoteCandidate& candidate = candidates[i];
        const std::string& targetHost = candidate.host.hostName;
        bool hostFailed = false;
        RemoteReservation remoteRes(*this);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (shuttingDown_ || draining_) {
                result.status = ESHUTDOWN;
                result.failureReason = "provider is shutting down";
                return result;
            }
            const uint64_t deducted = RemoteReservation::DeductedLocked(*this, targetHost, baseline);
            if (ComputeRemoteHostSafeFreeLocked(candidate.host, deducted) < alignedBytes) {
                stats_.acquireSkippedWatermark += 1;
                continue;
            }
            remoteRes.ReserveLocked(targetHost, alignedBytes);
        }
        UbBlockAcquireResult attempt = TryAcquireUbShmemFromHost(targetHost, alignedBytes,
                                                                 UbBlockLocality::RemoteUbShmem, dedicated, cacheMode,
                                                                 id, category, &hostFailed, &remoteRes);
        remoteRes.Release();
        if (attempt.Ok() || attempt.status == EINPROGRESS) {
            return attempt;
        }
        // Oversized dedicated ENOMEM/MALLOC_FAIL must not blacklist the host for normal 128M blocks.
        const bool isDedicatedOom = dedicated && (attempt.status == ENOMEM || attempt.status == kUbShmemErrMallocFail);
        if (hostFailed && !isDedicatedOom) {
            RecordHostCooldown(targetHost, hostOps_.monotonicNowMsFn());
        }
        lastErr = std::move(attempt);
    }

    return lastErr;
}

UbBlockAcquireResult DynamicShmemBlockProvider::AcquireBlock(size_t bytes, bool preferLocal, bool dedicated)
{
    return AcquireBlockForPool(bytes, preferLocal, dedicated, UbBlockCategory::Direct);
}

UbBlockAcquireResult DynamicShmemBlockProvider::AcquireBlockForPool(size_t bytes, bool preferLocal, bool dedicated,
                                                                    UbBlockCategory category)
{
    auto failLocked = [&](int status, const char* reason) {
        ++stats_.acquireFailures;
        return UbBlockAcquireResult{{}, status, reason};
    };
    auto fail = [&](int status, const char* reason) {
        std::lock_guard<std::mutex> lock(mutex_);
        return failLocked(status, reason);
    };
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.acquireAttempts += 1;
        if (stats_.pendingReleases >= kMaxPendingDeallocQueueSize) {
            return failLocked(EBUSY, "deferred release backlog");
        }
        if (shuttingDown_ || draining_) {
            return failLocked(ESHUTDOWN, "provider is shutting down");
        }
    }

    if (bytes == 0)
        return fail(EINVAL, "requested block size must be positive");

    bool overflow = false;
    const uint64_t aligned64 = AlignUpChecked(static_cast<uint64_t>(bytes), config_.unitBytes, overflow);
    if (overflow || aligned64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        return fail(EOVERFLOW, "requested block size overflows alignment");
    }
    const size_t alignedBytes = static_cast<size_t>(aligned64);

    if (preferLocal && config_.localMode == UbShmemLocalMode::UbLocal) {
        AcquireFailureKind localFailure = AcquireFailureKind::None;
        UbBlockAcquireResult result = TryAcquireLocalUbShmem(alignedBytes, dedicated, category, &localFailure);
        if (result.Ok())
            return result;
        // Fatal lifecycle or SDK initialization failures must not retry the
        // SDK path through TryAcquireRemoteUbShmem. Only local memory
        // pressure (ENOMEM) or a local provider failure overflows remotely.
        if (result.status == EINPROGRESS || result.status == ESHUTDOWN ||
            localFailure == AcquireFailureKind::SdkInitFailed) {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.acquireFailures;
            return result;
        }
    }

    UbBlockAcquireResult remoteResult = TryAcquireRemoteUbShmem(alignedBytes, dedicated, category);
    if (remoteResult.Ok())
        return remoteResult;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.acquireFailures;
    }
    return remoteResult;
}

int DynamicShmemBlockProvider::ReleasePhysicalBlockUnlocked(ActiveBlockRecord& rec) noexcept
{
    if (rec.ptr != nullptr) {
        try {
            if (rec.nonCache)
                ExecuteNonCacheMemoryBarrier();
            if (rec.ccOwnershipApplied && sdkOps_.setOwnershipFn(rec.objectName, rec.ptr, rec.bytes, PROT_NONE) == 0) {
                rec.ccOwnershipApplied = false;
            }
            const int rc = sdkOps_.unmapFn(rec.ptr, rec.bytes);
            if (rc != 0)
                return rc;
        } catch (...) {
            return EIO;
        }
        // The address can be reused immediately. Never unmap it again, even if
        // the following deletion throws or a later retry sees a different block.
        rec.ptr = nullptr;
    }
    try {
        const int rc = sdkOps_.deallocateFn(rec.objectName);
        return rc == kUbShmemErrNotFound ? 0 : rc;
    } catch (...) {
        return EIO;
    }
}

void DynamicShmemBlockProvider::UnchargeActiveLocked(const ActiveBlockRecord& rec) noexcept
{
    if (rec.locality == UbBlockLocality::LocalUbShmem) {
        stats_.activeLocalUbShmemBytes -= rec.bytes;
        DeductLocalSampleAllocLocked(rec.allocSampleGen, rec.bytes);
    } else {
        stats_.activeRemoteUbShmemBytes -= rec.bytes;
    }
}

int DynamicShmemBlockProvider::ReleaseBlock(UbBlockHandle&& handle)
{
    if (!handle.Valid() || handle.releaseCookie == 0)
        return EINVAL;
    const uint64_t cookie = handle.releaseCookie;
    ActiveBlockRecord* record;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = activeBlocks_.find(cookie);
        if (it == activeBlocks_.end() || it->second.front().releasing)
            return ENOENT;
        record = &it->second.front();
        if (record->ptr != handle.ptr || record->bytes != handle.bytes)
            return EINVAL;
        // Exit drains inFlightReleases_ and other callers skip releasing nodes.
        record->releasing = true;
        ++inFlightReleases_;
    }
    const int rc = ReleasePhysicalBlockUnlocked(*record);
    const bool unmapped = record->ptr == nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (rc != 0)
            ++stats_.releaseFailures;
        if (!unmapped) {
            record->releasing = false;
        } else {
            UnchargeActiveLocked(*record);
            if (record->locality == UbBlockLocality::LocalUbShmem) {
                ++stats_.releaseLocalUbShmemOk;
            } else {
                ++stats_.releaseRemoteUbShmemOk;
            }
            auto it = activeBlocks_.find(cookie);
            if (rc != 0)
                DeferReleaseLocked(it->second);
            activeBlocks_.erase(it);
        }
        --inFlightReleases_;
        sdkInitCv_.notify_all();
    }
    if (!unmapped)
        return rc;
    if (rc != 0) {
        std::fprintf(stderr, "[OmniUbDynShmem] WARN: deferred deletion of '%s' (rc=%d)\n", handle.objectName.c_str(),
                     rc);
    }
    handle = {};
    RetryPendingDeallocs(4);
    return 0;
}

UbScavengerRunResult DynamicShmemBlockProvider::RunScavenger(bool force)
{
    return RunScavengerInternal(force, force ? std::numeric_limits<uint64_t>::max() : kMaxForegroundScavengerDeallocs);
}

UbScavengerRunResult DynamicShmemBlockProvider::RunScavengerInternal(bool force, uint64_t maxDeallocs)
{
    UbScavengerRunResult res{};
    if (!config_.scavengerEnabled && !force) {
        return res;
    }

    const int64_t nowMs = hostOps_.monotonicNowMsFn();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shuttingDown_ || draining_ || scavengerRunning_ || sdkInitState_ != SdkInitState::Initialized) {
            return res;
        }
        if (!force && lastScavengerMs_ >= 0 && nowMs >= lastScavengerMs_ &&
            static_cast<uint64_t>(nowMs - lastScavengerMs_) < config_.scavengerIntervalMs) {
            return res;
        }
        scavengerRunning_ = true;
        lastScavengerMs_ = nowMs;
    }

    auto scavengerGuard = MakeScopeGuard([this] {
        std::lock_guard<std::mutex> lock(mutex_);
        scavengerRunning_ = false;
        sdkInitCv_.notify_all();
    });

    res.executed = true;
    const ProcessIdentity selfId = EnsureProcessIdentity();
    std::vector<UbShmemObjectDesc> entries;
    const int listRc = sdkOps_.listLookupFn(selfId.prefix, entries);
    res.status = listRc;
    if (listRc != 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.scavengerRuns += 1;
        return res;
    }

    const uint64_t nowEpochSec = hostOps_.wallEpochSecFn();
    const uint32_t nowEpoch32 = static_cast<uint32_t>(nowEpochSec & 0xFFFFFFFFULL);
    uint64_t deallocAttempts = 0;

    for (const auto& entry : entries) {
        if (deallocAttempts >= maxDeallocs)
            break;
        ++res.scanned;
        ParsedDynamicShmemName parsed{};
        // Enforce host/PID-ns isolation, never touch self, and guard against NTP rollback / TOCTOU grace window.
        if (!ParseDynamicShmemName(entry.name, parsed) || parsed.host24 != selfId.host24 ||
            parsed.pidNs24 != selfId.pidNs24 || parsed.pid == selfId.pid || nowEpochSec == 0 ||
            nowEpoch32 <= parsed.epoch32 ||
            static_cast<uint64_t>(nowEpoch32 - parsed.epoch32) < config_.scavengerGraceSec) {
            ++res.skipped;
            continue;
        }

        const UbProcessProbe probe = hostOps_.probeProcessFn(parsed.pid);
        const bool isOrphan = (probe.state == UbProcessState::Dead) ||
                              (probe.state == UbProcessState::Alive &&
                               static_cast<uint32_t>(probe.startTime & 0xFFFFFFFFULL) != parsed.start32);
        // UbProcessState::Unknown -> conservatively skip to avoid false-positive deletion.
        if (!isOrphan) {
            ++res.skipped;
            continue;
        }

        ++deallocAttempts;
        // 6024 (IN_USING) / 6020 (NOT_FOUND) / transient errors are silently skipped.
        ++(sdkOps_.deallocateFn(entry.name) == 0 ? res.reclaimed : res.skipped);
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.scavengerRuns += 1;
        stats_.scavengerReclaimed += res.reclaimed;
        stats_.scavengerSkipped += res.skipped;
    }
    if (res.reclaimed > 0) {
        std::fprintf(stderr,
                     "[OmniUbDynShmem] scavenger reclaimed %llu orphan shmem object(s) (scanned=%llu skipped=%llu)\n",
                     static_cast<unsigned long long>(res.reclaimed), static_cast<unsigned long long>(res.scanned),
                     static_cast<unsigned long long>(res.skipped));
    }
    return res;
}

bool DynamicShmemBlockProvider::Shutdown()
{
    RetryPendingDeallocs(kMaxPendingDeallocQueueSize);
    std::unique_lock<std::mutex> lock(mutex_);
    sdkInitCv_.wait(lock, [this] { return !draining_; });
    draining_ = true;
    sdkInitCv_.wait(lock, [this] {
        return sdkInitState_ != SdkInitState::Initializing && inFlightLocalBytes_ == 0 && inFlightUbAcquires_ == 0 &&
               inFlightReleases_ == 0 && !scavengerRunning_;
    });
    const bool idle = activeBlocks_.empty() && pendingReleases_.empty();
    if (!idle || sdkInitState_ != SdkInitState::Initialized) {
        if (idle) {
            cachedLocalProviderHost_.clear();
            inFlightRemoteBytesByHost_.clear();
        }
        draining_ = false;
        sdkInitCv_.notify_all();
        return idle;
    }

    sdkInitState_ = SdkInitState::Finalizing;
    lock.unlock();
    bool converged = false;
    try {
        if (sdkOps_.useProcessSdkCoordinator) {
            bool detached = false;
            const int rc = ReleaseProcessUbSdkIfUnused(sdkOps_.finalizeFn, false, &detached);
            converged = rc == 0 && (detached || !IsProcessUbSdkInitialized());
        } else if (!sdkOps_.hasSharedMemoryObjectsFn || !sdkOps_.hasSharedMemoryObjectsFn()) {
            converged = sdkOps_.finalizeFn() == 0;
        }
    } catch (...) {
        // Retain ownership and allow a subsequent shutdown to retry.
    }
    lock.lock();
    if (converged) {
        sdkInitState_ = SdkInitState::Uninitialized;
        stats_.ubSdkInitialized = false;
        pmdFallbackTriggered_ = false;
        stats_.hugePageActive = hugePageRequested_;
        cachedLocalProviderHost_.clear();
        inFlightRemoteBytesByHost_.clear();
        lastScavengerMs_ = -1;
    } else {
        sdkInitState_ = SdkInitState::Initialized;
    }
    draining_ = false;
    sdkInitCv_.notify_all();
    return converged;
}

void DynamicShmemBlockProvider::ForceCleanupOnProcessExit() noexcept
{
    ForceCleanupUntil(std::chrono::steady_clock::now() + kUbExitDrainTimeout);
}

void DynamicShmemBlockProvider::ForceCleanupUntil(std::chrono::steady_clock::time_point deadline) noexcept
{
    BlockList leftovers;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        shuttingDown_ = true;
        sdkInitCv_.notify_all();
        sdkInitCv_.wait_until(lock, deadline, [this] {
            return !draining_ && sdkInitState_ != SdkInitState::Initializing && inFlightLocalBytes_ == 0 &&
                   inFlightUbAcquires_ == 0 && inFlightReleases_ == 0 && !scavengerRunning_;
        });
        // A concurrent drain owns its batch. Never compete with an SDK
        // initialization/finalization, even after the exit deadline.
        if (draining_ || sdkInitState_ == SdkInitState::Initializing || sdkInitState_ == SdkInitState::Finalizing)
            return;
        draining_ = true;
        for (auto it = activeBlocks_.begin(); it != activeBlocks_.end();) {
            const auto& rec = it->second.front();
            if (rec.releasing) {
                // ReleaseBlock retains a pointer to this node across its unlocked SDK call.
                ++it;
                continue;
            }
            UnchargeActiveLocked(rec);
            leftovers.splice(leftovers.end(), it->second);
            it = activeBlocks_.erase(it);
        }
        // A maintenance batch may still be in flight. Leave its charges intact.
        for (const auto& rec : pendingReleases_)
            UnchargePendingLocked(rec);
        leftovers.splice(leftovers.end(), pendingReleases_);
    }

    while (!leftovers.empty()) {
        if (ReleasePhysicalBlockUnlocked(leftovers.front()) == 0) {
            leftovers.pop_front();
        } else {
            BlockList failed;
            failed.splice(failed.end(), leftovers, leftovers.begin());
            std::lock_guard<std::mutex> lock(mutex_);
            DeferReleaseLocked(failed);
            ++stats_.releaseFailures;
        }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    draining_ = false;
    sdkInitCv_.notify_all();
}

UbBlockProviderStats DynamicShmemBlockProvider::GetStats() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void DynamicShmemBlockProvider::SetHugePageEnabled(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    hugePageRequested_ = enabled;
    if (enabled) {
        pmdFallbackTriggered_ = false;
    }
    stats_.hugePageActive = hugePageRequested_ && !pmdFallbackTriggered_;
}

std::shared_ptr<DynamicShmemBlockProvider> CreateDynamicShmemBlockProviderWithOps(const UbDynamicShmemConfig& config,
                                                                                  UbDynamicShmemSdkOps sdkOps,
                                                                                  UbDynamicShmemHostOps hostOps)
{
    return DynamicShmemBlockProvider::Create(config, std::move(sdkOps), std::move(hostOps));
}

std::shared_ptr<UbBlockProvider> CreateDynamicShmemBlockProvider(const UbDynamicShmemConfig& config)
{
    return DynamicShmemBlockProvider::Create(config);
}

void ForceCleanupAllDynamicShmemProvidersOnExit(std::chrono::steady_clock::time_point deadline) noexcept
{
    std::vector<std::shared_ptr<DynamicShmemBlockProvider>> alive;
    try {
        auto& reg = GetProviderExitRegistry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        alive.reserve(reg.providers.size());
        for (auto it = reg.providers.begin(); it != reg.providers.end();) {
            if (auto sp = it->lock()) {
                alive.push_back(std::move(sp));
                ++it;
            } else {
                it = reg.providers.erase(it);
            }
        }
    } catch (...) {
        return;
    }

    // Call ForceCleanupOnProcessExit outside registry mutex to enforce strict lock ordering.
    for (const auto& provider : alive) {
        provider->ForceCleanupUntil(deadline);
    }
}

} // namespace omniruntime::mem
