#include "luzlink/look.h"
#include "game.h"
#include "safe_ecs.h"
#include "vehdetail.h"
#include "luzlink/motion.h"

#include <cstring>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <array>
#include <vector>
#include <deque>
#include <cstdlib>
#include <unordered_map>

namespace luzlink::game {

namespace {

constexpr uint64_t kGetEntityModel = 0x6DEF2C9A2589560Cull;
constexpr uint64_t kDeleteEntity = 0x42E65B68B32C7387ull;
constexpr uint64_t kIsModelValid = 0xF848F103C6D37271ull;
constexpr uint64_t kIsModelInCdimage = 0x8E930071290C4928ull;
constexpr uint64_t kRequestModel = 0x9DB903CF05D701C5ull;
constexpr uint64_t kHasModelLoaded = 0x622A2E49ED7C4747ull;
constexpr uint64_t kSetModelNoLongerNeeded = 0xD742B065B5269106ull;

LocalFrameCache g_frameCache{};

struct PrewarmEntry {
    uint32_t requestedAt = 0;
    uint32_t lastTouchedAt = 0;
    bool requested = false;
};
std::unordered_map<uint64_t, PrewarmEntry> g_prewarmCache;
uint32_t g_lastPrewarmPruneAt = 0;

// GET_ENTITY_HEADING answers radians (T05, 2026-12-12: 3.03 and 1.41), as LuzLink's states carry them; so
// SET_ENTITY_HEADING, SET_PED_DESIRED_HEADING and spawnPed take radians too. One place to change if not.
constexpr float kHeadingScale = 1.f;

// SET_ENTITY_COORDS lifts what it places (T10, 2026-12-12: the ghost car stood 0.91 m above where it was sent): the
// puppet goes through SET_ENTITY_COORDS_NO_OFFSET, and BIAS, learnt from what is still off a frame later, takes
// the rest.
void place(Entity e, Vec3 pos, float bias) {
    ENTITY::SET_ENTITY_COORDS_NO_OFFSET(e, toGame(Vec3{pos.x, pos.y, pos.z - bias}), FALSE, FALSE, FALSE, -1.f);
}

// The move blend ratio for a speed across the ground (m/s): 0 still, 1 walk, 2 run, 3 sprint, in between blended,
// so the puppet's gait follows the speed smoothly instead of jumping between the four flags (T09b).
float gaitFor(float speed) {
    if (speed < 0.25f) return 0;
    if (speed < 1.6f) return speed / 1.6f;
    if (speed < 4.5f) return 1 + (speed - 1.6f) / 2.9f;
    return std::fmin(3.f, 2 + (speed - 4.5f) / 2.5f);
}

}  // namespace

uint32_t nowMs() {
    return static_cast<uint32_t>(nowUs() / 1000);
}

uint64_t nowUs() {
    static LARGE_INTEGER freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<uint64_t>((c.QuadPart * 1000000) / freq.QuadPart);
}

const LocalFrameCache& beginLocalFrame(uint32_t now) {
    LocalFrameCache f{};
    f.now = now;
    f.valid = true;
    f.me = PLAYER::PLAYER_PED_ID();
    f.playerId = PLAYER::PLAYER_ID();
    f.meValid = f.me.valid() && ENTITY::DOES_ENTITY_EXIST(f.me) != FALSE;
    if (f.meValid) {
        f.meDead = ENTITY::IS_ENTITY_DEAD(f.me) != FALSE;
        f.myPos = fromGame(ENTITY::GET_ENTITY_COORDS(f.me, FALSE));
        f.myHeading = ENTITY::GET_ENTITY_HEADING(f.me);
        f.myModel = modelOf(f.me);
        f.inVehicle = PED::IS_PED_IN_ANY_VEHICLE(f.me, FALSE, FALSE, FALSE) != FALSE;
        if (f.inVehicle) {
            f.myCar = PED::GET_VEHICLE_PED_IS_USING(f.me, FALSE);
            f.mySeat = seatOf(f.me, f.myCar);
        }
    }
    f.secondaryPed = PLAYER::VI_GET_SECONDARY_PLAYER_PED();
    g_frameCache = f;
    return g_frameCache;
}

const LocalFrameCache& localFrame() { return g_frameCache; }

void invalidateLocalFrame() { g_frameCache = LocalFrameCache{}; }

WarmState prewarmModel64(uint64_t modelKey, uint32_t nowMs, uint32_t timeoutMs) {
    if (!modelKey) return WarmState::Failed;
    if (nativeExists(kHasModelLoaded) && lh::invoke<BOOL>(kHasModelLoaded, modelKey) != FALSE) {
        auto it = g_prewarmCache.find(modelKey);
        if (it != g_prewarmCache.end()) it->second.lastTouchedAt = nowMs;
        return WarmState::Ready;
    }
    if (nativeExists(kIsModelValid) && lh::invoke<BOOL>(kIsModelValid, modelKey) == FALSE) return WarmState::Failed;
    if (nativeExists(kIsModelInCdimage) && lh::invoke<BOOL>(kIsModelInCdimage, modelKey) == FALSE)
        return WarmState::Failed;

    auto& entry = g_prewarmCache[modelKey];
    if (!entry.requested) {
        // Room for a whole street: with fewer places than models wanted, each request threw out another that was still
        // loading, and none was ever ready.
        if (g_prewarmCache.size() > 320) {
            auto oldest = g_prewarmCache.begin();
            for (auto it = g_prewarmCache.begin(); it != g_prewarmCache.end(); ++it) {
                if (it->first != modelKey && timeDiff(it->second.lastTouchedAt, oldest->second.lastTouchedAt) < 0)
                    oldest = it;
            }
            if (oldest != g_prewarmCache.end() && oldest->first != modelKey) {
                if (oldest->second.requested && nativeExists(kSetModelNoLongerNeeded))
                    lh::invoke<void>(kSetModelNoLongerNeeded, oldest->first);
                g_prewarmCache.erase(oldest);
            }
        }
        if (nativeExists(kRequestModel)) lh::invoke<void>(kRequestModel, modelKey, FALSE);
        entry.requested = true;
        entry.requestedAt = nowMs;
        entry.lastTouchedAt = nowMs;
        return WarmState::Loading;
    }
    entry.lastTouchedAt = nowMs;
    if (timeDiff(nowMs, entry.requestedAt) >= static_cast<int32_t>(timeoutMs)) {
        // Forget it, so that the next try asks again. Kept, its age made every later try fail as well, and driving
        // about left more and more models that were never made.
        if (nativeExists(kSetModelNoLongerNeeded)) lh::invoke<void>(kSetModelNoLongerNeeded, modelKey);
        g_prewarmCache.erase(modelKey);
        return WarmState::Failed;
    }
    return WarmState::Loading;
}

namespace {
std::deque<std::string> g_sharedLog;
}

void shareLog(const char* line) {
    logLine(line);
    if (g_sharedLog.size() < 48) g_sharedLog.emplace_back(line);
}

bool takeSharedLog(std::string& out) {
    if (g_sharedLog.empty()) return false;
    std::string& line = g_sharedLog.front();
    constexpr size_t kPiece = 240;  // a text on the wire holds 255
    if (line.size() > kPiece) {
        out = line.substr(0, kPiece);
        line = "... " + line.substr(kPiece);
        return true;
    }
    out = std::move(line);
    g_sharedLog.pop_front();
    return true;
}

bool modelReady(uint64_t modelKey) {
    return modelKey && nativeExists(kHasModelLoaded) && lh::invoke<BOOL>(kHasModelLoaded, modelKey) != FALSE;
}

void tickPrewarmCleanup(uint32_t nowMs) {
    if (g_prewarmCache.empty()) return;
    if (g_lastPrewarmPruneAt && timeDiff(nowMs, g_lastPrewarmPruneAt) < 2000) return;
    g_lastPrewarmPruneAt = nowMs ? nowMs : 1u;
    for (auto it = g_prewarmCache.begin(); it != g_prewarmCache.end();) {
        if (timeDiff(nowMs, it->second.lastTouchedAt) >= 12000) {
            if (it->second.requested && nativeExists(kSetModelNoLongerNeeded))
                lh::invoke<void>(kSetModelNoLongerNeeded, it->first);
            it = g_prewarmCache.erase(it);
        } else {
            ++it;
        }
    }
}

void releasePrewarmedModels() {
    if (nativeExists(kSetModelNoLongerNeeded)) {
        for (const auto& [modelKey, entry] : g_prewarmCache) {
            if (entry.requested) lh::invoke<void>(kSetModelNoLongerNeeded, modelKey);
        }
    }
    g_prewarmCache.clear();
    g_lastPrewarmPruneAt = 0;
}

uint64_t modelOf(Entity e) { return lh::invoke<uint64_t>(kGetEntityModel, e); }

uint64_t otherLead(uint64_t model) { return model == kLeadA ? kLeadB : kLeadA; }

uint32_t leadCharacter(uint64_t model) {
    if (model == kLeadA) return 0xD058819Fu;  // PLAYER_LUCIA
    if (model == kLeadB) return 0x072B3FF4u;  // PLAYER_JASON
    return 0;
}

void wakeLead(Entity shell, uint64_t model) {
    const uint32_t character = leadCharacter(model);
    const Entity index = PERSCHAR::_GET_PERSCHAR_INDEX_FROM_PED_INDEX(shell);
    if (!character || !index.valid()) return;
    PERSCHAR::_SET_PERSCHAR_SCHEDULE(character, 0);
    PERSCHAR::_FORCE_DESPAWN_PERSCHAR(index);
    PERSCHAR::_FORCE_SPAWN_PERSCHAR(index);
}

const char* leadName(uint64_t model) {
    return model == kLeadA ? "Lucia" : model == kLeadB ? "Jason" : "ped";  // T01
}

int seatOf(Entity ped, Entity car) {
    if (!ped.valid() || !car.valid() || !ENTITY::DOES_ENTITY_EXIST(ped) || !ENTITY::DOES_ENTITY_EXIST(car)) return -2;
    const int seats = std::clamp(VEHICLE::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(car), 0, 15);
    for (int seat = -1; seat < seats; ++seat)
        if (VEHICLE::GET_PED_IN_VEHICLE_SEAT(car, seat) == ped) return seat;
    return ecs::canUsePedSeat(ped) ? std::clamp(PED::GET_SEAT_PED_IS_USING(ped), -2, 15) : -2;
}

bool standsOn(Entity ped, Entity v) {
    if (!ped.valid() || !v.valid() || !ENTITY::DOES_ENTITY_EXIST(ped) || !ENTITY::DOES_ENTITY_EXIST(v)) return false;
    const Vec3 at = fromGame(ENTITY::GET_ENTITY_COORDS(ped, FALSE));
    const Vec3 car = fromGame(ENTITY::GET_ENTITY_COORDS(v, FALSE));
    if (length(at - car) > 15.f || PED::IS_PED_IN_ANY_VEHICLE(ped, FALSE, FALSE, FALSE)) return false;
    // Beside a car the two centres are half a metre apart in height, on its bonnet or bed about a metre. While one
    // climbs, jumps or stumbles up there the two do not touch, and that is no reason to take the car away.
    const float up = at.z - car.z;
    const bool above = up > 0.7f && up < 5.f;
    if (lengthXY(at - car) < 3.5f && (above || PED::IS_PED_CLIMBING(ped) || PED::IS_PED_VAULTING(ped))) return true;
    return above && ENTITY::IS_ENTITY_TOUCHING_ENTITY(ped, v);
}

namespace {
unsigned g_undeletable = 0;
}
unsigned undeletable() { return g_undeletable; }

namespace {
// Asked for, not gone yet. The game takes an entity away at the end of the frame at the earliest, so looking right after
// the call found it still there, took that for a refusal, and gave it back to the game instead: invisible, far below the
// map, for good. More than a thousand in four minutes, until no new car could be made.
struct Leaving {
    Entity e{};
    uint32_t at = 0;
    int tries = 1;
};
std::vector<Leaving> g_leaving;
std::array<unsigned, 5> g_gone{};  // after how many calls they went

void askDelete(Entity e, int attempt) {
    alignas(16) Entity ref = e;
    const auto at = reinterpret_cast<uint64_t>(&ref);
    if (attempt > 1) ENTITY::SET_ENTITY_AS_MISSION_ENTITY(e, TRUE, TRUE);
    if (attempt == 3 && ENTITY::IS_ENTITY_A_VEHICLE(e)) VEHICLE::DELETE_VEHICLE(at);
    else if (attempt == 3 && ENTITY::IS_ENTITY_A_PED(e)) PED::DELETE_PED(at);
    else if (attempt == 4 && nativeExists(0x18DF83E9A16B15F6ull)) ENTITY::_DELETE_ENTITY_DEFERRED(e);
    else lh::invoke<void>(kDeleteEntity, at);
}

// It will not go: out of sight and handed back to the game.
void giveBack(Entity e) {
    ++g_undeletable;
    const Entity me = activeLocalPed();
    const bool close = me.valid() && ENTITY::DOES_ENTITY_EXIST(me) &&
                       length(fromGame(ENTITY::GET_ENTITY_COORDS(me, FALSE)) - fromGame(ENTITY::GET_ENTITY_COORDS(e, FALSE))) <= 20.f;
    alignas(16) Entity ref = e;
    // Never move or sink a vehicle beside the player: whoever stands on it goes along.
    if (!(close && ENTITY::IS_ENTITY_A_VEHICLE(e))) {
        ENTITY::SET_ENTITY_VISIBLE(e, FALSE);
        ENTITY::SET_ENTITY_COLLISION(e, FALSE, FALSE, FALSE);
        if (!close) ENTITY::SET_ENTITY_COORDS(e, Vector3{0, 0, -500.f, 0}, FALSE, FALSE, FALSE, FALSE, -1.f);
    }
    ENTITY::SET_ENTITY_AS_NO_LONGER_NEEDED(reinterpret_cast<uint64_t>(&ref));
}
}  // namespace

bool deleteEntity(Entity& e) {
    if (!e.valid()) return true;
    entityUntrack(e);  // LuzHook need not clean it up on a reload any more
    const Entity gone = e;
    e = Entity{};
    if (!ENTITY::DOES_ENTITY_EXIST(gone) || beingDeleted(gone)) return true;
    askDelete(gone, 1);
    g_leaving.push_back({gone, nowMs(), 1});
    return true;
}

bool beingDeleted(Entity e) {
    return std::any_of(g_leaving.begin(), g_leaving.end(), [&](const Leaving& l) { return l.e == e; });
}

void tickDeletions(uint32_t now) {
    std::erase_if(g_leaving, [&](Leaving& l) {
        if (!ENTITY::DOES_ENTITY_EXIST(l.e)) {
            ++g_gone[static_cast<size_t>(std::min(l.tries, 5) - 1)];
            return true;
        }
        if (timeDiff(now, l.at) < 250) return false;
        l.at = now;
        if (++l.tries > 5) {
            giveBack(l.e);
            return true;
        }
        askDelete(l.e, l.tries);
        return false;
    });
}

std::string deletionReport() {
    char b[96];
    std::snprintf(b, sizeof(b), "removed at call 1..5: %u/%u/%u/%u/%u, on the way %zu", g_gone[0], g_gone[1], g_gone[2],
                  g_gone[3], g_gone[4], g_leaving.size());
    return b;
}

// ---- The local player ---------------------------------------------------------------------------------------------

namespace {

Move moveOf(Entity p, bool inVehicle, uint8_t* airStreak = nullptr, float velZ = 0.f) {
    const auto& lf = localFrame();
    const bool dead = (lf.valid && p == lf.me) ? lf.meDead : (ENTITY::IS_ENTITY_DEAD(p) != FALSE);
    if (dead) {
        if (airStreak) *airStreak = 0;
        return Move::Dead;
    }
    if (inVehicle) {
        if (airStreak) *airStreak = 0;
        return Move::Vehicle;
    }
    if (PED::IS_PED_RAGDOLL(p)) {
        if (airStreak) *airStreak = 0;
        return Move::Ragdoll;
    }
    if (PED::IS_PED_SWIMMING(p)) {
        if (airStreak) *airStreak = 0;
        return PED::IS_PED_SWIMMING_UNDER_WATER(p) ? Move::Dive : Move::Swim;
    }
    if (PED::_IS_PED_CLIMBING_LADDER(p)) {
        if (airStreak) *airStreak = 0;
        return Move::Ladder;
    }
    if (PED::IS_PED_VAULTING(p)) {
        if (airStreak) *airStreak = 0;
        return Move::Vault;
    }
    if (PED::IS_PED_CLIMBING(p)) {
        if (airStreak) *airStreak = 0;
        return Move::Climb;
    }
    const bool air = ENTITY::IS_ENTITY_IN_AIR(p) != FALSE;
    if (air) {
        if (PED::IS_PED_IN_PARACHUTE_FREE_FALL(p)) {
            if (airStreak) *airStreak = 3;
            return Move::FreeFall;
        }
        if (ecs::canUsePedIntelligence(p) && PED::GET_PED_PARACHUTE_STATE(p) == 2) {
            if (airStreak) *airStreak = 3;
            return Move::Parachute;
        }
        if (PED::IS_PED_JUMPING(p)) {
            if (airStreak) *airStreak = 3;
            return Move::Jump;
        }
        if (PED::IS_PED_FALLING(p)) {
            if (airStreak) *airStreak = 3;
            return Move::Fall;
        }
        // Debounce bare IS_ENTITY_IN_AIR to avoid 1-2 frame jump glitches on stairs, curbs, and slopes.
        if (airStreak) {
            if (*airStreak < 255) ++(*airStreak);
            if (*airStreak >= 3 || std::fabs(velZ) > 1.8f) {
                return velZ < -2.2f ? Move::Fall : Move::Jump;
            }
        } else {
            return Move::Jump;
        }
    } else if (airStreak) {
        *airStreak = 0;
    }
    if (PED::IS_PED_JUMPING(p)) return Move::Jump;
    if (PED::IS_PED_GOING_INTO_COVER(p) || PED::IS_PED_AIMING_FROM_COVER(p)) return Move::Cover;
    // Note: 0x4A3A181499F79EF6 (named PED::IS_PED_DUCKING in natives.h) is _IS_PED_EFFECT_ACTIVE in 1.0.2.1
    // (0x04BD0260 -> 0x02DBE800), which triggers false Move::Duck whenever a ped status effect is active.
    if (TASK::IS_PED_SPRINTING(p)) return Move::Sprint;
    if (TASK::IS_PED_RUNNING(p)) return Move::Run;
    if (TASK::IS_PED_WALKING(p)) return Move::Walk;
    return Move::Still;
}

// Velocity from two positions; zero across a gap (load, pause, teleport).
Vec3 velocity(Vec3 now, Vec3 before, uint32_t dtMs) {
    if (dtMs == 0 || dtMs > 250) return {};
    const Vec3 v = (now - before) * (1000.f / dtMs);
    return length(v) > 150.f ? Vec3{} : v;
}

}  // namespace

Move movementOf(Entity ped, bool inVehicle) { return moveOf(ped, inVehicle); }

WorldState readWorld(uint32_t now) {
    WorldState w;
    w.timeMs = now;
    w.hours = static_cast<uint8_t>(CLOCK::GET_CLOCK_HOURS());
    w.minutes = static_cast<uint8_t>(CLOCK::GET_CLOCK_MINUTES());
    w.seconds = static_cast<uint8_t>(CLOCK::GET_CLOCK_SECONDS());
    // prev, next and the blend between them; the getter writes 4-byte cells (16-byte buffers to be safe).
    alignas(16) uint32_t prev[4] = {}, next[4] = {};
    alignas(16) float pct[4] = {};
    MISC::GET_CURR_WEATHER_STATE(reinterpret_cast<uint64_t>(prev), reinterpret_cast<uint64_t>(next),
                                 reinterpret_cast<uint64_t>(pct));
    w.weatherPrev = prev[0] ? prev[0] : MISC::GET_PREV_WEATHER_TYPE_HASH_NAME();
    w.weatherNext = next[0] ? next[0] : static_cast<uint32_t>(MISC::GET_NEXT_WEATHER_TYPE_HASH_NAME());
    w.weatherBlend = (pct[0] >= 0.f && pct[0] <= 1.f) ? pct[0] : 0.f;
    return w;
}

std::string applyWorld(const WorldState& w) {
    std::string did;
    // Time: only when more than 2 game minutes apart, so the clocks running side by side never jerk it.
    const int mine = CLOCK::GET_CLOCK_HOURS() * 60 + CLOCK::GET_CLOCK_MINUTES();
    const int theirs = w.hours * 60 + w.minutes;
    int d = std::abs(mine - theirs);
    d = std::min(d, 1440 - d);
    if (d > 2) {
        CLOCK::SET_CLOCK_TIME(w.hours, w.minutes, w.seconds, FALSE);
        char b[32];
        snprintf(b, sizeof(b), "time %02u:%02u", w.hours, w.minutes);
        did = b;
    }
    // Weather: the host's two types and the blend between them.
    static uint32_t lastPrev = 0, lastNext = 0;
    static float lastBlend = -1.f;
    if (w.weatherPrev && w.weatherNext &&
        (w.weatherPrev != lastPrev || w.weatherNext != lastNext || std::fabs(w.weatherBlend - lastBlend) > 0.02f)) {
        const bool changed = w.weatherPrev != lastPrev || w.weatherNext != lastNext;
        lastPrev = w.weatherPrev, lastNext = w.weatherNext, lastBlend = w.weatherBlend;
        MISC::SET_CURR_WEATHER_STATE(w.weatherPrev, w.weatherNext, w.weatherBlend, TRUE);
        if (changed) {
            char b[64];
            snprintf(b, sizeof(b), "%sweather 0x%08X>0x%08X", did.empty() ? "" : ", ", w.weatherPrev, w.weatherNext);
            did += b;
        }
    }
    return did;
}

ArmourZones readArmourZones(Entity ped) {
    ArmourZones z{};
    if (!ped.valid() || !ENTITY::DOES_ENTITY_EXIST(ped)) return z;
    for (size_t i = 0; i < kArmourZones; i++) {
        z.cur[i] = PED::VI_GET_PED_VITAL(ped, static_cast<int>(i));
        z.max[i] = PED::VI_GET_PED_VITAL_MAX(ped, static_cast<int>(i));
    }
    return z;
}

void applyArmourZones(Entity ped, const ArmourZones& zones) {
    if (!ped.valid() || !ENTITY::DOES_ENTITY_EXIST(ped)) return;
    for (size_t i = 0; i < kArmourZones; i++) {
        const float srcMax = zones.max[i];
        if (!std::isfinite(srcMax) || srcMax <= 0.f || srcMax >= 1e6f) continue;
        const float dstMax = PED::VI_GET_PED_VITAL_MAX(ped, static_cast<int>(i));
        if (!std::isfinite(dstMax) || dstMax <= 0.f || dstMax >= 1e6f) continue;
        const float ratio = std::isfinite(zones.cur[i]) ? std::clamp(zones.cur[i] / srcMax, 0.f, 1.f) : 0.f;
        PED::VI_SET_PED_VITAL(ped, ratio * dstMax, static_cast<int>(i));
    }
}

void LocalReader::frame() {
    const auto& lf = localFrame();
    const Entity me = lf.valid ? lf.me : PLAYER::PLAYER_PED_ID();
    if (me.valid() && PED::IS_PED_SHOOTING(me)) {
        shots_++;
        if (!loggedShot_) {
            loggedShot_ = true;
            logLine("LuzLink: combat: your first shot seen (IS_PED_SHOOTING)");
        }
    }
}

bool LocalReader::readCombat(uint32_t now, CombatState& out) {
    const auto& lf = localFrame();
    const Entity me = lf.valid ? lf.me : PLAYER::PLAYER_PED_ID();
    if (!(lf.valid ? lf.meValid : (me.valid() && ENTITY::DOES_ENTITY_EXIST(me)))) return false;
    out.timeMs = now;
    out.weapon = WEAPON::GET_SELECTED_PED_WEAPON(me);
    if (me != cachedMetaPed_ || cachedUnarmedHash_ == 0) {
        cachedUnarmedHash_ = WEAPON::_GET_DEFAULT_UNARMED_WEAPON_HASH(me);
    }
    const uint32_t unarmed = cachedUnarmedHash_;
    if (out.weapon == unarmed || out.weapon == kThrownBottle) out.weapon = 0;  // the bottle goes as a held thing
    // Skip aim/reload spinlock natives completely while unarmed; when armed, use the two reliable GTA VI getters.
    bool aiming = false;
    bool reloading = false;
    if (out.weapon != 0) {
        const bool aimCam = CAM::IS_AIM_CAM_ACTIVE() != FALSE;
        const bool pedAim = aimCam || (PED::_IS_PED_AIMING(me) != FALSE);
        aiming = pedAim;
        reloading = PED::IS_PED_RELOADING(me) != FALSE;
        const int sig = (aimCam ? 1 : 0) | (pedAim ? 2 : 0);
        if (sig != aimSig_ && aimLogs_ < 16) {
            aimLogs_++;
            aimSig_ = sig;
            char b[160];
            snprintf(b, sizeof(b), "LuzLink: combat: you aim: cam %d ped %d", aimCam ? 1 : 0, pedAim ? 1 : 0);
            logLine(b);
        }
    }
    // S5.2: Verified GTA VI 1.0.2.1 suppressor component (0x2FD10230 via CWeapon +0x754/+0x758) & intrinsic silence flag (+0x35E & 8).
    bool silenced = false;
    if (out.weapon != 0) {
        constexpr uint64_t kGetCurrentWeaponObj = 0x650F4A03C4C6F56Cull;
        constexpr uint64_t kIsWeaponSilent = 0xF5C837D4A7F62435ull;
        if (nativeExists(kGetCurrentWeaponObj)) {
            const Entity weapObj = WEAPON::GET_CURRENT_PED_WEAPON_ENTITY_INDEX(me, 0);
            if (weapObj.valid() && ecs::isWeaponObjectSilencedSafe(weapObj)) silenced = true;
        }
        if (!silenced && nativeExists(kIsWeaponSilent)) {
            silenced = WEAPON::_IS_WEAPON_SILENT(out.weapon) != FALSE;
        }
    }
    out.flags = static_cast<uint8_t>((out.weapon ? kArmed : 0) | (aiming ? kAiming : 0) |
                                     (reloading ? kReloading : 0) | (silenced ? kSilenced : 0));
    // The point aimed at: 50 m along the camera. Its rotation came as radians in T-W1 (pitch -0.39, yaw -1.00);
    // taken as degrees should it ever exceed a turn.
    const Vec3 cam = fromGame(CAM::GET_FINAL_RENDERED_CAM_COORD());
    Vec3 rot = fromGame(CAM::GET_FINAL_RENDERED_CAM_ROT(2));
    if (std::fabs(rot.x) > 6.3f || std::fabs(rot.z) > 6.3f) rot = rot * (kPi / 180.f);
    const float cp = std::cos(rot.x);
    out.aim = cam + Vec3{-std::sin(rot.z) * cp, std::cos(rot.z) * cp, std::sin(rot.x)} * 50.f;
    out.shots = shots_;
    if (out.weapon != loggedWeapon_) {
        loggedWeapon_ = out.weapon;
        char b[160];
        snprintf(b, sizeof(b), "LuzLink: combat: your weapon 0x%08X (unarmed is 0x%08X)", out.weapon, unarmed);
        logLine(b);
    }
    if (aiming && !loggedAim_) {
        loggedAim_ = true;
        const Vec3 d = out.aim - cam;
        char b[220];
        snprintf(b, sizeof(b), "LuzLink: combat: aiming; camera rot (%.2f, %.2f, %.2f), your heading %.2f, aim dir "
                 "(%.2f, %.2f, %.2f)", rot.x, rot.y, rot.z, ENTITY::GET_ENTITY_HEADING(me), d.x / 50, d.y / 50, d.z / 50);
        logLine(b);
    }
    return true;
}

bool LocalReader::readVitals(uint32_t now, VitalsState& out) {
    const auto& lf = localFrame();
    const Entity me = lf.valid ? lf.me : PLAYER::PLAYER_PED_ID();
    if (!(lf.valid ? lf.meValid : (me.valid() && ENTITY::DOES_ENTITY_EXIST(me)))) return false;

    const bool pedChanged = me != cachedMetaPed_;
    if (pedChanged || !maxMetaAt_ || timeDiff(now, maxMetaAt_) >= 5000) {
        cachedMetaPed_ = me;
        maxMetaAt_ = now ? now : 1u;
        cachedMaxHp_ = ENTITY::GET_ENTITY_MAX_HEALTH(me, FALSE);
        lastStaminaMax_ = PED::_GET_PED_MAX_STAMINA(me);
        for (size_t i = 0; i < kArmourZones; ++i)
            lastArmour_.max[i] = PED::VI_GET_PED_VITAL_MAX(me, static_cast<int>(i));
    }
    const int hp = (lastHpAt_ == now && !pedChanged) ? lastHpRead_ : ENTITY::GET_ENTITY_HEALTH(me);
    const int maxHp = cachedMaxHp_;
    const bool isDead = lf.valid ? lf.meDead : (ENTITY::IS_ENTITY_DEAD(me) != FALSE);
    const bool hpDropped = lastRawHp_ >= 0 && hp < lastRawHp_;
    lastRawHp_ = hp;

    // Stamina and body-part armour currents are sampled at ~3 Hz (or immediately on an HP drop); maxes cached 5 s.
    if (!slowVitalsAt_ || pedChanged || hpDropped || timeDiff(now, slowVitalsAt_) >= 350) {
        slowVitalsAt_ = now ? now : 1u;
        lastStamina_ = PED::_GET_PED_STAMINA(me);
        for (size_t i = 0; i < kArmourZones; ++i)
            lastArmour_.cur[i] = PED::VI_GET_PED_VITAL(me, static_cast<int>(i));

        // One-shot diagnostic probe log whenever GTA VI body-part armour slots change.
        const std::string probe = lastArmour_.probeString();
        if (probe != lastArmourProbe_ && armourProbeLogs_ < 32 &&
            (lastArmourProbe_.empty() || timeDiff(now, lastArmourLogAt_) >= 5000)) {
            lastArmourProbe_ = probe;
            lastArmourLogAt_ = now;
            armourProbeLogs_++;
            char b[256];
            std::snprintf(b, sizeof(b),
                          "LuzLink: vitals: armour zones: %s; hp %d/%d, stamina %.1f/%.1f",
                          probe.c_str(), hp, maxHp,
                          std::isfinite(lastStamina_) ? lastStamina_ : -1.f,
                          std::isfinite(lastStaminaMax_) ? lastStaminaMax_ : -1.f);
            logLine(b);
        }
    }

    if (!invCheckedAt_ || pedChanged || timeDiff(now, invCheckedAt_) >= 500) {
        invCheckedAt_ = now ? now : 1u;
        cachedInvincible_ = ENTITY::GET_ENTITY_CAN_BE_DAMAGED(me) == FALSE;
    }
    out = makeVitals(now, hp, maxHp, isDead, lastArmour_, lastStamina_, lastStaminaMax_, cachedInvincible_);
    return true;
}

bool bonePos(Entity ped, int bone, Vec3& out) {
    out = fromGame(PED::GET_PED_BONE_COORDS(ped, bone, Vector3{}));
    const float d = length(out - fromGame(ENTITY::GET_ENTITY_COORDS(ped, FALSE)));
    return std::isfinite(d) && d > 0.03f && d < 2.5f;
}

int handBone(Entity ped, int slot) {
    return PED::GET_PED_BONE_INDEX(ped, static_cast<int>(slot == 2 ? 0xA49BBD43u : 0xB35ABA83u));  // SKEL_L_Hand, SKEL_R_Hand
}

bool gripOf(Entity ped, int slot, Entity thing, Vec3& pos, Vec3& rot) {
    const int bone = handBone(ped, slot);
    if (bone < 0) return false;
    // Radians, turned Z X Y: measured on an apple in the player's hand, the same to half a millimetre in ten looks.
    struct M {
        float a[3][3];
    };
    const auto turn = [](Vec3 r) {
        const float cx = std::cos(r.x), sx = std::sin(r.x), cy = std::cos(r.y), sy = std::sin(r.y), cz = std::cos(r.z), sz = std::sin(r.z);
        return M{{{cz * cy - sz * sx * sy, -sz * cx, cz * sy + sz * sx * cy},
                  {sz * cy + cz * sx * sy, cz * cx, sz * sy - cz * sx * cy},
                  {-cx * sy, sx, cx * cy}}};
    };
    const M h = turn(fromGame(ENTITY::_GET_WORLD_ROTATION_OF_ENTITY_BONE(ped, bone, FALSE, 2)));
    const M t = turn(fromGame(ENTITY::GET_ENTITY_ROTATION(thing, 2)));
    const Vec3 d = fromGame(ENTITY::GET_ENTITY_COORDS(thing, FALSE)) - fromGame(ENTITY::GET_WORLD_POSITION_OF_ENTITY_BONE(ped, bone));
    pos = {h.a[0][0] * d.x + h.a[1][0] * d.y + h.a[2][0] * d.z, h.a[0][1] * d.x + h.a[1][1] * d.y + h.a[2][1] * d.z,
           h.a[0][2] * d.x + h.a[1][2] * d.y + h.a[2][2] * d.z};
    const auto rel = [&](int i, int j) { return h.a[0][i] * t.a[0][j] + h.a[1][i] * t.a[1][j] + h.a[2][i] * t.a[2][j]; };
    rot = {std::asin(std::clamp(rel(2, 1), -1.f, 1.f)), std::atan2(-rel(2, 0), rel(2, 2)), std::atan2(-rel(0, 1), rel(1, 1))};
    return std::isfinite(length(pos)) && length(pos) < 0.6f && std::isfinite(length(rot));
}

float headHeight(Entity ped) {
    const Vec3 at = fromGame(ENTITY::GET_ENTITY_COORDS(ped, FALSE));
    for (const int bone : {kBoneHead, 31086}) {
        Vec3 head;
        if (!bonePos(ped, bone, head)) continue;
        const Vec3 d = head - at;
        // Crouched the head is hardly above the middle. Further to the side than that somebody lies.
        if (lengthXY(d) < 0.65f && d.z > -0.4f && d.z < 1.3f) return d.z;
    }
    return kNoHead;
}

// No call of the game tells whether somebody crouches: the head does.
bool CrouchWatch::sample(float head, bool onFeet) {
    if (!headKnown(head) || !onFeet) {
        streak = 0;
        if (!onFeet) low = false;
        return low;
    }
    // On the way into a car and out of it the head is far above: that is nobody's height standing. Crouched it is near 0
    // (standing 0.5 to 0.66), bending down at a car's door is not crouching.
    if (head > 0.8f) return low;
    tall = std::max(tall - 0.0002f, head);
    const bool now = head < tall * (low ? 0.65f : 0.52f);
    streak = now == low ? 0 : streak + 1;
    if (streak >= 3) low = now, streak = 0;
    return low;
}

bool LocalReader::read(uint32_t now, PedState& ped, VehicleState& veh, bool& hasVeh) {
    hasVeh = false;
    const auto& lf = localFrame();
    const Entity me = lf.valid ? lf.me : PLAYER::PLAYER_PED_ID();
    if (!(lf.valid ? lf.meValid : (me.valid() && ENTITY::DOES_ENTITY_EXIST(me)))) {
        known_ = vehKnown_ = false;
        return false;
    }
    const Vec3 pos = lf.valid ? lf.myPos : fromGame(ENTITY::GET_ENTITY_COORDS(me, FALSE));
    ped.timeMs = now;
    ped.pos = pos;
    ped.vel = known_ ? velocity(pos, lastPos_, now - lastAt_) : Vec3{};
    lastPos_ = pos, lastAt_ = now, known_ = true;
    ped.heading = wrapAngle((lf.valid ? lf.myHeading : ENTITY::GET_ENTITY_HEADING(me)) / kHeadingScale);
    ped.model = (lf.valid && lf.myModel) ? lf.myModel : modelOf(me);
    if (me != cachedMetaPed_ || !maxMetaAt_ || timeDiff(now, maxMetaAt_) >= 5000) {
        cachedMaxHp_ = ENTITY::GET_ENTITY_MAX_HEALTH(me, FALSE);
        if (me != cachedMetaPed_) {
            cachedUnarmedHash_ = WEAPON::_GET_DEFAULT_UNARMED_WEAPON_HASH(me);
            lastStaminaMax_ = PED::_GET_PED_MAX_STAMINA(me);
            for (size_t i = 0; i < kArmourZones; ++i)
                lastArmour_.max[i] = PED::VI_GET_PED_VITAL_MAX(me, static_cast<int>(i));
            cachedMetaPed_ = me;
        }
        maxMetaAt_ = now ? now : 1u;
    }
    const int hp = ENTITY::GET_ENTITY_HEALTH(me);
    lastHpRead_ = hp;
    lastHpAt_ = now;
    const int max = cachedMaxHp_;
    ped.health = static_cast<uint8_t>(max > 0 ? std::fmin(100.f, std::fmax(0.f, 100.f * hp / max)) : 100);

    const bool inVehicle = lf.valid ? lf.inVehicle : (PED::IS_PED_IN_ANY_VEHICLE(me, FALSE, FALSE, FALSE) != FALSE);
    ped.move = moveOf(me, inVehicle, &airStreak_, ped.vel.z);
    if (coverPed_ != me) cover_ = {}, crouch_ = {};
    coverPed_ = me;
    {
        const float head = inVehicle ? kNoHead : headHeight(me);
        const bool was = crouch_.low;
        const bool low = crouch_.sample(head, ground(ped.move));
        if (low != was && crouchLogs_ < 24) {
            ++crouchLogs_;
            char b[128];
            std::snprintf(b, sizeof(b), "LuzLink: you %s: head %.2f m, standing %.2f m", low ? "crouch" : "stand up", head, crouch_.tall);
            shareLog(b);
        }
        if (!inVehicle && !headKnown(head) && ground(ped.move) && !headless_) {
            headless_ = true;
            shareLog("LuzLink: the head's height cannot be read, crouching is not told");
        }
        if (low) ped.move = Move::Duck;
    }
    if (holdCover) ped.move = cover_.sample(ped.move, ped.pos, ped.vel);
    ped.seat = kNoSeat;
    ped.vehicle = 0;
    if (!inVehicle) {
        vehKnown_ = false;
        return true;
    }
    const Entity v = lf.valid ? lf.myCar : PED::GET_VEHICLE_PED_IS_USING(me, FALSE);
    if (!v.valid()) return true;
    if (v != lastVeh_) {  // another vehicle: a new id, so the puppet swaps its car too
        lastVeh_ = v;
        vehId_ = nextVehId_++;
        if (!nextVehId_) nextVehId_ = 1;
        vehKnown_ = false;
    }
    // Seat on the wire: the game's index + 1 (so the driver, -1 in GTA V, is 0); kNoSeat when unknown.
    const int seat = lf.valid ? lf.mySeat : seatOf(me, PED::GET_VEHICLE_PED_IS_USING(me, FALSE));
    ped.seat = (seat >= -1 && seat < 0xFE) ? static_cast<uint8_t>(seat + 1) : kNoSeat;
    ped.vehicle = vehId_;

    const Vec3 vpos = fromGame(ENTITY::GET_ENTITY_COORDS(v, FALSE));
    veh.timeMs = now;
    veh.id = vehId_;
    veh.model = modelOf(v);
    veh.pos = vpos;
    veh.vel = vehKnown_ ? velocity(vpos, lastVehPos_, now - lastVehAt_) : Vec3{};
    lastVehPos_ = vpos, lastVehAt_ = now, vehKnown_ = true;
    veh.rot = rotRadToDeg(fromGame(ENTITY::GET_ENTITY_ROTATION(v, 2)));
    hasVeh = true;
    return true;
}

// ---- The puppet ---------------------------------------------------------------------------------------------------

const char* modeName(PuppetMode m) {
    switch (m) {
    case PuppetMode::Teleport: return "P1 teleport";
    case PuppetMode::Velocity: return "P2 velocity";
    default: return "?";
    }
}

bool Puppet::adopt(Entity ped, Vec3 pos, float heading) {
    destroy();
    if (!ped.valid() || !ENTITY::DOES_ENTITY_EXIST(ped)) return false;
    ped_ = ped;
    borrowed_ = true;
    home_ = fromGame(ENTITY::GET_ENTITY_COORDS(ped_, FALSE));
    homeHeading_ = ENTITY::GET_ENTITY_HEADING(ped_);
    // Parked out of the world (T02: at 4000, 4000, 2500 when the story has it elsewhere): it goes back there on F9.
    // Beside you it stays where the puppet stopped, and the game's own following takes over again (2026-12-12:
    // sent back to where the ghost began, it looked wrong).
    // Unseen counts as parked too: a shell left beside you (after a reload, T25) is still the game's hidden one.
    parked_ = length(home_ - pos) > 150.f || !ENTITY::IS_ENTITY_VISIBLE(ped_);
    // Parked, the game keeps it hidden (T18, 2026-12-12: adopted and moved, but not seen). What it was is noted for
    // the log and given back on F9; meanwhile it is shown, unfrozen, with collision.
    wasVisible_ = ENTITY::IS_ENTITY_VISIBLE(ped_) != 0;
    wasNoCollision_ = ENTITY::GET_ENTITY_COLLISION_DISABLED(ped_) != 0;
    wasAlpha_ = ENTITY::GET_ENTITY_ALPHA(ped_);
    char note[160];
    std::snprintf(note, sizeof note, "%s: visible %d, alpha %d, collision %s, at %.0f %.0f %.0f",
                  parked_ ? "parked" : "beside you", wasVisible_, wasAlpha_, wasNoCollision_ ? "off" : "on", home_.x,
                  home_.y, home_.z);
    adoptNote_ = note;
    laterNote_.clear();
    adoptedAt_ = 0;
    rehidden_ = 0;
    reported_ = false;
    if (parked_) {
        ENTITY::FREEZE_ENTITY_POSITION(ped_, FALSE);
        ENTITY::SET_ENTITY_VISIBLE(ped_, TRUE);
        ENTITY::RESET_ENTITY_ALPHA(ped_);
        ENTITY::SET_ENTITY_COLLISION(ped_, TRUE, TRUE, FALSE);
    }
    TASK::CLEAR_PED_TASKS_IMMEDIATELY(ped_, FALSE, FALSE);
    PED::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(ped_, TRUE);
    PED::SET_PED_KEEP_TASK(ped_, TRUE);
    keepInvincible();
    PED::SET_PED_CAN_RAGDOLL(ped_, FALSE);
    place(ped_, pos, 0);
    ENTITY::SET_ENTITY_HEADING(ped_, heading * kHeadingScale);
    return true;
}

void Puppet::setPaused(bool paused) {
    if (pausePed_.active == paused && (paused || !pauseCar_.active)) return;
    const Entity local = activeLocalPed();
    if (paused && (!alive() || ped_ == local)) return;
    const auto transition = [paused](Entity e, PauseFreeze& state, bool streaming) {
        if (!e.valid() || !ENTITY::DOES_ENTITY_EXIST(e)) { state = {}; return; }
        const bool held = streaming || (paused && ENTITY::_IS_ENTITY_FROZEN(e));
        const auto action = state.step(paused, held);
        if (action == FreezeAction::Freeze) {
            ENTITY::SET_ENTITY_VELOCITY(e, Vector3{});
            ENTITY::FREEZE_ENTITY_POSITION(e, TRUE);
        } else if (action == FreezeAction::Thaw) {
            ENTITY::FREEZE_ENTITY_POSITION(e, FALSE);
        }
    };
    if (paused) { endPosture(); poses_.stop(ped_); }
    transition(ped_, pausePed_, farParked_ || collisionFrozen_);
    const bool localRide = paused && seated_ && veh_.valid() && local.valid() &&
                           PED::IS_PED_IN_ANY_VEHICLE(local, FALSE, FALSE, FALSE) &&
                           PED::GET_VEHICLE_PED_IS_USING(local, FALSE) == veh_;
    if (pauseCar_.active || (paused && seated_ && !sharedCar_ && veh_.valid() && !localRide))
        transition(veh_, pauseCar_, false);
    lastApply_ = lastOrder_ = 0;
    haveTarget_ = snapped_ = placed_ = false;
    error_ = errorZ_ = gait_ = 0;
}

void Puppet::endPosture() {
    if ((crouching_ || leaning_) && alive() && !borrowed_ && ped_ != activeLocalPed()) {
        if (crouching_) TASK::TASK_SET_CROUCH_MOVEMENT(ped_, 0, FALSE);
        if (leaning_ && !aiming_) TASK::TASK_STAND_STILL(ped_, 100);
    }
    crouching_ = leaning_ = false;
}

Entity Puppet::release() {
    setPaused(false);
    endPosture();
    if (farParked_ || collisionFrozen_) {
        if (alive()) {
            ENTITY::FREEZE_ENTITY_POSITION(ped_, FALSE);
            ENTITY::SET_ENTITY_COLLISION(ped_, TRUE, TRUE, FALSE);
            ENTITY::SET_ENTITY_VISIBLE(ped_, TRUE);
            ENTITY::SET_ENTITY_ALPHA(ped_, 255, FALSE);
        }
        farParked_ = false;
        collisionFrozen_ = false;
    }
    poses_.stop(ped_);
    const Entity e = ped_;
    if (e.valid()) entityUntrack(e);
    ped_ = Entity{};
    borrowed_ = false;
    destroy();  // its car and state; the ped is no longer its
    return e;
}

void Puppet::take(Entity body, Vec3 pos, float heading, bool keep) {
    destroy();
    if (!body.valid() || !ENTITY::DOES_ENTITY_EXIST(body)) return;
    ped_ = body;
    keep_ = keep;
    if (!keep) entityTrack(ped_);
    setupPed();
    place(ped_, pos, 0);
    ENTITY::SET_ENTITY_HEADING(ped_, heading * kHeadingScale);
}

SpawnStep Puppet::spawn(uint64_t model, Vec3 pos, float heading) {
    if (prewarmModel64(model, nowMs()) == WarmState::Loading) return SpawnStep::Pending;
    if (!pedSpawn_.pending()) destroy();  // the old one goes when the new one is asked for
    Entity p;
    const SpawnStep step = pedSpawn_.step(Thing::Ped, model, toGame(pos), heading * kHeadingScale, p);
    if (step != SpawnStep::Ready) return step;
    ped_ = p;
    entityTrack(ped_);  // gone with LuzLink on a reload (Insert), no puppet left standing
    setupPed();
    return step;
}

void Puppet::setupPed() {
    if (!keep_ && !PERSCHAR::_GET_PERSCHAR_INDEX_FROM_PED_INDEX(ped_).valid())
        PED::SET_PED_CAN_BE_KNOCKED_OFF_VEHICLE(ped_, 1);
    ENTITY::SET_ENTITY_AS_MISSION_ENTITY(ped_, TRUE, TRUE);  // the game does not clean it up
    PED::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(ped_, TRUE);  // does not flee, fight or react on its own
    PED::SET_PED_KEEP_TASK(ped_, TRUE);
    keepInvincible();                                       // damage comes over the wire (S5.6), never subtracted locally
    PED::SET_PED_CAN_RAGDOLL(ped_, FALSE);                  // falls over only when the player does (below)
    // A spawned lead comes up hidden (visible off, alpha 0) but fully dressed: shown, it is the whole character
    // (T32, 2026-12-12). That was T07's "only the name tag".
    ENTITY::SET_ENTITY_VISIBLE(ped_, TRUE);
    ENTITY::SET_ENTITY_ALPHA(ped_, 255, FALSE);
}

void Puppet::keepInvincible() {
    if (!alive()) return;
    // Invincible prevents local death/HP loss, while CAN_BE_DAMAGED=TRUE keeps hit detection active for S5.6.
    ENTITY::SET_ENTITY_INVINCIBLE(ped_, TRUE);
    ENTITY::SET_ENTITY_CAN_BE_DAMAGED(ped_, TRUE);
    const int maxHp = ENTITY::GET_ENTITY_MAX_HEALTH(ped_, FALSE);
    if (maxHp > 0 && ENTITY::GET_ENTITY_HEALTH(ped_) < maxHp)
        ENTITY::SET_ENTITY_HEALTH(ped_, maxHp, Entity{}, FALSE, FALSE);
}

void Puppet::setVitals(const VitalsState& v) {
    remoteVitals_ = v;
    haveVitals_ = true;
}

bool Puppet::pollHit(Entity local, uint32_t now, PuppetHit& out, Entity* damagerOut) {
    if (!alive()) return false;
    const bool byLocal =
        local.valid() && ENTITY::HAS_ENTITY_BEEN_DAMAGED_BY_ENTITY(ped_, local, FALSE, FALSE) != FALSE;
    const bool byAny = byLocal || ENTITY::HAS_ENTITY_BEEN_DAMAGED_BY_ANY_PED(ped_) != FALSE;
    if (!byAny) return false;

    out = PuppetHit{};
    out.timeMs = now;
    out.byLocalPlayer = byLocal;
    const Entity damager = byLocal ? local : ENTITY::GET_LAST_ENTITY_TO_DAMAGE_ENTITY(ped_);
    if (damagerOut) *damagerOut = damager;
    alignas(16) uint32_t weaponBuf[4] = {};
    if (damager.valid()) {
        const float dmg =
            ENTITY::_GET_LAST_DAMAGE_DEALT_BY_ENTITY(ped_, damager, reinterpret_cast<uint64_t>(weaponBuf));
        if (std::isfinite(dmg) && dmg > 0.f && dmg < 1e6f) out.damage = dmg;
        out.weapon = weaponBuf[0];
    }
    alignas(16) int32_t boneBuf[4] = {};
    if (PED::GET_PED_LAST_DAMAGE_BONE(ped_, reinterpret_cast<uint64_t>(boneBuf))) out.bone = boneBuf[0];

    ENTITY::CLEAR_ENTITY_LAST_DAMAGE_ENTITY(ped_);
    // No CLEAR_PED_LAST_DAMAGE_BONE: in VI that hash is _CLEAR_PED_PATH_PROFILE_OVERRIDE (natives check 2026-12-13).
    if (hitLogs_ < 16 && (!lastHitLogAt_ || timeDiff(now, lastHitLogAt_) >= 500)) {
        hitLogs_++;
        lastHitLogAt_ = now;
        char b[200];
        std::snprintf(b, sizeof(b),
                      "LuzLink: vitals: puppet hit observed (invincible, S5.6 hook): local=%d dmg=%.1f weapon=0x%08X bone=%d",
                      out.byLocalPlayer ? 1 : 0, out.damage, out.weapon, out.bone);
        logLine(b);
    }
    return true;
}

bool Puppet::alive() const { return ped_.valid() && ENTITY::DOES_ENTITY_EXIST(ped_); }

bool Puppet::ensureVehicle(const VehicleState& v, const Description* vehDesc) {
    if (veh_.valid() && vehId_ == v.id && vehModel_ == v.model && ENTITY::DOES_ENTITY_EXIST(veh_)) {
        vehSpawn_.cancel();
        return true;
    }
    if (prewarmModel64(v.model, nowMs()) == WarmState::Loading) return false;
    if (seated_ && alive()) TASK::CLEAR_PED_TASKS_IMMEDIATELY(ped_, FALSE, FALSE);  // out first: the old car goes
    if (veh_.valid() && !sharedCar_) deleteEntity(veh_);
    sharedCar_ = false;
    veh_ = {};
    seated_ = false;
    Vehicle car{};
    if (vehSpawn_.step(Thing::Vehicle, v.model, toGame(v.pos), v.rot.z * (kPi / 180.f), car) != SpawnStep::Ready)
        return false;  // spawnVehicle takes radians
    veh_ = car;
    entityTrack(veh_);
    vehModel_ = v.model;
    vehId_ = v.id;
    ENTITY::SET_ENTITY_AS_MISSION_ENTITY(veh_, TRUE, TRUE);
    ENTITY::SET_ENTITY_INVINCIBLE(veh_, TRUE);
    VEHICLE::SET_VEHICLE_ENGINE_ON(veh_, TRUE, TRUE, FALSE);
    if (vehDesc && vehDesc->kind == Thing::Vehicle && vehDesc->model == v.model) {
        applyVehicleModsBridge(veh_, vehDesc->presetHash, vehDesc->modItems, vehDesc->dirt);
    }
    return true;
}

// P1 places the car every frame. P2 drives it by its velocity (plus a pull towards where it should be, at most 6 m/s)
// and places it only when it is 8 m off: placed every frame the wheels never turned and it slid (T10c, 2026-12-12).
// The handbrake stays off, as the puppet at the wheel has no driving task of its own.
bool Puppet::applyVehicle(const VehicleState& v, Vec3 at, PuppetMode mode) {
    const VehicleProfile vprof = vehicleProfile(VehicleDetailController::classifyModel(v.model));
    if (!vprof.isAir && !vprof.isWater && ecs::canSetVehicleHandbrake(veh_)) VEHICLE::SET_VEHICLE_HANDBRAKE(veh_, FALSE);
    const Vec3 miss = v.pos - at;
    const float dist = length(miss);
    const bool distant = !haveTarget_ || dist > vprof.snapDistanceM;
    if (mode == PuppetMode::Teleport || distant) {
        if (mode != PuppetMode::Teleport && haveTarget_) snapped_ = true;
        place(veh_, v.pos, vehBias_);
        ENTITY::SET_ENTITY_ROTATION(veh_, toGame(rotDegToRad(v.rot)), 2, FALSE);
        ENTITY::SET_ENTITY_VELOCITY(veh_, toGame(v.vel));
        return true;
    }
    // 1.3: gentle excess-only catch-up above 3.0 m so fast-driving cars converge before triggering mirror DESYNC,
    // while < 3.0 m remains pure velocity driving so wheels spin naturally without sliding (T10c).
    if (dist >= 3.0f) {
        const float excess = dist - 2.5f;
        const float nudge = std::min(0.65f, excess * 0.22f);
        const Vec3 stepPos = at + miss * (nudge / dist);
        ENTITY::SET_ENTITY_COORDS_NO_OFFSET(veh_, toGame(stepPos), TRUE, TRUE, FALSE, -1.f);
    }
    Vec3 pull = miss * vprof.pullGain;
    const float maxPull = vprof.isAir ? 14.f : (dist >= 3.0f ? 9.f : 6.f);
    const float p = length(pull);
    if (p > maxPull) pull = pull * (maxPull / p);
    pull.z *= vprof.pullZScale;
    // At most 20 deg/frame on ground (35 deg/frame for aircraft aerobatics): prevents single-frame flips (T10d).
    const float maxStep = vprof.isAir ? 35.f : 20.f;
    const Vec3 now = rotRadToDeg(fromGame(ENTITY::GET_ENTITY_ROTATION(veh_, 2)));
    auto step = [maxStep](float from, float to) {
        const float d = std::remainder(to - from, 360.f);
        return from + std::fmax(-maxStep, std::fmin(maxStep, d));
    };
    ENTITY::SET_ENTITY_ROTATION(
        veh_, toGame(rotDegToRad(Vec3{step(now.x, v.rot.x), step(now.y, v.rot.y), step(now.z, v.rot.z)})), 2,
        FALSE);
    ENTITY::SET_ENTITY_VELOCITY(veh_, toGame(v.vel + pull));
    // Its turn comes from the rotation set above; a spin left from the physics would rock it until the next frame.
    ENTITY::SET_ENTITY_ANGULAR_VELOCITY(veh_, Vector3{});
    return false;
}

Vec3 Puppet::position() const {
    if (!alive()) return {};
    return fromGame(ENTITY::GET_ENTITY_COORDS(seated_ && veh_.valid() ? veh_ : ped_, FALSE));
}

void Puppet::apply(const PedState& told, const VehicleState* veh, PuppetMode mode, Entity local,
                   const Animation& pose, const GestureReader& gestures, Entity sharedCar,
                   const Description* vehDesc, bool waitSharedCar) {
    if (testPaused && alive()) return;
    // Crouching is a way to hold oneself, not a way to move: it walks as before, only lower.
    PedState s = told;
    const bool lowWanted = told.move == Move::Duck && crouch_;
    if (lowWanted) {
        const float v = lengthXY(told.vel);
        s.move = v < 0.25f ? Move::Still : v < 2.6f ? Move::Walk : Move::Run;
    }
    if (!alive()) return;
    keepInvincible();
    if (sharedCar.valid() || s.move != Move::Vehicle || !veh) {
        vehSpawn_.cancel();
    }
    if (sharedCar.valid() || s.move != Move::Vehicle) {
        sharedCarWaitAt_ = 0;
    }
    if (boarding_.car && (s.move != Move::Vehicle || !veh || sharedCar != veh_ ||
                          boarding_.car != s.vehicle || !ENTITY::DOES_ENTITY_EXIST(veh_))) {
        TASK::CLEAR_PED_TASKS(ped_, FALSE, FALSE);
        boarding_ = {};
        lastWarpRetryAt_ = 0;
        lastOrder_ = 0;
    }
    if (sharedCar_ && (!ENTITY::DOES_ENTITY_EXIST(veh_) || (veh && sharedCar != veh_))) {
        veh_ = {};
        sharedCar_ = seated_ = false;
        seatedSeat_ = -2;
        leaving_ = 0;
    }
    if (sharedCar.valid() && veh && (!sharedCar_ || veh_ != sharedCar)) {
        if (veh_.valid() && !sharedCar_) deleteEntity(veh_);
        veh_ = sharedCar;
        vehId_ = veh->id;
        vehModel_ = veh->model;
        sharedCar_ = true;
        seated_ = false;
        seatedSeat_ = -2;
        leaving_ = 0;
    }
    // The parked lead stayed unseen though shown once (T18b: visible 0, collision off). Shown again every frame the
    // game hid it, and after 1.5 s the log says what came of it (visible now, and how often the game hid it again).
    if (!borrowed_ && !ENTITY::IS_ENTITY_VISIBLE(ped_)) {  // our own: shown again should anything hide it
        ENTITY::SET_ENTITY_VISIBLE(ped_, TRUE);
        ENTITY::SET_ENTITY_ALPHA(ped_, 255, FALSE);
    }
    if (borrowed_ && parked_) {
        if (!ENTITY::IS_ENTITY_VISIBLE(ped_)) {
            ENTITY::SET_ENTITY_VISIBLE(ped_, TRUE);
            ++rehidden_;
        }
        if (ENTITY::GET_ENTITY_COLLISION_DISABLED(ped_)) ENTITY::SET_ENTITY_COLLISION(ped_, TRUE, TRUE, FALSE);
        if (!adoptedAt_) adoptedAt_ = nowMs() ? nowMs() : 1;
        if (!reported_ && timeDiff(nowMs(), adoptedAt_) > 1500) {
            reported_ = true;
            const Vec3 at = fromGame(ENTITY::GET_ENTITY_COORDS(ped_, FALSE));
            char note[200];
            std::snprintf(note, sizeof note,
                          "after 1.5 s: visible %d, to script %d, collision %s, hidden again %d times, at %.0f %.0f %.0f",
                          ENTITY::IS_ENTITY_VISIBLE(ped_) != 0, ENTITY::IS_ENTITY_VISIBLE_TO_SCRIPT(ped_) != 0,
                          ENTITY::GET_ENTITY_COLLISION_DISABLED(ped_) ? "off" : "on", rehidden_, at.x, at.y, at.z);
            laterNote_ = note;
        }
    }
    // OV-29: keep ped globally collidable whenever not intentionally far-parked/frozen/seated.
    if (!farParked_ && !collisionFrozen_ && !seated_ && ENTITY::GET_ENTITY_COLLISION_DISABLED(ped_))
        ENTITY::SET_ENTITY_COLLISION(ped_, TRUE, TRUE, FALSE);
    if (local.valid()) {  // the puppet drives your path a moment later: it must not hit you, nor your car
        ENTITY::SET_ENTITY_NO_COLLISION_ENTITY(ped_, local, FALSE);
        if (veh_.valid() && !sharedCar_) ENTITY::SET_ENTITY_NO_COLLISION_ENTITY(veh_, local, FALSE);
        const Entity localVeh =
            PED::IS_PED_IN_ANY_VEHICLE(local, FALSE, FALSE, FALSE) ? PED::GET_VEHICLE_PED_IS_USING(local, FALSE) : Entity{};
        if (localVeh.valid() && localVeh != veh_) {
            ENTITY::SET_ENTITY_NO_COLLISION_ENTITY(ped_, localVeh, FALSE);
            if (veh_.valid()) ENTITY::SET_ENTITY_NO_COLLISION_ENTITY(veh_, localVeh, FALSE);
        }
    }
    // How far the last order missed (for the HUD): where it stands now against where it was sent.
    const Vec3 at = fromGame(ENTITY::GET_ENTITY_COORDS(seated_ && veh_.valid() ? veh_ : ped_, FALSE));
    const Vec3 off = at - lastTarget_;
    error_ = haveTarget_ ? length(Vec3{off.x, off.y, 0}) : 0;  // across the ground
    errorZ_ = haveTarget_ ? off.z : 0;
    // What placing left over in height (only where it placed last frame, on level going): learnt into the bias.
    if (haveTarget_ && placed_ && std::fabs(lastVelZ_) < 1.f && std::fabs(off.z) < 2.f) {
        float& bias = seated_ ? vehBias_ : pedBias_;
        bias = std::fmax(-2.f, std::fmin(2.f, bias + 0.3f * off.z));
    }
    placed_ = false;
    snapped_ = false;
    if (give_.pending()) {
        const SpawnStep given = give_.step(ped_, give_.weapon());
        if (given == SpawnStep::Ready) {
            WEAPON::SET_CURRENT_PED_WEAPON(ped_, weapon_, TRUE, 0, FALSE, FALSE, 0);
            WEAPON::SET_PED_INFINITE_AMMO_CLIP(ped_, TRUE);
        } else if (given == SpawnStep::Failed) {
            logLine("LuzLink: combat: the game refused the puppet's weapon");
        }
    }
    if (equipPending_ && weapon_ != 0 && weapon_ != 0xFFFFFFFF && !seated_) {
        if (WEAPON::GET_SELECTED_PED_WEAPON(ped_) == weapon_) {
            equipPending_ = false;
        } else {
            const uint32_t eqNow = nowMs();
            if (timeDiff(eqNow, equipDeadlineMs_) >= 0) {
                equipPending_ = false;
            } else if (timeDiff(eqNow, equipRetryAtMs_) >= 0) {
                equipRetryAtMs_ = eqNow + 100u;
                if (!equipRegave_ && !give_.pending() && timeDiff(eqNow, equipRegiveAtMs_) >= 0 &&
                    !WEAPON::HAS_PED_GOT_WEAPON(ped_, weapon_, 0, FALSE)) {
                    give_.step(ped_, weapon_);
                    equipRegave_ = true;
                }
                WEAPON::SET_CURRENT_PED_WEAPON(ped_, weapon_, TRUE, 0, FALSE, FALSE, 0);
                WEAPON::SET_PED_INFINITE_AMMO_CLIP(ped_, TRUE);
            }
        }
    }
    stepAim(s);

    if ((crouching_ && !lowWanted) || (leaning_ && (s.move != Move::Cover || aiming_)) || mode != PuppetMode::Velocity || seated_)
        endPosture();
    if (mode == PuppetMode::Velocity && !borrowed_ && !seated_ && alive()) {
        const uint32_t t = nowMs();
        const float head = headHeight(ped_);
        if (!crouching_ && head > 0.f && head < 0.8f && ground(s.move)) figureTall_ = std::max(figureTall_ - 0.0002f, head);
        if (lowWanted && !PED::IS_PED_RAGDOLL(ped_)) {
            if (!crouching_) {
                crouching_ = true;
                crouchAt_ = t;
                crouchTold_ = false;
                if (nativeExists(0x19790927DA74AB5Dull)) TASK::TASK_SET_CROUCH_MOVEMENT(ped_, 1, TRUE);
            }
            const bool lowNow = headKnown(head) && head < figureTall_ * 0.84f;
            if (!crouchTold_ && timeDiff(t, crouchAt_) >= 1200) {
                crouchTold_ = true;
                if (!lowNow && headKnown(head)) ++crouchFails_;
                if (crouchLogs_ < 16) {
                    ++crouchLogs_;
                    char b[144];
                    std::snprintf(b, sizeof(b), "LuzLink: puppet: crouches with the partner: %s, head %.2f m, standing %.2f m",
                                  lowNow ? "yes" : "no", head, figureTall_);
                    shareLog(b);
                }
            }
            // The crouched walk does not take: at least duck while standing still.
            if (!lowNow && headKnown(head) && crouchTold_ && crouchFails_ > 0 && !aiming_ && s.move == Move::Still &&
                (!lastOrder_ || timeDiff(t, lastOrder_) >= 400)) {
                lastOrder_ = t ? t : 1u;
                TASK::TASK_DUCK(ped_, 450);
            }
        }
    }
    if (s.move != Move::Ragdoll) ragRequested_ = false, ragAt_ = 0, ragSince_ = 0;
    else if (!ragSince_) ragSince_ = nowMs() ? nowMs() : 1u;
    if (!ground(s.move) || aiming_ || borrowed_ || seated_ || mode != PuppetMode::Velocity)
        poses_.stop(ped_);
    if (s.move == Move::Vehicle && veh && s.vehicle == veh->id) {
        lastMove_ = Move::Vehicle;
        if (!sharedCar_) {
            if (waitSharedCar) {
                const uint32_t tNow = nowMs();
                if (!sharedCarWaitAt_) sharedCarWaitAt_ = tNow ? tNow : 1u;
                if (timeDiff(tNow, sharedCarWaitAt_) < 1200) return;
            }
            if (!ensureVehicle(*veh, vehDesc)) return;
        }
        const int seat = s.seat == kNoSeat ? -1 : static_cast<int>(s.seat) - 1;
        if (seat < kSeatDriver || seat > kSeatMaxPassenger) return;
        const bool seatChanged = seated_ && (seat != seatedSeat_);
        if (seated_ && !seatChanged) {
            // OV-24: verify puppet is still genuinely seated inside veh_ on the expected seat.
            const bool stillInVeh =
                PED::IS_PED_IN_ANY_VEHICLE(ped_, FALSE, FALSE, FALSE) != FALSE &&
                PED::GET_VEHICLE_PED_IS_USING(ped_, FALSE) == veh_;
            const bool seatOk = !sharedCar_ || VEHICLE::GET_PED_IN_VEHICLE_SEAT(veh_, seat) == ped_;
            if (!stillInVeh || !seatOk) {
                const uint32_t pt = nowMs();
                if (seat == kSeatDriver) pulledAt_ = pt ? pt : 1u, pulledFrom_ = veh_;
                if (pullLogs_ < 16) {
                    ++pullLogs_;
                    char b[200];
                    std::snprintf(b, sizeof(b), "LuzLink: puppet: pulled off seat %d (in the car %d, on the seat %d); you: %.1f m away, dragging %d, getting in %d",
                                  seat, stillInVeh ? 1 : 0, seatOk ? 1 : 0, length(fromGame(ENTITY::GET_ENTITY_COORDS(local, FALSE)) - at),
                                  PED::IS_PED_JACKING(local) ? 1 : 0, PED::IS_PED_GETTING_INTO_A_VEHICLE(local) ? 1 : 0);
                    shareLog(b);
                }
                seated_ = false;
                seatedSeat_ = -2;
            }
        }
        if (!seated_ || seatChanged) {
            const Entity occupant = sharedCar_ ? VEHICLE::GET_PED_IN_VEHICLE_SEAT(veh_, seat) : Entity{};
            if (occupant.valid() && occupant != ped_) {
                if (seatLogs_ < 40 && !seatBlockedAt_) {
                    ++seatLogs_;
                    char b[160];
                    std::snprintf(b, sizeof(b), "LuzLink: puppet: seat %d of car %u is taken by %s", seat,
                                  unsigned(s.vehicle), occupant == local ? "you" : "somebody");
                    logLine(b);
                }
                if (boarding_.car) TASK::CLEAR_PED_TASKS(ped_, FALSE, FALSE);
                boarding_ = {};
                lastWarpRetryAt_ = 0;
                // An NPC still in the seat the partner has taken (thrown out in the partner's game only): out it goes.
                const uint32_t bt = nowMs();
                if (!seatBlockedAt_) seatBlockedAt_ = bt ? bt : 1u;
                if (occupant != local && timeDiff(bt, seatBlockedAt_) >= 1000 && !PED::IS_PED_A_PLAYER(occupant)) {
                    seatBlockedAt_ = bt ? bt : 1u;
                    logLine("LuzLink: puppet: its seat was taken by an NPC, which gets out");
                    TASK::CLEAR_PED_TASKS_IMMEDIATELY(occupant, FALSE, FALSE);
                }
                return;
            }
            // On its way in already, with the partner: let it open the door and sit down, unless the car drives off.
            if (enterCar_.valid() && enterCar_ == veh_ && enterSeat_ == seat && !seated_ && occupant != ped_ &&
                timeDiff(nowMs(), enterAt_) < 6000 && ENTITY::GET_ENTITY_SPEED(veh_) < 3.f) {
                lastVelZ_ = veh->vel.z;
                lastTarget_ = veh->pos;
                haveTarget_ = true;
                return;
            }
            const bool natural =
                sharedCar_ && !borrowed_ && !keep_ && !seated_ && seat >= 0 && !enterCar_.valid();
            const Vec3 carAt = veh_.valid() ? fromGame(ENTITY::GET_ENTITY_COORDS(veh_, FALSE)) : veh->pos;
            const float carSpeed = natural ? ENTITY::GET_ENTITY_SPEED(veh_) : 0.f;
            const float boardDist = length(at - carAt);
            // OV-29: warp immediately if the vehicle is pulling away or the puppet lags too far behind to walk up.
            const float stepSpeed =
                (natural && boarding_.car == s.vehicle && boarding_.seat == seat &&
                 ((carSpeed >= 1.5f && boardDist > 4.5f) || boardDist > 7.5f))
                    ? 3.5f
                    : carSpeed;
            const uint32_t bNow = nowMs();
            const auto step = boarding_.step(natural ? s.vehicle : 0, seat, stepSpeed, occupant == ped_, bNow);
            if (step == BoardingStep::Start) {
                lastWarpRetryAt_ = 0;
                TASK::CLEAR_PED_TASKS(ped_, FALSE, FALSE);
                TASK::TASK_ENTER_VEHICLE(ped_, veh_, static_cast<int>(Boarding::kTimeoutMs), seat, 3.f, 1);
                lastOrder_ = 0;
                lastVelZ_ = veh->vel.z;
                lastTarget_ = veh->pos;
                haveTarget_ = true;
                return;
            }
            if (step == BoardingStep::Wait) {
                lastVelZ_ = veh->vel.z;
                lastTarget_ = veh->pos;
                haveTarget_ = true;
                return;
            }
            int usedSeat = seat;
            if (step == BoardingStep::Warp) {
                if (lastWarpRetryAt_ && timeDiff(bNow, lastWarpRetryAt_) < 200) {
                    lastVelZ_ = veh->vel.z;
                    lastTarget_ = veh->pos;
                    haveTarget_ = true;
                    return;
                }
                // Cancel the old go-to / enter task before warping so it cannot stick outside or drive the car.
                if (!borrowed_ || boarding_.car) TASK::CLEAR_PED_TASKS_IMMEDIATELY(ped_, FALSE, FALSE);
                ENTITY::SET_ENTITY_VELOCITY(ped_, Vector3{});
                lastOrder_ = 0;
                if (boardDist > 4.0f) {
                    const Vec3 nearDoor = carAt + Vec3{1.5f, 0.f, 0.25f};
                    ENTITY::SET_ENTITY_COORDS_NO_OFFSET(ped_, toGame(nearDoor), FALSE, FALSE, FALSE, -1.f);
                }
                // No canUsePedSeat here: a ped has that part only while it sits, so someone on foot was never put in,
                // and the partner's car drove on without a driver.
                {
                    PED::SET_PED_INTO_VEHICLE(ped_, veh_, seat);
                    const bool firstOk =
                        PED::IS_PED_IN_ANY_VEHICLE(ped_, FALSE, FALSE, FALSE) != FALSE &&
                        PED::GET_VEHICLE_PED_IS_USING(ped_, FALSE) == veh_;
                    if (!firstOk && sharedCar_ && seat >= 0) {
                        const int maxPass = std::clamp(VEHICLE::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(veh_), 0,
                                                       static_cast<int>(kSeatMaxPassenger));
                        for (int alt = 0; alt < maxPass; ++alt) {
                            if (alt == seat) continue;
                            const Entity altOcc = VEHICLE::GET_PED_IN_VEHICLE_SEAT(veh_, alt);
                            if (altOcc.valid() && altOcc != ped_) continue;
                            PED::SET_PED_INTO_VEHICLE(ped_, veh_, alt);
                            if (PED::IS_PED_IN_ANY_VEHICLE(ped_, FALSE, FALSE, FALSE) != FALSE &&
                                PED::GET_VEHICLE_PED_IS_USING(ped_, FALSE) == veh_) {
                                usedSeat = alt;
                                break;
                            }
                        }
                    }
                }
                if (!sharedCar_ || usedSeat == -1) VEHICLE::SET_VEHICLE_ENGINE_ON(veh_, TRUE, TRUE, FALSE);
                // OV-24 / OV-29: never commit seated_ = true unless the engine actually placed the ped inside veh_.
                const bool inVehNow =
                    PED::IS_PED_IN_ANY_VEHICLE(ped_, FALSE, FALSE, FALSE) != FALSE &&
                    PED::GET_VEHICLE_PED_IS_USING(ped_, FALSE) == veh_;
                if (!inVehNow) {
                    if (++warpFails_ == 5 || warpFails_ == 40) {
                        char b[160];
                        std::snprintf(b, sizeof(b), "LuzLink: puppet: not in seat %d of car %u after %u tries", seat,
                                      unsigned(s.vehicle), warpFails_);
                        shareLog(b);
                    }
                    lastWarpRetryAt_ = bNow ? bNow : 1u;
                    boarding_ = {natural ? static_cast<NetId>(s.vehicle) : NetId{0}, seat,
                                 bNow - Boarding::kTimeoutMs};
                    lastVelZ_ = veh->vel.z;
                    lastTarget_ = veh->pos;
                    haveTarget_ = true;
                    return;
                }
                lastWarpRetryAt_ = 0;
            }
            if (seatLogs_ < 40) {
                ++seatLogs_;
                char b[160];
                std::snprintf(b, sizeof(b), "LuzLink: puppet: sits in seat %d of car %u (%u failed tries)", usedSeat,
                              unsigned(s.vehicle), warpFails_);
                logLine(b);
            }
            warpFails_ = 0;
            seatBlockedAt_ = 0;
            enterCar_ = {};
            seated_ = true;
            seatedSeat_ = usedSeat;
        }
        // S5.3: a passenger aiming out of the car, renewed now and then (the point moves with the car).
        if (aimMode_ == AimMode::Vehicle && !borrowed_ && seated_ && (!vehAimAt_ || timeDiff(nowMs(), vehAimAt_) >= 600)) {
            vehAimAt_ = nowMs() ? nowMs() : 1;
            TASK::TASK_VEHICLE_AIM_AT_COORD(ped_, toGame(aim_));
        }
        placed_ = !sharedCar_ && applyVehicle(*veh, at, mode);
        lastVelZ_ = veh->vel.z;
        lastTarget_ = veh->pos;
        haveTarget_ = true;
        return;
    }
    if (seated_) {  // out of the car: it climbs out as you did (T10d: it was put out at once); the car stays
        const uint32_t now = nowMs();
        if (!leaving_) {
            TASK::TASK_LEAVE_VEHICLE(ped_, veh_, 0, Entity{}, 0, 0);
            leaving_ = now ? now : 1;
        }
        const bool inside = veh_.valid() && PED::IS_PED_IN_ANY_VEHICLE(ped_, FALSE, FALSE, FALSE);
        if (inside && timeDiff(now, leaving_) < 3000) {
            lastTarget_ = s.pos;
            haveTarget_ = true;
            return;  // still climbing out
        }
        if (inside) TASK::CLEAR_PED_TASKS_IMMEDIATELY(ped_, FALSE, FALSE);  // three seconds and still in: out at once
        seated_ = false;
        seatedSeat_ = -2;
        leaving_ = 0;
    }

    if (doorCar_.valid() && doorSeat_ >= kSeatDriver && !borrowed_ && !keep_ && !aiming_ &&
        ENTITY::DOES_ENTITY_EXIST(doorCar_)) {
        const uint32_t now = nowMs();
        enterSeen_ = now ? now : 1u;
        const Entity there = VEHICLE::GET_PED_IN_VEHICLE_SEAT(doorCar_, doorSeat_);
        const float away = length(at - fromGame(ENTITY::GET_ENTITY_COORDS(doorCar_, FALSE)));
        if ((enterCar_ != doorCar_ || enterSeat_ != doorSeat_) && away < 10.f && there != local) {
            poses_.stop(ped_);
            TASK::CLEAR_PED_TASKS(ped_, FALSE, FALSE);
            TASK::TASK_ENTER_VEHICLE(ped_, doorCar_, 7000, doorSeat_, 2.f, 1);
            enterCar_ = doorCar_;
            enterSeat_ = doorSeat_;
            enterAt_ = now;
            lastOrder_ = 0;
        }
        if (enterCar_ == doorCar_ && timeDiff(now, enterAt_) < 7000) {
            lastMove_ = s.move;
            lastTarget_ = at;
            haveTarget_ = true;
            return;
        }
    } else if (enterCar_.valid() && timeDiff(nowMs(), enterSeen_) >= 400) {
        // The partner thought better of it.
        TASK::CLEAR_PED_TASKS(ped_, FALSE, FALSE);
        enterCar_ = {};
        enterSeat_ = -2;
        lastOrder_ = 0;
    }

    const Vector3 target = toGame(s.pos);
    const float headingDeg = s.heading * kHeadingScale;  // in the game's unit
    switch (mode) {
    case PuppetMode::Teleport:
        place(ped_, s.pos, pedBias_);
        placed_ = true;
        lastVelZ_ = s.vel.z;
        ENTITY::SET_ENTITY_HEADING(ped_, headingDeg);
        ENTITY::SET_ENTITY_VELOCITY(ped_, toGame(s.vel));
        break;
    case PuppetMode::Velocity: {
        const uint32_t now = nowMs();
        const float dt = lastApply_ ? std::min(.1f, std::max<int32_t>(0, timeDiff(now, lastApply_)) / 1000.f) : 0.f;
        lastApply_ = now ? now : 1;
        const Vec3 miss = s.pos - at;
        const float missXY = lengthXY(miss);
        const auto correction = reconcile(miss, s.vel, dt);
        // Keep task and IK continuity on a soft correction. Only a hard correction counts as a snap.
        auto correctPosition = [&]() {
            if (correction.mode == Correction::HardSnap) {
                place(ped_, s.pos, pedBias_);
                ENTITY::SET_ENTITY_VELOCITY(ped_, toGame(s.vel));
                snapped_ = true;
                return true;
            }
            if (correction.mode == Correction::SmoothLerp && length(correction.displacement) > 0.f)
                ENTITY::SET_ENTITY_COORDS_NO_OFFSET(ped_, toGame(at + correction.displacement), TRUE, TRUE, FALSE, -1.f);
            return false;
        };
        const bool rag = s.move == Move::Ragdoll;
        // Taken away while it still lies or gets up, this puts it back on its feet at once: only when it stands again.
        if (rag) PED::SET_PED_CAN_RAGDOLL(ped_, TRUE);
        else if (!PED::IS_PED_RAGDOLL(ped_) && !TASK::IS_PED_GETTING_UP(ped_)) PED::SET_PED_CAN_RAGDOLL(ped_, FALSE);
        const bool busy = PED::IS_PED_RAGDOLL(ped_) || TASK::IS_PED_GETTING_UP(ped_) ||
                          PED::IS_PED_CLIMBING(ped_) || PED::IS_PED_VAULTING(ped_) || ENTITY::IS_ENTITY_IN_AIR(ped_);
        if (actionMove(s.move)) {
            const bool water = s.move == Move::Swim || s.move == Move::Dive;
            const bool low = s.move == Move::Duck || s.move == Move::Cover;
            const Order order = motionOrder(lastMove_, s.move);
            // Down as long as the partner is: the game's request lasts three quarters of a second at most. In the air too,
            // or nobody ever fell off anything.
            // A stumble the partner catches at once is no fall: on this side it would be a whole second on the ground.
            if (rag && rag_ && !borrowed_ && timeDiff(now, ragSince_) >= 220 && nativeExists(0x54B629567F80CD9Aull) &&
                (!ragAt_ || timeDiff(now, ragAt_) >= 400)) {
                // Renewed before it runs out, so that it lies as long as the partner does and gets up with them.
                if (!PED::IS_PED_RAGDOLL(ped_)) {
                    if (length(miss) > 1.5f) place(ped_, s.pos, pedBias_);
                    ENTITY::SET_ENTITY_VELOCITY(ped_, toGame(s.vel));
                } else if (length(miss) > 5.f) {
                    place(ped_, s.pos, pedBias_);
                }
                ragAt_ = now ? now : 1u;
                alignas(16) auto request = ragdollRequest();
                const bool accepted =
                    PED::_REQUEST_RAGDOLL_FOR_PED(ped_, reinterpret_cast<Any>(request.data())) != FALSE;
                if (!ragRequested_ && ragLogs_ < 20) {
                    ++ragLogs_;
                    logLine(accepted ? "LuzLink: B05 ragdoll accepted" : "LuzLink: B05 ragdoll refused");
                }
                ragRequested_ = true;
            }
            // B04 is explicitly enabled per installation, never by a packet.
            // Defer entry if the engine still owns the ped on the first frame.
            if (!borrowed_ && !busy && !aiming_ && !leaning_ && !crouching_) {
                if (s.move == Move::Duck && crouch_ && nativeExists(0x19790927DA74AB5Dull)) {
                    TASK::TASK_SET_CROUCH_MOVEMENT(ped_, 1, TRUE);
                    crouching_ = true;
                } else if (s.move == Move::Cover && cover_ && nativeExists(0x941E0131BE8DC6C1ull)) {
                    ENTITY::SET_ENTITY_HEADING(ped_, headingDeg);
                    TASK::TASK_PUT_PED_DIRECTLY_INTO_COVER(ped_, target, -1, FALSE, headingDeg, FALSE, FALSE, 0,
                                                          FALSE, FALSE, FALSE);
                    leaning_ = true;
                }
            }
            if (s.move != lastMove_) {
                lastOrder_ = 0;
                if (!borrowed_ && !aiming_ && ecs::canUsePedSky(ped_)) {
                    if (order == Order::SkyDive) TASK::TASK_SKY_DIVE(ped_, FALSE);
                    if (order == Order::Parachute) TASK::TASK_PARACHUTE(ped_, TRUE, FALSE);
                    if (order == Order::Ladder && !busy)
                        TASK::TASK_CLIMB_LADDER(ped_, 1.f, FALSE, FALSE, 0.f, FALSE, target);
                }
                if (!busy && !aiming_) {
                    if (order == Order::Climb || order == Order::Jump)
                        ENTITY::SET_ENTITY_HEADING(ped_, headingDeg);
                    if (order == Order::Climb) TASK::TASK_CLIMB(ped_, FALSE);
                    if (order == Order::Jump) TASK::TASK_JUMP(ped_, FALSE);
                }
            }
            if (!borrowed_ && !aiming_ && !busy && (water || (low && !crouching_ && !leaning_)) && (!lastOrder_ || timeDiff(now, lastOrder_) >= 400)) {
                lastOrder_ = now ? now : 1;
                if (water) {
                    const Vec3 to = s.pos + s.vel * 0.5f;
                    TASK::TASK_GO_TO_COORD_ANY_MEANS(ped_, toGame(to), 1.f, Entity{}, FALSE, 0, 0.f);
                } else {
                    TASK::TASK_DUCK(ped_, 450);
                }
            }
            // Local climbing and falls own their physics. No ordinary walk task can replace them.
            if (!rag && (!busy || water || airborne(s.move) || s.move == Move::Ladder) && !correctPosition() &&
                (!leaning_ || missXY > .6f))
                ENTITY::SET_ENTITY_VELOCITY(ped_, toGame(correction.velocity));
            if (!rag && !busy && !aiming_)
                PED::SET_PED_DESIRED_HEADING(ped_, headingDeg);
            break;
        }
        const bool fallen = s.move == Move::Dead || (haveVitals_ && remoteVitals_.dead());
        if (lastMove_ == Move::Swim || lastMove_ == Move::Dive) {
            if (!borrowed_ && !aiming_ && !busy && !fallen) TASK::TASK_STAND_STILL(ped_, 100);
        }
        const bool down = fallen || busy;
        if (actionMove(lastMove_)) lastOrder_ = 0;
        if (down || pose.pose == Pose::Off) poses_.stop(ped_);
        const bool moving = ground(s.move) && s.move != Move::Still;
        const bool fullBodyPose =
            pose.pose == Pose::Scenario || pose.pose == Pose::Door ||
            (pose.pose == Pose::Item && pose.model != 0 && !moving);
        if (!aiming_ && !borrowed_ && !down && ground(s.move) && pose.pose != Pose::Off && poses_.apply(ped_, pose, gestures, now, at)) {
            if (fullBodyPose) {
                lastOrder_ = 0;
                lastGoPace_ = 0.f;
                // Do not cancel a full-body anchor pose with a go-to or a stand-still task.
                if (pose.pose != Pose::Scenario) {
                    if (!correctPosition() && (length(miss) > .3f || lengthXY(s.vel) > .1f))
                        ENTITY::SET_ENTITY_VELOCITY(ped_, toGame(correction.velocity));
                    if (pose.pose != Pose::Door && pose.pose != Pose::Item)
                        PED::SET_PED_DESIRED_HEADING(ped_, headingDeg);
                }
                break;
            }
        }
        // Its heading in radians from a direction across the ground, by the offset learnt from your own walking
        // (T05: radians; the game counts them anticlockwise, so only the zero point is learnt).
        auto headingOf = [&](Vec3 d) { return std::atan2(d.y, d.x) + headingOffset_; };
        if (moving && !aiming_ && lengthXY(s.vel) > 1.5f) {
            const float d = std::remainder(s.heading * kHeadingScale - std::atan2(s.vel.y, s.vel.x), 2.f * kPi);
            if (std::fabs(std::remainder(d + 1.5707964f, 2.f * kPi)) < 0.7f) {
                offSin_ += (std::sin(d) - offSin_) * 0.05f;
                offCos_ += (std::cos(d) - offCos_) * 0.05f;
                headingOffset_ = std::atan2(offSin_, offCos_);
            }
        }
        Vec3 go{};
        float face = s.heading * kHeadingScale;
        bool steer = false;
        if (!down && !correctPosition() && (moving || missXY > .6f || std::fabs(miss.z) > .45f)) {
            go = correction.velocity;
            // Grounded movement: preserve local Z gravity unless vertical drift > 0.75 m (stairs/drops) so feet
            // stay planted and foot IK never floats or sinks.
            if (ground(s.move) && std::fabs(miss.z) <= 0.75f) {
                const Vec3 curVel = entityVelocity(ped_);
                go.z = curVel.z;
            }
            // Facing: your heading, turned towards the pull by at most 50 degrees while you move, so a small
            // correction never spins it round. Also blend gait whenever moving (even slow walks < 0.8 m/s).
            const float speed = lengthXY(go);
            if (moving) {
                steer = true;
                if (lengthXY(s.vel) > 1.f && speed > 0.8f) {
                    const float d = std::remainder(headingOf(go) - face, 2.f * kPi);
                    face += std::fmax(-0.87f, std::fmin(0.87f, d));
                }
            } else if (speed > 1.2f) {
                face = headingOf(go);
                steer = true;
            }
            // Let TASK_GO_TO_COORD_ANY_MEANS drive natural leg motion on foot; apply velocity nudge
            // only when noticeably lagging behind (>= 1.35 m XY or significant Z correction) so legs never skate.
            if (!moving || missXY >= 0.7f || std::fabs(miss.z) > 0.75f || borrowed_ || aiming_) {
                ENTITY::SET_ENTITY_VELOCITY(ped_, toGame(go));
            }
            if (!borrowed_ && !aiming_) {  // aiming: the aim task walks it
                const uint32_t t = nowMs();
                const Vec3 dir = speed > 0.05f ? Vec3{go.x / speed, go.y / speed, 0.f} : Vec3{std::cos(face), std::sin(face), 0.f};
                const float lookAhead = std::fmax(2.4f, speed * 1.35f);
                const Vec3 to = s.pos + Vec3{dir.x * lookAhead, dir.y * lookAhead, 0.f};
                const float pace =
                    s.move == Move::Sprint ? 3.f : s.move == Move::Run ? 2.f : std::fmax(1.f, std::fmin(3.f, gaitFor(lengthXY(go))));
                const bool paceChanged = std::fabs(pace - lastGoPace_) > 0.65f;
                const bool goalShifted = lengthXY(to - lastGoGoal_) > 2.2f;
                if (!lastOrder_ || timeDiff(t, lastOrder_) >= 900 ||
                    (timeDiff(t, lastOrder_) >= 250 && (paceChanged || goalShifted))) {
                    lastOrder_ = t ? t : 1;
                    lastGoGoal_ = to;
                    lastGoPace_ = pace;
                    TASK::TASK_GO_TO_COORD_ANY_MEANS(ped_, toGame(to), pace, Entity{}, FALSE, 0, 0.f);
                }
            } else if (!borrowed_ && aimMode_ == AimMode::Walking) {
                // S5.3: the walk task that aims. Renewed only when it must be: it needs ~1.5 s to raise the weapon.
                const uint32_t t = nowMs();
                if (aimWalkStale(aimWalk_, at, aim_, PED::_IS_PED_AIMING(ped_) != FALSE, t)) {
                    aimWalk_ = {aimWalkGoal(at, s.pos, go, aim_), aim_, t, true};
                    lastOrder_ = t ? t : 1;
                    const float pace = std::fmax(1.f, std::fmin(2.f, gaitFor(lengthXY(go))));
                    TASK::TASK_GO_TO_COORD_WHILE_AIMING_AT_COORD(ped_, toGame(aimWalk_.goal), toGame(aim_), pace, 0.25f,
                                                                 0, 0, 0u, Entity{});
                }
            }
        } else if (fallen) {
            ENTITY::SET_ENTITY_VELOCITY(ped_, Vector3{});
        }
        // Standing: the game's own aiming stance comes only with the task that walks and aims. Given a goal ahead and held
        // where it is by a pace of nothing, it stands and aims. Where that does not work, the arms are bent (aimArms).
        if (!down && !borrowed_ && aimMode_ == AimMode::Standing && standAimFails_ < 3 && lengthXY(aim_ - at) > 0.5f) {
            const uint32_t t = nowMs();
            const bool on = PED::_IS_PED_AIMING(ped_) != FALSE;
            const Vec3 to = aim_ - at;
            const Vec3 dir = Vec3{to.x, to.y, 0.f} * (1.f / lengthXY(to));
            const bool turned = standAimAt_ && dir.x * standAimDir_.x + dir.y * standAimDir_.y < std::cos(0.45f);
            const bool late = standAimAt_ && !on && timeDiff(t, standAimAt_) >= 2500;
            if (late) ++standAimFails_;
            if (!standAimLogged_ && standAimAt_ && (on || standAimFails_ >= 3)) {
                standAimLogged_ = true;
                shareLog(on ? "LuzLink: combat: standing aim: the game's own stance"
                            : "LuzLink: combat: standing aim: no stance from the game, arms bent instead");
            }
            if (standAimFails_ >= 3) {
                TASK::TASK_STAND_STILL(ped_, 300);
            } else if (!standAimAt_ || turned || late) {
                standAimAt_ = t ? t : 1u;
                standAimDir_ = dir;
                TASK::TASK_GO_TO_COORD_WHILE_AIMING_AT_COORD(ped_, toGame(s.pos + dir * 4.f), toGame(aim_), 0.1f, 0.25f, 0,
                                                             0, 0u, Entity{});
                lastOrder_ = t ? t : 1u;
            }
            if (missXY > 0.12f) ENTITY::SET_ENTITY_VELOCITY(ped_, toGame(correction.velocity));
        }
        if (!down && !snapped_ && !borrowed_ && !aiming_ && !steer && lastOrder_) {  // arrived: stand, no task left
            TASK::TASK_STAND_STILL(ped_, 500);
            lastOrder_ = 0;
            lastGoGoal_ = {};
            lastGoPace_ = 0.f;
        }
        // The gait from the speed it goes, eased over ~0.2 s (floor at 1.0 when walking so legs never freeze).
        const float rawWant = !steer ? 0.f : std::fmax(moving ? 1.f : 0.f, gaitFor(lengthXY(go)));
        const float want = fallen ? 0.f : rawWant;
        gait_ += (want - gait_) * std::fmin(1.f, dt * 5.f);
        TASK::SET_PED_DESIRED_MOVE_BLEND_RATIO(ped_, gait_);
        if (aiming_ && !down && lengthXY(aim_ - at) > 0.5f) face = headingOf(aim_ - at);  // S5.3: at the target
        if (!down) {
            PED::SET_PED_DESIRED_HEADING(ped_, face);
            const float cur = ENTITY::GET_ENTITY_HEADING(ped_);
            const float yawErr = std::fabs(std::remainder(face - cur, 2.f * kPi));
            if (aiming_ || yawErr > 1.15f) {
                ENTITY::SET_ENTITY_HEADING(ped_, turnTowards(cur, face, dt, steer ? 8.f : 4.f));
            }
        }
        break;
    }
    default: break;
    }
    lastMove_ = s.move;
    lastTarget_ = s.pos;
    haveTarget_ = true;
    if (aiming_ && (borrowed_ || !PED::_IS_PED_AIMING(ped_))) aimArms();
    lookAround(local);
}

// S2.5: the head where the partner looks (smoothed via LookSmoother), or directly at your head bone when looking at you.
// Disassembly (docs/research/s28s8.md) proved TASK_LOOK_AT_ENTITY takes RAGE managed pointers (never call with Entity!),
// while SET_IK_TARGET + TASK_CLEAR_LOOK_AT are 100% null-safe.
bool g_lookOn = true;  // [ghost] look=1 (S2.5 re-enabled with LookSmoother, deadzone & S5.3 aim yield)
void setLook(bool on) { g_lookOn = on; }
bool lookEnabled() { return g_lookOn; }

Vec3 entityVelocity(Entity ped) {
    constexpr uint64_t kGetEntitySpeedVector = 0x95BE623A0D24F67Eull;  // ENTITY::GET_ENTITY_SPEED_VECTOR(Entity, FALSE)
    if (!ped.valid() || !ENTITY::DOES_ENTITY_EXIST(ped) || !nativeExists(kGetEntitySpeedVector)) return {};
    return fromGame(lh::invoke<Vector3>(kGetEntitySpeedVector, ped, FALSE));
}

uint32_t activeVoice(Entity ped) {
    constexpr uint64_t kGetAmbientVoiceNameHash = 0xAB0564C417F0A05Full;
    if (!ped.valid() || !ENTITY::DOES_ENTITY_EXIST(ped) || !nativeExists(kGetAmbientVoiceNameHash)) return 0;
    return AUDIO::GET_AMBIENT_VOICE_NAME_HASH(ped);
}

uint32_t lastSpeech(Entity ped) {
    constexpr uint64_t kGetPlayingSpeechContext = 0x56C92433B5671DD7ull;
    if (!ped.valid() || !ENTITY::DOES_ENTITY_EXIST(ped)) return 0;
    if (nativeExists(kGetPlayingSpeechContext)) {
        const uint32_t playing = AUDIO::_GET_PLAYING_SPEECH_CONTEXT(ped);
        if (playing != 0) return playing;
    }
    return AUDIO::_GET_LAST_PLAYED_SPEECH_FOR_PED(ped);
}

// PLAY_PED_AMBIENT_SPEECH_NATIVE (0x04BF3050 -> 0x04C0D280 -> 0x02AAA9E0 -> 0x02A9E610):
// Request struct: +0x10 contextHash, +0x18 variation, +0x1C speechParamHash,
// +0x45 allowRepeat, +0x47 requestedFromScript, +0x4C voiceNameHash ([rdi+0x44] -> 0x008B2630).
bool speak(Entity ped, uint32_t context, uint32_t voiceHash) {
    constexpr uint64_t kSetSpeechDisabledForPed = 0xEF70C8D858ADD389ull;
    constexpr uint64_t kSetIsScriptedSpeechDisabled = 0x1CEEAF1D4D21C514ull;
    if (!context || !ped.valid() || !ENTITY::DOES_ENTITY_EXIST(ped)) return false;
    if (nativeExists(kSetSpeechDisabledForPed)) AUDIO::_SET_SPEECH_DISABLED_FOR_PED(ped, FALSE);
    if (nativeExists(kSetIsScriptedSpeechDisabled)) AUDIO::SET_IS_SCRIPTED_SPEECH_DISABLED(ped, FALSE);
    const uint32_t effectiveVoice = voiceHash != 0 ? voiceHash : activeVoice(ped);
    static constexpr uint32_t kSpeechParams[3] = {
        0x5BDE1482u,  // joaat("SPEECH_PARAMS_FORCE_NORMAL")
        0xB53AC261u,  // joaat("SPEECH_PARAMS_ALLOW_REPEAT")
        0x3CA9FB81u,  // joaat("SPEECH_PARAMS_STANDARD")
    };
    for (uint32_t paramHash : kSpeechParams) {
        alignas(16) uint8_t p[0x60] = {};
        std::memcpy(p + 0x10, &context, 4);
        std::memcpy(p + 0x1C, &paramHash, 4);
        p[0x45] = 1;  // [rsi + 0x1A2]: allow repeat on puppet ped
        p[0x47] = 1;  // requestedFromScript
        if (effectiveVoice != 0) std::memcpy(p + 0x4C, &effectiveVoice, 4);
        if (AUDIO::PLAY_PED_AMBIENT_SPEECH_NATIVE(ped, reinterpret_cast<Any>(p)) != 0) return true;
    }
    return false;
}

void Puppet::lookAround(Entity local) {
    constexpr uint64_t kTaskClearLookAt = 0x4E646976F07FB0E2ull;
    if (aiming_) {
        if (lookWasActive_) {
            lookSmoother_.noteYieldToAim();
            if (nativeExists(kTaskClearLookAt)) TASK::TASK_CLEAR_LOOK_AT(ped_);
            lookWasActive_ = false;
        }
        return;  // S5.3: the head looks where the weapon points
    }
    if (!g_lookOn || !haveAim_ || PED::IS_PED_IN_ANY_VEHICLE(ped_, FALSE, FALSE, FALSE)) {
        if (lookWasActive_) {
            lookSmoother_.reset();
            if (nativeExists(kTaskClearLookAt)) TASK::TASK_CLEAR_LOOK_AT(ped_);
            lookWasActive_ = false;
        }
        return;
    }
    const Vec3 head = fromGame(ENTITY::GET_ENTITY_COORDS(ped_, FALSE)) + Vec3{0, 0, 0.65f};
    Vec3 yours{};
    const bool haveYou = local.valid() && ENTITY::DOES_ENTITY_EXIST(local);
    if (haveYou) yours = fromGame(ENTITY::GET_ENTITY_COORDS(local, FALSE)) + Vec3{0, 0, 0.65f};
    const Look l = lookSmoother_.step(head, ENTITY::GET_ENTITY_HEADING(ped_) * kHeadingScale, head, aim_,
                                      haveYou ? &yours : nullptr, nowMs());
    if (l.atYou != lookAtYou_) {
        lookAtYou_ = l.atYou;
        logLine(l.atYou ? "LuzLink: look: the partner looks at you" : "LuzLink: look: the partner looks away");
    }
    if (!l.on) {
        lookSince_ = 0;
        if (lookWasActive_) {
            if (nativeExists(kTaskClearLookAt)) TASK::TASK_CLEAR_LOOK_AT(ped_);
            lookWasActive_ = false;
        }
        return;
    }
    PED::SET_PED_CAN_HEAD_IK(ped_, TRUE);
    if (l.atYou && haveYou) {
        // Hybrid eye-contact IK directly onto the local player's SKEL_Head bone (31086).
        PED::SET_IK_TARGET(ped_, 1, local, 31086, Vector3{0.f, 0.f, 0.f, 0.f}, 0, 320, 450);
    } else {
        PED::SET_IK_TARGET(ped_, 1, Entity{}, -1, toGame(l.at), 0, 320, 450);
    }
    lookWasActive_ = true;
    if (!lookSince_) lookSince_ = nowMs() ? nowMs() : 1;
    if (lookChecks_ < 6 && timeDiff(nowMs(), lookSince_) > 2000) {  // does the game agree? (for the log, T86)
        lookChecks_++;
        lookSince_ = nowMs() ? nowMs() : 1;
        char b[200];
        std::snprintf(b, sizeof b, "LuzLink: look: head to (%.1f, %.1f, %.1f)%s; the game says looking there: %d",
                      l.at.x, l.at.y, l.at.z, l.atYou ? " (you)" : "",
                      TASK::_IS_PED_LOOKING_AT_COORD(ped_, toGame(l.at), 2.f) ? 1 : 0);
        logLine(b);
    }
}

void Puppet::equip(uint32_t weapon) {
    weapon_ = weapon;
    char b[200];
    if (!weapon) {
        give_.cancel();
        equipPending_ = false;
        const uint32_t unarmed = WEAPON::_GET_DEFAULT_UNARMED_WEAPON_HASH(ped_);
        WEAPON::SET_CURRENT_PED_WEAPON(ped_, unarmed, TRUE, 0, FALSE, FALSE, 0);
        snprintf(b, sizeof(b), "LuzLink: combat: puppet unarmed (0x%08X), holds 0x%08X now", unarmed,
                 WEAPON::GET_SELECTED_PED_WEAPON(ped_));
        logLine(b);
        return;
    }
    const bool had = WEAPON::HAS_PED_GOT_WEAPON(ped_, weapon, 0, FALSE);
    SpawnStep given = SpawnStep::Ready;
    if (had)
        give_.cancel();
    else
        given = give_.step(ped_, weapon);  // goes on in apply()
    WEAPON::SET_CURRENT_PED_WEAPON(ped_, weapon, TRUE, 0, FALSE, FALSE, 0);
    WEAPON::SET_PED_INFINITE_AMMO_CLIP(ped_, TRUE);
    const uint32_t heldNow = WEAPON::GET_SELECTED_PED_WEAPON(ped_);
    const uint32_t eqNow = nowMs();
    equipPending_ = (heldNow != weapon);
    equipRegave_ = false;
    equipRetryAtMs_ = eqNow + 80u;
    equipRegiveAtMs_ = eqNow + 450u;
    equipDeadlineMs_ = eqNow + 3000u;
    snprintf(b, sizeof(b), "LuzLink: combat: puppet weapon 0x%08X: %s, holds 0x%08X now", weapon,
             had ? "had it"
             : given == SpawnStep::Failed ? "giveWeapon refused"
             : given == SpawnStep::Ready  ? "given"
                                          : "being given",
             heldNow);
    logLine(b);
}

void Puppet::setCombat(const CombatState& c, bool drivebySync, uint32_t* drivebyShotsOut, bool reloadSync,
                       bool* reloadTriggeredOut) {
    if (!alive()) return;
    const uint32_t now = nowMs();
    if (c.weapon != weapon_) {
        equip(c.weapon);
        reloading_ = false;
    }
    aim_ = c.aim;
    haveAim_ = true;
    aimFlag_ = (c.flags & kAiming) != 0;  // S5.3: the stance follows in apply() (stepAim)
    aimFlagAt_ = now ? now : 1;

    // S5.10: Play the real reload animation on the puppet when partner's kReloading rises.
    // Verified in docs/research/niederschlag.md: temporarily turn off infinite clip + empty clip -> MAKE_PED_RELOAD.
    const bool wantReload = reloadSync && c.weapon != 0 && (c.flags & kReloading) != 0 && !seated_;
    if (wantReload && !reloading_ && (!lastReloadAt_ || timeDiff(now, lastReloadAt_) >= 1200)) {
        constexpr uint64_t kMakePedReload = 0x008104EC861E1AEEull;
        constexpr uint64_t kSetAmmoInClip = 0x29A34B68232D56CBull;
        constexpr uint64_t kGetCurWeaponGuid = 0xC498B5E24B6DE1D7ull;
        constexpr uint64_t kSetInfAmmo = 0x293DE5FCF74F740Bull;
        if (nativeExists(kMakePedReload)) {
            WEAPON::SET_PED_INFINITE_AMMO_CLIP(ped_, FALSE);
            if (nativeExists(kSetInfAmmo)) WEAPON::SET_PED_INFINITE_AMMO(ped_, TRUE, c.weapon);
            // S15 ABI fix: WEAPON::SET_AMMO_IN_CLIP takes (Entity ped, const Guid* weaponGuid16B, int ammo) — NOT Hash!
            if (nativeExists(kSetAmmoInClip) && nativeExists(kGetCurWeaponGuid)) {
                alignas(16) uint8_t weapGuid[16] = {};
                if (lh::invoke<BOOL>(kGetCurWeaponGuid, ped_, reinterpret_cast<Any>(weapGuid)) != FALSE) {
                    lh::invoke<BOOL>(kSetAmmoInClip, ped_, reinterpret_cast<Any>(weapGuid), 0);
                }
            }
            WEAPON::MAKE_PED_RELOAD(ped_);
            reloading_ = true;
            lastReloadAt_ = now;
            if (reloadTriggeredOut) *reloadTriggeredOut = true;
        }
    } else if (reloading_ && (!wantReload || timeDiff(now, lastReloadAt_) >= 2500)) {
        WEAPON::SET_PED_INFINITE_AMMO_CLIP(ped_, TRUE);
        reloading_ = false;
    }
    // Shots: as many as you fired since the last state, from its hand towards your aim. Seen and heard; they hit
    // nothing yet (damage 0): hits come over the wire later, decided by the shooter.
    const uint16_t fired = haveCombat_ ? static_cast<uint16_t>(c.shots - shots_) : 0;
    shots_ = c.shots;
    haveCombat_ = true;
    if (!fired || !c.weapon) return;
    pendingAimShots_ += std::min<uint32_t>(fired, kMaxShotsPerState);
    WeaponClass cls = weaponClass(c.weapon);
    if (cls == WeaponClass::Unknown && WEAPON::_IS_WEAPON_THROWABLE(c.weapon)) cls = WeaponClass::Thrown;
    // S5.4: a launcher or a grenade is shown by the throw events. Fired here it would make a second, real projectile.
    const ShotPlan plan = planShots(fired, cls);
    if (!plan.bullets()) return;
    const bool inVeh = seated_ && veh_.valid() && ENTITY::DOES_ENTITY_EXIST(veh_);
    if (inVeh && !drivebySync) return;
    // S4.2: when seated, read the ped's own seat/window coordinates rather than the vehicle centre, and ignore the
    // vehicle entity (p9 = veh_, p10 = Entity{}, verified in docs/research/fahrzeuge.md) so bullets never hit own glass/roof.
    const Vec3 at = inVeh ? fromGame(ENTITY::GET_ENTITY_COORDS(ped_, FALSE)) : position();
    const float zOff = inVeh ? 0.55f : 0.6f;
    Vec3 dir = c.aim - (at + Vec3{0, 0, zOff});
    const float n = length(dir);
    if (n < 0.1f) return;
    dir = dir * (1.f / n);
    const Vec3 muzzle = at + Vec3{0, 0, zOff} + dir * (inVeh ? 0.75f : 0.9f);
    const bool silenced = (c.flags & kSilenced) != 0;
    for (uint32_t shot = 0; shot < plan.shots; ++shot) {
        const uint32_t seed = shotSeed_++;
        for (uint32_t p = 0; p < plan.pellets; ++p) {
            const Vec3 to = pelletTarget(muzzle, c.aim, plan.spread, seed, p);
            const BOOL audible = !silenced && p == 0 ? TRUE : FALSE;  // one bang per shot, none with a silencer
            if (inVeh) {
                MISC::SHOOT_SINGLE_BULLET_BETWEEN_COORDS_IGNORE_ENTITY(toGame(muzzle), toGame(to), 0, TRUE, c.weapon,
                                                                       ped_, audible, -1.f, FALSE, veh_, Entity{});
            } else {
                MISC::SHOOT_SINGLE_BULLET_BETWEEN_COORDS(toGame(muzzle), toGame(to), 0, TRUE, c.weapon, ped_, audible,
                                                         -1.f, FALSE);
            }
        }
    }
    gunplay_.shotsReplayed += plan.shots;
    gunplay_.bulletsFired += plan.bullets();
    if (silenced) gunplay_.silentShots += plan.shots;
    if (inVeh && drivebyShotsOut) *drivebyShotsOut += plan.shots;
    static bool logged = false;
    static bool loggedDriveby = false;
    if (inVeh && !loggedDriveby) {
        loggedDriveby = true;
        logLine("LuzLink: combat: puppet drive-by fired (SHOOT_SINGLE_BULLET_BETWEEN_COORDS_IGNORE_ENTITY)");
    } else if (!inVeh && !logged) {
        logged = true;
        logLine("LuzLink: combat: puppet fired (SHOOT_SINGLE_BULLET_BETWEEN_COORDS)");
    }
}

// S5.3: which stance the puppet takes this frame (aim.h), and what changes when it does.
void Puppet::stepAim(const PedState& s) {
    const uint32_t now = nowMs();
    const float dt = aimAt_ ? std::min(.5f, std::max<int32_t>(0, timeDiff(now, aimAt_)) / 1000.f) : 0.f;
    aimAt_ = now ? now : 1;
    AimFrame f;
    f.weapon = weaponClass(weapon_ == 0xFFFFFFFF ? 0 : weapon_);
    f.aimFlag = aimFlag_ && aimFlagAt_ && timeDiff(now, aimFlagAt_) < 1000;  // a silent partner does not hold the weapon up for ever
    f.newShots = pendingAimShots_;
    pendingAimShots_ = 0;
    f.seated = s.move == Move::Vehicle;
    f.seat = s.seat == kNoSeat ? -1 : static_cast<int>(s.seat) - 1;
    f.speed = lengthXY(s.vel);
    const bool able = aimEnabled_ && haveAim_ && (ground(s.move) || s.move == Move::Vehicle) && s.move != Move::Dead &&
                      !(haveVitals_ && remoteVitals_.dead()) && !farParked_ && !collisionFrozen_;
    if (!able) f.weapon = WeaponClass::Unarmed;
    const AimMode was = aimMode_;
    aimMode_ = aimCtl_.step(f, now, dt);
    aiming_ = aimMode_ == AimMode::Walking || aimMode_ == AimMode::Standing;
    if (aimMode_ == was) return;
    if (was == AimMode::Off) ++gunplay_.aimStarts;
    if (aimModeLogs_ < 24) {
        ++aimModeLogs_;
        char b[160];
        std::snprintf(b, sizeof b, "LuzLink: combat: puppet aim %s -> %s (%s)", aimModeName(was),
                      aimModeName(aimMode_), weaponClassName(f.weapon));
        logLine(b);
    }
    aimWalk_ = {};
    if (borrowed_) return;  // the game's companion keeps its own tasks
    if (was == AimMode::Vehicle && seated_) TASK::CLEAR_PED_TASKS(ped_, FALSE, FALSE);
    standAimAt_ = 0;
    if ((aimMode_ == AimMode::Standing && standAimFails_ >= 3) || (aimMode_ == AimMode::Off && was != AimMode::Vehicle)) {
        TASK::TASK_STAND_STILL(ped_, 300);  // ends a walk task still under way
        lastOrder_ = 0;
    } else {
        lastOrder_ = 0;
        vehAimAt_ = 0;
    }
}

// S5.3: the weapon arms towards the aim (SET_IK_TARGET part 4 right arm, 3 left, 1 head; docs/research/combat.md §6),
// held every frame and blended out by the game once it stops.
void Puppet::aimArms() {
    if (!armIk_) return;
    const Vec3 at = fromGame(ENTITY::GET_ENTITY_COORDS(ped_, FALSE));
    const ArmTargets a = armTargets(at, aim_, weaponClass(weapon_), aimCtl_.recoil());
    PED::SET_PED_CAN_ARM_IK(ped_, TRUE);
    PED::SET_IK_TARGET(ped_, 4, Entity{}, -1, toGame(a.right), 0, 150, 200);
    // The other hand to the one with the weapon: aimed on its own it stretched out beside it, holding nothing.
    constexpr int kRightHand = 57005;
    if (a.useLeft) PED::SET_IK_TARGET(ped_, 3, ped_, kRightHand, Vector3{0.f, 0.f, 0.f, 0.f}, 0, 150, 200);
    PED::SET_PED_CAN_HEAD_IK(ped_, TRUE);
    PED::SET_IK_TARGET(ped_, 1, Entity{}, -1, toGame(a.head), 0, 200, 200);
}

void Puppet::setFarParked(bool farParked, Vec3 safeNearLocal) {
    if (!alive()) {
        farParked_ = false;
        collisionFrozen_ = false;
        return;
    }
    if (farParked) {
        if (!farParked_) {
            poses_.stop(ped_);
            TASK::CLEAR_PED_TASKS_IMMEDIATELY(ped_, FALSE, FALSE);
            if (veh_.valid() && !sharedCar_) deleteEntity(veh_);
            veh_ = Entity{};
            sharedCar_ = false;
            seated_ = false;
            seatedSeat_ = -2;
            vehModel_ = 0;
            vehId_ = 0;
            ENTITY::SET_ENTITY_VISIBLE(ped_, FALSE);
            ENTITY::SET_ENTITY_COLLISION(ped_, FALSE, FALSE, FALSE);
            ENTITY::FREEZE_ENTITY_POSITION(ped_, TRUE);
            farParked_ = true;
            collisionFrozen_ = false;
        }
        // Keep parked ped hovering quietly above the local player's loaded streaming bubble so the engine keeps it
        // alive without loading distant terrain or colliding with anything.
        const Vec3 holdPos{safeNearLocal.x, safeNearLocal.y, safeNearLocal.z + 18.f};
        if (length(position() - holdPos) > 40.f) {
            ENTITY::SET_ENTITY_COORDS_NO_OFFSET(ped_, toGame(holdPos), FALSE, FALSE, FALSE, -1.f);
        }
        return;
    }
    if (farParked_) {
        ENTITY::FREEZE_ENTITY_POSITION(ped_, FALSE);
        ENTITY::SET_ENTITY_COLLISION(ped_, TRUE, TRUE, FALSE);
        ENTITY::SET_ENTITY_VISIBLE(ped_, TRUE);
        ENTITY::SET_ENTITY_ALPHA(ped_, 255, FALSE);
        farParked_ = false;
        haveTarget_ = false;
        placed_ = false;
        snapped_ = false;
    }
}

void Puppet::setCollisionFreeze(bool freeze, Vec3 targetPos) {
    if (!alive()) {
        collisionFrozen_ = false;
        return;
    }
    if (freeze) {
        if (farParked_) setFarParked(false, targetPos);
        if (!collisionFrozen_) {
            poses_.stop(ped_);
            TASK::CLEAR_PED_TASKS_IMMEDIATELY(ped_, FALSE, FALSE);
            ENTITY::SET_ENTITY_VISIBLE(ped_, FALSE);
            ENTITY::SET_ENTITY_COLLISION(ped_, FALSE, FALSE, FALSE);
            ENTITY::FREEZE_ENTITY_POSITION(ped_, TRUE);
            collisionFrozen_ = true;
        }
        ENTITY::SET_ENTITY_COORDS_NO_OFFSET(ped_, toGame(targetPos), FALSE, FALSE, FALSE, -1.f);
        return;
    }
    if (collisionFrozen_) {
        ENTITY::FREEZE_ENTITY_POSITION(ped_, FALSE);
        ENTITY::SET_ENTITY_COLLISION(ped_, TRUE, TRUE, FALSE);
        ENTITY::SET_ENTITY_VISIBLE(ped_, TRUE);
        ENTITY::SET_ENTITY_ALPHA(ped_, 255, FALSE);
        collisionFrozen_ = false;
        haveTarget_ = false;
        placed_ = false;
        snapped_ = false;
    }
}

void Puppet::setAlpha(int alpha) {
    if (!alive() || farParked_ || collisionFrozen_) return;
    ENTITY::SET_ENTITY_ALPHA(ped_, std::clamp(alpha, 0, 255), FALSE);
}

void Puppet::resetAlpha() {
    if (!alive() || farParked_ || collisionFrozen_) return;
    ENTITY::RESET_ENTITY_ALPHA(ped_);
}

void Puppet::destroy() {
    pedSpawn_.cancel();
    vehSpawn_.cancel();
    give_.cancel();
    sharedCarWaitAt_ = 0;
    boarding_ = {};
    lastWarpRetryAt_ = 0;
    setPaused(false);
    endPosture();
    farParked_ = false;
    collisionFrozen_ = false;
    poses_.stop(ped_);
    if (borrowed_ && alive()) {  // the game's own lead: never deleted, handed back where it stood
        TASK::CLEAR_PED_TASKS_IMMEDIATELY(ped_, FALSE, FALSE);
        PED::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(ped_, FALSE);
        PED::SET_PED_KEEP_TASK(ped_, FALSE);
        ENTITY::SET_ENTITY_INVINCIBLE(ped_, FALSE);
        ENTITY::SET_ENTITY_VELOCITY(ped_, Vector3{});
        PED::SET_PED_CAN_RAGDOLL(ped_, TRUE);
        if (parked_) {  // as the game had it: back in its place, hidden and held still as it was
            ENTITY::SET_ENTITY_COORDS(ped_, toGame(home_), FALSE, FALSE, FALSE, FALSE, -1.f);
            ENTITY::SET_ENTITY_HEADING(ped_, homeHeading_);
            if (!wasVisible_) ENTITY::SET_ENTITY_VISIBLE(ped_, FALSE);
            if (wasAlpha_ >= 0 && wasAlpha_ < 255) ENTITY::SET_ENTITY_ALPHA(ped_, wasAlpha_, FALSE);
            if (wasNoCollision_) ENTITY::SET_ENTITY_COLLISION(ped_, FALSE, FALSE, FALSE);
            ENTITY::FREEZE_ENTITY_POSITION(ped_, TRUE);
        }
        ped_ = Entity{};
    }
    borrowed_ = false;
    // The game's own lead (S1.5 swap, or one spawnPed handed out: a persistent character) is never released: released,
    // the story shows it again (2026-12-13, a second Jason). Hidden and kept instead.
    if (ped_.valid() && !keep_ && ENTITY::DOES_ENTITY_EXIST(ped_) &&
        PERSCHAR::_GET_PERSCHAR_INDEX_FROM_PED_INDEX(ped_).valid())
        keep_ = true;
    if (ped_.valid() && keep_) {  // the game's own lead (S1.5 swap): hidden and kept for the session's end
        entityUntrack(ped_);
        TASK::CLEAR_PED_TASKS_IMMEDIATELY(ped_, FALSE, FALSE);
        ENTITY::SET_ENTITY_VISIBLE(ped_, FALSE);
        ENTITY::SET_ENTITY_COLLISION(ped_, FALSE, FALSE, FALSE);
        ENTITY::FREEZE_ENTITY_POSITION(ped_, TRUE);
        ped_ = Entity{};
    }
    keep_ = false;
    if (ped_.valid()) deleteEntity(ped_);
    if (veh_.valid() && !sharedCar_) deleteEntity(veh_);
    sharedCar_ = false;
    ped_ = veh_ = Entity{};
    seated_ = haveTarget_ = false;
    seatedSeat_ = -2;
    vehModel_ = 0;
    vehId_ = 0;
    error_ = errorZ_ = 0;
    snapped_ = false;
    pedBias_ = vehBias_ = gait_ = 0;
    placed_ = false;
    lastApply_ = lastOrder_ = 0;
    lastGoGoal_ = {};
    lastGoPace_ = 0.f;
    lastMove_ = Move::Still;
    ragRequested_ = false;
    weapon_ = 0xFFFFFFFF;
    haveCombat_ = aiming_ = aimFlag_ = false;
    aimCtl_.reset();
    aimMode_ = AimMode::Off;
    aimWalk_ = {};
    aimAt_ = aimFlagAt_ = vehAimAt_ = pendingAimShots_ = 0;
    remoteVitals_ = {};
    haveVitals_ = false;
    hitLogs_ = 0;
    lastHitLogAt_ = 0;
}

}  // namespace luzlink::game
