#include "luzlink/animation.h"

namespace luzlink {

const char* poseName(Pose p, bool german) {
    switch (p) {
    case Pose::Off: return german ? "Keine" : "None";
    case Pose::Hands: return german ? "Hände hoch" : "Hands up";
    case Pose::Phone: return german ? "Telefon" : "Phone";
    case Pose::Scenario: return german ? "Szenario" : "Scenario";
    case Pose::Door: return german ? "Tür" : "Door";
    case Pose::Item: return german ? "Interaktion" : "Interaction";
    case Pose::Clip: return german ? "Geste" : "Gesture";
    default: return "?";
    }
}

bool validAnimation(const Animation& a) {
    if (!a.serial || a.pose >= Pose::Count) return false;
    if (a.propSlot > 3) return false;
    if (a.offModel && (!a.propModel || a.propSlot != 1)) return false;
    if (a.reach > 3 || (a.reach && (a.pose != Pose::Item || !(a.propModel || a.propItem || a.propSlot)))) return false;
    for (const Vec3& v : {a.reachRight, a.reachLeft})
        if (!(length(v) <= 2.f)) return false;
    if (a.offHasGrip && (!(length(a.offGrip) <= 1.f) || !(std::fabs(a.offRot.x) <= 3.2f && std::fabs(a.offRot.y) <= 3.2f && std::fabs(a.offRot.z) <= 3.2f)))
        return false;
    if (a.hasGrip) {
        if (!a.propModel) return false;
        for (float v : {a.grip.x, a.grip.y, a.grip.z})
            if (!(std::fabs(v) <= 1.f)) return false;
        for (float v : {a.gripRot.x, a.gripRot.y, a.gripRot.z})
            if (!(std::fabs(v) <= 3.2f)) return false;
    }
    if (a.pose == Pose::Off && (a.propModel || a.propItem || a.propSlot)) return false;
    const bool target = a.pose == Pose::Door || a.pose == Pose::Item;
    if ((!target && a.model) || (a.targetId && !a.model)) return false;
    if (a.pose == Pose::Scenario || a.model) {
        for (float v : {a.point.x, a.point.y, a.point.z})
            if (!(std::fabs(v) <= kWorldLimit)) return false;
    } else if (a.point.x || a.point.y || a.point.z) return false;
    if (a.pose == Pose::Clip) return a.key && a.clip;
    if (a.clip || a.phase) return false;
    if (a.pose == Pose::Scenario) return a.key != 0;
    if (a.pose == Pose::Phone) return a.key <= 255;
    return a.pose == Pose::Item || !a.key;
}

bool samePose(const Animation& a, const Animation& b) {
    return a.pose == b.pose && a.key == b.key && a.clip == b.clip && a.model == b.model && a.targetId == b.targetId &&
           a.propModel == b.propModel && a.propItem == b.propItem && a.propSlot == b.propSlot && a.offModel == b.offModel &&
           length(a.point - b.point) < 0.5f;
}

std::vector<uint8_t> animationPacket(const Animation& a, bool reliable) {
    if (!validAnimation(a)) return {};
    Writer w;
    if (reliable) {
        w.u8(static_cast<uint8_t>(Msg::Event));
        w.u8(static_cast<uint8_t>(Ev::Animation));
    }
    w.u8(static_cast<uint8_t>(Msg::Animation));
    w.u32(a.timeMs);
    w.u32(a.serial);
    w.u8(static_cast<uint8_t>(a.pose));
    w.u32(a.key);
    w.u32(a.clip);
    w.u16(a.pose == Pose::Clip ? a.phase : a.targetId);
    w.u64(a.model);
    for (float v : {a.point.x, a.point.y, a.point.z}) w.i32(static_cast<int32_t>(std::lround(v * 100)));
    if (a.propModel != 0 || a.propItem != 0 || a.propSlot != 0) {
        w.u64(a.propModel);
        w.u32(a.propItem);
        w.u8(a.propSlot);
        // What else there is to say about the hands: only with a byte that names it.
        const uint8_t more = static_cast<uint8_t>((a.hasGrip ? 1 : 0) | (a.offModel ? 2 : 0) | (a.offModel && a.offHasGrip ? 4 : 0) | (a.reach & 3) << 3);
        const auto put = [&w](Vec3 v) {
            for (float f : {v.x, v.y, v.z}) w.i16(static_cast<int16_t>(std::lround(f * 10000)));
        };
        if (more) w.u8(more);
        if (more & 1) put(a.grip), put(a.gripRot);
        if (more & 2) w.u64(a.offModel);
        if (more & 4) put(a.offGrip), put(a.offRot);
        if (more & 8) put(a.reachRight);
        if (more & 16) put(a.reachLeft);
    }
    return w.bytes();
}

bool readAnimation(const std::vector<uint8_t>& bytes, Animation& out, bool reliable) {
    const size_t baseLen = reliable ? 42u : 40u;
    const size_t extLen = baseLen + 13u;
    if (bytes.size() != baseLen && bytes.size() < extLen) return false;
    Reader r(bytes.data(), bytes.size());
    if (reliable && (r.u8() != static_cast<uint8_t>(Msg::Event) || r.u8() != static_cast<uint8_t>(Ev::Animation))) return false;
    if (r.u8() != static_cast<uint8_t>(Msg::Animation)) return false;
    Animation a;
    a.timeMs = r.u32();
    a.serial = r.u32();
    a.pose = static_cast<Pose>(r.u8());
    a.key = r.u32();
    a.clip = r.u32();
    if (a.pose == Pose::Clip) a.phase = r.u16();
    else a.targetId = r.u16();
    a.model = r.u64();
    a.point = {r.i32() / 100.f, r.i32() / 100.f, r.i32() / 100.f};
    if (bytes.size() >= extLen) {
        a.propModel = r.u64();
        a.propItem = r.u32();
        a.propSlot = r.u8();
        if (!a.propModel && !a.propItem && !a.propSlot) return false;
        if (bytes.size() > extLen) {
            const uint8_t more = r.u8();
            const auto get = [&r] {
                Vec3 v;
                for (float* f : {&v.x, &v.y, &v.z}) *f = r.i16() / 10000.f;
                return v;
            };
            if (!more || more > 31 || ((more & 4) && !(more & 2))) return false;
            if (more & 1) a.hasGrip = true, a.grip = get(), a.gripRot = get();
            if (more & 2) a.offModel = r.u64();
            if (more & 4) a.offHasGrip = true, a.offGrip = get(), a.offRot = get();
            a.reach = static_cast<uint8_t>(more >> 3 & 3);
            if (more & 8) a.reachRight = get();
            if (more & 16) a.reachLeft = get();
        }
    }
    if (!r.ok() || r.left() || !validAnimation(a)) return false;
    out = a;
    return true;
}

Update AnimationSender::sample(Animation& a, uint32_t now) {
    const bool edge = !samePose(a, last_);
    const bool wantRefresh = force_ && a.pose != Pose::Off;
    // A hand on its way somewhere is told as it goes.
    const bool moved = a.reach != last_.reach || ((a.reach & 1) && length(a.reachRight - last_.reachRight) > 0.03f) ||
                       ((a.reach & 2) && length(a.reachLeft - last_.reachLeft) > 0.03f);
    if (!edge && moved && a.pose == Pose::Item && timeDiff(now, last_.timeMs) >= 60) {
        // goes out below
    } else if (!edge && !wantRefresh &&
        (a.pose == Pose::Off || timeDiff(now, last_.timeMs) < static_cast<int32_t>(kRefreshMs)))
        return Update::Quiet;
    a.timeMs = now;
    a.serial = last_.serial + (edge ? 1u : 0u);
    if (!a.serial) a.serial = 1;
    if (!validAnimation(a)) return Update::Quiet;
    force_ = false;
    last_ = a;
    return edge ? Update::Edge : Update::Refresh;
}

bool AnimationTrack::push(const Animation& a) {
    if (!validAnimation(a)) return false;
    if (current_.serial) {
        const int32_t dt = timeDiff(a.timeMs, current_.timeMs);
        if (dt < 0 || (dt == 0 && timeDiff(a.serial, current_.serial) <= 0)) return false;
    }
    auto it = std::lower_bound(pending_.begin(), pending_.end(), a.timeMs,
        [](const Animation& x, uint32_t stamp) { return timeDiff(x.timeMs, stamp) < 0; });
    if (it != pending_.end() && it->timeMs == a.timeMs) {
        if (timeDiff(a.serial, it->serial) > 0) {
            *it = a;
            return true;
        }
        return false;
    }
    pending_.insert(it, a);
    if (pending_.size() > 64) pending_.pop_back();
    return true;
}

Animation AnimationTrack::sample(uint32_t t) {
    while (!pending_.empty() && timeDiff(t, pending_.front().timeMs) >= 0) {
        const Animation a = pending_.front();
        pending_.erase(pending_.begin());
        if (!current_.serial || timeDiff(a.serial, current_.serial) > 0 ||
            (a.serial == current_.serial && samePose(a, current_))) current_ = a;
    }
    if (timeDiff(t, current_.timeMs) >= static_cast<int32_t>(kPoseTimeout)) return {};
    return current_;
}

}  // namespace luzlink
