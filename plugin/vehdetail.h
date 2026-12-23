// S4.4/S4.5/S4.6/S4.7 plugin adapter (script fiber only): vehicle kind classifier (64-bit model ABI),
// Msg::VehicleDetail (12, StateKey 7) & Ev::VehicleAction (17, sub-tags 8..14) bidirectional damage/explosion,
// lights/highbeam/indicators/horn/doors, heli rotor, plane landing gear & boat anchor sync.
#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>

#include "luzlink/link.h"
#include "luzlink/vehdetail.h"
#include "shared.h"

namespace luzlink::game {

class VehicleDetailController {
public:
    struct Info {
        VehicleDetailConfig config;
        VehicleDetailStats stats;
    };

    // Cached 64-bit model classifier (IS_THIS_MODEL_A_* via full 64-bit lh::invoke cell).
    static VehicleKind classifyModel(uint64_t model);

    void load(const std::wstring& iniPath);
    void reset();

    const VehicleDetailConfig& config() const { return cfg_; }
    void setDamage(bool on, const std::wstring& iniPath);
    void setRemoteDamage(bool on, const std::wstring& iniPath);
    void setLightsAndHorn(bool on, const std::wstring& iniPath);
    void setTypeProfiles(bool on, const std::wstring& iniPath);
    void setLiveAppearance(bool on, const std::wstring& iniPath);

    void onDetail(const VehicleDetailState& st, const SharedWorld& shared, uint32_t now);
    void onAction(const VehicleDetailAction& ev, Link& link, const SharedWorld& shared, uint32_t now);
    void tick(Link& link, SharedWorld& shared, uint32_t now, bool suspended);

    VehicleKind kindOf(NetId id) const { return sync_.kindOf(id); }
    void noteAppearanceUpdate() { sync_.noteAppearanceUpdate(); }
    Info info() const { return {cfg_, sync_.stats()}; }

private:
    VehicleDetailState readSample(Entity veh, NetId netId, VehicleKind kind, uint32_t now) const;
    void applyCommand(Entity veh, VehicleKind kind, const VehicleApplyCommand& cmd) const;
    // ATTACKING: the player here is aiming or shot a moment ago. Only then can a partner's car be damaged in this game.
    void configureCopyVulnerability(Entity veh, VehicleKind kind, bool attacking) const;

    VehicleDetailConfig cfg_{};
    VehicleDetailSync sync_{};
    uint32_t nextPollAt_ = 0;
    uint32_t nextPruneAt_ = 0;
    size_t rrCursor_ = 0;
    std::unordered_map<NetId, Entity> seenRefs_;  // the copy each damage state was put on
    std::vector<NetId> closeIds_;
    std::unordered_map<NetId, uint8_t> doorLog_;
    int doorLogs_ = 0;
    uint32_t nextDoorPush_ = 0;
    uint32_t attackUntil_ = 0;
    bool attacking_ = false;
};

}  // namespace luzlink::game
