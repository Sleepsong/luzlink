#include "luzlink/vehdetail.h"

#include <algorithm>
#include <cstdlib>

namespace luzlink {

namespace {

int16_t clampHp(int16_t v, int16_t lo, int16_t hi) { return std::clamp(v, lo, hi); }

bool validIndex(uint8_t idx) { return idx < 8; }

}  // namespace

const char* vehicleKindName(VehicleKind k, bool german) {
    switch (k) {
    case VehicleKind::Car: return german ? "Auto" : "Car";
    case VehicleKind::Bike: return german ? "Motorrad" : "Bike";
    case VehicleKind::Bicycle: return german ? "Fahrrad" : "Bicycle";
    case VehicleKind::Quad: return "Quad";
    case VehicleKind::Boat: return german ? "Boot" : "Boat";
    case VehicleKind::Jetski: return "Jetski";
    case VehicleKind::Heli: return german ? "Hubschrauber" : "Heli";
    case VehicleKind::Plane: return german ? "Flugzeug" : "Plane";
    default: return "?";
    }
}

VehicleProfile vehicleProfile(VehicleKind kind) {
    VehicleProfile p;
    switch (kind) {
    case VehicleKind::Bike:
        p.isTwoWheeler = true;
        p.hasDoors = false;
        p.hasWindows = false;
        p.hasTyres = true;
        p.preserveLean = true;
        p.maxDoors = 0;
        p.maxWindows = 0;
        p.maxWheels = 2;
        p.snapDistanceM = 8.f;
        p.maxExtrapolateS = 0.25f;
        p.pullGain = 2.0f;
        break;
    case VehicleKind::Bicycle:
        p.isTwoWheeler = true;
        p.hasDoors = false;
        p.hasWindows = false;
        p.hasTyres = true;
        p.preserveLean = true;
        p.maxDoors = 0;
        p.maxWindows = 0;
        p.maxWheels = 2;
        p.snapDistanceM = 6.f;
        p.maxExtrapolateS = 0.20f;
        p.pullGain = 2.0f;
        break;
    case VehicleKind::Quad:
        p.hasDoors = false;
        p.hasWindows = false;
        p.hasTyres = true;
        p.preserveLean = true;
        p.maxDoors = 0;
        p.maxWindows = 0;
        p.maxWheels = 4;
        p.snapDistanceM = 8.f;
        p.maxExtrapolateS = 0.25f;
        p.pullGain = 2.0f;
        break;
    case VehicleKind::Boat:
        p.isWater = true;
        p.hasDoors = false;
        p.hasWindows = false;
        p.hasTyres = false;
        p.maxDoors = 0;
        p.maxWindows = 0;
        p.maxWheels = 0;
        p.snapDistanceM = 10.f;
        p.maxExtrapolateS = 0.30f;
        p.pullGain = 1.6f;
        p.pullZScale = 0.35f;
        break;
    case VehicleKind::Jetski:
        p.isWater = true;
        p.hasDoors = false;
        p.hasWindows = false;
        p.hasTyres = false;
        p.preserveLean = true;
        p.maxDoors = 0;
        p.maxWindows = 0;
        p.maxWheels = 0;
        p.snapDistanceM = 9.f;
        p.maxExtrapolateS = 0.28f;
        p.pullGain = 1.8f;
        p.pullZScale = 0.35f;
        break;
    case VehicleKind::Heli:
        p.isAir = true;
        p.hasDoors = true;
        p.hasWindows = true;
        p.hasTyres = false;
        p.maxDoors = 4;
        p.maxWindows = 4;
        p.maxWheels = 0;
        p.snapDistanceM = 16.f;
        p.maxExtrapolateS = 0.35f;
        p.pullGain = 2.4f;
        p.minSendIntervalMs = 33;
        break;
    case VehicleKind::Plane:
        p.isAir = true;
        p.hasDoors = true;
        p.hasWindows = true;
        p.hasTyres = true;
        p.maxDoors = 4;
        p.maxWindows = 4;
        p.maxWheels = 4;
        p.snapDistanceM = 28.f;
        p.maxExtrapolateS = 0.45f;
        p.pullGain = 2.6f;
        p.minSendIntervalMs = 33;
        break;
    case VehicleKind::Car:
    default:
        break;
    }
    return p;
}

const char* vehicleDetailOpName(VehicleDetailOp op) {
    switch (op) {
    case VehicleDetailOp::Horn: return "Horn";
    case VehicleDetailOp::DoorToggle: return "DoorToggle";
    case VehicleDetailOp::TyreBurst: return "TyreBurst";
    case VehicleDetailOp::WindowSmash: return "WindowSmash";
    case VehicleDetailOp::DoorBreak: return "DoorBreak";
    case VehicleDetailOp::VehicleExplode: return "VehicleExplode";
    case VehicleDetailOp::DamageDelta: return "DamageDelta";
    default: return "?";
    }
}

void encode(const VehicleDetailState& in, Writer& w) {
    VehicleDetailState s = in;
    if (s.kind >= VehicleKind::Count) s.kind = VehicleKind::Car;
    s.engineHp = clampHp(s.engineHp, kMinEngineHp, kMaxEngineHp);
    s.bodyHp = clampHp(s.bodyHp, kMinBodyHp, kMaxBodyHp);
    s.petrolHp = clampHp(s.petrolHp, kMinPetrolHp, kMaxPetrolHp);
    s.tyreRimMask &= s.tyreBurstMask;
    s.doorOpenMask &= static_cast<uint8_t>(~s.doorBrokenMask);
    const uint8_t gear = vehicleLandingGear(s.detailFlags);
    s.detailFlags = withLandingGear(static_cast<uint16_t>(s.detailFlags & kVehDetailValidMask), gear);

    w.u8(static_cast<uint8_t>(Msg::VehicleDetail));
    w.u32(s.timeMs);
    w.u16(s.netId);
    w.u8(static_cast<uint8_t>(s.kind));
    w.i16(s.engineHp);
    w.i16(s.bodyHp);
    w.i16(s.petrolHp);
    w.u8(s.tyreBurstMask);
    w.u8(s.tyreRimMask);
    w.u8(s.windowBrokenMask);
    w.u8(s.doorOpenMask);
    w.u8(s.doorBrokenMask);
    w.u16(s.detailFlags);
    w.u8(s.rotorSpeed);
    w.u8(s.damageEpoch);
}

bool decode(Reader& r, VehicleDetailState& out) {
    VehicleDetailState s;
    s.timeMs = r.u32();
    s.netId = r.u16();
    const uint8_t kindRaw = r.u8();
    s.engineHp = r.i16();
    s.bodyHp = r.i16();
    s.petrolHp = r.i16();
    s.tyreBurstMask = r.u8();
    s.tyreRimMask = r.u8();
    s.windowBrokenMask = r.u8();
    s.doorOpenMask = r.u8();
    s.doorBrokenMask = r.u8();
    s.detailFlags = r.u16();
    s.rotorSpeed = r.u8();
    s.damageEpoch = r.u8();
    if (!r.ok() || !r.atEnd()) return false;

    if (kindRaw >= static_cast<uint8_t>(VehicleKind::Count)) return false;
    if (s.engineHp < kMinEngineHp || s.engineHp > kMaxEngineHp) return false;
    if (s.bodyHp < kMinBodyHp || s.bodyHp > kMaxBodyHp) return false;
    if (s.petrolHp < kMinPetrolHp || s.petrolHp > kMaxPetrolHp) return false;
    if ((s.tyreRimMask & ~s.tyreBurstMask) != 0) return false;
    if ((s.detailFlags & ~kVehDetailValidMask) != 0) return false;
    if (vehicleLandingGear(s.detailFlags) > 4) return false;

    s.kind = static_cast<VehicleKind>(kindRaw);
    out = s;
    return true;
}

std::vector<uint8_t> encodeEvent(const VehicleDetailAction& e) {
    Writer w;
    w.u8(static_cast<uint8_t>(Msg::Event));
    w.u8(static_cast<uint8_t>(Ev::VehicleAction));
    w.u8(static_cast<uint8_t>(e.op));
    w.u8(static_cast<uint8_t>(e.flags & kVehDetailActValidFlags));
    w.u16(e.netId);
    w.u32(e.seq);
    w.u8(e.index);
    w.u16(e.value);
    w.i16(clampHp(e.engineHp, kMinEngineHp, kMaxEngineHp));
    w.i16(clampHp(e.bodyHp, kMinBodyHp, kMaxBodyHp));
    w.i16(clampHp(e.petrolHp, kMinPetrolHp, kMaxPetrolHp));
    return w.bytes();
}

bool decodeEvent(const std::vector<uint8_t>& message, VehicleDetailAction& out) {
    if (eventKind(message) != static_cast<uint8_t>(Ev::VehicleAction)) return false;
    Reader r(message.data() + 2, message.size() - 2);
    const uint8_t opRaw = r.u8();
    const uint8_t flags = r.u8();
    const NetId netId = r.u16();
    const uint32_t seq = r.u32();
    const uint8_t index = r.u8();
    const uint16_t value = r.u16();
    const int16_t engineHp = r.i16();
    const int16_t bodyHp = r.i16();
    const int16_t petrolHp = r.i16();
    if (!r.ok() || !r.atEnd()) return false;

    if (opRaw < static_cast<uint8_t>(VehicleDetailOp::Horn) ||
        opRaw > static_cast<uint8_t>(VehicleDetailOp::DamageDelta))
        return false;
    if ((flags & ~kVehDetailActValidFlags) != 0) return false;
    if (engineHp < kMinEngineHp || engineHp > kMaxEngineHp) return false;
    if (bodyHp < kMinBodyHp || bodyHp > kMaxBodyHp) return false;
    if (petrolHp < kMinPetrolHp || petrolHp > kMaxPetrolHp) return false;

    const auto op = static_cast<VehicleDetailOp>(opRaw);
    if ((op == VehicleDetailOp::DoorToggle || op == VehicleDetailOp::TyreBurst ||
         op == VehicleDetailOp::WindowSmash || op == VehicleDetailOp::DoorBreak) &&
        !validIndex(index))
        return false;
    if (op == VehicleDetailOp::Horn && value > 10000) return false;

    out.op = op;
    out.flags = flags;
    out.netId = netId;
    out.seq = seq;
    out.index = index;
    out.value = value;
    out.engineHp = engineHp;
    out.bodyHp = bodyHp;
    out.petrolHp = petrolHp;
    return true;
}

void VehicleDetailSync::reset() {
    tracks_.clear();
    stats_ = VehicleDetailStats{};
    nextSeq_ = 1;
}

void VehicleDetailSync::sanitizeState(VehicleDetailState& s) {
    if (s.kind >= VehicleKind::Count) s.kind = VehicleKind::Car;
    s.engineHp = clampHp(s.engineHp, kMinEngineHp, kMaxEngineHp);
    s.bodyHp = clampHp(s.bodyHp, kMinBodyHp, kMaxBodyHp);
    s.petrolHp = clampHp(s.petrolHp, kMinPetrolHp, kMaxPetrolHp);
    s.tyreRimMask &= s.tyreBurstMask;
    s.doorOpenMask &= static_cast<uint8_t>(~s.doorBrokenMask);
    const uint8_t gear = vehicleLandingGear(s.detailFlags);
    s.detailFlags = withLandingGear(static_cast<uint16_t>(s.detailFlags & kVehDetailValidMask), gear);
}

VehicleDetailSync::Track& VehicleDetailSync::getOrCreate(NetId id, uint32_t now) {
    auto it = tracks_.find(id);
    if (it != tracks_.end()) {
        it->second.touchedAtMs = now;
        return it->second;
    }
    if (tracks_.size() >= kMaxTracked) {
        NetId oldestId = 0;
        int32_t oldestAge = -1;
        for (const auto& [k, tr] : tracks_) {
            const int32_t age = std::max<int32_t>(0, timeDiff(now, tr.touchedAtMs));
            if (age > oldestAge) {
                oldestAge = age;
                oldestId = k;
            }
        }
        if (oldestAge >= 0) tracks_.erase(oldestId);
    }
    Track& tr = tracks_[id];
    tr.touchedAtMs = now;
    return tr;
}

bool VehicleDetailSync::inEchoWindow(const Track& tr, uint32_t now) const {
    return tr.echoUntilMs != 0 && timeDiff(tr.echoUntilMs, now) > 0;
}

bool VehicleDetailSync::detailSignificantlyChanged(const VehicleDetailState& a, const VehicleDetailState& b,
                                                   int16_t hpThresh) {
    if (a.kind != b.kind || a.tyreBurstMask != b.tyreBurstMask || a.tyreRimMask != b.tyreRimMask ||
        a.windowBrokenMask != b.windowBrokenMask || a.doorOpenMask != b.doorOpenMask ||
        a.doorBrokenMask != b.doorBrokenMask || a.detailFlags != b.detailFlags || a.damageEpoch != b.damageEpoch)
        return true;
    if (std::abs(int(a.rotorSpeed) - int(b.rotorSpeed)) >= 12) return true;
    if (std::abs(int(a.engineHp) - int(b.engineHp)) >= hpThresh) return true;
    if (std::abs(int(a.bodyHp) - int(b.bodyHp)) >= hpThresh) return true;
    if (std::abs(int(a.petrolHp) - int(b.petrolHp)) >= hpThresh) return true;
    return false;
}

bool VehicleDetailSync::observeOwned(const VehicleDetailState& rawSample, uint32_t now, bool priorityActive,
                                     std::vector<VehicleDetailAction>& outActions, VehicleDetailState* outDetail) {
    VehicleDetailState s = rawSample;
    sanitizeState(s);
    Track& tr = getOrCreate(s.netId, now);

    const bool first = !tr.hasOwned;
    const VehicleDetailState prev = tr.owned;
    const bool suppressEdges = inEchoWindow(tr, now);

    auto pushAction = [&](VehicleDetailOp op, uint8_t flags, uint8_t idx, uint16_t val) {
        VehicleDetailAction a;
        a.op = op;
        a.flags = static_cast<uint8_t>(flags | kVehDetailActFromOwner);
        a.netId = s.netId;
        a.seq = nextSeq_++;
        a.index = idx;
        a.value = val;
        a.engineHp = s.engineHp;
        a.bodyHp = s.bodyHp;
        a.petrolHp = s.petrolHp;
        outActions.push_back(a);
        stats_.actionsSent++;
    };

    if (!first && !suppressEdges) {
        if (cfg_.lightsAndHorn) {
            const bool prevHorn = (prev.detailFlags & kVehDetailHorn) != 0;
            const bool nowHorn = (s.detailFlags & kVehDetailHorn) != 0;
            if (nowHorn != prevHorn) {
                pushAction(VehicleDetailOp::Horn, nowHorn ? kVehDetailActActive : 0u, 0, nowHorn ? 450 : 0);
                stats_.hornsSynced++;
            }
            const uint8_t doorChanged = static_cast<uint8_t>(prev.doorOpenMask ^ s.doorOpenMask);
            for (uint8_t i = 0; i < 8; ++i) {
                const uint8_t bit = static_cast<uint8_t>(1u << i);
                if ((doorChanged & bit) && !(s.doorBrokenMask & bit)) {
                    const bool open = (s.doorOpenMask & bit) != 0;
                    pushAction(VehicleDetailOp::DoorToggle, open ? kVehDetailActActive : 0u, i, 0);
                    stats_.doorsSynced++;
                }
            }
        }
        if (cfg_.damage) {
            const uint8_t newBurst = static_cast<uint8_t>(s.tyreBurstMask & ~prev.tyreBurstMask);
            const uint8_t newRim = static_cast<uint8_t>(s.tyreRimMask & ~prev.tyreRimMask);
            const uint8_t fixedTyres = static_cast<uint8_t>(prev.tyreBurstMask & ~s.tyreBurstMask);
            for (uint8_t i = 0; i < 8; ++i) {
                const uint8_t bit = static_cast<uint8_t>(1u << i);
                if ((newBurst & bit) || (newRim & bit)) {
                    pushAction(VehicleDetailOp::TyreBurst, (s.tyreRimMask & bit) ? kVehDetailActOnRim : 0u, i, 0);
                } else if (fixedTyres & bit) {
                    pushAction(VehicleDetailOp::TyreBurst, kVehDetailActFixed, i, 0);
                }
            }
            const uint8_t newWin = static_cast<uint8_t>(s.windowBrokenMask & ~prev.windowBrokenMask);
            for (uint8_t i = 0; i < 8; ++i)
                if (newWin & (1u << i)) pushAction(VehicleDetailOp::WindowSmash, 0, i, 0);

            const uint8_t newDoorBrk = static_cast<uint8_t>(s.doorBrokenMask & ~prev.doorBrokenMask);
            for (uint8_t i = 0; i < 8; ++i)
                if (newDoorBrk & (1u << i)) pushAction(VehicleDetailOp::DoorBreak, 0, i, 0);

            const bool nowExploded = (s.detailFlags & kVehDetailExploded) != 0;
            if (nowExploded && !tr.exploded) {
                tr.exploded = true;
                pushAction(VehicleDetailOp::VehicleExplode, 0, 0, 0);
                stats_.explosionsSynced++;
            } else if (!nowExploded && tr.exploded && s.engineHp > 200) {
                // Vehicle was repaired (e.g. trainer/garage).
                tr.exploded = false;
                s.damageEpoch++;
            }
        }
    }

    const bool changed = first || detailSignificantlyChanged(prev, s, cfg_.hpChangeThreshold);
    const int32_t sinceLast = first ? 100000 : timeDiff(now, tr.lastSentAtMs);
    const bool dueChange = changed && sinceLast >= static_cast<int32_t>(cfg_.detailMinMs);
    // A damaged car says so again now and then: a single lost packet must not leave it whole for the partner.
    const bool damaged = cfg_.damage && (s.engineHp < 950 || s.bodyHp < 950 || s.tyreBurstMask || s.windowBrokenMask ||
                                         s.doorBrokenMask);
    const bool dueBeat = (priorityActive && sinceLast >= static_cast<int32_t>(cfg_.detailHeartbeatMs)) ||
                         (damaged && sinceLast >= 4000);

    tr.owned = s;
    tr.hasOwned = true;
    if (dueChange || dueBeat) {
        tr.lastSentAtMs = now;
        stats_.detailsSent++;
        if (outDetail) *outDetail = s;
        return true;
    }
    return false;
}

void VehicleDetailSync::observeRemote(const VehicleDetailState& rawCopy, uint32_t now,
                                      std::vector<VehicleDetailAction>& outReports) {
    if (!cfg_.damage || !cfg_.remoteDamage) return;
    VehicleDetailState s = rawCopy;
    sanitizeState(s);
    Track& tr = getOrCreate(s.netId, now);

    // Wait until we have a baseline (either from owner detail or initial observation) and stay quiet during echo window.
    if (!tr.hasApplied) {
        tr.applied = s;
        tr.hasApplied = true;
        return;
    }
    if (inEchoWindow(tr, now)) return;
    if (tr.hasLastReport && timeDiff(now, tr.lastReportAtMs) < static_cast<int32_t>(cfg_.remoteReportCooldownMs))
        return;

    const VehicleDetailState& base = tr.applied;
    bool sentAny = false;
    auto pushReport = [&](VehicleDetailOp op, uint8_t flags, uint8_t idx) {
        VehicleDetailAction a;
        a.op = op;
        a.flags = flags;  // kVehDetailActFromOwner intentionally NOT set
        a.netId = s.netId;
        a.seq = nextSeq_++;
        a.index = idx;
        a.engineHp = s.engineHp;
        a.bodyHp = s.bodyHp;
        a.petrolHp = s.petrolHp;
        outReports.push_back(a);
        stats_.actionsSent++;
        stats_.remoteReportsSent++;
        sentAny = true;
    };

    const uint8_t newBurst = static_cast<uint8_t>(s.tyreBurstMask & ~base.tyreBurstMask);
    for (uint8_t i = 0; i < 8; ++i) {
        const uint8_t bit = static_cast<uint8_t>(1u << i);
        if (newBurst & bit) {
            pushReport(VehicleDetailOp::TyreBurst, (s.tyreRimMask & bit) ? kVehDetailActOnRim : 0u, i);
            tr.applied.tyreBurstMask |= bit;
            if (s.tyreRimMask & bit) tr.applied.tyreRimMask |= bit;
        }
    }
    const uint8_t newWin = static_cast<uint8_t>(s.windowBrokenMask & ~base.windowBrokenMask);
    for (uint8_t i = 0; i < 8; ++i) {
        const uint8_t bit = static_cast<uint8_t>(1u << i);
        if (newWin & bit) {
            pushReport(VehicleDetailOp::WindowSmash, 0, i);
            tr.applied.windowBrokenMask |= bit;
        }
    }
    const uint8_t newDoorBrk = static_cast<uint8_t>(s.doorBrokenMask & ~base.doorBrokenMask);
    for (uint8_t i = 0; i < 8; ++i) {
        const uint8_t bit = static_cast<uint8_t>(1u << i);
        if (newDoorBrk & bit) {
            pushReport(VehicleDetailOp::DoorBreak, 0, i);
            tr.applied.doorBrokenMask |= bit;
            tr.applied.doorOpenMask &= static_cast<uint8_t>(~bit);
        }
    }

    const bool nowExploded = (s.detailFlags & kVehDetailExploded) != 0;
    if (nowExploded && !tr.exploded) {
        tr.exploded = true;
        tr.applied.detailFlags |= kVehDetailExploded;
        pushReport(VehicleDetailOp::VehicleExplode, 0, 0);
        stats_.explosionsSynced++;
    } else if (!sentAny) {
        const int dropEng = int(base.engineHp) - int(s.engineHp);
        const int dropBody = int(base.bodyHp) - int(s.bodyHp);
        const int dropPet = int(base.petrolHp) - int(s.petrolHp);
        if (dropEng >= cfg_.remoteHpDropThreshold || dropBody >= cfg_.remoteHpDropThreshold ||
            dropPet >= cfg_.remoteHpDropThreshold) {
            pushReport(VehicleDetailOp::DamageDelta, 0, 0);
            tr.applied.engineHp = std::min(tr.applied.engineHp, s.engineHp);
            tr.applied.bodyHp = std::min(tr.applied.bodyHp, s.bodyHp);
            tr.applied.petrolHp = std::min(tr.applied.petrolHp, s.petrolHp);
        }
    }

    if (sentAny) {
        tr.lastReportAtMs = now;
        tr.hasLastReport = true;
    }
}

uint8_t VehicleDetailSync::ownerDoors(NetId netId) const {
    const auto it = tracks_.find(netId);
    return it != tracks_.end() && it->second.hasApplied ? it->second.applied.doorOpenMask : uint8_t{0};
}

void VehicleDetailSync::observeRemoteDoors(NetId netId, uint8_t openMask, uint32_t now,
                                           std::vector<VehicleDetailAction>& outReports, uint8_t mask) {
    if (!cfg_.lightsAndHorn) return;
    Track& tr = getOrCreate(netId, now);
    const uint8_t before = tr.doorsHere;
    const bool known = tr.hasDoorsHere;
    tr.doorsHere = openMask;
    tr.hasDoorsHere = true;
    if (!known) return;
    // Only the doors the owner has just moved are left out, and only for a moment. All of them used to be, after every word
    // from the owner. In a car that drives those come all the time, and a door opened meanwhile was never told.
    if (tr.doorEcho && timeDiff(now, tr.doorEchoUntil) >= 0) tr.doorEcho = 0;
    const uint8_t changed =
        static_cast<uint8_t>((before ^ openMask) & (openMask ^ tr.applied.doorOpenMask) & mask & ~tr.doorEcho);
    for (uint8_t i = 0; i < 8; ++i) {
        const uint8_t bit = static_cast<uint8_t>(1u << i);
        if (!(changed & bit)) continue;
        const bool open = (openMask & bit) != 0;
        VehicleDetailAction a;
        a.op = VehicleDetailOp::DoorToggle;
        a.flags = open ? kVehDetailActActive : uint8_t{0};
        a.netId = netId;
        a.seq = nextSeq_++;
        a.index = i;
        outReports.push_back(a);
        stats_.actionsSent++;
        if (open) tr.applied.doorOpenMask |= bit;
        else tr.applied.doorOpenMask &= static_cast<uint8_t>(~bit);
        if (tr.doorMine && timeDiff(now, tr.doorMineUntil) >= 0) tr.doorMine = 0;
        tr.doorMine |= bit;
        tr.doorMineUntil = now + 1500u;
    }
}

bool VehicleDetailSync::reapply(NetId netId, uint32_t now, VehicleApplyCommand& outApply) {
    outApply = VehicleApplyCommand{};
    const auto it = tracks_.find(netId);
    if (it == tracks_.end() || !it->second.hasApplied) return false;
    const VehicleDetailState known = it->second.applied;
    it->second.hasApplied = false;
    return onRemoteDetail(known, false, now, outApply);
}

bool VehicleDetailSync::onRemoteDetail(const VehicleDetailState& raw, bool isLocalOwner, uint32_t now,
                                       VehicleApplyCommand& outApply) {
    outApply = VehicleApplyCommand{};
    VehicleDetailState s = raw;
    sanitizeState(s);
    Track& tr = getOrCreate(s.netId, now);

    if (tr.hasRecvTime && timeDiff(s.timeMs, tr.lastRecvTimeMs) < 0) return false;
    tr.lastRecvTimeMs = s.timeMs;
    tr.hasRecvTime = true;
    stats_.detailsRecv++;

    // Owner ignores incoming state streams (non-owner damage travels via reliable Ev::VehicleAction only).
    if (isLocalOwner) return false;

    const bool first = !tr.hasApplied;
    const VehicleDetailState prev = tr.applied;
    if (tr.doorMine && timeDiff(now, tr.doorMineUntil) >= 0) tr.doorMine = 0;
    s.doorOpenMask = static_cast<uint8_t>((s.doorOpenMask & ~tr.doorMine) | (prev.doorOpenMask & tr.doorMine));
    if (const uint8_t moved = first ? s.doorOpenMask : static_cast<uint8_t>(s.doorOpenMask ^ prev.doorOpenMask)) {
        tr.doorEcho |= moved;
        tr.doorEchoUntil = now + 900u;
    }
    tr.applied = s;
    tr.hasApplied = true;
    tr.echoUntilMs = now + cfg_.echoSuppressMs;

    outApply.valid = true;
    outApply.netId = s.netId;

    if (cfg_.damage) {
        if (first || std::abs(int(s.engineHp) - int(prev.engineHp)) >= 10 ||
            std::abs(int(s.bodyHp) - int(prev.bodyHp)) >= 10 ||
            std::abs(int(s.petrolHp) - int(prev.petrolHp)) >= 10) {
            outApply.applyHealth = true;
            outApply.engineHp = s.engineHp;
            outApply.bodyHp = s.bodyHp;
            outApply.petrolHp = s.petrolHp;
        }
        outApply.burstTyreMask = first ? s.tyreBurstMask
                                       : static_cast<uint8_t>((s.tyreBurstMask & ~prev.tyreBurstMask) |
                                                              (s.tyreRimMask & ~prev.tyreRimMask));
        outApply.burstRimMask = static_cast<uint8_t>(s.tyreRimMask & outApply.burstTyreMask);
        outApply.fixTyreMask = first ? 0u : static_cast<uint8_t>(prev.tyreBurstMask & ~s.tyreBurstMask);
        outApply.smashWindowMask =
            first ? s.windowBrokenMask : static_cast<uint8_t>(s.windowBrokenMask & ~prev.windowBrokenMask);
        outApply.breakDoorMask =
            first ? s.doorBrokenMask : static_cast<uint8_t>(s.doorBrokenMask & ~prev.doorBrokenMask);

        const bool wantExpl = (s.detailFlags & kVehDetailExploded) != 0;
        if (wantExpl && !tr.exploded) {
            tr.exploded = true;
            outApply.triggerExplode = true;
            stats_.explosionsSynced++;
        } else if (!wantExpl && tr.exploded && s.engineHp > 200) {
            tr.exploded = false;
        }
    }

    if (cfg_.lightsAndHorn) {
        const uint16_t lightMask = kVehDetailLightsOn | kVehDetailHighBeam | kVehDetailLeftInd | kVehDetailRightInd;
        if (first || (s.detailFlags & lightMask) != (prev.detailFlags & lightMask)) {
            outApply.applyLights = true;
            outApply.lightsOn = (s.detailFlags & kVehDetailLightsOn) != 0;
            outApply.highBeam = (s.detailFlags & kVehDetailHighBeam) != 0;
            outApply.leftInd = (s.detailFlags & kVehDetailLeftInd) != 0;
            outApply.rightInd = (s.detailFlags & kVehDetailRightInd) != 0;
        }
        const bool nowHorn = (s.detailFlags & kVehDetailHorn) != 0;
        const bool prevHorn = (prev.detailFlags & kVehDetailHorn) != 0;
        if (nowHorn != prevHorn) {
            outApply.applyHorn = true;
            outApply.hornOn = nowHorn;
            outApply.hornDurationMs = nowHorn ? 450 : 0;
        }
        outApply.openDoorMask = first ? static_cast<uint8_t>(s.doorOpenMask & ~s.doorBrokenMask)
                                      : static_cast<uint8_t>((s.doorOpenMask & ~prev.doorOpenMask) & ~s.doorBrokenMask);
        outApply.shutDoorMask =
            first ? 0u : static_cast<uint8_t>((prev.doorOpenMask & ~s.doorOpenMask) & ~s.doorBrokenMask);
    }

    if (cfg_.typeProfiles) {
        const bool nowAnchor = (s.detailFlags & kVehDetailAnchor) != 0;
        const bool prevAnchor = (prev.detailFlags & kVehDetailAnchor) != 0;
        if ((s.kind == VehicleKind::Boat || s.kind == VehicleKind::Jetski) && (first || nowAnchor != prevAnchor)) {
            outApply.applyAnchor = true;
            outApply.anchorDown = nowAnchor;
        }
        const uint8_t nowGear = vehicleLandingGear(s.detailFlags);
        const uint8_t prevGear = vehicleLandingGear(prev.detailFlags);
        if (s.kind == VehicleKind::Plane && (first || nowGear != prevGear)) {
            outApply.applyLandingGear = true;
            outApply.landingGear = nowGear;
        }
        if (s.kind == VehicleKind::Heli && (first || std::abs(int(s.rotorSpeed) - int(prev.rotorSpeed)) >= 8)) {
            outApply.applyRotor = true;
            outApply.rotorSpeed = s.rotorSpeed;
        }
    }

    return true;
}

bool VehicleDetailSync::onRemoteAction(const VehicleDetailAction& ev, bool isLocalOwner, uint32_t now,
                                       VehicleApplyCommand& outApply, std::vector<VehicleDetailAction>& outConfirm) {
    outApply = VehicleApplyCommand{};
    Track& tr = getOrCreate(ev.netId, now);

    // Replay guard (strictly monotonic per sender sequence on this vehicle).
    if (tr.hasSeenSeq && timeDiff(ev.seq, tr.lastSeenSeq) <= 0) return false;
    tr.lastSeenSeq = ev.seq;
    tr.hasSeenSeq = true;
    stats_.actionsRecv++;

    const bool fromOwner = (ev.flags & kVehDetailActFromOwner) != 0;
    // Bidirectional routing:
    // - Non-owner receives fromOwner actions -> applies directly.
    // - Owner receives !fromOwner damage reports -> validates, applies locally and confirms back!
    if (isLocalOwner && fromOwner) return false;
    if (!isLocalOwner && !fromOwner) return false;

    const bool isRemoteReport = isLocalOwner && !fromOwner;
    if (isRemoteReport) {
        const bool isDamageOp = ev.op == VehicleDetailOp::TyreBurst || ev.op == VehicleDetailOp::WindowSmash ||
                                ev.op == VehicleDetailOp::DoorBreak || ev.op == VehicleDetailOp::VehicleExplode ||
                                ev.op == VehicleDetailOp::DamageDelta;
        const bool isDoor = ev.op == VehicleDetailOp::DoorToggle && cfg_.lightsAndHorn;
        if (!isDoor && (!isDamageOp || !cfg_.damage || !cfg_.remoteDamage)) {
            stats_.remoteReportsDenied++;
            return false;
        }
        stats_.remoteReportsAccepted++;
    }

    VehicleDetailState& targetState = isLocalOwner ? tr.owned : tr.applied;
    if (isLocalOwner) tr.hasOwned = true;
    else tr.hasApplied = true;
    tr.echoUntilMs = now + cfg_.echoSuppressMs;

    outApply.valid = true;
    outApply.netId = ev.netId;
    outApply.fromNonOwnerReport = isRemoteReport;

    auto emitConfirm = [&](VehicleDetailOp op, uint8_t flags, uint8_t idx) {
        if (!isRemoteReport) return;
        VehicleDetailAction c = ev;
        c.op = op;
        c.flags = static_cast<uint8_t>(flags | kVehDetailActFromOwner);
        c.seq = nextSeq_++;
        c.index = idx;
        c.engineHp = targetState.engineHp;
        c.bodyHp = targetState.bodyHp;
        c.petrolHp = targetState.petrolHp;
        outConfirm.push_back(c);
        stats_.actionsSent++;
    };

    switch (ev.op) {
    case VehicleDetailOp::Horn: {
        if (!cfg_.lightsAndHorn) {
            outApply.valid = false;
            return false;
        }
        const bool on = (ev.flags & kVehDetailActActive) != 0;
        if (on) targetState.detailFlags |= kVehDetailHorn;
        else targetState.detailFlags &= static_cast<uint16_t>(~kVehDetailHorn);
        outApply.applyHorn = true;
        outApply.hornOn = on;
        outApply.hornDurationMs = on ? (ev.value ? ev.value : 450) : 0;
        stats_.hornsSynced++;
        return true;
    }
    case VehicleDetailOp::DoorToggle: {
        if (!cfg_.lightsAndHorn || !validIndex(ev.index)) {
            outApply.valid = false;
            return false;
        }
        const uint8_t bit = static_cast<uint8_t>(1u << ev.index);
        const bool open = (ev.flags & kVehDetailActActive) != 0;
        if (!isLocalOwner && ((targetState.doorOpenMask & bit) != 0) != open) {
            if ((tr.doorMine & bit) && timeDiff(now, tr.doorMineUntil) < 0) {
                outApply.valid = false;
                return false;
            }
            tr.doorEcho |= bit;
            tr.doorEchoUntil = now + 900u;
        }
        if (open) {
            targetState.doorOpenMask |= bit;
            outApply.openDoorMask = bit;
        } else {
            targetState.doorOpenMask &= static_cast<uint8_t>(~bit);
            outApply.shutDoorMask = bit;
        }
        stats_.doorsSynced++;
        return true;
    }
    case VehicleDetailOp::TyreBurst: {
        if (!cfg_.damage || !validIndex(ev.index)) {
            outApply.valid = false;
            return false;
        }
        const uint8_t bit = static_cast<uint8_t>(1u << ev.index);
        if ((ev.flags & kVehDetailActFixed) && !isRemoteReport) {
            targetState.tyreBurstMask &= static_cast<uint8_t>(~bit);
            targetState.tyreRimMask &= static_cast<uint8_t>(~bit);
            outApply.fixTyreMask = bit;
        } else {
            const bool onRim = (ev.flags & kVehDetailActOnRim) != 0;
            targetState.tyreBurstMask |= bit;
            if (onRim) targetState.tyreRimMask |= bit;
            outApply.burstTyreMask = bit;
            outApply.burstRimMask = onRim ? bit : 0u;
            emitConfirm(VehicleDetailOp::TyreBurst, onRim ? kVehDetailActOnRim : 0u, ev.index);
        }
        return true;
    }
    case VehicleDetailOp::WindowSmash: {
        if (!cfg_.damage || !validIndex(ev.index)) {
            outApply.valid = false;
            return false;
        }
        const uint8_t bit = static_cast<uint8_t>(1u << ev.index);
        targetState.windowBrokenMask |= bit;
        outApply.smashWindowMask = bit;
        emitConfirm(VehicleDetailOp::WindowSmash, 0, ev.index);
        return true;
    }
    case VehicleDetailOp::DoorBreak: {
        if (!cfg_.damage || !validIndex(ev.index)) {
            outApply.valid = false;
            return false;
        }
        const uint8_t bit = static_cast<uint8_t>(1u << ev.index);
        targetState.doorBrokenMask |= bit;
        targetState.doorOpenMask &= static_cast<uint8_t>(~bit);
        outApply.breakDoorMask = bit;
        emitConfirm(VehicleDetailOp::DoorBreak, 0, ev.index);
        return true;
    }
    case VehicleDetailOp::VehicleExplode: {
        if (!cfg_.damage) {
            outApply.valid = false;
            return false;
        }
        if (tr.exploded) {
            stats_.explosionsSuppressed++;
            outApply.valid = false;
            return false;
        }
        tr.exploded = true;
        targetState.detailFlags |= kVehDetailExploded;
        targetState.engineHp = std::min<int16_t>(targetState.engineHp, -1000);
        outApply.triggerExplode = true;
        outApply.applyHealth = true;
        outApply.engineHp = targetState.engineHp;
        outApply.bodyHp = targetState.bodyHp;
        outApply.petrolHp = targetState.petrolHp;
        stats_.explosionsSynced++;
        emitConfirm(VehicleDetailOp::VehicleExplode, 0, 0);
        return true;
    }
    case VehicleDetailOp::DamageDelta: {
        if (!cfg_.damage) {
            outApply.valid = false;
            return false;
        }
        // Only monotonically lower HP from remote reports (prevent spoofed healing).
        targetState.engineHp = std::min(targetState.engineHp, clampHp(ev.engineHp, kMinEngineHp, kMaxEngineHp));
        targetState.bodyHp = std::min(targetState.bodyHp, clampHp(ev.bodyHp, kMinBodyHp, kMaxBodyHp));
        targetState.petrolHp = std::min(targetState.petrolHp, clampHp(ev.petrolHp, kMinPetrolHp, kMaxPetrolHp));
        outApply.applyHealth = true;
        outApply.engineHp = targetState.engineHp;
        outApply.bodyHp = targetState.bodyHp;
        outApply.petrolHp = targetState.petrolHp;
        return true;
    }
    default:
        outApply.valid = false;
        return false;
    }
}

VehicleKind VehicleDetailSync::kindOf(NetId id) const {
    const auto it = tracks_.find(id);
    if (it == tracks_.end()) return VehicleKind::Car;
    if (it->second.hasOwned) return it->second.owned.kind;
    if (it->second.hasApplied) return it->second.applied.kind;
    return VehicleKind::Car;
}

void VehicleDetailSync::erase(NetId id) { tracks_.erase(id); }

void VehicleDetailSync::pruneStale(uint32_t now, uint32_t maxIdleMs) {
    for (auto it = tracks_.begin(); it != tracks_.end();) {
        if (timeDiff(now, it->second.touchedAtMs) >= static_cast<int32_t>(maxIdleMs))
            it = tracks_.erase(it);
        else
            ++it;
    }
}

VehicleDetailStats VehicleDetailSync::stats() const {
    VehicleDetailStats s = stats_;
    s.trackedVehicles = static_cast<uint32_t>(tracks_.size());
    return s;
}

}  // namespace luzlink
