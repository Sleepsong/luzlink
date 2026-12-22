// OV-02 and S1.7. Pure decisions on metres, m/s and seconds; no game handles.
#pragma once
#include <array>
#include "luzlink/motion.h"

namespace luzlink {

enum class Correction { VelocityBlend, SmoothLerp, HardSnap };
struct CorrectionStep {
    Correction mode;
    Vec3 displacement; // incremental only; a snap uses the exact target
    Vec3 velocity;
};
inline float snapRadius(float speed) {
    return 6.f + .75f * std::clamp(speed, 0.f, 8.f);
}

inline CorrectionStep reconcile(Vec3 miss, Vec3 velocity, float dt) {
    const float distance = length(miss);
    if (distance > snapRadius(lengthXY(velocity))) return {Correction::HardSnap, {}, velocity};
    // Smooth only the excess outside the 2.5 m sphere. Exponential decay is independent of tick rate.
    const bool medium = distance >= 2.5f;
    const float excess = medium ? distance - 2.5f : 0.f;
    const float fraction = medium ? -std::expm1(-4.2f * std::clamp(dt, 0.f, .1f)) * excess / distance : 0.f;
    const Vec3 step = miss * fraction;
    const Vec3 residual = miss - step;
    const float n = length(residual);
    const float cap = std::min(8.f, 3.f + n);
    const Vec3 impulse = residual * (n * 2.5f > cap ? cap / n : 2.5f);
    return {medium ? Correction::SmoothLerp : Correction::VelocityBlend, step, velocity + impulse};
}

// An existing freeze (streaming, story) belongs to its original owner. Only undo our own.
enum class FreezeAction { None, Freeze, Thaw };
struct PauseFreeze {
    bool active = false, owned = false;
    FreezeAction step(bool pause, bool alreadyFrozen) {
        if (active == pause) return FreezeAction::None;
        active = pause;
        if (pause) {
            owned = !alreadyFrozen;
            return owned ? FreezeAction::Freeze : FreezeAction::None;
        }
        const bool thaw = owned && !alreadyFrozen;
        owned = false;
        return thaw ? FreezeAction::Thaw : FreezeAction::None;
    }
};

// B04: bridge the gap after the entry flag goes low. No cover is inferred without an entry or aim.
struct CoverHold {
    bool active = false;
    Vec3 anchor{};
    Move sample(Move observed, Vec3 pos, Vec3 vel) {
        if (observed == Move::Cover) {
            anchor = pos;
            active = true;
        } else if (active && (observed == Move::Still || observed == Move::Walk || observed == Move::Duck) &&
                   length(pos - anchor) < 1.f && lengthXY(vel) < 1.25f) {
            return Move::Cover;
        } else active = false;
        return observed;
    }
};

// VISE, build 1794606036, request layout in docs/research/native-quellen.md.
inline std::array<uint64_t, 16> ragdollRequest() {
    return {0x4349E22Bull | (uint64_t{900} << 32), 1200};
}

}  // namespace luzlink
