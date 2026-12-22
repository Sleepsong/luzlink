// S12.5 FrameBudgetGovernor & TrafficLog phase-average unit tests.
#include "luzlink/perf.h"

static void testPerfBudget() {
    // 1. Sub-1 ms normal operation stays at full quality (level 0, slice 5, 100% traffic budget).
    {
        FrameBudgetGovernor g;
        g.reset(1000);
        for (uint32_t t = 1000; t <= 4000; t += 50) g.observeTick(620, t);
        const auto s = g.stats();
        CHECK(s.dampenLevel == 0);
        CHECK(s.ambientSliceCap == 5);
        CHECK(s.emaTickUs >= 600 && s.emaTickUs <= 640);
        CHECK(s.dampenTransitions == 0);
        CHECK(g.effectiveAmbientBudget(24) == 24);
        CHECK(g.samplePeriodMs(EntityPriority::PlayerVehicle, true, 5.f) == 30u);
        CHECK(g.samplePeriodMs(EntityPriority::Mission, false, 40.f) == 50u);
        CHECK(g.samplePeriodMs(EntityPriority::Mission, false, 120.f) == 120u);
        CHECK(g.samplePeriodMs(EntityPriority::Interacted, false, 20.f) == 85u);
        CHECK(g.samplePeriodMs(EntityPriority::Interacted, false, 80.f) == 160u);
        CHECK(g.samplePeriodMs(EntityPriority::Ambient, false, 30.f) == 200u);
        CHECK(g.samplePeriodMs(EntityPriority::Ambient, false, 90.f) == 350u);
        CHECK(g.samplePeriodMs(EntityPriority::Ambient, false, 30.f, true) == 80u);  // a car on the road
        CHECK(g.samplePeriodMs(EntityPriority::Ambient, false, 90.f, true) == 120u);
        CHECK(g.slowFlagsPeriodMs(EntityPriority::PlayerVehicle, true) == 200u);
        CHECK(g.slowFlagsPeriodMs(EntityPriority::Interacted, false) == 300u);
        CHECK(g.slowFlagsPeriodMs(EntityPriority::Ambient, false) == 500u);
        CHECK(!g.allowHeavyDesc(true));
        CHECK(g.allowHeavyDesc(false));
        CHECK(g.stats().heavyDeferrals == 1);
    }

    // 2. Ignored connect/spawn spikes and isolated one-frame OS hitches do not falsely dampen.
    {
        FrameBudgetGovernor g;
        g.reset(1000);
        g.observeTick(500, 1000);
        g.observeTick(40000, 1050, true);  // ignored connect spike
        CHECK(g.stats().emaTickUs == 500);
        CHECK(g.dampenLevel() == 0);
        // Single 90 ms OS alt-tab hitch clamped to 50 ms then followed by normal 500 us ticks decays before 1.5 s hold.
        g.observeTick(90000, 1100, false);
        for (uint32_t t = 1150; t <= 3000; t += 50) g.observeTick(500, t);
        CHECK(g.dampenLevel() == 0);
        CHECK(g.stats().emaTickUs < 900);
    }

    // 3. Sustained overload steps 0 -> 1 -> 2, preserves PlayerVehicle 30 ms, and smoothly recovers 2 -> 1 -> 0 across wrap.
    {
        FrameBudgetGovernor g;
        uint32_t t = 0xFFFFF800u;  // wraps past 0 during test!
        g.reset(t);
        // Enter level 1: EMA > 1500 us held >= 1500 ms.
        for (int i = 0; i < 60; ++i, t += 50) g.observeTick(1900, t);
        CHECK(g.dampenLevel() == 1);
        CHECK(g.maxOwnedSamplesPerTick() == 3);
        CHECK(g.effectiveAmbientBudget(24) == 24);  // still 100% traffic at level 1!
        CHECK(g.samplePeriodMs(EntityPriority::PlayerVehicle, true, 10.f) == 30u);
        CHECK(g.samplePeriodMs(EntityPriority::Ambient, false, 30.f) == 300u);  // 1.5x

        // Enter level 2: EMA > 2500 us held >= 2500 ms.
        for (int i = 0; i < 90; ++i, t += 50) g.observeTick(3400, t);
        CHECK(g.dampenLevel() == 2);
        CHECK(g.maxOwnedSamplesPerTick() == 2);
        CHECK(g.effectiveAmbientBudget(24) == 18);  // 75% floor (min 12)
        CHECK(g.effectiveAmbientBudget(10) == 10);
        CHECK(g.samplePeriodMs(EntityPriority::PlayerVehicle, true, 10.f) == 30u);
        CHECK(g.samplePeriodMs(EntityPriority::Ambient, false, 30.f) == 400u);  // 2x

        // Recover 2 -> 1 after >= 3000 ms below 900 us.
        for (int i = 0; i < 80; ++i, t += 50) g.observeTick(550, t);
        CHECK(g.dampenLevel() == 1);
        // Recover 1 -> 0 after another >= 3000 ms below 900 us.
        for (int i = 0; i < 80; ++i, t += 50) g.observeTick(550, t);
        CHECK(g.dampenLevel() == 0);
        CHECK(g.maxOwnedSamplesPerTick() == 5);
        CHECK(g.effectiveAmbientBudget(24) == 24);
        CHECK(g.stats().dampenTransitions == 4);
    }

    // 4. TrafficLog computes exact per-second phase averages alongside peak phases and resets cleanly.
    {
        TrafficLog log;
        Link::Stats st{};
        log.advance(1000, st, 1.f, SyncLevel::Ok);
        TickPhasesUs p1{};
        p1.pollNet = 100; p1.controllers = 200; p1.shared = 400; p1.worldState = 20;
        p1.sendLocal = 100; p1.draw = 40; p1.flushNet = 80; p1.total = 940;
        TickPhasesUs p2{};
        p2.pollNet = 200; p2.controllers = 400; p2.shared = 800; p2.worldState = 40;
        p2.sendLocal = 300; p2.draw = 60; p2.flushNet = 120; p2.total = 1920;
        log.onFrame(Sample::Interpolated, 0.1f, 0.05f, false, p1.total, &p1);
        log.onFrame(Sample::Interpolated, 0.2f, 0.05f, false, p2.total, &p2);
        CHECK(log.advance(2000, st, 1.f, SyncLevel::Ok));
        const auto& sec = log.latest();
        CHECK(sec.tickAvgPhasesUs.pollNet == 150);
        CHECK(sec.tickAvgPhasesUs.controllers == 300);
        CHECK(sec.tickAvgPhasesUs.shared == 600);
        CHECK(sec.tickAvgPhasesUs.worldState == 30);
        CHECK(sec.tickAvgPhasesUs.sendLocal == 200);
        CHECK(sec.tickAvgPhasesUs.draw == 50);
        CHECK(sec.tickAvgPhasesUs.flushNet == 100);
        CHECK(sec.tickAvgPhasesUs.total == 1430);
        CHECK(sec.tickPeakPhasesUs.shared == 800);
        CHECK(sec.tickPeakPhasesUs.total == 1920);
        // Next empty second clears phase averages.
        CHECK(log.advance(3000, st, 1.f, SyncLevel::Ok));
        CHECK(log.latest().tickAvgPhasesUs.shared == 0);
        CHECK(log.latest().tickPeakPhasesUs.shared == 0);
    }
}
