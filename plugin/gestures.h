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
    uint8_t raised = 0;
    void readHands(Entity p, Animation& a);

    void load(const std::wstring& ini);
    bool handsActive(uint32_t now) const;
    // Toggles 3 s hands-up on foot (raises hands, or lowers them early if already raised).
    // When allowWhileLockon is true, permits waving/greeting while unarmed-targeting the partner with LT/RMB.
    bool handsUp(uint32_t now, bool allowWhileLockon = false);
    Animation read(const PedState& ped);
    bool known(const Animation& a) const;
};

// The empty bottle one throws away: for the game a weapon for that moment. Shown as a held thing that then flies.
inline constexpr uint32_t kThrownBottle = 0x7834603Fu;
void tickThrown(uint32_t now);  // things thrown by the figure, taken away after a while

// What a figure holds in one hand.
struct HeldThing {
    uint32_t task = 0;
    uint64_t taskModel = 0, model = 0;
    Entity ent{};
    Vec3 grip{}, rot{};
    bool gripped = false;
    uint32_t checkedAt = 0;
    void clear(Entity ped);
    void release(Entity ped, uint32_t now);  // thrown
    void sync(Entity ped, uint8_t slot, uint64_t want, bool hasGrip, Vec3 at, Vec3 turned, uint32_t now);
private:
    void attach(Entity ped, uint8_t slot, bool hasGrip, Vec3 at, Vec3 turned);
};

// Owned by the puppet, stopped before the body is handed back to the player.
class GesturePlayer {
public:
    Entity prop(int slot = 0) const {  // what the figure holds: 1 right, 2 left, 0 whichever
        return slot == 2 || (!slot && !hands_[0].ent.valid()) ? hands_[1].ent : hands_[0].ent;
    }
private:
    Animation active_{};
    uint32_t requestedAt_ = 0, renewed_ = 0, startedAt_ = 0, loggedFailSerial_ = 0;
    bool requested_ = false, started_ = false, verified_ = false;
    HeldThing hands_[2];  // right, left
    Vec3 reach_[2]{}, short_[2]{};
    uint32_t reachAt_[2]{};
    int phoneTries_ = 0;
    bool faceTarget(Entity p, const Animation& a, const GestureReader& local) const;
    void syncProps(Entity p, const Animation& a, uint32_t now);
    void moveHands(Entity p, const Animation& a, uint32_t now);
public:
    void stop(Entity ped);
    bool apply(Entity ped, const Animation& a, const GestureReader& local, uint32_t now, Vec3 at);
};
}  // namespace luzlink::game
