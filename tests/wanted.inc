#include "luzlink/wanted.h"

static void testWanted() {
    // 1. Wire encode/decode round-trip + bounds & truncation checks.
    {
        for (WantedOp op : {WantedOp::State, WantedOp::CrimeReport, WantedOp::Decouple}) {
            WantedEvent ev;
            ev.op = op;
            ev.stars = op == WantedOp::State ? 4 : op == WantedOp::CrimeReport ? 3 : 2;
            ev.flags = kWantedFlagCoupled | kWantedFlagSpotted | kWantedFlagHasCrimePos;
            ev.mode = WantedMode::Proximity;
            ev.radiusM = 140;
            ev.seq = 17;
            ev.timeMs = 987654;
            ev.crimePos = {-412.25f, 1280.75f, 34.5f};

            const auto bytes = encodeEvent(ev);
            CHECK(bytes.size() == 28);
            CHECK(eventKind(bytes) == static_cast<uint8_t>(Ev::Wanted));
            CHECK(evKindOf(eventKind(bytes)) == EvKind::Wanted);

            WantedEvent dec;
            CHECK(decodeEvent(bytes, dec));
            CHECK(dec.op == ev.op && dec.stars == ev.stars && dec.flags == ev.flags && dec.mode == ev.mode);
            CHECK(dec.radiusM == ev.radiusM && dec.seq == ev.seq && dec.timeMs == ev.timeMs);
            CHECK(near(dec.crimePos, ev.crimePos, kPosStep));

            // Truncated at every byte fails cleanly.
            bool allTruncFail = true;
            for (size_t n = 0; n < bytes.size(); ++n) {
                std::vector<uint8_t> cut(bytes.begin(), bytes.begin() + static_cast<ptrdiff_t>(n));
                WantedEvent tmp;
                if (decodeEvent(cut, tmp)) allTruncFail = false;
            }
            CHECK(allTruncFail);

            // Trailing byte fails.
            auto extra = bytes;
            extra.push_back(0x42);
            WantedEvent tmp;
            CHECK(!decodeEvent(extra, tmp));
        }

        // Invalid enum / out-of-range fields rejected.
        WantedEvent good;
        good.op = WantedOp::State;
        good.stars = 3;
        good.mode = WantedMode::Proximity;
        good.radiusM = 120;
        const auto base = encodeEvent(good);

        auto badOp = base;
        badOp[2] = 9;
        WantedEvent out;
        CHECK(!decodeEvent(badOp, out));

        auto badStars = base;
        badStars[3] = 7;
        CHECK(!decodeEvent(badStars, out));

        auto badMode = base;
        badMode[5] = 5;
        CHECK(!decodeEvent(badMode, out));

        auto badRad = base;
        badRad[6] = 10;
        badRad[7] = 0;  // 10 m < 40 m min
        CHECK(!decodeEvent(badRad, out));

        WantedEvent farPos = good;
        farPos.crimePos = {kWorldLimit + 500.f, 0.f, 0.f};
        CHECK(!decodeEvent(encodeEvent(farPos), out));

        WantedEvent nanPos = good;
        nanPos.crimePos = {std::numeric_limits<float>::quiet_NaN(), 0.f, 0.f};
        // NaN quantizes to 0 cleanly on encode without UB.
        CHECK(decodeEvent(encodeEvent(nanPos), out) && near(out.crimePos, Vec3{0, 0, 0}, 1e-3f));

        // Deterministic junk fuzzing never crashes or accepts garbage.
        uint32_t rng = 0x5334C0DEu;
        for (int i = 0; i < 64; ++i) {
            rng = rng * 1664525u + 1013904223u;
            std::vector<uint8_t> junk(static_cast<size_t>(rng % 40));
            for (auto& b : junk) {
                rng = rng * 1664525u + 1013904223u;
                b = static_cast<uint8_t>(rng >> 24);
            }
            WantedEvent fuzzed;
            (void)decodeEvent(junk, fuzzed);
        }
    }

    auto makeSample = [](uint32_t now, uint8_t stars, bool spotted, Vec3 me, Vec3 peer, bool sameVeh = false,
                         bool hasPeer = true, bool suspended = false) {
        WantedSample s;
        s.now = now;
        s.localStars = stars;
        s.localSpotted = spotted;
        s.localPos = me;
        s.crimePos = me;
        s.hasCrimePos = true;
        s.hasPeer = hasPeer;
        s.peerPos = peer;
        s.sameVehicle = sameVeh;
        s.suspended = suspended;
        return s;
    };

    // 2. Realistic Proximity Mode: FAR APART (450 m) — crimes stay strictly independent!
    {
        WantedConfig cfg;
        cfg.mode = WantedMode::Proximity;
        cfg.radiusM = 120.f;

        WantedSync host(true), guest(false);
        host.reset(true, 100);
        guest.reset(false, 100);

        const Vec3 hostPos{0, 0, 10};
        const Vec3 guestPos{450, 0, 10};

        // Initial clean tick.
        auto hc = host.tick(makeSample(100, 0, false, hostPos, guestPos), cfg);
        auto gc = guest.tick(makeSample(100, 0, false, guestPos, hostPos), cfg);
        CHECK(hc.outgoing.empty() && gc.outgoing.empty());
        CHECK(!host.coupled() && !guest.coupled());

        // Host commits a crime 450 m away from Guest -> Guest must NOT get wanted!
        hc = host.tick(makeSample(200, 3, true, hostPos, guestPos), cfg);
        CHECK(!host.coupled());
        CHECK(hc.outgoing.empty());
        CHECK(!hc.targetPuppet && !hc.shareHostCops);

        // Guest commits a separate crime 450 m away from Host -> NO CrimeReport sent, dispatch stays local!
        gc = guest.tick(makeSample(300, 2, true, guestPos, hostPos), cfg);
        CHECK(!guest.coupled());
        CHECK(gc.outgoing.empty());
        CHECK(!gc.suppressLocalDispatch);

        // Even if a forged CrimeReport arrives from 450 m away, Host ignores it (defense-in-depth).
        WantedEvent forged;
        forged.op = WantedOp::CrimeReport;
        forged.stars = 5;
        forged.flags = kWantedFlagSpotted | kWantedFlagHasCrimePos;
        forged.crimePos = guestPos;
        forged.seq = 1;
        CHECK(host.onEvent(forged, 350, cfg));
        hc = host.tick(makeSample(360, 3, true, hostPos, guestPos), cfg);
        CHECK(!host.coupled() && !hc.applyStars && hc.outgoing.empty());
        CHECK(host.stats().crimesIgnoredFar == 1);
    }

    // 3. Realistic Proximity Mode: TOGETHER (25 m) — joint crime, escalation, F5 targeting, S3.1 cop sharing & joint clear!
    {
        WantedConfig cfg;
        cfg.mode = WantedMode::Proximity;
        cfg.radiusM = 120.f;

        WantedSync host(true), guest(false);
        host.reset(true, 100);
        guest.reset(false, 100);

        const Vec3 hostPos{10, 20, 5};
        const Vec3 guestPos{35, 20, 5};  // 25 m apart

        host.tick(makeSample(100, 0, false, hostPos, guestPos), cfg);
        guest.tick(makeSample(100, 0, false, guestPos, hostPos), cfg);

        // Host commits a crime near Guest -> couples & sends State(2).
        auto hc = host.tick(makeSample(200, 2, true, hostPos, guestPos), cfg);
        CHECK(host.coupled());
        CHECK(hc.notice == WantedNotice::CoupledJoin);
        CHECK(hc.targetPuppet && hc.shareHostCops);
        CHECK(hc.outgoing.size() == 1 && hc.outgoing[0].op == WantedOp::State && hc.outgoing[0].stars == 2);

        // Guest receives Host's State(2) -> applies 2 stars & suppresses local dispatch.
        CHECK(guest.onEvent(hc.outgoing[0], 220, cfg));
        auto gc = guest.tick(makeSample(230, 0, false, guestPos, hostPos), cfg);
        CHECK(guest.coupled() && guest.authStars() == 2);
        CHECK(gc.applyStars && gc.targetStars == 2);
        CHECK(gc.suppressLocalDispatch);
        CHECK(gc.notice == WantedNotice::CoupledJoin);

        // Guest engine now reflects 2 stars (during grace window -> no echo CrimeReport!).
        gc = guest.tick(makeSample(300, 2, false, guestPos, hostPos), cfg);
        CHECK(gc.outgoing.empty() && gc.suppressLocalDispatch);

        // Guest commits a bigger crime (4 stars) while coupled -> reports CrimeReport(4) to Host.
        gc = guest.tick(makeSample(900, 4, true, guestPos, hostPos), cfg);
        CHECK(gc.outgoing.size() == 1 && gc.outgoing[0].op == WantedOp::CrimeReport && gc.outgoing[0].stars == 4);

        // Host receives CrimeReport(4) -> raises Host to 4 stars, updates crime coords, broadcasts State(4).
        CHECK(host.onEvent(gc.outgoing[0], 920, cfg));
        hc = host.tick(makeSample(930, 2, true, hostPos, guestPos), cfg);
        CHECK(hc.applyStars && hc.targetStars == 4);
        CHECK(hc.updateCrimeCoords && near(hc.crimeCoords, guestPos, 0.1f));
        CHECK(hc.outgoing.size() == 1 && hc.outgoing[0].op == WantedOp::State && hc.outgoing[0].stars == 4);

        // Guest receives State(4) and converges.
        CHECK(guest.onEvent(hc.outgoing[0], 950, cfg));
        gc = guest.tick(makeSample(960, 4, true, guestPos, hostPos), cfg);
        CHECK(guest.authStars() == 4 && gc.suppressLocalDispatch);

        // Guest local stars decay to 1 while local dispatch is off & Host is still at 4 -> Guest self-heals to 4!
        gc = guest.tick(makeSample(3000, 1, false, guestPos, hostPos), cfg);
        CHECK(gc.applyStars && gc.targetStars == 4 && gc.suppressLocalDispatch);

        // Host shakes off the police (stars -> 0 after grace) -> broadcasts Clear, turns off F5 & cop sharing.
        hc = host.tick(makeSample(3200, 0, false, hostPos, guestPos), cfg);
        CHECK(!host.coupled());
        CHECK(!hc.targetPuppet && !hc.shareHostCops);
        CHECK(hc.notice == WantedNotice::EscapedTogether);
        CHECK(hc.outgoing.size() == 1 && (hc.outgoing[0].flags & kWantedFlagClear) != 0);

        // Guest receives Clear -> clears stars to 0, decouples, restores local dispatch!
        CHECK(guest.onEvent(hc.outgoing[0], 3220, cfg));
        gc = guest.tick(makeSample(3230, 4, false, guestPos, hostPos), cfg);
        CHECK(!guest.coupled());
        CHECK(gc.applyStars && gc.targetStars == 0);
        CHECK(!gc.suppressLocalDispatch);
        CHECK(gc.notice == WantedNotice::EscapedTogether);
    }

    // 4. Split-up hysteresis: splitting apart > (radius + 60 m) decouples WITHOUT erasing stars!
    {
        WantedConfig cfg;
        cfg.mode = WantedMode::Proximity;
        cfg.radiusM = 120.f;
        cfg.splitExtraM = 60.f;  // split threshold = 180 m

        WantedSync host(true), guest(false);
        host.reset(true, 100);
        guest.reset(false, 100);

        host.tick(makeSample(100, 0, false, {0, 0, 0}, {20, 0, 0}), cfg);
        guest.tick(makeSample(100, 0, false, {20, 0, 0}, {0, 0, 0}), cfg);

        // Couple at 3 stars.
        auto hc = host.tick(makeSample(200, 3, true, {0, 0, 0}, {20, 0, 0}), cfg);
        CHECK(host.coupled() && hc.outgoing.size() == 1);
        guest.onEvent(hc.outgoing[0], 220, cfg);
        guest.tick(makeSample(230, 3, true, {20, 0, 0}, {0, 0, 0}), cfg);
        CHECK(guest.coupled());

        // Move to 150 m (in hysteresis band 120..180 m): MUST stay coupled!
        hc = host.tick(makeSample(1000, 3, true, {0, 0, 0}, {150, 0, 0}), cfg);
        CHECK(host.coupled());
        hc = host.tick(makeSample(5000, 3, true, {0, 0, 0}, {150, 0, 0}), cfg);
        CHECK(host.coupled());

        // Move to 220 m (> 180 m): stays coupled until 3000 ms dwell elapses.
        hc = host.tick(makeSample(6000, 3, true, {0, 0, 0}, {220, 0, 0}), cfg);
        CHECK(host.coupled());
        hc = host.tick(makeSample(8500, 3, true, {0, 0, 0}, {220, 0, 0}), cfg);
        CHECK(host.coupled());
        hc = host.tick(makeSample(9100, 3, true, {0, 0, 0}, {220, 0, 0}), cfg);
        CHECK(!host.coupled() && hc.notice == WantedNotice::SplitApart);
        CHECK(hc.outgoing.size() == 1 && hc.outgoing[0].op == WantedOp::Decouple);

        // Guest receives Decouple -> decouples, KEEPS their 3 stars (applyStars == false), restores dispatch!
        CHECK(guest.onEvent(hc.outgoing[0], 9120, cfg));
        auto gc = guest.tick(makeSample(9130, 3, true, {220, 0, 0}, {0, 0, 0}), cfg);
        CHECK(!guest.coupled());
        CHECK(!gc.applyStars);             // NO exploit: stars NOT cleared!
        CHECK(!gc.suppressLocalDispatch);  // Local cops re-enabled!
        CHECK(gc.notice == WantedNotice::SplitApart);

        // Later Host clears to 0 while decoupled -> Guest is NOT cleared!
        WantedEvent staleClear;
        staleClear.op = WantedOp::State;
        staleClear.stars = 0;
        staleClear.flags = kWantedFlagClear;
        staleClear.seq = 99;
        guest.onEvent(staleClear, 10000, cfg);
        gc = guest.tick(makeSample(10010, 3, true, {220, 0, 0}, {0, 0, 0}), cfg);
        CHECK(!gc.applyStars);
    }

    // 5. Joining an active shootout (close dwell) vs hiding/evading + same-vehicle instant join.
    {
        WantedConfig cfg;
        cfg.mode = WantedMode::Proximity;
        cfg.radiusM = 120.f;

        WantedSync host(true);
        host.reset(true, 100);
        // Host already wanted at 3 stars far away.
        host.tick(makeSample(100, 3, false, {0, 0, 0}, {500, 0, 0}), cfg);
        CHECK(!host.coupled());

        // Partner approaches to 40 m while Host is NOT spotted (evading/hiding) -> does NOT couple.
        host.tick(makeSample(1000, 3, false, {0, 0, 0}, {40, 0, 0}), cfg);
        host.tick(makeSample(4000, 3, false, {0, 0, 0}, {40, 0, 0}), cfg);
        CHECK(!host.coupled());

        // Cops spot Host while Partner stands right next to them at 40 m -> couples after 2000 ms dwell.
        host.tick(makeSample(5000, 3, true, {0, 0, 0}, {40, 0, 0}), cfg);
        CHECK(!host.coupled());
        host.tick(makeSample(6500, 3, true, {0, 0, 0}, {40, 0, 0}), cfg);
        CHECK(!host.coupled());
        auto hc = host.tick(makeSample(7100, 3, true, {0, 0, 0}, {40, 0, 0}), cfg);
        CHECK(host.coupled() && hc.outgoing.size() == 1);

        // Same-vehicle instant coupling.
        WantedSync hostVeh(true);
        hostVeh.reset(true, 100);
        hostVeh.tick(makeSample(100, 2, false, {0, 0, 0}, {500, 0, 0}), cfg);
        auto hv = hostVeh.tick(makeSample(200, 2, false, {0, 0, 0}, {2, 0, 0}, true), cfg);
        CHECK(hostVeh.coupled() && hv.outgoing.size() == 1);
    }

    // 6. WantedMode::Always and WantedMode::Off + uint32_t clock wrap-around.
    {
        WantedConfig alwaysCfg;
        alwaysCfg.mode = WantedMode::Always;
        WantedSync host(true);
        host.reset(true, 0xFFFFF800u);
        host.tick(makeSample(0xFFFFF800u, 0, false, {0, 0, 0}, {800, 0, 0}), alwaysCfg);
        auto hc = host.tick(makeSample(0xFFFFFA00u, 2, true, {0, 0, 0}, {800, 0, 0}), alwaysCfg);
        CHECK(host.coupled() && hc.outgoing.size() == 1);

        // Wrap across 0xFFFFFFFF -> 0x00000A00 heartbeat still triggers cleanly.
        hc = host.tick(makeSample(0x00000A00u, 2, true, {0, 0, 0}, {800, 0, 0}), alwaysCfg);
        CHECK(host.coupled() && hc.outgoing.size() == 1);

        // Switching to Off decouples and notifies Guest.
        WantedConfig offCfg;
        offCfg.mode = WantedMode::Off;
        hc = host.tick(makeSample(0x00000B00u, 2, true, {0, 0, 0}, {5, 0, 0}), offCfg);
        CHECK(!host.coupled() && hc.outgoing.size() == 1 && hc.outgoing[0].op == WantedOp::Decouple);
    }

    // 7. End-to-end over encrypted Link + SimNet with 30% packet loss + TrafficLog CSV counters.
    {
        Link hostLink, guestLink;
        TrafficLog hLog, gLog;
        hLog.reset(0);
        gLog.reset(0);
        hostLink.setTrafficLog(&hLog);
        guestLink.setTrafficLog(&gLog);
        Wire net{0.30f, 0.05f, 0.05f, 35u, 77777u};

        hostLink.start(Link::Role::Host, 0, who(701, 1), 0);
        guestLink.start(Link::Role::Guest, kHostAddr, who(702, 2), 0);
        uint32_t now = 0;
        for (; now < 4000; now += 16) {
            frame(hostLink, guestLink, net, now);
            if (hostLink.state() == Link::State::Connected && guestLink.state() == Link::State::Connected) break;
        }
        CHECK(hostLink.state() == Link::State::Connected && guestLink.state() == Link::State::Connected);

        WantedConfig cfg;
        cfg.mode = WantedMode::Proximity;
        cfg.radiusM = 120.f;
        WantedSync hostW(true), guestW(false);
        hostW.reset(true, now);
        guestW.reset(false, now);

        uint8_t hostStars = 0, guestStars = 0;
        const Vec3 pH{10, 10, 5}, pG{22, 10, 5};
        const uint32_t t0 = now;
        bool guestHit3 = false, bothHit5 = false, guestCleared = false;

        for (; now < t0 + 8000; now += 33) {
            // Timeline: +300ms host gets 3★; +2500ms guest gets 5★; +5200ms host escapes to 0★.
            const uint32_t rel = now - t0;
            if (rel >= 300 && rel < 2500 && hostStars == 0) hostStars = 3;
            if (rel >= 2500 && rel < 5200 && guestStars < 5) guestStars = 5;
            if (rel >= 5200) hostStars = 0;

            auto hc = hostW.tick(makeSample(now, hostStars, hostStars > 0, pH, pG), cfg);
            if (hc.applyStars) hostStars = hc.targetStars;
            for (const auto& ev : hc.outgoing) hostLink.post(encodeEvent(ev));

            auto gc = guestW.tick(makeSample(now, guestStars, guestStars > 0, pG, pH), cfg);
            if (gc.applyStars) guestStars = gc.targetStars;
            for (const auto& ev : gc.outgoing) guestLink.post(encodeEvent(ev));

            frame(hostLink, guestLink, net, now);

            for (const auto& d : hostLink.inbox()) {
                WantedEvent ev;
                if (d.event && decodeEvent(d.data, ev)) hostW.onEvent(ev, now, cfg);
            }
            hostLink.inbox().clear();
            for (const auto& d : guestLink.inbox()) {
                WantedEvent ev;
                if (d.event && decodeEvent(d.data, ev)) guestW.onEvent(ev, now, cfg);
            }
            guestLink.inbox().clear();

            hLog.advance(now, hostLink.stats(), 1.f, SyncLevel::Ok);
            gLog.advance(now, guestLink.stats(), 1.f, SyncLevel::Ok);

            if (rel < 2500 && guestStars == 3 && guestW.coupled()) guestHit3 = true;
            if (rel >= 2500 && rel < 5200 && hostStars == 5 && guestStars == 5) bothHit5 = true;
            if (rel >= 5200 && guestStars == 0 && !guestW.coupled()) guestCleared = true;
        }
        CHECK(guestHit3);
        CHECK(bothHit5);
        CHECK(guestCleared);

        uint32_t hWantedOut = 0, gWantedIn = 0;
        for (const auto& s : hLog.history()) hWantedOut += s.evOut[static_cast<size_t>(EvKind::Wanted)].count;
        for (const auto& s : gLog.history()) gWantedIn += s.evIn[static_cast<size_t>(EvKind::Wanted)].count;
        CHECK(hWantedOut >= 2 && gWantedIn >= 2);
        const std::string csvH = TrafficLog::csvHeader();
        const std::string csvR = TrafficLog::csvRow(gLog.latest());
        CHECK(csvH.find("ev_wanted_in,ev_wanted_out") != std::string::npos);
        CHECK(std::count(csvH.begin(), csvH.end(), ',') == std::count(csvR.begin(), csvR.end(), ','));
    }

    // 7. Approaching Guest within visible police range (<= 240 m) sees Host's cops BEFORE coupling, while >240 m stays isolated.
    {
        WantedConfig cfg;
        cfg.mode = WantedMode::Proximity;
        cfg.radiusM = 120.f;
        cfg.shareCops = true;

        WantedSync host(true);
        host.reset(true, 100);
        auto mk = [&](uint32_t now, uint8_t stars, Vec3 pPos) {
            WantedSample s;
            s.now = now;
            s.localStars = stars;
            s.localPos = {0, 0, 10};
            s.hasPeer = true;
            s.peerPos = pPos;
            return s;
        };
        auto cFar = host.tick(mk(100, 3, {300.f, 0, 10}), cfg);
        CHECK(!host.coupled() && !cFar.shareHostCops);
        auto cVis = host.tick(mk(200, 3, {210.f, 0, 10}), cfg);
        CHECK(!host.coupled() && cVis.shareHostCops);
    }

    // 8. OV-28: Host (far, sameVeh=0) vs Guest (sameVeh=1) MUST decouple once and never 3.1 s ping-pong.
    {
        WantedConfig cfg;
        cfg.mode = WantedMode::Proximity;
        cfg.radiusM = 120.f;
        cfg.splitExtraM = 60.f;

        WantedSync host(true), guest(false);
        host.reset(true, 100);
        guest.reset(false, 100);

        const Vec3 pH{0, 0, 10}, pNear{10, 0, 10}, pFar{350, 0, 10};
        host.tick(makeSample(100, 0, false, pH, pNear, true), cfg);
        guest.tick(makeSample(100, 0, false, pNear, pH, true), cfg);
        auto h0 = host.tick(makeSample(200, 1, true, pH, pNear, true), cfg);
        CHECK(host.coupled() && h0.outgoing.size() == 1);
        CHECK(guest.onEvent(h0.outgoing[0], 220, cfg));
        guest.tick(makeSample(230, 1, true, pNear, pH, true), cfg);
        CHECK(guest.coupled());

        uint32_t hSplits = 0, hJoins = 0, gSplits = 0, gJoins = 0;
        for (uint32_t t = 300; t <= 12000; t += 50) {
            auto hc = host.tick(makeSample(t, 1, true, pH, pFar, false), cfg);
            if (hc.notice == WantedNotice::SplitApart) ++hSplits;
            if (hc.notice == WantedNotice::CoupledJoin) ++hJoins;
            for (const auto& ev : hc.outgoing) guest.onEvent(ev, t + 10, cfg);

            auto gc = guest.tick(makeSample(t + 20, 1, true, pFar, pH, true), cfg);
            if (gc.notice == WantedNotice::SplitApart) ++gSplits;
            if (gc.notice == WantedNotice::CoupledJoin) ++gJoins;
            for (const auto& ev : gc.outgoing) host.onEvent(ev, t + 30, cfg);
        }
        CHECK(hSplits == 1 && gSplits == 1 && hJoins == 0 && gJoins == 0);
        CHECK(!host.coupled() && !guest.coupled());
        CHECK(host.stats().crimesIgnoredFar >= 1);
    }

    // 9. Together in one car, escaping once is enough: what is left of the guest's stars while the clear takes
    //    effect must not come back to the host as a new chase. A new, bigger crime still counts.
    {
        WantedConfig cfg;
        const Vec3 pH{0, 0, 10}, pG{1, 0, 10};
        // lagMs: how long the guest's game goes on showing its star after the clear; the first clears can fail too.
        for (const uint32_t lagMs : {60u, 400u, 2500u}) {
            WantedSync host(true), guest(false);
            host.reset(true, 100);
            guest.reset(false, 100);
            uint8_t hs = 0, gs = 0;
            uint32_t escapes = 0, joins = 0, clearFrom = 0, startedAt = 0;
            for (uint32_t t = 200; t <= 90000; t += 30) {
                if (t >= 1000 && !startedAt) hs = 1, startedAt = t;
                if (hs && t - startedAt >= 18000) hs = 0, startedAt = t;  // the police give up after 18 s
                auto hc = host.tick(makeSample(t, hs, hs > 0, pH, pG, true), cfg);
                if (hc.applyStars && hc.targetStars > hs) hs = hc.targetStars, startedAt = t;
                if (hc.notice == WantedNotice::EscapedTogether) ++escapes, clearFrom = t;
                if (hc.notice == WantedNotice::CoupledJoin) ++joins;
                for (const auto& ev : hc.outgoing) guest.onEvent(ev, t + 10, cfg);
                auto gc = guest.tick(makeSample(t + 15, gs, gs > 0, pG, pH, true), cfg);
                if (gc.applyStars && (gc.targetStars > 0 || t - clearFrom >= lagMs)) gs = gc.targetStars;
                for (const auto& ev : gc.outgoing) host.onEvent(ev, t + 20, cfg);
            }
            CHECK(escapes == 1 && joins == 1);
            CHECK(hs == 0 && gs == 0);
            // Afterwards the guest's next crime is shared as before.
            guest.tick(makeSample(90100, 0, false, pG, pH, true), cfg);
            auto gc = guest.tick(makeSample(90200, 2, true, pG, pH, true), cfg);
            CHECK(!gc.outgoing.empty() && gc.outgoing[0].op == WantedOp::CrimeReport && gc.outgoing[0].stars == 2);
        }
    }
}
