// LuzLink plugin: S5.8 downed/bleedout, partner revive & co-op respawn controller (+ S5.10 wheel slow-mo & reload
// stats). Script fiber only; always restores player control & invincibility on revive, respawn, leave and reload.
#pragma once
#include <cstdint>
#include <functional>
#include <string>

#include "game.h"
#include "luzlink/downed.h"
#include "luzlink/link.h"

namespace luzlink::game {

class DownedController {
public:
    struct Info {
        DownedConfig config{};
        DownedStats stats{};
        DownedPhase localPhase = DownedPhase::Alive;
        DownedPhase peerPhase = DownedPhase::Alive;
        uint32_t localBleedoutLeftMs = 0;
        uint32_t peerBleedoutLeftMs = 0;
        float localGiveUpProgress = 0.f;
        float localReviveProgress = 0.f;
        bool localRevivingPeer = false;
        bool peerNearRevivable = false;
    };

    using NotifyFn = std::function<void(const std::string& text, bool popup, int tone)>;
    using SkyRespawnFn = std::function<bool()>;

    void load(const std::wstring& iniPath);
    void reset(bool host, uint32_t now);
    void onDisconnect(uint32_t now);

    void setEnabled(bool on, const std::wstring& iniPath, uint32_t now);
    void setNoWheelSlowmo(bool on, const std::wstring& iniPath);
    void setReloadSync(bool on, const std::wstring& iniPath);

    bool triggerLocalDownFromDamage(uint32_t now, bool byPartner);
    void onEvent(const DownedEvent& ev, uint32_t now);
    void noteReloadReplayed() { sync_.noteReloadReplayed(); }

    void tick(Link& link, uint32_t now, bool connected, bool suspended, bool giveUpHeld, bool reviveHeld,
              bool havePeerPos, Vec3 peerPos, Entity puppet, bool skyActive, const NotifyFn& notify,
              const SkyRespawnFn& triggerSkyRespawn);

    const DownedConfig& config() const { return sync_.config(); }
    bool peerNearRevivable() const { return sync_.peerNearRevivable(); }
    bool localDowned() const {
        const auto p = sync_.localPhase();
        return p == DownedPhase::Downed || p == DownedPhase::BeingRevived;
    }
    bool peerDowned() const {
        const auto p = sync_.peerPhase();
        return p == DownedPhase::Downed || p == DownedPhase::BeingRevived;
    }
    Info info() const;

private:
    void restoreAllPlayerGuards();
    // The police leave whoever lies on the ground alone, and take notice again once they are up.
    void quietPolice(bool meDown, bool peerDown, Entity me, Entity puppet);
    Entity ignoredMe_{}, ignoredPuppet_{};
    void executeAction(const DownedAction& act, Entity me, uint32_t now, bool havePeerPos, Vec3 peerPos,
                       const SkyRespawnFn& triggerSkyRespawn);

    DownedSync sync_;
    bool injGuardActive_ = false;
    bool downLocksActive_ = false;
    bool graceInvincible_ = false;
    bool waitingSkyLand_ = false;
    uint32_t nextLocalCowerAt_ = 0;
    uint32_t nextPeerCowerAt_ = 0;
};

}  // namespace luzlink::game
