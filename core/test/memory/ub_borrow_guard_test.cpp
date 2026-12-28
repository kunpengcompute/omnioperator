/* Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved. */
#include <gtest/gtest.h>
#include <array>

#include "memory/omni_task_memory_pool.h"
#include "memory/ub_borrow_guard.h"
#include "operator/operator.h"
#include "operator/reclaim_context.h"

namespace omniruntime::mem {
namespace {

UbGuardIdentity Id(int32_t st, int32_t sa, int32_t p, int64_t tid, int32_t att = 0,
                   UbSpeculative sp = UbSpeculative::No)
{
    return {"app", "1", "exec1", st, sa, p, att, tid, sp};
}

UbGuardTicket AdmitOne(OmniTaskMemoryPool& p, const UbGuardIdentity& id)
{
    auto tk = guardtest::BindForTest(&p, id);
    EXPECT_TRUE(guardtest::AdmitForTest(tk));
    return tk;
}

UbGuardReport RunBatch(int32_t st, int32_t sa, int64_t tid, const std::array<uint64_t, 4>& ns,
                       UbGuardTicket* peerTk = nullptr, OmniTaskMemoryPool* peerPool = nullptr)
{
    OmniTaskMemoryPool p0(nullptr), p1(nullptr), p2(nullptr), p3(nullptr);
    std::array<OmniTaskMemoryPool*, 4> pools{&p0, &p1, &p2, &p3};
    std::array<UbGuardTicket, 4> tks;
    for (int i = 0; i < 4; ++i)
        tks[i] = AdmitOne(*pools[i], Id(st, sa, i, tid + i));
    UbGuardReport last;
    for (int i = 0; i < 4; ++i) {
        EXPECT_TRUE(guardtest::CompleteForTest(tks[i], {ns[i], 1000, 10000}, UbExit::Success, &last));
        if (i == 0 && peerTk && peerPool)
            *peerTk = AdmitOne(*peerPool, Id(st, sa, 4, tid + 4));
    }
    return last;
}

TEST(UbBorrowGuardTest, ModesIdentityAndOutcomeProtection)
{
    OmniTaskMemoryPool pool(nullptr);
    {
        guardtest::ScopedGuardTestConfig cfg({UbGuardMode::Off});
        EXPECT_EQ(BindTaskGuardIdentity(&pool, Id(1, 0, 0, 1)).generation, 0u);
    }
    {
        guardtest::ScopedGuardTestConfig cfg({UbGuardMode::Observe, true, 0});
        EXPECT_EQ(BindTaskGuardIdentity(&pool, {"", "1", "e", 1, 0, 0, 0, 1}).generation, 0u);
        auto tk = AdmitOne(pool, Id(1, 0, 0, 10));
        EXPECT_TRUE(tk.generation > 0u && LookupTaskGuardTicket(&pool, 10).generation == tk.generation);
        SetTaskGuardOutcome(tk, UbExit::Cancelled);
        SetTaskGuardOutcome(tk, UbExit::Success);
        UbGuardReport rep;
        ASSERT_TRUE(guardtest::ReadTaskForTest(tk, &rep));
        EXPECT_TRUE(rep.route == UbRoute::Legacy && rep.exit == UbExit::Cancelled);
        DestroyTaskGuard(&pool);
        auto tk2 = guardtest::BindForTest(&pool, Id(1, 0, 0, 10));
        SetTaskGuardOutcome(tk, UbExit::Failed);
        ASSERT_TRUE(guardtest::ReadTaskForTest(tk2, &rep));
        EXPECT_TRUE(tk2.generation > tk.generation && rep.exit == UbExit::Missing);
    }
    guardtest::ScopedGuardTestConfig cfg({UbGuardMode::ForceLocal, true, 0});
    AdmitOne(pool, Id(2, 0, 0, 20));
    EXPECT_TRUE(UbTaskPrefersLocal(&pool));
}

TEST(UbBorrowGuardTest, PilotWinRunningScalingRegressionAndStaleStage)
{
    guardtest::ScopedGuardTestConfig cfg({UbGuardMode::Enforce, true, 0});
    auto rep = RunBatch(5, 0, 100, {500, 950, 1000, 1050});
    EXPECT_TRUE(rep.state == UbState::Running && rep.k == 4u && rep.score == 1);
    rep = RunBatch(5, 0, 200, {2000, 2000, 2000, 2000});
    EXPECT_TRUE(rep.state == UbState::Closed && rep.k == 0u);
    OmniTaskMemoryPool pC(nullptr), pF(nullptr), pS(nullptr);
    AdmitOne(pC, Id(5, 0, 9, 300));
    UbGuardReport rf;
    ASSERT_TRUE(guardtest::ReadTaskForTest(AdmitOne(pF, Id(5, 1, 0, 301)), &rf));
    AdmitOne(pS, Id(5, 0, 1, 302));
    EXPECT_TRUE(UbTaskPrefersLocal(&pC) && rf.route == UbRoute::R && UbTaskPrefersLocal(&pS));
}

TEST(UbBorrowGuardTest, PilotRegressionRetryInvalidAndPublishFreezeRace)
{
    {
        guardtest::ScopedGuardTestConfig cfg({UbGuardMode::Enforce, true, 0});
        auto rep = RunBatch(6, 0, 400, {2000, 950, 1000, 1050});
        EXPECT_TRUE(rep.state == UbState::Closed && rep.score == -1);
        OmniTaskMemoryPool pR(nullptr), pS(nullptr), pF(nullptr);
        AdmitOne(pR, Id(7, 0, 0, 500, 1));
        AdmitOne(pS, Id(7, 0, 1, 501, 0, UbSpeculative::Yes));
        EXPECT_TRUE(UbTaskPrefersLocal(&pR) && UbTaskPrefersLocal(&pS));
        ASSERT_TRUE(guardtest::CompleteForTest(AdmitOne(pF, Id(8, 0, 0, 502)), {100, 10, 100}, UbExit::Failed, &rep));
        EXPECT_TRUE(!rep.valid && rep.state == UbState::Closed);
    }
    UbGuardTicket peer{};
    OmniTaskMemoryPool peerPool(nullptr);
    auto hook = [](void* arg) noexcept {
        SetTaskGuardOutcome(*static_cast<UbGuardTicket*>(arg), UbExit::Failed);
    };
    guardtest::ScopedGuardTestConfig cfg({UbGuardMode::Enforce, true, 0, hook, &peer});
    auto rep = RunBatch(9, 0, 600, {500, 950, 1000, 1050}, &peer, &peerPool);
    EXPECT_TRUE(rep.state == UbState::Closed && !rep.valid);
}

class TestBorrowOp final : public op::Operator {
public:
    explicit TestBorrowOp(OmniTaskMemoryPool* pool) : op::Operator(pool)
    {
        setUbBorrowEnabled(true);
    }
    int32_t AddInput(vec::VectorBatch*) override
    {
        return 0;
    }
    int32_t GetOutput(vec::VectorBatch**) override
    {
        return 0;
    }
};

TEST(UbBorrowGuardTest, TlsTimingControlledRouteDonorIsolationAndSourceDedup)
{
    guardtest::ScopedGuardTestConfig cfg({UbGuardMode::ForceLocal, true, 0});
    OmniTaskMemoryPool p1(nullptr), p2(nullptr);
    auto tk1 = guardtest::BindForTest(&p1, Id(10, 0, 0, 700)), tk2 = guardtest::BindForTest(&p2, Id(10, 0, 1, 701));
    int fakeK = 0;
    int fakeC = 0;
    TestBorrowOp fakeOp(&p1);
    TestBorrowOp otherOp(&p1);
    guardtest::SetClockForTest(100);
    {
        UbGuardKernelScope k1(&p1, &fakeK, true);
        NoteGuardOperator(&fakeOp, true);
        k1.PlanReady();
        {
            UbGuardCallScope src(&p1, &fakeOp, nullptr, true, true);
            {
                UbGuardKernelScope child(&p1, &fakeC, false);
                RecordGuardSource(50, 500);
            }
            RecordGuardSource(10, 100);
        }
        {
            op::ActiveOperatorCallSection act(&fakeOp, "AddInput", "Agg", true);
            UbGuardCallScope opCall(&p1, &fakeOp, op::CurrentActiveOperatorCall().ub, true, false);
            EXPECT_FALSE(UbPreferBorrow(&p1));
            guardtest::SetClockForTest(160);
            {
                UbGuardDonorScope donor(&p2);
                guardtest::SetClockForTest(200);
            }
            guardtest::SetClockForTest(250);
        }
        {
            op::ActiveOperatorCallSection act(&otherOp, "AddInput", "Other", true);
            UbGuardCallScope opCall(&p1, &otherOp, op::CurrentActiveOperatorCall().ub, false, false);
            EXPECT_TRUE(UbPreferBorrow(&p1));
        }
        k1.Exhausted();
    }
    UbGuardReport r1, r2;
    ASSERT_TRUE(guardtest::ReadTaskForTest(tk1, &r1) && guardtest::ReadTaskForTest(tk2, &r2));
    EXPECT_TRUE(r1.counters.armANs == 150u && r1.counters.sourceRows == 50u && r2.counters.armANs == 40u);
}
} // namespace
} // namespace omniruntime::mem
