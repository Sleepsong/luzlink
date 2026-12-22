// LuzLink core: S12.5 / S12.10 frame-budget governor & priority-tiered entity sampling policy.
// Pure C++20 — zero game headers, wrap-safe uint32_t math, deterministic unit tests in tests/perf.inc.
//
// Keeps Ghost::tick() well below the < 1.0 ms target budget at FULL visual quality:
//  - Priority-tiered entity sampling intervals match EntitySync::publish() rates (no wasted spinlock natives).
//  - Round-robin ambient slicing caps per-tick entity reads (default 5/tick -> all 24 ambient entities refresh ~4 Hz).
//  - Separates heavy work (scanNearby vs deferred readDescription) so spikes never stack on the same tick.
//  - Soft adaptive damper activates ONLY if smoothed tick time stays > 1.5 ms, and restores smoothly below 0.9 ms.
#pragma once

#include <cstdint>

#include "luzlink/entities.h"

namespace luzlink {

struct PerfGovernorStats {
    uint32_t emaTickUs = 0;         // Exponentially smoothed Ghost::tick() duration (us)
    uint32_t lastTickUs = 0;
    uint8_t dampenLevel = 0;        // 0 = full speed, 1 = soft (> 1.5 ms), 2 = protective (> 2.5 ms)
    uint8_t ambientSliceCap = 5;    // Max ambient entities sampled per tick
    uint32_t dampenTransitions = 0;
    uint32_t heavyDeferrals = 0;
};

class FrameBudgetGovernor {
public:
    static constexpr uint32_t kTargetUs = 1000u;         // 1.0 ms design budget
    static constexpr uint32_t kSoftUpUs = 1500u;         // Enter level 1 if EMA > 1.5 ms for >= 1.5 s
    static constexpr uint32_t kHardUpUs = 2500u;         // Enter level 2 if EMA > 2.5 ms for >= 2.5 s
    static constexpr uint32_t kRecoverDownUs = 900u;     // Step back down if EMA < 0.9 ms for >= 3.0 s
    static constexpr uint32_t kUpHoldMs = 1500u;
    static constexpr uint32_t kDownHoldMs = 3000u;

    void reset(uint32_t now = 0);

    // Feed each completed Ghost::tick() duration (excluding one-shot connect/spawn ticks).
    void observeTick(uint32_t tickUs, uint32_t now, bool ignoreSpike = false);

    // Maximum number of owned non-critical (Ambient/Interacted) entities to sample in a single tick (native fallback).
    uint8_t maxOwnedSamplesPerTick() const;
    // Higher slice cap when lock-free direct CEntity* ECS reads are active (~50 ns/entity, 0 spinlock natives).
    uint8_t maxLockFreeOwnedSamplesPerTick() const;

    // Sampling period (ms) for an owned entity based on priority, player-vehicle status, and distance.
    uint32_t samplePeriodMs(EntityPriority prio, bool isPlayerVehicle, float distM, bool rolling = false) const;

    // Slow-flag refresh period (ms) for vehicle seats/lights/siren/engine and ped combat/fire/ragdoll.
    uint32_t slowFlagsPeriodMs(EntityPriority prio, bool isPlayerVehicle) const;

    // True when a heavy readDescription (outfit kits / vehicle mods) may run this tick without stacking on a scan.
    bool allowHeavyDesc(bool scanRanThisTick);
    // Strict cooldown-paced heavy description gate (default 400 ms between heavy kit/mod reads).
    bool allowHeavyDescTimed(bool scanRanThisTick, uint32_t now, uint32_t lastHeavyAt, uint32_t cooldownMs = 400u);

    // Optional soft ambient budget floor under sustained heavy overload (100% of configured budget at level 0 & 1!).
    uint8_t effectiveAmbientBudget(uint8_t configuredBudget) const;

    uint8_t dampenLevel() const { return dampenLevel_; }
    PerfGovernorStats stats() const;

private:
    static int32_t timeDiff(uint32_t now, uint32_t then) { return static_cast<int32_t>(now - then); }

    uint32_t emaUs_ = 0;
    uint32_t lastUs_ = 0;
    bool haveSample_ = false;
    uint8_t dampenLevel_ = 0;
    uint32_t overSinceMs_ = 0;
    uint32_t underSinceMs_ = 0;
    uint32_t transitions_ = 0;
    uint32_t heavyDeferrals_ = 0;
};

}  // namespace luzlink
