// S3.1 shared world. One instance per Link generation. Local game references never enter the core.
#pragma once
#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "luzlink/appearance.h"
#include "luzlink/events.h"
#include "luzlink/interp.h"
#include "luzlink/pacer.h"

namespace luzlink {

using NetId = uint16_t;
enum class Thing : uint8_t { Vehicle, Ped, Object, Pickup };

// Local eviction priority (not sent on the high-rate state channel).
enum class EntityPriority : uint8_t {
    Ambient = 0,  // S3.3 host-shared ambient traffic & pedestrians (lowest priority, evicted first)
    Prop = 1,
    Interacted = 2,
    Mission = 3,
    PlayerVehicle = 4,
};

// Description flags.
constexpr uint8_t kDescMission = 1u << 0;          // host-pinned mission entity (S8.3 prep); Ask always denied
constexpr uint8_t kDescHasVehicleMods = 1u << 1;   // carries GTA VI vehicle preset/mod-item customization
constexpr uint8_t kDescHasPedKits = 1u << 2;       // carries GTA VI ped outfit/kit list (reuses S2.6 OutfitKit)
constexpr uint8_t kDescAnimal = 1u << 3;           // S3.8: non-human wildlife ped (skip human outfit kits)
constexpr uint8_t kDescDangerousAnimal = 1u << 4;  // S3.8: predator / dangerous wildlife (alligator, hostile dog)
constexpr uint8_t kDescLargeAnimal = 1u << 5;      // S3.8: large animal (distinct from small wildlife / birds)
constexpr uint8_t kDescHasPlateText = 1u << 6;     // S4.4: optional license plate text (1..8 ASCII chars, 0 B if empty)
constexpr uint8_t kDescPersonalVehicle = 1u << 7;  // S4.9: player's own personal/garage vehicle (protected, highest priority)
constexpr uint8_t kDescValidMask = kDescMission | kDescHasVehicleMods | kDescHasPedKits | kDescAnimal |
                                   kDescDangerousAnimal | kDescLargeAnimal | kDescHasPlateText | kDescPersonalVehicle;

constexpr size_t kMaxEntityVehicleMods = 255;  // the count is one byte; 150 were seen on ordinary cars
constexpr size_t kMaxPlateTextLen = 8;

// Ped state flags carried on Msg::Entity and Create/Give.
constexpr uint8_t kPedFlagDead = 1u << 0;
constexpr uint8_t kPedFlagRagdoll = 1u << 1;
constexpr uint8_t kPedFlagFleeing = 1u << 2;
constexpr uint8_t kPedFlagCombat = 1u << 3;
constexpr uint8_t kPedFlagHandsUp = 1u << 4;
constexpr uint8_t kPedFlagInVehicle = 1u << 5;
constexpr uint8_t kPedFlagAnimalAlerted = 1u << 6;  // S3.8: alerted / charging / airborne wildlife hint
constexpr uint8_t kPedFlagOnFire = 1u << 7;         // S3.7: entity currently burning

// Police / hostile ped combat sub-sync on EntityFrame (serialized ONLY when kPedFlagCombat is set on Thing::Ped).
constexpr uint8_t kCombatFlagPolice = 1u << 0;
constexpr uint8_t kCombatFlagShooting = 1u << 1;
constexpr uint8_t kCombatFlagValidMask = kCombatFlagPolice | kCombatFlagShooting;

enum class CombatTarget : uint8_t {
    None = 0,
    Owner = 1,  // entity owner's local player (from peer's view: the puppet)
    Peer = 2,   // peer player (from peer's view: local player `me`)
    Auto = 3,   // general hostile / nearest player
    Count
};

// Vehicle state flags carried on Msg::Entity and Create/Give.
constexpr uint8_t kVehFlagEngineOn = 1u << 0;
constexpr uint8_t kVehFlagLightsOn = 1u << 1;
constexpr uint8_t kVehFlagSirenOn = 1u << 2;
constexpr uint8_t kVehFlagDead = 1u << 3;
constexpr uint8_t kVehFlagTowed = 1u << 5;  // optional tractor NetId follows flags
constexpr uint8_t kVehFlagHandbrake = 1u << 4;

struct Description {
    Thing kind = Thing::Vehicle;
    uint64_t model = 0;
    uint16_t colour = 0, variant = 0;
    uint8_t flags = 0;

    // Vehicle customization (GTA VI unified mod-item system; populated only for Thing::Vehicle).
    uint32_t baseItem = 0;            // VEHICLE::_GET_CURRENT_VEHICLE_ITEM (vehComp+0x2E0)
    uint32_t presetHash = 0;          // VEHICLE::_APPLY_VEHICLE_PRESET_BY_HASH (vehComp+0x2E4; distinct from baseItem!)
    uint8_t dirt = 0;                 // 0..255 -> [0.0f, 1.0f] (SET_VEHICLE_DIRT_LEVEL)
    int8_t windowTint = -1;           // -1 = default/untouched
    uint32_t plateType = 0;           // GET_VEHICLE_PLATE_TYPE
    std::string plateText;            // S4.4: optional sanitized plate text (<= 8 ASCII chars, 0 wire bytes when empty)
    std::vector<uint32_t> modItems;   // canonical sorted unique non-zero mod-item hashes (<= 255)

    // Ped appearance (reusing S2.6 OutfitKit; populated only for Thing::Ped).
    uint32_t outfitHash = 0;
    uint32_t appearanceHash = 0;
    std::vector<OutfitKit> kits;      // canonical sorted unique non-zero kits (<= 128)

    bool operator==(const Description&) const = default;
};

// Canonicalizes lists (drops zero hashes, sorts, deduplicates, caps at 128), clears cross-kind fields, and updates
// kDescHasVehicleMods / kDescHasPedKits bits cleanly.
void sanitizeDescription(Description& d);
// Stable FNV-1a digest of a sanitized Description (independent of mod/kit input order).
uint64_t descriptionDigest(const Description& d);

struct EntityFrame : VehicleState {
    Move gait = Move::Still;
    uint8_t pedFlags = 0;     // kPedFlag* (Thing::Ped)
    NetId tractor = 0;        // towing vehicle, never a local handle
    NetId vehicleId = 0;      // shared vehicle NetId when kPedFlagInVehicle is set (Thing::Ped)
    int8_t seat = -1;         // -1 driver, 0..14 passenger (Thing::Ped)
    float steering = 0;       // normalized steer bias [-1, 1] (Thing::Vehicle)
    uint16_t seats = 0;       // driver at bit zero (Thing::Vehicle)
    uint8_t vehFlags = 0;     // kVehFlag* (Thing::Vehicle)
    uint8_t combatFlags = 0;                 // kCombatFlag* (Thing::Ped with kPedFlagCombat)
    CombatTarget combatTarget = CombatTarget::None;
    uint32_t combatWeapon = 0;               // equipped weapon hash (Thing::Ped with kPedFlagCombat)
};
EntityFrame blend(const EntityFrame& a, const EntityFrame& b, float t, float dt);
EntityFrame extrapolate(const EntityFrame& s, float seconds);
EntityFrame hold(const EntityFrame& s);
Vec3 anchoredPosition(const EntityFrame& trailer, const EntityFrame& truck, Vec3 actual);

enum class Life : uint8_t { Create, Hide, Delete, Ask, Deny, Give, Confirm, Update };
struct EntityMessage {
    Life action = Life::Create;  // ignored on the state channel
    uint32_t epoch = 0;
    Description desc;            // full on Create & Update, kind only on Give / state
    EntityFrame frame;           // frame.id present even for short control messages
};
std::vector<uint8_t> entityPacket(const EntityMessage& m, bool event);
bool readEntity(const std::vector<uint8_t>& data, bool event, EntityMessage& out);

struct EntityConfig {
    bool enabled = true;
    bool missions = true;              // host auto-adopts nearby mission entities (pinned)
    bool pedHandoff = true;            // proximity ownership handoff for non-pinned street peds
    bool appearance = true;            // sync full vehicle mod items & ped outfit kits
    bool probe = false;                // verbose diagnostic logging
    float handoffLeaveDist = 35.f;     // owner must be farther than this
    float handoffEnterDist = 20.f;     // partner must be closer than this
    uint32_t handoffHoldMs = 2000;     // sustained proximity before sending Ask
    uint32_t handoffCooldownMs = 5000; // cooldown after Ask/Give/Deny to avoid ping-pong
    uint8_t maxReliablePerTick = 8;    // burst pacing for Create/Update posts per publish()
    float enterDist = 140.f;           // standard visibility enter distance (raised to 165 m for 150 m ambient radius)
    float leaveDist = 150.f;           // standard visibility leave distance (raised to 180 m for 150 m ambient radius)
    float missionEnterDist = 140.f;    // S8.3: expanded up to 235 m while Host mission is active
    float missionLeaveDist = 150.f;    // S8.3: expanded up to 250 m while Host mission is active
};

struct SharedThing {
    Description desc;
    EntityFrame frame;
    StateBuffer<EntityFrame> history;
    EntityPriority priority = EntityPriority::Interacted;
    bool mine = false, visible = false, asking = false, confirming = false;
    bool transferable = false;  // game policy, refreshed by the current owner
    bool pinned = false;        // host-pinned (e.g. kDescMission): Ask is always denied
    bool descDirty = false;     // owner has updated Description awaiting reliable Life::Update
    uint32_t descVersion = 1;   // bumped on Create and Update so plugin re-plies appearance without respawn
    uint32_t epoch = 0, next = 0, lastFull = 0;
    uint32_t handoffSinceMs = 0;
    uint32_t handoffCooldownUntil = 0;
    bool hasLastSent = false;
    Vec3 lastSentPos{};
    uint16_t lastSentSeats = 0;
    uint8_t lastSentFlags = 0;
    std::vector<uint8_t> last;
};

struct Census {
    uint64_t hash = 0;
    uint16_t count = 0;
    bool operator==(const Census&) const = default;
};

struct EntityStats {
    uint16_t total = 0;
    uint16_t visible = 0;
    uint16_t hidden = 0;
    uint16_t mine = 0;
    uint16_t remote = 0;
    uint16_t vehicles = 0;
    uint16_t peds = 0;
    uint16_t animals = 0;
    uint16_t objects = 0;
    uint16_t pickups = 0;
    uint16_t missions = 0;
    uint16_t ambient = 0;
    uint16_t withAppearance = 0;
    uint32_t handoffsGiven = 0;
    uint32_t handoffsReceived = 0;
    uint32_t handoffsDenied = 0;
    uint32_t updatesSent = 0;
    uint32_t updatesReceived = 0;
    uint32_t evictions = 0;
    uint32_t spawnFailures = 0;
    uint64_t censusHash = 0;
    std::string lastError;
};

class EntitySync {
public:
    static constexpr size_t kPerSide = 512;
    uint32_t idsUsed() const { return nextId_ - 1; }  // of 0x7fff in one session; none is used twice
    static constexpr float kEnter = 140.f, kLeave = 150.f;
    explicit EntitySync(bool host = true) : host_(host) {}

    NetId add(Description desc, EntityFrame first, EntityPriority priority = EntityPriority::Interacted,
              Link* evictLink = nullptr);
    bool update(NetId id, EntityFrame frame, bool transferable);
    bool updateDescription(NetId id, Description desc);
    bool promote(NetId id, EntityPriority minPriority, bool pinned = false);
    bool remove(Link& link, NetId id);
    bool request(Link& link, NetId id);
    // Evaluates proximity-based ownership handoff for non-pinned on-foot remote peds.
    void evaluateHandoffs(Link& link, Vec3 myPos, Vec3 peerPos, uint32_t now, const EntityConfig& cfg);
    // Returns false for malformed, stale, unauthorized or unrelated deliveries.
    bool receive(Link& link, const Link::Delivery& d, uint32_t now, const EntityConfig& cfg = {});
    void publish(Link& link, const Pacer& pacer, Vec3 peer, uint32_t now, const EntityConfig& cfg = {});

    const auto& items() const { return items_; }
    const SharedThing* find(NetId id) const;
    uint16_t ambientCount(bool mineOnly = true) const;
    // S12.6 desync self-healing helpers: exchange owned/remote ID sets and retransmit missing Creates/Updates.
    std::vector<NetId> visibleRemoteIds() const;
    std::vector<NetId> visibleOwnedIds() const;
    uint16_t resyncOwnedForPeer(Link& link, const std::vector<NetId>& peerKnownRemoteIds);
    uint16_t pruneOrphanRemotes(const std::vector<NetId>& peerOwnedVisibleIds);
    Census census() const;
    EntityStats stats() const;

private:
    bool host_;
    uint32_t nextId_ = 1;
    std::map<NetId, SharedThing> items_;
    // Remember deleted remote IDs even when Create order differs from allocation order.
    std::array<uint64_t, 512> retired_{};
    uint32_t handoffsGiven_ = 0;
    uint32_t handoffsReceived_ = 0;
    uint32_t handoffsDenied_ = 0;
    uint32_t updatesSent_ = 0;
    uint32_t updatesReceived_ = 0;
    uint32_t evictions_ = 0;

    bool localRange(NetId id) const { return (id < 0x8000) == host_; }
    size_t count(bool local) const;
    NetId pickEvictionVictim(EntityPriority incomingPrio) const;
};

}  // namespace luzlink
