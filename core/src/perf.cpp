#include "luzlink/perf.h"

#include <algorithm>

namespace luzlink {

void FrameBudgetGovernor::reset(uint32_t) {
    emaUs_ = 0;
    lastUs_ = 0;
    haveSample_ = false;
    dampenLevel_ = 0;
    overSinceMs_ = 0;
    underSinceMs_ = 0;
    transitions_ = 0;
    heavyDeferrals_ = 0;
}

void FrameBudgetGovernor::observeTick(uint32_t tickUs, uint32_t now, bool ignoreSpike) {
    lastUs_ = tickUs;
    if (ignoreSpike) return;

    // Clamp pathological OS stall spikes (> 50 ms) so one alt-tab hitch doesn't poison EMA for seconds.
    const uint32_t clamped = std::min<uint32_t>(tickUs, 50000u);
    if (!haveSample_) {
        emaUs_ = clamped;
        haveSample_ = true;
    } else {
        // 1/8 EMA smoothing (~400 ms response at ~19 Hz).
        emaUs_ = (emaUs_ * 7u + clamped) / 8u;
    }

    const uint32_t upThresh = (dampenLevel_ == 0) ? kSoftUpUs : kHardUpUs;
    if (dampenLevel_ < 2 && emaUs_ > upThresh) {
        underSinceMs_ = 0;
        if (!overSinceMs_) overSinceMs_ = now ? now : 1u;
        const uint32_t hold = (dampenLevel_ == 0) ? kUpHoldMs : (kUpHoldMs + 1000u);
        if (timeDiff(now, overSinceMs_) >= static_cast<int32_t>(hold)) {
            dampenLevel_++;
            transitions_++;
            overSinceMs_ = 0;
        }
    } else if (dampenLevel_ > 0 && emaUs_ < kRecoverDownUs) {
        overSinceMs_ = 0;
        if (!underSinceMs_) underSinceMs_ = now ? now : 1u;
        if (timeDiff(now, underSinceMs_) >= static_cast<int32_t>(kDownHoldMs)) {
            dampenLevel_--;
            transitions_++;
            underSinceMs_ = 0;
        }
    } else {
        overSinceMs_ = 0;
        underSinceMs_ = 0;
    }
}

uint8_t FrameBudgetGovernor::maxOwnedSamplesPerTick() const {
    switch (dampenLevel_) {
    case 0: return 5;
    case 1: return 3;
    default: return 2;
    }
}

uint8_t FrameBudgetGovernor::maxLockFreeOwnedSamplesPerTick() const {
    switch (dampenLevel_) {
    case 0: return 48;
    case 1: return 32;
    default: return 16;
    }
}

uint32_t FrameBudgetGovernor::samplePeriodMs(EntityPriority prio, bool isPlayerVehicle, float distM,
                                             bool rolling) const {
    if (isPlayerVehicle || prio == EntityPriority::PlayerVehicle) return 30u;
    if (prio == EntityPriority::Mission) return distM <= 60.f ? 50u : 120u;

    uint32_t base = 200u;
    if (prio == EntityPriority::Interacted || prio == EntityPriority::Prop) {
        base = distM <= 45.f ? 85u : 160u;
    } else if (rolling) {
        // A moving traffic car: as often as publish() sends it.
        base = distM <= 70.f ? 80u : distM <= 130.f ? 120u : 240u;
    } else {
        // Ambient S3.3 traffic & peds: matches EntitySync::publish() cadence (~3-5 Hz) with zero visual loss.
        base = distM <= 45.f ? 200u : 350u;
    }

    if (dampenLevel_ == 1) return (base * 3u) / 2u;
    if (dampenLevel_ >= 2) return base * 2u;
    return base;
}

uint32_t FrameBudgetGovernor::slowFlagsPeriodMs(EntityPriority prio, bool isPlayerVehicle) const {
    if (isPlayerVehicle || prio == EntityPriority::PlayerVehicle) return 200u;
    if (prio == EntityPriority::Mission || prio == EntityPriority::Interacted) {
        return dampenLevel_ >= 2 ? 500u : 300u;
    }
    return dampenLevel_ == 0 ? 500u : 800u;
}

bool FrameBudgetGovernor::allowHeavyDesc(bool scanRanThisTick) {
    if (scanRanThisTick) {
        heavyDeferrals_++;
        return false;
    }
    return true;
}

bool FrameBudgetGovernor::allowHeavyDescTimed(bool scanRanThisTick, uint32_t now, uint32_t lastHeavyAt,
                                              uint32_t cooldownMs) {
    if (scanRanThisTick) {
        heavyDeferrals_++;
        return false;
    }
    if (lastHeavyAt != 0 && timeDiff(now, lastHeavyAt) < static_cast<int32_t>(cooldownMs)) {
        heavyDeferrals_++;
        return false;
    }
    return true;
}

uint8_t FrameBudgetGovernor::effectiveAmbientBudget(uint8_t configuredBudget) const {
    // Full 100% configured traffic budget at level 0 and level 1!
    // Only at sustained > 2.5 ms overload (level 2) gently ease down to 75% (min 12).
    if (dampenLevel_ < 2 || configuredBudget <= 12) return configuredBudget;
    return static_cast<uint8_t>(std::max<int>(12, (static_cast<int>(configuredBudget) * 3) / 4));
}

PerfGovernorStats FrameBudgetGovernor::stats() const {
    PerfGovernorStats s;
    s.emaTickUs = emaUs_;
    s.lastTickUs = lastUs_;
    s.dampenLevel = dampenLevel_;
    s.ambientSliceCap = maxOwnedSamplesPerTick();
    s.dampenTransitions = transitions_;
    s.heavyDeferrals = heavyDeferrals_;
    return s;
}

}  // namespace luzlink
