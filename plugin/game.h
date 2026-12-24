// LuzLink plugin: the game side. Everything here calls natives, so it runs on LuzHook's script fiber only.
//
// Reads the local player into a PedState / VehicleState, and drives a puppet (a ped LuzLink spawned, and the vehicle
// it sits in) from such states. Which natives work how is research in progress: docs/research/puppet.md.
#pragma once
#include <string>

#include "luzlink/state.h"
#include "luzlink/entities.h"
#include "luzlink/vehicles.h"
#include "luzlink/reconcile.h"
#include "luzlink/aim.h"
#include "luzlink/look.h"
#include "luzlink/weapons.h"
#include "luzlink/vitals.h"
#include "async_spawn.h"
#include "gestures.h"
#include "natives.h"

namespace luzlink::game {

// The two leads (docs/research/duo.md).
constexpr uint64_t kLeadA = 0x6B13B6B43F959856ull;  // player_story000_00: Lucia (T01)
constexpr uint64_t kLeadB = 0xFBF1DAE41545B75Dull;  // player_story000_01: Jason (T01)

struct LocalFrameCache {
    uint32_t now = 0;
    bool valid = false;
    Entity me{};
    int playerId = -1;
    bool meValid = false;
    bool meDead = false;
    Vec3 myPos{};
    float myHeading = 0.f;  // raw GET_ENTITY_HEADING (radians in GTA VI)
    uint64_t myModel = 0;
    bool inVehicle = false;
    Entity myCar{};
    int mySeat = -2;
    Entity secondaryPed{};
};

const LocalFrameCache& beginLocalFrame(uint32_t now);
const LocalFrameCache& localFrame();
void invalidateLocalFrame();

inline Vector3 toGame(Vec3 v) { return Vector3{v.x, v.y, v.z, 0}; }
inline Vec3 fromGame(Vector3 v) { return Vec3{v.x, v.y, v.z}; }
// GTA VI 1.0.2.1 rotation & heading natives and safe_ecs snapshots all operate in radians, whereas
// VehicleState::rot and EntityFrame::rot travel on the wire in degrees (kRotStep = 0.01 deg).
inline Vec3 rotRadToDeg(Vec3 rad) {
    auto normDeg = [](float r) { return std::remainder(r * (180.f / kPi), 360.f); };
    return {normDeg(rad.x), normDeg(rad.y), normDeg(rad.z)};
}
inline Vec3 rotDegToRad(Vec3 deg) { return deg * (kPi / 180.f); }

inline Entity activeLocalPed() {
    const LocalFrameCache& f = localFrame();
    return f.valid ? f.me : PLAYER::PLAYER_PED_ID();
}
inline int activeLocalPlayerId() {
    const LocalFrameCache& f = localFrame();
    return (f.valid && f.playerId >= 0) ? f.playerId : PLAYER::PLAYER_ID();
}
inline Vec3 activeLocalPos() {
    const LocalFrameCache& f = localFrame();
    if (f.valid && f.meValid) return f.myPos;
    const Entity me = PLAYER::PLAYER_PED_ID();
    return (me.valid() && ENTITY::DOES_ENTITY_EXIST(me)) ? fromGame(ENTITY::GET_ENTITY_COORDS(me, FALSE)) : Vec3{};
}

// Asynchronous 64-bit model prewarmer (0x9DB903CF05D701C5 REQUEST_MODEL + 0x622A2E49ED7C4747 HAS_MODEL_LOADED)
// so spawnPed / spawnVehicle / spawnObject never stall the script fiber waiting for streaming.
enum class WarmState : uint8_t { Loading, Ready, Failed };
WarmState prewarmModel64(uint64_t modelKey, uint32_t nowMs, uint32_t timeoutMs = 10000);
bool modelReady(uint64_t modelKey);  // only looks, requests nothing
void tickPrewarmCleanup(uint32_t nowMs);
void releasePrewarmedModels();

// A steady millisecond / microsecond clock (QueryPerformanceCounter), the same on every thread.
uint32_t nowMs();
// S2.5: the puppet's head follows the partner's camera ([ghost] look, off by default: parked).
void setLook(bool on);
bool lookEnabled();
// S2.8: the line PED spoke last (its speech context hash, 0: none yet).
uint32_t lastSpeech(Entity ped);
uint32_t activeVoice(Entity ped);
// S2.8: PED says CONTEXT in its own voice (PLAY_PED_AMBIENT_SPEECH_NATIVE). True when the game took it.
bool speak(Entity ped, uint32_t context, uint32_t voiceHash = 0);
// World-space linear velocity [m/s] via verified GET_ENTITY_SPEED_VECTOR(Entity, FALSE).
Vec3 entityVelocity(Entity ped);
uint64_t nowUs();
Move movementOf(Entity ped, bool inVehicle);

uint64_t modelOf(Entity e);  // the full 64-bit key (natives.h types GET_ENTITY_MODEL as 32-bit)
uint64_t otherLead(uint64_t model);
const char* leadName(uint64_t model);  // "lead A" / "lead B" / "ped"
// The story's character for a lead model (joaat "PLAYER_LUCIA" / "PLAYER_JASON", T25c), 0 for any other model.
uint32_t leadCharacter(uint64_t model);
// A parked lead (an unseen shell) into the world, as the game's load script does it (T26): schedule 0, the shell
// despawned and the character spawned in the same frame. The new ped is there a few frames later, at the place its
// schedule gives it; VI_GET_SECONDARY_PLAYER_PED returns it.
void wakeLead(Entity shell, uint64_t model);




// Deletes an entity this script created (DELETE_ENTITY takes a pointer to the 16-byte reference and clears it).
// False when the game kept it (not ours): it is then moved away, hidden and released.
// Into this player's log and, as a guest, into the host's as well: one log then tells of both games.
void shareLog(const char* line);
bool takeSharedLog(std::string& out);  // the next line to send, for ghost.cpp
bool deleteEntity(Entity& e);
bool beingDeleted(Entity e);
std::string modelName(uint64_t model);  // from the list of models, "" when it is not in it
void tickDeletions(uint32_t now);  // once per tick: asks again for what is still there
std::string deletionReport();
unsigned undeletable();  // how many the game would not delete so far
// This player stands on (or climbs) vehicle V, without sitting in it.
bool standsOn(Entity ped, Entity v);
// The seat PED sits in, -1 the driver's, -2 none. Asked of the car, seat by seat: the check that used to stand before
// GET_SEAT_PED_IS_USING said no for everybody, and whoever has no known seat counts as the driver.
int seatOf(Entity ped, Entity car);
constexpr uint32_t boneHash(const char* name) {
    uint32_t h = 0;
    for (; *name; ++name) h += static_cast<uint8_t>(*name), h += h << 10, h ^= h >> 6;
    h += h << 3;
    h ^= h >> 11;
    return h + (h << 15);
}
// The head above the middle of the body (below 0 when bent far down), kNoHead when it cannot be told.
inline constexpr float kNoHead = -9.f;
inline bool headKnown(float h) { return h > -5.f; }
float headHeight(Entity ped);
// joaat of a bone's name: the bone numbers of the older games are not known here.
inline constexpr int kBoneHead = static_cast<int>(boneHash("skel_head"));
inline constexpr int kBoneRightHand = static_cast<int>(0xB35ABA83u), kBoneRightGrip = static_cast<int>(0x81D2D8BEu);
// How THING lies in PED's hand (slot 2: the left), measured from the hand's bone in the bone's own directions.
bool gripOf(Entity ped, int slot, Entity thing, Vec3& pos, Vec3& rot);
int handBone(Entity ped, int slot);
bool bonePos(Entity ped, int bone, Vec3& out);  // false when there is no such bone: the game then answers with the body's middle
bool applyVehicleModsBridge(Vehicle v, uint32_t presetHash, const std::vector<uint32_t>& items, uint8_t dirt);

// The world (0.4.0): the host reads its time and weather, the guest takes them.
WorldState readWorld(uint32_t now);
// Returns what it changed ("time 22:30", "weather …"), empty when nothing needed it.
std::string applyWorld(const WorldState& w);

// S2.7: GTA VI body-part armour zones (VI_GET_PED_VITAL / VI_GET_PED_VITAL_MAX slots 0..5).
ArmourZones readArmourZones(Entity ped);
void applyArmourZones(Entity ped, const ArmourZones& zones);

// The local player, once a frame.
struct CrouchWatch {
    float tall = 0.f;  // the head's height standing
    bool low = false;
    int streak = 0;
    bool sample(float head, bool onFeet);
};

class LocalReader {
public:
    // False while there is no player. HAS_VEHICLE tells whether VEH was filled (the player drives or rides).
    bool read(uint32_t now, PedState& ped, VehicleState& veh, bool& hasVeh);
    bool holdCover = false;
    // Every frame: counts your shots (IS_PED_SHOOTING is true in the frame of a shot).
    void frame();
    uint16_t shots() const { return shots_; }
    // Your weapon, aim and shots so far (M3). False while there is no player.
    bool readCombat(uint32_t now, CombatState& out);
    // S2.7: health, body-part armour (zones 0..5) and stamina. False while there is no player.
    bool readVitals(uint32_t now, VitalsState& out);

private:
    CoverHold cover_{};
    CrouchWatch crouch_{};
    int crouchLogs_ = 0;
    bool headless_ = false;
    Entity coverPed_{};
    uint16_t shots_ = 0;
    uint32_t loggedWeapon_ = 0xFFFFFFFF;
    bool loggedAim_ = false, loggedShot_ = false;
    int aimSig_ = -1, aimLogs_ = 0;
    Vec3 lastPos_{}, lastVehPos_{};
    uint32_t lastAt_ = 0, lastVehAt_ = 0;
    bool known_ = false, vehKnown_ = false;
    Entity lastVeh_{};
    uint16_t vehId_ = 0, nextVehId_ = 1;
    // S2.7: cached stamina, max values, unarmed hash & body-part armour probe state.
    Entity cachedMetaPed_{};
    uint32_t cachedUnarmedHash_ = 0;
    int cachedMaxHp_ = 200;
    uint32_t maxMetaAt_ = 0;
    bool cachedInvincible_ = false;
    uint32_t invCheckedAt_ = 0;
    int lastHpRead_ = 200;
    uint32_t lastHpAt_ = 0;
    float lastStamina_ = 0.f, lastStaminaMax_ = 0.f;
    ArmourZones lastArmour_{};
    uint32_t slowVitalsAt_ = 0;
    int lastRawHp_ = -1;
    std::string lastArmourProbe_;
    uint32_t lastArmourLogAt_ = 0;
    int armourProbeLogs_ = 0;
    uint8_t airStreak_ = 0;
};

enum class PuppetMode : uint8_t {
    Teleport,  // P1: position, heading, velocity set every frame
    Velocity,  // P2: velocity towards the target plus the gait (move blend ratio), a teleport only when far off
    Count
};
const char* modeName(PuppetMode m);

class Puppet {
public:
    static inline bool testPaused = false;  // self-test: no orders to the figure for a while
    // Spawns the ped over a few ticks: ask again each tick while it says Pending (async_spawn.h).
    SpawnStep spawn(uint64_t model, Vec3 pos, float heading);
    bool spawning() const { return pedSpawn_.pending(); }
    void cancelSpawn() { pedSpawn_.cancel(); }
    // Takes over a ped the game owns (its second lead, VI_GET_SECONDARY_PLAYER_PED) instead: never deleted, put back
    // where it stood by destroy().
    bool adopt(Entity ped, Vec3 pos, float heading);
    bool borrowed() const { return borrowed_; }
    // Moves it to STATE (and its vehicle to VEH when it sits in one).
    void apply(const PedState& state, const VehicleState* veh, PuppetMode mode, Entity local,
               const Animation& pose, const GestureReader& gestures, Entity sharedCar = {},
               const Description* vehDesc = nullptr, bool waitSharedCar = false);
    // The other player's weapon, aim, shots and reload (M3 + S4.2 drive-by + S5.10 reload replay), before apply.
    void setCombat(const CombatState& c, bool drivebySync = true, uint32_t* drivebyShotsOut = nullptr,
                   bool reloadSync = true, bool* reloadTriggeredOut = nullptr);
    // S5.3 ([combat] aim, arm_ik): whether the puppet raises its weapon when the partner aims.
    void setAimOptions(bool aim, bool armIk) { aimEnabled_ = aim; armIk_ = armIk; }
    AimMode aimMode() const { return aimMode_; }
    const GunplayStats& gunplayStats() const { return gunplay_; }
    void resetGunplayStats() { gunplay_ = {}; }
    const LookStats& lookStats() const { return lookSmoother_.stats(); }
    void resetLookStats() { lookSmoother_.reset(); lookWasActive_ = false; }
    // S2.7: partner vitals (kept invincible locally; dead halts movement without killing the ped).
    void setVitals(const VitalsState& v);
    // S2.7 / S5.6 hook: observes local hits on the invincible puppet without subtracting HP, clears last-damage state.
    bool pollHit(Entity local, uint32_t now, PuppetHit& out, Entity* damagerOut = nullptr);
    // S3.10: safely parks the puppet when partner is >320 m away (never deletes story leads / PERSCHAR),
    // or freezes it briefly while REQUEST_COLLISION_AT_COORD streams the ground on re-entry.
    void setPaused(bool paused);
    // The partner is at the door of CAR (invalid: is not), on the way to SEAT. Before apply(), every frame.
    void gettingInto(Entity car, int seat) { doorCar_ = car, doorSeat_ = seat; }
    void detailOptions(bool crouch, bool cover, bool rag) { crouch_ = crouch; cover_ = cover; rag_ = rag; }
    void setFarParked(bool farParked, Vec3 safeNearLocal);
    void setCollisionFreeze(bool freeze, Vec3 targetPos);
    bool farParked() const { return farParked_; }
    bool boarding() const { return boarding_.car != 0 && lastWarpRetryAt_ == 0; }
    bool seated() const { return seated_; }
    void setAlpha(int alpha);
    void resetAlpha();
    void destroy();
    // S1.5 swap: lets go of the ped without deleting it (the player now is it), and takes BODY (the player's old one)
    // on as the puppet where the partner is. KEEP: the game's own lead, never deleted (parked by destroy).
    Entity release();
    void take(Entity body, Vec3 pos, float heading, bool keep);

    bool alive() const;
    Vec3 position() const;
    const std::string& adoptNote() const { return adoptNote_; }
    std::string takeLaterNote() { std::string n; n.swap(laterNote_); return n; }  // where it is now (its car's position while it sits in one)
    Entity ped() const { return ped_; }
    Entity heldProp(int slot = 0) const { return poses_.prop(slot); }
    // When the figure was last pulled off its seat by this game, 0 never, and out of which car.
    uint32_t pulledAt() const { return pulledAt_; }
    Entity pulledFrom() const { return pulledFrom_; }
    float error() const { return error_; }    // metres across the ground between where it is and where it was sent
    float errorZ() const { return errorZ_; }  // metres above (+) or below (-) where it was sent
    bool snapped() const { return snapped_; }  // true when the last apply() had to hard-place the puppet (S1.9)

private:
    GesturePlayer poses_;
    void setupPed();
    void keepInvincible();
    bool ensureVehicle(const VehicleState& v, const Description* vehDesc);
    bool applyVehicle(const VehicleState& v, Vec3 at, PuppetMode mode);  // true: placed (not driven) this frame

    Entity ped_{}, veh_{};
    bool sharedCar_ = false;  // borrowed from SharedWorld, never driven or deleted here
    bool keep_ = false;  // the game's own lead taken on in a swap: never deleted
    uint64_t vehModel_ = 0;
    uint16_t vehId_ = 0;
    AsyncSpawn pedSpawn_, vehSpawn_;  // on their way (destroy() drops them)
    AsyncGive give_;                  // weapon_ on its way into the hand
    uint32_t sharedCarWaitAt_ = 0;
    Boarding boarding_;
    uint32_t lastWarpRetryAt_ = 0;
    Entity doorCar_{}, enterCar_{};  // where the partner gets in; where this figure was told to
    int doorSeat_ = -2, enterSeat_ = -2;
    uint32_t enterAt_ = 0, enterSeen_ = 0;
    uint32_t standAimAt_ = 0;  // when this figure was told to stand and aim, and where to
    Vec3 standAimDir_{};
    int standAimFails_ = 0;
    bool standAimLogged_ = false;
    unsigned warpFails_ = 0, seatLogs_ = 0, ragLogs_ = 0;
    uint32_t seatBlockedAt_ = 0, ragAt_ = 0, ragSince_ = 0;
    bool seated_ = false;
    int seatedSeat_ = -2;
    Vec3 lastTarget_{};
    bool haveTarget_ = false;
    float error_ = 0, errorZ_ = 0;
    bool snapped_ = false;
    float pedBias_ = 0, vehBias_ = 0;  // height placing leaves over (learnt; place() in game.cpp)
    bool placed_ = false;              // placed last frame (so what is off now is the placing's)
    float lastVelZ_ = 0;
    float gait_ = 0;                   // the move blend ratio, eased
    Move lastMove_ = Move::Still;      // your move last frame: a jump or a climb starts the puppet's
    float headingOffset_ = -1.5707964f;  // heading minus the direction of travel, learnt (GTA V's: a quarter turn)
    float offSin_ = -1.f, offCos_ = 0.f;
    uint32_t leaving_ = 0;             // when it began to climb out of the car
    uint32_t lastOrder_ = 0;           // when our own puppet was last told where to walk
    Vec3 lastGoGoal_{};
    float lastGoPace_ = 0.f;
    // Combat (M3)
    void equip(uint32_t weapon);
    bool haveCombat_ = false;
    uint32_t weapon_ = 0xFFFFFFFF;     // in its hand now (0 unarmed), unknown at first
    uint16_t shots_ = 0;
    bool aiming_ = false;
    bool reloading_ = false;           // S5.10: partner reload animation active on puppet
    uint32_t lastReloadAt_ = 0;
    Vec3 aim_{};
    // S2.5: the head follows the partner's camera (look.h); SET_IK_TARGET each frame, checked once after 2 s.
    bool haveAim_ = false, lookAtYou_ = false, lookWasActive_ = false;
    LookSmoother lookSmoother_;
    uint32_t lookSince_ = 0;
    int lookChecks_ = 0;
    void lookAround(Entity local);
    // S5.2-S5.3: the aiming stance (aim.h, docs/kampf.md), stepped in apply().
    void stepAim(const PedState& s);
    void aimArms();
    AimController aimCtl_;
    AimMode aimMode_ = AimMode::Off;
    AimWalkOrder aimWalk_;
    uint32_t aimAt_ = 0, aimFlagAt_ = 0, vehAimAt_ = 0, pendingAimShots_ = 0, shotSeed_ = 1;
    uint32_t equipRetryAtMs_ = 0, equipDeadlineMs_ = 0, equipRegiveAtMs_ = 0;
    bool equipPending_ = false, equipRegave_ = false;
    bool aimFlag_ = false, aimEnabled_ = true, armIk_ = true;
    GunplayStats gunplay_;
    int aimModeLogs_ = 0;



    int aimLogs_ = 0;
    uint32_t lastApply_ = 0;
    bool borrowed_ = false;
    Vec3 home_{};
    bool parked_ = false;
    bool wasVisible_ = true, wasNoCollision_ = false;  // as the game had it, given back on F9
    int wasAlpha_ = 255;
    std::string adoptNote_;  // what the borrowed ped was like (for the log)
    std::string laterNote_;  // what became of a parked one 1.5 s on (for the log, taken once)
    uint32_t adoptedAt_ = 0;
    int rehidden_ = 0;
    bool reported_ = false;  // the game had it parked out of the world: it goes back there
    float homeHeading_ = 0;
    // S2.7 vitals & S5.6 hit-hook observation.
    VitalsState remoteVitals_{};
    bool haveVitals_ = false;
    int hitLogs_ = 0;
    uint32_t lastHitLogAt_ = 0;
    // S3.10 far-range parking & collision-wait freeze.
    PauseFreeze pausePed_, pauseCar_;
    bool crouch_ = false, cover_ = false, rag_ = false;
    uint32_t pulledAt_ = 0;
    Entity pulledFrom_{};
    int pullLogs_ = 0;
    float figureTall_ = 0.f;
    uint32_t crouchAt_ = 0;
    bool crouchTold_ = false;
    int crouchFails_ = 0, crouchLogs_ = 0;
    bool crouching_ = false, leaning_ = false, ragRequested_ = false;
    void endPosture();
    bool farParked_ = false;
    bool collisionFrozen_ = false;
};

}  // namespace luzlink::game
