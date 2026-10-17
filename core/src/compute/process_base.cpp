/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * Description: This file declares for process_base.cpp
 */
#include "compute/process_base.h"
#include <ctime>

namespace omniruntime::compute {

const int64_t NANOS_PER_SEC = 1'000'000'000;

static int64_t ThreadCpuNanos()
{
#ifdef __aarch64__
    // cntvct_el0 is the raw system counter in ticks, not nanoseconds. Convert
    // to ns at the source so all consumers keep the ns contract; cntfrq_el0
    // is the counter frequency (also readable from EL0). This keeps the
    // syscall-free fast path while fixing the unit. Note: this reads a wall
    // clock, not per-thread CPU time, unlike the clock_gettime branch.
    int64_t ticks;
    asm volatile("mrs %0, cntvct_el0" : "=r" (ticks));
    static const int64_t counterFreqHz = [] {
        int64_t freq;
        asm volatile("mrs %0, cntfrq_el0" : "=r" (freq));
        return freq;
    }();
    return static_cast<int64_t>(static_cast<__int128>(ticks) * NANOS_PER_SEC / counterFreqHz);
#else
        timespec ts{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
        return ts.tv_sec * NANOS_PER_SEC + ts.tv_nsec;
#endif
}
} // namespace omniruntime::compute