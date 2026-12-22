#include "luzlink/entities.h"

#include <algorithm>
#include <cmath>

namespace luzlink {
namespace {

uint32_t key(NetId id) { return 0x10000u | id; }

bool validTow(const EntitySync& sync, Thing kind, NetId id, const EntityFrame& frame) {
    if (!(frame.vehFlags & kVehFlagTowed)) return true;
    const auto* truck = sync.find(frame.tractor);
    return kind == Thing::Vehicle && id != frame.tractor && !(frame.seats & 1) &&
           truck && truck->mine && truck->desc.kind == Thing::Vehicle && !truck->frame.tractor;
}

bool valid(const EntityFrame& f) {
    auto finite = [](Vec3 v, float limit) {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) &&
               std::abs(v.x) <= limit && std::abs(v.y) <= limit && std::abs(v.z) <= limit;
    };
    if (!finite(f.pos, kWorldLimit) || !finite(f.vel, 327.67f) || !finite(f.rot, 327.67f)) return false;
    if (!std::isfinite(f.steering) || std::abs(f.steering) > 1.f) return false;
    if (f.gait >= Move::Count) return false;
    if (f.combatTarget >= CombatTarget::Count) return false;
    if ((f.pedFlags & kPedFlagInVehicle) && (f.vehicleId == 0 || f.seat < -1 || f.seat > 15)) return false;
    return true;
}

bool post(Link& link, const SharedThing& s, Life action, uint32_t epoch) {
    return link.post(entityPacket({action, epoch, s.desc, s.frame}, true));
}

void retire(std::array<uint64_t, 512>& bits, NetId id) {
    bits[(id & 0x7fff) / 64] |= 1ull << (id % 64);
}

void fnvMix(uint64_t& h, const void* ptr, size_t len) {
    const auto* p = static_cast<const uint8_t*>(ptr);
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
}

bool kitLess(const OutfitKit& a, const OutfitKit& b) {
    if (a.kit != b.kit) return a.kit < b.kit;
    if (a.variant != b.variant) return a.variant < b.variant;
    if (a.flags != b.flags) return a.flags < b.flags;
    return a.extra < b.extra;
}

}  // namespace

void sanitizeDescription(Description& d) {
    const uint8_t keptAnimal =
        (d.kind == Thing::Ped && (d.flags & kDescAnimal))
            ? static_cast<uint8_t>(d.flags & (kDescAnimal | kDescDangerousAnimal | kDescLargeAnimal))
            : 0u;
    const uint8_t keptPersonal =
        (d.kind == Thing::Vehicle && (d.flags & kDescPersonalVehicle)) ? kDescPersonalVehicle : 0u;
    d.flags = static_cast<uint8_t>((d.flags & kDescMission) | keptAnimal | keptPersonal);  // recompute presence bits strictly below
    if (d.kind == Thing::Vehicle) {
        d.outfitHash = 0;
        d.appearanceHash = 0;
        d.kits.clear();
        if (d.windowTint < -1) d.windowTint = -1;
        d.modItems.erase(std::remove(d.modItems.begin(), d.modItems.end(), 0u), d.modItems.end());
        std::sort(d.modItems.begin(), d.modItems.end());
        d.modItems.erase(std::unique(d.modItems.begin(), d.modItems.end()), d.modItems.end());
        if (d.modItems.size() > kMaxEntityVehicleMods) d.modItems.resize(kMaxEntityVehicleMods);
        if (d.baseItem != 0 || d.presetHash != 0 || d.dirt != 0 || d.windowTint >= 0 || d.plateType != 0 ||
            !d.modItems.empty())
            d.flags |= kDescHasVehicleMods;
        // S4.4: sanitize optional license plate text to up to 8 printable uppercase ASCII characters.
        std::string cleanPlate;
        cleanPlate.reserve(kMaxPlateTextLen);
        bool started = false;
        for (unsigned char c : d.plateText) {
            if (!started && c == ' ') continue;
            if (c >= 'a' && c <= 'z') c = static_cast<unsigned char>(c - 'a' + 'A');
            if (c >= 0x20 && c <= 0x7E) {
                started = true;
                if (cleanPlate.size() >= kMaxPlateTextLen) break;
                cleanPlate.push_back(static_cast<char>(c));
            }
        }
        while (!cleanPlate.empty() && cleanPlate.back() == ' ') cleanPlate.pop_back();
        d.plateText = std::move(cleanPlate);
        if (!d.plateText.empty()) d.flags |= kDescHasPlateText;
    } else if (d.kind == Thing::Ped) {
        d.baseItem = 0;
        d.presetHash = 0;
        d.dirt = 0;
        d.windowTint = -1;
        d.plateType = 0;
        d.plateText.clear();
        d.modItems.clear();
        if (d.flags & kDescAnimal) {
            // S3.8: wildlife never carries human outfit/kit records.
            d.outfitHash = 0;
            d.appearanceHash = 0;
            d.kits.clear();
        } else {
            d.kits.erase(std::remove_if(d.kits.begin(), d.kits.end(), [](const OutfitKit& k) { return k.kit == 0; }),
                         d.kits.end());
            std::sort(d.kits.begin(), d.kits.end(), kitLess);
            d.kits.erase(std::unique(d.kits.begin(), d.kits.end()), d.kits.end());
            if (d.kits.size() > kMaxOutfitKits) d.kits.resize(kMaxOutfitKits);
            if (d.outfitHash != 0 || d.appearanceHash != 0 || !d.kits.empty())
                d.flags |= kDescHasPedKits;
        }
    } else {
        d.baseItem = 0;
        d.presetHash = 0;
        d.dirt = 0;
        d.windowTint = -1;
        d.plateType = 0;
        d.plateText.clear();
        d.modItems.clear();
        d.outfitHash = 0;
        d.appearanceHash = 0;
        d.kits.clear();
    }
}

uint64_t descriptionDigest(const Description& d) {
    Description clean = d;
    sanitizeDescription(clean);
    uint64_t h = 14695981039346656037ull;
    const uint8_t kind = static_cast<uint8_t>(clean.kind);
    fnvMix(h, &kind, 1);
    fnvMix(h, &clean.model, sizeof(clean.model));
    fnvMix(h, &clean.colour, sizeof(clean.colour));
    fnvMix(h, &clean.variant, sizeof(clean.variant));
    fnvMix(h, &clean.flags, sizeof(clean.flags));
    if (clean.flags & kDescHasVehicleMods) {
        fnvMix(h, &clean.baseItem, sizeof(clean.baseItem));
        fnvMix(h, &clean.presetHash, sizeof(clean.presetHash));
        fnvMix(h, &clean.dirt, sizeof(clean.dirt));
        fnvMix(h, &clean.windowTint, sizeof(clean.windowTint));
        fnvMix(h, &clean.plateType, sizeof(clean.plateType));
        const uint32_t n = static_cast<uint32_t>(clean.modItems.size());
        fnvMix(h, &n, sizeof(n));
        for (uint32_t item : clean.modItems) fnvMix(h, &item, sizeof(item));
    }
    if (clean.flags & kDescHasPlateText) {
        const uint8_t n = static_cast<uint8_t>(clean.plateText.size());
        fnvMix(h, &n, 1);
        fnvMix(h, clean.plateText.data(), n);
    }
    if (clean.flags & kDescHasPedKits) {
        fnvMix(h, &clean.outfitHash, sizeof(clean.outfitHash));
        fnvMix(h, &clean.appearanceHash, sizeof(clean.appearanceHash));
        const uint32_t n = static_cast<uint32_t>(clean.kits.size());
        fnvMix(h, &n, sizeof(n));
        for (const auto& k : clean.kits) {
            fnvMix(h, &k.kit, 4);
            fnvMix(h, &k.variant, 4);
            fnvMix(h, &k.flags, 4);
            fnvMix(h, &k.extra, 4);
        }
    }
    return h;
}

EntityFrame blend(const EntityFrame& a, const EntityFrame& b, float t, float dt) {
    EntityFrame out = t >= 0.5f ? b : a;
    static_cast<VehicleState&>(out) = blend(static_cast<const VehicleState&>(a), b, t, dt);
    out.steering = a.steering + (b.steering - a.steering) * t;
    return out;
}

EntityFrame extrapolate(const EntityFrame& s, float seconds) {
    EntityFrame out = s;
    static_cast<VehicleState&>(out) = extrapolate(static_cast<const VehicleState&>(s), seconds);
    return out;
}

Vec3 anchoredPosition(const EntityFrame& trailer, const EntityFrame& truck, Vec3 actual) {
    const Vec3 delta = actual - truck.pos;
    const Vec3 corrected = trailer.pos + delta;
    if (truck.id && trailer.tractor == truck.id && truck.id != trailer.id && !truck.tractor &&
        !(trailer.seats & 1) && length(delta) < 6.f && length(trailer.pos - truck.pos) < 35.f &&
        std::abs(corrected.x) <= kWorldLimit && std::abs(corrected.y) <= kWorldLimit &&
        std::abs(corrected.z) <= kWorldLimit) return corrected;
    return trailer.pos;
}

EntityFrame hold(const EntityFrame& s) {
    EntityFrame out = s;
    out.vel = {};
    if (out.gait == Move::Walk || out.gait == Move::Run || out.gait == Move::Sprint) out.gait = Move::Still;
    return out;
}

size_t EntitySync::count(bool local) const {
    return static_cast<size_t>(
        std::count_if(items_.begin(), items_.end(), [&](const auto& p) { return localRange(p.first) == local; }));
}

const SharedThing* EntitySync::find(NetId id) const {
    const auto it = items_.find(id);
    return it == items_.end() ? nullptr : &it->second;
}

NetId EntitySync::pickEvictionVictim(EntityPriority incomingPrio) const {
    NetId victim = 0;
    EntityPriority worstPrio = incomingPrio;
    bool victimHidden = false;
    for (const auto& [id, s] : items_) {
        if (!localRange(id) || !s.mine || s.pinned || s.priority >= incomingPrio) continue;
        const bool hidden = !s.visible;
        if (!victim || s.priority < worstPrio || (s.priority == worstPrio && hidden && !victimHidden)) {
            victim = id;
            worstPrio = s.priority;
            victimHidden = hidden;
        }
    }
    return victim;
}

NetId EntitySync::add(Description desc, EntityFrame first, EntityPriority priority, Link* evictLink) {
    if (!desc.model || desc.kind > Thing::Pickup || !valid(first) || nextId_ > 0x7fff) return 0;
    if (!validTow(*this, desc.kind, 0, first)) return 0;
    sanitizeDescription(desc);
    if (desc.flags & kDescMission) {
        if (priority < EntityPriority::Mission) priority = EntityPriority::Mission;
    }
    if (count(true) >= kPerSide) {
        if (!evictLink) return 0;
        const NetId victim = pickEvictionVictim(priority);
        if (!victim || !remove(*evictLink, victim)) return 0;
        ++evictions_;
    }
    const NetId id = static_cast<NetId>(nextId_++ | (host_ ? 0 : 0x8000));
    SharedThing& s = items_[id];
    s.mine = true;
    s.desc = std::move(desc);
    s.priority = priority;
    s.pinned = (s.desc.flags & kDescMission) != 0;
    s.descVersion = 1;
    update(id, first, false);
    return id;
}

bool EntitySync::update(NetId id, EntityFrame f, bool transferable) {
    auto it = items_.find(id);
    if (it == items_.end() || !it->second.mine || !valid(f)) return false;
    if (!validTow(*this, it->second.desc.kind, id, f)) return false;
    if (!(f.vehFlags & kVehFlagTowed)) f.tractor = 0;
    f.id = id;
    f.model = it->second.desc.model;
    if (it->second.desc.kind != Thing::Ped) {
        f.pedFlags = 0;
        f.vehicleId = 0;
        f.seat = -1;
        f.combatFlags = 0;
        f.combatTarget = CombatTarget::None;
        f.combatWeapon = 0;
    } else {
        if (!(f.pedFlags & kPedFlagInVehicle)) {
            f.vehicleId = 0;
            f.seat = -1;
        }
        if (!(f.pedFlags & kPedFlagCombat)) {
            f.combatFlags = 0;
            f.combatTarget = CombatTarget::None;
            f.combatWeapon = 0;
        }
    }
    if (it->second.desc.kind != Thing::Vehicle) {
        f.steering = 0.f;
        f.seats = 0;
        f.vehFlags = 0;
    }
    it->second.frame = f;
    it->second.transferable = transferable && !it->second.pinned && !f.tractor;
    return true;
}

bool EntitySync::updateDescription(NetId id, Description desc) {
    auto it = items_.find(id);
    if (it == items_.end() || !it->second.mine) return false;
    sanitizeDescription(desc);
    auto& s = it->second;
    if (desc.kind != s.desc.kind || desc.model != s.desc.model) return false;
    if (desc == s.desc) return false;
    s.desc = std::move(desc);
    s.pinned = (s.desc.flags & kDescMission) != 0;
    if (s.pinned) s.transferable = false;
    ++s.descVersion;
    if (s.visible) s.descDirty = true;
    return true;
}

bool EntitySync::promote(NetId id, EntityPriority minPriority, bool pinned) {
    auto it = items_.find(id);
    if (it == items_.end() || !it->second.mine) return false;
    auto& s = it->second;
    bool changed = false;
    if (s.priority < minPriority) {
        s.priority = minPriority;
        changed = true;
    }
    if (pinned && !s.pinned) {
        s.pinned = true;
        s.transferable = false;
        s.desc.flags |= kDescMission;
        ++s.descVersion;
        if (s.visible) s.descDirty = true;
        changed = true;
    }
    return changed;
}

uint16_t EntitySync::ambientCount(bool mineOnly) const {
    uint16_t n = 0;
    for (const auto& [id, s] : items_) {
        (void)id;
        if (mineOnly && !s.mine) continue;
        if (s.priority == EntityPriority::Ambient) ++n;
    }
    return n;
}

bool EntitySync::remove(Link& link, NetId id) {
    auto it = items_.find(id);
    if (it == items_.end() || !it->second.mine) return false;
    auto& s = it->second;
    if (s.epoch && !post(link, s, Life::Delete, s.epoch)) return false;
    link.cancelState(key(id));
    if (!localRange(id)) retire(retired_, id);
    items_.erase(it);
    return true;
}

bool EntitySync::request(Link& link, NetId id) {
    auto it = items_.find(id);
    if (it == items_.end()) return false;
    auto& s = it->second;
    if (s.mine || s.pinned || s.asking || s.confirming || !s.visible || !post(link, s, Life::Ask, s.epoch))
        return false;
    s.asking = true;
    return true;
}

void EntitySync::evaluateHandoffs(Link& link, Vec3 myPos, Vec3 peerPos, uint32_t now, const EntityConfig& cfg) {
    if (!cfg.enabled || !cfg.pedHandoff || link.state() != Link::State::Connected) return;
    for (auto& [id, s] : items_) {
        if (s.desc.kind != Thing::Ped) continue;
        if (s.mine || !s.visible || s.pinned || s.asking || s.confirming) {
            s.handoffSinceMs = 0;
            continue;
        }
        // Do not hand off dead peds, active police units, or peds seated in a vehicle.
        if ((s.frame.pedFlags & (kPedFlagDead | kPedFlagInVehicle)) ||
            ((s.frame.pedFlags & kPedFlagCombat) && (s.frame.combatFlags & kCombatFlagPolice))) {
            s.handoffSinceMs = 0;
            continue;
        }
        const float myDist = length(s.frame.pos - myPos);
        const float ownerDist = length(s.frame.pos - peerPos);
        if (myDist < cfg.handoffEnterDist && ownerDist > cfg.handoffLeaveDist) {
            if (!s.handoffSinceMs) {
                s.handoffSinceMs = now ? now : 1;
            } else if (static_cast<uint32_t>(now - s.handoffSinceMs) >= cfg.handoffHoldMs &&
                       (!s.handoffCooldownUntil || timeDiff(now, s.handoffCooldownUntil) >= 0)) {
                if (request(link, id)) {
                    s.handoffCooldownUntil = now + cfg.handoffCooldownMs;
                    s.handoffSinceMs = 0;
                }
            }
        } else {
            s.handoffSinceMs = 0;
        }
    }
}

bool EntitySync::receive(Link& link, const Link::Delivery& d, uint32_t now, const EntityConfig& cfg) {
    EntityMessage m;
    if (!readEntity(d.data, d.event, m)) return false;
    const NetId id = m.frame.id;
    auto it = items_.find(id);
    if (d.event && m.action == Life::Create) {
        sanitizeDescription(m.desc);
        if (it == items_.end()) {
            if (localRange(id) || m.epoch != 1 || count(false) >= kPerSide ||
                (retired_[(id & 0x7fff) / 64] & (1ull << (id % 64))))
                return false;
            it = items_.try_emplace(id).first;
            it->second.desc = m.desc;
            it->second.pinned = (m.desc.flags & kDescMission) != 0;
            it->second.descVersion = 1;
        }
        auto& s = it->second;
        if (s.visible || s.mine || m.epoch != s.epoch + 1 || m.desc.kind != s.desc.kind ||
            m.desc.model != s.desc.model)
            return false;
        if (m.desc != s.desc) {
            s.desc = m.desc;
            s.pinned = (m.desc.flags & kDescMission) != 0;
            ++s.descVersion;
        }
        s.visible = true;
        s.epoch = m.epoch;
        s.handoffSinceMs = 0;
        m.frame.model = s.desc.model;
        s.frame = m.frame;
        s.history.push(s.frame);
        return true;
    }
    if (it == items_.end()) return false;
    auto& s = it->second;
    if (!d.event) {
        if (s.mine || !s.visible || m.epoch != s.epoch || m.desc.kind != s.desc.kind ||
            (s.history.newest() && timeDiff(m.frame.timeMs, s.history.newest()->timeMs) <= 0))
            return false;
        m.frame.model = s.desc.model;
        s.frame = m.frame;
        s.history.push(s.frame);
        return true;
    }
    if (m.action == Life::Give) {
        if (!s.asking || s.mine || !s.visible || m.epoch != s.epoch + 1 || m.desc.kind != s.desc.kind ||
            !post(link, s, Life::Confirm, m.epoch))
            return false;
        s.epoch = m.epoch;
        s.mine = true;
        s.asking = false;
        if (s.priority < EntityPriority::Interacted) s.priority = EntityPriority::Interacted;
        s.handoffSinceMs = 0;
        s.handoffCooldownUntil = now + cfg.handoffCooldownMs;
        s.history.clear();
        s.last.clear();
        s.next = 0;
        ++handoffsReceived_;
        m.frame.timeMs = now;  // the next sample is in the new owner's clock
        return update(id, m.frame, false);
    }
    if (m.epoch != s.epoch) return false;
    switch (m.action) {
    case Life::Update:
        if (s.mine || !s.visible || s.confirming) return false;
        sanitizeDescription(m.desc);
        if (m.desc.kind != s.desc.kind || m.desc.model != s.desc.model) return false;
        s.desc = std::move(m.desc);
        s.pinned = (s.desc.flags & kDescMission) != 0;
        ++s.descVersion;
        ++updatesReceived_;
        return true;
    case Life::Ask:
        if (!s.mine || !s.visible) return false;
        if (s.pinned || !s.transferable || (s.desc.kind == Thing::Vehicle && (s.frame.seats & 1)) ||
            (s.desc.kind == Thing::Ped && (s.frame.pedFlags & (kPedFlagDead | kPedFlagInVehicle)))) {
            ++handoffsDenied_;
            return post(link, s, Life::Deny, s.epoch);
        }
        if (!post(link, s, Life::Give, s.epoch + 1)) return false;
        link.cancelState(key(id));
        ++s.epoch;
        s.mine = false;
        if (s.priority < EntityPriority::Interacted) s.priority = EntityPriority::Interacted;
        s.descDirty = false;
        s.confirming = true;
        s.handoffSinceMs = 0;
        s.handoffCooldownUntil = now + cfg.handoffCooldownMs;
        s.history.clear();  // do not blend across different clocks
        ++handoffsGiven_;
        return true;
    case Life::Confirm:
        if (!s.confirming) return false;
        s.confirming = false;
        return true;
    case Life::Deny:
        if (!s.asking) return false;
        s.asking = false;
        s.handoffSinceMs = 0;
        s.handoffCooldownUntil = now + cfg.handoffCooldownMs;
        ++handoffsDenied_;
        return true;
    case Life::Hide:
        if (s.mine || !s.visible || s.confirming) return false;
        s.visible = s.asking = false;
        s.handoffSinceMs = 0;
        s.history.clear();
        return true;
    case Life::Delete:
        if (s.mine || s.confirming) return false;
        if (!localRange(id)) retire(retired_, id);
        items_.erase(it);
        return true;
    default:
        return false;
    }
}

void EntitySync::publish(Link& link, const Pacer& pacer, Vec3 peer, uint32_t now, const EntityConfig& cfg) {
    if (!cfg.enabled || link.state() != Link::State::Connected) return;
    uint32_t reliableBudget = cfg.maxReliablePerTick ? cfg.maxReliablePerTick : 128u;
    // Two-pass priority scheduling: Interacted / Mission / PlayerVehicle ALWAYS acquire reliable Create/Update
    // slots before Ambient traffic so police cars, cops, and partner vehicles never queue behind street traffic.
    for (int pass = 0; pass < 2; ++pass) {
        for (auto& [id, s] : items_) {
            if (!s.mine) continue;
            const bool isHighPrio = s.priority >= EntityPriority::Interacted;
            if ((pass == 0 && !isHighPrio) || (pass == 1 && isHighPrio)) continue;
            const float distance = length(s.frame.pos - peer);
            const bool isMission = (s.desc.flags & kDescMission) != 0;
            const float baseEnter = std::max(kEnter, cfg.enterDist);
            const float baseLeave = std::max(std::max(kLeave, cfg.leaveDist), baseEnter + 10.f);
            const float enterDist = isMission ? std::max(baseEnter, cfg.missionEnterDist) : baseEnter;
            const float leaveDist = isMission ? std::max(baseLeave, cfg.missionLeaveDist) : baseLeave;
            if (!s.visible) {
                if (distance <= enterDist) {
                    if (reliableBudget == 0) continue;
                    if (post(link, s, Life::Create, s.epoch + 1)) {
                        ++s.epoch;
                        s.visible = true;
                        s.descDirty = false;
                        s.next = 0;
                        s.last.clear();
                        s.hasLastSent = false;
                        --reliableBudget;
                    }
                }
                continue;
            }
            if (distance > leaveDist) {
                if (post(link, s, Life::Hide, s.epoch)) {
                    link.cancelState(key(id));
                    s.visible = false;
                    s.descDirty = false;
                    s.hasLastSent = false;
                }
                continue;
            }
            if (s.descDirty && reliableBudget > 0) {
                if (post(link, s, Life::Update, s.epoch)) {
                    s.descDirty = false;
                    ++updatesSent_;
                    --reliableBudget;
                }
            }
            if (s.next && timeDiff(now, s.next) < 0) continue;
            const bool isAmbient = s.priority == EntityPriority::Ambient;
            const bool driven =
                !isAmbient && s.desc.kind == Thing::Vehicle && ((s.frame.seats & 1) || s.frame.tractor);
            const Channel channel = driven ? Channel::Vehicle : distance <= 50.f ? Channel::Near : Channel::Far;
            float hz = driven ? pacer.hz(channel)
                              : std::max(pacer.hz(Channel::Far), Pacer::rateFor(distance) * pacer.scale());
            if (isAmbient) {
                // Distance-tiered ambient traffic cap lets up to 160 cars & peds fit comfortably in the UDP budget.
                const bool rolling = s.desc.kind == Thing::Vehicle && length(s.frame.vel) > 1.f;
                const float ambCap = rolling ? (distance <= 70.f ? 12.f : distance <= 130.f ? 8.f : 4.f)
                                             : (distance <= 45.f ? 12.f : distance <= 100.f ? 6.f : distance <= 155.f ? 3.f : 2.f);
                hz = std::min(hz, ambCap);
            }
            const auto period = static_cast<uint32_t>(std::lround(1000.f / std::max(hz, 1.f)));
            s.next = s.next && now - s.next < period ? s.next + period : now + period;
            const uint8_t curFlags = s.desc.kind == Thing::Vehicle ? s.frame.vehFlags : s.frame.pedFlags;
            const bool stationaryAmbient =
                isAmbient && s.hasLastSent && length(s.frame.vel) < 0.15f &&
                length(s.frame.pos - s.lastSentPos) < 0.08f && curFlags == s.lastSentFlags &&
                (s.desc.kind != Thing::Vehicle || s.frame.seats == s.lastSentSeats);
            const uint32_t keepaliveMs = stationaryAmbient ? 2000u : 1000u;
            if (stationaryAmbient && now - s.lastFull < keepaliveMs) continue;
            // Ignore the timestamp when comparing quantized values. Refresh even a parked car after loss.
            EntityMessage m{Life::Create, s.epoch, s.desc, s.frame};
            m.frame.timeMs = 0;
            auto signature = entityPacket(m, false);
            if (signature == s.last && now - s.lastFull < keepaliveMs) continue;
            s.last = std::move(signature);
            s.lastFull = now;
            s.hasLastSent = true;
            s.lastSentPos = s.frame.pos;
            s.lastSentSeats = s.frame.seats;
            s.lastSentFlags = curFlags;
            // The time the position was read, not the time it is sent: traffic is read less often than it is sent, and a
            // later time puts a moving car metres behind where it was.
            const int32_t age = timeDiff(now, s.frame.timeMs);
            m.frame.timeMs = s.frame.timeMs && age >= 0 && age <= 500 ? s.frame.timeMs : now;
            link.send(entityPacket(m, false), priorityOf(channel), key(id));
        }
    }
}

std::vector<NetId> EntitySync::visibleRemoteIds() const {
    std::vector<NetId> out;
    for (const auto& [id, s] : items_) {
        if (!s.mine && s.visible) out.push_back(id);
    }
    return out;
}

std::vector<NetId> EntitySync::visibleOwnedIds() const {
    std::vector<NetId> out;
    for (const auto& [id, s] : items_) {
        if (s.mine && s.visible) out.push_back(id);
    }
    return out;
}

uint16_t EntitySync::resyncOwnedForPeer(Link& link, const std::vector<NetId>& peerKnownRemoteIds) {
    uint16_t resent = 0;
    for (auto& [id, s] : items_) {
        if (!s.mine || !s.visible) continue;
        const bool peerHas =
            std::find(peerKnownRemoteIds.begin(), peerKnownRemoteIds.end(), id) != peerKnownRemoteIds.end();
        if (!peerHas) {
            if (post(link, s, Life::Create, s.epoch)) {
                s.last.clear();
                s.next = 0;
                ++resent;
            }
        } else {
            s.descDirty = true;
            s.last.clear();
            s.next = 0;
            ++resent;
        }
    }
    return resent;
}

uint16_t EntitySync::pruneOrphanRemotes(const std::vector<NetId>& peerOwnedVisibleIds) {
    uint16_t pruned = 0;
    for (auto it = items_.begin(); it != items_.end();) {
        const auto& s = it->second;
        if (!s.mine && !s.asking && !s.confirming) {
            const bool peerOwns =
                std::find(peerOwnedVisibleIds.begin(), peerOwnedVisibleIds.end(), it->first) !=
                peerOwnedVisibleIds.end();
            if (!peerOwns) {
                it = items_.erase(it);
                ++pruned;
                continue;
            }
        }
        ++it;
    }
    return pruned;
}

Census EntitySync::census() const {
    Census c;
    uint64_t hash = 14695981039346656037ull;
    for (const auto& [id, s] : items_) {
        if (!s.visible) continue;
        ++c.count;
        Writer w;
        w.u16(id);
        w.u32(s.epoch);
        w.u8(s.mine == host_);  // absolute owner (host), independent of viewpoint
        w.u64(descriptionDigest(s.desc));
        for (auto b : w.bytes()) hash = (hash ^ b) * 1099511628211ull;
    }
    c.hash = c.count ? hash : 0;
    return c;
}

EntityStats EntitySync::stats() const {
    EntityStats st;
    for (const auto& [id, s] : items_) {
        ++st.total;
        if (s.visible) ++st.visible;
        else ++st.hidden;
        if (s.mine) ++st.mine;
        else ++st.remote;
        switch (s.desc.kind) {
        case Thing::Vehicle: ++st.vehicles; break;
        case Thing::Ped:
            ++st.peds;
            if (s.desc.flags & kDescAnimal) ++st.animals;
            break;
        case Thing::Object: ++st.objects; break;
        case Thing::Pickup: ++st.pickups; break;
        }
        if (s.pinned || (s.desc.flags & kDescMission)) ++st.missions;
        if (s.priority == EntityPriority::Ambient) ++st.ambient;
        if (s.desc.flags & (kDescHasVehicleMods | kDescHasPedKits)) ++st.withAppearance;
    }
    st.handoffsGiven = handoffsGiven_;
    st.handoffsReceived = handoffsReceived_;
    st.handoffsDenied = handoffsDenied_;
    st.updatesSent = updatesSent_;
    st.updatesReceived = updatesReceived_;
    st.evictions = evictions_;
    st.censusHash = census().hash;
    return st;
}

}  // namespace luzlink
