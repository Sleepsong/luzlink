// LuzLink plugin: S3.9 runtime story/world state controller (script fiber only).
// Reads GTA VI 1.0.2.1's IPL Swiss-Table & CInteriorProxy active EntitySets via LuzHook SDK bridge (GetProcAddress)
// with identical SEH-protected direct fallbacks + optional INI catalog fallback (docs/research/weltzustand.md).
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "game.h"
#include "luzlink/link.h"
#include "luzlink/worldstate.h"

namespace luzlink::game {

class WorldStateController {
public:
    struct Info {
        WorldStateConfig config;
        WorldStateStats stats;
    };

    void load(const std::wstring& iniPath);
    const WorldStateConfig& config() const { return sync_.config(); }
    void setEnabled(bool on, const std::wstring& iniPath);

    // Resets session state. On guest, cleanly restores all modified IPLs and interior entity sets to baseline.
    void reset(bool host);

    // Called once when a co-op session finishes handshake (forces initial snapshot on host / digest capture on guest).
    void onConnected(bool host, uint32_t now);

    // Handles a decoded Ev::WorldState (31) reliable event.
    // Returns true if a one-time story mismatch notice should be shown to the guest.
    bool onEvent(const WorldStateEvent& ev, Link& link, uint32_t now, bool* outStoryMismatchNotice = nullptr);

    // Runs once per script tick during an active session (1 Hz throttled host scan / guest deferred interior apply).
    void tick(Link& link, uint32_t now, bool suspended);

    Info info() const;

private:
    struct RememberedInterior {
        int interiorId = 0;
        Vec3 anchorPos{};
        std::vector<uint32_t> activeSets;
        uint32_t lastSeenMs = 0;
    };

    void applyOps(const WorldStateApplyOps& ops, bool recordBaseline);
    void captureStoryDigest();
    uint64_t computeLocalFlowDigest() const;

    WorldStateSync sync_{};
    bool host_ = true;
    bool needInitialSnapshot_ = false;
    bool mismatchNotified_ = false;
    int interiorLogs_ = 0;
    uint32_t nextScanMs_ = 0;
    uint32_t nextRetrySetsMs_ = 0;
    IplSliceAccumulator iplSlice_;
    uint32_t iplTableGroups_ = 0;
    uint64_t iplTablePtr_ = 0;
    std::vector<uint8_t> iplSliceBuf_;
    std::vector<IplEntry> lastObservedIpls_;
    std::vector<uint64_t> extraIplCatalog_;  // optional [world] world_extra_ipls hex catalog fallback
    std::map<int, RememberedInterior> hostInteriors_;
    std::vector<InteriorSetEntry> pendingGuestSets_;  // interior sets whose interior wasn't streamed yet
};

}  // namespace luzlink::game
