#include "luzlink/wanted.h"

#include <algorithm>
#include <cmath>

#include "luzlink/interp.h"
#include "luzlink/wire.h"

namespace luzlink {

namespace {

bool finitePos(Vec3 p) {
    return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z) &&
           std::fabs(p.x) <= kWorldLimit && std::fabs(p.y) <= kWorldLimit && std::fabs(p.z) <= kWorldLimit;
}

int32_t quantPos(float v) {
    if (!std::isfinite(v)) return 0;
    return static_cast<int32_t>(std::clamp(std::round(static_cast<double>(v) / kPosStep), -2147483647.0, 2147483647.0));
}

}  // namespace

const char* wantedModeName(WantedMode m, bool german) {
    switch (m) {
    case WantedMode::Off: return german ? "Aus" : "Off";
    case WantedMode::Proximity: return german ? "Nahbereich (Realistisch)" : "Proximity (Realistic)";
    case WantedMode::Always: return german ? "Immer gemeinsam" : "Always shared";
    default: return "?";
    }
}

std::vector<uint8_t> encodeEvent(const WantedEvent& e) {
    Writer w;
    w.u8(static_cast<uint8_t>(Msg::Event));
    w.u8(static_cast<uint8_t>(Ev::Wanted));
    w.u8(static_cast<uint8_t>(e.op));
    w.u8(e.stars);
    w.u8(e.flags);
    w.u8(static_cast<uint8_t>(e.mode));
    w.u16(e.radiusM);
    w.u32(e.seq);
    w.u32(e.timeMs);
    w.i32(quantPos(e.crimePos.x));
    w.i32(quantPos(e.crimePos.y));
    w.i32(quantPos(e.crimePos.z));
    return w.bytes();
}

bool decodeEvent(const std::vector<uint8_t>& message, WantedEvent& out) {
    if (eventKind(message) != static_cast<uint8_t>(Ev::Wanted)) return false;
    Reader r(message.data() + 2, message.size() - 2);
    WantedEvent e;
    const uint8_t op = r.u8();
    e.stars = r.u8();
    e.flags = r.u8();
    const uint8_t mode = r.u8();
    e.radiusM = r.u16();
    e.seq = r.u32();
    e.timeMs = r.u32();
    const float x = r.i32() * kPosStep;
    const float y = r.i32() * kPosStep;
    const float z = r.i32() * kPosStep;
    e.crimePos = {x, y, z};
    if (!r.ok() || !r.atEnd()) return false;
    if (op > static_cast<uint8_t>(WantedOp::Decouple)) return false;
    if (e.stars > kMaxWantedStars) return false;
    if (mode > static_cast<uint8_t>(WantedMode::Always)) return false;
    if (e.radiusM != 0 && (e.radiusM < static_cast<uint16_t>(kMinWantedRadiusM) ||
                           e.radiusM > static_cast<uint16_t>(kMaxWantedRadiusM)))
        return false;
    if (!finitePos(e.crimePos)) return false;
    e.op = static_cast<WantedOp>(op);
    e.mode = static_cast<WantedMode>(mode);
    out = e;
    return true;
}

void WantedSync::reset(bool host, uint32_t now) {
    (void)now;
    host_ = host;
    coupled_ = false;
    haveLocal_ = false;
    lastLocalStars_ = 0;
    authStars_ = 0;
    peerSpotted_ = false;
    clearHold_ = false;
    clearedAt_ = 0;
    clearedStars_ = 0;
    haveHostPolicy_ = false;
    hostMode_ = WantedMode::Proximity;
    hostRadiusM_ = kDefaultWantedRadiusM;
    haveSpatial_ = false;
    lastLocalPos_ = {};
    lastHasPeer_ = false;
    lastPeerPos_ = {};
    lastDist_ = 1e9f;
    lastSameVehicle_ = false;
    closeSince_ = 0;
    splitSince_ = 0;
    applyGraceUntil_ = 0;
    appliedTarget_ = 0;
    lastStateSentAt_ = 0;
    lastSentStars_ = 0;
    lastSentSpotted_ = false;
    lastSpottedChangeAt_ = 0;
    lastCrimeSentAt_ = 0;
    lastReportedStars_ = 0;
    lastBringHeatAt_ = 0;
    decoupleCooldownUntil_ = 0;
    lastReapplyAt_ = 0;
    seqOut_ = 0;
    lastSeqIn_ = 0;
    haveSeqIn_ = false;
    pendingApply_ = false;
    pendingApplyStars_ = 0;
    pendingCrimeCoords_ = false;
    pendingCrimePos_ = {};
    pendingNotice_ = WantedNotice::None;
    pendingOut_.clear();
    stats_ = WantedStats{};
    stats_.host = host;
}

float WantedSync::clampRadius(float r) const {
    if (!std::isfinite(r)) return kDefaultWantedRadiusM;
    return std::clamp(r, kMinWantedRadiusM, kMaxWantedRadiusM);
}

WantedMode WantedSync::effectiveMode(const WantedConfig& cfg) const {
    if (!host_ && haveHostPolicy_) return hostMode_;
    return cfg.mode;
}

float WantedSync::effectiveRadius(const WantedConfig& cfg) const {
    if (!host_ && haveHostPolicy_) return clampRadius(hostRadiusM_);
    return clampRadius(cfg.radiusM);
}

void WantedSync::queueState(uint32_t now, uint8_t stars, bool spotted, bool clear, Vec3 crimePos, bool hasCrimePos,
                            const WantedConfig& cfg) {
    WantedEvent e;
    e.op = WantedOp::State;
    e.stars = std::min(stars, kMaxWantedStars);
    e.mode = cfg.mode;
    e.radiusM = static_cast<uint16_t>(std::lround(clampRadius(cfg.radiusM)));
    e.seq = ++seqOut_;
    e.timeMs = now;
    if (clear || e.stars == 0) {
        e.stars = 0;
        e.flags |= kWantedFlagClear;
    } else {
        e.flags |= kWantedFlagCoupled;
        if (spotted) e.flags |= kWantedFlagSpotted;
    }
    if (hasCrimePos && finitePos(crimePos)) {
        e.flags |= kWantedFlagHasCrimePos;
        e.crimePos = crimePos;
    }
    pendingOut_.push_back(e);
    lastStateSentAt_ = now ? now : 1;
    lastSentStars_ = e.stars;
    lastSentSpotted_ = spotted;
    stats_.statesSent++;
}

void WantedSync::queueDecouple(uint32_t now, uint8_t stars, const WantedConfig& cfg) {
    WantedEvent e;
    e.op = WantedOp::Decouple;
    e.stars = std::min(stars, kMaxWantedStars);
    e.mode = host_ ? cfg.mode : effectiveMode(cfg);
    e.radiusM = static_cast<uint16_t>(std::lround(host_ ? clampRadius(cfg.radiusM) : effectiveRadius(cfg)));
    e.seq = ++seqOut_;
    e.timeMs = now;
    pendingOut_.push_back(e);
    stats_.decouplesSent++;
}

void WantedSync::queueCrimeReport(uint32_t now, uint8_t stars, bool spotted, bool sameVehicle, bool bringingHeat,
                                  Vec3 crimePos, bool hasCrimePos, const WantedConfig& cfg) {
    WantedEvent e;
    e.op = WantedOp::CrimeReport;
    e.stars = std::clamp<uint8_t>(stars, 1, kMaxWantedStars);
    e.mode = effectiveMode(cfg);
    e.radiusM = static_cast<uint16_t>(std::lround(effectiveRadius(cfg)));
    e.seq = ++seqOut_;
    e.timeMs = now;
    if (spotted) e.flags |= kWantedFlagSpotted;
    if (sameVehicle) e.flags |= kWantedFlagSharedVehicle;
    if (bringingHeat) e.flags |= kWantedFlagBringingHeat;
    if (hasCrimePos && finitePos(crimePos)) {
        e.flags |= kWantedFlagHasCrimePos;
        e.crimePos = crimePos;
    }
    pendingOut_.push_back(e);
    lastCrimeSentAt_ = now ? now : 1;
    lastReportedStars_ = e.stars;
    stats_.crimesSent++;
}

bool WantedSync::onEvent(const WantedEvent& ev, uint32_t now, const WantedConfig& cfg) {
    if (ev.stars > kMaxWantedStars) return false;
    // Monotonic sequence guard (accepts seq == 1 for fresh sender generation).
    if (ev.seq != 0 && haveSeqIn_ && ev.seq != 1 && ev.seq <= lastSeqIn_) return false;
    if (ev.seq != 0) {
        lastSeqIn_ = ev.seq;
        haveSeqIn_ = true;
    }

    if (host_) {
        if (ev.op == WantedOp::Decouple) {
            stats_.decouplesRecv++;
            if (coupled_) {
                coupled_ = false;
                splitSince_ = 0;
                closeSince_ = 0;
                pendingNotice_ = WantedNotice::SplitApart;
            }
            return true;
        }
        if (ev.op != WantedOp::CrimeReport) return false;
        stats_.crimesRecv++;
        if (cfg.mode == WantedMode::Off || ev.stars == 0) return true;
        // Sent before the partner's game took the clear: the chase we both just escaped, not a new one.
        if (clearHold_ && (ev.flags & kWantedFlagBringingHeat) && ev.stars <= clearedStars_ &&
            timeDiff(now, clearedAt_) < static_cast<int32_t>(kClearHoldMs))
            return true;

        const float radius = clampRadius(cfg.radiusM);
        const float splitRadius = radius + std::max(10.f, cfg.splitExtraM);
        const bool peerClaimsSameVeh = (ev.flags & kWantedFlagSharedVehicle) != 0;
        const bool hostContradictsSameVeh =
            haveSpatial_ && !lastSameVehicle_ && lastHasPeer_ && lastDist_ > splitRadius;
        const bool sameVeh = lastSameVehicle_ || (peerClaimsSameVeh && !hostContradictsSameVeh);
        bool nearEnough = (cfg.mode == WantedMode::Always) || coupled_ || sameVeh;
        if (!nearEnough && haveSpatial_) {
            if (lastHasPeer_ && lastDist_ <= radius) nearEnough = true;
            else if ((ev.flags & kWantedFlagHasCrimePos) && length(ev.crimePos - lastLocalPos_) <= radius)
                nearEnough = true;
        }
        if (!nearEnough) {
            stats_.crimesIgnoredFar++;
            return true;
        }

        const bool wasCoupled = coupled_;
        coupled_ = true;
        splitSince_ = 0;
        closeSince_ = 0;
        peerSpotted_ = (ev.flags & kWantedFlagSpotted) != 0;

        const uint8_t curHost = std::max(lastLocalStars_,
                                         (applyGraceUntil_ && timeDiff(now, applyGraceUntil_) < 0) ? appliedTarget_ : uint8_t{0});
        const uint8_t nextStars = std::max(curHost, ev.stars);
        authStars_ = nextStars;
        if (nextStars > lastLocalStars_) {
            pendingApply_ = true;
            pendingApplyStars_ = nextStars;
            appliedTarget_ = nextStars;
            applyGraceUntil_ = (now + kApplyGraceMs) ? (now + kApplyGraceMs) : 1;
        }
        if ((ev.flags & kWantedFlagHasCrimePos) && finitePos(ev.crimePos)) {
            pendingCrimeCoords_ = true;
            pendingCrimePos_ = ev.crimePos;
        }
        if (!wasCoupled) pendingNotice_ = WantedNotice::CoupledJoin;
        queueState(now, nextStars, true, false,
                   (ev.flags & kWantedFlagHasCrimePos) ? ev.crimePos : lastLocalPos_,
                   (ev.flags & kWantedFlagHasCrimePos) || haveSpatial_, cfg);
        return true;
    }

    // Guest side.
    if (ev.op == WantedOp::CrimeReport) return false;
    haveHostPolicy_ = true;
    hostMode_ = ev.mode;
    if (ev.radiusM >= static_cast<uint16_t>(kMinWantedRadiusM) &&
        ev.radiusM <= static_cast<uint16_t>(kMaxWantedRadiusM))
        hostRadiusM_ = static_cast<float>(ev.radiusM);

    if (ev.op == WantedOp::Decouple) {
        stats_.decouplesRecv++;
        if (coupled_) {
            coupled_ = false;
            authStars_ = 0;
            splitSince_ = 0;
            closeSince_ = 0;
            // OV-28: prevent immediate CrimeReport ping-pong after host decouple while seats/positions settle.
            lastBringHeatAt_ = now ? now : 1;
            const uint32_t holdEnd = now + kDecoupleCooldownMs;
            decoupleCooldownUntil_ = holdEnd ? holdEnd : 1;
            pendingNotice_ = WantedNotice::SplitApart;
        }
        return true;
    }

    // WantedOp::State from Host.
    stats_.statesRecv++;
    if (ev.mode == WantedMode::Off) {
        coupled_ = false;
        authStars_ = 0;
        return true;
    }

    const bool isClear = (ev.flags & kWantedFlagClear) != 0 || ev.stars == 0;
    if (isClear) {
        if (coupled_) {
            clearHold_ = true;
            clearedAt_ = now;
            clearedStars_ = std::max(authStars_, lastLocalStars_);
            lastReapplyAt_ = now ? now : 1;
            coupled_ = false;
            authStars_ = 0;
            peerSpotted_ = false;
            splitSince_ = 0;
            closeSince_ = 0;
            pendingApply_ = true;
            pendingApplyStars_ = 0;
            appliedTarget_ = 0;
            applyGraceUntil_ = (now + kApplyGraceMs) ? (now + kApplyGraceMs) : 1;
            pendingNotice_ = WantedNotice::EscapedTogether;
        }
        return true;
    }

    if ((ev.flags & kWantedFlagCoupled) == 0) return true;

    const bool wasCoupled = coupled_;
    clearHold_ = false;
    coupled_ = true;
    authStars_ = ev.stars;
    peerSpotted_ = (ev.flags & kWantedFlagSpotted) != 0;
    splitSince_ = 0;
    closeSince_ = 0;
    if (!wasCoupled) pendingNotice_ = WantedNotice::CoupledJoin;

    if (!haveLocal_ || lastLocalStars_ != ev.stars) {
        pendingApply_ = true;
        pendingApplyStars_ = ev.stars;
        appliedTarget_ = ev.stars;
        applyGraceUntil_ = (now + kApplyGraceMs) ? (now + kApplyGraceMs) : 1;
        lastReapplyAt_ = now ? now : 1;
    }
    return true;
}

void WantedSync::reportLocalCrime(uint8_t minStars, Vec3 crimePos, uint32_t now, const WantedConfig& cfg) {
    const uint8_t stars = std::clamp<uint8_t>(minStars, 1, kMaxWantedStars);
    const WantedMode mode = effectiveMode(cfg);
    if (mode == WantedMode::Off) return;
    const float radius = effectiveRadius(cfg);
    const bool nearPeer =
        mode == WantedMode::Always || coupled_ || lastSameVehicle_ || (lastHasPeer_ && lastDist_ <= radius);
    if (!nearPeer) return;

    if (host_) {
        const bool wasCoupled = coupled_;
        coupled_ = true;
        splitSince_ = 0;
        const uint8_t nextStars = std::max(lastLocalStars_, stars);
        authStars_ = nextStars;
        if (nextStars > lastLocalStars_) {
            pendingApply_ = true;
            pendingApplyStars_ = nextStars;
            appliedTarget_ = nextStars;
            applyGraceUntil_ = (now + kApplyGraceMs) ? (now + kApplyGraceMs) : 1;
        }
        if (!wasCoupled) pendingNotice_ = WantedNotice::CoupledJoin;
        queueState(now, nextStars, true, false, crimePos, finitePos(crimePos), cfg);
        return;
    }

    if (coupled_ && stars <= authStars_) return;
    if (!lastCrimeSentAt_ || stars > lastReportedStars_ ||
        timeDiff(now, lastCrimeSentAt_) >= static_cast<int32_t>(kCrimeReportCooldownMs)) {
        queueCrimeReport(now, stars, true, lastSameVehicle_, false, crimePos, finitePos(crimePos), cfg);
    }
}

WantedCommands WantedSync::tick(const WantedSample& in, const WantedConfig& cfg) {
    WantedCommands cmd;
    const uint32_t now = in.now;
    const uint8_t localStars = std::min(in.localStars, kMaxWantedStars);
    const WantedMode mode = effectiveMode(cfg);
    const float radius = effectiveRadius(cfg);
    const float splitRadius = radius + std::max(10.f, cfg.splitExtraM);
    const float closeRadius = std::min(radius * std::clamp(cfg.closeJoinRatio, 0.1f, 1.f), 55.f);

    // Update spatial memory.
    haveSpatial_ = true;
    lastLocalPos_ = in.localPos;
    lastHasPeer_ = in.hasPeer;
    lastPeerPos_ = in.peerPos;
    lastSameVehicle_ = in.sameVehicle;
    const float dist = in.hasPeer ? length(in.localPos - in.peerPos) : -1.f;
    lastDist_ = in.hasPeer ? dist : 1e9f;

    const bool inCrimeRadius = in.hasPeer && (in.sameVehicle || dist <= radius);
    const bool inCloseChase = in.hasPeer && (in.sameVehicle || dist <= closeRadius);
    const bool outsideSplit = !in.hasPeer || (!in.sameVehicle && dist > splitRadius);

    // Drain any pending actions queued by onEvent() / reportLocalCrime().
    if (pendingApply_) {
        cmd.applyStars = true;
        cmd.targetStars = pendingApplyStars_;
        pendingApply_ = false;
    }
    if (pendingCrimeCoords_) {
        cmd.updateCrimeCoords = true;
        cmd.crimeCoords = pendingCrimePos_;
        pendingCrimeCoords_ = false;
    }
    if (pendingNotice_ != WantedNotice::None) {
        cmd.notice = pendingNotice_;
        pendingNotice_ = WantedNotice::None;
    }

    const bool inGrace = applyGraceUntil_ != 0 && timeDiff(now, applyGraceUntil_) < 0;
    const bool prevHaveLocal = haveLocal_;
    const uint8_t prevLocalStars = lastLocalStars_;
    haveLocal_ = true;
    lastLocalStars_ = localStars;

    if (mode == WantedMode::Off) {
        if (coupled_) {
            coupled_ = false;
            authStars_ = 0;
            splitSince_ = 0;
            closeSince_ = 0;
            if (host_) queueDecouple(now, localStars, cfg);
        }
        cmd.outgoing.swap(pendingOut_);
        stats_.effectiveMode = mode;
        stats_.effectiveRadiusM = radius;
        stats_.host = host_;
        stats_.coupled = false;
        stats_.localStars = localStars;
        stats_.authStars = 0;
        stats_.localSpotted = in.localSpotted;
        stats_.peerSpotted = false;
        stats_.dispatchSuppressed = false;
        stats_.puppetTargeted = false;
        stats_.copsShared = false;
        stats_.distanceM = dist;
        return cmd;
    }

    if (in.suspended) {
        // Hold state steady while SkyCam flies or partner is paused.
        closeSince_ = 0;
        splitSince_ = 0;
        cmd.suppressLocalDispatch = !host_ && coupled_ && authStars_ > 0;
        cmd.outgoing.swap(pendingOut_);
        stats_.effectiveMode = mode;
        stats_.effectiveRadiusM = radius;
        stats_.host = host_;
        stats_.coupled = coupled_;
        stats_.localStars = localStars;
        stats_.authStars = authStars_;
        stats_.localSpotted = in.localSpotted;
        stats_.peerSpotted = peerSpotted_;
        stats_.dispatchSuppressed = cmd.suppressLocalDispatch;
        stats_.puppetTargeted = false;
        stats_.copsShared = false;
        stats_.distanceM = dist;
        return cmd;
    }

    if (host_) {
        // Effective stars: during the short apply-grace window after raising stars from a guest report,
        // don't let the pre-update engine tick falsely clear or lower our authoritative star level.
        const uint8_t effStars = (inGrace && appliedTarget_ > 0 && localStars < appliedTarget_) ? appliedTarget_ : localStars;
        const bool starsRose = prevHaveLocal && effStars > prevLocalStars;
        const Vec3 crimePos = in.hasCrimePos && finitePos(in.crimePos) ? in.crimePos : in.localPos;
        const bool hasCrimePos = finitePos(crimePos);

        if (!coupled_) {
            splitSince_ = 0;
            if (effStars > 0 && in.hasPeer) {
                bool closeTriggered = false;
                if (in.sameVehicle) {
                    closeTriggered = true;
                } else if (in.localSpotted && inCloseChase) {
                    if (!closeSince_) closeSince_ = now ? now : 1;
                    if (timeDiff(now, closeSince_) >= static_cast<int32_t>(kCloseJoinHoldMs)) closeTriggered = true;
                } else {
                    closeSince_ = 0;
                }

                const bool shouldCouple =
                    (mode == WantedMode::Always) || (starsRose && inCrimeRadius) || closeTriggered;
                if (shouldCouple) {
                    coupled_ = true;
                    authStars_ = effStars;
                    closeSince_ = 0;
                    if (cmd.notice == WantedNotice::None) cmd.notice = WantedNotice::CoupledJoin;
                    queueState(now, effStars, in.localSpotted, false, crimePos, hasCrimePos, cfg);
                } else {
                    authStars_ = effStars;
                }
            } else {
                closeSince_ = 0;
                authStars_ = effStars;
            }
        } else {
            closeSince_ = 0;
            if (effStars == 0) {
                // Host shook off the police: clear guest simultaneously and reset coupling.
                clearHold_ = true;
                clearedAt_ = now;
                clearedStars_ = std::max(authStars_, prevLocalStars);
                coupled_ = false;
                authStars_ = 0;
                splitSince_ = 0;
                if (cmd.notice == WantedNotice::None) cmd.notice = WantedNotice::EscapedTogether;
                queueState(now, 0, false, true, crimePos, false, cfg);
            } else if (mode == WantedMode::Proximity && outsideSplit) {
                if (!splitSince_) splitSince_ = now ? now : 1;
                if (timeDiff(now, splitSince_) >= static_cast<int32_t>(kSplitHoldMs)) {
                    // Players split apart: decouple cleanly, both keep their current stars.
                    coupled_ = false;
                    authStars_ = effStars;
                    splitSince_ = 0;
                    if (cmd.notice == WantedNotice::None) cmd.notice = WantedNotice::SplitApart;
                    queueDecouple(now, effStars, cfg);
                }
            } else {
                splitSince_ = 0;
                authStars_ = effStars;
                const bool starChanged = effStars != lastSentStars_;
                bool spottedChanged = false;
                if (in.localSpotted != lastSentSpotted_) {
                    if (!lastSpottedChangeAt_) lastSpottedChangeAt_ = now ? now : 1;
                    if (timeDiff(now, lastSpottedChangeAt_) >= static_cast<int32_t>(kSpottedDebounceMs))
                        spottedChanged = true;
                } else {
                    lastSpottedChangeAt_ = 0;
                }
                const bool heartbeatDue =
                    !lastStateSentAt_ || timeDiff(now, lastStateSentAt_) >= static_cast<int32_t>(kHeartbeatMs);
                if (starChanged || spottedChanged || heartbeatDue) {
                    lastSpottedChangeAt_ = 0;
                    queueState(now, effStars, in.localSpotted, false, crimePos, hasCrimePos, cfg);
                }
            }
        }

        cmd.suppressLocalDispatch = false;
        cmd.targetPuppet = coupled_ && authStars_ > 0 && cfg.targetPeer;
        const float shareDist = std::max(cfg.radiusM + 80.f, 240.f);
        cmd.shareHostCops =
            cfg.shareCops && authStars_ > 0 && (coupled_ || (effStars > 0 && in.hasPeer && dist <= shareDist));
    } else {
        // Guest side.
        // After a joint escape the game shows the old stars a little longer, and in a shared car those went straight
        // back to the host as a new chase, without end. They count for nothing until they are gone; if the game
        // does not let go of them, clear again.
        if (clearHold_) {
            const int32_t since = timeDiff(now, clearedAt_);
            if (localStars > clearedStars_ || since >= static_cast<int32_t>(kClearGiveUpMs) ||
                (localStars == 0 && since >= static_cast<int32_t>(kClearHoldMs))) {
                clearHold_ = false;
            } else if (localStars > 0 && !cmd.applyStars &&
                       timeDiff(now, lastReapplyAt_) >= static_cast<int32_t>(kGuestReapplyMs)) {
                cmd.applyStars = true;
                cmd.targetStars = 0;
                lastReapplyAt_ = now ? now : 1;
            }
        }
        const bool starsRose =
            !clearHold_ && prevHaveLocal && localStars > prevLocalStars && !(inGrace && localStars <= appliedTarget_);
        const Vec3 crimePos = in.hasCrimePos && finitePos(in.crimePos) ? in.crimePos : in.localPos;
        const bool hasCrimePos = finitePos(crimePos);

        // 1. Report new crimes only when in Always mode, already coupled (escalating), or near the host.
        if (starsRose && localStars > 0) {
            const bool shouldReport =
                (mode == WantedMode::Always) || (coupled_ && localStars > authStars_) || (!coupled_ && inCrimeRadius);
            if (shouldReport) {
                const bool cdOk = !lastCrimeSentAt_ || localStars > lastReportedStars_ ||
                                  timeDiff(now, lastCrimeSentAt_) >= static_cast<int32_t>(kCrimeReportCooldownMs);
                if (cdOk) {
                    queueCrimeReport(now, localStars, in.localSpotted || true, in.sameVehicle, false, crimePos,
                                     hasCrimePos, cfg);
                }
            }
        }

        // 2. If guest has independent stars and drives right into host's car or active proximity, bring heat.
        const bool decoupleBlocked =
            decoupleCooldownUntil_ != 0 && timeDiff(now, decoupleCooldownUntil_) < 0;
        if (!decoupleBlocked) decoupleCooldownUntil_ = 0;
        if (!coupled_ && !decoupleBlocked && !clearHold_ && localStars > 0 && in.hasPeer && mode == WantedMode::Proximity) {
            bool bringTriggered = false;
            if (in.sameVehicle) {
                bringTriggered = true;
            } else if (in.localSpotted && inCloseChase) {
                if (!closeSince_) closeSince_ = now ? now : 1;
                if (timeDiff(now, closeSince_) >= static_cast<int32_t>(kCloseJoinHoldMs)) bringTriggered = true;
            } else {
                closeSince_ = 0;
            }
            if (bringTriggered &&
                (!lastBringHeatAt_ || timeDiff(now, lastBringHeatAt_) >= static_cast<int32_t>(kBringHeatCooldownMs))) {
                lastBringHeatAt_ = now ? now : 1;
                closeSince_ = 0;
                queueCrimeReport(now, localStars, in.localSpotted, in.sameVehicle, true, crimePos, hasCrimePos, cfg);
            }
        } else if (!coupled_) {
            closeSince_ = 0;
        }

        // 3. While coupled: keep guest HUD stars aligned with host authority (local dispatch is suppressed,
        //    so local engine timers may try to cool down prematurely) and watch failsafe split hysteresis.
        if (coupled_ && authStars_ > 0) {
            if (mode == WantedMode::Proximity && outsideSplit) {
                if (!splitSince_) splitSince_ = now ? now : 1;
                // Wait 1 s longer than host so host's Decouple normally arrives first.
                if (timeDiff(now, splitSince_) >= static_cast<int32_t>(kSplitHoldMs + 1000)) {
                    coupled_ = false;
                    authStars_ = 0;
                    splitSince_ = 0;
                    if (cmd.notice == WantedNotice::None) cmd.notice = WantedNotice::SplitApart;
                    queueDecouple(now, localStars, cfg);
                }
            } else {
                splitSince_ = 0;
                if (!cmd.applyStars && !inGrace && localStars < authStars_ &&
                    (!lastReapplyAt_ || timeDiff(now, lastReapplyAt_) >= static_cast<int32_t>(kGuestReapplyMs))) {
                    cmd.applyStars = true;
                    cmd.targetStars = authStars_;
                    appliedTarget_ = authStars_;
                    applyGraceUntil_ = (now + kApplyGraceMs) ? (now + kApplyGraceMs) : 1;
                    lastReapplyAt_ = now ? now : 1;
                }
            }
        } else {
            splitSince_ = 0;
        }

        cmd.suppressLocalDispatch = coupled_ && authStars_ > 0;
        cmd.targetPuppet = false;
        cmd.shareHostCops = false;
    }

    cmd.outgoing.swap(pendingOut_);

    stats_.effectiveMode = mode;
    stats_.effectiveRadiusM = radius;
    stats_.host = host_;
    stats_.coupled = coupled_;
    stats_.localStars = localStars;
    stats_.authStars = coupled_ ? authStars_ : localStars;
    stats_.localSpotted = in.localSpotted;
    stats_.peerSpotted = peerSpotted_;
    stats_.dispatchSuppressed = cmd.suppressLocalDispatch;
    stats_.puppetTargeted = cmd.targetPuppet;
    stats_.copsShared = cmd.shareHostCops;
    stats_.distanceM = dist;
    return cmd;
}

}  // namespace luzlink
