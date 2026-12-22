static void testPopulation() {
    // 1. Wire round-trip, peekType, diag mapping, and strict bounds/junk rejection.
    {
        PopulationState s;
        s.timeMs = 987654u;
        s.mode = PopulationMode::NearShared;
        s.flags = kPopFlagSuppressVehicles | kPopFlagSuppressPeds | kPopFlagCongested;
        s.ambientBudget = 24;
        s.ambientVehicles = 10;
        s.ambientPeds = 8;
        s.enterDistM = 115;
        s.leaveDistM = 130;
        s.densityCapVeh = 0;
        s.densityCapPed = 12;
        s.seq = 7;

        Writer w;
        encode(s, w);
        CHECK(w.bytes().size() == 17);
        CHECK(peekType(w.bytes().data(), w.bytes().size()) == static_cast<uint8_t>(Msg::Population));
        CHECK(msgKindOf(static_cast<uint8_t>(Msg::Population)) == MsgKind::Population);
        CHECK(std::string(msgKindName(MsgKind::Population)) == "Population");

        Reader r(w.bytes().data() + 1, w.bytes().size() - 1);
        PopulationState d;
        CHECK(decode(r, d));
        CHECK(d == s);

        // Every truncated length fails cleanly.
        bool allTruncFail = true;
        for (size_t n = 1; n < w.bytes().size(); ++n) {
            Reader cut(w.bytes().data() + 1, n - 1);
            PopulationState tmp;
            if (decode(cut, tmp)) allTruncFail = false;
        }
        CHECK(allTruncFail);

        // Trailing extra byte fails.
        auto over = w.bytes();
        over.push_back(0);
        {
            Reader ro(over.data() + 1, over.size() - 1);
            PopulationState tmp;
            CHECK(!decode(ro, tmp));
        }

        // Invalid fields fail cleanly (mode, flags, budget > 32, enterDistM, leaveDistM < enterDistM).
        auto bad = w.bytes();
        bad[5] = 9;  // mode
        { Reader rb(bad.data() + 1, bad.size() - 1); PopulationState tmp; CHECK(!decode(rb, tmp)); }
        bad = w.bytes();
        bad[6] = 0x80;  // unknown flag bit
        { Reader rb(bad.data() + 1, bad.size() - 1); PopulationState tmp; CHECK(!decode(rb, tmp)); }
        bad = w.bytes();
        bad[7] = kMaxAmbientBudget + 1;  // ambientBudget
        { Reader rb(bad.data() + 1, bad.size() - 1); PopulationState tmp; CHECK(!decode(rb, tmp)); }
        bad = w.bytes();
        bad[8] = kMaxAmbientBudget + 1;  // ambientVehicles
        { Reader rb(bad.data() + 1, bad.size() - 1); PopulationState tmp; CHECK(!decode(rb, tmp)); }
        bad = w.bytes();
        bad[10] = 5; bad[11] = 0;  // enterDistM = 5 (< 20)
        { Reader rb(bad.data() + 1, bad.size() - 1); PopulationState tmp; CHECK(!decode(rb, tmp)); }
        bad = w.bytes();
        bad[12] = 50; bad[13] = 0;  // leaveDistM = 50 (< enterDistM = 115)
        { Reader rb(bad.data() + 1, bad.size() - 1); PopulationState tmp; CHECK(!decode(rb, tmp)); }
    }

    // 2. Host hysteresis (115 m enter / 130 m leave, hold timers) & 32-bit time wrap-around.
    {
        PopulationController host;
        PopulationConfig cfg;
        cfg.maxAmbient = 24;
        cfg.enterDist = 115.f;
        cfg.leaveDist = 130.f;
        cfg.holdEnterMs = 1000;
        cfg.holdLeaveMs = 1500;
        host.configure(cfg);
        host.reset(true);

        Pacer pacer;
        EntitySync sync(true);
        PopulationState st;
        bool releaseAll = false;

        // Start right before uint32_t wrap-around to verify wrap safety.
        uint32_t t = 0xFFFFF800u;
        // Partner at 150 m -> SplitLocal.
        CHECK(host.tickHost(t, true, false, true, {0, 0, 0}, {150.f, 0, 0}, pacer, sync, &st, &releaseAll));
        CHECK(host.mode() == PopulationMode::SplitLocal && !releaseAll);

        // Brief approach to 90 m for 700 ms (shorter than holdEnterMs = 1000 ms) -> stays SplitLocal.
        host.tickHost(t += 200, true, false, true, {0, 0, 0}, {90.f, 0, 0}, pacer, sync, &st, &releaseAll);
        host.tickHost(t += 700, true, false, true, {0, 0, 0}, {90.f, 0, 0}, pacer, sync, &st, &releaseAll);
        CHECK(host.mode() == PopulationMode::SplitLocal);

        // Pull back to 120 m resets enter hold timer.
        host.tickHost(t += 100, true, false, true, {0, 0, 0}, {120.f, 0, 0}, pacer, sync, &st, &releaseAll);
        CHECK(host.mode() == PopulationMode::SplitLocal);

        // Sustained approach <= 115 m across uint32_t wrap -> enters NearShared!
        host.tickHost(t += 500, true, false, true, {0, 0, 0}, {100.f, 0, 0}, pacer, sync, &st, &releaseAll);
        CHECK(host.mode() == PopulationMode::SplitLocal);
        t += 1100;  // wraps past 0xFFFFFFFF!
        CHECK(host.tickHost(t, true, false, true, {0, 0, 0}, {100.f, 0, 0}, pacer, sync, &st, &releaseAll));
        CHECK(host.mode() == PopulationMode::NearShared);
        CHECK(st.mode == PopulationMode::NearShared && st.densityCapVeh == 0 && st.densityCapPed == 0);
        CHECK((st.flags & (kPopFlagSuppressVehicles | kPopFlagSuppressPeds)) ==
              (kPopFlagSuppressVehicles | kPopFlagSuppressPeds));

        // Deadband 116..130 m: stays NearShared without flickering.
        for (int i = 0; i < 10; ++i) {
            host.tickHost(t += 500, true, false, true, {0, 0, 0}, {125.f, 0, 0}, pacer, sync, &st, &releaseAll);
            CHECK(host.mode() == PopulationMode::NearShared && !releaseAll);
        }

        // Move > 130 m for 1000 ms (< holdLeaveMs 1500 ms) -> still NearShared.
        host.tickHost(t += 200, true, false, true, {0, 0, 0}, {140.f, 0, 0}, pacer, sync, &st, &releaseAll);
        host.tickHost(t += 1000, true, false, true, {0, 0, 0}, {140.f, 0, 0}, pacer, sync, &st, &releaseAll);
        CHECK(host.mode() == PopulationMode::NearShared && !releaseAll);

        // Exceed holdLeaveMs -> transitions to SplitLocal and requests ambient release!
        CHECK(host.tickHost(t += 600, true, false, true, {0, 0, 0}, {140.f, 0, 0}, pacer, sync, &st, &releaseAll));
        CHECK(host.mode() == PopulationMode::SplitLocal && releaseAll);
        CHECK(st.mode == PopulationMode::SplitLocal && st.densityCapVeh == 255 && st.densityCapPed == 255);
    }

    // 3. Budget ceiling, congestion scaling, high-priority headroom, candidate selection & trimming.
    {
        PopulationController pop;
        PopulationConfig cfg;
        cfg.maxAmbient = 250;  // must clamp to kMaxAmbientBudget (240)
        pop.configure(cfg);
        CHECK(pop.config().maxAmbient == kMaxAmbientBudget);

        cfg.maxAmbient = 24;
        pop.configure(cfg);
        CHECK(pop.effectiveBudget(1.0f, false, 0) == 24);
        CHECK(pop.effectiveBudget(0.5f, false, 0) == 12);
        CHECK(pop.effectiveBudget(0.5f, true, 0) == 9);   // 24 * 0.5 * 0.75 = 9
        CHECK(pop.effectiveBudget(0.25f, true, 0) == 4);  // 24 * 0.25 * 0.75 = 4
        // Headroom guard: leave kMinReservedHighPrioSlots (48) reserved inside EntitySync::kPerSide (256).
        const uint16_t nearFull = static_cast<uint16_t>(EntitySync::kPerSide - kMinReservedHighPrioSlots - 6u);
        const uint16_t overFull = static_cast<uint16_t>(EntitySync::kPerSide - kMinReservedHighPrioSlots + 4u);
        CHECK(pop.effectiveBudget(1.0f, false, nearFull) == 6);
        CHECK(pop.effectiveBudget(1.0f, false, overFull) == 0);

        // Candidate scoring: moving road car near midpoint beats parked far car; respects vehicle+occupant cost.
        std::vector<AmbientCandidate> cands = {
            {Thing::Vehicle, {80.f, 0, 0}, 0, false, true},    // 0: far parked car (cost 1)
            {Thing::Vehicle, {25.f, 0, 0}, 2, true, false},    // 1: near moving car w/ 2 occupants (cost 3)
            {Thing::Ped, {22.f, 0, 0}, 0, true, false},        // 2: near walking ped (cost 1)
            {Thing::Vehicle, {200.f, 0, 0}, 0, true, false},   // 3: out of range
        };
        auto sel = PopulationController::selectAmbientCandidates(cands, {0, 0, 0}, {50.f, 0, 0}, 0, 4, 115.f);
        CHECK(sel.size() == 2 && sel[0] == 1 && sel[1] == 2);  // cost 3 + 1 = 4, far car excluded

        // Tight budget (2 slots left): skips cost-3 occupied vehicle so no driverless car is created, picks ped + car.
        auto selTight = PopulationController::selectAmbientCandidates(cands, {0, 0, 0}, {50.f, 0, 0}, 2, 4, 115.f);
        CHECK(selTight.size() == 2 && selTight[0] == 2 && selTight[1] == 0);
    }

    // 4. Priority eviction (Ambient evicted before Prop/Interacted), instant promotion, and occupant-grouped trim.
    {
        Link host, guest;
        SimNet h2g(kNetProfiles[0], 71), g2h(kNetProfiles[0], 72);
        uint32_t now = 1000;
        host.start(Link::Role::Host, 0, {11, 1, 1, kLinkVersion, 1, "h"}, now);
        guest.start(Link::Role::Guest, 1, {22, 1, 1, kLinkVersion, 2, "g"}, now);
        for (int i = 0; i < 40 && (host.state() != Link::State::Connected || guest.state() != Link::State::Connected); ++i) {
            now += 20;
            host.tick(now); host.flush(now);
            guest.tick(now); guest.flush(now);
            for (auto& o : host.outbox()) h2g.send(now, o.data);
            host.outbox().clear();
            for (auto& o : guest.outbox()) g2h.send(now, o.data);
            guest.outbox().clear();
            std::vector<uint8_t> pkt;
            while (h2g.receive(now, pkt)) guest.onPacket(1, pkt.data(), pkt.size(), now);
            while (g2h.receive(now, pkt)) host.onPacket(2, pkt.data(), pkt.size(), now);
        }
        CHECK(host.state() == Link::State::Connected);

        EntitySync sync(true);
        Description vehDesc{Thing::Vehicle, 0xB160382E3F59FF92ull};
        Description pedDesc{Thing::Ped, 0x1111222233334444ull};
        Description propDesc{Thing::Object, 0x5555666677778888ull};
        EntityFrame f;
        f.timeMs = now;
        f.pos = {10, 0, 0};

        const NetId ambCarNear = sync.add(vehDesc, f, EntityPriority::Ambient);
        EntityFrame fFar = f;
        fFar.pos = {95, 0, 0};
        const NetId ambCarFar = sync.add(vehDesc, fFar, EntityPriority::Ambient);
        EntityFrame fDriver = fFar;
        fDriver.pedFlags = kPedFlagInVehicle;
        fDriver.vehicleId = ambCarFar;
        fDriver.seat = -1;
        const NetId ambDriverFar = sync.add(pedDesc, fDriver, EntityPriority::Ambient);
        CHECK(sync.ambientCount() == 3);
        CHECK(sync.stats().ambient == 3);

        // Trim to budget 1: drops far vehicle AND its seated ambient driver together, keeping near car.
        const auto toTrim = PopulationController::selectAmbientTrim(sync, {0, 0, 0}, {10, 0, 0}, 1);
        CHECK(toTrim.size() == 2);
        CHECK(std::find(toTrim.begin(), toTrim.end(), ambCarFar) != toTrim.end());
        CHECK(std::find(toTrim.begin(), toTrim.end(), ambDriverFar) != toTrim.end());
        CHECK(std::find(toTrim.begin(), toTrim.end(), ambCarNear) == toTrim.end());

        // Promote far car to Interacted -> no longer counted as Ambient, never trimmed!
        CHECK(sync.promote(ambCarFar, EntityPriority::Interacted));
        CHECK(!sync.promote(ambCarFar, EntityPriority::Interacted));  // already Interacted
        CHECK(sync.ambientCount() == 2);

        // Fill up to kPerSide with Props, then add a PlayerVehicle -> must evict Ambient BEFORE Prop!
        for (size_t i = sync.items().size(); i < EntitySync::kPerSide; ++i)
            CHECK(sync.add(propDesc, f, EntityPriority::Prop) != 0);
        const NetId vip = sync.add(vehDesc, f, EntityPriority::PlayerVehicle, &host);
        CHECK(vip != 0);
        CHECK(sync.ambientCount() == 1);  // evicted one Ambient slot, not any Prop!
    }

    // 4b. Parked cars and pedestrians never keep moving cars out, and what is out of range is given up.
    {
        EntitySync sync(true);
        const Description vehDesc{Thing::Vehicle, 0x111, 1, 1};
        const Description pedDesc{Thing::Ped, 0x222, 0, 0};
        EntityFrame f;
        f.timeMs = 1000;
        for (int i = 0; i < 10; ++i) {
            f.pos = {10.f + 5.f * i, 0, 0};
            CHECK(sync.add(i % 2 ? pedDesc : vehDesc, f, EntityPriority::Ambient) != 0);
        }
        const Vec3 h{0, 0, 0}, p{5, 0, 0};
        // Full, but nothing waits: nothing goes.
        CHECK(PopulationController::selectAmbientYield(sync, h, p, 10, 0, 200.f).empty());
        // Four slots wanted: the four farthest go; however many are wanted, half the budget stays.
        const auto four = PopulationController::selectAmbientYield(sync, h, p, 10, 4, 200.f);
        CHECK(four.size() == 4 && sync.find(four[0])->frame.pos.x == 55.f && sync.find(four[3])->frame.pos.x == 40.f);
        CHECK(PopulationController::selectAmbientYield(sync, h, p, 10, 24, 200.f).size() == 5);
        // Room left: nothing goes.
        CHECK(PopulationController::selectAmbientYield(sync, h, p, 20, 4, 200.f).empty());
        // A driven car is not still; out of range it goes, and its driver with it.
        EntityFrame far;
        far.timeMs = 1000;
        far.pos = {400, 0, 0};
        far.vel = {15, 0, 0};
        far.seats = 1;
        const NetId farCar = sync.add(vehDesc, far, EntityPriority::Ambient);
        CHECK(!PopulationController::isStillAmbient(*sync.find(farCar)));
        EntityFrame drv = far;
        drv.pos = {150, 0, 0};
        drv.pedFlags = kPedFlagInVehicle;
        drv.vehicleId = farCar;
        const NetId farDriver = sync.add(pedDesc, drv, EntityPriority::Ambient);
        const auto gone = PopulationController::selectAmbientYield(sync, h, p, 20, 0, 200.f);
        CHECK(gone.size() == 2 && gone[0] == farCar && gone[1] == farDriver);
    }

    // 4d. Moving cars are shared from farther off than what stands or walks, keep that range at a light, and the
    //     partner's game makes them first.
    {
        EntitySync sync(true);
        const Vec3 h{0, 0, 0}, p{5, 0, 0};
        AmbientCandidate car, parked, ped;
        car.pos = parked.pos = ped.pos = {260, 0, 0};
        car.moving = true;
        parked.parked = true;
        ped.kind = Thing::Ped;
        ped.moving = true;
        const auto picked = PopulationController::selectAmbientCandidates({ped, parked, car}, h, p, 0, 50, 190.f, 280.f);
        CHECK(picked.size() == 1 && picked[0] == 2);

        EntityFrame f;
        f.timeMs = 1000;
        f.pos = {290, 0, 0};
        const NetId waits = sync.add(Description{Thing::Vehicle, 0x111, 1, 1}, f, EntityPriority::Ambient);
        const NetId walks = sync.add(Description{Thing::Ped, 0x222, 0, 0}, f, EntityPriority::Ambient);
        f.pos = {320, 0, 0};
        const NetId gone = sync.add(Description{Thing::Vehicle, 0x111, 1, 1}, f, EntityPriority::Ambient);
        const auto out = PopulationController::selectAmbientYield(sync, h, p, 50, 0, 210.f, 305.f);
        CHECK(waits && walks && gone && out.size() == 2);
        CHECK(std::count(out.begin(), out.end(), waits) == 0);

        SharedThing rolling = *sync.find(waits), standing = rolling;
        rolling.frame.vel = {20, 0, 0};
        rolling.frame.seats = 1;
        standing.frame.seats = 0;
        CHECK(PopulationController::spawnUrgency(rolling, 200.f) < PopulationController::spawnUrgency(standing, 90.f));
    }

    // 4e. A full car park: nearer cars take the place of the farthest, and only while they are clearly nearer.
    {
        EntitySync sync(true);
        const Vec3 h{0, 0, 0}, p{5, 0, 0};
        EntityFrame f;
        f.timeMs = 1000;
        NetId ids[4]{};
        for (int i = 0; i < 4; ++i) {
            f.pos = {-40.f * static_cast<float>(i + 1), 0, 0};
            ids[i] = sync.add(Description{Thing::Vehicle, 0x111, 1, 1}, f, EntityPriority::Ambient);
        }
        CHECK(PopulationController::selectParkedSwap(sync, h, p, {10.f, 20.f}, 2).empty());
        const auto one = PopulationController::selectParkedSwap(sync, h, p, {10.f, 20.f}, 1);
        CHECK(one.size() == 1 && one[0] == ids[3]);
        CHECK(PopulationController::selectParkedSwap(sync, h, p, {10.f, 20.f, 30.f}, 0).size() == 3);
        CHECK(PopulationController::selectParkedSwap(sync, h, p, {150.f}, 0).empty());
        CHECK(PopulationController::walkerLimit(224) < PopulationController::stillIntake(224) / 2);
    }

    // 4c. Motion told by position alone.
    {
        MotionTracker m;
        CHECK(!m.look(1, {0, 0, 0}, 1000) && !m.look(2, {50, 0, 0}, 1000));
        CHECK(!m.look(1, {0.5f, 0, 0}, 1100));  // too soon to tell
        CHECK(m.look(1, {9, 0, 0}, 1900) && !m.look(2, {50.2f, 0, 0}, 1900));
        CHECK(m.look(1, {9, 0, 0}, 5000));    // waits at a light
        CHECK(!m.look(1, {9, 0, 0}, 9000));   // parked by now
        CHECK(m.size() == 2);
        m.prune(12000);
        CHECK(m.size() == 1);
    }

    // 5. Guest suppression, stale timeout, disconnect fallback & cleanup safety filter.
    {
        PopulationController guest;
        PopulationConfig cfg;
        cfg.staleTimeoutMs = 4000;
        cfg.guestCleanupRadius = 110.f;
        cfg.maxCleanupsPerScan = 2;
        guest.configure(cfg);
        guest.reset(false);

        EntitySync gSync(false);
        uint32_t t = 5000;
        guest.tickGuest(t, true, false, true, {10, 0, 0}, {0, 0, 0}, gSync);
        CHECK(!guest.suppressionActive() && near(guest.targetVehCap(), 1.f, 1e-4f));

        PopulationState fromHost;
        fromHost.timeMs = t;
        fromHost.mode = PopulationMode::NearShared;
        fromHost.flags = kPopFlagSuppressVehicles | kPopFlagSuppressPeds;
        fromHost.ambientBudget = 24;
        fromHost.enterDistM = 115;
        fromHost.leaveDistM = 130;
        fromHost.densityCapVeh = 0;
        fromHost.densityCapPed = 0;
        guest.onRemotePopulation(fromHost, t);
        guest.tickGuest(t + 100, true, false, true, {20, 0, 0}, {0, 0, 0}, gSync);
        CHECK(guest.mode() == PopulationMode::NearShared);
        CHECK(guest.suppressionActive() && guest.cleanupAllowed());
        CHECK(near(guest.targetVehCap(), 0.f, 1e-4f) && near(guest.targetPedCap(), 0.f, 1e-4f));

        // Suspended (SkyCam / pause) -> immediately lifts suppression & cleanup.
        guest.tickGuest(t + 200, true, true, true, {20, 0, 0}, {0, 0, 0}, gSync);
        CHECK(!guest.suppressionActive() && !guest.cleanupAllowed() && near(guest.targetVehCap(), 1.f, 1e-4f));

        // Stale timeout (> 4000 ms without Msg::Population) -> automatic fallback to local traffic!
        guest.tickGuest(t + 4500, true, false, true, {20, 0, 0}, {0, 0, 0}, gSync);
        CHECK(guest.mode() == PopulationMode::Off && !guest.suppressionActive() && near(guest.targetPedCap(), 1.f, 1e-4f));

        // Disconnect fallback -> immediate local traffic.
        guest.onRemotePopulation(fromHost, t + 5000);
        guest.tickGuest(t + 5100, false, false, true, {20, 0, 0}, {0, 0, 0}, gSync);
        CHECK(guest.mode() == PopulationMode::Off && !guest.suppressionActive());

        // Population type filter (F13 verified: 1, 3..6 ambient; 0, 7, 8, 9 protected).
        CHECK(!PopulationController::isAmbientPopType(0));
        CHECK(PopulationController::isAmbientPopType(1));
        CHECK(!PopulationController::isAmbientPopType(2));
        CHECK(PopulationController::isAmbientPopType(3));
        CHECK(PopulationController::isAmbientPopType(4));
        CHECK(PopulationController::isAmbientPopType(5));
        CHECK(PopulationController::isAmbientPopType(6));
        CHECK(!PopulationController::isAmbientPopType(7));  // Mission
        CHECK(!PopulationController::isAmbientPopType(8));  // Permanent/Replay
        CHECK(!PopulationController::isAmbientPopType(9));  // Tool

        // Cleanup eligibility & off-screen-first ordering.
        std::vector<GuestCleanupCandidate> gc = {
            {Thing::Vehicle, 40.f, 4, true, false, false, false, false},   // 0: eligible on-screen
            {Thing::Ped, 30.f, 5, false, true, false, false, false},       // 1: protected (player/puppet/Body/PERSCHAR)
            {Thing::Vehicle, 50.f, 4, false, false, true, false, false},   // 2: mission entity
            {Thing::Vehicle, 55.f, 4, false, false, false, true, false},   // 3: already shared in S3.1
            {Thing::Vehicle, 60.f, 4, false, false, false, false, true},   // 4: has protected occupant
            {Thing::Ped, 35.f, 7, false, false, false, false, false},      // 5: mission popType
            {Thing::Ped, 25.f, 4, false, false, false, false, false},      // 6: eligible off-screen (closer)
            {Thing::Vehicle, 85.f, 6, false, false, false, false, false},  // 7: eligible off-screen (farthest)
            {Thing::Vehicle, 125.f, 4, false, false, false, false, false}, // 8: beyond radius 110 m
        };
        const auto picks = PopulationController::selectGuestCleanups(gc, 110.f, 2);
        CHECK(picks.size() == 2 && picks[0] == 7 && picks[1] == 6);  // off-screen farthest first, max 2
        gc[0].moving = true;  // a car driving close by goes first, even on screen
        const auto risky = PopulationController::selectGuestCleanups(gc, 110.f, 2);
        CHECK(risky.size() == 2 && risky[0] == 0 && risky[1] == 7);
    }

    // 6. End-to-end 30% packet loss over SimNet: Msg::Population + Ambient EntitySync + Split cleanup + Promoted survivor + CSV + Recording.
    {
        NetProfile bad = kNetProfiles[0];
        bad.lagMs = 35;
        bad.jitterMs = 15;
        bad.loss = 0.30f;
        SimNet h2g(bad, 0x3301u), g2h(bad, 0x3302u);
        Link host, guest;
        TrafficLog hLog, gLog;
        uint32_t now = 1000;
        hLog.reset(now);
        gLog.reset(now);
        host.setTrafficLog(&hLog);
        guest.setTrafficLog(&gLog);
        host.start(Link::Role::Host, 0, {101, 1, 1, kLinkVersion, 1, "host"}, now);
        guest.start(Link::Role::Guest, 1, {202, 1, 1, kLinkVersion, 2, "guest"}, now);

        EntitySync hSync(true), gSync(false);
        Pacer hPacer;
        PopulationController hPop, gPop;
        PopulationConfig cfg;
        cfg.holdEnterMs = 400;
        cfg.holdLeaveMs = 600;
        hPop.configure(cfg);
        gPop.configure(cfg);
        hPop.reset(true);
        gPop.reset(false);

        auto pump = [&](uint32_t t) {
            host.tick(t); host.flush(t);
            guest.tick(t); guest.flush(t);
            for (auto& o : host.outbox()) h2g.send(t, o.data);
            host.outbox().clear();
            for (auto& o : guest.outbox()) g2h.send(t, o.data);
            guest.outbox().clear();
            std::vector<uint8_t> pkt;
            while (h2g.receive(t, pkt)) guest.onPacket(1, pkt.data(), pkt.size(), t);
            while (g2h.receive(t, pkt)) host.onPacket(2, pkt.data(), pkt.size(), t);
        };
        for (int i = 0; i < 80 && (host.state() != Link::State::Connected || guest.state() != Link::State::Connected); ++i)
            pump(now += 30);
        CHECK(host.state() == Link::State::Connected && guest.state() == Link::State::Connected);

        // Add 2 ambient vehicles and 1 ambient ped; promote 1 vehicle to Interacted.
        Description veh{Thing::Vehicle, 0xB160382E3F59FF92ull};
        Description ped{Thing::Ped, 0x1111222233334444ull};
        EntityFrame ef;
        ef.timeMs = now;
        ef.pos = {15, 0, 0};
        const NetId ambCar = hSync.add(veh, ef, EntityPriority::Ambient);
        const NetId promoCar = hSync.add(veh, ef, EntityPriority::Ambient);
        const NetId ambPed = hSync.add(ped, ef, EntityPriority::Ambient);
        CHECK(hSync.promote(promoCar, EntityPriority::Interacted));

        auto stepAll = [&](Vec3 peerPos) {
            PopulationState ps;
            bool releaseAmb = false;
            if (hPop.tickHost(now, true, false, true, {0, 0, 0}, peerPos, hPacer, hSync, &ps, &releaseAmb)) {
                Writer w;
                encode(ps, w);
                host.send(w.bytes(), priorityOf(Channel::World), kStateKeyPopulation);
            }
            if (releaseAmb) {
                std::vector<NetId> drop;
                for (const auto& [id, s] : hSync.items())
                    if (s.mine && s.priority == EntityPriority::Ambient) drop.push_back(id);
                for (NetId id : drop) hSync.remove(host, id);
            }
            hSync.publish(host, hPacer, peerPos, now);
            pump(now);
            for (const auto& d : guest.inbox()) {
                if (d.event ? eventKind(d.data) == static_cast<uint8_t>(Ev::Entity)
                            : peekType(d.data.data(), d.data.size()) == static_cast<uint8_t>(Msg::Entity)) {
                    gSync.receive(guest, d, now);
                } else if (!d.event && peekType(d.data.data(), d.data.size()) == static_cast<uint8_t>(Msg::Population)) {
                    Reader r(d.data.data() + 1, d.data.size() - 1);
                    PopulationState rp;
                    if (decode(r, rp)) gPop.onRemotePopulation(rp, now);
                }
            }
            guest.inbox().clear();
            for (const auto& d : host.inbox()) {
                if (d.event ? eventKind(d.data) == static_cast<uint8_t>(Ev::Entity)
                            : peekType(d.data.data(), d.data.size()) == static_cast<uint8_t>(Msg::Entity))
                    hSync.receive(host, d, now);
            }
            host.inbox().clear();
            gPop.tickGuest(now, true, false, true, peerPos, {0, 0, 0}, gSync);
        };

        // Run together at 30 m under 30% loss -> NearShared active on both, all 3 entities synced!
        for (int i = 0; i < 90; ++i) {
            now += 40;
            stepAll({30.f, 0, 0});
        }
        CHECK(hPop.mode() == PopulationMode::NearShared);
        CHECK(gPop.mode() == PopulationMode::NearShared && gPop.suppressionActive());
        CHECK(hSync.census() == gSync.census() && gSync.census().count == 3);

        // Separate to 230 m (> 210 m leaveDist) under 30% loss -> SplitLocal, ambient deleted, promoted car stays (hidden/owned)!
        for (int i = 0; i < 90; ++i) {
            now += 40;
            stepAll({230.f, 0, 0});
        }
        CHECK(hPop.mode() == PopulationMode::SplitLocal);
        CHECK(gPop.mode() == PopulationMode::SplitLocal && !gPop.suppressionActive());
        CHECK(hSync.find(ambCar) == nullptr && hSync.find(ambPed) == nullptr);
        CHECK(gSync.find(ambCar) == nullptr && gSync.find(ambPed) == nullptr);
        CHECK(hSync.find(promoCar) != nullptr && gSync.find(promoCar) != nullptr);

        // Diagnostics & CSV checks.
        CHECK(gLog.advance(now + 1200, guest.stats(), 1.f, SyncLevel::Ok));
        const std::string csvH = TrafficLog::csvHeader();
        const std::string csvR = TrafficLog::csvRow(gLog.latest());
        CHECK(csvH.find("pop_in,pop_out") != std::string::npos);
        CHECK(std::count(csvH.begin(), csvH.end(), ',') == std::count(csvR.begin(), csvR.end(), ','));
        CHECK(gPop.stats().packetsRecv >= 2);

        // Recording compatibility: Msg::Population round-trips cleanly in .lzlg alongside PedState.
        Recording rec;
        Writer wp, wpop;
        encode(samplePed(), wp);
        encode(gPop.lastRemote(), wpop);
        rec.messages.push_back({100, wp.bytes()});
        rec.messages.push_back({150, wpop.bytes()});
        const std::wstring recPath = (std::filesystem::temp_directory_path() / L"luzlink-population-test.lzlg").wstring();
        CHECK(saveRecording(recPath, rec));
        Recording loaded;
        CHECK(loadRecording(recPath, loaded) && loaded.messages.size() == 2);
        std::filesystem::remove(recPath);
    }
}
