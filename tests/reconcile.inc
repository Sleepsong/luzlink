// S1.7 and OV-02: no natives, deterministic even at low script tick rates.
static void testReconciliation() {
    PauseFreeze freeze;
    CHECK(freeze.step(false, false) == FreezeAction::None);
    CHECK(freeze.step(true, false) == FreezeAction::Freeze);
    CHECK(freeze.step(true, true) == FreezeAction::None);
    CHECK(freeze.step(false, false) == FreezeAction::Thaw);
    CHECK(freeze.step(false, false) == FreezeAction::None);
    CHECK(freeze.step(true, true) == FreezeAction::None);
    CHECK(freeze.step(false, false) == FreezeAction::None);
    CHECK(freeze.step(true, false) == FreezeAction::Freeze);
    CHECK(freeze.step(false, true) == FreezeAction::None);
    CHECK(!freeze.active && !freeze.owned);

    CHECK(near(snapRadius(0), 6, .001f) && near(snapRadius(4), 9, .001f));
    CHECK(near(snapRadius(8), 12, .001f) && near(snapRadius(30), 12, .001f));
    const auto close = reconcile({2.499f, 0, 0}, {}, .1f);
    CHECK(close.mode == Correction::VelocityBlend && length(close.displacement) == 0.f && close.velocity.x > 0);
    CHECK(reconcile({0, 0, 2.49f}, {}, .05f).mode == Correction::VelocityBlend);
    CHECK(reconcile({2.5f, 0, 0}, {}, .05f).mode == Correction::SmoothLerp);
    const auto six = reconcile({6, 0, 0}, {}, .05f);
    CHECK(six.mode == Correction::SmoothLerp && six.displacement.x > 0 && six.displacement.x < 1.f);
    CHECK(six.velocity.x > 0 && six.velocity.x <= 8);
    CHECK(reconcile({6.01f, 0, 0}, {}, .05f).mode == Correction::HardSnap);
    CHECK(reconcile({8, 0, 0}, {8, 0, 0}, .05f).mode == Correction::SmoothLerp);
    CHECK(reconcile({12, 0, 0}, {8, 0, 0}, .05f).mode == Correction::SmoothLerp);
    CHECK(reconcile({12.01f, 0, 0}, {9, 0, 0}, .05f).mode == Correction::HardSnap);
    CHECK(near(reconcile({6,0,0}, {}, 5).displacement, reconcile({6,0,0}, {}, .1f).displacement, .0001f));
    CHECK(length(reconcile({4,0,0}, {}, 0).displacement) == 0);
    CHECK(length(reconcile({}, {}, .04f).velocity) == 0);
    // Compare 17/18.5/21 Hz against 60 Hz. No hard snap on an 8 m sprint lag, even after a reversal.
    for (float hz : {17.f, 18.5f, 21.f, 60.f}) {
        Vec3 miss{8,0,0};
        bool clean = true;
        for (int i = 0; i < int(hz * 2); ++i) {
            const Vec3 v{i < hz ? 8.f : -8.f,0,0};
            const auto fix = reconcile(miss, v, 1.f / hz);
            clean &= fix.mode != Correction::HardSnap && (length(miss) >= 2.5f || !length(fix.displacement));
            miss = miss - fix.displacement - (fix.velocity - v) * (1.f / hz);
        }
        CHECK(clean && length(miss) < .15f);
    }
    CHECK(near(SyncMonitor::localThreshold(8), 7.8f, .001f));
    CHECK(near(SyncMonitor::localThreshold(-1), 5, .001f));
    auto measured = [](float speed, float xy, float z) {
        SyncMonitor monitor;
        monitor.reset(100);
        for (uint32_t t = 150; t <= 3000; t += 50)
            monitor.onFrame(t, Sample::Interpolated, xy, z, true, false, false, speed);
        return monitor.evaluate(3000).level;
    };
    CHECK(measured(0, 6.07f, 0) == SyncLevel::Desync);
    CHECK(measured(8, 6.07f, 0) == SyncLevel::Drift);
    CHECK(measured(8, 8.1f, 0) == SyncLevel::Desync);
    CHECK(measured(25, 10, 0) == SyncLevel::Drift);
    CHECK(measured(25, 0, 4) == SyncLevel::Desync);

    // 1.2: PauseDebouncer suppresses <400 ms pause/resume flaps without adding resume latency.
    {
        PauseDebouncer db;
        CHECK(!db.paused() && db.onEvent(true, 1000) == PauseDebouncer::Edge::None);
        CHECK(db.tick(1350) == PauseDebouncer::Edge::None && !db.paused());
        CHECK(db.tick(1400) == PauseDebouncer::Edge::Paused && db.paused());
        // Resume is immediate (0 ms delay).
        CHECK(db.onEvent(false, 2000) == PauseDebouncer::Edge::Resumed && !db.paused());
        // Simulate 13.12. 1 ms TOCTOU flap right after resume -> completely suppressed!
        CHECK(db.onEvent(true, 2001) == PauseDebouncer::Edge::None && !db.paused());
        CHECK(db.onEvent(false, 2002) == PauseDebouncer::Edge::None && !db.paused());
        CHECK(db.suppressedFlaps() == 1u);
        CHECK(db.tick(2600) == PauseDebouncer::Edge::None && !db.paused());
    }

    // 1.3: PosHistory::speedAt & SyncMonitor::remoteThreshold scale gently above 20 m/s while keeping <=20 m/s exact.
    {
        CHECK(near(SyncMonitor::remoteThreshold(0.f), 6.0f, 0.001f));
        CHECK(near(SyncMonitor::remoteThreshold(20.f), 6.0f, 0.001f));
        CHECK(near(SyncMonitor::remoteThreshold(36.f), 10.0f, 0.001f));
        SyncMonitor sm;
        sm.reset(1000);
        // Driving fast at 36 m/s (130 km/h): 7.5 m mirror error is Drift, NOT false Desync; 11 m IS Desync!
        for (uint32_t t = 1000; t <= 2000; t += 50) sm.recordSelf(t, {(t - 1000) * 0.036f, 0.f, 0.f});
        LocalSyncState loc{};
        SyncCheckEvent fastDrift{};
        fastDrift.peerSampleTimeMs = 1500;
        fastDrift.peerSeenPos = {18.f + 7.5f, 0.f, 0.f};
        sm.onRemoteCheck(2000, fastDrift, loc);
        CHECK(sm.evaluate(2000).axes[static_cast<size_t>(SyncAxis::RemotePos)].level == SyncLevel::Drift);
        fastDrift.peerSeenPos = {18.f + 11.0f, 0.f, 0.f};
        sm.onRemoteCheck(2100, fastDrift, loc);
        CHECK(sm.evaluate(2100).axes[static_cast<size_t>(SyncAxis::RemotePos)].level == SyncLevel::Desync);
    }

    CoverHold hold;
    CHECK(hold.sample(Move::Still, {}, {}) == Move::Still);
    CHECK(hold.sample(Move::Cover, {}, {}) == Move::Cover);
    CHECK(hold.sample(Move::Still, {}, {}) == Move::Cover);
    CHECK(hold.sample(Move::Duck, {.2f,0,0}, {}) == Move::Cover);
    CHECK(hold.sample(Move::Walk, {2,0,0}, {}) == Move::Walk);
    hold.sample(Move::Cover, {}, {});
    CHECK(hold.sample(Move::Vehicle, {}, {}) == Move::Vehicle && !hold.active);
    const auto block = ragdollRequest();
    CHECK(block.size() == 16 && uint32_t(block[0]) == 0x4349E22Bu && block[0] >> 32 == 900 && block[1] == 1200);
    CHECK(std::all_of(block.begin() + 2, block.end(), [](uint64_t cell) { return !cell; }));
}
