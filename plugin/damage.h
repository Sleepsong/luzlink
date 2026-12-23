// LuzLink plugin: S5.5 (melee & takedowns) + S5.6 (authoritative hit & damage sync, S5.7 NPC death confirmation,
// S5.9 friendly fire). Script fiber only; never touches Story-PERSCHAR or Body::owns() entities.
#pragma once
#include <unordered_map>
#include <cstdint>
#include <functional>
#include <string>

#include "game.h"
#include "luzlink/damage.h"
#include "luzlink/link.h"
#include "luzlink/recording.h"
#include "shared.h"

namespace luzlink::game {

class DamageController {
public:
    struct Info {
        CombatConfig config{};
        CombatStats stats{};
        bool effectiveFriendlyFire = false;
        bool hostFriendlyFire = false;
        bool peerInMelee = false;
    };

    using NotifyFn = std::function<void(const std::string& text, bool popup, int tone)>;
    using CrimeFn = std::function<void(uint8_t minStars, Vec3 pos, uint32_t now)>;

    void load(const std::wstring& iniPath);
    void reset(bool host, uint32_t now);
    void onConnected(bool host, uint32_t now);

    void setFriendlyFire(bool on, const std::wstring& iniPath, uint32_t now);
    void setDamageEnabled(bool on, const std::wstring& iniPath);
    void setMeleeSync(bool on, const std::wstring& iniPath);

    void onPuppetHit(const PuppetHit& hit, Entity puppet, uint32_t now, Entity damager = {},
                     bool allowNpcHostile = false);
    void onOwnedPedDied(NetId id, Vec3 pos, Vec3 vel);
    void onDamageEvent(const DamageEvent& ev, uint32_t now);
    void onMeleeEvent(const MeleeEvent& ev, uint32_t now);
    void onAimOrMelee(const AimOrMeleeState& st, uint32_t now);

    void tick(Link& link, SharedWorld& shared, uint32_t now, Entity puppet, bool suspended, bool recording,
              Recording* rec, const NotifyFn& notify, const CrimeFn& reportCrime,
              const std::function<bool(uint32_t)>& onLethalPartnerHit = {});

    const CombatConfig& config() const { return sync_.config(); }
    Info info() const;

private:
    void pollLocalMelee(Link& link, const SharedWorld& shared, Entity me, Entity puppet, uint32_t now, bool recording,
                        Recording* rec);
    struct HitByMe {
        uint32_t at = 0, toldAt = 0, weapon = 0;
        int32_t bone = 0;
        uint8_t told = 0;
    };
    std::unordered_map<NetId, HitByMe> hitByMe_;
    void pollRemotePedHits(const SharedWorld& shared, Entity me, uint32_t now);
    void applyPartnerDamage(const PartnerDamageOrder& ord, Entity me, Entity puppet, uint32_t now,
                            const std::function<bool(uint32_t)>& onLethalPartnerHit);
    void applyMeleeOrder(const MeleeApplyOrder& ord, SharedWorld& shared, Entity me, Entity puppet);

    CombatSync sync_;
    bool prevMeleeAction_ = false;
    bool prevStealthKill_ = false;
    uint16_t localSwingSeq_ = 0;
    int hitLogs_ = 0, partnerHitLogs_ = 0;
};

}  // namespace luzlink::game
