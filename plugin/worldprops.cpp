#include "worldprops.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "safe_ecs.h"
#include "shared.h"

namespace luzlink::game {
namespace {

// Verified GTA VI 1.0.2.1 64-bit door native IDs (docs/research/welt-props.md).
// Invoked directly with uint64_t doorId64 so 32-bit Hash typedefs in natives.h never truncate upper bits.
// Note: _GET_DOOR_FROM_ENTITY (0x00D31BCE46639701) faults after call 0x135EE10 on non-doors -> use ecs::getDoorFromEntitySafe.
constexpr uint64_t kHasDoorBeenRegistered = 0xFE4F0AC3A113154Bull;
constexpr uint64_t kDoorGetIsPhysicsLoaded = 0x03F702CB2068322Bull;
constexpr uint64_t kGetDoorTargetOpenRatio = 0xA35FFAE3A19190C1ull;
constexpr uint64_t kIsDoorClosed = 0xEEBA5EB63ACE1175ull;
constexpr uint64_t kIsDoorBroken = 0xDD4AA653EA2F8271ull;
constexpr uint64_t kGetDoorIsFlagSet = 0x582304C39FD40485ull;
constexpr uint64_t kRequestDoorFlags = 0x395269F19E3F424Eull;
constexpr uint64_t kSetDoorLockState = 0x1DE879FD25AF2169ull;
constexpr uint64_t kSetDoorOpenRatio = 0xD86113579EC79365ull;
constexpr uint64_t kCloseDoor = 0xA1F27C0D57E673AAull;
constexpr uint64_t kIsDoorOpen = 0x53E6C6D4AD58F0D5ull;  // (doorId, how far): where it is, not where it was told to go
constexpr uint64_t kIsDoorBarred = 0x6412EED4713A26E5ull, kIsDoorBreachable = 0xFB6559CAAF4BB56Bull;
constexpr float kOpenEnough = 0.25f;

bool standsOpen(uint64_t doorId) {
    return nativeExists(kIsDoorOpen) && lh::invoke<BOOL>(kIsDoorOpen, doorId, kOpenEnough) != FALSE;
}

// For the log: open, closed, broken, unlocked, barred, breachable.
std::string doorFacts(uint64_t id) {
    auto is = [&](uint64_t native) { return nativeExists(native) && lh::invoke<BOOL>(native, id) != FALSE ? 1 : 0; };
    char b[112];
    std::snprintf(b, sizeof(b), "stands open %d, closed %d, broken %d, unlocked %d, barred %d, breachable %d", standsOpen(id) ? 1 : 0,
                  is(kIsDoorClosed), is(kIsDoorBroken),
                  nativeExists(kGetDoorIsFlagSet) && lh::invoke<BOOL>(kGetDoorIsFlagSet, id, uint64_t{1}) != FALSE ? 1 : 0,
                  is(kIsDoorBarred), is(kIsDoorBreachable));
    return b;
}

// Verified GTA VI 1.0.2.1 object/pickup/weapon native IDs (docs/research/welt-props.md).
constexpr uint64_t kHasObjectBeenBroken = 0xB633BC1D754048F3ull;
constexpr uint64_t kDamageObjectFragmentByIndex = 0x406466F555530CC3ull;
constexpr uint64_t kDoesPickupExist = 0x52BF8B2E503E358Aull;
constexpr uint64_t kSetPedAmmoByType = 0xEE189281A02E1E0Full;
constexpr uint64_t kGetDefaultAmmoTypeForWeapon = 0x70CEED7D1368EFE5ull;
constexpr uint32_t kAddReasonDefault = 0xE4DF46D5u;  // joaat("Default"), verified in LuzHook spawn.cpp

bool germanUi() {
    static const bool de = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_GERMAN;
    return de;
}

int iniInt(const std::wstring& ini, const wchar_t* key, int def) {
    if (ini.empty()) return def;
    return static_cast<int>(GetPrivateProfileIntW(L"world", key, def, ini.c_str()));
}

void writeIniBool(const std::wstring& ini, const wchar_t* key, bool on) {
    if (!ini.empty()) WritePrivateProfileStringW(L"world", key, on ? L"1" : L"0", ini.c_str());
}

bool exists(Entity e) { return e.valid() && ENTITY::DOES_ENTITY_EXIST(e) != FALSE; }
Vec3 posOf(Entity e) { return fromGame(ENTITY::GET_ENTITY_COORDS(e, FALSE)); }

}  // namespace

void WorldPropController::load(const std::wstring& iniPath) {
    cfg_.doorsEnabled = iniInt(iniPath, L"doors", 1) != 0;
    cfg_.pickupsEnabled = iniInt(iniPath, L"pickups", 1) != 0;
    cfg_.objectsEnabled = iniInt(iniPath, L"objects", 1) != 0;
    cfg_.probe = iniInt(iniPath, L"worldprops_probe", 0) != 0;

    char line[192];
    std::snprintf(line, sizeof(line), "LuzLink: worldprops (S3.5/S3.6): doors=%d pickups=%d objects=%d probe=%d",
                  cfg_.doorsEnabled ? 1 : 0, cfg_.pickupsEnabled ? 1 : 0, cfg_.objectsEnabled ? 1 : 0,
                  cfg_.probe ? 1 : 0);
    logLine(line);
}

void WorldPropController::setDoorsEnabled(bool on, const std::wstring& iniPath) {
    cfg_.doorsEnabled = on;
    writeIniBool(iniPath, L"doors", on);
}

void WorldPropController::setPickupsEnabled(bool on, const std::wstring& iniPath) {
    cfg_.pickupsEnabled = on;
    writeIniBool(iniPath, L"pickups", on);
}

void WorldPropController::setObjectsEnabled(bool on, const std::wstring& iniPath) {
    cfg_.objectsEnabled = on;
    writeIniBool(iniPath, L"objects", on);
}

void WorldPropController::reset(bool host, bool keepDoors) {
    host_ = host;
    sync_.reset(host, keepDoors);
    if (!keepDoors) {
        watchedDoors_.clear();
        deferredDoorApplies_.clear();
    }
    trackedOwnedPickups_.clear();
    give_.cancel();  // the game still hands it over
    gives_.clear();
    nextScanMs_ = 0;
    nextDeferredApplyMs_ = 0;
}

void WorldPropController::onConnected(bool host, uint32_t now) {
    host_ = host;
    if (host_ && cfg_.doorsEnabled) {
        if (sync_.queueDoorSnapshot(now, cfg_) && cfg_.probe) {
            char line[128];
            std::snprintf(line, sizeof(line), "LuzLink: doors (S3.5): queued join snapshot (%u doors)",
                          unsigned(sync_.stats().activeDoors));
            logLine(line);
        }
    }
}

bool WorldPropController::onEvent(const WorldPropEvent& ev, uint32_t now, SharedWorld& shared) {
    PickupMeta meta;
    const PickupMeta* metaPtr = nullptr;
    if (ev.op == WorldPropOp::PickupClaim) {
        shared.lookupOwnedPickup(ev.claim.netId, meta);
        metaPtr = &meta;
    }
    return sync_.onEvent(ev, now, cfg_, metaPtr);
}

void WorldPropController::watchEntityIfDoor(Entity obj, uint32_t now) {
    if (!cfg_.doorsEnabled || !exists(obj) || !ENTITY::IS_ENTITY_AN_OBJECT(obj)) return;
    const uint64_t doorId = ecs::getDoorFromEntitySafe(obj);
    if (doorId == 0) return;

    const Vec3 anchor = posOf(obj);
    const bool isMission = host_ && (ENTITY::IS_ENTITY_A_MISSION_ENTITY(obj) != FALSE);

    auto it = watchedDoors_.find(doorId);
    if (it != watchedDoors_.end()) {
        it->second.anchor = anchor;
        it->second.lastSeenMs = now;
        if (isMission) it->second.mission = true;
        return;
    }

    if (watchedDoors_.size() >= kMaxWorldDoors) {
        auto victim = watchedDoors_.end();
        for (auto wi = watchedDoors_.begin(); wi != watchedDoors_.end(); ++wi) {
            if (wi->second.mission) continue;
            if (victim == watchedDoors_.end() || timeDiff(wi->second.lastSeenMs, victim->second.lastSeenMs) < 0)
                victim = wi;
        }
        if (victim == watchedDoors_.end()) victim = watchedDoors_.begin();
        if (victim != watchedDoors_.end()) watchedDoors_.erase(victim);
    }

    WatchedDoor wd;
    wd.doorId = doorId;
    wd.anchor = anchor;
    wd.mission = isMission;
    wd.lastSeenMs = now;
    watchedDoors_[doorId] = wd;

    if (cfg_.probe) {
        char line[160];
        std::snprintf(line, sizeof(line), "LuzLink: doors (S3.5): watching door %016llX at (%.1f, %.1f, %.1f) mis=%d",
                      static_cast<unsigned long long>(doorId), anchor.x, anchor.y, anchor.z, isMission ? 1 : 0);
        logLine(line);
    }
}

bool WorldPropController::readDoorState(uint64_t doorId, float& outRatio, uint8_t& outFlags) const {
    if (doorId == 0) return false;
    if (nativeExists(kHasDoorBeenRegistered) && lh::invoke<BOOL>(kHasDoorBeenRegistered, doorId) == FALSE) return false;

    float ratio = 0.f;
    if (nativeExists(kGetDoorTargetOpenRatio)) {
        ratio = lh::invoke<float>(kGetDoorTargetOpenRatio, doorId);
        if (!std::isfinite(ratio)) ratio = 0.f;
        ratio = std::clamp(ratio, -1.f, 1.f);
    }
    const bool closed = nativeExists(kIsDoorClosed) && lh::invoke<BOOL>(kIsDoorClosed, doorId) != FALSE;
    if (closed && std::fabs(ratio) < 0.05f) ratio = 0.f;

    uint8_t flags = 0;
    if (nativeExists(kIsDoorBroken) && lh::invoke<BOOL>(kIsDoorBroken, doorId) != FALSE) flags |= kDoorFlagBroken;
    if (nativeExists(kGetDoorIsFlagSet) && lh::invoke<BOOL>(kGetDoorIsFlagSet, doorId, uint64_t{1}) != FALSE)
        flags |= kDoorFlagUnlocked;

    // Kicked or pushed in it stands open, though nobody told it to.
    if (std::fabs(ratio) < kOpenEnough && !closed && standsOpen(doorId)) ratio = 0.9f;
    outRatio = ratio;
    outFlags = flags;
    return true;
}

bool WorldPropController::applyDoorState(const DoorState& state) const {
    if (state.doorId == 0) return false;
    if (nativeExists(kHasDoorBeenRegistered) && lh::invoke<BOOL>(kHasDoorBeenRegistered, state.doorId) == FALSE)
        return false;
    if (nativeExists(kDoorGetIsPhysicsLoaded) && lh::invoke<BOOL>(kDoorGetIsPhysicsLoaded, state.doorId) == FALSE)
        return false;

    if ((state.flags & kDoorFlagLocked) && nativeExists(kSetDoorLockState)) {
        lh::invoke<void>(kSetDoorLockState, state.doorId, 1);
    } else if (((state.flags & (kDoorFlagUnlocked | kDoorFlagBroken)) || std::fabs(state.openRatio) > 0.1f) &&
               nativeExists(kRequestDoorFlags)) {
        // Open there: then it is no longer locked here either.
        // Verified persistent unlock sequence (VISE world-doors-1.0.2.1.md / research/welt-props.md).
        lh::invoke<void>(kRequestDoorFlags, state.doorId, TRUE, 1, 0, 0);
    }

    float ratio = std::clamp(state.openRatio, -1.f, 1.f);
    // Never shut a door the partner has broken in: this lock would hold on.
    if ((state.flags & kDoorFlagBroken) && std::fabs(ratio) < 0.5f) ratio = 1.f;
    if ((state.flags & kDoorFlagForceClose) || std::fabs(ratio) < 0.02f) {
        if (nativeExists(kCloseDoor)) lh::invoke<void>(kCloseDoor, state.doorId, FALSE, 2);
        if (nativeExists(kSetDoorOpenRatio)) lh::invoke<void>(kSetDoorOpenRatio, state.doorId, 0.f, FALSE, 2);
    } else if (nativeExists(kSetDoorOpenRatio)) {
        lh::invoke<void>(kSetDoorOpenRatio, state.doorId, ratio, FALSE, 2);
    }

    if (cfg_.probe || (appliedLogs_ < 60 && ++appliedLogs_)) {
        char line[160];
        std::snprintf(line, sizeof(line), "LuzLink: doors (S3.5): applied %016llX ratio=%.2f flags=0x%02X ep=%u",
                      static_cast<unsigned long long>(state.doorId), ratio, unsigned(state.flags), state.epoch);
        shareLog(line);
    }
    return true;
}

void WorldPropController::applyPickupGrantPayout(Entity me, const PickupGrant& g, const NoticeFn& say) {
    if (!exists(me)) return;
    const bool de = germanUi();
    switch (g.kind) {
    case PickupKind::Health: {
        const int cur = ENTITY::GET_ENTITY_HEALTH(me);
        const int maxHp = std::max(cur, ENTITY::GET_ENTITY_MAX_HEALTH(me, FALSE));
        const int delta = static_cast<int>(std::min<uint32_t>(g.amount ? g.amount : 50u, 1000u));
        const int next = std::min(maxHp > 0 ? maxHp : 200, cur + delta);
        if (next > cur) ENTITY::SET_ENTITY_HEALTH(me, next, Entity{}, FALSE, FALSE);
        if (say) say(de ? "Heilung aufgehoben" : "Health pickup collected", true, 1);
        break;
    }
    case PickupKind::Armour: {
        const float add = static_cast<float>(std::min<uint32_t>(g.amount ? g.amount : 50u, 200u));
        // Apply across GTA VI's 6 body-part armour zones (verified in S2.1/S2.7).
        for (int zone = 0; zone < 6; ++zone) {
            const float mx = PED::VI_GET_PED_VITAL_MAX(me, zone);
            if (!std::isfinite(mx) || mx <= 0.f || mx > 1e4f) continue;
            const float cur = PED::VI_GET_PED_VITAL(me, zone);
            const float next = std::min(mx, (std::isfinite(cur) ? cur : 0.f) + add);
            PED::VI_SET_PED_VITAL(me, next, zone);
        }
        if (say) say(de ? "Rüstung aufgehoben" : "Armour pickup collected", true, 1);
        break;
    }
    case PickupKind::Weapon: {
        if (g.itemHash != 0) gives_.emplace_back(g.itemHash, g.amount);
        if (say) say(de ? "Waffe aufgehoben" : "Weapon pickup collected", true, 1);
        break;
    }
    case PickupKind::Ammo: {
        if (g.itemHash != 0 && g.amount > 0 && nativeExists(kSetPedAmmoByType)) {
            const int add = static_cast<int>(std::min<uint32_t>(g.amount, 9999u));
            WEAPON::SET_PED_AMMO_BY_TYPE(me, g.itemHash, add, kAddReasonDefault);
        }
        if (say) say(de ? "Munition aufgehoben" : "Ammo pickup collected", true, 1);
        break;
    }
    case PickupKind::Cash: {
        if (cashHook_) cashHook_(g.itemHash, g.amount, g.pos);
        if (say) {
            if (g.amount > 0)
                say((de ? "Beute aufgehoben: $" : "Loot collected: $") + std::to_string(g.amount), true, 1);
            else
                say(de ? "Beute aufgehoben" : "Loot collected", true, 1);
        }
        break;
    }
    case PickupKind::GenericProp:
    default:
        if (say) say(de ? "Gegenstand aufgehoben" : "Pickup collected", true, 0);
        break;
    }
}

void WorldPropController::stepGives(Entity me) {
    if (gives_.empty()) return;
    const auto [weapon, amount] = gives_.front();
    const SpawnStep step = give_.step(me, weapon);
    if (step == SpawnStep::Pending) return;
    gives_.pop_front();
    if (step == SpawnStep::Ready && amount > 0 && nativeExists(kGetDefaultAmmoTypeForWeapon) &&
        nativeExists(kSetPedAmmoByType)) {
        const Hash ammoType = WEAPON::_GET_DEFAULT_AMMO_TYPE_FOR_WEAPON(weapon);
        if (ammoType != 0)
            WEAPON::SET_PED_AMMO_BY_TYPE(me, ammoType, static_cast<int>(std::min<uint32_t>(amount, 9999u)),
                                         kAddReasonDefault);
    }
}

void WorldPropController::tick(Link& link, SharedWorld& shared, uint32_t now, Entity gestureObject, bool suspended,
                               const NoticeFn& say) {
    const Entity me = activeLocalPed();
    if (!exists(me)) return;
    stepGives(me);
    const Vec3 here = posOf(me);

    // 1. Bounded 5 Hz sensor scan for S3.5 doors + S3.6 pickups & destructible objects.
    if (!suspended && (!nextScanMs_ || timeDiff(now, nextScanMs_) >= 0)) {
        nextScanMs_ = now + 200;

        // S3.5: collect door handles from player interaction (S2.4), aiming, damage & vehicle impact.
        if (cfg_.doorsEnabled) {
            if (gestureObject.valid()) watchEntityIfDoor(gestureObject, now);
            // Kicking a door in is not "opening" it for the game.
            watchEntityIfDoor(PED::_GET_PED_INTERACTION_ENTITY(me), now);
            // The door right in front, before anything happens to it.
            if ((scans_++ & 1u) && !PED::IS_PED_IN_ANY_VEHICLE(me, FALSE, FALSE, FALSE)) {
                const float a = ENTITY::GET_ENTITY_HEADING(me) * 0.01745329f;
                const Vec3 to{here.x - std::sin(a) * 2.f, here.y + std::cos(a) * 2.f, here.z + 0.2f};
                const int handle = SHAPETEST::START_EXPENSIVE_SYNCHRONOUS_SHAPE_TEST_LOS_PROBE(
                    toGame(Vec3{here.x, here.y, here.z + 0.2f}), toGame(to), -1, me, 7);
                alignas(16) int hit[4]{};
                alignas(16) Vector3 at{}, normal{};
                alignas(16) Entity what{};
                SHAPETEST::GET_SHAPE_TEST_RESULT(handle, reinterpret_cast<uint64_t>(&hit[0]), reinterpret_cast<uint64_t>(&at),
                                                 reinterpret_cast<uint64_t>(&normal), reinterpret_cast<uint64_t>(&what), TRUE);
                if (hit[0] && what.valid()) watchEntityIfDoor(what, now);
            }
            Entity aimTarget{};
            if (PLAYER::IS_PLAYER_FREE_AIMING(activeLocalPlayerId()) &&
                PLAYER::GET_ENTITY_PLAYER_IS_FREE_AIMING_AT(activeLocalPlayerId(),
                                                            reinterpret_cast<uint64_t>(&aimTarget))) {
                watchEntityIfDoor(aimTarget, now);
            }
            watchEntityIfDoor(ENTITY::GET_LAST_ENTITY_TO_DAMAGE_ENTITY(me), now);
            const Entity car = playerCar();
            if (car.valid()) watchEntityIfDoor(ENTITY::GET_LAST_ENTITY_TO_DAMAGE_ENTITY(car), now);

            // Poll watched doors (<= 64, O(1) per door, zero bulk lookup).
            for (const auto& [doorId, wd] : watchedDoors_) {
                float ratio = 0.f;
                uint8_t flags = 0;
                if (!readDoorState(doorId, ratio, flags)) continue;
                if (wd.mission && host_) flags |= kDoorFlagMission;
                if (sync_.onLocalDoorChange(doorId, wd.anchor, ratio, flags, now, cfg_) && doorLogs_ < 60) {
                    ++doorLogs_;
                    char line[232];
                    std::snprintf(line, sizeof(line), "LuzLink: house door %016llX here: open %.2f, flags %02X, told the partner; %s",
                                  static_cast<unsigned long long>(doorId), ratio, unsigned(flags), doorFacts(doorId).c_str());
                    shareLog(line);
                }
            }
        }

        // S3.6: inspect shared Thing::Pickup & Thing::Object entries.
        if (cfg_.pickupsEnabled || cfg_.objectsEnabled) {
            const bool onFootAlive = !ENTITY::IS_ENTITY_DEAD(me);
            std::map<NetId, Vec3> currentOwnedPickups;

            shared.forEachProp([&](NetId id, Thing kind, bool mine, bool visible, Entity e, const Description& desc,
                                   Vec3 pos) {
                if (kind == Thing::Pickup && cfg_.pickupsEnabled) {
                    if (mine) {
                        const bool alive = exists(e) && (!nativeExists(kDoesPickupExist) ||
                                                         OBJECT::DOES_PICKUP_EXIST(e) != FALSE ||
                                                         ENTITY::IS_ENTITY_AN_OBJECT(e) != FALSE);
                        if (alive) {
                            currentOwnedPickups[id] = pos;
                        } else if (onFootAlive && length(pos - here) <= 3.5f && !sync_.isPickupAwarded(id)) {
                            // Local owner picked up their own shared pickup!
                            PickupMeta pm;
                            shared.classifyPickup(desc.model, pm);
                            sync_.claimLocalOwnedPickup(id, pm.kind, pm.itemHash, pm.amount, pos, now, cfg_);
                        }
                    } else if (visible && onFootAlive && !sync_.isPickupAwarded(id)) {
                        const Vec3 pPos = exists(e) ? posOf(e) : pos;
                        if (length(pPos - here) <= cfg_.pickupClaimRadiusM)
                            sync_.requestRemotePickup(id, here, now, cfg_);
                    }
                } else if (kind == Thing::Object && cfg_.objectsEnabled && exists(e)) {
                    // Also watch if a shared object happens to be a door.
                    if (cfg_.doorsEnabled) watchEntityIfDoor(e, now);
                    if (mine && nativeExists(kHasObjectBeenBroken) && !sync_.isPropBroken(id) &&
                        OBJECT::HAS_OBJECT_BEEN_BROKEN(e, FALSE) != FALSE) {
                        sync_.reportLocalPropBroken(id, 0, posOf(e), now, cfg_);
                    }
                }
            });

            // Detect owned pickups that vanished between two scans while the owner stood right next to them.
            if (cfg_.pickupsEnabled && onFootAlive) {
                for (const auto& [oldId, oldPos] : trackedOwnedPickups_) {
                    if (currentOwnedPickups.find(oldId) == currentOwnedPickups.end() &&
                        !sync_.isPickupAwarded(oldId) && length(oldPos - here) <= 3.5f) {
                        sync_.claimLocalOwnedPickup(oldId, PickupKind::GenericProp, 0, 1, oldPos, now, cfg_);
                    }
                }
            }
            trackedOwnedPickups_ = std::move(currentOwnedPickups);
        }
    }

    // 2. Drain core actions and send outgoing reliable Ev::WorldProp events.
    WorldPropDrain d = sync_.drain(now);
    if (link.state() == Link::State::Connected) {
        for (const auto& ev : d.outgoing) link.post(encodeEvent(ev));
    }

    // Apply incoming S3.5 door overrides (defer if door physics are streamed out / far away).
    for (const auto& cmd : d.doorApplies) {
        if (!applyDoorState(cmd.state)) {
            if (deferredDoorApplies_.size() < kMaxWorldDoors) deferredDoorApplies_[cmd.state.doorId] = cmd.state;
        } else {
            deferredDoorApplies_.erase(cmd.state.doorId);
            if (std::fabs(cmd.state.openRatio) > 0.1f || (cmd.state.flags & kDoorFlagBroken)) opening_[cmd.state.doorId] = {now, 0};
            else opening_.erase(cmd.state.doorId);
            // Keep locally watched so subsequent local changes propagate back cleanly.
            WatchedDoor wd;
            wd.doorId = cmd.state.doorId;
            wd.anchor = cmd.state.anchor;
            wd.mission = (cmd.state.flags & kDoorFlagMission) != 0;
            wd.lastSeenMs = now;
            if (watchedDoors_.size() < kMaxWorldDoors || watchedDoors_.count(cmd.state.doorId))
                watchedDoors_[cmd.state.doorId] = wd;
        }
    }

    // Did it open? A locked one may stay shut whatever it is told: again, with more force each time.
    for (auto it = opening_.begin(); it != opening_.end();) {
        auto& [id, o] = *it;
        if (timeDiff(now, o.at) < 700) {
            ++it;
            continue;
        }
        const bool open = standsOpen(id);
        if (open || o.tries >= 4) {
            if (openLogs_ < 30) {
                ++openLogs_;
                char line[232];
                std::snprintf(line, sizeof(line), "LuzLink: house door %016llX of the partner: %s after %d more tries; %s",
                              static_cast<unsigned long long>(id), open ? "open" : "STAYS SHUT", o.tries, doorFacts(id).c_str());
                shareLog(line);
            }
            it = opening_.erase(it);
            continue;
        }
        o.at = now;
        ++o.tries;
        if (nativeExists(kRequestDoorFlags)) lh::invoke<void>(kRequestDoorFlags, id, TRUE, 1, 0, 0);
        if (o.tries >= 2 && nativeExists(kSetDoorLockState)) lh::invoke<void>(kSetDoorLockState, id, 0);
        if (nativeExists(kSetDoorOpenRatio)) lh::invoke<void>(kSetDoorOpenRatio, id, o.tries >= 3 ? -1.f : 1.f, TRUE, 2);
        ++it;
    }

    // Retry deferred door applies lazily (1 Hz) once the player approaches within 120 m.
    if (!deferredDoorApplies_.empty() && (!nextDeferredApplyMs_ || timeDiff(now, nextDeferredApplyMs_) >= 0)) {
        nextDeferredApplyMs_ = now + 1000;
        for (auto it = deferredDoorApplies_.begin(); it != deferredDoorApplies_.end();) {
            if (length(it->second.anchor - here) <= 120.f && applyDoorState(it->second)) {
                it = deferredDoorApplies_.erase(it);
            } else {
                ++it;
            }
        }
    }

    // Owner removes S3.1 entity immediately upon awarding PickupGrant.
    for (NetId rmId : d.ownerPickupRemovals) {
        shared.removeById(link, rmId);
        trackedOwnedPickups_.erase(rmId);
    }

    // Receiver resolves PickupGrant (remove local copy + typed payout if we won).
    for (const auto& pr : d.pickupResolves) {
        shared.removeById(link, pr.grant.netId);
        if (pr.iWon) {
            applyPickupGrantPayout(me, pr.grant, say);
        } else if (cfg_.probe) {
            char line[128];
            std::snprintf(line, sizeof(line), "LuzLink: pickup (S3.6): partner claimed NetId %u",
                          unsigned(pr.grant.netId));
            logLine(line);
        }
    }

    // Apply remote S3.6 destructible prop breaks on local S3.1 copy.
    for (const auto& pb : d.propBreaks) {
        const Entity copy = shared.entityOf(pb.broken.netId);
        if (exists(copy) && nativeExists(kDamageObjectFragmentByIndex) && ecs::canDamageObjectFrag(copy)) {
            ENTITY::SET_ENTITY_INVINCIBLE(copy, FALSE);
            OBJECT::_DAMAGE_OBJECT_FRAGMENT_BY_INDEX(copy, pb.broken.partIndex >= 0 ? pb.broken.partIndex : 0);
            ENTITY::SET_ENTITY_INVINCIBLE(copy, TRUE);
            if (cfg_.probe) {
                char line[128];
                std::snprintf(line, sizeof(line), "LuzLink: prop (S3.6): broke copy NetId %u part=%d",
                              unsigned(pb.broken.netId), int(pb.broken.partIndex));
                logLine(line);
            }
        }
    }
}

WorldPropController::Info WorldPropController::info() const {
    Info out;
    out.config = cfg_;
    out.stats = sync_.stats();
    out.watchedDoors = static_cast<uint16_t>(watchedDoors_.size());
    out.pendingDoorApplies = static_cast<uint16_t>(deferredDoorApplies_.size());
    return out;
}

}  // namespace luzlink::game
