// S3.1 adapter, script fiber only. No game handles on the wire.
#pragma once
#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <unordered_map>

#include "game.h"
#include "safe_ecs.h"
#include "luzlink/entities.h"
#include "luzlink/perf.h"
#include "luzlink/population.h"
#include "luzlink/worldprops.h"

namespace luzlink::game {

Entity playerCar();

class SharedWorld {
public:
    struct Info {
        EntityConfig config;
        EntityStats stats;
        PopulationConfig popConfig;
        PopulationStats popStats;
        bool usingSdkBridge = false;
    };

    void load(const std::wstring& iniPath);
    const EntityConfig& config() const { return cfg_; }
    void setEnabled(bool on, const std::wstring& iniPath);
    void setMissions(bool on, const std::wstring& iniPath);
    void setPedHandoff(bool on, const std::wstring& iniPath);
    void setAppearance(bool on, const std::wstring& iniPath);

    void reset(bool host, bool reconnect);
    void receive(Link& link, const Link::Delivery& delivery, uint32_t now);
    void onPopulation(const PopulationState& st, uint32_t now);
    void tick(Link& link, const Pacer& pacer, uint32_t now, uint32_t renderTime,
              const PedState* peer, Entity puppet, bool suspended,
              const std::function<bool(Entity)>& bodyOwns = {}, bool shareCops = false,
              bool targetPuppet = false, bool autoVehTakeover = true, FrameBudgetGovernor* perf = nullptr);

    NetId adopt(Entity entity, Thing kind, uint32_t now,
                EntityPriority priority = EntityPriority::Interacted, bool mission = false,
                Link* evictLink = nullptr);
    NetId idOf(Entity entity) const;
    Entity entityOf(NetId id) const;
    Entity interactionObject(NetId id) const;
    Entity vehicle(NetId id, VehicleState& frame, uint32_t renderTime) const;
    const Description* findDescription(NetId id) const;
    // S4.2/S4.3 helpers for VehicleController (seat arbitration, empty-driver takeover, cooperative driver swap).
    struct VehicleMeta {
        bool known = false;
        bool mine = false;
        bool pinned = false;
        bool asking = false;
        bool engineOn = false;
        uint16_t seatsMask = 0;
        int8_t maxPassengers = 0;
        Entity ref{};
    };
    std::string handoverState(NetId id) const;  // for selftest.cpp
    VehicleMeta vehicleMeta(NetId id) const;
    bool requestVehicleOwnership(Link& link, NetId id, uint32_t now);
    void setSwapTransferOverride(NetId id) { swapTransferId_ = id; }
    // S4.9/S4.10 helpers for VehOwnerController (personal vehicle snapshot/spawn, priority promotion, carjack yield & lock).
    bool markPersonalVehicle(NetId id);
    bool promoteEntity(NetId id, EntityPriority minPriority);
    bool readVehicleDescription(Entity veh, Description& out) const;
    // A saved car, over a few ticks: DONE gets it once it stands there (an empty entity if the game refused).
    // One at a time: false while one is on its way, or when the model is not allowed.
    using SummonDone = std::function<void(Entity, NetId)>;
    bool summonVehicle(const Description& desc, Vec3 pos, float headingRad, uint32_t now, Link* evictLink,
                       SummonDone done);
    bool summoning() const { return static_cast<bool>(summonDone_); }
    void stepSummon(uint32_t now);  // every tick, in a session or not
    void setVehicleOwnerOverrides(NetId carjackYieldId, NetId personalLockId) {
        carjackYieldId_ = carjackYieldId;
        personalLockId_ = personalLockId;
    }
    // S3.6 helpers for WorldPropController (owner pickup lookup, atomic removal & prop iteration).
    void classifyPickup(uint64_t model, PickupMeta& out) const;
    bool lookupOwnedPickup(NetId id, PickupMeta& out) const;
    bool removeById(Link& link, NetId id);
    void forEachProp(
        const std::function<void(NetId, Thing, bool mine, bool visible, Entity, const Description&, Vec3)>& fn) const;
    // S3.7 helper for ExplosionController (inspect locally owned shared entities for blast/fire edges).
    void forEachOwned(const std::function<void(NetId, Thing, Entity, Vec3)>& fn) const;
    // S4.5/S4.6/S4.7 helper for VehicleDetailController (iterate active shared vehicles).
    void forEachVehicle(const std::function<void(NetId, bool mine, Entity, uint64_t model)>& fn) const;
    void setVehicleDetailOptions(bool typeProfiles, bool liveAppearance, std::function<void()> onAppearanceUpdate = {});
    // S5.5/S5.6/S5.7 helpers for DamageController (remote ped hit polling, authoritative damage, death confirm, melee).
    void setOnOwnedPedDied(std::function<void(NetId, Vec3, Vec3)> fn) { onOwnedPedDied_ = std::move(fn); }
    void forEachRemotePed(const std::function<void(NetId, Entity, Vec3)>& fn) const;
    bool applyRemotePedDamage(NetId id, float effectiveDamage, uint32_t weapon, int32_t bone, Vec3 impulse,
                              Entity attacker, bool& outKilled, Vec3& outPos, bool& outIsCop);
    bool applyPedKilledConfirmation(NetId id, Vec3 deathPos, Vec3 impulse);
    bool applyMeleeImpulseOnPed(NetId id, Vec3 impulse, bool takedown);
    void adoptInteractedObject(Entity obj, uint32_t now, Link* evictLink = nullptr);
    bool wildlifeEnabled() const { return wildlifeEnabled_; }
    void setWildlifeEnabled(bool on, const std::wstring& iniPath);
    // S8.3: expand Host mission entity adoption & visibility from 60/80 m up to 250 m while a mission runs.
    // Metres to the closest living officer, 9999 none around, -1 not known. Looks once a second.
    float nearestPolice(uint32_t now, Vec3 here);
    // This game's officers fighting TARGET stop; returns how many.
    int calmPolice(Entity target);
    void setDowned(bool me, bool peer) { meDown_ = me, peerDown_ = peer; }
    void setMissionActive(bool active) { missionActive_ = active; }
    void setMissionRange(bool active, float farRangeM = 250.f);
    uint16_t farMissionCount() const { return farMissionCount_; }
    std::vector<NetId> visibleRemoteIds() const { return sync_.visibleRemoteIds(); }
    std::vector<NetId> visibleOwnedIds() const { return sync_.visibleOwnedIds(); }
    uint16_t resyncOwnedForPeer(Link& link, const std::vector<NetId>& peerKnown) {
        return sync_.resyncOwnedForPeer(link, peerKnown);
    }
    uint16_t pruneOrphanRemotes(const std::vector<NetId>& peerOwned) {
        return sync_.pruneOrphanRemotes(peerOwned);
    }
    Census census() const { return sync_.census(); }
    Info info() const;

private:
    AsyncSpawn summonSpawn_;
    Description summonDesc_{};
    Vec3 summonPos_{};
    float summonHeading_ = 0;
    Link* summonEvict_ = nullptr;
    SummonDone summonDone_;
    struct Binding {
        Entity ref{};
        bool created = false;          // spawned locally as a remote copy
        bool following = false;        // currently driven by remote owner
        bool readAgain = false;        // this player's car: looked at a second time once it was finished
        bool keptToPartner = false;    // an officer told to go for the partner
        bool handedAway = false;       // originally local native entity that was handed to partner
        bool deadApplied = false;
        bool killedConfirmed = false;  // S5.7 reliable Killed confirmation received for remote ped
        bool wasAlive = false;         // S5.7 alive->dead edge tracking for locally owned peds
        bool lastEngine = false;
        bool lastSiren = false;
        bool lastLights = false;
        Move lastGait = Move::Still;
        uint32_t appliedDescVersion = 0;
        bool needsFullDesc = false;
        uint8_t descRetryCount = 0;
        uint32_t nextDescRetry = 0;
        uint32_t nextDescPoll = 0;
        uint32_t nextTaskMs = 0;
        uint32_t retry = 0, sampled = 0, asked = 0;
        uint32_t spawnTask = 0;
        uint64_t spawnModel = 0;
        uint32_t nextSlowFlags = 0;
        uint32_t nextValidate = 0;
        int8_t maxPassengers = -1;
        bool isAnimal = false;
        uint32_t looksAt = 0;            // when to look whether paint and parts stayed on
        uint8_t looksTries = 0;
        bool deadSeen = false;           // owned ambient ped: looked dead at the last read too
        uint32_t nextCopyCheck = 0;      // copy of a ped: dead or invisible although the partner's is not?
        uint32_t deadCopySince = 0;
        AsyncGive combatGive;
        uint32_t lastCombatWeapon = 0;
        uint32_t nextWeaponSyncMs = 0;
        uint32_t nextShotAtMs = 0;
        uint32_t nextAimTaskMs = 0;
        uint32_t nextTargetCheckMs = 0;
        bool combatModeApplied = false;
        EntityFrame lastFrame{};
        Vec3 pos{};
    };

    struct EntityHash {
        size_t operator()(const Entity& e) const noexcept {
            uint64_t h = e.a ^ (e.b * 0x9E3779B97F4A7C15ull);
            h ^= h >> 30;
            h *= 0xBF58476D1CE4E5B9ull;
            h ^= h >> 27;
            return static_cast<size_t>(h);
        }
    };

    struct PendingAdoption {
        Entity entity{};
        Thing kind = Thing::Object;
        EntityPriority priority = EntityPriority::Interacted;
        bool mission = false;
    };

    void indexBind(NetId id, Entity e);
    void indexUnbind(Entity e);
    void rebuildIndex();
    NetId adoptCore(Entity e, Thing kind, uint32_t now, EntityPriority priority, bool mission, Link* evictLink,
                    bool allowHeavyDesc);
    void queueAdoption(Entity e, Thing kind, EntityPriority priority, bool mission);
    bool allowedModel(const Description& d) const;
    Entity spawnCopy(const Description& d, const EntityFrame& f, uint32_t now, bool& outLoading);
    void configureSpawnedCopy(Entity e, const Description& d) const;
    void dropSpawn(Binding& b);  // a copy still on its way
    void release(Binding& b, bool remoteGone);
    void applyDensityCaps(uint32_t now);
    void restoreDensityCaps();
    void releaseAllAmbient(Link& link);
    void tickHostAmbient(Link& link, uint32_t now, uint8_t ambPhase, Entity me, Vec3 here, Vec3 peerPos, Entity car,
                         Entity puppet, Entity secondary, const std::function<bool(Entity)>& bodyOwns,
                         int& adoptionsThisTick, int& heavyDescThisTick, int maxAdoptions, int maxHeavyDesc,
                         uint8_t effectiveBudget);
    void tickGuestAmbientCleanup(uint32_t now, uint8_t ambPhase, Entity me, Vec3 here, Entity car, Entity puppet,
                                 Entity secondary, const std::function<bool(Entity)>& bodyOwns);
    bool isProtected(Entity e, Entity me, Entity puppet, Entity secondary,
                     const std::function<bool(Entity)>& bodyOwns) const;
    Description readDescription(Entity e, Thing kind, bool mission, bool allowHeavy = true) const;
    bool applyDescription(Entity e, const Description& d, std::string* methodOut) const;
    EntityFrame readFrame(Entity e, Thing kind, uint32_t now, bool fullFlags = true,
                          bool lightweightAmbient = false, Binding* cache = nullptr,
                          Entity me = {}, Entity puppet = {}, bool shareCops = false) const;
    void followEntity(Entity e, Thing kind, const Description& desc, const EntityFrame& f, Binding& b, uint32_t now,
                      bool localRidingOrEntering = false, Entity localPed = {}, Entity puppet = {},
                      Vec3 peerPos = {});

    EntityConfig cfg_;
    bool wildlifeEnabled_ = true;       // S3.8 [world] wildlife=1
    bool vehTypeProfiles_ = true;       // S4.7 [vehicles] type_profiles=1
    bool vehLiveAppearance_ = true;     // S4.4 [vehicles] live_appearance=1
    std::function<void()> onAppearanceUpdate_;
    std::function<void(NetId, Vec3, Vec3)> onOwnedPedDied_;
    bool host_ = true;
    NetId swapTransferId_ = 0;  // S4.3: vehicle currently executing a cooperative driver swap
    NetId carjackYieldId_ = 0;  // S4.10: vehicle currently yielding driver seat after approved NPC carjack
    Entity puppetSeen_{};  // the partner's figure at the last tick
    NetId personalLockId_ = 0;  // S4.9: own personal vehicle blocking partner takeover (PassengerOnly/Locked)
    EntitySync sync_;
    PopulationController pop_;
    std::map<NetId, Binding> bindings_;
    std::unordered_map<Entity, NetId, EntityHash> byEntity_;
    mutable std::unordered_map<uint64_t, bool> allowedCache_;
    std::deque<PendingAdoption> pendingAdoptions_;
    NetId tractor_ = 0, trailer_ = 0;
    uint32_t towSample_ = 0;
    uint32_t nextScan_ = 0;
    uint32_t nextAmbientScan_ = 0;
    // What the last look at the host's traffic found (one log line every 10 s).
    struct TrafficSeen {
        unsigned scanned = 0, extra = 0, moving = 0, movingShared = 0, ownSpeed = 0, noDriver = 0;
        unsigned mission = 0, unknownType = 0, player = 0, offered = 0, tooFar = 0, occupied = 0, closest = 9999;
        unsigned lateRiders = 0;
    };
    TrafficSeen trafficSeen_{};
    void logLooks(const char* whose, NetId id, Entity e, const Description& want, uint32_t base, uint32_t preset,
                  int items, unsigned missing, unsigned tries);
    std::map<uint64_t, int> lawModelsLogged_;
    bool meDown_ = false, peerDown_ = false;
    int looksLeft_ = 12, lawLooksLeft_ = 24, bodyLogs_ = 0;
    std::array<unsigned, 4> copsSeen_{};
    std::unordered_map<NetId, uint8_t> remade_;
    std::vector<std::pair<Entity, bool>> leftBehind_;
    bool vehicleLooks_ = true;       // [entities] vehicle_looks
    int unhiddenCarLogs_ = 0;
    uint32_t spawnPauseUntil_ = 0;
    unsigned modelFailures_ = 0, spawnRefused_ = 0, spawnLost_ = 0;
    uint32_t policeAt_ = 0;
    float policeDist_ = -1.f;
    unsigned revived_ = 0, unhidden_ = 0;  // copies of people that were dead or invisible for no reason
    // Every car around: the scanner's, and those only the game's own list of nearby cars has.
    struct FoundCar {
        Entity ref{};
        Vec3 pos{};
        uint32_t popType = 0;
        bool mission = false, moving = false;
    };
    std::vector<FoundCar> findCars(Entity me, Entity car, Vec3 here, Vec3 other, uint32_t now);
    MotionTracker motion_;
    uint32_t nextTrafficLine_ = 0;
    unsigned trafficLines_ = 0;
    uint8_t scanPhase_ = 0;
    uint8_t ambPhase_ = 0;
    uint16_t scanPedCursor_ = 0;
    uint16_t scanVehCursor_ = 0;
    uint16_t ambPedCursor_ = 0;
    uint16_t guestCleanPedCursor_ = 0;
    uint16_t guestCleanVehCursor_ = 0;
    uint32_t nextCapRefresh_ = 0;
    bool capsSuppressed_ = false;
    float appliedVehCap_ = 1.f;
    float appliedPedCap_ = 1.f;
    PopulationMode lastLoggedPopMode_ = PopulationMode::Off;
    uint32_t spawnFailures_ = 0;
    std::string lastError_;
    bool missionFarActive_ = false;
    float missionFarRangeM_ = 250.f;
    bool missionActive_ = false;
    uint16_t farMissionCount_ = 0;
    NetId sampleCursor_ = 0;
    uint32_t lastHeavyDescAt_ = 0;   // Strict 400 ms cooldown between heavy kit/mod readDescription calls
    uint32_t lastApplyDescAt_ = 0;   // Strict 400 ms cooldown between heavy remote applyDescription calls
    uint32_t tickCounter_ = 0;
    uint32_t nextMissionColPreload_ = 0;
    ecs::SwissWorldScanner swissScanner_;
};

}  // namespace luzlink::game
