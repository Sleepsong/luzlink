#include "luzlink/population.h"

#include <algorithm>
#include <functional>
#include <cmath>
#include <set>

namespace luzlink {
namespace {

void countAmbientOwned(const EntitySync& sync, uint8_t& outVeh, uint8_t& outPed, uint8_t& outAnimals,
                       uint16_t& outNonAmbientOwned) {
    uint16_t v = 0, p = 0, a = 0, nonAmb = 0;
    for (const auto& [id, s] : sync.items()) {
        (void)id;
        if (!s.mine) continue;
        if (s.priority == EntityPriority::Ambient) {
            if (s.desc.kind == Thing::Vehicle) ++v;
            else if (s.desc.kind == Thing::Ped) {
                ++p;
                if (s.desc.flags & kDescAnimal) ++a;
            }
        } else {
            ++nonAmb;
        }
    }
    outVeh = static_cast<uint8_t>(std::min<uint16_t>(v, kMaxAmbientBudget));
    outPed = static_cast<uint8_t>(std::min<uint16_t>(p, kMaxAmbientBudget));
    outAnimals = static_cast<uint8_t>(std::min<uint16_t>(a, kMaxAmbientBudget));
    outNonAmbientOwned = nonAmb;
}

}  // namespace

const char* populationModeName(PopulationMode m, bool german) {
    switch (m) {
    case PopulationMode::Off: return german ? "Aus (nur Interaktion)" : "Off (interacted only)";
    case PopulationMode::NearShared: return german ? "Nahbereich geteilt" : "Near shared";
    case PopulationMode::SplitLocal: return german ? "Getrennt (lokal)" : "Split (local)";
    default: return "?";
    }
}

void encode(const PopulationState& s, Writer& w) {
    w.u8(static_cast<uint8_t>(Msg::Population));
    w.u32(s.timeMs);
    w.u8(static_cast<uint8_t>(s.mode));
    w.u8(s.flags & kPopFlagValidMask);
    w.u8(std::min<uint8_t>(s.ambientBudget, kMaxAmbientBudget));
    w.u8(std::min<uint8_t>(s.ambientVehicles, kMaxAmbientBudget));
    w.u8(std::min<uint8_t>(s.ambientPeds, kMaxAmbientBudget));
    const uint16_t enterM = std::clamp<uint16_t>(s.enterDistM, 20u, 350u);
    const uint16_t leaveM = std::clamp<uint16_t>(s.leaveDistM, enterM, 400u);
    w.u16(enterM);
    w.u16(leaveM);
    w.u8(s.densityCapVeh);
    w.u8(s.densityCapPed);
    w.u8(s.seq);
}

bool decode(Reader& r, PopulationState& out) {
    PopulationState s;
    s.timeMs = r.u32();
    const uint8_t mode = r.u8();
    s.flags = r.u8();
    s.ambientBudget = r.u8();
    s.ambientVehicles = r.u8();
    s.ambientPeds = r.u8();
    s.enterDistM = r.u16();
    s.leaveDistM = r.u16();
    s.densityCapVeh = r.u8();
    s.densityCapPed = r.u8();
    s.seq = r.u8();
    if (!r.ok() || !r.atEnd()) return false;
    if (mode > static_cast<uint8_t>(PopulationMode::SplitLocal)) return false;
    if ((s.flags & ~kPopFlagValidMask) != 0) return false;
    if (s.ambientBudget > kMaxAmbientBudget || s.ambientVehicles > kMaxAmbientBudget ||
        s.ambientPeds > kMaxAmbientBudget)
        return false;
    if (s.enterDistM < 20u || s.enterDistM > 350u) return false;
    if (s.leaveDistM < s.enterDistM || s.leaveDistM > 400u) return false;
    s.mode = static_cast<PopulationMode>(mode);
    out = s;
    return true;
}

void PopulationController::configure(const PopulationConfig& cfg) {
    cfg_ = cfg;
    cfg_.maxAmbient = std::min<uint8_t>(cfg_.maxAmbient, kMaxAmbientBudget);
    cfg_.enterDist = std::clamp(cfg_.enterDist, 40.f, 240.f);
    cfg_.leaveDist = std::clamp(std::max(cfg_.leaveDist, cfg_.enterDist + 10.f), cfg_.enterDist + 10.f, 265.f);
    cfg_.guestCleanupRadius = std::clamp(cfg_.guestCleanupRadius, 30.f, cfg_.enterDist);
    cfg_.carRange = std::clamp(cfg_.carRange, cfg_.enterDist, 320.f);
    cfg_.carLeave = std::max(cfg_.carRange + 25.f, cfg_.leaveDist);
    cfg_.maxCleanupsPerScan = std::clamp<uint8_t>(cfg_.maxCleanupsPerScan, 1, 16);
    if (cfg_.staleTimeoutMs < 1500) cfg_.staleTimeoutMs = 1500;
}

void PopulationController::reset(bool host) {
    host_ = host;
    mode_ = PopulationMode::Off;
    wantEnterSince_ = 0;
    wantLeaveSince_ = 0;
    lastSentAt_ = 0;
    haveSent_ = false;
    seq_ = 0;
    lastSent_ = {};
    haveRemote_ = false;
    lastRemoteAt_ = 0;
    remote_ = {};
    stats_ = {};
    stats_.host = host;
    stats_.mode = PopulationMode::Off;
    stats_.targetVehCap = 1.f;
    stats_.targetPedCap = 1.f;
}

void PopulationController::setMode(PopulationMode next) {
    if (next == mode_) return;
    mode_ = next;
    ++seq_;
    ++stats_.modeTransitions;
    stats_.mode = mode_;
}

bool PopulationController::isAmbientPopType(uint32_t popType) {
    // Verified on GTA VI 1.0.2.1 (docs/research/verkehr.md §4):
    // 1 = random permanent, 3..6 = random patrol/ambient/scenario/parked. 0 = unknown, 7/8 = mission/permanent, 9 = tool.
    return popType == 1u || (popType >= 3u && popType <= 6u);
}

bool PopulationController::canCleanGuestAmbient(const GuestCleanupCandidate& c, float cleanupRadius) {
    if (c.protectedEntity || c.missionEntity || c.sharedEntity || c.hasProtectedOccupant || c.indoorScenario)
        return false;
    if (c.kind != Thing::Vehicle && c.kind != Thing::Ped) return false;
    if (!isAmbientPopType(c.popType)) return false;
    if (!std::isfinite(c.distM) || c.distM < 0.f || c.distM > cleanupRadius) return false;
    return true;
}

std::vector<size_t> PopulationController::selectGuestCleanups(const std::vector<GuestCleanupCandidate>& candidates,
                                                              float cleanupRadius, uint8_t maxCleanups) {
    std::vector<size_t> eligible;
    eligible.reserve(candidates.size());
    for (size_t i = 0; i < candidates.size(); ++i) {
        if (canCleanGuestAmbient(candidates[i], cleanupRadius)) eligible.push_back(i);
    }
    // A car driving close by can hit what the partner sees on an empty road: those go first, seen or not. Then
    // off-screen entities, then the farthest within the cleanup radius for unobtrusive removal.
    std::sort(eligible.begin(), eligible.end(), [&](size_t a, size_t b) {
        const auto& ca = candidates[a];
        const auto& cb = candidates[b];
        const bool ha = ca.moving && ca.kind == Thing::Vehicle && ca.distM <= 80.f;
        const bool hb = cb.moving && cb.kind == Thing::Vehicle && cb.distM <= 80.f;
        if (ha != hb) return ha;
        if (ha && ca.distM != cb.distM) return ca.distM < cb.distM;
        if (ca.onScreen != cb.onScreen) return !ca.onScreen;
        if (ca.distM != cb.distM) return ca.distM > cb.distM;
        return a < b;
    });
    if (eligible.size() > maxCleanups) eligible.resize(maxCleanups);
    return eligible;
}

uint8_t PopulationController::effectiveBudget(float pacerScale, bool congested, uint16_t nonAmbientOwned) const {
    if (!cfg_.enabled || cfg_.maxAmbient == 0) return 0;
    const uint16_t maxAllowedByTable =
        nonAmbientOwned + kMinReservedHighPrioSlots >= EntitySync::kPerSide
            ? 0u
            : static_cast<uint16_t>(EntitySync::kPerSide - kMinReservedHighPrioSlots - nonAmbientOwned);
    const float clampedScale = std::clamp(std::isfinite(pacerScale) ? pacerScale : 1.f, Pacer::kMinScale, 1.f);
    float factor = clampedScale >= 0.95f && !congested ? 1.f : clampedScale;
    if (congested) factor *= 0.75f;
    const int scaled = static_cast<int>(std::floor(static_cast<float>(cfg_.maxAmbient) * factor + 0.001f));
    const int bounded = std::clamp(scaled, 0, static_cast<int>(std::min<uint16_t>(cfg_.maxAmbient, maxAllowedByTable)));
    return static_cast<uint8_t>(bounded);
}

std::vector<size_t> PopulationController::selectAmbientCandidates(const std::vector<AmbientCandidate>& candidates,
                                                                  Vec3 hostPos, Vec3 peerPos, uint8_t currentAmbient,
                                                                  uint8_t budget, float maxRange, float carRange) {
    std::vector<size_t> chosen;
    if (currentAmbient >= budget || candidates.empty()) return chosen;
    const Vec3 mid = (hostPos + peerPos) * 0.5f;

    struct Scored {
        size_t idx;
        float score;
        uint8_t cost;
    };
    std::vector<Scored> ranked;
    ranked.reserve(candidates.size());
    for (size_t i = 0; i < candidates.size(); ++i) {
        const auto& c = candidates[i];
        if (c.kind != Thing::Vehicle && c.kind != Thing::Ped) continue;
        const float dHost = length(c.pos - hostPos);
        const float dPeer = length(c.pos - peerPos);
        const float range = c.kind == Thing::Vehicle && c.moving ? std::max(maxRange, carRange) : maxRange;
        const float peerLimit = std::max(EntitySync::kEnter, range + 15.f);
        if (dHost > range || dPeer > peerLimit) continue;
        const float dMid = length(c.pos - mid);
        float score = dMid;
        // Prefer active road traffic vehicles slightly over distant parked cars / idle peds.
        if (c.kind == Thing::Vehicle && c.moving) score -= 18.f;
        else if (c.kind == Thing::Vehicle && !c.parked) score -= 8.f;
        else if (c.kind == Thing::Ped && c.moving) score -= 4.f;
        const uint8_t cost =
            static_cast<uint8_t>(1u + (c.kind == Thing::Vehicle ? std::min<uint8_t>(c.occupants, 4u) : 0u));
        ranked.push_back({i, score, cost});
    }
    std::sort(ranked.begin(), ranked.end(), [](const Scored& a, const Scored& b) {
        if (a.score != b.score) return a.score < b.score;
        return a.idx < b.idx;
    });

    uint16_t used = currentAmbient;
    for (const auto& r : ranked) {
        if (used + r.cost <= budget) {
            chosen.push_back(r.idx);
            used += r.cost;
            if (used >= budget) break;
        }
    }
    return chosen;
}

std::vector<NetId> PopulationController::selectAmbientTrim(const EntitySync& sync, Vec3 hostPos, Vec3 peerPos,
                                                           uint8_t targetBudget) {
    struct Entry {
        NetId id;
        Thing kind;
        NetId vehicleId;
        float dist;
    };
    const Vec3 mid = (hostPos + peerPos) * 0.5f;
    std::vector<Entry> ambient;
    for (const auto& [id, s] : sync.items()) {
        if (!s.mine || s.priority != EntityPriority::Ambient) continue;
        const float d = std::max(length(s.frame.pos - mid), length(s.frame.pos - peerPos));
        const NetId vid = (s.desc.kind == Thing::Ped && (s.frame.pedFlags & kPedFlagInVehicle)) ? s.frame.vehicleId : 0;
        ambient.push_back({id, s.desc.kind, vid, d});
    }
    if (ambient.size() <= targetBudget) return {};

    // Remove farthest ambient entries first; if trimming a vehicle, also collect its ambient occupants.
    std::sort(ambient.begin(), ambient.end(), [](const Entry& a, const Entry& b) {
        if (a.dist != b.dist) return a.dist > b.dist;
        // Prefer trimming pedestrians before occupied vehicles at identical distance.
        if (a.kind != b.kind) return a.kind == Thing::Ped;
        return a.id > b.id;
    });

    const size_t needDrop = ambient.size() - targetBudget;
    std::set<NetId> dropSet;
    std::vector<NetId> dropOrder;
    for (const auto& e : ambient) {
        if (dropSet.size() >= needDrop) break;
        if (dropSet.count(e.id)) continue;
        if (e.kind == Thing::Vehicle) {
            // Drop any ambient occupants seated in this vehicle along with it so no floating ambient driver remains.
            for (const auto& other : ambient) {
                if (other.vehicleId == e.id && dropSet.insert(other.id).second) dropOrder.push_back(other.id);
            }
        }
        if (dropSet.insert(e.id).second) dropOrder.push_back(e.id);
    }
    return dropOrder;
}

bool MotionTracker::look(uint64_t key, Vec3 pos, uint32_t now) {
    auto [it, fresh] = seen_.try_emplace(key);
    Seen& s = it->second;
    if (fresh) {
        s.pos = pos;
        s.at = now;
        return false;
    }
    if (timeDiff(now, s.at) >= static_cast<int32_t>(kMinLookMs)) {
        const float step = length(pos - s.pos);
        if (step >= kStepM && step < 400.f) {
            s.moved = true;
            s.movedAt = now;
        }
        s.pos = pos;
        s.at = now;
    }
    return s.moved && timeDiff(now, s.movedAt) <= static_cast<int32_t>(kRememberMs);
}

void MotionTracker::prune(uint32_t now) {
    for (auto it = seen_.begin(); it != seen_.end();)
        it = timeDiff(now, it->second.at) > static_cast<int32_t>(kForgetMs) ? seen_.erase(it) : std::next(it);
}

std::vector<NetId> PopulationController::selectParkedSwap(const EntitySync& sync, Vec3 hostPos, Vec3 peerPos,
                                                          const std::vector<float>& waiting, size_t room,
                                                          size_t maxSwaps) {
    constexpr float kMarginM = 25.f;  // clearly nearer, or cars at the edge would change places for ever
    std::vector<NetId> out;
    if (waiting.size() <= room) return out;
    std::vector<std::pair<float, NetId>> parked;
    for (const auto& [id, s] : sync.items()) {
        if (!s.mine || s.priority != EntityPriority::Ambient || s.desc.kind != Thing::Vehicle || !isStillAmbient(s))
            continue;
        parked.push_back({std::min(length(s.frame.pos - hostPos), length(s.frame.pos - peerPos)), id});
    }
    std::sort(parked.begin(), parked.end(), std::greater<>());
    for (size_t i = 0; i < parked.size() && i < maxSwaps && room + i < waiting.size(); ++i) {
        if (waiting[room + i] + kMarginM >= parked[i].first) break;
        out.push_back(parked[i].second);
    }
    return out;
}

float PopulationController::spawnUrgency(const SharedThing& s, float distM) {
    return s.desc.kind == Thing::Vehicle && !isStillAmbient(s) ? distM * 0.3f : distM;
}

bool PopulationController::isStillAmbient(const SharedThing& s) {
    if (s.desc.kind == Thing::Ped) return (s.frame.pedFlags & kPedFlagInVehicle) == 0;
    return (s.frame.seats & 1u) == 0 && length(s.frame.vel) < 1.f;
}

std::vector<NetId> PopulationController::selectAmbientYield(const EntitySync& sync, Vec3 hostPos, Vec3 peerPos,
                                                            uint8_t budget, uint16_t needed, float maxRange,
                                                            float carRange) {
    struct Entry {
        NetId id;
        float dist;
    };
    std::vector<NetId> out;
    std::set<NetId> dropped;
    std::vector<Entry> still;
    size_t total = 0;
    auto nearest = [&](const SharedThing& s) {
        return std::min(length(s.frame.pos - hostPos), length(s.frame.pos - peerPos));
    };
    for (const auto& [id, s] : sync.items()) {
        if (!s.mine || s.priority != EntityPriority::Ambient) continue;
        ++total;
        const float d = nearest(s);
        // A car keeps the longer range while it waits at a light, and its driver with it.
        const bool ofCar = s.desc.kind == Thing::Vehicle || (s.frame.pedFlags & kPedFlagInVehicle) != 0;
        if (d > (ofCar ? std::max(maxRange, carRange) : maxRange)) {
            if (dropped.insert(id).second) out.push_back(id);
        } else if (isStillAmbient(s)) {
            still.push_back({id, d});
        }
    }
    // Whoever sits in a car that goes, goes with it.
    for (const auto& [id, s] : sync.items()) {
        if (!s.mine || s.priority != EntityPriority::Ambient || dropped.count(id)) continue;
        if (s.desc.kind == Thing::Ped && (s.frame.pedFlags & kPedFlagInVehicle) && dropped.count(s.frame.vehicleId)) {
            dropped.insert(id);
            out.push_back(id);
        }
    }
    const size_t left = total - out.size();
    const size_t limit = stillLimit(budget);
    if (!needed || left + needed <= budget || still.size() <= limit) return out;
    const size_t yield = std::min(left + needed - budget, still.size() - limit);
    std::sort(still.begin(), still.end(), [](const Entry& a, const Entry& b) {
        return a.dist != b.dist ? a.dist > b.dist : a.id > b.id;
    });
    for (size_t i = 0; i < yield; ++i) out.push_back(still[i].id);
    return out;
}

bool PopulationController::tickHost(uint32_t now, bool connected, bool suspended, bool havePeer, Vec3 hostPos,
                                    Vec3 peerPos, const Pacer& pacer, const EntitySync& sync,
                                    PopulationState* outState, bool* releaseAllAmbient) {
    if (releaseAllAmbient) *releaseAllAmbient = false;
    host_ = true;
    stats_.host = true;
    stats_.suppressionActive = false;
    stats_.cleanupAllowed = false;
    stats_.targetVehCap = 1.f;
    stats_.targetPedCap = 1.f;
    stats_.congested = pacer.congested();

    uint8_t ambVeh = 0, ambPed = 0, ambAnimals = 0;
    uint16_t nonAmbientOwned = 0;
    countAmbientOwned(sync, ambVeh, ambPed, ambAnimals, nonAmbientOwned);
    stats_.ambientVehicles = ambVeh;
    stats_.ambientPeds = ambPed;
    stats_.ambientAnimals = ambAnimals;
    stats_.ambientTotal = static_cast<uint8_t>(std::min<uint16_t>(ambVeh + ambPed, 255u));
    stats_.effectiveBudget = effectiveBudget(pacer.scale(), pacer.congested(), nonAmbientOwned);

    const PopulationMode prevMode = mode_;

    if (!cfg_.enabled || cfg_.maxAmbient == 0 || !connected) {
        wantEnterSince_ = 0;
        wantLeaveSince_ = 0;
        stats_.distanceM = -1.f;
        setMode(PopulationMode::Off);
        if (prevMode == PopulationMode::NearShared && releaseAllAmbient) *releaseAllAmbient = true;
        if (!connected) return false;
    } else if (!havePeer) {
        stats_.distanceM = -1.f;
        // Wait for first peer position before deciding NearShared vs SplitLocal.
        if (mode_ == PopulationMode::Off) setMode(PopulationMode::SplitLocal);
    } else {
        const float dist = length(hostPos - peerPos);
        stats_.distanceM = dist;
        if (!suspended) {
            if (mode_ == PopulationMode::NearShared) {
                wantEnterSince_ = 0;
                if (dist > cfg_.leaveDist) {
                    if (!wantLeaveSince_) {
                        wantLeaveSince_ = now ? now : 1u;
                    } else if (timeDiff(now, wantLeaveSince_) >= static_cast<int32_t>(cfg_.holdLeaveMs)) {
                        setMode(PopulationMode::SplitLocal);
                        wantLeaveSince_ = 0;
                        if (releaseAllAmbient) *releaseAllAmbient = true;
                    }
                } else {
                    wantLeaveSince_ = 0;
                }
            } else {
                wantLeaveSince_ = 0;
                if (mode_ == PopulationMode::Off) setMode(PopulationMode::SplitLocal);
                if (dist <= cfg_.enterDist) {
                    if (!wantEnterSince_) {
                        wantEnterSince_ = now ? now : 1u;
                    } else if (timeDiff(now, wantEnterSince_) >= static_cast<int32_t>(cfg_.holdEnterMs)) {
                        setMode(PopulationMode::NearShared);
                        wantEnterSince_ = 0;
                    }
                } else {
                    wantEnterSince_ = 0;
                }
            }
        }
    }

    PopulationState st;
    st.timeMs = now;
    st.mode = mode_;
    st.ambientBudget = mode_ == PopulationMode::NearShared ? stats_.effectiveBudget : 0;
    st.ambientVehicles = ambVeh;
    st.ambientPeds = ambPed;
    st.enterDistM = static_cast<uint16_t>(std::lround(cfg_.enterDist));
    st.leaveDistM = static_cast<uint16_t>(std::lround(cfg_.leaveDist));
    st.seq = seq_;
    if (pacer.congested()) st.flags |= kPopFlagCongested;
    if (suspended) st.flags |= kPopFlagHostSuspended;
    if (mode_ == PopulationMode::NearShared && !suspended && cfg_.suppressGuest) {
        st.flags |= kPopFlagSuppressVehicles | kPopFlagSuppressPeds;
        st.densityCapVeh = 0;
        st.densityCapPed = 0;
    } else {
        st.densityCapVeh = 255;
        st.densityCapPed = 255;
    }

    const bool changed = !haveSent_ || st.mode != lastSent_.mode || st.flags != lastSent_.flags ||
                         st.densityCapVeh != lastSent_.densityCapVeh || st.densityCapPed != lastSent_.densityCapPed ||
                         st.ambientBudget != lastSent_.ambientBudget;
    const bool due = !haveSent_ || timeDiff(now, lastSentAt_) >= static_cast<int32_t>(kHeartbeatMs);
    if (!changed && !due) return false;

    haveSent_ = true;
    lastSentAt_ = now;
    lastSent_ = st;
    ++stats_.packetsSent;
    if (outState) *outState = st;
    return true;
}

void PopulationController::onRemotePopulation(const PopulationState& st, uint32_t now) {
    if (host_) return;
    remote_ = st;
    haveRemote_ = true;
    lastRemoteAt_ = now ? now : 1u;
    ++stats_.packetsRecv;
}

void PopulationController::tickGuest(uint32_t now, bool connected, bool suspended, bool havePeer, Vec3 myPos,
                                     Vec3 peerPos, const EntitySync& sync) {
    host_ = false;
    stats_.host = false;
    stats_.distanceM = havePeer ? length(myPos - peerPos) : -1.f;

    // Count remote shared vehicles/peds/animals for diagnostic visibility on guest too.
    uint16_t remVeh = 0, remPed = 0, remAnimals = 0;
    for (const auto& [id, s] : sync.items()) {
        (void)id;
        if (s.mine || !s.visible) continue;
        if (s.desc.kind == Thing::Vehicle) ++remVeh;
        else if (s.desc.kind == Thing::Ped) {
            ++remPed;
            if (s.desc.flags & kDescAnimal) ++remAnimals;
        }
    }
    stats_.ambientAnimals = static_cast<uint8_t>(std::min<uint16_t>(remAnimals, 255u));

    const bool stale = !haveRemote_ || timeDiff(now, lastRemoteAt_) > static_cast<int32_t>(cfg_.staleTimeoutMs);
    if (!cfg_.enabled || !connected || stale) {
        setMode(PopulationMode::Off);
        stats_.effectiveBudget = 0;
        stats_.ambientVehicles = 0;
        stats_.ambientPeds = 0;
        stats_.ambientTotal = 0;
        stats_.congested = false;
        stats_.suppressionActive = false;
        stats_.cleanupAllowed = false;
        stats_.targetVehCap = 1.f;
        stats_.targetPedCap = 1.f;
        return;
    }

    stats_.effectiveBudget = remote_.ambientBudget;
    stats_.ambientVehicles = remote_.ambientVehicles;
    stats_.ambientPeds = remote_.ambientPeds;
    stats_.ambientTotal = static_cast<uint8_t>(std::min<uint16_t>(remote_.ambientVehicles + remote_.ambientPeds, 255u));
    stats_.congested = (remote_.flags & kPopFlagCongested) != 0;

    // Double-check local distance sanity so guest never stays suppressed if separated beyond leaveDist + 15 m.
    const float maxSanityDist = static_cast<float>(remote_.leaveDistM) + 15.f;
    const bool locallyFar = havePeer && stats_.distanceM > maxSanityDist;
    const bool hostSuspended = (remote_.flags & kPopFlagHostSuspended) != 0;

    if (remote_.mode == PopulationMode::NearShared && !locallyFar) {
        setMode(PopulationMode::NearShared);
        const bool suppress = cfg_.suppressGuest && !suspended && !hostSuspended &&
                              ((remote_.flags & (kPopFlagSuppressVehicles | kPopFlagSuppressPeds)) != 0);
        stats_.suppressionActive = suppress;
        stats_.cleanupAllowed = suppress;
        stats_.targetVehCap =
            (suppress && (remote_.flags & kPopFlagSuppressVehicles)) ? (remote_.densityCapVeh / 255.f) : 1.f;
        stats_.targetPedCap =
            (suppress && (remote_.flags & kPopFlagSuppressPeds)) ? (remote_.densityCapPed / 255.f) : 1.f;
    } else if (remote_.mode == PopulationMode::SplitLocal || locallyFar) {
        setMode(PopulationMode::SplitLocal);
        stats_.suppressionActive = false;
        stats_.cleanupAllowed = false;
        stats_.targetVehCap = 1.f;
        stats_.targetPedCap = 1.f;
    } else {
        setMode(PopulationMode::Off);
        stats_.suppressionActive = false;
        stats_.cleanupAllowed = false;
        stats_.targetVehCap = 1.f;
        stats_.targetPedCap = 1.f;
    }

    (void)remVeh;
    (void)remPed;
}

}  // namespace luzlink
