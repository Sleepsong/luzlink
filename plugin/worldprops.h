// LuzLink plugin: S3.5 (doors, gates, barriers) & S3.6 (objects, pickups, loot) script-fiber controller.
// Wraps core::WorldPropSync with verified GTA VI 1.0.2.1 64-bit door & pickup/object natives
// (docs/research/welt-props.md). Never calls bulk door lookup natives; strictly script fiber only.
#pragma once
#include <cstdint>
#include <functional>
#include <deque>
#include <map>
#include <string>
#include <vector>

#include "game.h"
#include "luzlink/link.h"
#include "luzlink/worldprops.h"

namespace luzlink::game {

class SharedWorld;

class WorldPropController {
public:
    struct Info {
        WorldPropConfig config;
        WorldPropStats stats;
        uint16_t watchedDoors = 0;
        uint16_t pendingDoorApplies = 0;
    };

    // Optional S6.4 / S7.1 hook invoked when the local player wins a PickupKind::Cash grant.
    using CashGrantHook = std::function<void(uint32_t itemHash, uint32_t amount, Vec3 pos)>;
    // Notification callback (message, popup, tone).
    using NoticeFn = std::function<void(const std::string&, bool, int)>;

    void load(const std::wstring& iniPath);
    const WorldPropConfig& config() const { return cfg_; }
    void setDoorsEnabled(bool on, const std::wstring& iniPath);
    void setPickupsEnabled(bool on, const std::wstring& iniPath);
    void setObjectsEnabled(bool on, const std::wstring& iniPath);
    void setCashHook(CashGrantHook hook) { cashHook_ = std::move(hook); }

    // Resets runtime state; keepDoors=true preserves the 64-door ring table across reconnects.
    void reset(bool host, bool keepDoors);

    // Called once a session connects (host queues a DoorSnapshot of active overrides).
    void onConnected(bool host, uint32_t now);

    // Handles a decoded Ev::WorldProp reliable event.
    bool onEvent(const WorldPropEvent& ev, uint32_t now, SharedWorld& shared);

    // Runs once per script tick during an active session (bounded < 0.1 ms, 5 Hz scans).
    void tick(Link& link, SharedWorld& shared, uint32_t now, Entity gestureObject, bool suspended,
              const NoticeFn& say = {});

    Info info() const;

private:
    struct WatchedDoor {
        uint64_t doorId = 0;
        Vec3 anchor{};
        bool mission = false;
        uint32_t lastSeenMs = 0;
    };

    void watchEntityIfDoor(Entity obj, uint32_t now);
    bool readDoorState(uint64_t doorId, float& outRatio, uint8_t& outFlags) const;
    bool applyDoorState(const DoorState& state) const;
    void applyPickupGrantPayout(Entity me, const PickupGrant& g, const NoticeFn& say);
    void stepGives(Entity me);  // picked-up weapons, one at a time over ticks

    WorldPropConfig cfg_{};
    WorldPropSync sync_{true};
    bool host_ = true;

    std::map<uint64_t, WatchedDoor> watchedDoors_;
    std::map<uint64_t, DoorState> deferredDoorApplies_;  // Waiting for door streaming/physics within 120 m
    std::map<NetId, Vec3> trackedOwnedPickups_;          // Detects owner local collection when entity vanishes
    struct Opening {
        uint32_t at = 0;
        int tries = 0;
    };
    std::map<uint64_t, Opening> opening_;  // the partner's open doors, until they are open here
    int openLogs_ = 0;
    uint32_t scans_ = 0;
    int doorLogs_ = 0;
    mutable int appliedLogs_ = 0;
    uint32_t nextScanMs_ = 0;
    uint32_t nextDeferredApplyMs_ = 0;
    CashGrantHook cashHook_;
    std::deque<std::pair<uint32_t, uint32_t>> gives_;  // weapon hash, ammo
    AsyncGive give_;
};

}  // namespace luzlink::game
