#include "worldstate.h"
#include "safe_ecs.h"
#include "storycoop.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace luzlink::game {
namespace {

constexpr uint32_t kBuild1021 = 1794606036u;

// Verified GTA VI 1.0.2.1 native IDs (docs/research/weltzustand.md).
// CRITICAL ABI: all 3 IPL natives take FULL 64-bit hashes via lh::invoke(..., uint64_t)!
constexpr uint64_t kIsIplActiveHash = 0xEF42C48328864646ull;
constexpr uint64_t kRequestIplHash = 0x85651925A68983A5ull;
constexpr uint64_t kRemoveIplHash = 0x4BFEB469A5C1A308ull;
constexpr uint64_t kGetInteriorFromEntity = 0xA89B909E4BE89767ull;
constexpr uint64_t kGetInteriorAtCoords = 0xA3B96F8F322C9361ull;
constexpr uint64_t kIsInteriorEntitySetActive = 0xEDA0A7BDCD7EF35Dull;
constexpr uint64_t kActivateInteriorEntitySet = 0xEE3128C6E8B2F554ull;
constexpr uint64_t kDeactivateInteriorEntitySet = 0xF85AE000CC47E5D3ull;

// Verified build 1794606036 engine RVAs for identical SEH direct fallbacks (hot-reload safe).
constexpr uint64_t kRvaIplNumGroups = 0x9DF7928ull;
constexpr uint64_t kRvaIplGroupsPtr = 0x9DF7930ull;
constexpr uint64_t kRvaInteriorPoolPtr = 0x9E576C8ull;

using GetActiveIplsFn = int (*)(LhIplEntry*, int);
using GetInteriorSetsFn = int (*)(int, uint32_t*, int);
using FlowRunFn = int (*)(const char*, char*, int);

struct WorldStateBridge {
    bool resolved = false;
    GetActiveIplsFn getActiveIpls = nullptr;
    GetInteriorSetsFn getInteriorSets = nullptr;
    FlowRunFn flowRun = nullptr;
};

WorldStateBridge& bridge() {
    static WorldStateBridge b;
    if (!b.resolved) {
        b.resolved = true;
        if (HMODULE h = GetModuleHandleW(L"LuzHook.dll")) {
            b.getActiveIpls = reinterpret_cast<GetActiveIplsFn>(GetProcAddress(h, "getActiveIpls"));
            b.getInteriorSets = reinterpret_cast<GetInteriorSetsFn>(GetProcAddress(h, "getInteriorEntitySets"));
            b.flowRun = reinterpret_cast<FlowRunFn>(GetProcAddress(h, "flowRun"));
        }
    }
    return b;
}

// Identical SEH direct fallback for getInteriorEntitySets using shared ecs::safeRead.
int fallbackGetInteriorSets(int interiorId, uint32_t* outSets, int cap) {
    if (interiorId <= 0 || !ecs::buildSupported()) return -1;
    const uint64_t base = ecs::gameBaseAddr();
    uint64_t poolPtr = 0;
    if (!ecs::safeReadVal(base + kRvaInteriorPoolPtr, poolPtr) || !poolPtr) return -1;
    uint64_t poolData = 0, flagsPtr = 0;
    uint32_t poolStride = 0, poolMask = 0;
    if (!ecs::safeReadVal(poolPtr + 0x00, poolData) ||
        !ecs::safeReadVal(poolPtr + 0x08, poolStride) ||
        !ecs::safeReadVal(poolPtr + 0x28, flagsPtr) ||
        !ecs::safeReadVal(poolPtr + 0x30, poolMask))
        return -1;
    if (!poolData || !flagsPtr || poolStride < 0x110u || poolStride > 0x4000u) return -1;
    const uint32_t uid = static_cast<uint32_t>(interiorId);
    const uint32_t slot = uid >> 8;
    if (slot > 65535u) return -1;
    uint32_t flag = 0;
    if (!ecs::safeReadVal(flagsPtr + static_cast<uint64_t>(slot) * 4ull, flag)) return -1;
    if (((~flag) & poolMask) != 0u) return -1;
    if (((flag ^ (uid << 24)) & 0x7F000000u) != 0u) return -1;
    const uint64_t proxy = poolData + static_cast<uint64_t>(slot) * poolStride;
    uint32_t count = 0;
    uint64_t arrPtr = 0;
    if (!ecs::safeReadVal(proxy + 0xFC, count) || !ecs::safeReadVal(proxy + 0x100, arrPtr)) return -1;
    if (count == 0) return 0;
    if (count > 256u || !arrPtr) return -1;
    const uint32_t toRead = (outSets && cap > 0) ? std::min<uint32_t>(count, static_cast<uint32_t>(cap)) : 0u;
    for (uint32_t i = 0; i < toRead; ++i) {
        uint32_t setHash = 0;
        if (!ecs::safeReadVal(arrPtr + static_cast<uint64_t>(i) * 0x18ull, setHash))
            return static_cast<int>(i);
        outSets[i] = setHash;
    }
    return static_cast<int>(count);
}

int readIpls(LhIplEntry* out, int cap) {
    const auto& b = bridge();
    return b.getActiveIpls ? b.getActiveIpls(out, cap) : -1;
}

int readInteriorSets(int interiorId, uint32_t* outSets, int cap) {
    const auto& b = bridge();
    return b.getInteriorSets ? b.getInteriorSets(interiorId, outSets, cap)
                             : fallbackGetInteriorSets(interiorId, outSets, cap);
}

// 64-bit-safe native wrappers (never truncate 64-bit IPL hashes to 32-bit Hash!).
bool isIplActive64(uint64_t hash) {
    if (!hash || !nativeExists(kIsIplActiveHash)) return false;
    return lh::invoke<BOOL>(kIsIplActiveHash, hash) != FALSE;
}

void requestIpl64(uint64_t hash) {
    if (!hash || !nativeExists(kRequestIplHash)) return;
    lh::invoke<void>(kRequestIplHash, hash);
}

void removeIpl64(uint64_t hash) {
    if (!hash || !nativeExists(kRemoveIplHash)) return;
    lh::invoke<void>(kRemoveIplHash, hash);
}

int iniInt(const std::wstring& ini, const wchar_t* key, int def) {
    return static_cast<int>(GetPrivateProfileIntW(L"world", key, def, ini.c_str()));
}

void writeIniBool(const std::wstring& ini, const wchar_t* key, bool on) {
    if (!ini.empty()) WritePrivateProfileStringW(L"world", key, on ? L"1" : L"0", ini.c_str());
}

void parseExtraIplCatalog(const std::wstring& iniPath, std::vector<uint64_t>& out) {
    out.clear();
    if (iniPath.empty()) return;
    wchar_t buf[1024] = {};
    GetPrivateProfileStringW(L"world", L"world_extra_ipls", L"", buf, static_cast<DWORD>(std::size(buf)),
                             iniPath.c_str());
    const wchar_t* p = buf;
    while (*p) {
        while (*p == L' ' || *p == L',' || *p == L';' || *p == L'\t') ++p;
        if (!*p) break;
        wchar_t* end = nullptr;
        const unsigned long long val = std::wcstoull(p, &end, 0);
        if (end == p) {
            while (*p && *p != L',' && *p != L';') ++p;
            continue;
        }
        if (val != 0 && out.size() < kMaxSyncedIpls) out.push_back(static_cast<uint64_t>(val));
        p = end;
    }
}

bool exists(Entity e) { return e.valid() && ENTITY::DOES_ENTITY_EXIST(e) != FALSE; }
Vec3 posOf(Entity e) { return fromGame(ENTITY::GET_ENTITY_COORDS(e, FALSE)); }

int resolveInteriorForAnchor(Vec3 anchorPos) {
    int iid = 0;
    if (nativeExists(kGetInteriorAtCoords)) iid = INTERIOR::GET_INTERIOR_AT_COORDS(toGame(anchorPos));
    if (iid <= 0 && nativeExists(kGetInteriorFromEntity)) {
        const auto& lf = localFrame();
        const Entity me = lf.valid ? lf.me : PLAYER::PLAYER_PED_ID();
        const bool ok = lf.valid ? lf.meValid : exists(me);
        if (ok && length((lf.valid ? lf.myPos : posOf(me)) - anchorPos) <= 15.f) {
            iid = INTERIOR::GET_INTERIOR_FROM_ENTITY(me);
        }
    }
    return iid;
}

}  // namespace

void WorldStateController::load(const std::wstring& iniPath) {
    WorldStateConfig cfg{};
    cfg.enabled = iniInt(iniPath, L"world_state", 1) != 0;
    cfg.syncIpls = iniInt(iniPath, L"world_ipls", 1) != 0;
    cfg.syncInteriors = iniInt(iniPath, L"world_interiors", 1) != 0;
    cfg.restoreOnLeave = true;
    cfg.probe = iniInt(iniPath, L"world_state_probe", 0) != 0;
    sync_.configure(cfg);
    sync_.reset(true);
    parseExtraIplCatalog(iniPath, extraIplCatalog_);

    const auto& b = bridge();
    char line[224];
    std::snprintf(line, sizeof(line),
                  "LuzLink: worldstate (S3.9): enabled=%d ipls=%d interiors=%d extra_ipls=%zu probe=%d bridge=%s",
                  cfg.enabled ? 1 : 0, cfg.syncIpls ? 1 : 0, cfg.syncInteriors ? 1 : 0, extraIplCatalog_.size(),
                  cfg.probe ? 1 : 0, (b.getActiveIpls && b.getInteriorSets) ? "LuzHook-SDK" : "direct-fallback");
    logLine(line);
}

void WorldStateController::setEnabled(bool on, const std::wstring& iniPath) {
    WorldStateConfig cfg = sync_.config();
    cfg.enabled = on;
    sync_.configure(cfg);
    writeIniBool(iniPath, L"world_state", on);
}

uint64_t WorldStateController::computeLocalFlowDigest() const {
    return StoryCoopController::snapshotFlowDigestOnce();
}

void WorldStateController::captureStoryDigest() {
    const uint64_t d = computeLocalFlowDigest();
    if (d != 0) sync_.setLocalStoryDigest(d);
}

void WorldStateController::applyOps(const WorldStateApplyOps& ops, bool recordBaseline) {
    for (uint64_t h : ops.requestIpls) {
        if (recordBaseline && !sync_.hasGuestIplBaseline(h)) {
            sync_.recordGuestIplBaseline(h, isIplActive64(h));
        }
        requestIpl64(h);
    }
    for (uint64_t h : ops.removeIpls) {
        if (recordBaseline && !sync_.hasGuestIplBaseline(h)) {
            sync_.recordGuestIplBaseline(h, isIplActive64(h));
        }
        removeIpl64(h);
    }
    auto applySet = [&](const InteriorSetEntry& s, bool enable) {
        const int iid = resolveInteriorForAnchor(s.anchorPos);
        if (iid <= 0) {
            if (recordBaseline && pendingGuestSets_.size() < kMaxSyncedInteriorSets) {
                InteriorSetEntry pend = s;
                pend.active = enable;
                // Replace any previous pending entry with the same key.
                const auto k = makeInteriorSetKey(pend.anchorPos, pend.setHash);
                auto it = std::find_if(pendingGuestSets_.begin(), pendingGuestSets_.end(), [&](const InteriorSetEntry& x) {
                    return makeInteriorSetKey(x.anchorPos, x.setHash) == k;
                });
                if (it != pendingGuestSets_.end())
                    *it = pend;
                else
                    pendingGuestSets_.push_back(pend);
            }
            return;
        }
        if (recordBaseline && !sync_.hasGuestSetBaseline(s.anchorPos, s.setHash)) {
            const bool wasActive =
                nativeExists(kIsInteriorEntitySetActive) &&
                INTERIOR::IS_INTERIOR_ENTITY_SET_ACTIVE(iid, static_cast<int>(s.setHash)) != FALSE;
            sync_.recordGuestSetBaseline(s, wasActive);
        }
        if (enable) {
            if (nativeExists(kActivateInteriorEntitySet))
                INTERIOR::ACTIVATE_INTERIOR_ENTITY_SET(iid, static_cast<int>(s.setHash), 0, TRUE);
        } else {
            if (nativeExists(kDeactivateInteriorEntitySet))
                INTERIOR::DEACTIVATE_INTERIOR_ENTITY_SET(iid, static_cast<int>(s.setHash), TRUE);
        }
    };
    if (recordBaseline && !(ops.activateSets.empty() && ops.deactivateSets.empty()) && interiorLogs_ < 40 && ++interiorLogs_) {
        char line[128];
        std::snprintf(line, sizeof(line), "LuzLink: interior furniture from the partner: %zu on, %zu off",
                      ops.activateSets.size(), ops.deactivateSets.size());
        shareLog(line);
    }
    for (const auto& s : ops.activateSets) applySet(s, true);
    for (const auto& s : ops.deactivateSets) applySet(s, false);
}

void WorldStateController::reset(bool host) {
    const WorldStateApplyOps restore = sync_.reset(host);
    if (!restore.empty()) {
        applyOps(restore, false);
        if (sync_.config().probe) {
            char line[160];
            std::snprintf(line, sizeof(line),
                          "LuzLink: worldstate (S3.9): restored guest baseline (%zu IPLs, %zu interior sets)",
                          restore.requestIpls.size() + restore.removeIpls.size(),
                          restore.activateSets.size() + restore.deactivateSets.size());
            logLine(line);
        }
    }
    host_ = host;
    needInitialSnapshot_ = host;
    mismatchNotified_ = false;
    nextScanMs_ = 0;
    nextRetrySetsMs_ = 0;
    iplSlice_.reset(0);
    iplTableGroups_ = 0;
    iplTablePtr_ = 0;
    lastObservedIpls_.clear();
    hostInteriors_.clear();
    pendingGuestSets_.clear();
}

void WorldStateController::onConnected(bool host, uint32_t /*now*/) {
    host_ = host;
    needInitialSnapshot_ = host;
    nextScanMs_ = 0;
    iplSlice_.reset(0);
    iplTableGroups_ = 0;
    iplTablePtr_ = 0;
    lastObservedIpls_.clear();
    captureStoryDigest();
}

bool WorldStateController::onEvent(const WorldStateEvent& ev, Link& link, uint32_t /*now*/,
                                   bool* outStoryMismatchNotice) {
    if (outStoryMismatchNotice) *outStoryMismatchNotice = false;
    if (!sync_.config().enabled) return false;

    if (host_) {
        if (ev.action == WorldStateAction::AckRequest) {
            WorldStateEvent snap{};
            if (sync_.buildHostSnapshot(snap)) link.post(encodeEvent(snap));
            return true;
        }
        return false;
    }

    WorldStateApplyOps ops{};
    if (!sync_.onRemoteEvent(ev, ops)) return false;
    applyOps(ops, true);

    const auto st = sync_.stats();
    if (st.storyMismatch && !mismatchNotified_) {
        mismatchNotified_ = true;
        if (outStoryMismatchNotice) *outStoryMismatchNotice = true;
    }
    if (sync_.config().probe) {
        char line[192];
        std::snprintf(line, sizeof(line),
                      "LuzLink: worldstate (S3.9): guest applied %s ep=%u seq=%u (+%zu/-%zu IPLs, +%zu/-%zu sets, "
                      "mismatch=%d)",
                      ev.action == WorldStateAction::Snapshot ? "Snapshot" : "Diff", ev.epoch, ev.seq,
                      ops.requestIpls.size(), ops.removeIpls.size(), ops.activateSets.size(),
                      ops.deactivateSets.size(), st.storyMismatch ? 1 : 0);
        logLine(line);
    }
    return true;
}

void WorldStateController::tick(Link& link, uint32_t now, bool suspended) {
    if (!sync_.config().enabled || suspended || link.state() != Link::State::Connected) return;

    const auto& lf = localFrame();
    const Entity me = lf.valid ? lf.me : PLAYER::PLAYER_PED_ID();
    if (!(lf.valid ? lf.meValid : exists(me))) return;
    const Vec3 here = lf.valid ? lf.myPos : posOf(me);

    if (host_) {
        bool iplScanCompleted = false;
        bool iplScanUsedSliced = false;

        if (sync_.config().syncIpls && ecs::buildSupported()) {
            iplScanUsedSliced = true;
            const uint64_t base = ecs::gameBaseAddr();
            uint32_t numGroups = 0;
            uint64_t groupsPtr = 0;
            const bool hdrOk = ecs::safeReadVal(base + kRvaIplNumGroups, numGroups) &&
                               ecs::safeReadVal(base + kRvaIplGroupsPtr, groupsPtr);

            if (iplSlice_.active()) {
                if (!hdrOk || numGroups != iplTableGroups_ || groupsPtr != iplTablePtr_) {
                    iplSlice_.reset(0);
                }
            }
            if (!iplSlice_.active() && (needInitialSnapshot_ || !nextScanMs_ || timeDiff(now, nextScanMs_) >= 0)) {
                if (hdrOk && numGroups > 0 && numGroups <= IplSliceConfig::kMaxGroups &&
                    (numGroups & (numGroups - 1u)) == 0u && groupsPtr != 0) {
                    iplTableGroups_ = numGroups;
                    iplTablePtr_ = groupsPtr;
                    iplSlice_.reset(numGroups);
                } else if (hdrOk && numGroups == 0) {
                    lastObservedIpls_.clear();
                    iplScanCompleted = true;
                    nextScanMs_ = now + 1000;
                }
            }
            if (iplSlice_.active()) {
                const uint32_t chunk = iplSlice_.nextChunkCount();
                const uint32_t cursor = iplSlice_.cursor();
                const size_t bytes = static_cast<size_t>(chunk) * IplSliceConfig::kGroupStride;
                iplSliceBuf_.resize(bytes);
                if (bytes > 0 && ecs::safeRead(iplTablePtr_ + static_cast<uint64_t>(cursor) * IplSliceConfig::kGroupStride,
                                               iplSliceBuf_.data(), bytes)) {
                    std::vector<IplEntry> scanned;
                    if (iplSlice_.stepRawGroups(iplSliceBuf_.data(), chunk, kMaxSyncedIpls, scanned)) {
                        for (uint64_t h : extraIplCatalog_) {
                            const bool existsAlready = std::any_of(scanned.begin(), scanned.end(),
                                                                   [h](const IplEntry& x) { return x.hash == h; });
                            if (!existsAlready && scanned.size() < kMaxSyncedIpls) {
                                scanned.push_back(IplEntry{h, isIplActive64(h)});
                            }
                        }
                        lastObservedIpls_ = std::move(scanned);
                        iplScanCompleted = true;
                        nextScanMs_ = now + 1000;
                    }
                } else {
                    iplSlice_.reset(0);
                    nextScanMs_ = now + 1000;
                }
            }
        }

        const bool dueSlowScan = !iplScanUsedSliced && (needInitialSnapshot_ || !nextScanMs_ || timeDiff(now, nextScanMs_) >= 0);
        if (!iplScanCompleted && !dueSlowScan) return;
        if (dueSlowScan) {
            nextScanMs_ = now + 1000;
            if (sync_.config().syncIpls) {
                lastObservedIpls_.clear();
                std::array<LhIplEntry, kMaxSyncedIpls> buf{};
                const int n = readIpls(buf.data(), static_cast<int>(buf.size()));
                if (n > 0) {
                    const int take = std::min<int>(n, static_cast<int>(buf.size()));
                    lastObservedIpls_.reserve(static_cast<size_t>(take));
                    for (int i = 0; i < take; ++i) {
                        if (buf[static_cast<size_t>(i)].hash != 0) {
                            lastObservedIpls_.push_back(
                                IplEntry{buf[static_cast<size_t>(i)].hash, buf[static_cast<size_t>(i)].active != 0});
                        }
                    }
                }
                for (uint64_t h : extraIplCatalog_) {
                    const bool existsAlready = std::any_of(lastObservedIpls_.begin(), lastObservedIpls_.end(),
                                                           [h](const IplEntry& x) { return x.hash == h; });
                    if (!existsAlready && lastObservedIpls_.size() < kMaxSyncedIpls) {
                        lastObservedIpls_.push_back(IplEntry{h, isIplActive64(h)});
                    }
                }
            }
        }

        std::vector<InteriorSetEntry> observedSets;
        if (sync_.config().syncInteriors && nativeExists(kGetInteriorFromEntity)) {
            int curIid = INTERIOR::GET_INTERIOR_FROM_ENTITY(me);
            Vec3 setAnchor = here;
            if (curIid <= 0 && nativeExists(kGetInteriorAtCoords)) {
                const int nearIid = INTERIOR::GET_INTERIOR_AT_COORDS(toGame(here));
                if (nearIid > 0) curIid = nearIid;
            }
            if (curIid > 0) {
                std::array<uint32_t, 64> setBuf{};
                const int nSets = readInteriorSets(curIid, setBuf.data(), static_cast<int>(setBuf.size()));
                if (nSets >= 0) {
                    const bool firstTime = hostInteriors_.find(curIid) == hostInteriors_.end();
                    RememberedInterior& ri = hostInteriors_[curIid];
                    ri.interiorId = curIid;
                    if (firstTime) ri.anchorPos = setAnchor;  // stays: it is the room's name for the guest
                    if (firstTime || static_cast<size_t>(nSets) != ri.activeSets.size()) {
                        char line[160];
                        std::snprintf(line, sizeof(line), "LuzLink: interior %d at (%.0f, %.0f, %.0f): %d furniture sets on, told the partner",
                                      curIid, ri.anchorPos.x, ri.anchorPos.y, ri.anchorPos.z, nSets);
                        if (interiorLogs_ < 40 && ++interiorLogs_) logLine(line);
                    }
                    ri.lastSeenMs = now;
                    ri.activeSets.clear();
                    const int take = std::min<int>(nSets, static_cast<int>(setBuf.size()));
                    for (int i = 0; i < take; ++i) {
                        if (setBuf[static_cast<size_t>(i)] != 0) ri.activeSets.push_back(setBuf[static_cast<size_t>(i)]);
                    }
                    // Keep at most 16 remembered interiors (evict oldest).
                    while (hostInteriors_.size() > 16) {
                        auto oldest = hostInteriors_.begin();
                        for (auto it = hostInteriors_.begin(); it != hostInteriors_.end(); ++it) {
                            if (timeDiff(it->second.lastSeenMs, oldest->second.lastSeenMs) < 0) oldest = it;
                        }
                        if (oldest->first == curIid) break;
                        hostInteriors_.erase(oldest);
                    }
                }
            }
            for (const auto& [iid, ri] : hostInteriors_) {
                (void)iid;
                for (uint32_t sh : ri.activeSets) {
                    if (observedSets.size() >= kMaxSyncedInteriorSets) break;
                    observedSets.push_back(InteriorSetEntry{ri.anchorPos, sh, true});
                }
            }
        }

        const uint64_t digest = needInitialSnapshot_ ? computeLocalFlowDigest() : sync_.stats().hostStoryDigest;
        WorldStateEvent ev{};
        const bool forceSnap = needInitialSnapshot_;
        needInitialSnapshot_ = false;
        if (sync_.updateHost(lastObservedIpls_, observedSets, digest, forceSnap, ev)) {
            link.post(encodeEvent(ev));
            if (sync_.config().probe) {
                char line[192];
                std::snprintf(line, sizeof(line),
                              "LuzLink: worldstate (S3.9): host sent %s ep=%u seq=%u (ipls=%zu sets=%zu digest=0x%llX)",
                              ev.action == WorldStateAction::Snapshot ? "Snapshot" : "Diff", ev.epoch, ev.seq,
                              ev.ipls.size(), ev.interiorSets.size(), static_cast<unsigned long long>(ev.storyDigest));
                logLine(line);
            }
        }
        return;
    }

    // Guest: retry any pending interior entity sets when the guest approaches their anchor (< 120 m).
    if (!pendingGuestSets_.empty() && (!nextRetrySetsMs_ || timeDiff(now, nextRetrySetsMs_) >= 0)) {
        nextRetrySetsMs_ = now + 1000;
        std::vector<InteriorSetEntry> stillPending;
        for (const auto& s : pendingGuestSets_) {
            if (length(here - s.anchorPos) > 120.f) {
                stillPending.push_back(s);
                continue;
            }
            const int iid = resolveInteriorForAnchor(s.anchorPos);
            if (iid <= 0) {
                stillPending.push_back(s);
                continue;
            }
            if (!sync_.hasGuestSetBaseline(s.anchorPos, s.setHash)) {
                const bool wasActive =
                    nativeExists(kIsInteriorEntitySetActive) &&
                    INTERIOR::IS_INTERIOR_ENTITY_SET_ACTIVE(iid, static_cast<int>(s.setHash)) != FALSE;
                sync_.recordGuestSetBaseline(s, wasActive);
            }
            if (s.active && nativeExists(kActivateInteriorEntitySet)) {
                INTERIOR::ACTIVATE_INTERIOR_ENTITY_SET(iid, static_cast<int>(s.setHash), 0, TRUE);
            } else if (!s.active && nativeExists(kDeactivateInteriorEntitySet)) {
                INTERIOR::DEACTIVATE_INTERIOR_ENTITY_SET(iid, static_cast<int>(s.setHash), TRUE);
            }
        }
        pendingGuestSets_.swap(stillPending);
    }
}

WorldStateController::Info WorldStateController::info() const {
    Info out{};
    out.config = sync_.config();
    out.stats = sync_.stats();
    const auto& b = bridge();
    out.stats.usingSdkBridge = (b.getActiveIpls && b.getInteriorSets);
    return out;
}

}  // namespace luzlink::game
