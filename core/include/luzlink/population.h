// LuzLink core: S3.3 shared ambient traffic & pedestrians (docs/verkehr.md, docs/research/verkehr.md).
// Pure core without game headers: manages near-range proximity hysteresis (host-authoritative ambient sharing vs
// split local traffic), Pacer congestion budget scaling, candidate selection, excess ambient trimming, guest density
// suppression & cleanup eligibility policy, and the Msg::Population (15) wire frame.
#pragma once
#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

#include "luzlink/entities.h"
#include "luzlink/pacer.h"
#include "luzlink/state.h"
#include "luzlink/wire.h"

namespace luzlink {

// Link::send state key reserved for S3.3/S3.4 (docs/richtlinien.md §2.3).
constexpr uint32_t kStateKeyPopulation = 10u;

// Hard cap on ambient slots inside EntitySync::kPerSide (512) so Interacted/Mission/PlayerVehicle are never crowded.
constexpr uint8_t kMaxAmbientBudget = 240;
constexpr uint16_t kMinReservedHighPrioSlots = 96;

enum class PopulationMode : uint8_t {
    Off = 0,         // Disabled, disconnected, or budget == 0 (interaction-only sharing S3.3a)
    NearShared = 1,  // Players within enter/leave hysteresis: host shares budgeted ambient traffic, guest suppresses local
    SplitLocal = 2,  // Players separated (> leaveDist): each player has normal local traffic (S3.3c / S9.1)
};

const char* populationModeName(PopulationMode m, bool german = false);

// Flags in PopulationState::flags.
constexpr uint8_t kPopFlagSuppressVehicles = 1u << 0;
constexpr uint8_t kPopFlagSuppressPeds = 1u << 1;
constexpr uint8_t kPopFlagCongested = 1u << 2;
constexpr uint8_t kPopFlagHostSuspended = 1u << 3;
constexpr uint8_t kPopFlagValidMask =
    kPopFlagSuppressVehicles | kPopFlagSuppressPeds | kPopFlagCongested | kPopFlagHostSuspended;

// Unreliable host -> guest population control frame (Msg::Population = 15, StateKey 10, Channel::World, 17 bytes).
struct PopulationState {
    uint32_t timeMs = 0;
    PopulationMode mode = PopulationMode::Off;
    uint8_t flags = 0;
    uint8_t ambientBudget = 0;    // 0..kMaxAmbientBudget
    uint8_t ambientVehicles = 0;  // 0..kMaxAmbientBudget
    uint8_t ambientPeds = 0;      // 0..kMaxAmbientBudget
    uint16_t enterDistM = 190;    // 20..350 m
    uint16_t leaveDistM = 210;    // enterDistM..400 m
    uint8_t densityCapVeh = 255;  // 0..255 -> [0.0f, 1.0f]
    uint8_t densityCapPed = 255;  // 0..255 -> [0.0f, 1.0f]
    uint8_t seq = 0;              // bumped on every mode change

    bool operator==(const PopulationState&) const = default;
};

void encode(const PopulationState& s, Writer& w);  // 17 bytes
bool decode(Reader& r, PopulationState& out);

struct PopulationConfig {
    bool enabled = true;              // [world] traffic
    uint8_t maxAmbient = 224;         // [world] traffic_budget (0..240; 0 = interaction-only)
    float enterDist = 190.f;          // [world] traffic_radius (80..240 m)
    float leaveDist = 210.f;          // enterDist + 20 m hysteresis (<= 265 m)
    float carRange = 280.f;           // [world] traffic_car_radius (enterDist..320 m): moving cars, seen from farther off
    float carLeave = 305.f;           // carRange + 25 m hysteresis
    uint32_t holdEnterMs = 1000;      // sustained proximity before entering NearShared
    uint32_t holdLeaveMs = 1500;      // sustained separation before returning to SplitLocal
    uint32_t staleTimeoutMs = 4000;   // guest falls back to local traffic if host goes silent
    bool suppressGuest = true;        // [world] traffic_suppress
    float guestCleanupRadius = 185.f; // radius for unobtrusive local ambient cleanup on guest
    uint8_t maxCleanupsPerScan = 8;   // max entities cleaned per scan
    bool probe = false;               // [world] traffic_probe
};

// Pure host-side candidate descriptor passed into selectAmbientCandidates().
struct AmbientCandidate {
    Thing kind = Thing::Vehicle;
    Vec3 pos{};
    uint8_t occupants = 0;       // non-protected occupants to adopt alongside a vehicle
    bool moving = false;
    bool parked = false;
    bool animal = false;         // S3.8: shared equally in S3.3 ambient budget (no separate wildlife cap)
    bool dangerousAnimal = false;
};

// Pure guest-side candidate descriptor passed into canCleanGuestAmbient() / selectGuestCleanups().
struct GuestCleanupCandidate {
    Thing kind = Thing::Vehicle;
    float distM = 0.f;
    uint32_t popType = 0;           // ENTITY::GET_ENTITY_POPULATION_TYPE (ambient: 1, 3..6)
    bool onScreen = false;
    bool protectedEntity = false;   // player, playerCar, puppet, secondary, Body::owns, lead model, PERSCHAR
    bool missionEntity = false;     // IS_ENTITY_A_MISSION_ENTITY
    bool sharedEntity = false;      // SharedWorld::idOf(e) != 0
    bool hasProtectedOccupant = false;
    bool indoorScenario = false;    // OV-07: preserve indoor shopkeepers / scenario peds
    bool moving = false;            // a car on the road
};

struct PopulationStats {
    PopulationMode mode = PopulationMode::Off;
    bool host = true;
    bool suppressionActive = false;
    bool cleanupAllowed = false;
    bool congested = false;
    float distanceM = -1.f;         // < 0 when partner position unknown
    uint8_t effectiveBudget = 0;
    uint8_t ambientTotal = 0;
    uint8_t ambientVehicles = 0;
    uint8_t ambientPeds = 0;
    uint8_t ambientAnimals = 0;
    float targetVehCap = 1.f;
    float targetPedCap = 1.f;
    uint32_t hostAdopted = 0;
    uint32_t hostTrimmed = 0;
    uint32_t hostPromoted = 0;
    uint32_t guestCleaned = 0;
    uint32_t modeTransitions = 0;
    uint32_t packetsSent = 0;
    uint32_t packetsRecv = 0;
};

// Which things move, told by where they are from one look to the next. The game's own speed is 0 for traffic far enough
// away that it is only led along the road, until something touches it.
class MotionTracker {
public:
    static constexpr float kStepM = 1.f;           // moved this far since the last look: it moves
    static constexpr uint32_t kMinLookMs = 250;    // looks closer together than this say nothing
    static constexpr uint32_t kRememberMs = 6000;  // a car that waits at a light still counts for this long
    static constexpr uint32_t kForgetMs = 8000;

    // Notes KEY at POS and says whether it moves.
    bool look(uint64_t key, Vec3 pos, uint32_t now);
    void prune(uint32_t now);
    void clear() { seen_.clear(); }
    size_t size() const { return seen_.size(); }

private:
    struct Seen {
        Vec3 pos{};
        uint32_t at = 0;
        uint32_t movedAt = 0;
        bool moved = false;
    };
    std::map<uint64_t, Seen> seen_;
};

class PopulationController {
public:
    static constexpr uint32_t kHeartbeatMs = 1000;

    void configure(const PopulationConfig& cfg);
    const PopulationConfig& config() const { return cfg_; }
    void reset(bool host);

    // Verified GTA VI 1.0.2.1 population type filter (docs/research/verkehr.md §4):
    // 1, 3, 4, 5, 6 = ambient/random/scenario/parked; 0 = unknown; 7/8 = mission/permanent; 9 = tool.
    static bool isAmbientPopType(uint32_t popType);

    // Pure guest cleanup safety predicate and ordered selection (off-screen first, then farthest within radius).
    static bool canCleanGuestAmbient(const GuestCleanupCandidate& c, float cleanupRadius);
    static std::vector<size_t> selectGuestCleanups(const std::vector<GuestCleanupCandidate>& candidates,
                                                   float cleanupRadius, uint8_t maxCleanups);

    // Scales ambient budget smoothly with S1.8 Pacer and reserves high-priority headroom in EntitySync::kPerSide.
    uint8_t effectiveBudget(float pacerScale, bool congested, uint16_t nonAmbientOwned) const;

    // Scores and selects ambient candidates that fit inside BUDGET (including vehicle occupants).
    static std::vector<size_t> selectAmbientCandidates(const std::vector<AmbientCandidate>& candidates, Vec3 hostPos,
                                                       Vec3 peerPos, uint8_t currentAmbient, uint8_t budget,
                                                       float maxRange, float carRange = 0.f);

    // Selects farthest owned EntityPriority::Ambient entries to release when ambient count > TARGETBUDGET.
    static std::vector<NetId> selectAmbientTrim(const EntitySync& sync, Vec3 hostPos, Vec3 peerPos,
                                                uint8_t targetBudget);

    // Whether an owned ambient entry stands still: a parked car, or a pedestrian who is not in a car.
    static bool isStillAmbient(const SharedThing& s);

    // How many slots still entries may hold. The rest stays free for cars on the road, which otherwise are never
    // shared once parked cars and pedestrians have filled the budget.
    static uint8_t stillLimit(uint8_t budget) { return static_cast<uint8_t>(budget / 2); }
    // How many may be taken in while no moving car needs the room.
    static uint8_t stillIntake(uint8_t budget) { return static_cast<uint8_t>(budget - budget / 4); }
    // Of these, how many pedestrians, so that a busy pavement does not empty the car park beside it.
    static uint8_t walkerLimit(uint8_t budget) { return static_cast<uint8_t>(budget * 3 / 10); }

    // Parked cars to give up for nearer ones. WAITING: how far the cars not shared yet are from the nearest player,
    // closest first; the first ROOM of them find a free slot.
    static std::vector<NetId> selectParkedSwap(const EntitySync& sync, Vec3 hostPos, Vec3 peerPos,
                                               const std::vector<float>& waiting, size_t room, size_t maxSwaps = 8);

    // Ambient entries to give up: all that are out of range of both players, then, when moving cars wait for NEEDED
    // slots, the farthest still ones above stillLimit().
    static std::vector<NetId> selectAmbientYield(const EntitySync& sync, Vec3 hostPos, Vec3 peerPos, uint8_t budget,
                                                 uint16_t needed, float maxRange, float carRange = 0.f);

    // Order in which the partner's copies are made: a car on the move is on us soon, so it comes before what
    // stands or walks at the same distance.
    static float spawnUrgency(const SharedThing& s, float distM);

    // Host tick: updates hysteresis, congestion budget, and builds a PopulationState when due (edge or 1 Hz).
    // Returns true when OUTSTATE should be transmitted on Msg::Population (StateKey 10, Channel::World).
    // Sets *RELEASEALLAMBIENT = true on transition out of NearShared so host releases ambient slots cleanly.
    bool tickHost(uint32_t now, bool connected, bool suspended, bool havePeer, Vec3 hostPos, Vec3 peerPos,
                  const Pacer& pacer, const EntitySync& sync, PopulationState* outState = nullptr,
                  bool* releaseAllAmbient = nullptr);

    // Guest receive + tick.
    void onRemotePopulation(const PopulationState& st, uint32_t now);
    void tickGuest(uint32_t now, bool connected, bool suspended, bool havePeer, Vec3 myPos, Vec3 peerPos,
                   const EntitySync& sync);

    // Counters incremented by plugin adapter.
    void noteAdopted(uint32_t n = 1) { stats_.hostAdopted += n; }
    void noteTrimmed(uint32_t n = 1) { stats_.hostTrimmed += n; }
    void notePromoted(uint32_t n = 1) { stats_.hostPromoted += n; }
    void noteGuestCleaned(uint32_t n = 1) { stats_.guestCleaned += n; }

    PopulationMode mode() const { return mode_; }
    bool suppressionActive() const { return stats_.suppressionActive; }
    bool cleanupAllowed() const { return stats_.cleanupAllowed; }
    float targetVehCap() const { return stats_.targetVehCap; }
    float targetPedCap() const { return stats_.targetPedCap; }
    uint8_t currentBudget() const { return stats_.effectiveBudget; }
    bool hasRemote() const { return haveRemote_; }
    const PopulationState& lastRemote() const { return remote_; }
    const PopulationStats& stats() const { return stats_; }

private:
    void setMode(PopulationMode next);

    PopulationConfig cfg_{};
    bool host_ = true;
    PopulationMode mode_ = PopulationMode::Off;
    uint32_t wantEnterSince_ = 0;
    uint32_t wantLeaveSince_ = 0;
    uint32_t lastSentAt_ = 0;
    bool haveSent_ = false;
    uint8_t seq_ = 0;
    PopulationState lastSent_{};

    bool haveRemote_ = false;
    uint32_t lastRemoteAt_ = 0;
    PopulationState remote_{};

    PopulationStats stats_{};
};

}  // namespace luzlink
