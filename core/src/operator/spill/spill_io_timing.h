/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: Optional per-run spill transfer measurements.
 */
#ifndef OMNI_RUNTIME_SPILL_IO_TIMING_H
#define OMNI_RUNTIME_SPILL_IO_TIMING_H

#include <unistd.h>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string>

namespace omniruntime::op {
inline bool EnvFlagEnabled(const char* name) noexcept
{
    const char* flag = std::getenv(name);
    return flag && std::strcmp(flag, "1") == 0;
}

class SpillIoTimer {
public:
    explicit SpillIoTimer(uint64_t* nanos) noexcept : nanos(nanos), start(nanos ? Clock::now() : Clock::time_point{}) {}

    ~SpillIoTimer() noexcept
    {
        if (nanos) {
            const int saved = errno;
            *nanos += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
            errno = saved;
        }
    }

    SpillIoTimer(const SpillIoTimer&) = delete;
    SpillIoTimer& operator=(const SpillIoTimer&) = delete;

private:
    using Clock = std::chrono::steady_clock;
    uint64_t* nanos;
    Clock::time_point start;
};

struct SpillIoVolume {
    uint64_t nanos = 0;
    uint64_t bytes = 0;
    uint64_t calls = 0;
    // Completed transfers of <=4 KiB, <=64 KiB, <=1 MiB and >1 MiB.
    uint64_t sizeBins[4]{};

    void Record(size_t size) noexcept
    {
        bytes += size;
        ++calls;
        const size_t bin = size <= 4096 ? 0 : size <= 65536 ? 1 : size <= 1048576 ? 2 : 3;
        ++sizeBins[bin];
    }
};

struct SpillIoTiming {
    static bool SummaryEnabled() noexcept
    {
        static const bool enabled = EnvFlagEnabled("OMNI_SPILL_IO");
        return enabled;
    }

    static std::unique_ptr<SpillIoTiming> Create(int64_t taskAttemptId) noexcept
    {
        return std::unique_ptr<SpillIoTiming>(SummaryEnabled() ? new (std::nothrow) SpillIoTiming(taskAttemptId) :
                                                                 nullptr);
    }

    explicit SpillIoTiming(int64_t taskAttemptId = -1) noexcept : taskAttemptId(taskAttemptId) {}

    const int64_t taskAttemptId;
    uint64_t batchNanos = 0;
    uint64_t calls = 0;
    SpillIoVolume diskIo;
    uint64_t closeNanos = 0;

    void Log(const std::string& tag, const char* side, uint64_t logicalBytes, uint64_t rows,
             bool complete) const noexcept
    {
        constexpr double NS_PER_MS = 1000000.0;
        std::fprintf(stderr,
                     "spill-io: tag=%s side=%s bytes=%" PRIu64 " rows=%" PRIu64 " ms=%.3f io_ms=%.3f calls=%" PRIu64
                     " pid=%ld task_attempt=%" PRId64 " disk_bytes=%" PRIu64 " logical_bytes=%" PRIu64 " complete=%d\n",
                     tag.c_str(), side, logicalBytes, rows, batchNanos / NS_PER_MS, diskIo.nanos / NS_PER_MS, calls,
                     static_cast<long>(getpid()), taskAttemptId, diskIo.bytes, logicalBytes,
                     static_cast<int>(complete));
    }
};
} // namespace omniruntime::op

#endif // OMNI_RUNTIME_SPILL_IO_TIMING_H
