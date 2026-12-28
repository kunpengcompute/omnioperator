/*
 * @Copyright: Copyright (c) Huawei Technologies Co., Ltd. 2022-2024. All rights reserved.
 * @Description: spill tracker implementation
 */

#include "spill_tracker.h"
#include "util/debug.h"

namespace omniruntime {
namespace op {
bool ChildSpillTracker::CheckIfExceedAndReserve(uint64_t bytes)
{
    if (bytes > maxSpillBytes || spilledBytes >= maxSpillBytes - bytes) {
        LogInfo("Spilled size exceeded the spill limit of %llu.", static_cast<unsigned long long>(maxSpillBytes));
        return true;
    }
    spilledBytes += bytes;
    return false;
}

void ChildSpillTracker::Release(uint64_t bytes) noexcept
{
    spilledBytes = (bytes >= spilledBytes) ? 0 : (spilledBytes - bytes);
}

RootSpillTracker::~RootSpillTracker() = default;

bool RootSpillTracker::CheckIfExceedAndReserve(uint64_t bytes)
{
    uint64_t cur = spilledBytes.load(std::memory_order_relaxed);
    while (bytes <= maxBytes && cur < maxBytes - bytes) {
        if (spilledBytes.compare_exchange_weak(cur, cur + bytes, std::memory_order_acq_rel,
                                               std::memory_order_relaxed)) {
            return false;
        }
    }
    LogInfo("Spilled size exceeded the spill limit of %llu.", static_cast<unsigned long long>(maxBytes));
    return true;
}

void RootSpillTracker::Release(uint64_t bytes) noexcept
{
    uint64_t cur = spilledBytes.load(std::memory_order_relaxed);
    while (cur > 0) {
        const uint64_t next = (bytes >= cur) ? 0 : (cur - bytes);
        if (spilledBytes.compare_exchange_weak(cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            break;
        }
    }
}

void InitRootSpillTracker(uint64_t maxSize)
{
    GetRootSpillTracker().SetMaxBytes(maxSize);
}

RootSpillTracker& GetRootSpillTracker()
{
    static RootSpillTracker rootSpillTracker;
    return rootSpillTracker;
}
} // namespace op
} // namespace omniruntime
