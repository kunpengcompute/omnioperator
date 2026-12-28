/* Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved. */
#ifndef OMNI_RUNTIME_UB_BORROW_GUARD_H
#define OMNI_RUNTIME_UB_BORROW_GUARD_H

#include <cstdint>
#include <memory>
#include <string_view>

namespace omniruntime::op {
class Operator;
}
namespace omniruntime::mem {
class OmniTaskMemoryPool;
class OperatorUbReservation;

enum class UbGuardMode : uint8_t {
    Off,
    Observe,
    ForceLocal,
    Enforce
};
enum class UbRoute : uint8_t {
    Legacy,
    D,
    R
};
enum class UbSpeculative : int8_t {
    Unknown = -1,
    No = 0,
    Yes = 1
};
enum class UbExit : uint8_t {
    Missing = 0,
    Success = 1,
    Failed = 2,
    Cancelled = 3,
    Early = 4
};
enum class UbState : uint8_t {
    Cold,
    Computing,
    Running,
    Closed
};
struct UbGuardIdentity {
    std::string_view appId{}, appAttempt{}, executorId{};
    int32_t stageId{-1}, stageAttempt{-1}, partitionId{-1}, attemptNumber{-1};
    int64_t taskAttemptId{-1};
    UbSpeculative isSpeculative{UbSpeculative::Unknown};
};
struct UbGuardTicket {
    const OmniTaskMemoryPool* pool{nullptr};
    uint64_t generation{0};
    int64_t taskAttemptId{-1};
};
struct UbGuardCounters {
    uint64_t armANs{0}, sourceRows{0}, sourceBytes{0};
};
struct UbGuardReport {
    UbGuardCounters counters{};
    UbState state{UbState::Cold};
    UbRoute route{UbRoute::Legacy};
    UbExit exit{UbExit::Missing};
    uint64_t round{0};
    uint32_t k{0}, high{0};
    bool valid{false};
    int32_t score{0};
};

UbGuardMode GetUbGuardMode() noexcept;
UbGuardTicket BindTaskGuardIdentity(OmniTaskMemoryPool*, const UbGuardIdentity&) noexcept;
UbGuardTicket LookupTaskGuardTicket(const OmniTaskMemoryPool*, int64_t taskAttemptId) noexcept;
void SetTaskGuardOutcome(UbGuardTicket, UbExit) noexcept;
void DestroyTaskGuard(const OmniTaskMemoryPool*) noexcept;
bool UbPreferBorrow(const OmniTaskMemoryPool*) noexcept;
bool UbTaskPrefersLocal(const OmniTaskMemoryPool*) noexcept;
struct GuardFrame {
    GuardFrame() noexcept = default;
    GuardFrame(const GuardFrame&) = delete;
    GuardFrame& operator=(const GuardFrame&) = delete;
    ~GuardFrame() noexcept;
    GuardFrame* prev{nullptr};
    std::shared_ptr<void> slot{};
    const op::Operator* op{nullptr};
    const OperatorUbReservation* grant{nullptr};
    int64_t beginWall{-1};
    uint32_t flags{0};
    int uncaught{0};
};
struct UbGuardKernelScope final : GuardFrame {
    UbGuardKernelScope(OmniTaskMemoryPool*, const void*, bool first) noexcept;
    void PlanReady() noexcept;
    void Exhausted() noexcept;
};
struct UbGuardCallScope final : GuardFrame {
    UbGuardCallScope(const OmniTaskMemoryPool*, const op::Operator*, const OperatorUbReservation*, bool timed,
                     bool source) noexcept;
};
struct UbGuardDonorScope final : GuardFrame {
    explicit UbGuardDonorScope(const OmniTaskMemoryPool*) noexcept;
};
void NoteGuardOperator(const op::Operator*, bool eligible) noexcept;
void RecordGuardSource(int64_t rows, uint64_t bytes) noexcept;
void InvalidateGuard() noexcept;
namespace detail {
bool GuardBackendRemoteOnly() noexcept;
}
namespace guardtest {
struct TestConfig {
    UbGuardMode mode{UbGuardMode::Off};
    bool emulateDynamicRemoteOnly{false};
    int32_t pilotRIndex{-1};
    void (*publishHook)(void*) noexcept {nullptr};
    void* publishHookArg{nullptr};
};
struct ScopedGuardTestConfig final {
    explicit ScopedGuardTestConfig(TestConfig cfg) noexcept;
    ~ScopedGuardTestConfig() noexcept;
};
UbGuardTicket BindForTest(OmniTaskMemoryPool*, const UbGuardIdentity&) noexcept;
bool AdmitForTest(UbGuardTicket, bool eligible = true) noexcept;
bool CompleteForTest(UbGuardTicket, const UbGuardCounters&, UbExit, UbGuardReport* = nullptr) noexcept;
bool ReadTaskForTest(UbGuardTicket, UbGuardReport*) noexcept;
void SetClockForTest(int64_t wallNs) noexcept;
} // namespace guardtest
} // namespace omniruntime::mem
#endif
