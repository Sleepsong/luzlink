#include "vehdetail.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

#include "luzlink/pacer.h"
#include "safe_ecs.h"

namespace luzlink::game {
namespace {

// Verified GTA VI 1.0.2.1 native IDs (docs/research/fahrzeuge.md).
constexpr uint64_t kGetVehEngineHealth = 0xBC4DDF7E6F240053ull;
constexpr uint64_t kSetVehEngineHealth = 0x74B9AB107423A466ull;
constexpr uint64_t kGetVehBodyHealth = 0x81CC3E91BDEEC47Aull;
constexpr uint64_t kSetVehBodyHealth = 0x0D73985FAA33551Bull;
constexpr uint64_t kGetVehPetrolHealth = 0x92AF6741E1A564CAull;
constexpr uint64_t kSetVehPetrolHealth = 0x1C4136B3954D6E71ull;
constexpr uint64_t kIsVehTyreBurst = 0x0522993D57192214ull;
constexpr uint64_t kSetVehTyreBurst = 0x7EBEF0D1E7E88C8Dull;
constexpr uint64_t kSetVehTyreFixed = 0xE96DF8FD94B93678ull;
constexpr uint64_t kSetVehTyresCanBurst = 0xCAEF901A142F5B16ull;
constexpr uint64_t kIsVehWindowIntact = 0xC1FA4ED3F186EF59ull;
constexpr uint64_t kSmashVehWindow = 0x6E20D1C36CF323AEull;
constexpr uint64_t kIsVehDoorBroken = 0xFD52CBFD168644A9ull;
constexpr uint64_t kGetVehDoorAngle = 0x098A5D55219FEBD4ull;
constexpr uint64_t kSetVehDoorOpen = 0x5B98DBEDAAF31C6Dull;
constexpr uint64_t kSetVehDoorShut = 0xE02F15F695C3DB46ull;
constexpr uint64_t kSetVehDoorBroken = 0x5E39287F699930DFull;
constexpr uint64_t kSetVehExplodesHighDmg = 0x989E1E5C5BFD6C63ull;
constexpr uint64_t kExplodeVehicle = 0x13A896288A231261ull;

constexpr uint64_t kGetLightsState = 0x67AB7A0838693A63ull;
constexpr uint64_t kSetVehLights = 0x6AD351829D60F5F1ull;
constexpr uint64_t kSetVehFullbeam = 0x9408EC238C9C66B2ull;
constexpr uint64_t kSetVehIndicatorLights = 0x1561A233A564614Aull;
constexpr uint64_t kIsPedPressingHorn = 0x379EC409C764E2E7ull;
constexpr uint64_t kPlayVehHornForDuration = 0x73018455AC002583ull;
constexpr uint64_t kStopVehHorn = 0xF11E7CCD193A47CCull;

// Binary-verified 32-bit RAGE VI light channel hashes (game_scarlett_master.exe 0x6BEE0 Swiss table).
constexpr int kLightHashHeadlights = static_cast<int>(0xC6A2C4F2u);  // [0x06700B88]
constexpr int kLightHashFullbeam = static_cast<int>(0xE3A0BAC9u);    // [0x06700B8C]
constexpr int kLightHashIndLeft = static_cast<int>(0xE91D4563u);     // [0x06700B84] (turnSignal = TRUE)
constexpr int kLightHashIndRight = static_cast<int>(0xF9C8D7FCu);    // [0x066CEA30] (turnSignal = FALSE)

// Verified 64-bit model classifiers (take uint64_t in arg0, NOT 32-bit Hash!).
constexpr uint64_t kIsModelBike = 0xDEDA33888CCE42E0ull;
constexpr uint64_t kIsModelBicycle = 0xD7CA5AE9D45F5198ull;
constexpr uint64_t kIsModelQuad = 0xEAFCEB0E8164EABFull;
constexpr uint64_t kIsModelBoat = 0xA48BC4EA86630383ull;
constexpr uint64_t kIsModelJetski = 0xB9874E62FB539C94ull;
constexpr uint64_t kIsModelHeli = 0x6241EB3F464A92E9ull;
constexpr uint64_t kIsModelPlane = 0x535078529427C5E3ull;

constexpr uint64_t kSetVehDoorControl = 0x457EB1302A80EF14ull;
constexpr uint64_t kSetHeliBladesSpeed = 0xA8495F4E84092CC4ull;
constexpr uint64_t kGetLandingGearState = 0xE0A329F24C24000Full;
constexpr uint64_t kControlLandingGear = 0xEA900015AEBAFFA7ull;
constexpr uint64_t kIsBoatAnchored = 0x9189233313C710ACull;
constexpr uint64_t kSetBoatAnchor = 0xFA46D9A65154FBB0ull;

bool exists(Entity e) { return e.valid() && ENTITY::DOES_ENTITY_EXIST(e) != FALSE; }

bool readIniBool(const std::wstring& ini, const wchar_t* key, bool def) {
    return GetPrivateProfileIntW(L"vehicles", key, def ? 1 : 0, ini.c_str()) != 0;
}

void writeIniBool(const std::wstring& ini, const wchar_t* key, bool val) {
    WritePrivateProfileStringW(L"vehicles", key, val ? L"1" : L"0", ini.c_str());
}

int16_t toHp16(float v, int16_t lo, int16_t hi) {
    if (!std::isfinite(v)) return hi;
    return static_cast<int16_t>(std::clamp<int>(static_cast<int>(std::lround(v)), lo, hi));
}

}  // namespace

VehicleKind VehicleDetailController::classifyModel(uint64_t model) {
    if (model == 0) return VehicleKind::Car;
    static std::unordered_map<uint64_t, VehicleKind> cache;
    const auto it = cache.find(model);
    if (it != cache.end()) return it->second;

    VehicleKind k = VehicleKind::Car;
    if (model != 0) {
        if (nativeExists(kIsModelPlane) && lh::invoke<BOOL>(kIsModelPlane, model) != FALSE) k = VehicleKind::Plane;
        else if (nativeExists(kIsModelHeli) && lh::invoke<BOOL>(kIsModelHeli, model) != FALSE) k = VehicleKind::Heli;
        else if (nativeExists(kIsModelJetski) && lh::invoke<BOOL>(kIsModelJetski, model) != FALSE)
            k = VehicleKind::Jetski;
        else if (nativeExists(kIsModelBoat) && lh::invoke<BOOL>(kIsModelBoat, model) != FALSE) k = VehicleKind::Boat;
        else if (nativeExists(kIsModelBicycle) && lh::invoke<BOOL>(kIsModelBicycle, model) != FALSE)
            k = VehicleKind::Bicycle;
        else if (nativeExists(kIsModelBike) && lh::invoke<BOOL>(kIsModelBike, model) != FALSE) k = VehicleKind::Bike;
        else if (nativeExists(kIsModelQuad) && lh::invoke<BOOL>(kIsModelQuad, model) != FALSE) k = VehicleKind::Quad;
    }

    if (cache.size() < 1024) cache.emplace(model, k);
    return k;
}

void VehicleDetailController::load(const std::wstring& iniPath) {
    cfg_ = VehicleDetailConfig{};
    cfg_.damage = readIniBool(iniPath, L"damage", true);
    cfg_.remoteDamage = readIniBool(iniPath, L"remote_damage", true);
    cfg_.lightsAndHorn = readIniBool(iniPath, L"lights_horn", true);
    cfg_.typeProfiles = readIniBool(iniPath, L"type_profiles", true);
    cfg_.liveAppearance = readIniBool(iniPath, L"live_appearance", true);
    cfg_.probe = readIniBool(iniPath, L"detail_probe", false);
    sync_.configure(cfg_);
}

void VehicleDetailController::reset() {
    sync_.reset();
    nextPollAt_ = 0;
    nextPruneAt_ = 0;
    rrCursor_ = 0;
    attackUntil_ = 0;
    attacking_ = false;
    seenRefs_.clear();
    closeIds_.clear();
}

void VehicleDetailController::setDamage(bool on, const std::wstring& iniPath) {
    cfg_.damage = on;
    sync_.configure(cfg_);
    writeIniBool(iniPath, L"damage", on);
}

void VehicleDetailController::setRemoteDamage(bool on, const std::wstring& iniPath) {
    cfg_.remoteDamage = on;
    sync_.configure(cfg_);
    writeIniBool(iniPath, L"remote_damage", on);
}

void VehicleDetailController::setLightsAndHorn(bool on, const std::wstring& iniPath) {
    cfg_.lightsAndHorn = on;
    sync_.configure(cfg_);
    writeIniBool(iniPath, L"lights_horn", on);
}

void VehicleDetailController::setTypeProfiles(bool on, const std::wstring& iniPath) {
    cfg_.typeProfiles = on;
    sync_.configure(cfg_);
    writeIniBool(iniPath, L"type_profiles", on);
}

void VehicleDetailController::setLiveAppearance(bool on, const std::wstring& iniPath) {
    cfg_.liveAppearance = on;
    sync_.configure(cfg_);
    writeIniBool(iniPath, L"live_appearance", on);
}

VehicleDetailState VehicleDetailController::readSample(Entity veh, NetId netId, VehicleKind kind, uint32_t now) const {
    VehicleDetailState s;
    s.timeMs = now;
    s.netId = netId;
    s.kind = kind;
    const VehicleProfile prof = vehicleProfile(kind);

    if (cfg_.damage) {
        if (nativeExists(kGetVehEngineHealth))
            s.engineHp = toHp16(VEHICLE::GET_VEHICLE_ENGINE_HEALTH(veh), kMinEngineHp, kMaxEngineHp);
        if (nativeExists(kGetVehBodyHealth))
            s.bodyHp = toHp16(VEHICLE::GET_VEHICLE_BODY_HEALTH(veh), kMinBodyHp, kMaxBodyHp);
        if (nativeExists(kGetVehPetrolHealth))
            s.petrolHp = toHp16(VEHICLE::GET_VEHICLE_PETROL_TANK_HEALTH(veh), kMinPetrolHp, kMaxPetrolHp);

        if (prof.hasTyres && nativeExists(kIsVehTyreBurst)) {
            for (uint8_t i = 0; i < prof.maxWheels; ++i) {
                if (VEHICLE::IS_VEHICLE_TYRE_BURST(veh, i, FALSE) != FALSE) {
                    s.tyreBurstMask |= static_cast<uint8_t>(1u << i);
                    if (VEHICLE::IS_VEHICLE_TYRE_BURST(veh, i, TRUE) != FALSE)
                        s.tyreRimMask |= static_cast<uint8_t>(1u << i);
                }
            }
        }
        if (prof.hasWindows && nativeExists(kIsVehWindowIntact) && ecs::canQueryVehicleWindow(veh)) {
            for (uint8_t i = 0; i < prof.maxWindows; ++i) {
                if (VEHICLE::IS_VEHICLE_WINDOW_INTACT(veh, i) == FALSE)
                    s.windowBrokenMask |= static_cast<uint8_t>(1u << i);
            }
        }
        if (prof.hasDoors) {
            for (uint8_t i = 0; i < prof.maxDoors; ++i) {
                if (nativeExists(kIsVehDoorBroken) && VEHICLE::_IS_VEHICLE_DOOR_BROKEN(veh, i) != FALSE) {
                    s.doorBrokenMask |= static_cast<uint8_t>(1u << i);
                } else if (nativeExists(kGetVehDoorAngle) && VEHICLE::GET_VEHICLE_DOOR_ANGLE_RATIO(veh, i) > 0.25f) {
                    s.doorOpenMask |= static_cast<uint8_t>(1u << i);
                }
            }
        }
        if (ENTITY::IS_ENTITY_DEAD(veh) != FALSE || s.engineHp <= -999)
            s.detailFlags |= kVehDetailExploded;
    }

    if (cfg_.lightsAndHorn) {
        if (nativeExists(kGetLightsState)) {
            if (VEHICLE::_GET_LIGHTS_STATE(veh, kLightHashHeadlights) != FALSE) s.detailFlags |= kVehDetailLightsOn;
            if (VEHICLE::_GET_LIGHTS_STATE(veh, kLightHashFullbeam) != FALSE) s.detailFlags |= kVehDetailHighBeam;
            if (VEHICLE::_GET_LIGHTS_STATE(veh, kLightHashIndLeft) != FALSE) s.detailFlags |= kVehDetailLeftInd;
            if (VEHICLE::_GET_LIGHTS_STATE(veh, kLightHashIndRight) != FALSE) s.detailFlags |= kVehDetailRightInd;
        }
        if (nativeExists(kIsPedPressingHorn)) {
            const Entity drv = VEHICLE::GET_PED_IN_VEHICLE_SEAT(veh, -1);
            if (exists(drv) && PED::_IS_PED_PRESSING_HORN(drv) != FALSE) s.detailFlags |= kVehDetailHorn;
        }
    }

    if (cfg_.typeProfiles) {
        if ((kind == VehicleKind::Boat || kind == VehicleKind::Jetski) && nativeExists(kIsBoatAnchored)) {
            if (VEHICLE::IS_BOAT_ANCHORED(veh) != FALSE) s.detailFlags |= kVehDetailAnchor;
        }
        if (kind == VehicleKind::Plane && nativeExists(kGetLandingGearState)) {
            const int g = std::clamp(VEHICLE::GET_LANDING_GEAR_STATE(veh), 0, 4);
            s.detailFlags = withLandingGear(s.detailFlags, static_cast<uint8_t>(g));
        }
        if (kind == VehicleKind::Heli) {
            const bool eng = VEHICLE::GET_IS_VEHICLE_ENGINE_RUNNING(veh) != FALSE;
            const float spd = ENTITY::GET_ENTITY_SPEED(veh);
            s.rotorSpeed = eng ? (spd > 1.5f ? 255 : 210) : 0;
        }
    }

    return s;
}

void VehicleDetailController::configureCopyVulnerability(Entity veh, VehicleKind kind,
                                                         bool attacking) const {
    if (!exists(veh)) return;
    if (cfg_.damage && cfg_.remoteDamage && attacking) {
        // Bidirectional S4.5: the player's own gunfire registers on the partner's cars and is reported to the owner.
        // Crashes are not: this game's traffic is never quite where the owner's is, so a copy hits cars that are not
        // on the owner's road, and those reports wore the owner's car down until it exploded.
        ENTITY::SET_ENTITY_INVINCIBLE(veh, FALSE);
        if (vehicleProfile(kind).hasTyres && nativeExists(kSetVehTyresCanBurst) && ecs::canSetTyresCanBurst(veh))
            VEHICLE::SET_VEHICLE_TYRES_CAN_BURST(veh, TRUE);
        if (nativeExists(kSetVehExplodesHighDmg)) VEHICLE::SET_VEHICLE_EXPLODES_ON_HIGH_EXPLOSION_DAMAGE(veh, TRUE);
    } else {
        ENTITY::SET_ENTITY_INVINCIBLE(veh, TRUE);
        if (nativeExists(kSetVehExplodesHighDmg)) VEHICLE::SET_VEHICLE_EXPLODES_ON_HIGH_EXPLOSION_DAMAGE(veh, FALSE);
    }
}

void VehicleDetailController::applyCommand(Entity veh, VehicleKind kind, const VehicleApplyCommand& cmd) const {
    if (!cmd.valid || !exists(veh)) return;
    const VehicleProfile prof = vehicleProfile(kind);

    if (cmd.applyHealth && !cmd.triggerExplode) {
        if (nativeExists(kSetVehEngineHealth)) VEHICLE::SET_VEHICLE_ENGINE_HEALTH(veh, static_cast<float>(cmd.engineHp));
        if (nativeExists(kSetVehBodyHealth)) VEHICLE::SET_VEHICLE_BODY_HEALTH(veh, static_cast<float>(cmd.bodyHp));
        if (nativeExists(kSetVehPetrolHealth))
            VEHICLE::SET_VEHICLE_PETROL_TANK_HEALTH(veh, static_cast<float>(cmd.petrolHp));
    }

    if (prof.hasTyres) {
        if (cmd.burstTyreMask && nativeExists(kSetVehTyreBurst)) {
            if (nativeExists(kSetVehTyresCanBurst) && ecs::canSetTyresCanBurst(veh))
                VEHICLE::SET_VEHICLE_TYRES_CAN_BURST(veh, TRUE);
            for (uint8_t i = 0; i < prof.maxWheels; ++i) {
                const uint8_t bit = static_cast<uint8_t>(1u << i);
                if (cmd.burstTyreMask & bit)
                    VEHICLE::SET_VEHICLE_TYRE_BURST(veh, i, (cmd.burstRimMask & bit) ? TRUE : FALSE, 1000.f);
            }
        }
        if (cmd.fixTyreMask && nativeExists(kSetVehTyreFixed)) {
            for (uint8_t i = 0; i < prof.maxWheels; ++i)
                if (cmd.fixTyreMask & (1u << i)) VEHICLE::SET_VEHICLE_TYRE_FIXED(veh, i);
        }
    }

    if (prof.hasWindows && cmd.smashWindowMask && nativeExists(kSmashVehWindow)) {
        for (uint8_t i = 0; i < prof.maxWindows; ++i)
            if (cmd.smashWindowMask & (1u << i)) VEHICLE::SMASH_VEHICLE_WINDOW(veh, i);
    }

    if (prof.hasDoors) {
        if (cmd.breakDoorMask && nativeExists(kSetVehDoorBroken)) {
            for (uint8_t i = 0; i < prof.maxDoors; ++i)
                if (cmd.breakDoorMask & (1u << i)) VEHICLE::SET_VEHICLE_DOOR_BROKEN(veh, i, TRUE);
        }
        if (cmd.openDoorMask && nativeExists(kSetVehDoorOpen)) {
            for (uint8_t i = 0; i < prof.maxDoors; ++i)
                if (cmd.openDoorMask & (1u << i)) VEHICLE::SET_VEHICLE_DOOR_OPEN(veh, i, FALSE, FALSE);
        }
        if (cmd.shutDoorMask && nativeExists(kSetVehDoorShut)) {
            for (uint8_t i = 0; i < prof.maxDoors; ++i)
                if (cmd.shutDoorMask & (1u << i)) VEHICLE::SET_VEHICLE_DOOR_SHUT(veh, i, FALSE);
        }
    }

    if (cmd.applyLights) {
        if (nativeExists(kSetVehLights)) VEHICLE::SET_VEHICLE_LIGHTS(veh, cmd.lightsOn ? 2 : 1);
        if (nativeExists(kSetVehFullbeam)) VEHICLE::SET_VEHICLE_FULLBEAM(veh, cmd.highBeam ? TRUE : FALSE);
        if (nativeExists(kSetVehIndicatorLights)) {
            VEHICLE::SET_VEHICLE_INDICATOR_LIGHTS(veh, TRUE, cmd.leftInd ? TRUE : FALSE);
            VEHICLE::SET_VEHICLE_INDICATOR_LIGHTS(veh, FALSE, cmd.rightInd ? TRUE : FALSE);
        }
    }

    if (cmd.applyHorn) {
        if (cmd.hornOn && nativeExists(kPlayVehHornForDuration)) {
            VEHICLE::_PLAY_VEHICLE_HORN_FOR_DURATION(veh, cmd.hornDurationMs ? cmd.hornDurationMs : 450);
        } else if (!cmd.hornOn && nativeExists(kStopVehHorn)) {
            VEHICLE::_STOP_VEHICLE_HORN(veh);
        }
    }

    if (cmd.applyAnchor && nativeExists(kSetBoatAnchor))
        VEHICLE::SET_BOAT_ANCHOR(veh, cmd.anchorDown ? TRUE : FALSE);

    if (cmd.applyLandingGear && nativeExists(kControlLandingGear))
        VEHICLE::CONTROL_LANDING_GEAR(veh, cmd.landingGear);

    if (cmd.applyRotor && nativeExists(kSetHeliBladesSpeed))
        VEHICLE::SET_HELI_BLADES_SPEED(veh, std::clamp(cmd.rotorSpeed / 255.f, 0.f, 1.f));

    if (cmd.triggerExplode && nativeExists(kExplodeVehicle)) {
        ENTITY::SET_ENTITY_INVINCIBLE(veh, FALSE);
        VEHICLE::EXPLODE_VEHICLE(veh, TRUE, FALSE, Entity{});
    }
}

void VehicleDetailController::onDetail(const VehicleDetailState& st, const SharedWorld& shared, uint32_t now) {
    const auto meta = shared.vehicleMeta(st.netId);
    if (!meta.known) return;
    VehicleApplyCommand cmd;
    if (!sync_.onRemoteDetail(st, meta.mine, now, cmd)) return;
    if (!meta.mine && exists(meta.ref)) {
        configureCopyVulnerability(meta.ref, st.kind, attacking_);
        applyCommand(meta.ref, st.kind, cmd);
    }
}

void VehicleDetailController::onAction(const VehicleDetailAction& ev, Link& link, const SharedWorld& shared,
                                       uint32_t now) {
    const auto meta = shared.vehicleMeta(ev.netId);
    if (!meta.known) return;
    VehicleApplyCommand cmd;
    std::vector<VehicleDetailAction> confirms;
    if (!sync_.onRemoteAction(ev, meta.mine, now, cmd, confirms)) return;
    if (exists(meta.ref)) {
        const VehicleKind k = classifyModel(ENTITY::GET_ENTITY_MODEL(meta.ref));
        applyCommand(meta.ref, k, cmd);
        if (cfg_.probe) {
            char line[160];
            std::snprintf(line, sizeof(line),
                          "LuzLink: vehdetail (S4.5/S4.6): applied %s net=%u owner=%d report=%d idx=%u expl=%d",
                          vehicleDetailOpName(ev.op), unsigned(ev.netId), meta.mine ? 1 : 0,
                          cmd.fromNonOwnerReport ? 1 : 0, unsigned(ev.index), cmd.triggerExplode ? 1 : 0);
            logLine(line);
        }
    }
    for (const auto& c : confirms) link.post(encodeEvent(c));
}

void VehicleDetailController::tick(Link& link, SharedWorld& shared, uint32_t now, bool suspended) {
    if (suspended || link.state() != Link::State::Connected) return;
    if (nextPruneAt_ == 0 || timeDiff(now, nextPruneAt_) >= 5000) {
        nextPruneAt_ = now;
        sync_.pruneStale(now);
    }
    const Entity me = PLAYER::PLAYER_PED_ID();
    if (exists(me) && (PLAYER::IS_PLAYER_FREE_AIMING(activeLocalPlayerId()) != FALSE || PED::IS_PED_SHOOTING(me) != FALSE))
        attackUntil_ = (now + 8000u) ? now + 8000u : 1u;  // long enough for a thrown bomb
    const bool attacking = attackUntil_ != 0 && timeDiff(attackUntil_, now) > 0;
    const bool attackChanged = attacking != attacking_;
    if (!attackChanged && nextPollAt_ != 0 && timeDiff(now, nextPollAt_) < 180) return;  // ~5 Hz max budget
    nextPollAt_ = now;

    const Entity myCar = playerCar();
    const NetId myCarId = myCar.valid() ? shared.idOf(myCar) : 0;
    if (myCar.valid()) sync_.setActiveKind(classifyModel(ENTITY::GET_ENTITY_MODEL(myCar)));

    struct Entry {
        NetId id;
        bool mine;
        Entity ref;
        uint64_t model;
    };
    std::vector<Entry> list;
    list.reserve(16);
    shared.forEachVehicle([&](NetId id, bool mine, Entity ref, uint64_t model) {
        if (exists(ref)) list.push_back({id, mine, ref, model});
    });
    if (list.empty()) return;

    if (attackChanged) {
        attacking_ = attacking;
        for (const auto& e : list)
            if (!e.mine) configureCopyVulnerability(e.ref, classifyModel(e.model), attacking);
    }

    // A copy that was made after the damage came in, or made again: put the damage on it.
    for (const auto& e : list) {
        if (e.mine) {
            seenRefs_.erase(e.id);
            continue;
        }
        auto [it, fresh] = seenRefs_.try_emplace(e.id, e.ref);
        if (!fresh && it->second == e.ref) continue;
        it->second = e.ref;
        VehicleApplyCommand cmd;
        if (sync_.reapply(e.id, now, cmd)) applyCommand(e.ref, classifyModel(e.model), cmd);
    }
    if (seenRefs_.size() > 2048) seenRefs_.clear();

    // Doors, bonnet and boot of the cars this player stands at.
    if (cfg_.lightsAndHorn && exists(me) && nativeExists(kGetVehDoorAngle)) {
        const Vec3 at = fromGame(ENTITY::GET_ENTITY_COORDS(me, FALSE));
        for (const auto& e : list) {
            if (length(fromGame(ENTITY::GET_ENTITY_COORDS(e.ref, FALSE)) - at) > 7.f) continue;
            const VehicleProfile prof = vehicleProfile(classifyModel(e.model));
            if (!prof.hasDoors) continue;
            uint8_t open = 0;
            float ratio[8]{};
            for (uint8_t i = 0; i < prof.maxDoors; ++i) {
                ratio[i] = VEHICLE::GET_VEHICLE_DOOR_ANGLE_RATIO(e.ref, i);
                if (ratio[i] > 0.25f) open |= static_cast<uint8_t>(1u << i);
            }
            auto [seen, fresh] = doorLog_.try_emplace(e.id, open);
            if ((fresh ? open != 0 : seen->second != open) && doorLogs_ < 40) {
                ++doorLogs_;
                char line[192];
                std::snprintf(line, sizeof(line), "LuzLink: doors of car %u (%s): %02X, was %02X; bonnet %.2f, boot %.2f",
                              unsigned(e.id), e.mine ? "yours" : "the partner's", open, fresh ? 0 : seen->second, ratio[4],
                              ratio[5]);
                shareLog(line);
            }
            seen->second = open;
            if (e.mine) continue;
            std::vector<VehicleDetailAction> reports;
            // Bonnet and boot, and the door beside this player's own seat. The others open by themselves when somebody gets
            // in, on both sides.
            uint8_t mine = 0x30;
            if (e.ref == myCar) {
                const int seat = seatOf(me, myCar);
                // Seats count front left, front right, rear left, rear right; doors front left, rear left, front right, rear
                // right. The log showed the front passenger's door as 2.
                constexpr uint8_t kDoorOfSeat[4] = {0, 2, 1, 3};
                if (seat >= -1 && seat < 3) mine |= static_cast<uint8_t>(1u << kDoorOfSeat[seat + 1]);
            }
            sync_.observeRemoteDoors(e.id, open & mine, now, reports);
            for (const auto& r : reports) link.post(encodeEvent(r));
            // Open on the partner's car, still shut here: push it open.
            const uint8_t want = static_cast<uint8_t>(sync_.ownerDoors(e.id) & ~open & 0x30);
            if (want && reports.empty() && nativeExists(kSetVehDoorControl) &&
                (!nextDoorPush_ || timeDiff(now, nextDoorPush_) >= 0)) {
                nextDoorPush_ = now + 1000u;
                for (uint8_t i = 0; i < prof.maxDoors; ++i)
                    if (want & (1u << i)) VEHICLE::SET_VEHICLE_DOOR_CONTROL(e.ref, i, 1, 1.f);
            }
        }
        if (doorLog_.size() > 512) doorLog_.clear();
    }

    // The cars around this player first: there the damage is seen, and with a hundred cars the round takes seconds.
    if (exists(me)) {
        const Vec3 here = fromGame(ENTITY::GET_ENTITY_COORDS(me, FALSE));
        std::vector<std::pair<float, const Entry*>> close;
        for (const auto& e : list) {
            if (!e.mine || e.id == myCarId) continue;
            const float d = length(fromGame(ENTITY::GET_ENTITY_COORDS(e.ref, FALSE)) - here);
            if (d <= 40.f) close.push_back({d, &e});
        }
        std::sort(close.begin(), close.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        closeIds_.clear();
        for (size_t i = 0; i < close.size() && i < 5; ++i) closeIds_.push_back(close[i].second->id);
    }

    // Always inspect the player's own car + up to 4 other vehicles round-robin to stay well under 0.2 ms/tick.
    auto processOne = [&](const Entry& e, bool priority) {
        const VehicleKind kind = classifyModel(e.model);
        if (e.mine) {
            const VehicleDetailState sample = readSample(e.ref, e.id, kind, now);
            std::vector<VehicleDetailAction> acts;
            VehicleDetailState outDet;
            if (sync_.observeOwned(sample, now, priority, acts, &outDet)) {
                Writer w;
                encode(outDet, w);
                link.send(w.bytes(), priorityOf(Channel::Vehicle), vehicleDetailKey(e.id));
            }
            for (const auto& a : acts) link.post(encodeEvent(a));
        } else {
            configureCopyVulnerability(e.ref, kind, attacking);
            if (!attacking || !exists(me) || !ENTITY::HAS_ENTITY_BEEN_DAMAGED_BY_ENTITY(e.ref, me, TRUE, TRUE)) return;
            const VehicleDetailState sample = readSample(e.ref, e.id, kind, now);
            std::vector<VehicleDetailAction> reports;
            sync_.observeRemote(sample, now, reports);
            for (const auto& r : reports) link.post(encodeEvent(r));
        }
    };

    for (const auto& e : list) {
        if (e.id == myCarId) processOne(e, true);
        else if (std::find(closeIds_.begin(), closeIds_.end(), e.id) != closeIds_.end()) processOne(e, false);
    }
    const size_t budget = std::min<size_t>(list.size(), 4);
    for (size_t k = 0; k < budget; ++k) {
        const size_t idx = (rrCursor_ + k) % list.size();
        if (list[idx].id == myCarId ||
            std::find(closeIds_.begin(), closeIds_.end(), list[idx].id) != closeIds_.end()) continue;
        processOne(list[idx], false);
    }
    rrCursor_ = (rrCursor_ + budget) % list.size();
}

}  // namespace luzlink::game
