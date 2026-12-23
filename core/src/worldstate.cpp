#include "luzlink/worldstate.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "luzlink/wire.h"

namespace luzlink {
namespace {

bool finitePos(Vec3 p) {
    return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z) && std::fabs(p.x) <= kWorldLimit &&
           std::fabs(p.y) <= kWorldLimit && std::fabs(p.z) <= kWorldLimit;
}

int32_t qPos(float v) {
    const float c = std::clamp(v, -kWorldLimit, kWorldLimit);
    return static_cast<int32_t>(std::lround(c / kPosStep));
}
float uPos(int32_t q) { return static_cast<float>(q) * kPosStep; }

void fnvMix(uint64_t& h, const void* ptr, size_t len) {
    const auto* p = static_cast<const uint8_t*>(ptr);
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
}

bool setLess(const InteriorSetEntry& a, const InteriorSetEntry& b) {
    const auto ka = makeInteriorSetKey(a.anchorPos, a.setHash);
    const auto kb = makeInteriorSetKey(b.anchorPos, b.setHash);
    if (ka != kb) return ka < kb;
    return a.active < b.active;
}

}  // namespace

InteriorSetKey makeInteriorSetKey(Vec3 anchorPos, uint32_t setHash) {
    // 1-metre bucket avoids jitter when the host walks slightly within the same interior room.
    InteriorSetKey k{};
    k.ax = finitePos(anchorPos) ? static_cast<int32_t>(std::lround(anchorPos.x)) : 0;
    k.ay = finitePos(anchorPos) ? static_cast<int32_t>(std::lround(anchorPos.y)) : 0;
    k.az = finitePos(anchorPos) ? static_cast<int32_t>(std::lround(anchorPos.z)) : 0;
    k.setHash = setHash;
    return k;
}

void sanitizeWorldStateEvent(WorldStateEvent& e) {
    e.ipls.erase(std::remove_if(e.ipls.begin(), e.ipls.end(), [](const IplEntry& x) { return x.hash == 0; }),
                 e.ipls.end());
    std::sort(e.ipls.begin(), e.ipls.end(), [](const IplEntry& a, const IplEntry& b) {
        if (a.hash != b.hash) return a.hash < b.hash;
        return a.active > b.active;
    });
    e.ipls.erase(std::unique(e.ipls.begin(), e.ipls.end(),
                             [](const IplEntry& a, const IplEntry& b) { return a.hash == b.hash; }),
                 e.ipls.end());
    if (e.ipls.size() > kMaxSyncedIpls) e.ipls.resize(kMaxSyncedIpls);

    e.interiorSets.erase(std::remove_if(e.interiorSets.begin(), e.interiorSets.end(),
                                        [](const InteriorSetEntry& x) {
                                            return x.setHash == 0 || !finitePos(x.anchorPos);
                                        }),
                         e.interiorSets.end());
    std::sort(e.interiorSets.begin(), e.interiorSets.end(), setLess);
    e.interiorSets.erase(
        std::unique(e.interiorSets.begin(), e.interiorSets.end(),
                    [](const InteriorSetEntry& a, const InteriorSetEntry& b) {
                        return makeInteriorSetKey(a.anchorPos, a.setHash) == makeInteriorSetKey(b.anchorPos, b.setHash);
                    }),
        e.interiorSets.end());
    if (e.interiorSets.size() > kMaxSyncedInteriorSets) e.interiorSets.resize(kMaxSyncedInteriorSets);
}

std::vector<uint8_t> encodeEvent(const WorldStateEvent& raw) {
    WorldStateEvent e = raw;
    sanitizeWorldStateEvent(e);
    Writer w;
    w.u8(static_cast<uint8_t>(Msg::Event));
    w.u8(static_cast<uint8_t>(Ev::WorldState));
    w.u8(static_cast<uint8_t>(e.action));
    w.u32(e.epoch);
    w.u32(e.seq);
    w.u64(e.storyDigest);
    if (e.action == WorldStateAction::AckRequest) {
        return w.bytes();
    }
    w.u8(static_cast<uint8_t>(e.ipls.size()));
    for (const auto& ipl : e.ipls) {
        w.u64(ipl.hash);
        w.u8(ipl.active ? 1u : 0u);
    }
    w.u8(static_cast<uint8_t>(e.interiorSets.size()));
    for (const auto& s : e.interiorSets) {
        w.i32(qPos(s.anchorPos.x));
        w.i32(qPos(s.anchorPos.y));
        w.i32(qPos(s.anchorPos.z));
        w.u32(s.setHash);
        w.u8(s.active ? 1u : 0u);
    }
    return w.bytes();
}

bool decodeEvent(const std::vector<uint8_t>& message, WorldStateEvent& out) {
    if (eventKind(message) != static_cast<uint8_t>(Ev::WorldState)) return false;
    if (message.size() < 19) return false;
    Reader r(message.data() + 2, message.size() - 2);
    const uint8_t rawAct = r.u8();
    if (rawAct < static_cast<uint8_t>(WorldStateAction::Snapshot) ||
        rawAct > static_cast<uint8_t>(WorldStateAction::AckRequest)) {
        return false;
    }
    WorldStateEvent e{};
    e.action = static_cast<WorldStateAction>(rawAct);
    e.epoch = r.u32();
    e.seq = r.u32();
    e.storyDigest = r.u64();
    if (!r.ok()) return false;

    if (e.action == WorldStateAction::AckRequest) {
        if (!r.atEnd()) return false;
        out = std::move(e);
        return true;
    }

    if (e.epoch == 0) return false;

    const uint8_t iplCount = r.u8();
    if (!r.ok() || iplCount > kMaxSyncedIpls) return false;
    e.ipls.reserve(iplCount);
    for (uint8_t i = 0; i < iplCount; ++i) {
        IplEntry item{};
        item.hash = r.u64();
        const uint8_t act = r.u8();
        if (!r.ok() || item.hash == 0 || act > 1u) return false;
        item.active = (act == 1u);
        e.ipls.push_back(item);
    }

    const uint8_t setCount = r.u8();
    if (!r.ok() || setCount > kMaxSyncedInteriorSets) return false;
    e.interiorSets.reserve(setCount);
    for (uint8_t i = 0; i < setCount; ++i) {
        InteriorSetEntry item{};
        item.anchorPos.x = uPos(r.i32());
        item.anchorPos.y = uPos(r.i32());
        item.anchorPos.z = uPos(r.i32());
        item.setHash = r.u32();
        const uint8_t act = r.u8();
        if (!r.ok() || item.setHash == 0 || act > 1u || !finitePos(item.anchorPos)) return false;
        item.active = (act == 1u);
        e.interiorSets.push_back(item);
    }

    if (!r.ok() || !r.atEnd()) return false;
    sanitizeWorldStateEvent(e);
    out = std::move(e);
    return true;
}

void WorldStateSync::configure(const WorldStateConfig& cfg) { cfg_ = cfg; }

WorldStateApplyOps WorldStateSync::reset(bool host) {
    WorldStateApplyOps restore;
    if (!host_ && cfg_.restoreOnLeave) {
        restore = buildRestoreOps();
    }
    host_ = host;
    epoch_ = host ? 1u : 0u;
    seq_ = 0;
    haveSnapshot_ = false;
    ipls_.clear();
    sets_.clear();
    guestIplBaseline_.clear();
    guestSetBaseline_.clear();
    hostStoryDigest_ = 0;
    localStoryDigest_ = 0;
    snapshotsSent_ = 0;
    diffsSent_ = 0;
    snapshotsRecv_ = 0;
    diffsRecv_ = 0;
    opsApplied_ = 0;
    opsRestored_ = static_cast<uint32_t>(restore.requestIpls.size() + restore.removeIpls.size() +
                                         restore.activateSets.size() + restore.deactivateSets.size());
    return restore;
}

bool WorldStateSync::updateHost(const std::vector<IplEntry>& observedIpls,
                                const std::vector<InteriorSetEntry>& observedSets, uint64_t storyDigest,
                                bool forceSnapshot, WorldStateEvent& outEvent) {
    outEvent = {};
    if (!host_ || !cfg_.enabled) return false;
    if (epoch_ == 0) epoch_ = 1;

    std::map<uint64_t, bool> nextIpls;
    if (cfg_.syncIpls) {
        for (const auto& entry : observedIpls) {
            if (entry.hash == 0) continue;
            if (nextIpls.size() >= kMaxSyncedIpls && nextIpls.find(entry.hash) == nextIpls.end()) continue;
            nextIpls[entry.hash] = entry.active;
        }
    }

    std::map<InteriorSetKey, InteriorSetEntry> nextSets;
    if (cfg_.syncInteriors) {
        for (const auto& entry : observedSets) {
            if (entry.setHash == 0 || !finitePos(entry.anchorPos)) continue;
            const auto k = makeInteriorSetKey(entry.anchorPos, entry.setHash);
            if (nextSets.size() >= kMaxSyncedInteriorSets && nextSets.find(k) == nextSets.end()) continue;
            nextSets[k] = entry;
        }
    }

    if (!haveSnapshot_ || forceSnapshot) {
        ipls_ = std::move(nextIpls);
        sets_ = std::move(nextSets);
        hostStoryDigest_ = storyDigest;
        haveSnapshot_ = true;
        if (forceSnapshot && seq_ > 0) {
            ++epoch_;
            if (epoch_ == 0) epoch_ = 1;
            seq_ = 0;
        }
        return buildHostSnapshot(outEvent);
    }

    WorldStateEvent diff{};
    diff.action = WorldStateAction::Diff;
    diff.epoch = epoch_;
    diff.storyDigest = storyDigest;

    // Added or changed IPLs:
    for (const auto& [h, active] : nextIpls) {
        const auto it = ipls_.find(h);
        if (it == ipls_.end() || it->second != active) {
            diff.ipls.push_back(IplEntry{h, active});
        }
    }
    // Previously active IPLs no longer present -> removed:
    for (const auto& [h, wasActive] : ipls_) {
        if (wasActive && nextIpls.find(h) == nextIpls.end()) {
            diff.ipls.push_back(IplEntry{h, false});
        }
    }

    // Added or changed Interior EntitySets:
    for (const auto& [k, entry] : nextSets) {
        const auto it = sets_.find(k);
        if (it == sets_.end() || it->second.active != entry.active) {
            diff.interiorSets.push_back(entry);
        }
    }
    // Previously active sets no longer present -> deactivated:
    for (const auto& [k, prev] : sets_) {
        if (prev.active && nextSets.find(k) == nextSets.end()) {
            InteriorSetEntry off = prev;
            off.active = false;
            diff.interiorSets.push_back(off);
        }
    }

    const bool digestChanged = (storyDigest != hostStoryDigest_);
    if (diff.ipls.empty() && diff.interiorSets.empty() && !digestChanged) {
        return false;
    }

    ipls_ = std::move(nextIpls);
    sets_ = std::move(nextSets);
    hostStoryDigest_ = storyDigest;

    diff.seq = ++seq_;
    sanitizeWorldStateEvent(diff);
    ++diffsSent_;
    outEvent = std::move(diff);
    return true;
}

bool WorldStateSync::buildHostSnapshot(WorldStateEvent& outEvent) {
    outEvent = {};
    if (!host_ || !cfg_.enabled) return false;
    if (epoch_ == 0) epoch_ = 1;

    WorldStateEvent snap{};
    snap.action = WorldStateAction::Snapshot;
    snap.epoch = epoch_;
    snap.seq = ++seq_;
    snap.storyDigest = hostStoryDigest_;
    for (const auto& [h, active] : ipls_) {
        if (snap.ipls.size() >= kMaxSyncedIpls) break;
        snap.ipls.push_back(IplEntry{h, active});
    }
    for (const auto& [k, entry] : sets_) {
        if (snap.interiorSets.size() >= kMaxSyncedInteriorSets) break;
        snap.interiorSets.push_back(entry);
    }
    sanitizeWorldStateEvent(snap);
    ++snapshotsSent_;
    outEvent = std::move(snap);
    return true;
}

void WorldStateSync::setLocalStoryDigest(uint64_t digest) { localStoryDigest_ = digest; }

void WorldStateSync::recordGuestIplBaseline(uint64_t hash, bool wasActive) {
    if (host_ || hash == 0) return;
    guestIplBaseline_.try_emplace(hash, wasActive);  // first-write wins!
}

void WorldStateSync::recordGuestSetBaseline(const InteriorSetEntry& entry, bool wasActive) {
    if (host_ || entry.setHash == 0 || !finitePos(entry.anchorPos)) return;
    InteriorSetEntry base = entry;
    base.active = wasActive;
    guestSetBaseline_.try_emplace(makeInteriorSetKey(entry.anchorPos, entry.setHash), base);
}

namespace {
// The host names a room by where it stood in it. Walking on gives the same furniture a new name and takes back the old
// one: "off" came last, and the guest's room was empty. Off counts only when no other name for it, nearby, is still on.
void dropRenamedSets(const std::map<InteriorSetKey, InteriorSetEntry>& sets, std::vector<InteriorSetEntry>& off) {
    std::erase_if(off, [&](const InteriorSetEntry& o) {
        return std::any_of(sets.begin(), sets.end(), [&](const auto& it) {
            return it.second.active && it.second.setHash == o.setHash && length(it.second.anchorPos - o.anchorPos) < 80.f;
        });
    });
}
}  // namespace

bool WorldStateSync::onRemoteEvent(const WorldStateEvent& ev, WorldStateApplyOps& outOps) {
    outOps = {};
    if (host_ || !cfg_.enabled) return false;
    if (ev.action == WorldStateAction::AckRequest) return false;
    if (ev.epoch == 0) return false;

    if (ev.action == WorldStateAction::Snapshot) {
        if (haveSnapshot_ && ev.epoch < epoch_) return false;
        if (haveSnapshot_ && ev.epoch == epoch_ && ev.seq <= seq_) return false;

        // Anything previously active in our host-mirrored table that disappeared in the fresh snapshot is deactivated.
        std::map<uint64_t, bool> nextIpls;
        if (cfg_.syncIpls) {
            for (const auto& item : ev.ipls) {
                nextIpls[item.hash] = item.active;
                if (item.active)
                    outOps.requestIpls.push_back(item.hash);
                else
                    outOps.removeIpls.push_back(item.hash);
            }
            for (const auto& [h, wasActive] : ipls_) {
                if (wasActive && nextIpls.find(h) == nextIpls.end()) {
                    outOps.removeIpls.push_back(h);
                }
            }
        }

        std::map<InteriorSetKey, InteriorSetEntry> nextSets;
        if (cfg_.syncInteriors) {
            for (const auto& item : ev.interiorSets) {
                const auto k = makeInteriorSetKey(item.anchorPos, item.setHash);
                nextSets[k] = item;
                if (item.active)
                    outOps.activateSets.push_back(item);
                else
                    outOps.deactivateSets.push_back(item);
            }
            for (const auto& [k, prev] : sets_) {
                if (prev.active && nextSets.find(k) == nextSets.end()) {
                    InteriorSetEntry off = prev;
                    off.active = false;
                    outOps.deactivateSets.push_back(off);
                }
            }
        }

        dropRenamedSets(nextSets, outOps.deactivateSets);
        ipls_ = std::move(nextIpls);
        sets_ = std::move(nextSets);
        epoch_ = ev.epoch;
        seq_ = ev.seq;
        hostStoryDigest_ = ev.storyDigest;
        haveSnapshot_ = true;
        ++snapshotsRecv_;
        opsApplied_ += static_cast<uint32_t>(outOps.requestIpls.size() + outOps.removeIpls.size() +
                                             outOps.activateSets.size() + outOps.deactivateSets.size());
        return true;
    }

    // WorldStateAction::Diff
    if (!haveSnapshot_ || ev.epoch != epoch_ || ev.seq <= seq_) return false;

    if (cfg_.syncIpls) {
        for (const auto& item : ev.ipls) {
            const auto it = ipls_.find(item.hash);
            if (it == ipls_.end() || it->second != item.active) {
                if (item.active)
                    outOps.requestIpls.push_back(item.hash);
                else
                    outOps.removeIpls.push_back(item.hash);
            }
            ipls_[item.hash] = item.active;
        }
    }
    if (cfg_.syncInteriors) {
        for (const auto& item : ev.interiorSets) {
            const auto k = makeInteriorSetKey(item.anchorPos, item.setHash);
            const auto it = sets_.find(k);
            if (it == sets_.end() || it->second.active != item.active) {
                if (item.active)
                    outOps.activateSets.push_back(item);
                else
                    outOps.deactivateSets.push_back(item);
            }
            sets_[k] = item;
        }
    }

    dropRenamedSets(sets_, outOps.deactivateSets);
    seq_ = ev.seq;
    hostStoryDigest_ = ev.storyDigest;
    ++diffsRecv_;
    opsApplied_ += static_cast<uint32_t>(outOps.requestIpls.size() + outOps.removeIpls.size() +
                                         outOps.activateSets.size() + outOps.deactivateSets.size());
    return true;
}

WorldStateApplyOps WorldStateSync::buildRestoreOps() {
    WorldStateApplyOps ops;
    if (host_) return ops;
    for (const auto& [h, wasActive] : guestIplBaseline_) {
        if (wasActive)
            ops.requestIpls.push_back(h);
        else
            ops.removeIpls.push_back(h);
    }
    for (const auto& [k, base] : guestSetBaseline_) {
        if (base.active)
            ops.activateSets.push_back(base);
        else
            ops.deactivateSets.push_back(base);
    }
    guestIplBaseline_.clear();
    guestSetBaseline_.clear();
    return ops;
}

WorldStateEvent WorldStateSync::makeResyncRequest() const {
    WorldStateEvent e{};
    e.action = WorldStateAction::AckRequest;
    e.epoch = epoch_;
    e.seq = seq_;
    e.storyDigest = localStoryDigest_;
    return e;
}

uint64_t WorldStateSync::worldDigest() const {
    if (ipls_.empty() && sets_.empty() && hostStoryDigest_ == 0) return 0;
    uint64_t h = 14695981039346656037ull;
    fnvMix(h, &hostStoryDigest_, sizeof(hostStoryDigest_));
    for (const auto& [hash, active] : ipls_) {
        if (!active) continue;
        fnvMix(h, &hash, sizeof(hash));
    }
    for (const auto& [k, entry] : sets_) {
        if (!entry.active) continue;
        fnvMix(h, &k.ax, sizeof(k.ax));
        fnvMix(h, &k.ay, sizeof(k.ay));
        fnvMix(h, &k.az, sizeof(k.az));
        fnvMix(h, &k.setHash, sizeof(k.setHash));
    }
    return h;
}

WorldStateStats WorldStateSync::stats() const {
    WorldStateStats st{};
    st.host = host_;
    st.epoch = epoch_;
    st.seq = seq_;
    st.trackedIpls = static_cast<uint16_t>(ipls_.size());
    for (const auto& [h, active] : ipls_) {
        if (active) ++st.activeIpls;
    }
    st.trackedSets = static_cast<uint16_t>(sets_.size());
    for (const auto& [k, entry] : sets_) {
        if (entry.active) ++st.activeSets;
    }
    st.guestOverridesIpl = static_cast<uint16_t>(guestIplBaseline_.size());
    st.guestOverridesSet = static_cast<uint16_t>(guestSetBaseline_.size());
    st.snapshotsSent = snapshotsSent_;
    st.diffsSent = diffsSent_;
    st.snapshotsRecv = snapshotsRecv_;
    st.diffsRecv = diffsRecv_;
    st.opsApplied = opsApplied_;
    st.opsRestored = opsRestored_;
    st.hostStoryDigest = hostStoryDigest_;
    st.localStoryDigest = localStoryDigest_;
    st.worldDigest = worldDigest();
    st.storyMismatch = (hostStoryDigest_ != 0 && localStoryDigest_ != 0 && hostStoryDigest_ != localStoryDigest_);
    return st;
}

void IplSliceAccumulator::reset(uint32_t totalGroups) {
    staging_.clear();
    totalGroups_ = totalGroups <= IplSliceConfig::kMaxGroups ? totalGroups : 0u;
    cursor_ = 0;
    active_ = totalGroups_ > 0;
}

bool IplSliceAccumulator::stepRawGroups(const uint8_t* rawGroups, uint32_t groupCount, size_t maxEntries,
                                        std::vector<IplEntry>& outEntries) {
    if (!active_ || cursor_ >= totalGroups_) return false;
    const uint32_t remaining = totalGroups_ - cursor_;
    const uint32_t takeGroups = std::min<uint32_t>(groupCount, std::min<uint32_t>(remaining, IplSliceConfig::kGroupsPerSlice));
    if (takeGroups > 0 && !rawGroups) {
        reset(0);
        return false;
    }
    for (uint32_t g = 0; g < takeGroups; ++g) {
        const uint8_t* grp = rawGroups + static_cast<size_t>(g) * IplSliceConfig::kGroupStride;
        for (uint32_t i = 0; i < 16u; ++i) {
            if ((grp[i] & 0x80u) != 0u) continue;
            const uint8_t* slot = grp + 0x10u + static_cast<size_t>(i) * 0x20u;
            uint64_t hash = 0;
            std::memcpy(&hash, slot, sizeof(hash));
            if (hash == 0) continue;
            const uint8_t state = slot[0x18];
            if (staging_.size() < maxEntries) {
                staging_.push_back(IplEntry{hash, state != 3u});
            }
        }
    }
    cursor_ += takeGroups;
    if (cursor_ < totalGroups_) return false;
    outEntries.swap(staging_);
    reset(0);
    return true;
}

}  // namespace luzlink
