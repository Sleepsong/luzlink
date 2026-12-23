#pragma once
#include "luzlink/animation.h"
#include "natives.h"
#include <array>

namespace luzlink::game {
struct ClipPair { uint32_t dict = 0, clip = 0; };

struct GestureReader {
    std::array<ClipPair, 8> clips{};
    bool allowNodes = false;
    uint32_t handsAt = 0;
    Entity handsPed{};
    Entity localObject{}, remoteObject{};  // script-local references, never serialized
    int lastPhoneSig = -1, phoneProbeLogs = 0;
    uint64_t lastItemSig = 0;
    int itemProbeLogs = 0;
    uint32_t lastReadMs = 0;
    Animation cachedAnim{};
    Entity cachedLocalObject{};

    void load(const std::wstring& ini);
    bool handsActive(uint32_t now) const;
    // Toggles 3 s hands-up on foot (raises hands, or lowers them early if already raised).
    // When allowWhileLockon is true, permits waving/greeting while unarmed-targeting the partner with LT/RMB.
    bool handsUp(uint32_t now, bool allowWhileLockon = false);
    Animation read(const PedState& ped);
    bool known(const Animation& a) const;
};

// Owned by the puppet, stopped before the body is handed back to the player.
class GesturePlayer {
public:
    Entity prop() const { return propEnt_; }  // what the figure holds
private:
    Animation active_{};
    uint32_t requestedAt_ = 0, renewed_ = 0, startedAt_ = 0, loggedFailSerial_ = 0;
    uint32_t stateAt_ = 0, restKey_ = 0, bittenAt_ = 0;
    bool restKnown_ = false, toMouth_ = false;
    uint64_t mouthModel_ = 0;
    bool requested_ = false, started_ = false, verified_ = false;
    uint32_t propTask_ = 0;
    uint64_t propTaskModel_ = 0, propEntModel_ = 0;
    uint8_t propSlot_ = 0;
    Entity propEnt_{};
    int phoneTries_ = 0;
    bool faceTarget(Entity p, const Animation& a, const GestureReader& local) const;
    void clearProp(Entity p);
    void syncProp(Entity p, const Animation& a, uint32_t now);
    void attachProp(Entity p, const Animation& a);
    Vec3 grip_{}, gripRot_{};
    bool gripped_ = false;
public:
    void stop(Entity ped);
    bool apply(Entity ped, const Animation& a, const GestureReader& local, uint32_t now, Vec3 at);
};
}  // namespace luzlink::game
