/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 */
#ifndef OMNI_RUNTIME_ORDINARY_REMOTE_ALLOCATOR_H
#define OMNI_RUNTIME_ORDINARY_REMOTE_ALLOCATOR_H

#include <cstddef>
#include <cstdint>

namespace omniruntime::mem {
// Executor startup only. The shared lease pool validates the limit and owns physical accounting.
void ConfigureOrdinaryRemoteAllocator(uint64_t limit);
uint64_t GetOrdinaryRemoteLimit();

namespace detail {
// First use may allocate. Publication after the pool commits only performs atomic stores.
void PrepareOrdinaryAllocator();
void PublishOrdinaryLimit(uint64_t limit) noexcept;
// Lock-free notification. Never acquire the allocator directory under the pool mutex.
void NotifyUbCapacityReturned() noexcept;
// For a live buffer whose owner pins it throughout the query. Cold path only.
bool IsOrdinaryAllocation(const void* address);
} // namespace detail

// Real backing for one operator call. Unused space is returned on all exits.
// Consumed pieces have independent lifetimes, including across thread exit.
class OperatorUbReservation {
public:
    OperatorUbReservation() = default;
    OperatorUbReservation(const OperatorUbReservation&) = delete;
    OperatorUbReservation& operator=(const OperatorUbReservation&) = delete;
    ~OperatorUbReservation()
    {
        if (base_)
            release();
    }

    bool reserve(size_t bytes);
    void release() noexcept;
    size_t available() const noexcept
    {
        return remaining_;
    }
    void* allocate(size_t bytes, bool zeroFill);

private:
    uintptr_t base_ = 0;
    size_t remaining_ = 0;
};

// Used for an authorized allocation before reclaim or after a clean denial.
// A miss leaves the caller responsible for the original local allocation path.
void* TryBorrowOrdinaryRemote(size_t size, bool zeroFill);
bool FreeOrdinaryRemote(void* address) noexcept;
uint64_t GetOrdinaryRemoteLiveBytes();
uint64_t GetOrdinaryRemotePeakLiveBytes();
void ReleaseIdleOrdinaryThreadArenas(uint64_t maxIdleMs = 0);

void ResetOrdinaryRemoteStatsForTest();
bool MayOrdinaryRemoteContainAddressForTest(void* address);
} // namespace omniruntime::mem
#endif
