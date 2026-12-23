#include "luzlink/vehdetail.h"
#include "luzlink/vehicles.h"

static void testVehicleDetails() {
    // 1. Reserved protocol slots & coexistence with S4.2/S4.3 Ev::VehicleAction sub-tags 1..7.
    {
        static_assert(static_cast<uint8_t>(Msg::VehicleDetail) == 12, "Msg::VehicleDetail must use reserved slot 12");
        static_assert(kStateKeyVehicleDetail == 7, "VehicleDetail must use reserved StateKey 7");
        static_assert(static_cast<uint8_t>(Ev::VehicleAction) == 17, "Ev::VehicleAction must use reserved slot 17");
        CHECK(msgKindOf(static_cast<uint8_t>(Msg::VehicleDetail)) == MsgKind::VehicleDetail);
        CHECK(std::string(msgKindName(MsgKind::VehicleDetail)) == "VehicleDetail");
        CHECK(evKindOf(static_cast<uint8_t>(Ev::VehicleAction)) == EvKind::VehicleAction);

        VehicleActionEvent seatEv;
        seatEv.kind = VehicleActionKind::SeatClaim;
        seatEv.netId = 7;
        seatEv.seq = 1;
        seatEv.seat = 0;
        const auto seatBytes = encodeEvent(seatEv);
        VehicleDetailAction detOut;
        CHECK(!decodeEvent(seatBytes, detOut));  // S4.5/S4.6 decoder MUST ignore S4.2/S4.3 sub-tags 1..7

        VehicleDetailAction hornEv;
        hornEv.op = VehicleDetailOp::Horn;
        hornEv.flags = kVehDetailActFromOwner | kVehDetailActActive;
        hornEv.netId = 7;
        hornEv.seq = 2;
        hornEv.value = 450;
        const auto hornBytes = encodeEvent(hornEv);
        VehicleActionEvent seatOut;
        CHECK(!decodeEvent(hornBytes, seatOut));  // S4.2/S4.3 decoder MUST ignore S4.5/S4.6 sub-tags 8..14
        CHECK(decodeEvent(hornBytes, detOut));
        CHECK(detOut == hornEv);
    }

    // 2. S4.4 Description::plateText sanitization, backwards compatibility & bounds checks.
    {
        Description dPlain;
        dPlain.kind = Thing::Vehicle;
        dPlain.model = 0xB160382E3F59FF92ull;
        EntityMessage mPlain{Life::Create, 1, dPlain, {}};
        mPlain.frame.id = 5;
        const auto bytesPlain = entityPacket(mPlain, true);

        Description dPlate = dPlain;
        dPlate.plateText = "  vi-6001abc  ";  // trims + uppercases + caps at 8
        sanitizeDescription(dPlate);
        CHECK((dPlate.flags & kDescHasPlateText) != 0);
        CHECK(dPlate.plateText == "VI-6001A");
        CHECK(descriptionDigest(dPlate) != descriptionDigest(dPlain));

        EntityMessage mPlate{Life::Create, 1, dPlate, {}};
        mPlate.frame.id = 5;
        const auto bytesPlate = entityPacket(mPlate, true);
        CHECK(bytesPlate.size() == bytesPlain.size() + 1 + 8);  // 0 overhead when empty!

        EntityMessage dec{};
        CHECK(readEntity(bytesPlate, true, dec));
        CHECK(dec.desc.plateText == "VI-6001A");
        CHECK((dec.desc.flags & kDescHasPlateText) != 0);

        // Non-vehicle must never keep plateText.
        Description dPed;
        dPed.kind = Thing::Ped;
        dPed.model = 0x11223344ull;
        dPed.plateText = "BAD";
        sanitizeDescription(dPed);
        CHECK(dPed.plateText.empty() && (dPed.flags & kDescHasPlateText) == 0);

        // Corrupt plate length (>8 or 0) or control byte must fail cleanly.
        auto badLen = bytesPlate;
        // Find "VI-6001A" and corrupt preceding length byte to 9.
        for (size_t i = 1; i + 8 <= badLen.size(); ++i) {
            if (badLen[i] == 'V' && badLen[i + 1] == 'I') {
                badLen[i - 1] = 9;
                break;
            }
        }
        CHECK(!readEntity(badLen, true, dec));
    }

    // 3. VehicleDetailState codec round-trip, bounds & 500x fuzzing.
    {
        VehicleDetailState s;
        s.timeMs = 987654;
        s.netId = 42;
        s.kind = VehicleKind::Plane;
        s.engineHp = 240;
        s.bodyHp = 610;
        s.petrolHp = 450;
        s.tyreBurstMask = 0x05;
        s.tyreRimMask = 0x01;
        s.windowBrokenMask = 0x03;
        s.doorOpenMask = 0x10;
        s.doorBrokenMask = 0x02;
        s.detailFlags = withLandingGear(kVehDetailLightsOn | kVehDetailHighBeam | kVehDetailLeftInd, 3);
        s.rotorSpeed = 190;
        s.damageEpoch = 4;

        Writer w;
        encode(s, w);
        CHECK(w.bytes().size() == 23);
        CHECK(peekType(w.bytes().data(), w.bytes().size()) == static_cast<uint8_t>(Msg::VehicleDetail));

        Reader r(w.bytes().data() + 1, w.bytes().size() - 1);
        VehicleDetailState d;
        CHECK(decode(r, d));
        CHECK(d == s);
        CHECK(vehicleLandingGear(d.detailFlags) == 3);

        // Truncation & trailing byte checks.
        bool allShortFail = true;
        for (size_t n = 1; n < w.bytes().size(); ++n) {
            Reader cut(w.bytes().data() + 1, n - 1);
            VehicleDetailState x;
            if (decode(cut, x)) allShortFail = false;
        }
        CHECK(allShortFail);
        auto extra = w.bytes();
        extra.push_back(0);
        Reader re(extra.data() + 1, extra.size() - 1);
        CHECK(!decode(re, d));

        // Invalid kind, rim-without-burst, invalid flags, landing gear > 4.
        auto badKind = w.bytes();
        badKind[7] = 99;
        { Reader rb(badKind.data() + 1, badKind.size() - 1); CHECK(!decode(rb, d)); }
        auto badRim = w.bytes();
        badRim[14] = 0x01;
        badRim[15] = 0x02;  // rim bit not in burst mask
        { Reader rb(badRim.data() + 1, badRim.size() - 1); CHECK(!decode(rb, d)); }
        auto badGear = w.bytes();
        // detailFlags is at bytes 19..20 (little-endian uint16_t); set gear bits (7..9) to 6 (invalid > 4).
        const uint16_t badFlags = static_cast<uint16_t>(6u << kVehDetailGearShift);
        badGear[19] = static_cast<uint8_t>(badFlags & 0xFFu);
        badGear[20] = static_cast<uint8_t>((badFlags >> 8) & 0xFFu);
        { Reader rb(badGear.data() + 1, badGear.size() - 1); CHECK(!decode(rb, d)); }

        uint32_t rng = 0x54565712u;
        for (int i = 0; i < 500; ++i) {
            rng = rng * 1664525u + 1013904223u;
            const size_t len = rng % 36;
            std::vector<uint8_t> junk(len);
            for (size_t k = 0; k < len; ++k) {
                rng = rng * 1664525u + 1013904223u;
                junk[k] = static_cast<uint8_t>(rng >> 24);
            }
            Reader rj(junk.data(), junk.size());
            VehicleDetailState x;
            if (decode(rj, x)) {
                CHECK(x.kind < VehicleKind::Count);
                CHECK((x.tyreRimMask & ~x.tyreBurstMask) == 0);
                CHECK(vehicleLandingGear(x.detailFlags) <= 4);
            }
        }
    }

    // 4. VehicleDetailAction codec & 500x fuzzing.
    {
        for (uint8_t op = 8; op <= 14; ++op) {
            VehicleDetailAction a;
            a.op = static_cast<VehicleDetailOp>(op);
            a.flags = kVehDetailActFromOwner | kVehDetailActActive;
            a.netId = 15;
            a.seq = 100u + op;
            a.index = 3;
            a.value = 500;
            a.engineHp = 450;
            a.bodyHp = 700;
            a.petrolHp = 800;
            const auto bytes = encodeEvent(a);
            CHECK(bytes.size() == 19);
            VehicleDetailAction d;
            CHECK(decodeEvent(bytes, d));
            CHECK(d == a);
        }
        // Invalid index (>= 8) and invalid horn duration (> 10000).
        VehicleDetailAction badIdx;
        badIdx.op = VehicleDetailOp::TyreBurst;
        badIdx.index = 9;
        VehicleDetailAction out;
        CHECK(!decodeEvent(encodeEvent(badIdx), out));

        VehicleDetailAction badHorn;
        badHorn.op = VehicleDetailOp::Horn;
        badHorn.value = 25000;
        CHECK(!decodeEvent(encodeEvent(badHorn), out));

        uint32_t rng = 0xA1145470u;
        for (int i = 0; i < 500; ++i) {
            rng = rng * 1664525u + 1013904223u;
            const size_t len = rng % 32;
            std::vector<uint8_t> junk(len);
            for (size_t k = 0; k < len; ++k) {
                rng = rng * 1664525u + 1013904223u;
                junk[k] = static_cast<uint8_t>(rng >> 24);
            }
            VehicleDetailAction x;
            if (decodeEvent(junk, x)) {
                CHECK(static_cast<uint8_t>(x.op) >= 8 && static_cast<uint8_t>(x.op) <= 14);
                CHECK((x.flags & ~kVehDetailActValidFlags) == 0);
            }
        }
    }

    // 5. S4.7 VehicleProfile checks for all 8 vehicle kinds.
    {
        const auto car = vehicleProfile(VehicleKind::Car);
        const auto bike = vehicleProfile(VehicleKind::Bike);
        const auto boat = vehicleProfile(VehicleKind::Boat);
        const auto heli = vehicleProfile(VehicleKind::Heli);
        const auto plane = vehicleProfile(VehicleKind::Plane);
        CHECK(car.hasDoors && car.hasWindows && car.hasTyres && !car.isAir && !car.isWater);
        CHECK(bike.isTwoWheeler && bike.preserveLean && !bike.hasDoors && !bike.hasWindows && bike.maxWheels == 2);
        CHECK(boat.isWater && !boat.hasDoors && !boat.hasTyres && boat.pullZScale < 0.5f);
        CHECK(heli.isAir && heli.snapDistanceM >= 16.f && heli.minSendIntervalMs == 33);
        CHECK(plane.isAir && plane.snapDistanceM >= 25.f && plane.maxExtrapolateS >= 0.4f && plane.minSendIntervalMs == 33);
    }

    // 6. Owner -> Non-owner detail/actions, bidirectional non-owner damage -> owner adoption, echo suppression & explosion latch.
    {
        VehicleDetailSync owner, guest;
        VehicleDetailConfig cfg;
        owner.configure(cfg);
        guest.configure(cfg);

        VehicleDetailState st;
        st.netId = 10;
        st.timeMs = 1000;
        st.kind = VehicleKind::Car;
        st.engineHp = 1000;
        st.bodyHp = 1000;
        st.petrolHp = 1000;

        std::vector<VehicleDetailAction> acts, confirms;
        VehicleDetailState wireDet;
        VehicleApplyCommand apply;

        CHECK(owner.observeOwned(st, 1000, true, acts, &wireDet));
        CHECK(acts.empty());
        CHECK(guest.onRemoteDetail(wireDet, false, 1020, apply));
        CHECK(apply.valid && apply.applyHealth);

        // Owner honks & opens hood (door 4) -> reliable edges emitted.
        st.timeMs = 1300;
        st.detailFlags |= kVehDetailHorn | kVehDetailLightsOn | kVehDetailHighBeam | kVehDetailLeftInd;
        st.doorOpenMask |= (1u << 4);
        CHECK(owner.observeOwned(st, 1300, true, acts, &wireDet));
        CHECK(acts.size() == 2);
        CHECK(guest.onRemoteAction(acts[0], false, 1320, apply, confirms) && apply.applyHorn && apply.hornOn);
        CHECK(guest.onRemoteAction(acts[1], false, 1320, apply, confirms) && apply.openDoorMask == (1u << 4));
        CHECK(guest.onRemoteDetail(wireDet, false, 1330, apply) && apply.applyLights && apply.highBeam && apply.leftInd);

        // Echo suppression: immediately after applying owner update (at t=1500, within 600 ms), guest must NOT bounce damage back.
        std::vector<VehicleDetailAction> reports;
        VehicleDetailState guestCopy = wireDet;
        guestCopy.tyreBurstMask |= (1u << 0);
        guest.observeRemote(guestCopy, 1500, reports);
        CHECK(reports.empty());

        // After echo window expires (t=2100), guest shoots front-left tyre (0) & smashes window (1) -> sent back to owner!
        guestCopy.timeMs = 2100;
        guestCopy.windowBrokenMask |= (1u << 1);
        guest.observeRemote(guestCopy, 2100, reports);
        CHECK(reports.size() == 2);
        CHECK((reports[0].flags & kVehDetailActFromOwner) == 0);
        CHECK(reports[0].op == VehicleDetailOp::TyreBurst && reports[0].index == 0);
        CHECK(reports[1].op == VehicleDetailOp::WindowSmash && reports[1].index == 1);

        // Owner adopts non-owner reports and emits authoritative confirmation back.
        confirms.clear();
        CHECK(owner.onRemoteAction(reports[0], true, 2120, apply, confirms));
        CHECK(apply.fromNonOwnerReport && apply.burstTyreMask == (1u << 0));
        CHECK(confirms.size() == 1 && (confirms[0].flags & kVehDetailActFromOwner) != 0);
        // Replay of the exact same report is dropped.
        CHECK(!owner.onRemoteAction(reports[0], true, 2130, apply, confirms));
        CHECK(owner.onRemoteAction(reports[1], true, 2140, apply, confirms));
        CHECK(apply.smashWindowMask == (1u << 1));

        // Bidirectional explosion: guest blows up the car at t=2600 -> owner explodes ONCE, duplicate suppressed!
        reports.clear();
        guestCopy.timeMs = 2600;
        guestCopy.detailFlags |= kVehDetailExploded;
        guestCopy.engineHp = -1000;
        guest.observeRemote(guestCopy, 2600, reports);
        CHECK(reports.size() == 1 && reports[0].op == VehicleDetailOp::VehicleExplode);
        confirms.clear();
        CHECK(owner.onRemoteAction(reports[0], true, 2620, apply, confirms));
        CHECK(apply.triggerExplode && confirms.size() == 1);
        // Second explosion event with higher seq is suppressed by latch!
        VehicleDetailAction dupExpl = reports[0];
        dupExpl.seq++;
        CHECK(!owner.onRemoteAction(dupExpl, true, 2650, apply, confirms));
        CHECK(owner.stats().explosionsSuppressed == 1);

        // remoteDamage=false denies non-owner reports cleanly.
        VehicleDetailSync strictOwner;
        VehicleDetailConfig strictCfg;
        strictCfg.remoteDamage = false;
        strictOwner.configure(strictCfg);
        VehicleDetailAction rep;
        rep.op = VehicleDetailOp::TyreBurst;
        rep.netId = 99;
        rep.seq = 1;
        rep.index = 2;
        CHECK(!strictOwner.onRemoteAction(rep, true, 3000, apply, confirms));
        CHECK(strictOwner.stats().remoteReportsDenied == 1);
    }

    // 7. uint32_t timer wrap-around.
    {
        VehicleDetailSync owner, guest;
        VehicleDetailState st;
        st.netId = 3;
        st.timeMs = 0xFFFFFF00u;
        std::vector<VehicleDetailAction> acts;
        VehicleDetailState outDet;
        CHECK(owner.observeOwned(st, 0xFFFFFF00u, true, acts, &outDet));
        VehicleApplyCommand apply;
        CHECK(guest.onRemoteDetail(outDet, false, 0xFFFFFF20u, apply));
        st.timeMs = 0x00000300u;
        st.engineHp = 500;
        CHECK(owner.observeOwned(st, 0x00000300u, true, acts, &outDet));
        CHECK(guest.onRemoteDetail(outDet, false, 0x00000320u, apply));
        CHECK(apply.applyHealth && apply.engineHp == 500);
    }

    // 8. End-to-end encrypted Link + 30% packet loss + TrafficLog CSV verification.
    {
        Link host, guest;
        TrafficLog hostLog, guestLog;
        hostLog.reset(0);
        guestLog.reset(0);
        host.setTrafficLog(&hostLog);
        guest.setTrafficLog(&guestLog);

        PeerInfo hp, gp;
        hp.session = 0x4401;
        gp.session = 0x4402;
        hp.version = gp.version = kLinkVersion;
        host.start(Link::Role::Host, 0, hp, 0);
        guest.start(Link::Role::Guest, 1, gp, 0);

        SimNet h2g({"loss30", 35, 20, 0.30f}, 44);
        SimNet g2h({"loss30", 35, 20, 0.30f}, 45);

        VehicleDetailSync hSync, gSync;
        bool guestGotExpl = false, guestGotHorn = false, hostGotRemoteTyre = false;
        uint32_t csvVehDetailIn = 0, csvVehDetailOut = 0, csvEvVehIn = 0;

        for (uint32_t t = 0; t < 7000; t += 20) {
            host.tick(t);
            guest.tick(t);
            if (host.state() == Link::State::Connected && guest.state() == Link::State::Connected) {
                VehicleDetailState hs;
                hs.timeMs = t;
                hs.netId = 12;
                hs.kind = VehicleKind::Heli;
                hs.engineHp = t >= 4500 ? -1000 : (t >= 2000 ? 350 : 1000);
                hs.rotorSpeed = 220;
                if (t >= 1800 && t < 2400) hs.detailFlags |= kVehDetailHorn;
                if (t >= 4500) hs.detailFlags |= kVehDetailExploded;
                std::vector<VehicleDetailAction> hActs;
                VehicleDetailState outDet;
                if (hSync.observeOwned(hs, t, true, hActs, &outDet)) {
                    Writer w;
                    encode(outDet, w);
                    host.send(w.bytes(), priorityOf(Channel::Vehicle), kStateKeyVehicleDetail);
                }
                for (const auto& a : hActs) host.post(encodeEvent(a));

                // Guest reports a tyre/skid damage event back at t=3200 (after echo window).
                if (t == 3200) {
                    VehicleDetailState gs;
                    gs.timeMs = t;
                    gs.netId = 12;
                    gs.kind = VehicleKind::Heli;
                    gs.tyreBurstMask = 0x02;
                    std::vector<VehicleDetailAction> gReps;
                    gSync.observeRemote(gs, t + 1000, gReps);  // outside echo window
                    for (const auto& r : gReps) guest.post(encodeEvent(r));
                }
            }
            host.flush(t);
            guest.flush(t);
            for (const auto& o : host.outbox()) h2g.send(t, o.data);
            for (const auto& o : guest.outbox()) g2h.send(t, o.data);
            host.outbox().clear();
            guest.outbox().clear();

            std::vector<uint8_t> pkt;
            while (h2g.receive(t, pkt)) guest.onPacket(1, pkt.data(), pkt.size(), t);
            while (g2h.receive(t, pkt)) host.onPacket(2, pkt.data(), pkt.size(), t);

            for (const auto& d : guest.inbox()) {
                if (d.event) {
                    VehicleDetailAction ev;
                    if (decodeEvent(d.data, ev)) {
                        VehicleApplyCommand ap;
                        std::vector<VehicleDetailAction> cf;
                        if (gSync.onRemoteAction(ev, false, t, ap, cf)) {
                            if (ap.applyHorn && ap.hornOn) guestGotHorn = true;
                            if (ap.triggerExplode) guestGotExpl = true;
                        }
                    }
                } else if (!d.data.empty() && d.data[0] == static_cast<uint8_t>(Msg::VehicleDetail)) {
                    Reader r(d.data.data() + 1, d.data.size() - 1);
                    VehicleDetailState vs;
                    if (decode(r, vs)) {
                        VehicleApplyCommand ap;
                        if (gSync.onRemoteDetail(vs, false, t, ap)) {
                            if (ap.triggerExplode) guestGotExpl = true;
                        }
                    }
                }
            }
            guest.inbox().clear();

            for (const auto& d : host.inbox()) {
                if (d.event) {
                    VehicleDetailAction ev;
                    if (decodeEvent(d.data, ev)) {
                        VehicleApplyCommand ap;
                        std::vector<VehicleDetailAction> cf;
                        if (hSync.onRemoteAction(ev, true, t, ap, cf)) {
                            if (ap.fromNonOwnerReport && ap.burstTyreMask == 0x02) hostGotRemoteTyre = true;
                        }
                    }
                }
            }
            host.inbox().clear();

            if (hostLog.advance(t, host.stats(), 1.f, SyncLevel::Ok))
                csvVehDetailOut += hostLog.latest().msgOut[static_cast<size_t>(MsgKind::VehicleDetail)].count;
            if (guestLog.advance(t, guest.stats(), 1.f, SyncLevel::Ok)) {
                csvVehDetailIn += guestLog.latest().msgIn[static_cast<size_t>(MsgKind::VehicleDetail)].count;
                csvEvVehIn += guestLog.latest().evIn[static_cast<size_t>(EvKind::VehicleAction)].count;
            }
        }
        CHECK(guestGotHorn);
        CHECK(guestGotExpl);
        CHECK(hostGotRemoteTyre);
        CHECK(csvVehDetailOut >= 3 && csvVehDetailIn >= 2);
        CHECK(csvEvVehIn >= 2);
        CHECK(TrafficLog::csvHeader().find("veh_detail_in,veh_detail_out") != std::string::npos);
        const std::string hdr = TrafficLog::csvHeader();
        const std::string row = TrafficLog::csvRow(guestLog.latest());
        CHECK(std::count(hdr.begin(), hdr.end(), ',') == std::count(row.begin(), row.end(), ','));
    }

    // A copy made after its damage came in gets all of it, and a damaged car repeats itself in case a packet was lost.
    {
        VehicleDetailSync owner, guest;
        VehicleDetailState st;
        st.netId = 77;
        st.timeMs = 1000;
        st.engineHp = 600;
        st.bodyHp = 500;
        st.windowBrokenMask = 1;
        VehicleApplyCommand cmd;
        CHECK(!guest.reapply(77, 1000, cmd));
        CHECK(guest.onRemoteDetail(st, false, 1000, cmd));
        CHECK(guest.reapply(77, 9000, cmd));
        CHECK(cmd.applyHealth && cmd.engineHp == 600 && cmd.smashWindowMask == 1);

        std::vector<VehicleDetailAction> acts;
        VehicleDetailState out;
        CHECK(owner.observeOwned(st, 1000, false, acts, &out));
        CHECK(!owner.observeOwned(st, 2000, false, acts, &out));
        CHECK(owner.observeOwned(st, 5200, false, acts, &out));
        CHECK(vehicleDetailKey(1) != vehicleDetailKey(2));

        // The boot of the partner's car: opened here it opens there; a copy that never opened shuts nothing.
        acts.clear();
        guest.observeRemoteDoors(77, 0, 20000, acts);
        CHECK(acts.empty());
        guest.observeRemoteDoors(77, 0x20, 20200, acts);
        CHECK(acts.size() == 1 && acts[0].index == 5 && guest.ownerDoors(77) == 0x20);
        std::vector<VehicleDetailAction> confirm;
        CHECK(owner.onRemoteAction(acts[0], true, 20250, cmd, confirm));
        CHECK(cmd.openDoorMask == 0x20 && confirm.empty());
        st.doorOpenMask = 0x10;
        st.timeMs = 30000;
        CHECK(guest.onRemoteDetail(st, false, 30000, cmd));
        acts.clear();
        guest.observeRemoteDoors(77, 0, 33000, acts);
        guest.observeRemoteDoors(77, 0, 33200, acts);
        CHECK(acts.empty() && guest.ownerDoors(77) == 0x10);
    }
}
