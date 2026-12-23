// LuzLink core: S4.5 vehicle damage & explosion, S4.6 lights/highbeam/indicators/horn/doors & S4.7 vehicle type profiles.
// Uses reserved Msg::VehicleDetail = 12 (StateKey 7, Channel::Vehicle) and Ev::VehicleAction = 17 sub-tags 8..14
// (leaving sub-tags 1..7 exclusively to S4.2/S4.3 in vehicles.h). Pure core without game calls.
#pragma once
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "luzlink/entities.h"
#include "luzlink/events.h"
#include "luzlink/wire.h"

namespace luzlink {

constexpr uint32_t kStateKeyVehicleDetail = 7;
// One waiting state per car: with one for all, the car sent last replaced the damage of the others.
constexpr uint32_t vehicleDetailKey(uint16_t netId) { return 0x20000u | netId; }

// S4.7 vehicle categories (classified via 64-bit IS_THIS_MODEL_A_* natives in the plugin).
enum class VehicleKind : uint8_t {
    Car = 0,
    Bike = 1,
    Bicycle = 2,
    Quad = 3,
    Boat = 4,
    Jetski = 5,
    Heli = 6,
    Plane = 7,
    Count = 8,
};

const char* vehicleKindName(VehicleKind k, bool german = false);

// Type-specific physics, sync rate and damage-probe profile for S4.7.
struct VehicleProfile {
    bool isAir = false;
    bool isWater = false;
    bool isTwoWheeler = false;
    bool hasDoors = true;
    bool hasWindows = true;
    bool hasTyres = true;
    bool preserveLean = false;
    uint8_t maxDoors = 6;       // 0..5 standard (FL, FR, RL, RR, Hood, Trunk)
    uint8_t maxWindows = 6;     // 0..5 standard windows
    uint8_t maxWheels = 8;      // wheel slots checked (0..7)
    float snapDistanceM = 8.f;  // distance error above which copy snaps instead of velocity pull
    float maxExtrapolateS = 0.25f;
    float pullGain = 2.0f;
    float pullZScale = 1.0f;    // gentler on waves for boats/jetskis
    uint32_t minSendIntervalMs = 0;  // >0 boosts rate for high-speed aircraft (e.g. 33 ms)
};

VehicleProfile vehicleProfile(VehicleKind kind);

// VehicleDetailState::detailFlags bitmask (11 bits used).
constexpr uint16_t kVehDetailLightsOn = 1u << 0;
constexpr uint16_t kVehDetailHighBeam = 1u << 1;
constexpr uint16_t kVehDetailLeftInd = 1u << 2;
constexpr uint16_t kVehDetailRightInd = 1u << 3;
constexpr uint16_t kVehDetailHorn = 1u << 4;
constexpr uint16_t kVehDetailAnchor = 1u << 5;
constexpr uint16_t kVehDetailExploded = 1u << 6;
constexpr uint16_t kVehDetailGearShift = 7u;
constexpr uint16_t kVehDetailGearMask = 0x7u << kVehDetailGearShift;  // 0..4 landing gear state
constexpr uint16_t kVehDetailRoofDown = 1u << 10;
constexpr uint16_t kVehDetailValidMask = 0x07FFu;

inline uint8_t vehicleLandingGear(uint16_t detailFlags) {
    return static_cast<uint8_t>((detailFlags & kVehDetailGearMask) >> kVehDetailGearShift);
}
inline uint16_t withLandingGear(uint16_t detailFlags, uint8_t gear) {
    const uint8_t g = gear > 4 ? 4 : gear;
    return static_cast<uint16_t>((detailFlags & ~kVehDetailGearMask) | (static_cast<uint16_t>(g) << kVehDetailGearShift));
}

// Health clamping bounds matching GTA VI 1.0.2.1 floats.
constexpr int16_t kMinEngineHp = -4000;
constexpr int16_t kMaxEngineHp = 1000;
constexpr int16_t kMinBodyHp = -1000;
constexpr int16_t kMaxBodyHp = 1000;
constexpr int16_t kMinPetrolHp = -1000;
constexpr int16_t kMaxPetrolHp = 1000;

// Msg::VehicleDetail = 12 (fixed 23 bytes on wire: type + 22 payload bytes).
struct VehicleDetailState {
    uint32_t timeMs = 0;
    NetId netId = 0;               // S3.1 shared vehicle NetId (0 = legacy puppet vehicle)
    VehicleKind kind = VehicleKind::Car;
    int16_t engineHp = 1000;       // -4000..1000 (<300 smoke, <=0 fire/dead)
    int16_t bodyHp = 1000;         // -1000..1000
    int16_t petrolHp = 1000;       // -1000..1000
    uint8_t tyreBurstMask = 0;     // wheels 0..7 flat
    uint8_t tyreRimMask = 0;       // wheels 0..7 completely off rim (subset of tyreBurstMask)
    uint8_t windowBrokenMask = 0;  // windows 0..7 smashed/missing
    uint8_t doorOpenMask = 0;      // doors 0..7 open (4=hood, 5=trunk)
    uint8_t doorBrokenMask = 0;    // doors 0..7 torn off
    uint16_t detailFlags = 0;      // kVehDetail*
    uint8_t rotorSpeed = 0;        // 0..255 -> [0.0f, 1.0f] heli blades
    uint8_t damageEpoch = 0;       // bumped on repair / damage reset

    bool operator==(const VehicleDetailState&) const = default;
};

void encode(const VehicleDetailState& s, Writer& w);
bool decode(Reader& r, VehicleDetailState& out);

// Ev::VehicleAction = 17 sub-tags 8..14 (1..7 belong to S4.2/S4.3 in vehicles.h).
enum class VehicleDetailOp : uint8_t {
    Horn = 8,            // S4.6: value = durationMs (0 = stop), flags: kVehDetailActActive
    DoorToggle = 9,      // S4.6: index = door 0..7, flags: kVehDetailActOpen
    TyreBurst = 10,      // S4.5: index = wheel 0..7, flags: kVehDetailActOnRim / kVehDetailActFixed
    WindowSmash = 11,    // S4.5: index = window 0..7
    DoorBreak = 12,      // S4.5: index = door 0..7
    VehicleExplode = 13, // S4.5: authoritative or non-owner reported explosion
    DamageDelta = 14,    // S4.5: bidirectional HP report (engineHp/bodyHp/petrolHp)
};

const char* vehicleDetailOpName(VehicleDetailOp op);

constexpr uint8_t kVehDetailActFromOwner = 1u << 0;  // set when sent by the S3.1 vehicle owner
constexpr uint8_t kVehDetailActActive = 1u << 1;     // Horn active / Door open
constexpr uint8_t kVehDetailActOnRim = 1u << 2;      // TyreBurst completely on rim
constexpr uint8_t kVehDetailActFixed = 1u << 3;      // TyreBurst -> tyre fixed / repaired
constexpr uint8_t kVehDetailActValidFlags =
    kVehDetailActFromOwner | kVehDetailActActive | kVehDetailActOnRim | kVehDetailActFixed;

// Fixed 18-byte reliable event (Msg::Event + Ev::VehicleAction + 16 payload bytes).
struct VehicleDetailAction {
    VehicleDetailOp op = VehicleDetailOp::Horn;
    uint8_t flags = 0;
    NetId netId = 0;
    uint32_t seq = 0;
    uint8_t index = 0;         // door/tyre/window index 0..7
    uint16_t value = 0;        // horn durationMs or extra param
    int16_t engineHp = 1000;   // populated for DamageDelta / VehicleExplode
    int16_t bodyHp = 1000;
    int16_t petrolHp = 1000;

    bool operator==(const VehicleDetailAction&) const = default;
};

std::vector<uint8_t> encodeEvent(const VehicleDetailAction& e);
bool decodeEvent(const std::vector<uint8_t>& message, VehicleDetailAction& out);

struct VehicleDetailConfig {
    bool damage = true;            // [vehicles] damage=1 (S4.5)
    bool remoteDamage = true;      // [vehicles] remote_damage=1 (bidirectional non-owner -> owner damage)
    bool lightsAndHorn = true;     // [vehicles] lights_horn=1 (S4.6)
    bool typeProfiles = true;      // [vehicles] type_profiles=1 (S4.7)
    bool liveAppearance = true;    // [vehicles] live_appearance=1 (S4.4 2 Hz mod/dirt watcher)
    bool probe = false;            // [vehicles] detail_probe=0
    uint32_t detailMinMs = 200;    // max 5 Hz on change
    uint32_t detailHeartbeatMs = 1000;
    uint32_t echoSuppressMs = 600; // prevents applying incoming damage from bouncing back
    uint32_t remoteReportCooldownMs = 250;  // max 4 bidirectional damage reports/s per vehicle
    int16_t hpChangeThreshold = 35;         // owner delta to trigger immediate VehicleDetail
    int16_t remoteHpDropThreshold = 75;     // non-owner HP drop to report back via DamageDelta
};

// Instructions emitted to the plugin (script fiber) when a remote state or action arrives.
struct VehicleApplyCommand {
    bool valid = false;
    NetId netId = 0;
    bool fromNonOwnerReport = false;  // true when owner applies a non-owner's bidirectional damage report

    bool applyHealth = false;
    int16_t engineHp = 1000;
    int16_t bodyHp = 1000;
    int16_t petrolHp = 1000;

    uint8_t burstTyreMask = 0;
    uint8_t burstRimMask = 0;
    uint8_t fixTyreMask = 0;
    uint8_t smashWindowMask = 0;
    uint8_t openDoorMask = 0;
    uint8_t shutDoorMask = 0;
    uint8_t breakDoorMask = 0;

    bool applyLights = false;
    bool lightsOn = false;
    bool highBeam = false;
    bool leftInd = false;
    bool rightInd = false;

    bool applyHorn = false;
    bool hornOn = false;
    uint16_t hornDurationMs = 450;

    bool applyAnchor = false;
    bool anchorDown = false;

    bool applyLandingGear = false;
    uint8_t landingGear = 0;

    bool applyRotor = false;
    uint8_t rotorSpeed = 0;

    bool triggerExplode = false;
};

struct VehicleDetailStats {
    uint32_t trackedVehicles = 0;
    uint32_t detailsSent = 0;
    uint32_t detailsRecv = 0;
    uint32_t actionsSent = 0;
    uint32_t actionsRecv = 0;
    uint32_t remoteReportsSent = 0;
    uint32_t remoteReportsAccepted = 0;
    uint32_t remoteReportsDenied = 0;
    uint32_t explosionsSynced = 0;
    uint32_t explosionsSuppressed = 0;
    uint32_t hornsSynced = 0;
    uint32_t doorsSynced = 0;
    uint32_t appearanceUpdates = 0;
    VehicleKind activeKind = VehicleKind::Car;
};

// Pure-core coordinator for S4.5 (bidirectional damage & explosions), S4.6 (lights/horn/doors) & S4.7 metadata.
class VehicleDetailSync {
public:
    static constexpr size_t kMaxTracked = 64;

    void configure(const VehicleDetailConfig& cfg) { cfg_ = cfg; }
    const VehicleDetailConfig& config() const { return cfg_; }
    void reset();

    // Owner observes its local vehicle: queues immediate reliable edges & decides if Msg::VehicleDetail is due.
    bool observeOwned(const VehicleDetailState& sample, uint32_t now, bool priorityActive,
                      std::vector<VehicleDetailAction>& outActions, VehicleDetailState* outDetail);

    // Non-owner observes its local copy: detects new local damage (bidirectional S4.5) outside echo suppression
    // and emits reliable reports back to the owner.
    void observeRemote(const VehicleDetailState& localCopy, uint32_t now,
                       std::vector<VehicleDetailAction>& outReports);

    // Processes an incoming Msg::VehicleDetail state for a remote-owned vehicle.
    // A door, bonnet or boot this player opened or shut on the partner's car. Only changes seen here count, not where
    // the copy differs from the owner's car: a copy whose door will not open must not shut the owner's.
    void observeRemoteDoors(NetId netId, uint8_t openMask, uint32_t now, std::vector<VehicleDetailAction>& outReports,
                            uint8_t mask = 0xFF);  // the doors this player may move
    uint8_t ownerDoors(NetId netId) const;  // open on the owner's car
    // The copy of a car was made (again): everything known about it, as if it came in now.
    bool reapply(NetId netId, uint32_t now, VehicleApplyCommand& outApply);
    bool onRemoteDetail(const VehicleDetailState& st, bool isLocalOwner, uint32_t now, VehicleApplyCommand& outApply);

    // Processes an incoming Ev::VehicleAction sub-tag 8..14. If isLocalOwner && !fromOwner, validates and adopts
    // bidirectional non-owner damage, optionally queuing an authoritative confirmation action in outConfirm.
    bool onRemoteAction(const VehicleDetailAction& ev, bool isLocalOwner, uint32_t now, VehicleApplyCommand& outApply,
                        std::vector<VehicleDetailAction>& outConfirm);

    // Returns the last known VehicleKind for a tracked NetId (defaults to Car).
    VehicleKind kindOf(NetId id) const;
    bool hasTrack(NetId id) const { return tracks_.find(id) != tracks_.end(); }
    void erase(NetId id);
    void pruneStale(uint32_t now, uint32_t maxIdleMs = 15000);
    void noteAppearanceUpdate() { stats_.appearanceUpdates++; }
    void setActiveKind(VehicleKind k) { stats_.activeKind = k; }

    VehicleDetailStats stats() const;

private:
    struct Track {
        bool hasOwned = false;
        VehicleDetailState owned{};
        uint32_t lastSentAtMs = 0;

        bool hasApplied = false;
        VehicleDetailState applied{};
        uint32_t lastRecvTimeMs = 0;
        bool hasRecvTime = false;

        uint32_t lastSeenSeq = 0;
        bool hasSeenSeq = false;
        uint32_t echoUntilMs = 0;
        uint32_t lastReportAtMs = 0;
        bool hasLastReport = false;
        bool exploded = false;
        uint32_t touchedAtMs = 0;
        uint8_t doorsHere = 0;  // as last seen on this player's copy
        bool hasDoorsHere = false;
        uint8_t doorEcho = 0;  // moved by the owner a moment ago: that this copy follows is no news
        uint32_t doorEchoUntil = 0;
        uint8_t doorMine = 0;  // moved by this player a moment ago: what the owner still says of them is old
        uint32_t doorMineUntil = 0;
    };

    Track& getOrCreate(NetId id, uint32_t now);
    bool inEchoWindow(const Track& tr, uint32_t now) const;
    static bool detailSignificantlyChanged(const VehicleDetailState& a, const VehicleDetailState& b,
                                           int16_t hpThresh);
    static void sanitizeState(VehicleDetailState& s);

    VehicleDetailConfig cfg_{};
    VehicleDetailStats stats_{};
    std::unordered_map<NetId, Track> tracks_;
    uint32_t nextSeq_ = 1;
};

}  // namespace luzlink
