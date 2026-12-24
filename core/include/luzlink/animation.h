// S2.4: a pose is a renewable lease on the puppet, never a command to modify the world.
#pragma once
#include "luzlink/events.h"
#include "luzlink/motion.h"

namespace luzlink {

enum class Pose : uint8_t { Off, Hands, Phone, Scenario, Door, Item, Clip, Count };

struct Animation {
    uint32_t timeMs = 0;
    uint32_t serial = 0;       // changes on entry/exit, stable during refresh
    Pose pose = Pose::Off;
    uint32_t key = 0, clip = 0; // scenario type, item state, phone state or dictionary + clip
    uint64_t model = 0;         // nearby object model, never a local Entity
    Vec3 point{};               // scenario or object anchor
    uint16_t targetId = 0;      // S3.1 session ID, only for a door or item
    uint16_t phase = 0;         // normalized clip progress, 0..65535
    uint64_t propModel = 0;     // S2.4: held hand prop model hash (cigarette, bottle, bag, etc.)
    uint32_t propItem = 0;      // optional item-interaction item ID / prop hint
    uint8_t propSlot = 0;       // 0=none, 1=right hand, 2=left hand, 3=both/interaction
    bool hasGrip = false;       // how the thing lies in the hand: from the hand's bone, in the bone's own directions
    Vec3 grip{}, gripRot{};     // metres; radians, turned Z X Y
    // With something in each hand the one above is in the right, this one in the left (a pack, a bottle taken out of it).
    uint64_t offModel = 0;
    bool offHasGrip = false;
    Vec3 offGrip{}, offRot{};
    // Where raised hands are: 1 the right, 2 the left. From the middle of the body: to its right, ahead, up.
    uint8_t reach = 0;
    Vec3 reachRight{}, reachLeft{};
};

constexpr uint32_t kRefreshMs = 400, kPoseTimeout = 1200;
const char* poseName(Pose p, bool german = false);
bool validAnimation(const Animation& a);
bool samePose(const Animation& a, const Animation& b);
std::vector<uint8_t> animationPacket(const Animation& a, bool reliable);
bool readAnimation(const std::vector<uint8_t>& bytes, Animation& a, bool reliable);

enum class Update { Quiet, Edge, Refresh };
class AnimationSender {
    Animation last_{};
    bool force_ = false;
public:
    Update sample(Animation& a, uint32_t now);
    // Forces the next active sample to emit a Refresh (e.g. when starting a recording mid-pose, A07).
    void forceRefresh() { force_ = true; }
    const Animation& last() const { return last_; }
};

class AnimationTrack {
    std::vector<Animation> pending_;
    Animation current_{};
public:
    bool push(const Animation& a);
    Animation sample(uint32_t t);
    void clear() { current_ = {}; pending_.clear(); }
};

inline bool canPose(Move m, bool aiming, bool borrowed, Sample sample) {
    return ground(m) && !aiming && !borrowed && sample != Sample::Early &&
           sample != Sample::Held && sample != Sample::Empty;
}

}  // namespace luzlink
