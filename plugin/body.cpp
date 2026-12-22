#include "body.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>

#include "game.h"
#include "safe_ecs.h"
#include "weaponlist.h"

namespace luzlink::game {

namespace {

constexpr uint64_t kDeleteEntity = 0x42E65B68B32C7387ull;
constexpr uint32_t kAddReasonDefault = 0xE4DF46D5u;  // joaat("Default"), verified in LuzHook spawn.cpp
constexpr uint64_t kAutoSavePending = 0xCAF5A18E7A234107ull;
constexpr uint64_t kCutscenePlaying = 0x5729033625EDA6F2ull;
constexpr uint64_t kPlayerControlOn = 0xBF3072E0CFFAE89Eull;

bool germanUi() {
    static const bool de = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_GERMAN;
    return de;
}

int readIniInt(const std::wstring& ini, const wchar_t* key, int def) {
    if (ini.empty()) return def;
    return static_cast<int>(GetPrivateProfileIntW(L"body", key, def, ini.c_str()));
}

void setAmmoSafe(Entity ped, uint32_t ammoType, int32_t ammo) {
    if (!ammoType || ammo < 0) return;
    WEAPON::SET_PED_AMMO_BY_TYPE(ped, ammoType, ammo, kAddReasonDefault);
}

}  // namespace

void Body::load(const std::wstring& iniPath) {
    ini_ = iniPath;
    loaded_ = true;
    BodyConfig cfg;
    cfg.backupBeforeTransform = readIniInt(ini_, L"backup", 1) != 0;
    cfg.transferWeapons = readIniInt(ini_, L"weapons", 1) != 0;
    cfg.restoreWeaponsBack = readIniInt(ini_, L"restore_weapons", 1) != 0;
    cfg.transformInSkyCam = readIniInt(ini_, L"skycam", 1) != 0;
    cfg.maxWeaponsPerTick = static_cast<uint32_t>(std::clamp(readIniInt(ini_, L"weapons_per_tick", 1), 1, 8));
    ctrl_.configure(cfg);

    // If LuzLink was reloaded (Insert) while the player was transformed, arm PERSCHAR recovery.
    if (readIniInt(ini_, L"active", 0) != 0) {
        const int saved = readIniInt(ini_, L"original_lead", 0);
        const Lead orig = saved == 1 ? Lead::Lucia : saved == 2 ? Lead::Jason : Lead::None;
        ctrl_.requestRecovery(orig);
        logLine(("LuzLink: body: previous reload left a transformed body (original: " +
                 std::string(leadText(orig, false)) + "): arming PERSCHAR recovery")
                    .c_str());
    }
}

void Body::persistActive(bool active, Lead originalLead) {
    if (ini_.empty()) return;
    WritePrivateProfileStringW(L"body", L"active", active ? L"1" : L"0", ini_.c_str());
    const wchar_t* leadVal = originalLead == Lead::Lucia ? L"1" : originalLead == Lead::Jason ? L"2" : L"0";
    WritePrivateProfileStringW(L"body", L"original_lead", active ? leadVal : L"0", ini_.c_str());
}

void Body::markParked(Entity e, bool parked) {
    const EntityKey k = toKey(e);
    if (!k.valid()) return;
    auto it = std::find(parkedSet_.begin(), parkedSet_.end(), k);
    if (parked) {
        if (it == parkedSet_.end()) parkedSet_.push_back(k);
    } else if (it != parkedSet_.end()) {
        parkedSet_.erase(it);
    }
}

bool Body::isParkedByUs(Entity e) const {
    const EntityKey k = toKey(e);
    if (!k.valid()) return false;
    return std::find(parkedSet_.begin(), parkedSet_.end(), k) != parkedSet_.end();
}

void Body::park(Entity e, bool clearVehicle) {
    if (!e.valid() || !ENTITY::DOES_ENTITY_EXIST(e)) return;
    TASK::CLEAR_PED_TASKS_IMMEDIATELY(e, FALSE, FALSE);
    const bool inVeh = clearVehicle || PED::IS_PED_IN_ANY_VEHICLE(e, FALSE, FALSE, FALSE) != 0;
    const Vector3 at = ENTITY::GET_ENTITY_COORDS(e, FALSE);
    // Lift out of vehicle seats and street traffic while keeping the ped in the loaded streaming area.
    const float lift = inVeh ? 12.f : 10.f;
    ENTITY::SET_ENTITY_COORDS_NO_OFFSET(e, Vector3{at.x, at.y, at.z + lift, 0}, FALSE, FALSE, FALSE, -1.f);
    PED::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(e, TRUE);
    ENTITY::SET_ENTITY_VISIBLE(e, FALSE);
    ENTITY::SET_ENTITY_COLLISION(e, FALSE, FALSE, FALSE);
    ENTITY::FREEZE_ENTITY_POSITION(e, TRUE);
    ENTITY::SET_ENTITY_INVINCIBLE(e, TRUE);
    ENTITY::SET_ENTITY_CAN_BE_DAMAGED(e, FALSE);
    markParked(e, true);
}

void Body::unpark(Entity e) {
    if (!e.valid() || !ENTITY::DOES_ENTITY_EXIST(e)) return;
    ENTITY::FREEZE_ENTITY_POSITION(e, FALSE);
    ENTITY::SET_ENTITY_COLLISION(e, TRUE, TRUE, FALSE);
    ENTITY::SET_ENTITY_VISIBLE(e, TRUE);
    ENTITY::RESET_ENTITY_ALPHA(e);
    ENTITY::SET_ENTITY_ALPHA(e, 255, FALSE);
    ENTITY::SET_ENTITY_INVINCIBLE(e, FALSE);
    ENTITY::SET_ENTITY_CAN_BE_DAMAGED(e, TRUE);
    PED::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(e, FALSE);
    PED::SET_PED_KEEP_TASK(e, FALSE);
    PED::SET_PED_CAN_RAGDOLL(e, TRUE);
    WEAPON::SET_PED_INFINITE_AMMO_CLIP(e, FALSE);
    markParked(e, false);
}

Body::SeatSnap Body::captureSeat(Entity ped) const {
    SeatSnap s;
    if (!ped.valid() || !PED::IS_PED_IN_ANY_VEHICLE(ped, FALSE, FALSE, FALSE)) return s;
    const Entity veh = PED::GET_VEHICLE_PED_IS_USING(ped, FALSE);
    if (!veh.valid() || !ENTITY::DOES_ENTITY_EXIST(veh)) return s;
    const int seat = seatOf(ped, veh);
    if (seat < -1) return s;
    s.vehicle = veh;
    s.seat = seat;
    return s;
}

void Body::placeInSeat(Entity ped, const SeatSnap& s) const {
    if (!ped.valid() || !s.valid() || !ENTITY::DOES_ENTITY_EXIST(s.vehicle)) return;
    if (VEHICLE::IS_VEHICLE_SEAT_FREE(s.vehicle, s.seat)) {
        PED::SET_PED_INTO_VEHICLE(ped, s.vehicle, s.seat);
        return;
    }
    // Seat was still occupied for a frame: try anyway so the player stays inside their car.
    PED::SET_PED_INTO_VEHICLE(ped, s.vehicle, s.seat);
}

Loadout Body::captureLoadout(Entity ped) const {
    Loadout lo;
    if (!ped.valid() || !ENTITY::DOES_ENTITY_EXIST(ped)) return lo;
    const int hp = ENTITY::GET_ENTITY_HEALTH(ped);
    const int maxHp = ENTITY::GET_ENTITY_MAX_HEALTH(ped, FALSE);
    lo.healthRatio = maxHp > 0 ? std::clamp(static_cast<float>(hp) / static_cast<float>(maxHp), 0.f, 1.f) : 1.f;
    const float st = PED::_GET_PED_STAMINA(ped);
    const float stMax = PED::_GET_PED_MAX_STAMINA(ped);
    lo.staminaRatio =
        (std::isfinite(stMax) && stMax > 0.f && stMax < 1e5f && std::isfinite(st))
            ? std::clamp(st / stMax, 0.f, 1.f)
            : 1.f;
    lo.armour = readArmourZones(ped);
    lo.wantedLevel = std::clamp(PLAYER::GET_PLAYER_WANTED_LEVEL(ped), 0, 5);

    const uint32_t unarmed = WEAPON::_GET_DEFAULT_UNARMED_WEAPON_HASH(ped);
    uint32_t held = WEAPON::GET_SELECTED_PED_WEAPON(ped);
    if (held == unarmed) held = 0;
    lo.selected = held;

    auto recordWeapon = [&](uint32_t wkey) {
        if (!wkey || wkey == unarmed) return;
        const uint32_t ammoType = WEAPON::GET_PED_AMMO_TYPE_FROM_WEAPON(ped, wkey);
        const int32_t ammo = ammoType ? WEAPON::GET_PED_AMMO_BY_TYPE(ped, ammoType) : -1;
        lo.weapons.push_back(WeaponAmmo{wkey, ammoType, ammo});
    };

    if (held) recordWeapon(held);
    if (ctrl_.config().transferWeapons) {
        for (const WeaponGroup& g : kWeapons) {
            for (int i = 0; i < g.count; i++) {
                const uint32_t key = g.weapons[i].key;
                if (key == held || key == unarmed) continue;
                if (WEAPON::HAS_PED_GOT_WEAPON(ped, key, 0, FALSE)) recordWeapon(key);
            }
        }
    }
    lo.normalize();
    return lo;
}

void Body::applyImmediateState(Entity next, const Loadout& lo, bool applyWeapons, bool applyVitals) {
    if (!next.valid() || !ENTITY::DOES_ENTITY_EXIST(next)) return;
    if (applyVitals) {
        const int maxHp = ENTITY::GET_ENTITY_MAX_HEALTH(next, FALSE);
        if (maxHp > 0) {
            const int hp = Loadout::safeHealth(lo.healthRatio, maxHp);
            ENTITY::SET_ENTITY_HEALTH(next, hp, Entity{}, FALSE, FALSE);
        }
        applyArmourZones(next, lo.armour);
        const float nextStMax = PED::_GET_PED_MAX_STAMINA(next);
        if (std::isfinite(nextStMax) && nextStMax > 0.f && nextStMax < 1e5f) {
            const float curSt = PED::_GET_PED_STAMINA(next);
            const float wantSt = std::clamp(lo.staminaRatio, 0.f, 1.f) * nextStMax;
            if (std::isfinite(curSt) && std::fabs(wantSt - curSt) > 0.5f) {
                PED::_CHANGE_PED_STAMINA(next, wantSt - curSt);
            }
        }
        if (lo.wantedLevel > 0 && PLAYER::GET_PLAYER_WANTED_LEVEL(next) < lo.wantedLevel) {
            PLAYER::VI_RAISE_PLAYER_WANTED_LEVEL(next, lo.wantedLevel);
        }
    }
    if (applyWeapons && lo.selected) {
        const uint32_t unarmed = WEAPON::_GET_DEFAULT_UNARMED_WEAPON_HASH(next);
        if (lo.selected != unarmed) {
            giving_ = WeaponAmmo{};
            giving_.weapon = lo.selected;
            for (const auto& w : lo.weapons) {
                if (w.weapon == lo.selected) {
                    giving_ = w;
                    break;
                }
            }
            holdGiven_ = true;
            if (WEAPON::HAS_PED_GOT_WEAPON(next, lo.selected, 0, FALSE) ||
                give_.step(next, lo.selected) == SpawnStep::Ready)
                finishGive(next);  // else stepWeaponQueue sees it through
        }
    }
}

void Body::finishGive(Entity ped) {
    setAmmoSafe(ped, giving_.ammoType, giving_.ammo);
    const uint32_t hold = holdGiven_ ? giving_.weapon : heldBefore_;
    if (hold && WEAPON::GET_SELECTED_PED_WEAPON(ped) != hold)
        WEAPON::SET_CURRENT_PED_WEAPON(ped, hold, TRUE, 0, FALSE, FALSE, 0);
}

void Body::stepWeaponQueue() {
    if (!give_.pending() && !ctrl_.weaponQueue().pending()) return;
    const auto& lf = localFrame();
    const Entity me = lf.valid ? lf.me : PLAYER::PLAYER_PED_ID();
    if (!(lf.valid ? lf.meValid : (me.valid() && ENTITY::DOES_ENTITY_EXIST(me))) ||
        (lf.valid ? lf.meDead : (ENTITY::IS_ENTITY_DEAD(me) != FALSE)) ||
        STREAMING::IS_PLAYER_SWITCH_IN_PROGRESS())
        return;

    if (give_.pending()) {
        const SpawnStep step = give_.step(me, give_.weapon());
        if (step == SpawnStep::Pending) return;
        if (step == SpawnStep::Ready) finishGive(me);
    }
    const uint32_t keepHeld = WEAPON::GET_SELECTED_PED_WEAPON(me);
    const uint32_t budget = std::max<uint32_t>(1, ctrl_.config().maxWeaponsPerTick);
    uint32_t given = 0;
    // Already-owned weapons only sync ammo; missing ones are given one at a time, over ticks.
    while (ctrl_.weaponQueue().pending() && given < budget) {
        const auto batch = ctrl_.weaponQueue().takeBatch(1);
        if (batch.empty()) break;
        const WeaponAmmo& w = batch[0];
        if (!w.weapon) continue;
        if (!WEAPON::HAS_PED_GOT_WEAPON(me, w.weapon, 0, FALSE)) {
            giving_ = w;
            holdGiven_ = false;
            heldBefore_ = keepHeld;
            if (give_.step(me, w.weapon) == SpawnStep::Pending) return;
            given++;
        }
        setAmmoSafe(me, w.ammoType, w.ammo);
    }
    if (keepHeld && WEAPON::GET_SELECTED_PED_WEAPON(me) != keepHeld) {
        WEAPON::SET_CURRENT_PED_WEAPON(me, keepHeld, TRUE, 0, FALSE, FALSE, 0);
    }
}

void Body::prunePool() {
    const Entity orig = fromKey(pool_.original());
    if (orig.valid() && !ENTITY::DOES_ENTITY_EXIST(orig)) {
        markParked(orig, false);
        pool_.forget(pool_.original());
    }
    for (Lead l : {Lead::Lucia, Lead::Jason}) {
        const Entity p = fromKey(pool_.parkedOf(l));
        if (p.valid() && !ENTITY::DOES_ENTITY_EXIST(p)) {
            markParked(p, false);
            pool_.forget(toKey(p));
        }
    }
    parkedSet_.erase(
        std::remove_if(parkedSet_.begin(), parkedSet_.end(),
                       [](const EntityKey& k) { return !ENTITY::DOES_ENTITY_EXIST(fromKey(k)); }),
        parkedSet_.end());
}

Entity Body::findPerscharPed(Lead lead) const {
    auto lookup = [](Lead l) -> Entity {
        const uint32_t ch = leadCharacter(modelOfLead(l));
        if (!ch) return Entity{};
        const Entity idx = PERSCHAR::VI_GET_PERSISTENT_CHARACTER(ch);
        if (!idx.valid()) return Entity{};
        const Entity ped = PERSCHAR::_GET_PERSCHAR_PED_INDEX(idx);
        return ped.valid() && ENTITY::DOES_ENTITY_EXIST(ped) ? ped : Entity{};
    };
    if (lead != Lead::None) {
        if (const Entity e = lookup(lead); e.valid()) return e;
    }
    // Fallback: check whichever story PERSCHAR exists (preferring a parked/hidden one we left behind).
    for (Lead cand : {Lead::Jason, Lead::Lucia}) {
        const Entity e = lookup(cand);
        if (e.valid() && !ENTITY::IS_ENTITY_VISIBLE(e)) return e;
    }
    for (Lead cand : {Lead::Jason, Lead::Lucia}) {
        const Entity e = lookup(cand);
        if (e.valid()) return e;
    }
    return Entity{};
}

BodyContext Body::readContext(uint32_t nowMs, const Hooks& hooks) const {
    BodyContext c;
    c.nowMs = nowMs;
    c.skyCamActive = hooks.skyCamActive;
    c.skyCamReady = hooks.skyCamReady;
    c.partnerPuppetMatchesTarget = hooks.puppetMatchesTarget;

    const auto& lf = localFrame();
    const Entity me = lf.valid ? lf.me : PLAYER::PLAYER_PED_ID();
    if (!(lf.valid ? lf.meValid : (me.valid() && ENTITY::DOES_ENTITY_EXIST(me)))) return c;

    c.hasPlayer = true;
    c.currentLead = leadOfModel((lf.valid && lf.myModel) ? lf.myModel : modelOf(me));
    c.currentIsOriginal = !pool_.hasOriginal() || pool_.isOriginal(toKey(me));
    c.currentIsPerschar = PERSCHAR::_GET_PERSCHAR_INDEX_FROM_PED_INDEX(me).valid();
    // Only trigger EmergencyUnpark for entities we personally parked (never fight LuzMenu's Invisible/Freeze).
    c.currentParked = isParkedByUs(me) &&
                      (!ENTITY::IS_ENTITY_VISIBLE(me) || ENTITY::GET_ENTITY_COLLISION_DISABLED(me));
    c.dead = lf.valid ? lf.meDead : (ENTITY::IS_ENTITY_DEAD(me) != 0);
    c.switching = STREAMING::IS_PLAYER_SWITCH_IN_PROGRESS() != 0;
    c.cutscene = nativeExists(kCutscenePlaying) && ecs::hasScriptThreadTable() && ANIMSCENE::IS_CUTSCENE_PLAYING() != 0;
    c.ragdoll = PED::IS_PED_RAGDOLL(me) != 0;
    c.falling = PED::IS_PED_FALLING(me) != 0;
    c.enteringVehicle = ecs::canUsePedIntelligence(me) && PED::IS_PED_GETTING_INTO_A_VEHICLE(me) != 0;
    const int playerId = (lf.valid && lf.playerId >= 0) ? lf.playerId : PLAYER::PLAYER_ID();
    c.controlOn = !nativeExists(kPlayerControlOn) || PLAYER::IS_PLAYER_CONTROL_ON(playerId) != 0;
    c.inVehicle = lf.valid ? lf.inVehicle : (PED::IS_PED_IN_ANY_VEHICLE(me, FALSE, FALSE, FALSE) != 0);
    if (c.inVehicle) c.seat = lf.valid ? lf.mySeat : seatOf(me, PED::GET_VEHICLE_PED_IS_USING(me, FALSE));
    c.saveInProgress = nativeExists(kAutoSavePending) && MISC::_IS_AUTO_SAVE_PENDING() != 0;
    return c;
}

void Body::setTarget(Lead target, bool asked, bool preferSwap) { ctrl_.setTarget(target, asked, preferSwap); }

void Body::requestRestore() {
    if (!changed() && !ctrl_.restoring() && !ctrl_.recovering()) {
        ctrl_.setTarget(Lead::None, false, false);
        persistActive(false, Lead::None);
        pool_.clearSession();
        return;
    }
    ctrl_.requestRestore();
}

void Body::restore() {
    requestRestore();
    if (!ctrl_.restoring()) return;
    // Try immediately if context is safe; otherwise Body::tick() keeps retrying in Restoring without dropping original_.
    const uint32_t now = nowMs();
    const Hooks empty{};
    const BodyContext ctx = readContext(now, empty);
    if (BodyController::checkSwitchable(ctx, false) == BlockReason::None) {
        if (switchToLead(pool_.originalLead(), true, now)) {
            ctrl_.onRestored(now, true);
            persistActive(false, Lead::None);
            pool_.clearSession();
        }
    }
}

bool Body::switchToLead(Lead target, bool restoringOriginal, uint32_t nowMs) {
    switchPending_ = false;
    prunePool();
    const uint64_t model = modelOfLead(target);
    const auto& lf = localFrame();
    const Entity me = lf.valid ? lf.me : PLAYER::PLAYER_PED_ID();
    if (!(lf.valid ? lf.meValid : (me.valid() && ENTITY::DOES_ENTITY_EXIST(me))) || !model) return false;
    const Lead curLead = leadOfModel((lf.valid && lf.myModel) ? lf.myModel : modelOf(me));
    if (!pool_.hasOriginal()) pool_.recordOriginal(toKey(me), curLead);

    if (restoringOriginal && pool_.isOriginal(toKey(me))) {
        unpark(me);
        note_ = std::string("back in ") + leadName(model) + " (the game's own)";
        return true;
    }
    if (!restoringOriginal && modelOf(me) == model) return true;

    const SeatSnap seat = captureSeat(me);
    const Vec3 at = fromGame(ENTITY::GET_ENTITY_COORDS(me, FALSE));
    const float heading = ENTITY::GET_ENTITY_HEADING(me);

    // Choose target ped: original if returning to it, else reusable parked substitute, else spawn fresh.
    Entity next{};
    bool toOriginal = false;
    bool reusedParked = false;
    bool spawnedFresh = false;

    if (pool_.hasOriginal() && pool_.originalLead() == target) {
        Entity orig = fromKey(pool_.original());
        if (!orig.valid() || !ENTITY::DOES_ENTITY_EXIST(orig)) {
            orig = findPerscharPed(target);
            if (orig.valid()) pool_.rebindOriginal(toKey(orig), target);
        }
        if (orig.valid() && ENTITY::DOES_ENTITY_EXIST(orig)) {
            next = orig;
            toOriginal = true;
        }
    }
    if (!next.valid()) {
        const EntityKey reused = pool_.takeReusable(target);
        if (reused.valid() && ENTITY::DOES_ENTITY_EXIST(fromKey(reused))) {
            next = fromKey(reused);
            reusedParked = true;
        }
    }
    // When switching inside a vehicle, place/spawn the new ped clear of the car roof before seating it.
    const Vec3 stagingPos = seat.valid() ? Vec3{at.x, at.y, at.z + 3.f} : at;
    if (!next.valid()) {
        if (prewarmModel64(model, nowMs) == WarmState::Loading) {
            note_ = "streaming lead model";
            switchPending_ = true;
            return false;
        }
        Entity p;
        const SpawnStep step = leadSpawn_.step(Thing::Ped, model, toGame(stagingPos), heading, p);
        if (step == SpawnStep::Pending) {
            note_ = "creating the lead";
            switchPending_ = true;
            return false;
        }
        if (step == SpawnStep::Failed) {
            note_ = "the game refused to spawn the lead (LuzHook.log says why)";
            return false;
        }
        next = p;
        spawnedFresh = true;
        ENTITY::SET_ENTITY_AS_MISSION_ENTITY(next, TRUE, TRUE);
        ENTITY::SET_ENTITY_VISIBLE(next, TRUE);  // a spawned lead comes up hidden but dressed (T32)
        ENTITY::SET_ENTITY_ALPHA(next, 255, FALSE);
    }

    const Loadout lo = captureLoadout(me);  // once the new body is there: it walks every weapon

    // Prepare destination body and vacate vehicle seat on the old body before switching. A fresh one was asked for
    // a few ticks ago: it moves to where the player is now.
    leadSpawn_.cancel();
    give_.cancel();
    if (toOriginal || reusedParked || spawnedFresh) {
        if (!spawnedFresh) unpark(next);
        ENTITY::SET_ENTITY_COORDS_NO_OFFSET(next, toGame(stagingPos), FALSE, FALSE, FALSE, -1.f);
        ENTITY::SET_ENTITY_HEADING(next, heading);
    }
    if (seat.valid()) {
        TASK::CLEAR_PED_TASKS_IMMEDIATELY(me, FALSE, FALSE);
        ENTITY::SET_ENTITY_COORDS_NO_OFFSET(me, toGame(Vec3{at.x, at.y, at.z + 6.f}), FALSE, FALSE, FALSE, -1.f);
    }

    if (!_UNNAMED::_CHANGE_PLAYER_TO_PED(PLAYER::PLAYER_ID(), next, FALSE, FALSE, FALSE)) {
        if (spawnedFresh) {
            Entity copy = next;
            lh::invoke<void>(kDeleteEntity, reinterpret_cast<uint64_t>(&copy));
            if (ENTITY::DOES_ENTITY_EXIST(next)) {
                park(next, false);
                pool_.storeParked(target, toKey(next));
            }
        } else {
            park(next, false);
            if (reusedParked) pool_.storeParked(target, toKey(next));
        }
        if (seat.valid()) placeInSeat(me, seat);
        note_ = "_CHANGE_PLAYER_TO_PED said no";
        return false;
    }

    if (seat.valid()) placeInSeat(next, seat);
    beginLocalFrame(nowMs);
    // Park the body we left behind and keep it in the 2-slot pool for reuse (never delete a story lead).
    park(me, seat.valid());
    if (!pool_.isOriginal(toKey(me))) {
        const EntityKey displaced = pool_.storeParked(curLead, toKey(me));
        if (displaced.valid()) {
            Entity d = fromKey(displaced);
            park(d, false);
        }
    }

    const bool copyWeapons = toOriginal ? ctrl_.config().restoreWeaponsBack : ctrl_.config().transferWeapons;
    applyImmediateState(next, lo, copyWeapons || lo.selected != 0, ctrl_.config().transferVitals);
    if (copyWeapons && !lo.weapons.empty()) {
        ctrl_.weaponQueue().start(ctrl_.generation() + 1, lo, true);
    } else {
        ctrl_.weaponQueue().clear();
    }

    persistActive(!toOriginal, pool_.originalLead());
    char b[200];
    std::snprintf(b, sizeof(b), "now %s (%s%s, %zu weapons)", leadName(model),
                  toOriginal ? "the game's own" : reusedParked ? "reused LuzLink body" : "LuzLink's body",
                  seat.valid() ? ", kept seat" : "", lo.weapons.size());
    note_ = b;
    return true;
}

bool Body::become(uint64_t model) {
    const Lead target = leadOfModel(model);
    if (target == Lead::None) return false;
    const uint32_t now = nowMs();
    const bool toOrig = pool_.hasOriginal() && pool_.originalLead() == target;
    if (!switchToLead(target, toOrig, now)) return false;
    ctrl_.onSwitched(target, toOrig, now);
    return true;
}

Entity Body::swapInto(Entity body) {
    prunePool();
    const Entity me = PLAYER::PLAYER_PED_ID();
    if (!me.valid() || !body.valid() || !ENTITY::DOES_ENTITY_EXIST(body) || body == me) return Entity{};
    if (STREAMING::IS_PLAYER_SWITCH_IN_PROGRESS() || ENTITY::IS_ENTITY_DEAD(me)) return Entity{};
    const Lead curLead = leadOfModel(modelOf(me));
    const Lead newLead = leadOfModel(modelOf(body));
    if (!pool_.hasOriginal()) pool_.recordOriginal(toKey(me), curLead);

    const SeatSnap seat = captureSeat(me);
    const Vec3 at = fromGame(ENTITY::GET_ENTITY_COORDS(me, FALSE));
    const float heading = ENTITY::GET_ENTITY_HEADING(me);
    const Loadout lo = captureLoadout(me);

    entityUntrack(body);
    TASK::CLEAR_PED_TASKS_IMMEDIATELY(body, FALSE, FALSE);
    unpark(body);
    ENTITY::SET_ENTITY_COORDS_NO_OFFSET(body, toGame(at), FALSE, FALSE, FALSE, -1.f);
    ENTITY::SET_ENTITY_HEADING(body, heading);
    if (seat.valid()) {
        TASK::CLEAR_PED_TASKS_IMMEDIATELY(me, FALSE, FALSE);
        ENTITY::SET_ENTITY_COORDS_NO_OFFSET(me, toGame(Vec3{at.x, at.y, at.z + 6.f}), FALSE, FALSE, FALSE, -1.f);
    }

    if (!_UNNAMED::_CHANGE_PLAYER_TO_PED(PLAYER::PLAYER_ID(), body, FALSE, FALSE, FALSE)) {
        if (seat.valid()) placeInSeat(me, seat);
        note_ = "_CHANGE_PLAYER_TO_PED said no";
        return Entity{};
    }

    if (seat.valid()) placeInSeat(body, seat);
    beginLocalFrame(nowMs());
    // Ensure body is removed from parked pool if it was ever listed there.
    if (!pool_.isOriginal(toKey(body))) pool_.forget(toKey(body));
    const bool isOrig = pool_.isOriginal(toKey(body));
    applyImmediateState(body, lo, ctrl_.config().transferWeapons || lo.selected != 0, ctrl_.config().transferVitals);
    if (ctrl_.config().transferWeapons && !lo.weapons.empty()) {
        ctrl_.weaponQueue().start(ctrl_.generation() + 1, lo, true);
    } else {
        ctrl_.weaponQueue().clear();
    }
    persistActive(!isOrig, pool_.originalLead());

    char b[200];
    std::snprintf(b, sizeof(b), "swapped into %s (%s%s, %zu weapons)", leadName(modelOf(body)),
                  isOrig ? "the game's own" : "partner's body", seat.valid() ? ", kept seat" : "", lo.weapons.size());
    note_ = b;
    ctrl_.onSwitched(newLead, isOrig, nowMs());
    return me;
}

bool Body::recoverFromPerschar(Lead savedLead, uint32_t nowMs) {
    const Entity me = PLAYER::PLAYER_PED_ID();
    if (!me.valid() || !ENTITY::DOES_ENTITY_EXIST(me)) return false;
    const Entity orig = findPerscharPed(savedLead);
    if (!orig.valid()) {
        note_ = "PERSCHAR story lead not found yet";
        return false;
    }
    const Lead origLead = leadOfModel(modelOf(orig));
    pool_.rebindOriginal(toKey(orig), origLead != Lead::None ? origLead : savedLead);
    if (orig == me) {
        unpark(orig);
        persistActive(false, Lead::None);
        pool_.clearSession();
        note_ = "story lead already active (unparked)";
        return true;
    }
    if (!switchToLead(pool_.originalLead(), true, nowMs)) return false;
    persistActive(false, Lead::None);
    pool_.clearSession();
    note_ = std::string("recovered story lead ") + leadName(modelOf(orig)) + " after reload";
    return true;
}

void Body::tick(uint32_t nowMs, const Hooks& hooks) {
    prunePool();
    const BodyContext ctx = readContext(nowMs, hooks);
    ctrl_.tick(ctx);

    std::vector<BodyAction> acts;
    acts.swap(ctrl_.actions());
    auto emitSay = [&](const std::string& text, bool popup, int tone) {
        if (hooks.say) hooks.say(hooks.ctx, text, popup, tone);
        else logLine(("LuzLink: body: " + text).c_str());
    };

    for (const auto& a : acts) {
        switch (a.kind) {
        case BodyAction::Kind::EmergencyUnpark: {
            unpark(activeLocalPed());
            logLine("LuzLink: body: emergency unpark on active player ped (respawn/game switch guard)");
            break;
        }
        case BodyAction::Kind::BackupSave: {
            backupOk_ = savesBackup(a.reason.c_str()) != 0;
            logLine(backupOk_ ? "LuzLink: body: backed up saves before first transformation (before-luzlink-body)"
                              : "LuzLink: body: automatic save backup skipped (no save folder found)");
            break;
        }
        case BodyAction::Kind::SwapWithPuppet: {
            if (!hooks.releasePuppet || !hooks.takePuppet) {
                ctrl_.onSwitchFailed(nowMs);
                break;
            }
            const Entity body = hooks.releasePuppet(hooks.ctx);
            const Entity old = swapInto(body);
            if (old.valid()) {
                hooks.takePuppet(hooks.ctx, old, pool_.isOriginal(toKey(old)));
                logLine(("LuzLink: body: " + note_ + "; old body handed to puppet").c_str());
            } else {
                hooks.takePuppet(hooks.ctx, body, pool_.isOriginal(toKey(body)));
                ctrl_.onSwitchFailed(nowMs);
                logLine(("LuzLink: body: swap failed, will retry: " + note_).c_str());
            }
            break;
        }
        case BodyAction::Kind::SwitchTo: {
            const bool toOrig = pool_.hasOriginal() && pool_.originalLead() == a.lead;
            if (switchToLead(a.lead, toOrig, nowMs)) {
                ctrl_.onSwitched(a.lead, toOrig, nowMs);
                logLine(("LuzLink: body: " + note_).c_str());
                if (a.aloneRevert) {
                    emitSay((germanUi() ? "Du bist " : "you are ") + std::string(leadText(a.lead, germanUi())) +
                                (germanUi() ? " (im Koop wechselt ihr nur gemeinsam: Charakter tauschen)"
                                            : " (in co-op you only swap together)"),
                            true, 2);
                } else {
                    emitSay((germanUi() ? "Du bist " : "you are ") + std::string(leadText(a.lead, germanUi())), true,
                            1);
                }
            } else if (switchPending_) {
                ctrl_.onSwitchPending();
            } else {
                ctrl_.onSwitchFailed(nowMs);
                logLine(("LuzLink: body: could not switch yet: " + note_).c_str());
            }
            break;
        }
        case BodyAction::Kind::RestoreOriginal: {
            const Lead origLead = pool_.originalLead();
            if (switchToLead(origLead, true, nowMs)) {
                ctrl_.onRestored(nowMs, true);
                persistActive(false, Lead::None);
                pool_.clearSession();
                logLine(("LuzLink: body: restored original lead: " + note_).c_str());
                emitSay(germanUi() ? "Original-Figur wiederhergestellt" : "original lead restored", true, 1);
            } else if (switchPending_) {
                ctrl_.onSwitchPending();
            } else {
                ctrl_.onSwitchFailed(nowMs);
                logLine(("LuzLink: body: restore delayed: " + note_).c_str());
            }
            break;
        }
        case BodyAction::Kind::RecoverPerschar: {
            const bool ok = recoverFromPerschar(a.lead, nowMs);
            ctrl_.onRecovered(ok, nowMs, ok);
            if (ok) {
                logLine(("LuzLink: body: " + note_).c_str());
                emitSay(germanUi() ? "Story-Figur nach Neuladen wiederhergestellt"
                                   : "story lead recovered after reload",
                        true, 1);
            } else {
                logLine(("LuzLink: body: recovery waiting: " + note_).c_str());
            }
            break;
        }
        case BodyAction::Kind::Warn: {
            logLine(("LuzLink: body: warning: " + a.reason).c_str());
            if (a.reason == "autosave while transformed") {
                emitSay(germanUi() ? "Hinweis: Autosave lief während LuzLink-Figur (Backup liegt in mods\\Luz\\saves)"
                                   : "note: autosave ran while in LuzLink body (backup in mods\\Luz\\saves)",
                        true, 2);
            }
            break;
        }
        }
    }

    // A new body asked for and no longer wanted (the roles settled another way).
    if (ctrl_.phase() != BodyPhase::Transforming && ctrl_.phase() != BodyPhase::Restoring) leadSpawn_.cancel();

    // Drain incremental weapon/ammo transfer queue without stalling frames.
    stepWeaponQueue();
}

bool Body::owns(Entity e) const { return pool_.owns(toKey(e)); }

Entity Body::original() const { return fromKey(pool_.original()); }

bool Body::changed() const {
    const Entity me = PLAYER::PLAYER_PED_ID();
    return pool_.isTransformed(toKey(me));
}

Body::Info Body::info() const {
    Info i;
    i.phase = ctrl_.phase();
    i.originalLead = pool_.originalLead();
    const Entity me = PLAYER::PLAYER_PED_ID();
    i.activeLead = me.valid() && ENTITY::DOES_ENTITY_EXIST(me) ? leadOfModel(modelOf(me)) : Lead::None;
    i.transformed = pool_.isTransformed(toKey(me));
    i.backedUp = ctrl_.backedUp();
    i.backupOk = backupOk_;
    i.blocked = ctrl_.lastBlock();
    i.weaponsQueued = ctrl_.weaponQueue().remaining();
    i.weaponsTotal = ctrl_.weaponQueue().total();
    i.weaponsGranted = ctrl_.weaponQueue().granted();
    i.parkedBodies = pool_.parkedCount();
    i.switches = ctrl_.switches();
    i.recoveries = ctrl_.recoveries();
    i.note = note_;
    return i;
}

}  // namespace luzlink::game
