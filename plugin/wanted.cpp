#include "wanted.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "luzlink/interp.h"

namespace luzlink::game {
namespace {

// Verified GTA VI 1.0.2.1 native IDs (docs/research/fahndung.md).
constexpr uint64_t kGetPlayerWantedLevel = 0xF6740262543ACD06ull;
constexpr uint64_t kRaisePlayerWantedLevel = 0x88C97E5E37D82C5Full;
constexpr uint64_t kClearPlayerWantedLevel = 0x6D738559B1B46693ull;
constexpr uint64_t kSetCreateRandomCops = 0xFDB2AC92EFD1974Dull;
constexpr uint64_t kGetWantedIncidentForPed = 0xC6083B9EAAA46238ull;
constexpr uint64_t kIsIncidentValid = 0x2BEDDB95C60D4E45ull;
constexpr uint64_t kSetDispatchCopsForPlayer = 0x7042B9CCAD69C9ECull;      // arg0 = incidentId!
constexpr uint64_t kSetIncidentDispatchEnabled = 0x37C62CA51CFFFBFFull;    // arg0 = incidentId!
constexpr uint64_t kGetIsPedSpottedByLaw = 0xEF280E0ED5DFF234ull;
constexpr uint64_t kAreAnyLawPedsAware = 0xCCDE4ED762A365A5ull;
constexpr uint64_t kGetWantedLastKnownPos = 0x0AD17D3FEACC4526ull;
constexpr uint64_t kSetIncidentLastSeenCoords = 0xF851225DB2846A9Dull;
constexpr uint64_t kGetPedRelationshipGroup = 0x9D26A0FB82422FB7ull;
constexpr uint64_t kSetPedRelationshipGroup = 0x7D62226D37F58B53ull;

bool exists(Entity e) { return e.valid() && ENTITY::DOES_ENTITY_EXIST(e); }

int iniInt(const std::wstring& ini, const wchar_t* sec, const wchar_t* key, int def) {
    return static_cast<int>(GetPrivateProfileIntW(sec, key, def, ini.c_str()));
}

void writeIniInt(const std::wstring& ini, const wchar_t* key, int val) {
    if (!ini.empty()) WritePrivateProfileStringW(L"world", key, std::to_wstring(val).c_str(), ini.c_str());
}

}  // namespace

void WantedController::load(const std::wstring& iniPath) {
    const int modeInt = std::clamp(iniInt(iniPath, L"world", L"wanted_mode", 1), 0, 2);
    cfg_.mode = static_cast<WantedMode>(modeInt);
    cfg_.radiusM = static_cast<float>(
        std::clamp(iniInt(iniPath, L"world", L"wanted_radius", static_cast<int>(kDefaultWantedRadiusM)),
                   static_cast<int>(kMinWantedRadiusM), static_cast<int>(kMaxWantedRadiusM)));
    cfg_.shareCops = iniInt(iniPath, L"world", L"wanted_cops", 1) != 0;
    cfg_.targetPeer = iniInt(iniPath, L"world", L"wanted_target_peer", 1) != 0;
    cfg_.probe = iniInt(iniPath, L"world", L"wanted_probe", 0) != 0;

    char line[192];
    std::snprintf(line, sizeof(line),
                  "LuzLink: wanted (S3.4): mode=%s radius=%.0fm cops=%d target_peer=%d probe=%d",
                  wantedModeName(cfg_.mode, false), cfg_.radiusM, cfg_.shareCops ? 1 : 0,
                  cfg_.targetPeer ? 1 : 0, cfg_.probe ? 1 : 0);
    logLine(line);
}

void WantedController::setMode(WantedMode mode, const std::wstring& iniPath) {
    cfg_.mode = mode;
    writeIniInt(iniPath, L"wanted_mode", static_cast<int>(mode));
    if (mode == WantedMode::Off) {
        restoreDispatch();
        restorePuppetGroup();
        shareCops_ = false;
    }
}

void WantedController::setRadius(float radiusM, const std::wstring& iniPath) {
    cfg_.radiusM = std::clamp(radiusM, kMinWantedRadiusM, kMaxWantedRadiusM);
    writeIniInt(iniPath, L"wanted_radius", static_cast<int>(std::lround(cfg_.radiusM)));
}

void WantedController::setShareCops(bool on, const std::wstring& iniPath) {
    cfg_.shareCops = on;
    writeIniInt(iniPath, L"wanted_cops", on ? 1 : 0);
    if (!on) shareCops_ = false;
}

void WantedController::setTargetPeer(bool on, const std::wstring& iniPath) {
    cfg_.targetPeer = on;
    writeIniInt(iniPath, L"wanted_target_peer", on ? 1 : 0);
    if (!on) restorePuppetGroup();
}

void WantedController::restoreDispatch() {
    if (randomCopsDisabled_) {
        if (nativeExists(kSetCreateRandomCops)) PED::SET_CREATE_RANDOM_COPS(TRUE);
        randomCopsDisabled_ = false;
        if (cfg_.probe) logLine("LuzLink: wanted: restored random cops (TRUE)");
    }
    if (suppressedIncident_ >= 0) {
        const bool valid = !nativeExists(kIsIncidentValid) || MISC::IS_INCIDENT_VALID(suppressedIncident_, FALSE) != FALSE;
        if (valid) {
            if (nativeExists(kSetDispatchCopsForPlayer))
                PLAYER::SET_DISPATCH_COPS_FOR_PLAYER(suppressedIncident_, TRUE);
            if (nativeExists(kSetIncidentDispatchEnabled))
                LAW::_SET_INCIDENT_DISPATCH_ENABLED(suppressedIncident_, TRUE);
            if (cfg_.probe) {
                char line[128];
                std::snprintf(line, sizeof(line), "LuzLink: wanted: restored incident %d dispatch (TRUE)",
                              suppressedIncident_);
                logLine(line);
            }
        }
        suppressedIncident_ = -1;
    }
    lastDispatchCheckAt_ = 0;
}

void WantedController::restorePuppetGroup(Entity fallbackPuppet) {
    if (!puppetTargeted_) return;
    Entity target = exists(targetedPuppet_) ? targetedPuppet_ : fallbackPuppet;
    if (exists(target) && savedPuppetGroup_ != 0 && nativeExists(kSetPedRelationshipGroup)) {
        PED::SET_PED_RELATIONSHIP_GROUP_HASH(target, savedPuppetGroup_);
        if (cfg_.probe) {
            char line[128];
            std::snprintf(line, sizeof(line), "LuzLink: wanted: restored puppet relgroup 0x%08X", savedPuppetGroup_);
            logLine(line);
        }
    }
    puppetTargeted_ = false;
    targetedPuppet_ = {};
    savedPuppetGroup_ = 0;
    appliedPuppetGroup_ = 0;
}

void WantedController::applyDispatchSuppression(Entity me, uint32_t now, bool forceCheck) {
    if (!randomCopsDisabled_) {
        if (nativeExists(kSetCreateRandomCops)) PED::SET_CREATE_RANDOM_COPS(FALSE);
        randomCopsDisabled_ = true;
        if (cfg_.probe) logLine("LuzLink: wanted: suppressed random cops (FALSE)");
    }
    if (!forceCheck && lastDispatchCheckAt_ && timeDiff(now, lastDispatchCheckAt_) < 250) return;
    lastDispatchCheckAt_ = now ? now : 1;
    if (!nativeExists(kGetWantedIncidentForPed)) return;

    const int inc = LAW::_GET_WANTED_INCIDENT_FOR_PED(me, 0, FALSE);
    if (inc < 0) return;
    if (inc == suppressedIncident_) return;
    if (nativeExists(kIsIncidentValid) && !MISC::IS_INCIDENT_VALID(inc, FALSE)) return;

    if (nativeExists(kSetDispatchCopsForPlayer)) PLAYER::SET_DISPATCH_COPS_FOR_PLAYER(inc, FALSE);
    if (nativeExists(kSetIncidentDispatchEnabled)) LAW::_SET_INCIDENT_DISPATCH_ENABLED(inc, FALSE);
    suppressedIncident_ = inc;
    if (cfg_.probe) {
        char line[128];
        std::snprintf(line, sizeof(line), "LuzLink: wanted: suppressed incident %d dispatch (FALSE)", inc);
        logLine(line);
    }
}

void WantedController::applyPuppetTargeting(Entity me, Entity puppet) {
    if (!exists(me) || !exists(puppet)) return;
    if (!nativeExists(kGetPedRelationshipGroup) || !nativeExists(kSetPedRelationshipGroup)) return;

    if (puppetTargeted_ && targetedPuppet_ != puppet) restorePuppetGroup();
    if (!puppetTargeted_) {
        savedPuppetGroup_ = static_cast<uint32_t>(PED::GET_PED_RELATIONSHIP_GROUP_HASH(puppet));
        targetedPuppet_ = puppet;
        puppetTargeted_ = true;
    }

    const uint32_t playerGroup = static_cast<uint32_t>(PED::GET_PED_RELATIONSHIP_GROUP_HASH(me));
    if (playerGroup == 0) return;
    const uint32_t curPuppetGroup = static_cast<uint32_t>(PED::GET_PED_RELATIONSHIP_GROUP_HASH(puppet));
    if (curPuppetGroup != playerGroup) {
        PED::SET_PED_RELATIONSHIP_GROUP_HASH(puppet, playerGroup);
        appliedPuppetGroup_ = playerGroup;
        if (cfg_.probe) {
            char line[128];
            std::snprintf(line, sizeof(line), "LuzLink: wanted (F5): set puppet relgroup 0x%08X (was 0x%08X)",
                          playerGroup, savedPuppetGroup_);
            logLine(line);
        }
    }
}

void WantedController::reset(bool host, uint32_t now, Entity puppet) {
    restoreDispatch();
    restorePuppetGroup(puppet);
    shareCops_ = false;
    targetPuppet_ = false;
    sync_.reset(host, now);
}

bool WantedController::onEvent(const WantedEvent& ev, uint32_t now) {
    const bool ok = sync_.onEvent(ev, now, cfg_);
    if (cfg_.probe) {
        char line[192];
        std::snprintf(line, sizeof(line),
                      "LuzLink: wanted recv op=%u stars=%u flags=0x%02X mode=%u rad=%u seq=%u ok=%d",
                      unsigned(ev.op), unsigned(ev.stars), unsigned(ev.flags), unsigned(ev.mode),
                      unsigned(ev.radiusM), ev.seq, ok ? 1 : 0);
        logLine(line);
    }
    return ok;
}

void WantedController::reportCrime(uint8_t minStars, Vec3 crimePos, uint32_t now) {
    sync_.reportLocalCrime(minStars, crimePos, now, cfg_);
}

void WantedController::clearCoupledEscape() {
    const Entity me = activeLocalPed();
    if (exists(me) && nativeExists(kClearPlayerWantedLevel)) {
        PLAYER::CLEAR_PLAYER_WANTED_LEVEL(me);
        if (cfg_.probe) logLine("LuzLink: wanted (S6.5): host cleared coupled hideout escape -> 0 stars");
    }
}

void WantedController::tick(Link& link, uint32_t now, const PedState* peer, Entity puppet, bool sameVehicle,
                            bool suspended, WantedNotice* outNotice) {
    if (outNotice) *outNotice = WantedNotice::None;
    const Entity me = activeLocalPed();
    if (!exists(me) || !nativeExists(kGetPlayerWantedLevel)) return;

    WantedSample in;
    in.now = now;
    const int rawStars = PLAYER::GET_PLAYER_WANTED_LEVEL(me);
    in.localStars = static_cast<uint8_t>(std::clamp(rawStars, 0, static_cast<int>(kMaxWantedStars)));
    in.localPos = fromGame(ENTITY::GET_ENTITY_COORDS(me, FALSE));
    in.sameVehicle = sameVehicle;
    in.suspended = suspended;

    if (peer) {
        in.hasPeer = true;
        in.peerPos = peer->pos;
    } else if (exists(puppet)) {
        in.hasPeer = true;
        in.peerPos = fromGame(ENTITY::GET_ENTITY_COORDS(puppet, FALSE));
    }

    if (in.localStars > 0) {
        bool spotted = false;
        if (nativeExists(kGetIsPedSpottedByLaw))
            spotted = LAW::_GET_IS_PED_SPOTTED_BY_LAW(me, 0) != FALSE;
        if (!spotted && nativeExists(kAreAnyLawPedsAware))
            spotted = LAW::_ARE_ANY_LAW_PEDS_AWARE_OF_PED(me) != FALSE;
        in.localSpotted = spotted;

        if (nativeExists(kGetWantedIncidentForPed) && nativeExists(kGetWantedLastKnownPos)) {
            const int inc = LAW::_GET_WANTED_INCIDENT_FOR_PED(me, 0, FALSE);
            if (inc >= 0 && (!nativeExists(kIsIncidentValid) || MISC::IS_INCIDENT_VALID(inc, FALSE))) {
                const Vec3 lp = fromGame(LAW::_GET_WANTED_LAST_KNOWN_POSITION(inc, FALSE));
                if (std::fabs(lp.x) + std::fabs(lp.y) + std::fabs(lp.z) > 0.01f) {
                    in.crimePos = lp;
                    in.hasCrimePos = true;
                }
            }
        }
    }

    // Riding in the partner's car this game never lets go: it does not see us drive, only a car it is told about that
    // keeps bumping into its own traffic. So it is over here once no officer has been anywhere near for a while.
    if (in.localStars == 0 || !passenger_ || !sync_.stats().host || !sameVehicle || suspended || policeM_ < 180.f) quietSince_ = 0;
    else if (!quietSince_) quietSince_ = now ? now : 1u;
    if (in.localStars > 0 && (!wantedLogAt_ || timeDiff(now, wantedLogAt_) >= 10000)) {
        wantedLogAt_ = now ? now : 1u;
        char line[160];
        std::snprintf(line, sizeof(line), "LuzLink: wanted: %u stars, %s, police %.0f m away, %s, quiet for %d s",
                      unsigned(in.localStars), in.localSpotted ? "seen" : "not seen", policeM_,
                      passenger_ ? "passenger" : "not a passenger", quietSince_ ? timeDiff(now, quietSince_) / 1000 : 0);
        shareLog(line);
    }
    if (quietSince_ && timeDiff(now, quietSince_) >= (in.localStars >= 3 ? 35000 : 20000) &&
        nativeExists(kClearPlayerWantedLevel)) {
        quietSince_ = 0;
        PLAYER::CLEAR_PLAYER_WANTED_LEVEL(me);
        shareLog("LuzLink: wanted: no police around for a while, over");
    }

    const WantedCommands cmd = sync_.tick(in, cfg_);

    for (const WantedEvent& ev : cmd.outgoing) {
        link.post(encodeEvent(ev));
        if (cfg_.probe) {
            char line[192];
            std::snprintf(line, sizeof(line),
                          "LuzLink: wanted send op=%u stars=%u flags=0x%02X mode=%u rad=%u seq=%u",
                          unsigned(ev.op), unsigned(ev.stars), unsigned(ev.flags), unsigned(ev.mode),
                          unsigned(ev.radiusM), ev.seq);
            logLine(line);
        }
    }

    if (cmd.applyStars) {
        if (cmd.targetStars == 0) {
            if (nativeExists(kClearPlayerWantedLevel)) PLAYER::CLEAR_PLAYER_WANTED_LEVEL(me);
        } else {
            if (nativeExists(kRaisePlayerWantedLevel)) PLAYER::VI_RAISE_PLAYER_WANTED_LEVEL(me, cmd.targetStars);
        }
        if (cfg_.probe) {
            char line[128];
            std::snprintf(line, sizeof(line), "LuzLink: wanted apply stars=%u (was %u)",
                          unsigned(cmd.targetStars), unsigned(in.localStars));
            logLine(line);
        }
    }

    if (cmd.updateCrimeCoords && nativeExists(kGetWantedIncidentForPed) && nativeExists(kSetIncidentLastSeenCoords)) {
        const int inc = LAW::_GET_WANTED_INCIDENT_FOR_PED(me, 0, FALSE);
        if (inc >= 0 && (!nativeExists(kIsIncidentValid) || MISC::IS_INCIDENT_VALID(inc, FALSE))) {
            LAW::_SET_INCIDENT_LAST_SEEN_COORDS(inc, toGame(cmd.crimeCoords));
        }
    }

    if (cmd.suppressLocalDispatch) {
        applyDispatchSuppression(me, now, cmd.applyStars);
    } else {
        restoreDispatch();
    }

    if (cmd.targetPuppet && exists(puppet)) {
        applyPuppetTargeting(me, puppet);
        targetPuppet_ = true;
    } else {
        restorePuppetGroup(puppet);
        targetPuppet_ = false;
    }

    shareCops_ = cmd.shareHostCops;
    if (outNotice) *outNotice = cmd.notice;
}

WantedController::Info WantedController::info() const {
    Info out;
    out.config = cfg_;
    out.stats = sync_.stats();
    out.incidentSuppressed = suppressedIncident_ >= 0;
    out.suppressedIncident = suppressedIncident_;
    out.puppetGroupApplied = appliedPuppetGroup_;
    return out;
}

}  // namespace luzlink::game
