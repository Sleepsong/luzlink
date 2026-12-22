// LuzLink core: S3.4 realistic co-op wanted & police synchronisation.
// Pure core without game calls: wire codec for Ev::Wanted (20) and proximity-aware wanted arbitration.
//
// Design:
// - Default mode is WantedMode::Proximity (realistic): players share a wanted level only when committing crimes
//   together (within radiusM or in the same vehicle) or joining an active police shootout right next to the partner.
// - Far apart (> radiusM), each player has their own independent local wanted level and local police dispatch:
//   committing a crime across the map never gives the other player stars.
// - While coupled (together & wanted), the host is authoritative: host's cops are shared via S3.1 and engage both
//   players (F5), while the guest suppresses duplicate local cop dispatch.
// - Splitting apart (> radiusM + splitExtraM sustained) decouples cleanly without erasing stars: each player keeps
//   their current stars and escapes their own local police independently.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "luzlink/events.h"
#include "luzlink/state.h"

namespace luzlink {

constexpr uint8_t kMaxWantedStars = 6;
constexpr float kMinWantedRadiusM = 40.f;
constexpr float kMaxWantedRadiusM = 400.f;
constexpr float kDefaultWantedRadiusM = 120.f;
constexpr float kDefaultWantedSplitExtraM = 60.f;

enum class WantedMode : uint8_t {
    Off = 0,        // Disabled: completely independent wanted levels
    Proximity = 1,  // Default (realistic): couple when committing crimes together / in same car, independent when far
    Always = 2,     // Classic co-op: always share the host's wanted level regardless of distance
};

const char* wantedModeName(WantedMode m, bool german = false);

enum class WantedOp : uint8_t {
    State = 0,        // Host -> Guest: authoritative wanted stars, spotted state, crime coords & policy
    CrimeReport = 1,  // Guest -> Host: guest committed a crime or brought active heat near host
    Decouple = 2,     // Host <-> Guest: split apart or mode turned off (keep current local stars, restore dispatch)
};

// Bitflags carried on WantedEvent::flags.
constexpr uint8_t kWantedFlagCoupled = 1u << 0;        // Joint chase is active
constexpr uint8_t kWantedFlagSpotted = 1u << 1;        // Law enforcement actively has sight of the suspect
constexpr uint8_t kWantedFlagClear = 1u << 2;          // Host cleared wanted level to 0 (clears coupled guest too)
constexpr uint8_t kWantedFlagSharedVehicle = 1u << 3;  // Both players occupy the same shared vehicle
constexpr uint8_t kWantedFlagBringingHeat = 1u << 4;   // Guest approached host with active pursuit
constexpr uint8_t kWantedFlagHasCrimePos = 1u << 5;    // crimePos is populated and valid

struct WantedEvent {
    WantedOp op = WantedOp::State;
    uint8_t stars = 0;       // 0..6
    uint8_t flags = 0;       // kWantedFlag*
    WantedMode mode = WantedMode::Proximity;
    uint16_t radiusM = 120;  // 0 = unspecified, else 40..400 m
    uint32_t seq = 0;
    uint32_t timeMs = 0;
    Vec3 crimePos{};
};

std::vector<uint8_t> encodeEvent(const WantedEvent& e);
bool decodeEvent(const std::vector<uint8_t>& message, WantedEvent& out);

struct WantedConfig {
    WantedMode mode = WantedMode::Proximity;
    float radiusM = kDefaultWantedRadiusM;           // Crime/accomplice coupling radius (40..400 m)
    float splitExtraM = kDefaultWantedSplitExtraM;   // Hysteresis extra distance before decoupling (default +60 m)
    float closeJoinRatio = 0.45f;                    // Joining an active shootout right next to partner (<= 55 m)
    bool shareCops = true;                           // Host auto-shares active police cars & officers via S3.1
    bool targetPeer = true;                          // Host sets puppet relationship group for F5 police targeting
    bool probe = false;                              // Verbose diagnostic logging
};

enum class WantedNotice : uint8_t {
    None = 0,
    CoupledJoin,      // Both are now wanted together
    EscapedTogether,  // Both shook off the police together
    SplitApart,       // Players split up during a chase (now independent)
};

struct WantedSample {
    uint32_t now = 0;
    uint8_t localStars = 0;
    bool localSpotted = false;
    Vec3 localPos{};
    Vec3 crimePos{};
    bool hasCrimePos = false;
    bool hasPeer = false;
    Vec3 peerPos{};
    bool sameVehicle = false;
    bool suspended = false;  // SkyCam flight or partner paused: hold transitions steady
};

struct WantedCommands {
    bool applyStars = false;
    uint8_t targetStars = 0;
    bool suppressLocalDispatch = false;  // Guest: turn off duplicate local cop spawning while coupled
    bool targetPuppet = false;           // Host: assign player relationship group to puppet (F5)
    bool shareHostCops = false;          // Host: adopt nearby cops & patrol cars into S3.1
    bool updateCrimeCoords = false;      // Host: update active incident last-seen coords from guest crime
    Vec3 crimeCoords{};
    WantedNotice notice = WantedNotice::None;
    std::vector<WantedEvent> outgoing;
};

struct WantedStats {
    WantedMode effectiveMode = WantedMode::Proximity;
    float effectiveRadiusM = kDefaultWantedRadiusM;
    bool host = true;
    bool coupled = false;
    uint8_t localStars = 0;
    uint8_t authStars = 0;
    bool localSpotted = false;
    bool peerSpotted = false;
    bool dispatchSuppressed = false;
    bool puppetTargeted = false;
    bool copsShared = false;
    float distanceM = -1.f;  // < 0 when partner position unknown
    uint32_t statesSent = 0;
    uint32_t statesRecv = 0;
    uint32_t crimesSent = 0;
    uint32_t crimesRecv = 0;
    uint32_t crimesIgnoredFar = 0;
    uint32_t decouplesSent = 0;
    uint32_t decouplesRecv = 0;
};

class WantedSync {
public:
    static constexpr uint32_t kCloseJoinHoldMs = 2000;
    static constexpr uint32_t kSplitHoldMs = 3000;
    static constexpr uint32_t kApplyGraceMs = 1500;
    static constexpr uint32_t kHeartbeatMs = 3000;
    static constexpr uint32_t kSpottedDebounceMs = 500;
    static constexpr uint32_t kCrimeReportCooldownMs = 400;
    static constexpr uint32_t kBringHeatCooldownMs = 2000;
    static constexpr uint32_t kDecoupleCooldownMs = 5000;
    static constexpr uint32_t kGuestReapplyMs = 1200;
    static constexpr uint32_t kClearHoldMs = 1500;     // after a joint escape, left-over stars are no new chase
    static constexpr uint32_t kClearGiveUpMs = 8000;   // guest: stars that no clear takes away are its own again

    explicit WantedSync(bool host = true) : host_(host) {}

    void reset(bool host, uint32_t now = 0);

    // Feeds a decoded Ev::Wanted event received over the reliable channel.
    // Returns false if the event is invalid for our role or stale.
    bool onEvent(const WantedEvent& ev, uint32_t now, const WantedConfig& cfg);

    // Explicitly reports an external local crime trigger (e.g. from S5.6 damage / S6.1 robbery / tests).
    void reportLocalCrime(uint8_t minStars, Vec3 crimePos, uint32_t now, const WantedConfig& cfg);

    // Evaluates one script tick and returns the exact game actions & outgoing reliable events.
    WantedCommands tick(const WantedSample& in, const WantedConfig& cfg);

    bool coupled() const { return coupled_; }
    uint8_t authStars() const { return authStars_; }
    WantedStats stats() const { return stats_; }

private:
    float clampRadius(float r) const;
    WantedMode effectiveMode(const WantedConfig& cfg) const;
    float effectiveRadius(const WantedConfig& cfg) const;
    void queueState(uint32_t now, uint8_t stars, bool spotted, bool clear, Vec3 crimePos, bool hasCrimePos,
                    const WantedConfig& cfg);
    void queueDecouple(uint32_t now, uint8_t stars, const WantedConfig& cfg);
    void queueCrimeReport(uint32_t now, uint8_t stars, bool spotted, bool sameVehicle, bool bringingHeat,
                          Vec3 crimePos, bool hasCrimePos, const WantedConfig& cfg);

    bool host_ = true;
    bool coupled_ = false;
    bool haveLocal_ = false;
    uint8_t lastLocalStars_ = 0;
    uint8_t authStars_ = 0;
    bool peerSpotted_ = false;

    // Joint escape: the stars that went with it, until the game no longer shows them.
    bool clearHold_ = false;
    uint32_t clearedAt_ = 0;
    uint8_t clearedStars_ = 0;

    // Host policy mirrored to guest.
    bool haveHostPolicy_ = false;
    WantedMode hostMode_ = WantedMode::Proximity;
    float hostRadiusM_ = kDefaultWantedRadiusM;

    // Last observed spatial state (for validating incoming events between ticks).
    bool haveSpatial_ = false;
    Vec3 lastLocalPos_{};
    bool lastHasPeer_ = false;
    Vec3 lastPeerPos_{};
    float lastDist_ = 1e9f;
    bool lastSameVehicle_ = false;

    // Timers (all wrap-safe via timeDiff).
    uint32_t closeSince_ = 0;
    uint32_t splitSince_ = 0;
    uint32_t applyGraceUntil_ = 0;
    uint8_t appliedTarget_ = 0;
    uint32_t lastStateSentAt_ = 0;
    uint8_t lastSentStars_ = 0;
    bool lastSentSpotted_ = false;
    uint32_t lastSpottedChangeAt_ = 0;
    uint32_t lastCrimeSentAt_ = 0;
    uint8_t lastReportedStars_ = 0;
    uint32_t lastBringHeatAt_ = 0;
    uint32_t decoupleCooldownUntil_ = 0;
    uint32_t lastReapplyAt_ = 0;

    // Sequence tracking.
    uint32_t seqOut_ = 0;
    uint32_t lastSeqIn_ = 0;
    bool haveSeqIn_ = false;

    // Queued outputs generated by onEvent() / reportLocalCrime(), drained by tick().
    bool pendingApply_ = false;
    uint8_t pendingApplyStars_ = 0;
    bool pendingCrimeCoords_ = false;
    Vec3 pendingCrimePos_{};
    WantedNotice pendingNotice_ = WantedNotice::None;
    std::vector<WantedEvent> pendingOut_;

    WantedStats stats_{};
};

}  // namespace luzlink
