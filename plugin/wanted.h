// LuzLink plugin: S3.4 realistic co-op wanted & police controller (script fiber only).
// Wraps core::WantedSync with verified GTA VI 1.0.2.1 PLAYER / LAW / PED natives (docs/research/fahndung.md).
#pragma once
#include <cstdint>
#include <string>

#include "game.h"
#include "luzlink/link.h"
#include "luzlink/wanted.h"

namespace luzlink::game {

class WantedController {
public:
    struct Info {
        WantedConfig config;
        WantedStats stats;
        bool incidentSuppressed = false;
        int suppressedIncident = -1;
        uint32_t puppetGroupApplied = 0;
    };

    void load(const std::wstring& iniPath);
    const WantedConfig& config() const { return cfg_; }
    void setMode(WantedMode mode, const std::wstring& iniPath);
    void setRadius(float radiusM, const std::wstring& iniPath);
    void setShareCops(bool on, const std::wstring& iniPath);
    void setTargetPeer(bool on, const std::wstring& iniPath);

    // Resets state and safely restores any local dispatch suppression / puppet relationship override.
    void reset(bool host, uint32_t now, Entity puppet = {});

    // Handles a decoded Ev::Wanted reliable event.
    bool onEvent(const WantedEvent& ev, uint32_t now);

    // External crime hook (for S5.6 damage / S3.7 explosion / S6.1 robbery).
    void reportCrime(uint8_t minStars, Vec3 crimePos, uint32_t now);
    // S6.5: clears the host's wanted level once both coupled players are hidden/disguised & unseen.
    void clearCoupledEscape();
    // How far the police are (-1 not known) and whether this player only rides along.
    void setPolice(float nearestM, bool passenger) { policeM_ = nearestM, passenger_ = passenger; }

    // Runs once per script tick during an active session.
    void tick(Link& link, uint32_t now, const PedState* peer, Entity puppet, bool sameVehicle, bool suspended,
              WantedNotice* outNotice = nullptr);

    // True when the host should auto-adopt nearby active cops & police vehicles into S3.1 SharedWorld.
    bool shouldShareCops() const { return shareCops_; }
    bool shouldTargetPuppet() const { return targetPuppet_; }
    bool coupled() const { return sync_.coupled(); }
    Info info() const;

private:
    void restoreDispatch();
    void restorePuppetGroup(Entity fallbackPuppet = {});
    void applyDispatchSuppression(Entity me, uint32_t now, bool forceCheck);
    void applyPuppetTargeting(Entity me, Entity puppet);

    WantedConfig cfg_{};
    WantedSync sync_{true};
    float policeM_ = -1.f;
    bool passenger_ = false;
    uint32_t quietSince_ = 0, wantedLogAt_ = 0;
    bool shareCops_ = false;
    bool targetPuppet_ = false;

    // Local game side-effect state (always cleanly restored on decouple / session end).
    bool randomCopsDisabled_ = false;
    int suppressedIncident_ = -1;
    uint32_t lastDispatchCheckAt_ = 0;

    bool puppetTargeted_ = false;
    Entity targetedPuppet_{};
    uint32_t savedPuppetGroup_ = 0;
    uint32_t appliedPuppetGroup_ = 0;
};

}  // namespace luzlink::game
