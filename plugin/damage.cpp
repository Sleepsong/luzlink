#include "damage.h"
#include "luzlink/downed.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "safe_ecs.h"

namespace luzlink::game {
namespace {

// Verified GTA VI 1.0.2.1 native IDs (docs/research/kampf.md).
constexpr uint64_t kIsPedInMeleeCombat = 0xE152AEA6B1DF64D3ull;
constexpr uint64_t kGetMeleeTargetForPed = 0xED6802C6E75C1611ull;
constexpr uint64_t kIsPedPerformingMeleeAction = 0x0667F0282335E6E2ull;
constexpr uint64_t kIsPedBeingStealthKilled = 0x2163A20D79C4DC10ull;
constexpr uint64_t kApplyForceToEntity = 0xCCC0F63B0EA170A2ull;
constexpr uint64_t kGetWeaponTypeGroup = 0xAE6600DA1235EB35ull;
constexpr uint32_t kWeaponGroupMelee = 0xD49321D4u;  // joaat("GROUP_MELEE")
constexpr uint32_t kWeaponUnarmed = 0xA2719263u;

bool germanUi() {
    static const bool de = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_GERMAN;
    return de;
}

int iniInt(const std::wstring& ini, const wchar_t* sec, const wchar_t* key, int def) {
    return static_cast<int>(GetPrivateProfileIntW(sec, key, def, ini.c_str()));
}

void writeIniBool(const std::wstring& ini, const wchar_t* key, bool on) {
    if (!ini.empty()) WritePrivateProfileStringW(L"combat", key, on ? L"1" : L"0", ini.c_str());
}

bool exists(Entity e) { return e.valid() && ENTITY::DOES_ENTITY_EXIST(e); }

Vec3 coordsOf(Entity e) { return fromGame(ENTITY::GET_ENTITY_COORDS(e, FALSE)); }

bool isMeleeWeapon(uint32_t weapon) {
    if (weapon == 0 || weapon == kWeaponUnarmed) return true;
    if (nativeExists(kGetWeaponTypeGroup))
        return static_cast<uint32_t>(WEAPON::GET_WEAPONTYPE_GROUP(weapon)) == kWeaponGroupMelee;
    return false;
}

Vec3 directionImpulse(Vec3 from, Vec3 to, float strength, float up) {
    Vec3 d = to - from;
    d.z = 0.f;
    const float len = length(d);
    if (len > 0.05f) d = d * (strength / len);
    else d = {};
    d.z = up;
    return d;
}

}  // namespace

void DamageController::load(const std::wstring& iniPath) {
    CombatConfig cfg;
    cfg.damageEnabled = iniInt(iniPath, L"combat", L"damage", 1) != 0;
    cfg.friendlyFire = iniInt(iniPath, L"combat", L"friendly_fire", 0) != 0;
    cfg.meleeSync = iniInt(iniPath, L"combat", L"melee", 1) != 0;
    cfg.deathConfirm = iniInt(iniPath, L"combat", L"death_confirm", 1) != 0;
    cfg.wantedHook = iniInt(iniPath, L"combat", L"wanted_hook", 1) != 0;
    cfg.probe = iniInt(iniPath, L"combat", L"damage_probe", 0) != 0;
    sync_.configure(cfg);
    char line[192];
    std::snprintf(line, sizeof(line),
                  "LuzLink: combat (S5.5/S5.6): damage=%d friendly_fire=%d melee=%d death_confirm=%d wanted=%d probe=%d",
                  cfg.damageEnabled ? 1 : 0, cfg.friendlyFire ? 1 : 0, cfg.meleeSync ? 1 : 0,
                  cfg.deathConfirm ? 1 : 0, cfg.wantedHook ? 1 : 0, cfg.probe ? 1 : 0);
    logLine(line);
}

void DamageController::reset(bool host, uint32_t now) {
    hitByMe_.clear();
    sync_.reset(host, now);
    prevMeleeAction_ = false;
    prevStealthKill_ = false;
    localSwingSeq_ = 0;
}

void DamageController::onConnected(bool host, uint32_t now) { sync_.onConnected(host, now); }

void DamageController::setFriendlyFire(bool on, const std::wstring& iniPath, uint32_t now) {
    sync_.setFriendlyFire(on, now);
    writeIniBool(iniPath, L"friendly_fire", on);
}

void DamageController::setDamageEnabled(bool on, const std::wstring& iniPath) {
    CombatConfig cfg = sync_.config();
    cfg.damageEnabled = on;
    sync_.configure(cfg);
    writeIniBool(iniPath, L"damage", on);
}

void DamageController::setMeleeSync(bool on, const std::wstring& iniPath) {
    CombatConfig cfg = sync_.config();
    cfg.meleeSync = on;
    sync_.configure(cfg);
    writeIniBool(iniPath, L"melee", on);
}

DamageController::Info DamageController::info() const {
    Info out;
    out.config = sync_.config();
    out.stats = sync_.stats();
    out.effectiveFriendlyFire = sync_.effectiveFriendlyFire();
    out.hostFriendlyFire = sync_.hostFriendlyFire();
    out.peerInMelee = sync_.hasPeerAimOrMelee() && (sync_.peerAimOrMelee().flags & kMeleeStateInCombat) != 0;
    return out;
}

void DamageController::onPuppetHit(const PuppetHit& hit, Entity puppet, uint32_t now, Entity damager,
                                   bool allowNpcHostile) {
    const bool npcHostile = !hit.byLocalPlayer && allowNpcHostile;
    if ((!hit.byLocalPlayer && !npcHostile) || !sync_.config().damageEnabled) return;
    const Entity me = activeLocalPed();
    if (!exists(me) || !exists(puppet)) return;
    if (npcHostile && (!exists(damager) || PED::IS_PED_A_PLAYER(damager) != FALSE)) return;

    const float rawDmg = (std::isfinite(hit.damage) && hit.damage > 0.f) ? hit.damage : (npcHostile ? 12.f : 15.f);
    const float dmg = npcHostile ? std::clamp(rawDmg, 1.f, 45.f) : rawDmg;
    const Entity attacker = npcHostile ? damager : me;
    const bool melee = isMeleeWeapon(hit.weapon) ||
                       (nativeExists(kIsPedInMeleeCombat) && ecs::canUsePedIntelligence(attacker) &&
                        PED::IS_PED_IN_MELEE_COMBAT(attacker) != FALSE);
    const bool takedown = !npcHostile && nativeExists(kIsPedBeingStealthKilled) &&
                          PED::IS_PED_BEING_STEALTH_KILLED(puppet) != FALSE;
    const Vec3 hitPos = coordsOf(puppet);
    const Vec3 impulse = directionImpulse(coordsOf(attacker), hitPos, melee ? 4.5f : 2.5f, melee ? 1.2f : 0.4f);

    sync_.queueLocalHit(DamageTarget::Partner, 0, hit.weapon, hit.bone, dmg, hitPos, impulse, melee, takedown, now,
                        npcHostile);
    if (sync_.config().probe) {
        char line[224];
        std::snprintf(line, sizeof(line),
                      "LuzLink: combat (S5.6): %s hit on partner puppet dmg=%.1f wep=0x%08X bone=%d melee=%d ff=%d",
                      npcHostile ? "hostile NPC" : "local", dmg, hit.weapon, hit.bone, melee ? 1 : 0,
                      sync_.effectiveFriendlyFire() ? 1 : 0);
        logLine(line);
    }
}

void DamageController::onOwnedPedDied(NetId id, Vec3 pos, Vec3 vel) {
    if (id == 0) return;
    sync_.emitPedKilled(id, 0, 0, pos, vel);
}

void DamageController::onDamageEvent(const DamageEvent& ev, uint32_t now) { sync_.onDamageEvent(ev, now); }

void DamageController::onMeleeEvent(const MeleeEvent& ev, uint32_t now) { sync_.onMeleeEvent(ev, now); }

void DamageController::onAimOrMelee(const AimOrMeleeState& st, uint32_t now) { sync_.onRemoteAimOrMelee(st, now); }

void DamageController::pollLocalMelee(Link& link, const SharedWorld& shared, Entity me, Entity puppet, uint32_t now,
                                      bool recording, Recording* rec) {
    if (!sync_.config().meleeSync) return;
    const bool inMelee = nativeExists(kIsPedInMeleeCombat) && PED::IS_PED_IN_MELEE_COMBAT(me) != FALSE;
    const bool swinging =
        nativeExists(kIsPedPerformingMeleeAction) && PED::IS_PED_PERFORMING_MELEE_ACTION(me, -1, 0) != FALSE;

    Entity targetPed{};
    if (nativeExists(kGetMeleeTargetForPed) && ecs::canUsePedIntelligence(me))
        targetPed = PED::GET_MELEE_TARGET_FOR_PED(me);
    const bool stealthKill = exists(targetPed) && nativeExists(kIsPedBeingStealthKilled) &&
                             PED::IS_PED_BEING_STEALTH_KILLED(targetPed) != FALSE;

    DamageTarget tgt = DamageTarget::None;
    NetId tgtNetId = 0;
    if (exists(targetPed)) {
        if (exists(puppet) && targetPed == puppet) {
            tgt = DamageTarget::Partner;
        } else if (const NetId nid = shared.idOf(targetPed); nid != 0) {
            tgt = DamageTarget::SharedPed;
            tgtNetId = nid;
        }
    }

    uint32_t curWeapon = static_cast<uint32_t>(WEAPON::GET_SELECTED_PED_WEAPON(me));
    if (curWeapon == 0) curWeapon = kWeaponUnarmed;

    const bool risingAction = (swinging && !prevMeleeAction_) || (stealthKill && !prevStealthKill_);
    prevMeleeAction_ = swinging;
    prevStealthKill_ = stealthKill;

    if (risingAction) {
        ++localSwingSeq_;
        // Verified GTA VI 1.0.2.1 (T05 / richtlinien.md §4): GET_ENTITY_HEADING & SET_ENTITY_HEADING use radians.
        const float headingRad = wrapAngle(ENTITY::GET_ENTITY_HEADING(me));
        Vec3 impulse{};
        if (exists(targetPed)) {
            impulse = directionImpulse(coordsOf(me), coordsOf(targetPed), stealthKill ? 6.f : 4.5f,
                                       stealthKill ? 1.5f : 0.8f);
        } else {
            impulse = {-std::sin(headingRad) * 4.f, std::cos(headingRad) * 4.f, 0.5f};
        }
        const MeleeKind kind = stealthKill ? MeleeKind::Takedown : MeleeKind::Strike;
        if (sync_.queueLocalMelee(kind, tgt, tgtNetId, curWeapon, 0, headingRad, impulse, now) && sync_.config().probe) {
            char line[192];
            std::snprintf(line, sizeof(line),
                          "LuzLink: combat (S5.5): local melee %s tgt=%s netId=%u wep=0x%08X",
                          meleeKindName(kind, false), damageTargetName(tgt), unsigned(tgtNetId), curWeapon);
            logLine(line);
        }
    }

    AimOrMeleeState st;
    st.timeMs = now;
    st.flags = 0;
    if (inMelee || swinging || stealthKill) st.flags |= kMeleeStateInCombat;
    if (swinging) st.flags |= kMeleeStateSwinging;
    if (stealthKill) st.flags |= kMeleeStateStealth;
    st.target = tgt;
    st.targetNetId = tgtNetId;
    st.weapon = curWeapon;
    st.swingSeq = localSwingSeq_;

    AimOrMeleeState sendSt;
    if (sync_.sampleAimOrMelee(st, now, sendSt)) {
        Writer w;
        encode(sendSt, w);
        link.send(w.bytes(), priorityOf(Channel::Combat), kStateKeyAimOrMelee);
        if (recording && rec) {
            AimOrMeleeState recSt = sendSt;
            if (recSt.target == DamageTarget::SharedPed) {
                recSt.target = DamageTarget::None;
                recSt.targetNetId = 0;
            }
            Writer rw;
            encode(recSt, rw);
            rec->messages.push_back({now, rw.bytes()});
        }
    }
}

void DamageController::pollRemotePedHits(const SharedWorld& shared, Entity me, uint32_t now) {
    if (!sync_.config().damageEnabled) return;
    const Vec3 myPos = coordsOf(me);
    const bool inMelee = nativeExists(kIsPedInMeleeCombat) && PED::IS_PED_IN_MELEE_COMBAT(me) != FALSE;
    shared.forEachRemotePed([&](NetId netId, Entity ped, Vec3 pedPos) {
        // All of them: with a limit, whoever came late in the list could be shot dead here and never be hit there.
        if (length(pedPos - myPos) > 200.f) return;
        if (ENTITY::HAS_ENTITY_BEEN_DAMAGED_BY_ENTITY(ped, me, FALSE, FALSE) == FALSE) {
            // Somebody hit may fall only after the hit was told. Without a word of it the owner's lives on, and this body
            // is replaced by a living one. Said again until the owner confirms.
            const auto hit = hitByMe_.find(netId);
            if (hit == hitByMe_.end()) return;
            if (timeDiff(now, hit->second.at) > 15000) {
                hitByMe_.erase(hit);
                return;
            }
            if (PED::IS_PED_DEAD_OR_DYING(ped, TRUE) == FALSE || hit->second.told >= 5 ||
                (hit->second.told && timeDiff(now, hit->second.toldAt) < 700))
                return;
            ++hit->second.told;
            hit->second.toldAt = now;
            sync_.queueLocalHit(DamageTarget::SharedPed, netId, hit->second.weapon, hit->second.bone, 1000.f, pedPos, Vec3{},
                                false, false, now);
            if (hitLogs_ < 60 && ++hitLogs_) {
                char line[96];
                std::snprintf(line, sizeof(line), "LuzLink: combat: ped #%u fell after my hit, telling the owner (%d)",
                              unsigned(netId), int(hit->second.told));
                shareLog(line);
            }
            return;
        }

        alignas(16) uint32_t weaponBuf[4] = {};
        float dmg = ENTITY::_GET_LAST_DAMAGE_DEALT_BY_ENTITY(ped, me, reinterpret_cast<uint64_t>(weaponBuf));
        if (!std::isfinite(dmg) || dmg <= 0.f || dmg > 10000.f) dmg = 20.f;
        // Dead here means dead: less, and the owner's lives on and this one is made anew.
        if (PED::IS_PED_DEAD_OR_DYING(ped, TRUE) != FALSE) dmg = std::max(dmg, 1000.f);
        const uint32_t weapon = weaponBuf[0];

        alignas(16) int32_t boneBuf[4] = {};
        int32_t bone = 0;
        if (PED::GET_PED_LAST_DAMAGE_BONE(ped, reinterpret_cast<uint64_t>(boneBuf))) bone = boneBuf[0];

        ENTITY::CLEAR_ENTITY_LAST_DAMAGE_ENTITY(ped);
        // No CLEAR_PED_LAST_DAMAGE_BONE: in VI that hash is _CLEAR_PED_PATH_PROFILE_OVERRIDE (natives check 2026-12-13).

        hitByMe_[netId] = {now, 0, weapon, bone, 0};
        const bool melee = inMelee || isMeleeWeapon(weapon);
        const bool takedown = nativeExists(kIsPedBeingStealthKilled) && PED::IS_PED_BEING_STEALTH_KILLED(ped) != FALSE;
        const Vec3 impulse = directionImpulse(myPos, pedPos, melee ? 5.f : 3.5f, melee ? 1.2f : 0.6f);
        sync_.queueLocalHit(DamageTarget::SharedPed, netId, weapon, bone, dmg, pedPos, impulse, melee, takedown, now);
        if (sync_.config().probe || (hitLogs_ < 30 && ++hitLogs_)) {
            char line[192];
            std::snprintf(line, sizeof(line),
                          "LuzLink: combat (S5.6): local hit on remote ped #%u dmg=%.1f wep=0x%08X bone=%d",
                          unsigned(netId), dmg, weapon, bone);
            logLine(line);
        }
    });
}

void DamageController::applyPartnerDamage(const PartnerDamageOrder& ord, Entity me, Entity puppet, uint32_t now,
                                          const std::function<bool(uint32_t)>& onLethalPartnerHit) {
    if (!exists(me) || PED::IS_PED_DEAD_OR_DYING(me, TRUE) != FALSE) return;
    const int curHp = ENTITY::GET_ENTITY_HEALTH(me);
    const int maxHp = std::max(100, ENTITY::GET_ENTITY_MAX_HEALTH(me, FALSE));
    const int downThresh = downedHpThreshold(maxHp);
    ArmourZones zones = readArmourZones(me);
    const auto res = applyDamageToVitals(curHp, zones, ord.rawDamage, ord.bone, ord.headshot,
                                         sync_.config().headshotPartnerMult);
    if (res.usedZone >= 0) applyArmourZones(me, zones);
    int finalHp = res.newHp;
    // S5.8 handoff: intercept lethal partner damage before 0 HP so DownedController enters Bleedout instead of Wasted.
    if ((res.lethal || finalHp <= downThresh) && onLethalPartnerHit && onLethalPartnerHit(now)) {
        finalHp = std::max(downThresh, finalHp);
    }
    if (finalHp != curHp) {
        const Entity instigator = exists(puppet) ? puppet : Entity{};
        ENTITY::SET_ENTITY_HEALTH(me, finalHp, instigator, FALSE, FALSE);
    }
    if ((ord.melee || ord.takedown) && nativeExists(kApplyForceToEntity) && length(ord.impulse) > 0.1f) {
        const float cap = ord.takedown ? 7.f : 4.5f;
        const float mag = length(ord.impulse);
        const Vec3 clamped = mag > cap ? ord.impulse * (cap / mag) : ord.impulse;
        ENTITY::APPLY_FORCE_TO_ENTITY(me, 1, toGame(clamped), Vector3{}, 0, FALSE, FALSE, TRUE, FALSE, TRUE);
    }
    if (sync_.config().probe) {
        char line[192];
        std::snprintf(line, sizeof(line),
                      "LuzLink: combat (S5.6/S5.9): applied partner hit #%u eff=%.1f arm=%.1f(z%d) hp=%d->%d lethal=%d",
                      ord.hitId, res.effectiveDamage, res.armourAbsorbed, res.usedZone, curHp, res.newHp,
                      res.lethal ? 1 : 0);
        logLine(line);
    }
}

void DamageController::applyMeleeOrder(const MeleeApplyOrder& ord, SharedWorld& shared, Entity me, Entity puppet) {
    if (exists(puppet)) {
        // Verified GTA VI 1.0.2.1 (T05 / richtlinien.md §4): SET_ENTITY_HEADING takes radians.
        ENTITY::SET_ENTITY_HEADING(puppet, wrapAngle(ord.heading));
    }
    if (ord.target == DamageTarget::SharedPed && ord.targetNetId != 0) {
        shared.applyMeleeImpulseOnPed(ord.targetNetId, ord.impulse, ord.kind == MeleeKind::Takedown);
    } else if (ord.target == DamageTarget::Partner && sync_.effectiveFriendlyFire() && exists(me) &&
               nativeExists(kApplyForceToEntity) && length(ord.impulse) > 0.1f) {
        const float cap = ord.kind == MeleeKind::Takedown ? 6.f : 4.f;
        const float mag = length(ord.impulse);
        const Vec3 clamped = mag > cap ? ord.impulse * (cap / mag) : ord.impulse;
        ENTITY::APPLY_FORCE_TO_ENTITY(me, 1, toGame(clamped), Vector3{}, 0, FALSE, FALSE, TRUE, FALSE, TRUE);
    }
}

void DamageController::tick(Link& link, SharedWorld& shared, uint32_t now, Entity puppet, bool suspended,
                            bool recording, Recording* rec, const NotifyFn& notify, const CrimeFn& reportCrime,
                            const std::function<bool(uint32_t)>& onLethalPartnerHit) {
    const Entity me = activeLocalPed();
    if (!exists(me)) return;

    if (!suspended) {
        pollLocalMelee(link, shared, me, puppet, now, recording, rec);
        pollRemotePedHits(shared, me, now);
    }

    auto flushOutgoing = [&](const CombatDrain& d) {
        for (const auto& ev : d.outgoingDamage) link.post(encodeEvent(ev));
        for (const auto& meEv : d.outgoingMelee) link.post(encodeEvent(meEv));
    };

    const CombatDrain drain = sync_.tick(now);
    flushOutgoing(drain);

    if (drain.friendlyFireChanged && notify) {
        const bool on = drain.effectiveFriendlyFire;
        notify(germanUi() ? (on ? "Friendly Fire: an (Mitspieler kann getroffen werden)"
                                : "Friendly Fire: aus (Mitspieler geschützt)")
                          : (on ? "Friendly fire: on (partner can take damage)"
                                : "Friendly fire: off (partner protected)"),
               true, on ? 2 : 0);
    }

    if (suspended) return;

    for (const auto& ord : drain.partnerDamage) applyPartnerDamage(ord, me, puppet, now, onLethalPartnerHit);

    bool emittedKill = false;
    for (const auto& ord : drain.entityDamage) {
        if (ord.target != DamageTarget::SharedPed) continue;
        bool killed = false;
        Vec3 pos{};
        bool isCop = false;
        if (shared.applyRemotePedDamage(ord.netId, ord.effectiveDamage, ord.weapon, ord.bone, ord.impulse, puppet,
                                        killed, pos, isCop)) {
            if (partnerHitLogs_ < 30) {
                ++partnerHitLogs_;
                char line[128];
                std::snprintf(line, sizeof(line), "LuzLink: combat: the partner hit ped #%u for %.0f%s", unsigned(ord.netId),
                              ord.effectiveDamage, killed ? ", dead" : "");
                logLine(line);
            }
            if (killed) {
                sync_.emitPedKilled(ord.netId, ord.weapon, ord.bone, pos, ord.impulse);
                emittedKill = true;
            }
            if (sync_.config().wantedHook && reportCrime) reportCrime(isCop ? 2 : 1, pos, now);
        }
    }
    if (emittedKill) flushOutgoing(sync_.tick(now));

    for (const auto& k : drain.pedKills) {
        shared.applyPedKilledConfirmation(k.netId, k.deathPos, k.impulse);
        if (sync_.config().probe) {
            char line[128];
            std::snprintf(line, sizeof(line), "LuzLink: combat (S5.7): applied remote Killed confirmation on ped #%u",
                          unsigned(k.netId));
            logLine(line);
        }
    }

    for (const auto& ord : drain.meleeOrders) applyMeleeOrder(ord, shared, me, puppet);
}

}  // namespace luzlink::game
