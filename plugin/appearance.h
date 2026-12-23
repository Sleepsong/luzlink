// LuzLink plugin: S2.6 player appearance reader & puppet applier (docs/aussehen.md, docs/research/aussehen.md).
//
// Script fiber only (calls GTA VI natives and LuzHook's getPedOutfitKits / applyPedOutfitKits exports, with an
// identical SEH-protected direct fallback when an older LuzHook.dll is still loaded before a game restart).
// Strictly operates on Ped entities — never mutates story PERSCHAR records.
#pragma once
#include <cstdint>
#include <string>

#include "luzlink/appearance.h"
#include "natives.h"

namespace luzlink::game {

// Shared SEH-safe ped outfit/kit helpers (used by both S2.6 player appearance and S3.1 shared peds).
// The type of the game's dressing task (a name that is the same on both PCs). Only one script program tells it; a game
// whose plugins run in another gets it from the partner. 0 = not known.
uint64_t learnDressType();
void takeDressType(uint64_t hash);

int readPedOutfitKitsBridge(Entity ped, std::vector<OutfitKit>& outKits, uint32_t* outOutfitHash = nullptr,
                            uint32_t* outAppearanceHash = nullptr);
bool applyPedOutfitKitsBridge(Entity ped, uint32_t baseOutfitHash, const std::vector<OutfitKit>& kits,
                              std::string* methodOut = nullptr);
void pollPendingOutfitsBridge();

class AppearanceSync {
public:
    struct Info {
        bool enabled = true;
        bool syncSurface = true;
        bool probe = true;
        bool usingSdkBridge = false;
        bool haveLocal = false;
        bool havePeer = false;
        AppearanceState local;
        AppearanceState peer;
        uint32_t sentCount = 0;
        uint32_t recvCount = 0;
        uint32_t outfitsApplied = 0;
        uint32_t outfitsFailed = 0;
        uint32_t surfacesApplied = 0;
        bool lastOutfitOk = false;
        bool modelMismatch = false;
        std::string lastMethod;
    };

    void load(const std::wstring& iniPath);
    const AppearanceConfig& config() const { return cfg_; }
    void setEnabled(bool on, const std::wstring& iniPath);
    void setSyncSurface(bool on, const std::wstring& iniPath);

    // Resets session/playback tracking (keeps INI config).
    void reset();
    // Called on connect, role change, or S2.1 body swap: forces immediate resend and puppet re-apply.
    void onSessionOrBodyChange();

    // Polls the local player ped (throttled to ~150 ms unless forced). Returns trigger != None and fills OUT when
    // a new appearance update should be transmitted.
    AppearanceTrigger pollLocal(Entity localPed, uint32_t nowMs, AppearanceState& out);

    // Records an incoming appearance update from the partner (reliable Ev::Appearance or timed Msg::Appearance).
    void onRemoteImmediate(const AppearanceState& s, uint32_t nowMs);
    void onRemoteTimed(const AppearanceState& s);

    // Every frame while puppet is alive: advances timed track (in ghost/file mode) and applies outfit/kits/surface
    // directly to the puppet ped.
    void tickPuppet(Entity puppetPed, uint32_t playoutMs, bool timed, uint32_t nowMs);

    Info info() const;

private:
    bool readLocalPed(Entity ped, uint32_t nowMs, AppearanceState& out);
    bool applyOutfitToPed(Entity ped, const AppearanceState& target, std::string& methodOut);
    void applySurfaceToPed(Entity ped, const SurfaceState& s, const AppearancePlan& plan);
    void logProbeRead(const AppearanceState& s, AppearanceTrigger trig);
    void logProbeApply(Entity ped, const AppearanceState& target, const std::string& method, bool ok);

    AppearanceConfig cfg_;
    AppearanceSender sender_;
    AppearanceTrack track_;
    AppearanceApplier applier_;

    AppearanceState lastLocal_{};
    bool haveLocal_ = false;
    uint32_t lastReadMs_ = 0;
    uint32_t lastKitsReadMs_ = 0;
    uint32_t lastSurfaceReadMs_ = 0;
    bool forceRead_ = true;
    bool lastModelMismatch_ = false;
    std::string lastMethod_;
    int probeReadLogs_ = 0;
    int probeApplyLogs_ = 0;
    uint64_t verifyPedA_ = 0;
    uint64_t verifyPedB_ = 0;
    uint32_t verifyRevision_ = 0;
    uint32_t verifyAtMs_ = 0;
    uint8_t verifyTries_ = 0;
};

}  // namespace luzlink::game
