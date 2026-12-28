/* Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved. */
#include "memory/ub_borrow_guard.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "memory/omni_task_memory_pool.h"
#include "memory/ub_policy.h"
#include "operator/reclaim_context.h"

namespace omniruntime::mem {
namespace {

constexpr uint32_t PilotSize = 4;
constexpr size_t MaxStages = 64;
constexpr size_t MaxLocals = 64;
// Upper bound for a single identity text field (appId / appAttempt / executorId);
// combined stageKey length is bounded by 3 * MaxIdentityFieldLen + separators + stageId digits.
constexpr size_t MaxIdentityFieldLen = 64;
constexpr size_t StageKeyExtraReserve = 16;

constexpr uint32_t Active = 1u << 0;
constexpr uint32_t Pinned = 1u << 1;
constexpr uint32_t Kernel = 1u << 2;
constexpr uint32_t Planning = 1u << 3;
constexpr uint32_t Finished = 1u << 4;
constexpr uint32_t Call = 1u << 5;
constexpr uint32_t Local = 1u << 6;
constexpr uint32_t Timed = 1u << 7;
constexpr uint32_t Source = 1u << 8;
constexpr uint32_t ChildSource = 1u << 9;

enum class Sample : uint8_t {
    Ignore,
    Pilot,
    Round
};

struct Point2D {
    double row{0.0};
    double byte{0.0};
};

struct Identity {
    std::string stageKey;
    int32_t stageAttempt{-1};
    int32_t partition{-1};
    int32_t attempt{-1};
    int64_t task{-1};
    UbSpeculative spec{UbSpeculative::Unknown};

    bool operator==(const Identity& other) const noexcept
    {
        return stageKey == other.stageKey && stageAttempt == other.stageAttempt && partition == other.partition &&
               attempt == other.attempt && task == other.task && spec == other.spec;
    }
};

struct Stage {
    int32_t attempt{-1};
    int32_t sum{0};
    UbState state{UbState::Cold};
    uint64_t touched{0};
    uint64_t round{0};
    uint64_t seen{0};
    uint64_t pilotEnd{0};
    uint32_t active{0};
    uint32_t liveR{0};
    uint32_t high{0};
    uint32_t borrowLimit{0};
    uint32_t pilotR{0};
    uint32_t received{0};
    uint32_t issued{0};
    uint32_t done{0};
    std::atomic<bool> frozen{false};
    Point2D lowerBound{};
    Point2D upperBound{};
    Point2D bandWidth{};
    Point2D remote{};
    std::vector<Point2D> locals;
};

struct TaskSlot {
    std::atomic<const OmniTaskMemoryPool*> pool{nullptr};
    std::atomic<bool> owner{false};
    std::atomic<bool> fault{false};
    std::atomic<int> activePins{0};
    std::shared_ptr<Stage> stage;
    uint64_t generation{0};
    uint64_t sampleRound{0};
    Identity id;
    UbGuardMode mode{UbGuardMode::Off};
    UbRoute route{UbRoute::Legacy};
    UbExit exit{UbExit::Missing};
    Sample sample{Sample::Ignore};
    bool decided{false};
    bool skipSource{false};
    uint32_t opened{0};
    uint32_t exhausted{0};
    uint32_t sourceDepth{0};
    UbGuardCounters counters{};
    std::vector<const op::Operator*> nodes;
};

struct Registry {
    std::mutex mu;
    uint64_t taskSerial{0};
    uint64_t accessSerial{0};
    guardtest::TestConfig test{};
    std::unordered_map<std::string, std::shared_ptr<Stage>> stages;
    std::unordered_map<const OmniTaskMemoryPool*, std::shared_ptr<TaskSlot>> tasks;
};

// Immortal process-lifetime singleton published once on the first Reg() call and never destroyed or replaced.
// Allows Off-mode and unbound fast paths to return without initializing or taking a lock.
std::atomic<Registry*> published{nullptr};
std::atomic<int> modeOverride{-1};
thread_local GuardFrame* top = nullptr;
thread_local int64_t testWallNs = -1;

Registry& Reg()
{
    static Registry* const instance = []() {
        auto* registry = new Registry;
        published.store(registry, std::memory_order_release);
        return registry;
    }();
    return *instance;
}

void Poison(TaskSlot& slot) noexcept
{
    slot.fault.store(true, std::memory_order_release);
    if (slot.stage) {
        slot.stage->frozen.store(true, std::memory_order_release);
    }
}

void ResetLocked(Stage& stage, int64_t limit) noexcept
{
    if (stage.state == UbState::Closed) {
        return;
    }
    stage.borrowLimit = (stage.round == UINT64_MAX || stage.frozen.load(std::memory_order_acquire)) ?
                            0u :
                            static_cast<uint32_t>(std::clamp<int64_t>(limit, 0, stage.high));
    stage.state = stage.borrowLimit ? UbState::Running : UbState::Closed;
    stage.issued = 0;
    stage.done = 0;
    stage.sum = 0;
    if (stage.round < UINT64_MAX) {
        ++stage.round;
    }
}

template <class Ret, class Fn>
Ret WithTask(const OmniTaskMemoryPool* pool, const UbGuardTicket* ticket, Ret fallback, Fn&& callback) noexcept
{
    auto* registry = published.load(std::memory_order_acquire);
    if (!registry || !pool) {
        return fallback;
    }
    std::lock_guard<std::mutex> lock(registry->mu);
    auto iter = registry->tasks.find(pool);
    if (iter == registry->tasks.end() || (ticket && (iter->second->generation != ticket->generation ||
                                                     iter->second->id.task != ticket->taskAttemptId))) {
        return fallback;
    }
    return callback(*registry, *iter->second);
}

void AdmitLocked(Registry& registry, TaskSlot& task)
{
    if (task.decided) {
        return;
    }
    task.decided = true;
    if (task.mode == UbGuardMode::Observe || task.mode == UbGuardMode::Off) {
        return;
    }
    if (task.mode == UbGuardMode::ForceLocal || task.id.attempt || task.id.spec == UbSpeculative::Yes) {
        task.route = UbRoute::D;
        return;
    }
    const auto& id = task.id;
    std::shared_ptr<Stage> stage;
    if (auto iter = registry.stages.find(id.stageKey); iter != registry.stages.end()) {
        if (id.stageAttempt < iter->second->attempt) {
            task.route = UbRoute::D;
            return;
        }
        if (id.stageAttempt == iter->second->attempt) {
            stage = iter->second;
        } else {
            registry.stages.erase(iter);
        }
    }
    if (!stage) {
        if (registry.stages.size() >= MaxStages) {
            auto victim = registry.stages.end();
            for (auto entry = registry.stages.begin(); entry != registry.stages.end(); ++entry) {
                if (!entry->second->active && entry->second->state != UbState::Computing &&
                    (victim == registry.stages.end() || entry->second->touched < victim->second->touched)) {
                    victim = entry;
                }
            }
            if (victim == registry.stages.end()) {
                return;
            }
            registry.stages.erase(victim);
        }
        uint64_t hash = 14695981039346656037ULL;
        for (unsigned char byte : id.stageKey) {
            hash = (hash ^ byte) * 1099511628211ULL;
        }
        for (unsigned shift = 0; shift < 32; shift += 8) {
            hash = (hash ^ ((static_cast<uint32_t>(id.stageAttempt) >> shift) & 0xFFu)) * 1099511628211ULL;
        }
        stage = std::make_shared<Stage>();
        stage->attempt = id.stageAttempt;
        stage->pilotR = registry.test.pilotRIndex >= 0 ? static_cast<uint32_t>(registry.test.pilotRIndex) :
                                                         static_cast<uint32_t>(hash % PilotSize);
        registry.stages.emplace(id.stageKey, stage);
    }
    stage->touched = ++registry.accessSerial;
    task.stage = stage;
    if (stage->frozen.load(std::memory_order_acquire) || task.fault.load(std::memory_order_acquire) ||
        (task.exit != UbExit::Missing && task.exit != UbExit::Success)) {
        ResetLocked(*stage, 0);
    }
    ++stage->active;
    stage->high = std::max(stage->high, stage->active);
    task.route = UbRoute::D;
    if (stage->state == UbState::Cold) {
        const auto pilotIndex = stage->seen++;
        if (!stage->pilotEnd || pilotIndex < stage->pilotEnd) {
            task.sample = Sample::Pilot;
        }
        if (pilotIndex == stage->pilotR) {
            task.route = UbRoute::R;
        }
    } else if (stage->state == UbState::Running && stage->liveR < stage->borrowLimit) {
        task.route = UbRoute::R;
        if (stage->issued < stage->borrowLimit) {
            ++stage->issued;
            task.sample = Sample::Round;
            task.sampleRound = stage->round;
        }
    }
    if (task.route == UbRoute::R) {
        ++stage->liveR;
    }
}

bool Finish(const OmniTaskMemoryPool* pool, const UbGuardTicket* ticket, const UbGuardCounters* syntheticCounters,
            UbExit exit, UbGuardReport* result) noexcept
{
    try {
        auto* registry = published.load(std::memory_order_acquire);
        if (!registry || !pool) {
            return false;
        }
        std::shared_ptr<Stage> bandStage;
        uint64_t bandRound = 0;
        Point2D bandRemote{};
        Point2D lowerBound{};
        Point2D upperBound{};
        Point2D bandWidth{};
        std::vector<Point2D> bandLocals;
        void (*publishHook)(void*) noexcept = nullptr;
        void* publishHookArg = nullptr;
        UbGuardReport out;
        auto scoreOf = [](const Point2D& sample, const Point2D& lower, const Point2D& upper,
                          const Point2D& margin) noexcept {
            return (sample.row < lower.row - margin.row && sample.byte < lower.byte - margin.byte) ? 1 :
                   (sample.row > upper.row + margin.row && sample.byte > upper.byte + margin.byte) ? -1 :
                                                                                                     0;
        };
        {
            std::lock_guard<std::mutex> lock(registry->mu);
            auto iter = registry->tasks.find(pool);
            if (iter == registry->tasks.end() || (ticket && (iter->second->generation != ticket->generation ||
                                                             iter->second->id.task != ticket->taskAttemptId))) {
                return false;
            }
            auto slot = std::move(iter->second);
            registry->tasks.erase(iter);
            slot->pool.store(nullptr, std::memory_order_release);
            // Finish runs from OmniTaskMemoryPool::~OmniTaskMemoryPool (noexcept) and must not block on activePins.
            // In-flight threads hold shared_ptr<TaskSlot> so map removal is memory-safe; when busy, skip reading
            // counters to avoid data races, still reclaim stage counts, and fail-closed the stage.
            const bool busy = slot->activePins.load(std::memory_order_acquire) != 0;
            out.route = slot->route;
            out.exit = syntheticCounters ? exit : slot->exit;
            if (!busy) {
                out.counters = syntheticCounters ? *syntheticCounters : slot->counters;
            }
            Point2D point{};
            if (out.counters.armANs > 0 && out.counters.sourceRows > 0 && out.counters.sourceBytes > 0) {
                const uint64_t rowDenom = out.counters.sourceRows > 0 ? out.counters.sourceRows : 1;
                const uint64_t byteDenom = out.counters.sourceBytes > 0 ? out.counters.sourceBytes : 1;
                point = {static_cast<double>(out.counters.armANs) / static_cast<double>(rowDenom),
                         static_cast<double>(out.counters.armANs) / static_cast<double>(byteDenom)};
            }
            out.valid = !busy && !slot->fault.load(std::memory_order_acquire) && out.exit == UbExit::Success &&
                        (syntheticCounters || (slot->opened > 0 && slot->opened == slot->exhausted)) && point.row > 0 &&
                        std::isfinite(point.row) && std::isfinite(point.byte);
            if (auto& stage = slot->stage) {
                stage->touched = ++registry->accessSerial;
                if (!stage->active || (slot->route == UbRoute::R && !stage->liveR)) {
                    out.valid = false;
                } else {
                    --stage->active;
                    if (slot->route == UbRoute::R) {
                        --stage->liveR;
                    }
                }
                if (stage->state == UbState::Cold && !stage->pilotEnd && stage->seen >= PilotSize) {
                    stage->pilotEnd = stage->seen;
                }
                if (!out.valid || stage->frozen.load(std::memory_order_acquire)) {
                    if (!out.valid) {
                        stage->frozen.store(true, std::memory_order_release);
                    }
                    if (stage->state == UbState::Cold || stage->state == UbState::Running) {
                        ResetLocked(*stage, 0);
                    }
                } else if (stage->state == UbState::Cold && slot->sample == Sample::Pilot) {
                    if (slot->route == UbRoute::R) {
                        stage->remote = point;
                    } else if (stage->locals.size() < MaxLocals) {
                        stage->locals.push_back(point);
                    } else {
                        out.valid = false;
                        stage->frozen.store(true, std::memory_order_release);
                        ResetLocked(*stage, 0);
                    }
                    if (out.valid && stage->pilotEnd) {
                        ++stage->received;
                        if (stage->received == stage->pilotEnd) {
                            stage->state = UbState::Computing;
                            bandStage = stage;
                            bandRound = stage->round;
                            bandRemote = stage->remote;
                            bandLocals = stage->locals;
                            publishHook = registry->test.publishHook;
                            publishHookArg = registry->test.publishHookArg;
                        }
                    }
                } else if (stage->state == UbState::Running && slot->sample == Sample::Round &&
                           slot->sampleRound == stage->round) {
                    out.score = scoreOf(point, stage->lowerBound, stage->upperBound, stage->bandWidth);
                    stage->sum += out.score;
                    ++stage->done;
                    if (stage->done == stage->borrowLimit) {
                        ResetLocked(*stage, static_cast<int64_t>(stage->borrowLimit) + stage->sum);
                    }
                }
                out = {out.counters,       stage->state, out.route, out.exit, stage->round,
                       stage->borrowLimit, stage->high,  out.valid, out.score};
            }
        }
        if (bandStage) {
            auto computeAxisBand = [&](double Point2D::* field) {
                const size_t count = bandLocals.size();
                const size_t half = count / 2;
                if (count < 2 || count >= MaxLocals) {
                    return false;
                }
                std::sort(bandLocals.begin(), bandLocals.end(),
                          [field](const auto& lhs, const auto& rhs) { return lhs.*field < rhs.*field; });
                const double lowerVal = (bandLocals[(half - 1) / 2].*field + bandLocals[half / 2].*field) / 2;
                const double upperVal =
                    (bandLocals[count - half + (half - 1) / 2].*field + bandLocals[count - half + half / 2].*field) / 2;
                lowerBound.*field = lowerVal;
                upperBound.*field = upperVal;
                bandWidth.*field = upperVal - lowerVal;
                return std::isfinite(lowerVal) && std::isfinite(upperVal) && lowerVal <= upperVal &&
                       std::isfinite(upperVal + (upperVal - lowerVal));
            };
            const bool bandValid = computeAxisBand(&Point2D::row) && computeAxisBand(&Point2D::byte);
            const int32_t pilotScore = bandValid ? scoreOf(bandRemote, lowerBound, upperBound, bandWidth) : 0;
            if (publishHook) {
                publishHook(publishHookArg);
            }
            std::lock_guard<std::mutex> lock(registry->mu);
            if (bandStage->round == bandRound && bandStage->state == UbState::Computing) {
                if (!bandValid || bandStage->frozen.load(std::memory_order_acquire)) {
                    out.valid = false;
                    ResetLocked(*bandStage, 0);
                } else {
                    bandStage->lowerBound = lowerBound;
                    bandStage->upperBound = upperBound;
                    bandStage->bandWidth = bandWidth;
                    out.score = pilotScore;
                    ResetLocked(*bandStage, pilotScore > 0 ? PilotSize : 0);
                }
                out = {out.counters,           bandStage->state, out.route, out.exit, bandStage->round,
                       bandStage->borrowLimit, bandStage->high,  out.valid, out.score};
            }
        }
        if (result) {
            *result = out;
        }
        return true;
    } catch (...) {
        return false;
    }
}

std::shared_ptr<TaskSlot> Pin(GuardFrame& frame, const OmniTaskMemoryPool* pool) noexcept
{
    if (!pool) {
        return nullptr;
    }
    for (auto* cursor = top; cursor; cursor = cursor->prev) {
        if (auto* existing = static_cast<TaskSlot*>(cursor->slot.get());
            existing && existing->pool.load(std::memory_order_acquire) == pool) {
            frame.slot = cursor->slot;
            return std::static_pointer_cast<TaskSlot>(cursor->slot);
        }
    }
    auto* registry = published.load(std::memory_order_acquire);
    std::shared_ptr<TaskSlot> slot;
    if (registry) {
        std::lock_guard<std::mutex> lock(registry->mu);
        if (auto iter = registry->tasks.find(pool); iter != registry->tasks.end()) {
            slot = iter->second;
            slot->activePins.fetch_add(1, std::memory_order_acq_rel);
        }
    }
    if (!slot) {
        return nullptr;
    }
    if (slot->owner.exchange(true, std::memory_order_acq_rel)) {
        Poison(*slot);
        slot->activePins.fetch_sub(1, std::memory_order_release);
        return nullptr;
    }
    frame.slot = slot;
    frame.flags |= Pinned;
    return slot;
}

void PushFrame(GuardFrame& frame, uint32_t frameFlags, TaskSlot* timeSlot) noexcept
{
    frame.flags |= Active | frameFlags;
    frame.prev = top;
    frame.uncaught = std::uncaught_exceptions();
    top = &frame;
    if (!timeSlot) {
        return;
    }
    for (auto* cursor = frame.prev; cursor; cursor = cursor->prev) {
        if (cursor->slot.get() == timeSlot && (cursor->flags & Timed)) {
            return;
        }
    }
    frame.flags |= Timed;
    frame.beginWall =
        testWallNs >= 0 ?
            testWallNs :
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
                .count();
}
} // namespace

GuardFrame::~GuardFrame() noexcept
{
    if (!(flags & Active)) {
        return;
    }
    auto* slotPtr = static_cast<TaskSlot*>(slot.get());
    if (top == this) {
        top = prev;
    } else {
        for (GuardFrame** cursor = &top; *cursor != nullptr; cursor = &(*cursor)->prev) {
            if (*cursor == this) {
                *cursor = prev;
                break;
            }
        }
        if (slotPtr) {
            Poison(*slotPtr);
        }
    }
    if (!slotPtr) {
        return;
    }
    if (flags & Timed) {
        const int64_t nowWallNs = testWallNs >= 0 ? testWallNs :
                                                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                        std::chrono::steady_clock::now().time_since_epoch())
                                                        .count();
        const uint64_t deltaNs =
            (beginWall >= 0 && nowWallNs >= beginWall) ? static_cast<uint64_t>(nowWallNs - beginWall) : 0;
        if (beginWall < 0 || nowWallNs < beginWall || deltaNs > UINT64_MAX - slotPtr->counters.armANs) {
            Poison(*slotPtr);
        } else {
            slotPtr->counters.armANs += deltaNs;
        }
    }
    if ((flags & Source) && slotPtr->sourceDepth > 0) {
        --slotPtr->sourceDepth;
    }
    if (flags & ChildSource) {
        slotPtr->skipSource = true;
    }
    if (std::uncaught_exceptions() > uncaught || (flags & Planning)) {
        Poison(*slotPtr);
    }
    if (flags & Pinned) {
        slotPtr->owner.store(false, std::memory_order_release);
        slotPtr->activePins.fetch_sub(1, std::memory_order_release);
    }
}

UbGuardMode GetUbGuardMode() noexcept
{
    if (const int overrideMode = modeOverride.load(std::memory_order_acquire); overrideMode >= 0) {
        return static_cast<UbGuardMode>(overrideMode);
    }
    // Parse the environment variable once per process and cache as enum; hot paths never do string checks.
    static const UbGuardMode cachedMode = []() noexcept {
        const auto* envValue = std::getenv("OMNI_UB_BORROW_GUARD");
        if (!envValue) {
            return UbGuardMode::Off;
        }
        if (std::strcmp(envValue, "observe") == 0) {
            return UbGuardMode::Observe;
        }
        if (std::strcmp(envValue, "force_local") == 0) {
            return UbGuardMode::ForceLocal;
        }
        if (std::strcmp(envValue, "enforce") == 0) {
            return UbGuardMode::Enforce;
        }
        return UbGuardMode::Off;
    }();
    return cachedMode;
}

void DestroyTaskGuard(const OmniTaskMemoryPool* pool) noexcept
{
    (void)Finish(pool, nullptr, nullptr, UbExit::Missing, nullptr);
}

void InvalidateGuard() noexcept
{
    if (top && top->slot) {
        Poison(*static_cast<TaskSlot*>(top->slot.get()));
    }
}

UbGuardTicket BindTaskGuardIdentity(OmniTaskMemoryPool* pool, const UbGuardIdentity& id) noexcept
{
    const auto mode = GetUbGuardMode();
    if (!pool || mode == UbGuardMode::Off) {
        return {};
    }
    try {
        auto isValidField = [](std::string_view field, bool optional) {
            return (optional || !field.empty()) && field != "unknown" && field.size() < MaxIdentityFieldLen &&
                   std::none_of(
                       field.begin(), field.end(),
                       [](unsigned char ch) { return ch <= ' ' || ch == 127 || ch == '='; });
        };
        if (id.stageId < 0 || id.stageAttempt < 0 || id.partitionId < 0 || id.attemptNumber < 0 ||
            id.taskAttemptId < 0 || id.isSpeculative < UbSpeculative::Unknown ||
            id.isSpeculative > UbSpeculative::Yes || !isValidField(id.appId, false) ||
            !isValidField(id.appAttempt, true) || !isValidField(id.executorId, false)) {
            std::fprintf(stderr,
                         "[UbBorrowGuard] BindTaskGuardIdentity rejected invalid identity "
                         "(stageId=%d, stageAttempt=%d, partitionId=%d, attempt=%d, taskAttemptId=%lld)\n",
                         id.stageId, id.stageAttempt, id.partitionId, id.attemptNumber,
                         static_cast<long long>(id.taskAttemptId));
            return {};
        }
        std::string stageKey;
        stageKey.reserve(id.appId.size() + id.appAttempt.size() + id.executorId.size() + StageKeyExtraReserve);
        stageKey.append(id.appId)
            .append(1, '\0')
            .append(id.appAttempt)
            .append(1, '\0')
            .append(id.executorId)
            .append(1, '\0')
            .append(std::to_string(id.stageId));
        Identity owned{std::move(stageKey), id.stageAttempt,  id.partitionId,
                       id.attemptNumber,    id.taskAttemptId, id.isSpeculative};
        auto& registry = Reg();
        std::lock_guard<std::mutex> lock(registry.mu);
        if (auto iter = registry.tasks.find(pool); iter != registry.tasks.end()) {
            if (iter->second->id == owned) {
                return UbGuardTicket{pool, iter->second->generation, owned.task};
            }
            std::fprintf(stderr,
                         "[UbBorrowGuard] BindTaskGuardIdentity rejected conflicting pool binding "
                         "(taskAttemptId=%lld)\n",
                         static_cast<long long>(owned.task));
            return {};
        }
        if (std::any_of(registry.tasks.begin(), registry.tasks.end(),
                        [&](const auto& entry) { return entry.second->id == owned; })) {
            std::fprintf(stderr,
                         "[UbBorrowGuard] BindTaskGuardIdentity rejected duplicate task identity "
                         "(taskAttemptId=%lld)\n",
                         static_cast<long long>(owned.task));
            return {};
        }
        auto slot = std::make_shared<TaskSlot>();
        slot->pool.store(pool, std::memory_order_release);
        slot->id = std::move(owned);
        slot->generation = ++registry.taskSerial;
        slot->mode = mode;
        registry.tasks.emplace(pool, slot);
        return UbGuardTicket{pool, slot->generation, slot->id.task};
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "[UbBorrowGuard] BindTaskGuardIdentity failed with exception: %s\n", ex.what());
        return {};
    } catch (...) {
        std::fprintf(stderr, "[UbBorrowGuard] BindTaskGuardIdentity failed with unknown exception\n");
        return {};
    }
}

UbGuardTicket LookupTaskGuardTicket(const OmniTaskMemoryPool* pool, int64_t attempt) noexcept
{
    return attempt < 0 ?
               UbGuardTicket{} :
               WithTask<UbGuardTicket>(
                   pool, nullptr, {},
                   [&](Registry&, TaskSlot& slot) {
                       return slot.id.task == attempt ? UbGuardTicket{pool, slot.generation, attempt} : UbGuardTicket{};
                   });
}

void SetTaskGuardOutcome(UbGuardTicket ticket, UbExit outcome) noexcept
{
    if (!ticket.generation || outcome == UbExit::Missing || outcome > UbExit::Early) {
        return;
    }
    (void)WithTask<bool>(ticket.pool, &ticket, false, [&](Registry&, TaskSlot& slot) {
        if (slot.exit != UbExit::Missing) {
            return false;
        }
        slot.exit = outcome;
        if (outcome != UbExit::Success && slot.stage) {
            slot.stage->frozen.store(true, std::memory_order_release);
            if (slot.stage->state != UbState::Computing) {
                ResetLocked(*slot.stage, 0);
            }
        }
        return true;
    });
}

bool UbPreferBorrow(const OmniTaskMemoryPool* pool) noexcept
{
    if (!UbBorrowAllowed(pool)) {
        return false;
    }
    auto* slot = top ? static_cast<TaskSlot*>(top->slot.get()) : nullptr;
    if (!slot || slot->pool.load(std::memory_order_acquire) != pool || slot->route != UbRoute::D) {
        return true;
    }
    const auto activeCall = op::CurrentActiveOperatorCall();
    for (auto* cursor = top; cursor && cursor->slot.get() == slot && !(cursor->flags & Kernel); cursor = cursor->prev) {
        if (cursor->flags & Call) {
            return !(cursor->flags & Local) || cursor->op != activeCall.op || cursor->grant != activeCall.ub;
        }
    }
    return true;
}

bool UbTaskPrefersLocal(const OmniTaskMemoryPool* pool) noexcept
{
    if (auto* slot = top ? static_cast<TaskSlot*>(top->slot.get()) : nullptr;
        pool && slot && slot->pool.load(std::memory_order_acquire) == pool) {
        return slot->route == UbRoute::D;
    }
    return WithTask<bool>(pool, nullptr, false, [](Registry&, TaskSlot& slot) { return slot.route == UbRoute::D; });
}

UbGuardKernelScope::UbGuardKernelScope(OmniTaskMemoryPool* pool, const void*, bool first) noexcept
{
    if (!published.load(std::memory_order_acquire)) {
        return;
    }
    auto slot = Pin(*this, pool);
    if (!slot && !top) {
        return;
    }
    PushFrame(*this, Kernel | (slot && first ? Planning : 0u) | (slot && slot->sourceDepth > 0 ? ChildSource : 0u),
              nullptr);
    if (slot && first) {
        ++slot->opened;
    }
}

void NoteGuardOperator(const op::Operator* node, bool eligible) noexcept
{
    if (!top || !top->slot || !(top->flags & Planning) || !node || !eligible) {
        return;
    }
    auto& slot = *static_cast<TaskSlot*>(top->slot.get());
    if (std::find(slot.nodes.begin(), slot.nodes.end(), node) == slot.nodes.end()) {
        try {
            slot.nodes.push_back(node);
        } catch (...) {
            Poison(slot);
        }
    }
}

void UbGuardKernelScope::PlanReady() noexcept
{
    if (!(flags & Planning)) {
        return;
    }
    flags &= ~Planning;
    auto& slotRef = *static_cast<TaskSlot*>(slot.get());
    if (slotRef.decided || slotRef.nodes.empty()) {
        return;
    }
    auto* registry = published.load(std::memory_order_acquire);
    const auto* pool = slotRef.pool.load(std::memory_order_acquire);
    const bool guardEligible = slotRef.mode == UbGuardMode::Observe || registry->test.emulateDynamicRemoteOnly ||
                               (pool && pool->getListener() && UbBackendCompiled() && detail::GuardBackendRemoteOnly());
    try {
        std::lock_guard<std::mutex> lock(registry->mu);
        if (slotRef.pool.load(std::memory_order_acquire) == pool && pool) {
            if (guardEligible) {
                AdmitLocked(*registry, slotRef);
            } else {
                slotRef.decided = true;
            }
        }
    } catch (...) {
        Poison(slotRef);
    }
}

void UbGuardKernelScope::Exhausted() noexcept
{
    if (auto* slotPtr = static_cast<TaskSlot*>(slot.get()); slotPtr && !(flags & Finished)) {
        flags |= Finished;
        ++slotPtr->exhausted;
    }
}

UbGuardCallScope::UbGuardCallScope(const OmniTaskMemoryPool* pool, const op::Operator* node,
                                   const OperatorUbReservation* reservation, bool timed, bool source) noexcept
{
    if (!top) {
        return;
    }
    auto* topSlot = static_cast<TaskSlot*>(top->slot.get());
    auto* matchedSlot = (topSlot && topSlot->pool.load(std::memory_order_acquire) == pool) ? topSlot : nullptr;
    slot = matchedSlot ? top->slot : nullptr;
    op = node;
    grant = reservation;
    uint32_t frameFlags =
        Call | ((matchedSlot && node && reservation && matchedSlot->route == UbRoute::D &&
                 std::find(matchedSlot->nodes.begin(), matchedSlot->nodes.end(), node) != matchedSlot->nodes.end()) ?
                    Local :
                    0u);
    if (matchedSlot && source) {
        frameFlags |= Source;
        ++matchedSlot->sourceDepth;
        matchedSlot->skipSource = false;
    }
    PushFrame(*this, frameFlags, (matchedSlot && !source && timed) ? matchedSlot : nullptr);
}

UbGuardDonorScope::UbGuardDonorScope(const OmniTaskMemoryPool* pool) noexcept
{
    if (auto slot = Pin(*this, pool); slot || top) {
        PushFrame(*this, 0, slot.get());
    }
}

void RecordGuardSource(int64_t rows, uint64_t bytes) noexcept
{
    auto* slot = top ? static_cast<TaskSlot*>(top->slot.get()) : nullptr;
    if (!slot) {
        return;
    }
    if (slot->skipSource) {
        slot->skipSource = false;
        return;
    }
    if (rows < 0 || static_cast<uint64_t>(rows) > UINT64_MAX - slot->counters.sourceRows ||
        bytes > UINT64_MAX - slot->counters.sourceBytes) {
        return Poison(*slot);
    }
    slot->counters.sourceRows += static_cast<uint64_t>(rows);
    slot->counters.sourceBytes += bytes;
}

namespace guardtest {
static void ResetTest(Registry& registry, TestConfig cfg, int mode) noexcept
{
    std::lock_guard<std::mutex> lock(registry.mu);
    registry.stages.clear();
    registry.tasks.clear();
    registry.test = cfg;
    testWallNs = -1;
    modeOverride.store(mode, std::memory_order_release);
}

ScopedGuardTestConfig::ScopedGuardTestConfig(TestConfig cfg) noexcept
{
    ResetTest(Reg(), cfg, static_cast<int>(cfg.mode));
}

ScopedGuardTestConfig::~ScopedGuardTestConfig() noexcept
{
    if (auto* registry = published.load(std::memory_order_acquire)) {
        ResetTest(*registry, {}, -1);
    }
}

UbGuardTicket BindForTest(OmniTaskMemoryPool* pool, const UbGuardIdentity& id) noexcept
{
    return BindTaskGuardIdentity(pool, id);
}

bool AdmitForTest(UbGuardTicket ticket, bool eligible) noexcept
{
    return WithTask<bool>(ticket.pool, &ticket, false, [&](Registry& registry, TaskSlot& slot) {
        return eligible ? (AdmitLocked(registry, slot), true) : (slot.decided = true);
    });
}

bool CompleteForTest(UbGuardTicket ticket, const UbGuardCounters& counters, UbExit exitStatus,
                     UbGuardReport* out) noexcept
{
    return Finish(ticket.pool, &ticket, &counters, exitStatus, out);
}

bool ReadTaskForTest(UbGuardTicket ticket, UbGuardReport* out) noexcept
{
    return out && WithTask<bool>(ticket.pool, &ticket, false, [&](Registry&, TaskSlot& slot) {
               *out = {slot.counters,
                       slot.stage ? slot.stage->state : UbState::Cold,
                       slot.route,
                       slot.exit,
                       slot.stage ? slot.stage->round : 0,
                       slot.stage ? slot.stage->borrowLimit : 0,
                       slot.stage ? slot.stage->high : 0};
               return true;
           });
}

void SetClockForTest(int64_t wallNs) noexcept
{
    testWallNs = wallNs;
}
} // namespace guardtest
} // namespace omniruntime::mem
