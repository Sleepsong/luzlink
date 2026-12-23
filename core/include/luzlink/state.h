// LuzLink core: what one player looks like at one moment, and the small amount of math to blend two such moments.
//
// No game here: the plugin fills these from natives on the script fiber, the core sends, buffers and blends them,
// and the plugin applies the result to a puppet. Units are the game's: metres, metres per second, radians.
#pragma once
#include <cmath>
#include <cstdint>

namespace luzlink {

constexpr float kPi = 3.14159265358979f;

struct Vec3 {
    float x = 0, y = 0, z = 0;
};
inline Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3 operator*(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline float length(Vec3 a) { return std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z); }
inline float lengthXY(Vec3 a) { return std::sqrt(a.x * a.x + a.y * a.y); }
inline Vec3 lerp(Vec3 a, Vec3 b, float t) { return a + (b - a) * t; }

// An angle in (-pi, pi].
inline float wrapAngle(float a) {
    a = std::fmod(a + kPi, 2 * kPi);
    if (a < 0) a += 2 * kPi;
    return a - kPi;
}
// From A towards B the short way round.
inline float lerpAngle(float a, float b, float t) { return wrapAngle(a + wrapAngle(b - a) * t); }

// Cubic Hermite between P0 and P1 with velocities V0 and V1 over DT seconds: smooth, and it passes through both
// samples, so a puppet neither overshoots a corner nor cuts it much.
inline Vec3 hermite(Vec3 p0, Vec3 v0, Vec3 p1, Vec3 v1, float t, float dt) {
    const float t2 = t * t, t3 = t2 * t;
    const float h00 = 2 * t3 - 3 * t2 + 1, h10 = t3 - 2 * t2 + t, h01 = -2 * t3 + 3 * t2, h11 = t3 - t2;
    return p0 * h00 + v0 * (h10 * dt) + p1 * h01 + v1 * (h11 * dt);
}

// How a ped moves, as far as a puppet needs to copy it. Read from IS_PED_* natives on the sender.
enum class Move : uint8_t {
    Still = 0,
    Walk,
    Run,
    Sprint,
    Jump,
    Fall,
    Swim,
    Ragdoll,
    Vehicle,  // sitting in a vehicle: the vehicle's own state carries the motion
    Dead,
    Climb,    // climbing or vaulting over something (0.1.6, appended: the older values keep their numbers)
    Vault, Dive, Ladder, Duck, Cover, FreeFall, Parachute,
    Count
};

constexpr uint8_t kNoSeat = 0xFF;

// One player at one moment (sender's game timer).
struct PedState {
    uint32_t timeMs = 0;       // GET_GAME_TIMER on the sender
    Vec3 pos;                  // GET_ENTITY_COORDS
    Vec3 vel;                  // from the last two positions (the game has no velocity getter)
    float heading = 0;         // radians, GET_ENTITY_HEADING
    Move move = Move::Still;
    uint8_t health = 100;      // percent of maximum
    uint8_t seat = kNoSeat;    // vehicle seat, kNoSeat on foot
    uint16_t vehicle = 0;      // LuzLink's id of that vehicle, 0 on foot. On foot with id and seat: getting into it
    uint64_t model = 0;        // 64-bit model key
    // S1.8: the model goes only when it changed and once a second (8 bytes of 38). Without it, MODEL is 0 here
    // and the receiver keeps the one it knows.
    bool hasModel = true;
    bool sharedVehicle = false;  // S3.1 reference, distinct from the recording stream
};

// A vehicle at one moment, sent by its driver.
struct VehicleState {
    uint32_t timeMs = 0;
    uint16_t id = 0;           // LuzLink's id, given by the owner (up to 0x7FFF)
    uint64_t model = 0;        // 64-bit model key
    bool hasModel = true;      // as PedState::hasModel
    Vec3 pos;
    Vec3 vel;
    Vec3 rot;                  // GET_ENTITY_ROTATION order 2: pitch, roll, yaw in degrees
};

// What a player does with a weapon at one moment (M3, 0.3.0). Sent beside the PedState.
struct CombatState {
    uint32_t timeMs = 0;
    uint32_t weapon = 0;    // GET_SELECTED_PED_WEAPON, 0 unarmed
    uint8_t flags = 0;      // kArmed, kAiming, kReloading
    Vec3 aim;               // the point aimed at (50 m along the camera when nothing nearer is known)
    uint16_t shots = 0;     // shots fired so far, wrapping: the receiver fires the difference
};
constexpr uint8_t kArmed = 1, kAiming = 2, kReloading = 4;
constexpr uint8_t kSilenced = 8;  // S5.2: the weapon carries a silencer (the partner hears no bang)

// The host's world (0.4.0): the guest takes its time of day and weather, so both see the same sky.
struct WorldState {
    uint32_t timeMs = 0;
    uint8_t hours = 12, minutes = 0, seconds = 0;
    uint32_t weatherPrev = 0, weatherNext = 0;  // weather type hashes
    float weatherBlend = 0;                     // 0..1 from prev to next
};

}  // namespace luzlink
