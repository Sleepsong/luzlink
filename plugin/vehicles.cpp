#include "vehicles.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>

#include "main.h"
#include "natives.h"
#include "safe_ecs.h"

namespace luzlink::game {

namespace {
// Popups follow the Windows UI language, like Ghost::say callers in ghost.cpp.
bool uiGerman() {
    static const bool de = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_GERMAN;
    return de;
}
const char* ui(const char* en, const char* de) { return uiGerman() ? de : en; }

bool readIniBool(const std::wstring& path, const wchar_t* key, bool def) {
    return GetPrivateProfileIntW(L"vehicles", key, def ? 1 : 0, path.c_str()) != 0;
}

void writeIniBool(const std::wstring& path, const wchar_t* key, bool val) {
    WritePrivateProfileStringW(L"vehicles", key, val ? L"1" : L"0", path.c_str());
}

bool exists(Entity e) { return e.valid() && ENTITY::DOES_ENTITY_EXIST(e) != FALSE; }

}  // namespace

void VehicleController::load(const std::wstring& iniPath) {
    cfg_.passengerRedirect = readIniBool(iniPath, L"passenger_redirect", true);
    cfg_.autoTakeover = readIniBool(iniPath, L"auto_takeover", true);
    cfg_.autoAcceptSwap = readIniBool(iniPath, L"auto_swap", true);
    cfg_.drivebySync = readIniBool(iniPath, L"driveby", true);
    cfg_.probe = readIniBool(iniPath, L"probe", false);
    sync_.configure(cfg_);
    info_.config = cfg_;
}

void VehicleController::clearRadio() {
    if (exists(radioCar_)) {
        if (appliedStation_ == 255) AUDIO::_REMOVE_ENTITY_RADIO_STATE_OVERRIDE(radioCar_);
        else AUDIO::_REMOVE_ENTITY_RADIO_OVERRIDE(radioCar_);
    }
    radioCar_ = {};
}

void VehicleController::soleDriver(Entity car, Entity driver, uint32_t now) {
    soleSeen_ = now ? now : 1u;
    if (soleCar_ == car && timeDiff(now, soleAt_) < 1000) return;
    if (soleCar_ != car) freeWheel();
    VEHICLE::SET_VEHICLE_EXCLUSIVE_DRIVER(car, driver, 0);
    soleCar_ = car;
    soleAt_ = now;
}

void VehicleController::freeWheel() {
    if (exists(soleCar_)) VEHICLE::SET_VEHICLE_EXCLUSIVE_DRIVER(soleCar_, wheelTrial == 2 ? activeLocalPed() : Entity{}, 0);
    soleCar_ = {};
}

void VehicleController::reset(uint32_t now) {
    clearRadio();
    freeWheel();
    rideCar_ = {};
    rideAt_ = 0;
    radio_ = {};
    radioSent_ = radioReceived_ = radioApplied_ = attempted_ = 0;
    sync_.reset(now);
    sync_.configure(cfg_);
    info_ = Info{};
    info_.config = cfg_;
    redirected_ = {};
    granted_ = false;
    redirectVeh_ = 0;
    redirectSeat_ = kSeatNone;
    lastRedirectAt_ = 0;
    lastFullToastAt_ = 0;
    lastRemoteVeh_ = 0;
    lastRemoteSeat_ = kSeatNone;
    swapExecVeh_ = 0;
    swapExecBecomeDriver_ = false;
    swapExecTargetSeat_ = kSeatNone;
    swapExecAt_ = 0;
    swapSeatApplied_ = false;
    contestedAt_ = 0;
}

void VehicleController::setPassengerRedirect(bool on, const std::wstring& iniPath) {
    cfg_.passengerRedirect = on;
    writeIniBool(iniPath, L"passenger_redirect", on);
    sync_.configure(cfg_);
    info_.config = cfg_;
}

void VehicleController::setAutoTakeover(bool on, const std::wstring& iniPath) {
    cfg_.autoTakeover = on;
    writeIniBool(iniPath, L"auto_takeover", on);
    sync_.configure(cfg_);
    info_.config = cfg_;
}

void VehicleController::setAutoAcceptSwap(bool on, const std::wstring& iniPath) {
    cfg_.autoAcceptSwap = on;
    writeIniBool(iniPath, L"auto_swap", on);
    sync_.configure(cfg_);
    info_.config = cfg_;
}

void VehicleController::setDrivebySync(bool on, const std::wstring& iniPath) {
    cfg_.drivebySync = on;
    writeIniBool(iniPath, L"driveby", on);
    sync_.configure(cfg_);
    info_.config = cfg_;
}

void VehicleController::setProbe(bool on, const std::wstring& iniPath) {
    cfg_.probe = on;
    writeIniBool(iniPath, L"probe", on);
    sync_.configure(cfg_);
    info_.config = cfg_;
}

void VehicleController::recordDrivebyShots(uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) sync_.recordDrivebyShot();
    info_.stats = sync_.stats();
}

int8_t VehicleController::peerSeatIn(NetId vehId, Entity vehEntity, const PedState* peer, Entity puppet) {
    if (peer && peer->sharedVehicle && peer->vehicle == vehId && peer->move == Move::Vehicle &&
        peer->seat != kNoSeat) {
        const int seat = static_cast<int>(peer->seat) - 1;
        if (seat >= kSeatDriver && seat <= kSeatMaxPassenger) return static_cast<int8_t>(seat);
    }
    if (exists(puppet) && exists(vehEntity) && PED::IS_PED_IN_ANY_VEHICLE(puppet, FALSE, FALSE, FALSE) &&
        PED::GET_VEHICLE_PED_IS_USING(puppet, FALSE) == vehEntity) {
        const int seat = seatOf(puppet, vehEntity);
        if (seat >= kSeatDriver && seat <= kSeatMaxPassenger) return static_cast<int8_t>(seat);
    }
    return kSeatNone;
}

VehicleSnapshot VehicleController::buildSnapshot(NetId netId, const SharedWorld& shared, const PedState* peer,
                                                 Entity puppet) const {
    VehicleSnapshot snap;
    const auto meta = shared.vehicleMeta(netId);
    if (!meta.known) return snap;
    snap.known = true;
    snap.mine = meta.mine;
    snap.pinned = meta.pinned;
    snap.locked = false;
    snap.occupiedMask = meta.seatsMask;
    snap.maxPassengers = meta.maxPassengers;

    const Entity me = activeLocalPed();
    if (exists(me) && exists(meta.ref) && PED::IS_PED_IN_ANY_VEHICLE(me, FALSE, FALSE, FALSE) &&
        PED::GET_VEHICLE_PED_IS_USING(me, FALSE) == meta.ref) {
        const int s = seatOf(me, meta.ref);
        if (s >= kSeatDriver && s <= kSeatMaxPassenger) {
            snap.localSeat = static_cast<int8_t>(s);
            snap.occupiedMask |= seatBit(snap.localSeat);
        }
    }
    snap.peerSeat = peerSeatIn(netId, meta.ref, peer, puppet);
    if (snap.peerSeat >= kSeatDriver) snap.occupiedMask |= seatBit(snap.peerSeat);
    return snap;
}

bool VehicleController::triggerDriverSwap(uint32_t now) {
    if (sync_.swapPhase() == SwapPhase::IncomingAsk) return sync_.respondDriverSwap(true, now);
    if (!info_.sameVehicle || info_.sharedVehId == 0) return false;
    return sync_.requestDriverSwap(info_.sharedVehId, info_.localSeat, info_.peerSeat, false, now);
}

void VehicleController::onEvent(const VehicleActionEvent& ev, const SharedWorld& shared, const PedState* peer,
                                Entity puppet, uint32_t now) {
    const VehicleSnapshot snap = buildSnapshot(ev.netId, shared, peer, puppet);
    sync_.onEvent(ev, snap, now);
    if (cfg_.probe) {
        char line[192];
        std::snprintf(line, sizeof(line), "LuzLink: vehicle (S4.2/S4.3): rx %s veh=%u seq=%u seat=%d alt=%d reason=%s",
                      vehicleActionKindName(ev.kind), unsigned(ev.netId), ev.seq, int(ev.seat), int(ev.altSeat),
                      seatDenyReasonName(ev.reason));
        logLine(line);
    }
}

void VehicleController::tick(Link& link, SharedWorld& shared, uint32_t now, const PedState* peer, Entity puppet,
                             bool suspended, const NotifyFn& notify) {
    const Entity me = activeLocalPed();
    const bool validMe = exists(me);
    const Entity myCar = validMe ? playerCar() : Entity{};
    const NetId localVehId = myCar.valid() ? shared.idOf(myCar) : 0;

    int8_t localSeat = kSeatNone;
    if (validMe && myCar.valid()) {
        const int s = seatOf(me, myCar);
        if (s >= kSeatDriver && s <= kSeatMaxPassenger) localSeat = static_cast<int8_t>(s);
    }

    SharedWorld::VehicleMeta localMeta{};
    int8_t peerSeat = kSeatNone;
    if (localVehId != 0) {
        localMeta = shared.vehicleMeta(localVehId);
        peerSeat = peerSeatIn(localVehId, myCar, peer, puppet);
    }

    // Only the current owner driving with the partner aboard publishes a station.
    const bool paired = !suspended && localMeta.known && !localMeta.pinned && localVehId && myCar.valid();
    const NetId driver = paired && localMeta.mine && localSeat == kSeatDriver && peerSeat >= 0 ? localVehId : 0;
    const NetId listener = paired && !localMeta.mine && localSeat >= 0 && peerSeat == kSeatDriver ? localVehId : 0;
    if (radio_.poll(driver, now)) {
        const int index = AUDIO::GET_PLAYER_RADIO_STATION_INDEX();
        if (index >= 0 && index <= 255 && radio_.change(driver, static_cast<uint8_t>(index), now) &&
            link.post(encodeEvent(radio_.sent))) ++radioSent_;
    }
    const auto& tune = radio_.received;
    const bool listening = radio_.current(listener, now);
    if (radioCar_.valid() && (!listening || radioCar_ != myCar || appliedStation_ != tune.station))
        clearRadio();
    if (!listening) attempted_ = 0;
    if (listening && !radioCar_.valid() && attempted_ != tune.seq) {
        attempted_ = tune.seq;
        bool ok = false;
        if (tune.station == 255) {
            ok = AUDIO::_TURN_ENTITY_RADIO_OFF(myCar, FALSE) != FALSE;
        } else {
            // Resolve locally. No network pointer or hash reaches the audio engine.
            const uint32_t hash = static_cast<uint32_t>(AUDIO::GET_RADIO_STATION_NAME(tune.station));
            if (hash && hash != 0xebe23568u) {
                // Synchronous read-only record, offsets verified in research/fahrzeuge.md.
                struct alignas(16) Override {
                    uint64_t header = 0;
                    uint32_t scope = 8, station = 0;
                    uint8_t rest[48]{};
                };
                alignas(16) Override input;
                input.station = hash;
                ok = AUDIO::_PUSH_ENTITY_RADIO_OVERRIDE(myCar, reinterpret_cast<uint64_t>(&input)) != FALSE;
            }
        }
        if (ok) {
            radioCar_ = myCar;
            appliedStation_ = tune.station;
            ++radioApplied_;
        }
    }

    // 1. S4.2 Seat Release when leaving a remote shared vehicle.
    if (lastRemoteVeh_ != 0 && (localVehId != lastRemoteVeh_ || localMeta.mine)) {
        if (localVehId != lastRemoteVeh_) sync_.releaseSeat(lastRemoteVeh_, lastRemoteSeat_, now);
        lastRemoteVeh_ = 0;
        lastRemoteSeat_ = kSeatNone;
    }
    if (localVehId != 0 && localMeta.known && !localMeta.mine && localSeat >= 0) {
        lastRemoteVeh_ = localVehId;
        lastRemoteSeat_ = localSeat;
    }

    // 2. S4.2 Auto-Passenger Redirect when pressing Enter on a shared vehicle whose driver seat (-1) is occupied.
    const bool enteringNow = cfg_.passengerRedirect && !suspended && validMe && !myCar.valid() &&
        PED::IS_PED_GETTING_INTO_A_VEHICLE(me) != FALSE;
    // Never throw the partner out of the car. With stars the game goes for the wheel by itself, and once it drags somebody
    // out it is too late: so into a passenger seat as soon as it reaches for the driver's door, and again until it is so.
    const bool partnerDrives = cfg_.passengerRedirect && exists(puppet) && validMe && !myCar.valid();
    // Beside the partner, too: about a second after a star the game has the passenger throw the driver out, without any
    // button, as from a taxi. Not from the car's exclusive driver (self-test 2026-12-24: no help were SET_PED_CAN_BE_DRAGGED_OUT,
    // the seat preference and locked doors). Only while this player sits beside it: outside, being dragged out is how a press
    // at the driver's door is noticed, and once the partner has left the wheel this player may take it.
    const bool besideNow = cfg_.passengerRedirect && exists(puppet) && validMe && !suspended && rideTrial == -1 && wheelTrial != 1 && myCar.valid() &&
                           localSeat >= 0 && sync_.swapPhase() == SwapPhase::Idle &&
                           VEHICLE::GET_PED_IN_VEHICLE_SEAT(myCar, kSeatDriver) == puppet;
    if (besideNow) soleDriver(myCar, puppet, now);
    else if (soleCar_.valid() && (timeDiff(now, soleSeen_) >= 400 || !exists(puppet) || sync_.swapPhase() != SwapPhase::Idle)) freeWheel();
    if (cfg_.passengerRedirect && exists(puppet) && validMe && !suspended) {
        const bool beside = myCar.valid() && localSeat >= 0 && VEHICLE::GET_PED_IN_VEHICLE_SEAT(myCar, kSeatDriver) == puppet;
        if (beside) {
            rideCar_ = myCar;
            rideSeat_ = localSeat;
            rideAt_ = now ? now : 1u;
        }
        const bool riding = exists(rideCar_) && rideAt_ && timeDiff(now, rideAt_) < 1500;
        const bool dragging = rideTrial == -1 && riding && PED::IS_PED_JACKING(me) != FALSE && (beside || PED::GET_JACK_TARGET(me) == puppet);
        const bool thrown = riding && !beside && pulledAt_ && timeDiff(now, pulledAt_) < 400 && pulledFrom_ == rideCar_;
        if ((dragging || thrown) && (!rideBackAt_ || timeDiff(now, rideBackAt_) >= 500)) {
            rideBackAt_ = now ? now : 1u;
            pulledAt_ = 0;
            TASK::CLEAR_PED_TASKS_IMMEDIATELY(me, FALSE, FALSE);
            PED::SET_PED_INTO_VEHICLE(me, rideCar_, rideSeat_);
            if (VEHICLE::GET_PED_IN_VEHICLE_SEAT(rideCar_, kSeatDriver) != puppet) {
                TASK::CLEAR_PED_TASKS_IMMEDIATELY(puppet, FALSE, FALSE);
                PED::SET_PED_INTO_VEHICLE(puppet, rideCar_, kSeatDriver);
            }
            if (++rideBacks_ <= 12) {
                char line[160];
                std::snprintf(line, sizeof(line), "LuzLink: you stay beside the partner (%s): back in seat %d, time %d, stars %d",
                              dragging ? "the game was dragging" : "the figure was out", rideSeat_, rideBacks_,
                              PLAYER::GET_PLAYER_WANTED_LEVEL(me));
                shareLog(line);
            }
            return;
        }
    }
    if (partnerDrives && !seatCar_.valid()) {
        const bool jacking = PED::IS_PED_JACKING(me) != FALSE && PED::GET_JACK_TARGET(me) == puppet;
        Entity toward = enteringNow ? PED::GET_VEHICLE_PED_IS_ENTERING(me, FALSE) : Entity{};
        const bool named = exists(toward);
        // The game does not always say into which car: then it is the partner's, when that is at hand.
        if (enteringNow && !named) {
            const Entity theirs = PED::GET_VEHICLE_PED_IS_USING(puppet, FALSE);
            if (exists(theirs) && length(fromGame(ENTITY::GET_ENTITY_COORDS(theirs, FALSE)) -
                                         fromGame(ENTITY::GET_ENTITY_COORDS(me, FALSE))) < 4.f)
                toward = theirs;
        }
        const int aim = enteringNow && ecs::canUsePedIntelligence(me) ? PED::GET_SEAT_PED_IS_TRYING_TO_ENTER(me) : -9;
        const int stars = enteringNow ? PLAYER::GET_PLAYER_WANTED_LEVEL(me) : 0;
        const bool theirCar = exists(toward) && VEHICLE::GET_PED_IN_VEHICLE_SEAT(toward, kSeatDriver) == puppet;
        // Below 0: the wheel, or a seat the game does not tell.
        const bool wheel = theirCar && aim < 0 && stars > 0;
        if (enteringNow && theirCar && boardLogs_ < 12 && (aim != boardAim_ || named != boardNamed_)) {
            ++boardLogs_;
            char line[160];
            std::snprintf(line, sizeof(line), "LuzLink: you get into the partner's car: seat aimed at %d, car named %d, stars %d", aim,
                          named ? 1 : 0, stars);
            shareLog(line);
        }
        boardAim_ = enteringNow ? aim : -99;
        boardNamed_ = named;
        // The game drags the partner's figure out without a word about it: the figure tells.
        const bool pulled = pulledAt_ && timeDiff(now, pulledAt_) < 400 && exists(pulledFrom_) && PLAYER::GET_PLAYER_WANTED_LEVEL(me) > 0 &&
                            length(fromGame(ENTITY::GET_ENTITY_COORDS(pulledFrom_, FALSE)) - fromGame(ENTITY::GET_ENTITY_COORDS(me, FALSE))) < 3.5f;
        if (jacking || wheel || pulled) {
            seatCar_ = pulled ? pulledFrom_ : wheel ? toward : PED::GET_VEHICLE_PED_IS_USING(puppet, FALSE);
            seatFrom_ = now ? now : 1u;
            seatTries_ = 0;
            seatWhy_ = pulled ? "the figure was pulled out" : jacking ? "already dragging" : "reaching for the wheel";
            pulledAt_ = 0;
        }
    }
    if (seatCar_.valid()) {
        const bool in = myCar.valid() && myCar == seatCar_;
        const bool gone = !exists(seatCar_) || !validMe || !exists(puppet) ||
                          length(fromGame(ENTITY::GET_ENTITY_COORDS(seatCar_, FALSE)) - fromGame(ENTITY::GET_ENTITY_COORDS(me, FALSE))) > 7.f;
        if (!in && !gone && timeDiff(now, seatFrom_) < 2500) {
            ++seatTries_;
            TASK::CLEAR_PED_TASKS_IMMEDIATELY(me, FALSE, FALSE);
            const int seats = std::clamp(VEHICLE::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(seatCar_), 0, static_cast<int>(kSeatMaxPassenger));
            for (int seat = 0; seat < seats; ++seat) {
                if (VEHICLE::GET_PED_IN_VEHICLE_SEAT(seatCar_, seat).valid()) continue;
                PED::SET_PED_INTO_VEHICLE(me, seatCar_, seat);
                break;
            }
            if (VEHICLE::GET_PED_IN_VEHICLE_SEAT(seatCar_, kSeatDriver) != puppet) {
                TASK::CLEAR_PED_TASKS_IMMEDIATELY(puppet, FALSE, FALSE);
                PED::SET_PED_INTO_VEHICLE(puppet, seatCar_, kSeatDriver);
            }
        } else {
            char line[176];
            std::snprintf(line, sizeof(line), "LuzLink: the partner stays at the wheel (%s): you %s after %d tries, seat %d", seatWhy_,
                          in ? "are in" : gone ? "are too far away" : "did not get in", seatTries_, in ? int(localSeat) : -2);
            shareLog(line);
            seatCar_ = {};
        }
    }
    if (enteringNow) {
        const Entity entering = PED::GET_VEHICLE_PED_IS_ENTERING(me, FALSE);
        const NetId vid = exists(entering) ? shared.idOf(entering) : 0;
        if (vid != redirectVeh_) {
            redirected_ = {};
            granted_ = false;
            redirectVeh_ = 0;
        }
        if (vid != 0 && ecs::canUsePedIntelligence(me)) {
            const int tryingSeat = PED::GET_SEAT_PED_IS_TRYING_TO_ENTER(me);
            const auto meta = shared.vehicleMeta(vid);
            const int8_t pSeat = peerSeatIn(vid, entering, peer, puppet);
            uint16_t occMask = meta.seatsMask;
            if (pSeat >= kSeatDriver) occMask |= seatBit(pSeat);
            const Entity driverPed = VEHICLE::GET_PED_IN_VEHICLE_SEAT(entering, kSeatDriver);
            const bool driverBusy = (driverPed.valid() && driverPed != me) || isDriverOccupied(occMask);

            if (!seatCar_.valid() && tryingSeat == kSeatDriver && driverBusy &&
                (redirectVeh_ != vid || now - lastRedirectAt_ >= 500)) {
                const int8_t maxPass = meta.maxPassengers;
                int8_t chosen = kSeatNone;
                if (sync_.requestPassengerSeat(vid, occMask, maxPass, 0, now, &chosen) && chosen >= 0) {
                    TASK::TASK_ENTER_VEHICLE(me, entering, 5000, chosen, 2.0f, 1);
                    redirected_ = {vid, chosen, now};
                    granted_ = false;
                    sync_.recordRedirect();
                    redirectVeh_ = vid;
                    redirectSeat_ = chosen;
                    lastRedirectAt_ = now;
                    if (cfg_.probe) {
                        char line[160];
                        std::snprintf(line, sizeof(line),
                                      "LuzLink: vehicle (S4.2): auto-redirected boarding on veh=%u to passenger seat %d",
                                      unsigned(vid), int(chosen));
                        logLine(line);
                    }
                } else if (pickFreePassengerSeat(occMask, maxPass, 0) < 0) {
                    TASK::CLEAR_PED_TASKS(me, FALSE, FALSE);
                    if (!lastFullToastAt_ || timeDiff(now, lastFullToastAt_) >= 2000) {
                        lastFullToastAt_ = now;
                        if (notify) notify(ui("Vehicle is full — driver seat taken", "Fahrzeug ist voll — Fahrersitz ist besetzt"), true, 2);
                    }
                }
            }
        }
    } else {
        redirected_ = {};
        granted_ = false;
        redirectVeh_ = 0;
        redirectSeat_ = kSeatNone;
    }

    // 3. S4.3 Empty-Driver Ownership Takeover when local player sits into seat -1 of a remote shared car.
    if (!suspended && localVehId != 0 && localSeat == kSeatDriver && localMeta.known && !localMeta.mine) {
        if (sync_.shouldRequestDriverTakeover(localVehId, localSeat, localMeta.mine, localMeta.pinned, localMeta.asking,
                                              now)) {
            shared.requestVehicleOwnership(link, localVehId, now);
            if (cfg_.probe) {
                char line[160];
                std::snprintf(line, sizeof(line),
                              "LuzLink: vehicle (S4.3): requested driver ownership takeover for veh=%u",
                              unsigned(localVehId));
                logLine(line);
            }
        }
    }

    // The partner drives this car and this player has got into the driver's seat too (the figure was not in it yet, or
    // the game let us): move over. Whoever does not own the car gives way, so never both.
    const bool contested = !suspended && validMe && localVehId != 0 && localSeat == kSeatDriver && localMeta.known &&
                           !localMeta.mine && !localMeta.pinned && sync_.swapPhase() == SwapPhase::Idle && peer &&
                           peer->sharedVehicle && peer->vehicle == localVehId && peer->move == Move::Vehicle &&
                           static_cast<int>(peer->seat) - 1 == kSeatDriver;
    if (!contested) {
        contestedAt_ = 0;
    } else if (!contestedAt_) {
        contestedAt_ = now ? now : 1u;
    } else if (timeDiff(now, contestedAt_) >= 600) {
        contestedAt_ = now ? now : 1u;
        const int passengers = std::clamp(VEHICLE::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(myCar), 0,
                                          static_cast<int>(kSeatMaxPassenger));
        for (int seat = 0; seat < passengers; ++seat) {
            if (VEHICLE::GET_PED_IN_VEHICLE_SEAT(myCar, seat).valid()) continue;
            PED::SET_PED_INTO_VEHICLE(me, myCar, seat);
            char line[128];
            std::snprintf(line, sizeof(line), "LuzLink: both in the driver's seat of car %u: you move to seat %d",
                          unsigned(localVehId), seat);
            logLine(line);
            break;
        }
    }

    // 4. Advance cooperative swap override in SharedWorld and check swap settlement.
    const NetId swapVeh = sync_.swapVehicle();
    shared.setSwapTransferOverride(sync_.swapAllowsOwnershipTransfer(swapVeh) ? swapVeh : 0);
    if (sync_.swapPhase() == SwapPhase::Executing && swapVeh != 0) {
        if (localVehId == swapVeh) {
            sync_.notifySwapSettled(localVehId, localSeat, peerSeat, localMeta.mine, now);
        }
    }

    // 5. Tick VehicleSync core state machine and flush outgoing reliable events.
    const VehicleDrain drain = sync_.tick(now);
    for (const auto& ev : drain.outgoing) {
        link.post(encodeEvent(ev));
        if (cfg_.probe) {
            char line[192];
            std::snprintf(line, sizeof(line), "LuzLink: vehicle (S4.2/S4.3): tx %s veh=%u seq=%u seat=%d alt=%d reason=%s",
                          vehicleActionKindName(ev.kind), unsigned(ev.netId), ev.seq, int(ev.seat), int(ev.altSeat),
                          seatDenyReasonName(ev.reason));
            logLine(line);
        }
    }

    // 6. Apply owner seat grant fallback or denial while boarding.
    if (drain.seatGranted && validMe && !myCar.valid() && PED::IS_PED_GETTING_INTO_A_VEHICLE(me) &&
        drain.grantedVehicle == redirectVeh_ && drain.grantedSeat >= 0) {
        granted_ = true;
        const Entity car = shared.entityOf(drain.grantedVehicle);
        if (exists(car) && drain.grantedSeat != redirectSeat_) {
            redirected_ = {redirectVeh_, drain.grantedSeat, now};
            TASK::TASK_ENTER_VEHICLE(me, car, 5000, drain.grantedSeat, 2.0f, 1);
            redirectSeat_ = drain.grantedSeat;
        }
    }
    if (drain.seatDenied && validMe && !myCar.valid() && PED::IS_PED_GETTING_INTO_A_VEHICLE(me)) {
        const Entity entering = PED::GET_VEHICLE_PED_IS_ENTERING(me, FALSE);
        if (exists(entering) && shared.idOf(entering) == drain.deniedVehicle) {
            granted_ = false;
            redirected_ = {};
            TASK::CLEAR_PED_TASKS(me, FALSE, FALSE);
            if (notify) {
                const char* msg = drain.denyReason == SeatDenyReason::DriverProtected
                                      ? ui("Driver seat is protected — no free passenger seat", "Fahrersitz ist geschützt — kein freier Beifahrersitz")
                                      : drain.denyReason == SeatDenyReason::Full
                                            ? ui("Vehicle is full", "Fahrzeug ist voll")
                                            : ui("Owner declined boarding", "Einstieg vom Besitzer abgelehnt");
                notify(msg, true, 2);
            }
        }
    }

    // Never force an interrupted local attempt or a seat the owner has not granted.
    if (granted_ && enteringNow && redirected_.car && now - lastRedirectAt_ < cfg_.reservationTtlMs) {
        const auto meta = shared.vehicleMeta(redirectVeh_);
        if (meta.known && !meta.pinned && exists(meta.ref) && redirectSeat_ < meta.maxPassengers &&
            redirected_.step(redirectVeh_, redirectSeat_, ENTITY::GET_ENTITY_SPEED(meta.ref), false, now) ==
                BoardingStep::Warp && !VEHICLE::GET_PED_IN_VEHICLE_SEAT(meta.ref, redirectSeat_).valid()) {
            PED::SET_PED_INTO_VEHICLE(me, meta.ref, redirectSeat_);
            granted_ = false;
        }
    }

    // 7. Apply cooperative driver swap notifications and seat/ownership execution.
    if (drain.swapIncoming && notify) {
        notify(ui("Partner wants to swap the driver seat (F4 → Swap driver seat)", "Partner möchte den Fahrersitz tauschen (F4 → Fahrersitz tauschen)"), true, 0);
    }
    if (drain.swapExecute) {
        freeWheel();
        swapExecVeh_ = drain.swapExecVehicle;
        swapExecBecomeDriver_ = drain.swapBecomeDriver;
        swapExecTargetSeat_ = drain.swapTargetSeat;
        swapExecAt_ = now;
        swapSeatApplied_ = false;
    }

    if (sync_.swapPhase() == SwapPhase::Executing && swapExecVeh_ != 0 && !swapSeatApplied_ && validMe) {
        const Entity car = shared.entityOf(swapExecVeh_);
        if (exists(car) && PED::IS_PED_IN_ANY_VEHICLE(me, FALSE, FALSE, FALSE) &&
            PED::GET_VEHICLE_PED_IS_USING(me, FALSE) == car) {
            const bool engineWasOn = VEHICLE::GET_IS_VEHICLE_ENGINE_RUNNING(car) != FALSE;
            if (!swapExecBecomeDriver_) {
                // Ex-driver moves immediately to the agreed passenger seat and opens ownership for the new driver.
                PED::SET_PED_INTO_VEHICLE(me, car, swapExecTargetSeat_);
                if (engineWasOn) VEHICLE::SET_VEHICLE_ENGINE_ON(car, TRUE, TRUE, TRUE);
                swapSeatApplied_ = true;
            } else {
                // New driver waits briefly until driver seat is free (or 250 ms fallback if puppet hasn't moved yet).
                const Entity drv = VEHICLE::GET_PED_IN_VEHICLE_SEAT(car, kSeatDriver);
                const bool freeOrReady = !drv.valid() || drv == me ||
                                         (drv == puppet && timeDiff(now, swapExecAt_) >= 250);
                if (freeOrReady) {
                    if (drv.valid() && drv == puppet && swapExecTargetSeat_ == kSeatDriver) {
                        // Move puppet aside temporarily if remote frame hasn't arrived yet so SET_PED_INTO_VEHICLE succeeds.
                        const int8_t tempSeat = localSeat >= 0 ? localSeat : 0;
                        PED::SET_PED_INTO_VEHICLE(puppet, car, tempSeat);
                    }
                    PED::SET_PED_INTO_VEHICLE(me, car, kSeatDriver);
                    if (engineWasOn) VEHICLE::SET_VEHICLE_ENGINE_ON(car, TRUE, TRUE, TRUE);
                    shared.requestVehicleOwnership(link, swapExecVeh_, now);
                    swapSeatApplied_ = true;
                }
            }
        }
    } else if (sync_.swapPhase() != SwapPhase::Executing) {
        swapExecVeh_ = 0;
        swapSeatApplied_ = false;
    }

    if (drain.swapCompleted && notify) notify(ui("Driver seat swapped", "Fahrersitz getauscht"), true, 1);
    if (drain.swapFailed && notify) {
        const char* msg = drain.swapFailReason == SeatDenyReason::SwapTimeout
                              ? ui("Driver seat swap timed out", "Fahrersitz-Tausch abgelaufen")
                              : ui("Driver seat swap declined", "Fahrersitz-Tausch abgelehnt");
        notify(msg, true, 2);
    }

    // 8. Refresh diagnostic/UI snapshot.
    info_.config = cfg_;
    info_.stats = sync_.stats();
    info_.stats.radioSent = radioSent_;
    info_.stats.radioReceived = radioReceived_;
    info_.stats.radioApplied = radioApplied_;
    info_.inSharedCar = (localVehId != 0 && localMeta.known);
    info_.sharedVehId = info_.inSharedCar ? localVehId : 0;
    info_.localSeat = info_.inSharedCar ? localSeat : kSeatNone;
    info_.peerSeat = info_.inSharedCar ? peerSeat : kSeatNone;
    info_.sameVehicle = info_.inSharedCar && info_.localSeat >= kSeatDriver && info_.peerSeat >= kSeatDriver;
    info_.swapPhase = sync_.swapPhase();
    info_.swapBecomingDriver = sync_.swapBecomingDriver();
    info_.canSwapDriver =
        info_.swapPhase == SwapPhase::IncomingAsk ||
        (info_.sameVehicle && sync_.canRequestDriverSwap(localVehId, localSeat, peerSeat, localMeta.pinned));
}

}  // namespace luzlink::game
