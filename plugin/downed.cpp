#include "downed.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>

#include "safe_ecs.h"

namespace luzlink::game {
namespace {

// Verified GTA VI 1.0.2.1 native IDs (docs/research/niederschlag.md).
constexpr uint64_t kSetPedDiesWhenInjured = 0x3AF3ADE13DC2D490ull;
constexpr uint64_t kSetPlayerControl = 0xD9EE36D7A7D55161ull;
constexpr uint64_t kDisablePlayerFiring = 0x2A060376D68F6D60ull;
constexpr uint64_t kSetPlayerInvincible = 0x7FB384F8DD8F14DFull;
constexpr uint64_t kTaskCower = 0x716F71EAC14E0161ull;
constexpr uint64_t kFreezeEntityPosition = 0x294E68AB82610485ull;
constexpr uint64_t kResurrectPed = 0x74639FCA8E43717Cull;
constexpr uint64_t kSetTimeScale = 0xAF7AB7A9697D509Full;
constexpr uint64_t kResetTimeScaleEffects = 0xE682DACD61620579ull;
constexpr int kSpcLeaveCameraControlOn = 256;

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

}  // namespace

void DownedController::load(const std::wstring& iniPath) {
    DownedConfig cfg;
    cfg.enabled = iniInt(iniPath, L"combat", L"downed", 1) != 0;
    cfg.bleedoutMs = static_cast<uint32_t>(std::clamp(iniInt(iniPath, L"combat", L"bleedout_s", 30), 10, 90)) * 1000u;
    cfg.reviveHoldMs = static_cast<uint32_t>(std::clamp(iniInt(iniPath, L"combat", L"revive_ms", 2000), 500, 5000));
    cfg.skyCamRespawn = iniInt(iniPath, L"combat", L"skycam_respawn", 1) != 0;
    cfg.reloadSync = iniInt(iniPath, L"combat", L"reload_sync", 1) != 0;
    cfg.noWheelSlowmo = iniInt(iniPath, L"combat", L"no_wheel_slowmo", 1) != 0;
    cfg.probe = iniInt(iniPath, L"combat", L"downed_probe", 0) != 0;
    sync_.configure(cfg);
    // Hot-reload safety: guarantee player controls are never left locked across Insert reloads.
    restoreAllPlayerGuards();
    char line[224];
    std::snprintf(line, sizeof(line),
                  "LuzLink: downed (S5.8) & reload (S5.10): downed=%d bleedout=%us revive=%ums skycam=%d "
                  "reload_sync=%d no_wheel_slowmo=%d probe=%d",
                  cfg.enabled ? 1 : 0, cfg.bleedoutMs / 1000u, cfg.reviveHoldMs, cfg.skyCamRespawn ? 1 : 0,
                  cfg.reloadSync ? 1 : 0, cfg.noWheelSlowmo ? 1 : 0, cfg.probe ? 1 : 0);
    logLine(line);
}

void DownedController::quietPolice(bool meDown, bool peerDown, Entity me, Entity puppet) {
    constexpr uint64_t kPoliceIgnorePlayer = 0x3CDC5451252F7504ull, kLawIgnorePed = 0x3C5C1656AED113D2ull;
    if (ignoredMe_.valid() && (!meDown || ignoredMe_ != me)) {
        if (exists(ignoredMe_) && nativeExists(kPoliceIgnorePlayer)) PLAYER::SET_POLICE_IGNORE_PLAYER(ignoredMe_, FALSE);
        ignoredMe_ = {};
    }
    if (ignoredPuppet_.valid() && (!peerDown || ignoredPuppet_ != puppet)) {
        if (exists(ignoredPuppet_) && nativeExists(kLawIgnorePed)) LAW::_SET_LAW_IGNORE_PED(ignoredPuppet_, FALSE);
        ignoredPuppet_ = {};
    }
    if (meDown && !ignoredMe_.valid() && exists(me) && nativeExists(kPoliceIgnorePlayer)) {
        PLAYER::SET_POLICE_IGNORE_PLAYER(me, TRUE);
        ignoredMe_ = me;
        shareLog("LuzLink: downed: police leave this player alone");
    }
    if (peerDown && !ignoredPuppet_.valid() && exists(puppet) && nativeExists(kLawIgnorePed)) {
        LAW::_SET_LAW_IGNORE_PED(puppet, TRUE);
        ignoredPuppet_ = puppet;
    }
}

void DownedController::restoreAllPlayerGuards() {
    quietPolice(false, false, {}, {});
    const Entity me = activeLocalPed();
    const int pid = activeLocalPlayerId();
    if (downLocksActive_ || graceInvincible_) {
        if (exists(me)) {
            if (nativeExists(kFreezeEntityPosition)) ENTITY::FREEZE_ENTITY_POSITION(me, FALSE);
            ENTITY::SET_ENTITY_INVINCIBLE(me, FALSE);
        }
        if (nativeExists(kSetPlayerInvincible)) PLAYER::SET_PLAYER_INVINCIBLE(pid, FALSE);
        if (downLocksActive_ && nativeExists(kSetPlayerControl)) PLAYER::SET_PLAYER_CONTROL(pid, TRUE, 0);
        downLocksActive_ = false;
        graceInvincible_ = false;
    }
    if (injGuardActive_) {
        if (exists(me) && nativeExists(kSetPedDiesWhenInjured)) PED::SET_PED_DIES_WHEN_INJURED(me, TRUE);
        injGuardActive_ = false;
    }
    waitingSkyLand_ = false;
    nextLocalCowerAt_ = 0;
    nextPeerCowerAt_ = 0;
}

void DownedController::reset(bool host, uint32_t now) {
    restoreAllPlayerGuards();
    sync_.reset(host, now);
}

void DownedController::onDisconnect(uint32_t now) {
    sync_.cancelOnDisconnect(now);
    restoreAllPlayerGuards();
}

void DownedController::setEnabled(bool on, const std::wstring& iniPath, uint32_t now) {
    DownedConfig cfg = sync_.config();
    cfg.enabled = on;
    sync_.configure(cfg);
    writeIniBool(iniPath, L"downed", on);
    if (!on) {
        sync_.cancelOnDisconnect(now);
        restoreAllPlayerGuards();
    }
}

void DownedController::setNoWheelSlowmo(bool on, const std::wstring& iniPath) {
    DownedConfig cfg = sync_.config();
    cfg.noWheelSlowmo = on;
    sync_.configure(cfg);
    writeIniBool(iniPath, L"no_wheel_slowmo", on);
}

void DownedController::setReloadSync(bool on, const std::wstring& iniPath) {
    DownedConfig cfg = sync_.config();
    cfg.reloadSync = on;
    sync_.configure(cfg);
    writeIniBool(iniPath, L"reload_sync", on);
}

bool DownedController::triggerLocalDownFromDamage(uint32_t now, bool byPartner) {
    const Entity me = activeLocalPed();
    if (!exists(me) || !sync_.config().enabled) return false;
    const Vec3 pos = fromGame(ENTITY::GET_ENTITY_COORDS(me, FALSE));
    const bool inVeh = PED::IS_PED_IN_ANY_VEHICLE(me, FALSE, FALSE, FALSE) != FALSE;
    return sync_.triggerLocalDown(pos, now, false, byPartner, inVeh);
}

void DownedController::onEvent(const DownedEvent& ev, uint32_t now) {
    sync_.onEvent(ev, now);
    if (sync_.config().probe) {
        char line[160];
        std::snprintf(line, sizeof(line), "LuzLink: downed (S5.8): rx %s seq=%u bleed=%ums hp=%u%%",
                      downedOpName(ev.op), ev.seq, ev.bleedoutMs, unsigned(ev.reviveHpPct));
        logLine(line);
    }
}

DownedController::Info DownedController::info() const {
    Info out;
    out.config = sync_.config();
    out.stats = sync_.stats();
    out.localPhase = sync_.localPhase();
    out.peerPhase = sync_.peerPhase();
    out.localBleedoutLeftMs = sync_.localBleedoutLeftMs();
    out.peerBleedoutLeftMs = sync_.peerBleedoutLeftMs();
    out.localGiveUpProgress = sync_.localGiveUpProgress();
    out.localReviveProgress = sync_.localReviveProgress();
    out.localRevivingPeer = sync_.localRevivingPeer();
    out.peerNearRevivable = sync_.peerNearRevivable();
    return out;
}

void DownedController::executeAction(const DownedAction& act, Entity me, uint32_t now, bool havePeerPos, Vec3 peerPos,
                                     const SkyRespawnFn& triggerSkyRespawn) {
    const int pid = activeLocalPlayerId();
    const int maxHp = std::max(100, ENTITY::GET_ENTITY_MAX_HEALTH(me, FALSE));
    const int thresh = downedHpThreshold(maxHp);

    switch (act.kind) {
    case DownedActionKind::EnterDowned:
        if (PED::IS_PED_IN_ANY_VEHICLE(me, FALSE, FALSE, FALSE)) {
            const Entity veh = PED::GET_VEHICLE_PED_IS_USING(me, FALSE);
            if (exists(veh)) TASK::TASK_LEAVE_VEHICLE(me, veh, 16, Entity{}, 0, 0);
        }
        ENTITY::SET_ENTITY_HEALTH(me, thresh, Entity{}, FALSE, FALSE);
        ENTITY::SET_ENTITY_INVINCIBLE(me, TRUE);
        if (nativeExists(kSetPlayerInvincible)) PLAYER::SET_PLAYER_INVINCIBLE(pid, TRUE);
        if (nativeExists(kSetPlayerControl)) PLAYER::SET_PLAYER_CONTROL(pid, FALSE, kSpcLeaveCameraControlOn);
        if (nativeExists(kFreezeEntityPosition)) ENTITY::FREEZE_ENTITY_POSITION(me, TRUE);
        if (nativeExists(kTaskCower)) TASK::TASK_COWER(me, 2500, Entity{}, 0);
        downLocksActive_ = true;
        nextLocalCowerAt_ = now + 1200;
        if (sync_.config().probe) logLine("LuzLink: downed (S5.8): entered local Downed state (F6 pre-Wasted clamp)");
        break;

    case DownedActionKind::StandUpRevived: {
        const int targetHp = std::clamp(maxHp * static_cast<int>(act.hpPct) / 100, thresh + 10, maxHp);
        if (nativeExists(kFreezeEntityPosition)) ENTITY::FREEZE_ENTITY_POSITION(me, FALSE);
        if (nativeExists(kSetPlayerControl)) PLAYER::SET_PLAYER_CONTROL(pid, TRUE, 0);
        TASK::CLEAR_PED_TASKS(me, FALSE, FALSE);
        ENTITY::SET_ENTITY_HEALTH(me, targetHp, Entity{}, FALSE, FALSE);
        ENTITY::SET_ENTITY_INVINCIBLE(me, TRUE);
        if (nativeExists(kSetPlayerInvincible)) PLAYER::SET_PLAYER_INVINCIBLE(pid, TRUE);
        downLocksActive_ = false;
        graceInvincible_ = true;
        if (sync_.config().probe) {
            char line[128];
            std::snprintf(line, sizeof(line), "LuzLink: downed (S5.8): revived -> HP %d/%d (grace %ums)", targetHp,
                          maxHp, sync_.config().graceMs);
            logLine(line);
        }
        break;
    }

    case DownedActionKind::CoopRespawn: {
        if (ENTITY::IS_ENTITY_DEAD(me) && nativeExists(kResurrectPed)) PED::RESURRECT_PED(me);
        if (nativeExists(kFreezeEntityPosition)) ENTITY::FREEZE_ENTITY_POSITION(me, FALSE);
        if (nativeExists(kSetPlayerControl)) PLAYER::SET_PLAYER_CONTROL(pid, TRUE, 0);
        TASK::CLEAR_PED_TASKS_IMMEDIATELY(me, FALSE, FALSE);
        const int fullHp = std::clamp(maxHp * static_cast<int>(act.hpPct) / 100, thresh + 20, maxHp);
        ENTITY::SET_ENTITY_HEALTH(me, fullHp, Entity{}, FALSE, FALSE);
        ENTITY::SET_ENTITY_INVINCIBLE(me, TRUE);
        if (nativeExists(kSetPlayerInvincible)) PLAYER::SET_PLAYER_INVINCIBLE(pid, TRUE);
        downLocksActive_ = false;
        graceInvincible_ = true;

        bool startedSky = false;
        if (act.useSkyCam && !act.bothDown && havePeerPos && triggerSkyRespawn) startedSky = triggerSkyRespawn();
        if (startedSky) {
            waitingSkyLand_ = true;
        } else {
            if (!act.bothDown && havePeerPos) {
                const Vec3 beside = peerPos + Vec3{2.5f, 0.f, 0.25f};
                ENTITY::SET_ENTITY_COORDS_NO_OFFSET(me, toGame(beside), FALSE, FALSE, FALSE, -1.f);
            }
            sync_.onRespawnCompleted(now);
        }
        if (sync_.config().probe) {
            char line[160];
            std::snprintf(line, sizeof(line), "LuzLink: downed (S5.8): co-op respawn (both=%d skycam=%d hp=%d)",
                          act.bothDown ? 1 : 0, startedSky ? 1 : 0, fullHp);
            logLine(line);
        }
        break;
    }

    case DownedActionKind::EndGrace:
        ENTITY::SET_ENTITY_INVINCIBLE(me, FALSE);
        if (nativeExists(kSetPlayerInvincible)) PLAYER::SET_PLAYER_INVINCIBLE(pid, FALSE);
        graceInvincible_ = false;
        break;

    case DownedActionKind::RestoreControlAbort:
        restoreAllPlayerGuards();
        break;

    default: break;
    }
}

void DownedController::tick(Link& link, uint32_t now, bool connected, bool suspended, bool giveUpHeld, bool reviveHeld,
                            bool havePeerPos, Vec3 peerPos, Entity puppet, bool skyActive, const NotifyFn& notify,
                            const SkyRespawnFn& triggerSkyRespawn) {
    const Entity me = activeLocalPed();
    if (!exists(me)) return;

    if (!connected) {
        if (downLocksActive_ || graceInvincible_ || injGuardActive_) restoreAllPlayerGuards();
        return;
    }

    // S5.10: Neutralize single-player weapon-wheel slow-motion while in a live co-op session.
    // Verified in docs/research/niederschlag.md: SET_TIME_SCALE computes vminss across 6 slots, so
    // _RESET_TIME_SCALE_EFFECTS (0xE682DACD61620579) is called when Tab/LB is held to prevent slow-mo drift.
    if (!suspended && sync_.config().noWheelSlowmo) {
        const bool wheelHeld = (GetAsyncKeyState(VK_TAB) & 0x8000) != 0;
        if (wheelHeld) {
            if (nativeExists(kResetTimeScaleEffects)) MISC::_RESET_TIME_SCALE_EFFECTS();
            if (nativeExists(kSetTimeScale)) MISC::SET_TIME_SCALE(1.0f);
        }
    }

    const Vec3 myPos = fromGame(ENTITY::GET_ENTITY_COORDS(me, FALSE));
    const float distToPeerM = havePeerPos ? length(peerPos - myPos) : -1.f;

    if (sync_.config().enabled && !suspended) {
        if (!injGuardActive_ && nativeExists(kSetPedDiesWhenInjured)) {
            PED::SET_PED_DIES_WHEN_INJURED(me, FALSE);
            injGuardActive_ = true;
        }

        const int maxHp = std::max(100, ENTITY::GET_ENTITY_MAX_HEALTH(me, FALSE));
        const int thresh = downedHpThreshold(maxHp);
        const int hp = ENTITY::GET_ENTITY_HEALTH(me);
        const bool engineDead =
            ENTITY::IS_ENTITY_DEAD(me) != FALSE || PED::IS_PED_DEAD_OR_DYING(me, TRUE) != FALSE;

        if (sync_.localPhase() == DownedPhase::Alive) {
            const bool inVeh = PED::IS_PED_IN_ANY_VEHICLE(me, FALSE, FALSE, FALSE) != FALSE;
            if (engineDead) {
                // Under fire from several officers the last hit takes more than is left between two looks. On foot that is
                // no reason to be moved across the map to the partner: lie down here and wait to be helped up.
                if (!inVeh && sync_.peerPhase() == DownedPhase::Alive && nativeExists(kResurrectPed)) {
                    PED::RESURRECT_PED(me);
                    ENTITY::SET_ENTITY_HEALTH(me, thresh, Entity{}, FALSE, FALSE);
                    ENTITY::SET_ENTITY_INVINCIBLE(me, TRUE);
                }
                const bool stillDead = ENTITY::IS_ENTITY_DEAD(me) != FALSE || PED::IS_PED_DEAD_OR_DYING(me, TRUE) != FALSE;
                shareLog(stillDead ? "LuzLink: downed: killed outright, back beside the partner"
                                   : "LuzLink: downed: killed outright, lying down here instead");
                sync_.triggerLocalDown(myPos, now, stillDead, false, inVeh);
            } else if (hp <= thresh) {
                // F6 pre-Wasted clamp: grab invincibility immediately on the same tick before draining.
                ENTITY::SET_ENTITY_HEALTH(me, thresh, Entity{}, FALSE, FALSE);
                ENTITY::SET_ENTITY_INVINCIBLE(me, TRUE);
                sync_.triggerLocalDown(myPos, now, false, false, inVeh);
            }
        } else if (sync_.localPhase() == DownedPhase::Downed || sync_.localPhase() == DownedPhase::BeingRevived) {
            if (hp != thresh) ENTITY::SET_ENTITY_HEALTH(me, thresh, Entity{}, FALSE, FALSE);
            ENTITY::SET_ENTITY_INVINCIBLE(me, TRUE);
            if (nativeExists(kDisablePlayerFiring) && ecs::canApplyOutfitCollection(me))
                PLAYER::DISABLE_PLAYER_FIRING(activeLocalPlayerId(), TRUE);
            if (!PED::IS_PED_IN_ANY_VEHICLE(me, FALSE, FALSE, FALSE) && nativeExists(kTaskCower) &&
                (!nextLocalCowerAt_ || timeDiff(now, nextLocalCowerAt_) >= 0)) {
                TASK::TASK_COWER(me, 2500, Entity{}, 0);
                nextLocalCowerAt_ = now + 1200;
            }
        } else if (sync_.localPhase() == DownedPhase::Respawning && waitingSkyLand_ && !skyActive) {
            waitingSkyLand_ = false;
            sync_.onRespawnCompleted(now);
        }

        // Visual downed pose on partner puppet while partner is waiting for revive.
        if ((sync_.peerPhase() == DownedPhase::Downed || sync_.peerPhase() == DownedPhase::BeingRevived) &&
            exists(puppet) && !PED::IS_PED_IN_ANY_VEHICLE(puppet, FALSE, FALSE, FALSE) && nativeExists(kTaskCower) &&
            (!nextPeerCowerAt_ || timeDiff(now, nextPeerCowerAt_) >= 0)) {
            TASK::TASK_COWER(puppet, 2500, Entity{}, 0);
            nextPeerCowerAt_ = now + 1200;
        }
    }

    quietPolice(localDowned(), peerDowned(), activeLocalPed(), puppet);
    const DownedDrain drain = sync_.tick(now, giveUpHeld, reviveHeld, distToPeerM, myPos);
    for (const auto& ev : drain.outgoing) link.post(encodeEvent(ev));
    if (notify && (!drain.noticeEn.empty() || !drain.noticeDe.empty())) {
        notify(germanUi() ? drain.noticeDe : drain.noticeEn, true, drain.noticeTone);
    }
    for (const auto& act : drain.actions) {
        executeAction(act, me, now, havePeerPos, peerPos, triggerSkyRespawn);
    }
}

}  // namespace luzlink::game
