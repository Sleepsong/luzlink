// LuzLink plugin: the ghost (milestone M1). Your own movement, sent through the whole network path (wire format,
// a pretend line with lag, jitter and loss, buffer, playout) and played back on a puppet of the other lead, some
// seconds behind you. Tests everything a second player would see, without a second player.
//
// Or a recording: Shift+F9 records your ride to mods\Luz\LuzLink\ghost-<time>.lzlg, Shift+F10 plays the newest one
// back where it happened.
#pragma once
#include "luzlink/story.h"
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

#include "appearance.h"
#include "body.h"
#include "comms.h"
#include "damage.h"
#include "dialogue.h"
#include "downed.h"
#include "economy.h"
#include "explosions.h"
#include "gunplay.h"
#include "game.h"
#include "gestures.h"
#include "interaction.h"
#include "mapui.h"
#include "phonetrade.h"
#include "meeting.h"
#include "mission.h"
#include "storycoop.h"
#include "presence.h"
#include "preflight.h"
#include "presentation.h"
#include "robbery.h"
#include "shops.h"
#include "skycam.h"
#include "shared.h"
#include "streaming.h"
#include "vehdetail.h"
#include "vehicles.h"
#include "vehowner.h"
#include "wanted.h"
#include "worldprops.h"
#include "worldstate.h"
#include "luzlink/compat.h"
#include "luzlink/diag.h"
#include "luzlink/resync.h"
#include "luzlink/discord.h"
#include "luzlink/events.h"
#include "luzlink/friendnet.h"
#include "luzlink/interp.h"
#include "luzlink/link.h"
#include "luzlink/recording.h"
#include "luzlink/roles.h"
#include "luzlink/pacer.h"
#include "luzlink/perf.h"
#include "luzlink/simnet.h"
#include "luzlink/speech.h"
#include "luzlink/udp.h"
#include "luzlink/vitals.h"

namespace luzlink {

class Ghost {
public:
    enum class Source : uint8_t { Off, Live, File, Net };  // Net: a real second player (M2)

    void load(const std::wstring& home);  // settings\LuzLink.ini, the recordings folder
    void tick();                          // every frame, script fiber

    // Key actions (from tick, queued by the keyboard handler).
    void toggleLive();
    // Co-op (M2), from the lobby (F4). host: waits on [net] port, or the next free one (KEEPKEY: with the last
    // session's key, so its invite code stays good); join: an invite code (S1.10), "ip", "ip:port" or a name. A return
    // code while hosting is punched.
    bool host(bool keepKey = false);
    bool join(const std::string& target);
    // S1.11 rooms & friends (docs/raeume.md, rooms.cpp). WHAT: "" plain hosting (invite code), "room" a room with a
    // new code, "room:482913" that room, "friend:<id>" the room you share with a friend (or, when the friend opens
    // it, looking for it). join() takes "room:…", "friend:…" and six bare digits too.
    bool hostRoom(const std::string& what, bool keepKey = false);
    struct FriendInfo {
        std::string id, name;
        uint64_t model = 0;
        int64_t lastPlayed = 0;
        bool youHost = false;  // when both press play, you open the room
        FriendStatus status = FriendStatus::Offline;  // S1.11b: friends online
        bool requestIn = false, requestOut = false, requestInHosting = false;
    };
    std::vector<FriendInfo> friendList() const;
    void forgetFriend(const std::string& id);
    void setFriendsOn(bool on);
    bool friendsOn() const { return friendsOn_; }
    // S1.11b: "join:<id>", "ask:<id>", "cancel:<id>", "accept:<id>", "decline:<id>", "wait:<id>" (the card's friend rows).
    void friendAction(const std::string& what);
    void setFriendsOnline(bool on);  // [friends] online: show me to my friends and see them
    bool friendsOnline() const { return friendsOnline_; }
    // The net I/O thread, every turn: the friends' socket (also while the game is paused).
    void tickFriendsIo();
    const std::string& roomCode() const { return roomCode_; }        // the six digits of the room you are in
    const std::string& roomFriend() const { return roomFriendName_; }  // the friend whose room it is
    bool roomSeeking() const { return roomSeeking_; }
    // S1.10 (docs/verbinden.md): the invite and return codes, the LAN list, the router.
    MeetInfo meetInfo();
    NetOptions netOptions() const { return meet_.options(); }
    void listenLan(bool cardOpen);  // every frame: hosts on the LAN while the card is open and there is no session
    void setLan(bool on);
    void setUpnp(bool on);
    void setIpv6(bool on);
    void leave();
    // The plugin is unloaded (reload, game exit): the partner hears a Bye at once instead of 5 s of silence. No
    // natives, only the socket: safe from DllMain. The puppet is LuzHook's to delete (entityTrack).
    void goodbye(bool tryOnly = false);
    void handsUp();
    void storyAction(uint32_t generation, bool accept);
    bool inSession() const { return source_ == Source::Net; }
    const std::string& lastJoined() const { return netHost_; }
    uint16_t hostPort() const { return udp_.port(); }
    // For selftest.cpp: the partner's figure, and a car of this game shared with the partner.
    Entity testFigure() const { return puppet_.alive() ? puppet_.ped() : Entity{}; }
    NetId testShare(Entity car, uint32_t now);
    Entity testProp(int slot = 0) const { return puppet_.heldProp(slot); }
    void testSay(const std::string& text) { say(text, true, 0); }
    std::string testHandover(NetId id) const { return shared_.handoverState(id); }
    // Up over the city and down beside the partner (S9.4), any time in a session.
    bool flyToPartner();
    // The channel test (docs/kanal.md §5): 200 events and a 64 KB one there and back.
    bool probe();
    // Your name for the other player ([net] name); sent at once when connected.
    void setName(const std::string& name);
    void setMods(std::vector<ModInfo> mods) { mods_ = std::move(mods); }  // installedMods, once at load
    // S1.5: the swap key (held or not, every frame) and the card's swap row (ask, or take the ask back).
    void swapKey(bool held);
    void swapToggle();
    // S2.1: manually trigger safe restore back to the game's own story lead.
    void restoreBody();
    // S1.7 + Low-Ping I/O: called continuously from LuzLink's dedicated high-priority UDP I/O thread.
    // Wakes immediately on WSAEventSelect(FD_READ) to drain incoming packets, reply kPong/ACKs in < 1 ms,
    // emit 4-Hz RTT probes, and keep the link alive while the game runs no scripts (pause/loading).
    void setNetWakeEvent(void* ev) { netWakeEvent_ = ev; }
    void netIoStep(void* stopEvent, void* wakeEvent, const std::atomic<uint64_t>* tickAtMs);
    void pauseBeat();
    // S1.7: after a restart, back into the session the game was in (host again, or join again with the flight),
    // when it is younger than 15 min and [net] resume is on. Once, with the player in the world.
    bool resume();
    void setResume(bool on);
    // S1.8: the upload cap in kB/s (0: none), [net] upload.
    void setUpload(uint32_t kbps);
    uint32_t upload() const { return uploadKb_; }
    // S1.9: diagnostics, per-second CSV netlog, snapshot report, optional real-session simulated line.
    void setNetLog(bool on);
    bool netLogOn() const { return netLogOn_; }
    std::string saveDiagSnapshot(const DiscordStats* discord = nullptr);
    void requestResync();  // S12.6: manual "Welt neu abgleichen" over Ev::Resync (26)
    void setSimLine(int profile);  // 0 off, 1..4 LAN/DSL/far/poor
    int simLine() const { return simLine_; }
    // S3.4: realistic proximity-based co-op wanted sync settings ([world]).
    void setWantedMode(WantedMode mode);
    void setWantedRadius(float radiusM);
    // S3.5/S3.6: doors, pickups & destructible props settings ([world]).
    void setDoorsEnabled(bool on);
    void setPickupsEnabled(bool on);
    void setObjectsEnabled(bool on);
    // S5.2-S5.4: aiming, arm IK and projectiles seen by both ([combat]).
    void setAimEnabled(bool on);
    void setArmIk(bool on);
    void setThrowables(bool on);
    // S5.5/S5.6/S5.9: authoritative damage sync, friendly fire toggle & melee sync ([combat]).
    void setFriendlyFire(bool on);
    // S5.8/S5.10: downed/revive/co-op respawn & reload/weapon-wheel slow-mo settings ([combat]).
    void downedKeys(bool reviveHeld, bool giveUpHeld) {
        reviveHeld_ = reviveHeld;
        giveUpHeld_ = giveUpHeld;
    }
    void setDownedEnabled(bool on);
    void setNoWheelSlowmo(bool on);
    void setReloadSync(bool on);
    void triggerTestDown();
    // S3.10: streaming distance parking & far-range blip settings ([world]).
    void setStreamingEnabled(bool on);
    void setFarBlipEnabled(bool on);
    void setStreamingHideDist(float hideDistM);
    // S10: text chat, 3D world pings (S10.4), partner blip, shared waypoint, partner HUD & edge arrows (S10.8*).
    void chat(const std::string& text);
    void placePing();
    void setCommsBlip(bool on);
    void setCommsColour(bool on);
    void setWaypointMode(int mode);
    void setCommsChat(bool on);
    void setCommsPings(bool on);
    void setCommsPingSound(bool on);
    void setPartnerHud(bool on);
    void setHudEdgeArrows(bool on);
    int chatKey() const { return comms_.config().chatKey; }
    int pingKey() const { return comms_.config().pingKey; }
    // S4.2/S4.3: cooperative driver<->passenger seat swap inside a shared vehicle.
    void driverSwap();
    // S4.9: personal/garage vehicle bring-along, summon & partner access control.
    void savePersonalVehicle();
    void summonPersonalVehicle();
    void setPersonalAccess(PersonalVehAccess access);
    // S4.4-S4.7: vehicle damage, bidirectional remote damage, lights/horn & type profiles ([vehicles]).
    void setVehDamage(bool on);
    void setVehRemoteDamage(bool on);
    void setVehLightsHorn(bool on);
    void setVehTypeProfiles(bool on);
    // S6.1-S6.5: co-op store robberies, hostages, loot split & hideout escape ([robbery]).
    void setRobberyEnabled(bool on);
    void setRobberyHostages(bool on);
    void setRobberySplitMode(LootSplitMode mode);
    void setRobberyHideoutEscape(bool on);
    void claimRobberyLoot();
    // S7.1/S7.6/S7.7: cash, guest co-op profile, shared safehouses/garages & inventory items ([economy]).
    void setEconomyEnabled(bool on);
    void setEconomyGuestProfile(bool on);
    void setEconomyCashTransfers(bool on);
    void setEconomyStarterCash(uint32_t amount);
    void setEconomyProperties(bool on);
    void setEconomyPropertyAccess(PropertyAccess access);
    void setEconomyInventory(bool on);
    void sendCashToPartner(uint32_t amount);
    void registerCurrentProperty(PropertyKind kind = PropertyKind::Safehouse);
    void invitePartnerToProperty();
    void replyPropertyInvite(bool accept);
    void saveVehicleToGarageSlot(uint8_t slotIndex);
    void useInventoryItem(ItemKind kind);
    void giveInventoryItem(ItemKind kind, uint16_t qty = 1);
    // S7.2/S7.4/S7.5/S7.6: shops, weapon attachments, workshops, cooperative sleep & 4-slot garage ([economy]).
    void setShopsEnabled(bool on);
    void setWeaponModsEnabled(bool on);
    void setWorkshopsEnabled(bool on);
    void setSafehousesEnabled(bool on);
    void setShopRealCash(bool on);
    void buyFallbackSnack();
    void buyFallbackAmmo();
    void buyFallbackArmour();
    void repairCurrentVehicle();
    void washCurrentVehicle();
    void toggleSleepRequest();
    void cycleShopGarageSlot();
    void saveShopGarageSlot();
    void summonShopGarageSlot();
    // S8.2: co-op mission start detection, guest suppression, 30 s SkyCam flight invite & cutscene release ([story]).
    void setMissionEnabled(bool on);
    void setMissionSuppressGuest(bool on);
    void setMissionInviteOnStart(bool on);
    void setMissionCutsceneRelease(bool on);
    void sendMissionInvite();
    void acceptMissionInvite();
    void declineMissionInvite();
    void toggleManualTestMission();
    // S8.3, S8.5, S8.6, S8.10: far mission entities, character wheel & switch mode, dialogues & co-op save sync.
    void setMissionSaveSync(bool on);
    void setMissionFarEntities(bool on);
    void setStoryWheelGuard(bool on);
    void setStorySwitchMode(StorySwitchMode mode);
    void saveCoopProgress();
    void setDialogueEnabled(bool on);
    void setDialogueSubtitles(bool on);
    void setDialoguePhoneCalls(bool on);
    void setDialogueSpeechReplay(bool on);
    void sendTestDialogueLine();
    // S8.1*/S8.4*/S8.7/S8.8/S8.9: save guard/staging, companion hints, cutscenes, objectives & solo spectate.
    void setStoryAutosaveLock(bool on);
    void setStorySaveStaging(bool on);
    void setStoryCompanionHints(bool on);
    void setStoryCutsceneSync(bool on);
    void setStoryCutsceneSkipMutual(bool on);
    void setStoryMissionObjectives(bool on);
    void setStorySoloAutoSpectate(bool on);
    void stageHostStorySave();
    void restoreStorySaveGuard();
    void requestCutsceneSkip();
    void toggleManualCutscene();
    void markStoryObjectiveHere();
    void triggerStoryCheckpoint();
    void flyToStoryObjective();
    void toggleStorySoloMission();
    void toggleStorySpectator();
    bool flyToPosition(Vec3 target);
    // S9.2/S9.3: interiors, RAGE portal-tracker refresh & parallel side activities ([world]).
    void setPresenceInteriors(bool on);
    void setPresencePortalRefresh(bool on);
    void setPresenceSideActivities(bool on);
    void cycleSideActivity();
    void toggleSideActivity();
    void sendPresenceInvite();
    void acceptPresenceInvite();
    void declinePresenceInvite();
    void forceRefreshPuppetPortal();
    // S11.2/S11.3: SkyCam switch filter/audio & smooth alpha/fade transitions ([hud]).
    void setSkyCamFx(bool on);
    void setSkyCamSound(bool on);
    void setTransitions(bool on);
    void setSkyCamPostFxTrace(bool on);
    void applyTracedPostFxHash();
    void previewSkyCam();
    void previewTransition();
    // Pre-connect save reminder, Jason/Lucia story-switch readiness check & two-tier experimental unlock.
    void requestHost(const std::string& what = {});
    void requestJoin(const std::string& target);
    bool requestDiscordPrepareInvite();
    bool confirmPreflightAndProceed(bool& outDiscordPrepareInvite);
    void cancelPreflight();
    void setPreflightWarn(bool on);
    void setExperimentalUnlock(bool on);
    void setExperimentalRamSwitch(bool on);
    void runPreflightBackup();
    void runPreflightQuickSave();
    // S2.5 Look & Head, S2.8 Ambient Speech, S8.1* Save Activation & S8.5* Switch Guard.
    void setLookEnabled(bool on);
    void setSpeechEnabled(bool on);
    void sendTestSpeechLine();
    void activateStagedHostSave();
    // S14: Native target-focus interactions (LT menu, Native-Anchor HUD, Ev::Interaction = 32).
    void interactionKeys(const InteractionKeyState& keys, bool cardOpen, bool chatOpen) {
        intKeys_ = keys;
        intCardOpen_ = cardOpen;
        intChatOpen_ = chatOpen;
    }
    void setInteractionEnabled(bool on);
    void setInteractionStyle(InteractionStyle st);
    void setInteractionHideTaunt(bool on);
    void setInteractionKeepPill(bool on);
    void setInteractionMaxRange(float m);
    void setInteractionVehicleContext(bool on);
    void setInteractionCompanionOrders(bool on);
    void setInteractionCoupleActions(bool on);
    void sendInteractionGreet();
    void sendInteractionKiss();
    void toggleInteractionHoldHands();
    void sendInteractionCallOver();
    void toggleCompanionHold();
    // S16: Interactive Map UI, independent dual waypoints, passenger minimap adoption & FollowPartner (Ev::MapUi = 33).
    void setMapUiProbeTelemetry(const PauseMapProbeSnapshot& snap, MapHoverTarget hover) {
        hasMapProbe_ = true;
        mapProbe_ = snap;
        mapHover_ = hover;
    }
    void setMapUiEnabled(bool on);
    void setMapUiIndependentWaypoints(bool on);
    void setMapUiPassengerAdopt(bool on);
    void setMapUiClickableDots(bool on);
    void setMapUiFollowPartnerWp(bool on);
    void setMapUiHideHudOnMap(bool on);
    void setMapUiMinimapPill(bool on);
    void setMapUiHoverCard(bool on);
    void setMapUiPauseMapRe(bool on);
    void setMapUiDiagProbe(bool on);
    void triggerMapUiFollowPartner(bool fromMapDot);
    void triggerMapUiAdoptPeerWp(bool fromMapDot);
    void stopMapUiFollow(bool clearWaypoint = false);
    // S15: In-Game Smartphone, BuckMe Co-op & Cross-Save Trade Bridge (Ev::PhoneTrade = 34).
    void setPhoneTradeEnabled(bool on);
    void setPhoneTradeNativeTiles(bool on);
    void setPhoneTradeBuckMePrompt(bool on);
    void setPhoneTradeLuzMenuTile(bool on);
    void setPhoneTradeMaxDist(float distM);
    void setPhoneTradeEscrowTimeout(uint32_t sec);
    void setPhoneTradeMaxCash(uint32_t maxCash);
    void setPhoneTradeZeroBankFallback(bool on);
    void openPhoneTradeApp(uint8_t tab);
    void closePhoneTradeApp();
    void togglePhoneTradeApp(uint8_t tab);
    void setPhoneTradeTab(uint8_t tab);
    void togglePhoneLuzMenu();
    void phoneTradeSendCash(bool buckMeBank, uint32_t amount, const std::string& note);
    void phoneTradeSendWeapon(uint32_t weaponHash);
    void phoneTradeSendAmmo(uint32_t ammoTypeHash, uint16_t count);
    void phoneTradeAcceptOffer(uint64_t txId);
    void phoneTradeDeclineOffer(uint64_t txId);
    void phoneTradeCancelOutgoing(uint64_t txId);
    bool resumeOn() const { return resumeOn_; }
    const std::string& name() const { return name_; }
    void setPort(uint16_t port);
    uint16_t port() const { return netPort_; }
    void togglePlayback();
    void toggleRecording();
    void cycleMode();
    void cycleNet();

    struct Status {
        Source source;
        game::PuppetMode mode;
        const NetProfile* net;
        Sample sample;
        size_t buffered;
        float error, errorZ;  // the puppet's miss across the ground and in height
        bool borrowed;        // the game's own lead
        uint32_t lost, sent;
        bool recording;
        uint32_t recordedMs;
        uint32_t followMs;
        const char* puppetName;
        bool puppetAlive;
        Vec3 puppetPos;
        uintptr_t puppetEntityPtr = 0;  // Live CEntity* for zero-lag render-thread overhead tag projection
        float puppetHeadDz = 1.12f;     // Vertical head offset above entity root (adapts to crouch/vehicle/downed)
        // The link (Source::Net).
        bool guest;
        Link::State link;
        std::string peer;
        uint32_t netIn, netOut, silentMs;
        std::string message;  // the last thing worth telling, for a few seconds
        uint32_t messageAt;
        // The channel (0.6.0).
        Link::Stats stats;
        Link::Refusal refusal;
        std::string why, code, peerName, peerAddr;
        uint64_t peerModel;
        // S1.10: how the partner is reached, and whether the invite code vouched for the host's key.
        PathKind path = PathKind::Unknown;
        bool verified = false;
        // S1.3: both sides and how they compare (filled while connected or refused).
        PeerInfo meInfo, peerInfo;
        std::vector<Check> checks;
        Fit fit = Fit::Unknown;
        // S1.5 roles: who plays whom, the swap.
        Lead myLead = Lead::None, peerLead = Lead::None;
        bool swapAsked = false, swapPeerAsked = false, swapNear = false;
        float swapHold = 0;      // 0..1 while the key is held
        uint32_t swapLeftMs = 0;  // the open ask waits this much longer
        uint32_t swaps = 0;
        game::Body::Info body;    // S2.1: own body lifecycle, backup & weapon transfer status
        float sendHz = 0, paceScale = 1;  // S1.8: your figure's rate now, the congestion factor
        bool congested = false;
        uint32_t slowdowns = 0;
        bool peerPaused = false;  // S1.7: the partner's game runs no scripts (pause menu, loading)
        bool paused = false;      // ours did not either, a moment ago
        bool encrypted, flying;
        uint16_t port;
        bool probing;
        float probeDone;  // 0..1
        std::string probeResult;
        bool probeOk;
        uint32_t probeAt;  // when the result came
        // S1.9 diagnostics.
        TrafficSec diagSec;
        bool diagHaveSec = false;
        SyncReport sync;
        ResyncStats resyncStats{};
        PerfGovernorStats perfStats{};
        bool netLogOn = false;
        std::string netLogFile;
        int simLine = 0;
        // S2.7 vitals (health, body-part armour, stamina; consumed by nametag, F4 card and future S10.8 HUD).
        VitalsState myVitals;
        bool myVitalsValid = false;
        VitalsState peerVitals;
        bool peerVitalsValid = false;
        bool peerVitalsDetailed = false;
        uint32_t peerDamagedAgeMs = 0xFFFFFFFFu;
        // S2.6 appearance (outfit hash, equipped kits, dirt/wetness/sweat/blood).
        game::AppearanceSync::Info appearance;
        // S3.1 shared world (shared vehicles, peds, objects, pickups, missions, handoffs).
        game::SharedWorld::Info entities;
        // S3.4 police & wanted sync (proximity-coupled or independent).
        game::WantedController::Info wanted;
        // S3.5/S3.6 doors, pickups & destructible props.
        game::WorldPropController::Info worldProps;
        // S3.7 explosions, script fires & entity fires.
        game::ExplosionController::Info explosions;
        // S5.2-S5.4 aiming, shot replay and projectiles (stats merged with the puppet's).
        game::GunplayController::Info gunplay;
        AimMode puppetAim = AimMode::Off;
        // S5.5/S5.6/S5.7/S5.9 authoritative hit & damage sync, friendly fire & melee sync.
        game::DamageController::Info damage;
        // S5.8/S5.10 downed/revive/co-op respawn & reload sync state.
        game::DownedController::Info downed;
        // S3.9 runtime world state (IPLs, interior entity sets & story flow digest).
        game::WorldStateController::Info worldState;
        // S3.10 streaming, distance parking & 1 Hz far-range presence.
        game::StreamingManager::Info streaming;
        // S10 blip, waypoint, chat and the partner HUD's numbers.
        game::PartnerComms::Info comms;
        // S4.2/S4.3 passenger boarding, drive-by & cooperative driver swap.
        game::VehicleController::Info vehicles;
        // S4.4-S4.7 vehicle damage, lights/horn, live appearance & type profiles.
        game::VehicleDetailController::Info vehDetail;
        // S4.9/S4.10 personal vehicle bring-along, access control & NPC carjacking.
        game::VehOwnerController::Info vehOwner;
        // S6.1-S6.5 co-op store robberies, hostages, loot splitting & hideout escape.
        game::RobberyController::Info robbery;
        // S7.1/S7.6/S7.7 cash, guest co-op profile, shared safehouses/garages & inventory items.
        game::EconomyController::Info economy;
        // S7.2/S7.4/S7.5/S7.6 shops, weapon attachments, workshops, cooperative sleep & 4-slot garage.
        game::ShopController::Info shops;
        // S8.2/S8.3/S8.5/S8.10 co-op mission start, far mission range, switch mode & coordinated save sync.
        game::MissionController::Info mission;
        // S8.6 story/mission dialogues, subtitles, phone calls & optional puppet speech replay.
        game::DialogueController::Info dialogue;
        // S8.1*/S8.4*/S8.7/S8.8/S8.9 save guard/staging, companion hints, cutscenes, objectives & solo spectate.
        game::StoryCoopController::Info storyCoop;
        // S9.2/S9.3 interiors, portal-tracker refresh & parallel side activities.
        game::PresenceController::Info presence;
        // S11.2/S11.3 SkyCam switch filter/audio & smooth alpha/fade transitions.
        game::PresentationController::Info presentation;
        // S14: Native target-focus interactions (LT menu, Native-Anchor HUD, Ev::Interaction = 32).
        InteractionConfig interactionCfg;
        InteractionFrame interactionFrame;
        InteractionStats interactionStats;
        // S16: Interactive Map UI, dual waypoints, passenger adoption & Pause-Map HUD guard (Ev::MapUi = 33).
        MapUiConfig mapUiCfg;
        MapUiHudState mapUiHud;
        MapUiStats mapUiStats;
        // S15: In-Game Smartphone, BuckMe Co-op & Cross-Save Trade Bridge (Ev::PhoneTrade = 34).
        PhoneTradeView phoneTrade{};
        // Pre-connect save reminder, Jason/Lucia switch readiness & two-tier experimental unlock.
        PreflightSnapshot preflight{};
        uint8_t peerCoopFlags = 0;
        // S2.5 Look & Head, S2.8 Ambient Speech & S8.5* Switch Guard telemetry.
        bool lookEnabled = true;
        LookStats lookStats{};
        bool speechEnabled = true;
        SpeechStats speechStats{};
        uint32_t switchSoloBlocked = 0;
        // S2.4 active local & partner pose (gestures / interactions).
        Pose myPose = Pose::Off, peerPose = Pose::Off;
        StoryView story{};
        uint32_t storyGeneration = 0;
        bool myHandsUp = false;
    };
    const Status& status() const { return status_; }

private:
    void start(Source s);
    void stop();
    // TEXT to LuzHook.log and the status; POPUP: also as a Luz message (TONE: 0 info, 1 good, 2 warning, 3 error).
    void say(const std::string& text, bool popup = false, int tone = 0);
    PeerInfo whoAmI();
    void takeEvent(const std::vector<uint8_t>& msg, uint32_t now);
    void flushNet(uint32_t now, uint64_t nowUs);
    void probeTick(uint32_t now);
    void sendLocal(uint32_t now);
    void feedFile(uint32_t now);
    void receive(uint32_t now);
    void take(const std::vector<uint8_t>& pkt, uint32_t now);  // one state message into the buffers
    void pollNet(uint32_t now, bool& justConnected);
    void pumpUdp(uint32_t now, uint64_t nowUs);
    void sendUdp(Addr to, const std::vector<uint8_t>& data, uint32_t now);
    void reset();  // a new peer, a lost one: the puppet starts afresh
    bool peerPosition(Vec3& out, bool* inVehicle) const;  // newest ped state, or the far presence
    void tickComms(uint32_t now);
    void sendWorld(uint32_t now);
    void applyPeerPauseState(bool paused, uint32_t now);
    void handlePeerVitalEdge(VitalEdge edge, uint32_t now);
    void draw(uint32_t now);
    LocalSyncState buildSyncState(uint32_t now);
    void openNetLog();
    void closeNetLog();

    std::wstring dir_, ini_;
    Source source_ = Source::Off;
    game::PuppetMode mode_ = game::PuppetMode::Velocity;
    int net_ = 2;
    uint32_t followMs_ = 2000;  // how far behind you the live ghost walks
    uint32_t sendEveryMs_ = 33;

    game::LocalReader reader_;
    game::GestureReader gestures_;
    AnimationSender animSender_;
    AnimationTrack animTrack_;
    Pose lastPeerPose_ = Pose::Off;
    game::Puppet puppet_;
    game::SharedWorld shared_;
    SimNet line_;
    Move sentMove_ = Move::Still;
    StateBuffer<PedState> peds_;
    StateBuffer<VehicleState> vehicles_;
    std::vector<CombatState> combat_;  // received, applied when the playout reaches their time
    Playout playout_;
    uint32_t nextSend_ = 0;

    bool recording_ = false;
    Recording rec_;
    uint32_t recStart_ = 0;

    Recording file_;
    size_t fileNext_ = 0;
    uint32_t fileStartLocal_ = 0, fileStartNow_ = 0;

    bool adopt_ = true;      // [ghost] puppet
    bool wake_ = false;
    uint32_t wakeAt_ = 0;  // when a parked lead was told to come into the world
    uint32_t lostAt_ = 0;  // when the puppet was last found gone
    bool wantSpawn_ = false;
    Status status_{};

    // The link (M2), settings [net].
    bool guest_ = false;           // role=join
    std::string netHost_;          // host=, whom a guest calls
    uint16_t netPort_ = kDefaultPort;
    uint32_t netDelayMs_ = 90;     // delay= playout over a real line (adaptive 75..160 ms unless set in INI)
    bool delayCustom_ = false;
    float peerIntervalMs_ = 55.f;  // EWMA of peer ped state interval (adapts to 18 Hz VODKA vs 30 Hz)
    uint32_t lastPeerStateTimeMs_ = 0;
    Udp udp_;
    Link link_;
    Meeting meet_;                       // S1.10
    std::vector<Link::Out> meetOut_;
    bool keepMapping_ = false;           // another host() follows: the router keeps the port open
    uint32_t wrongKeySeen_ = 0;
    bool punchCode(const std::string& code);
    // S1.11 (rooms.cpp).
    bool roomTarget(const std::string& target, bool hosting, bool keepKey);
    bool seekRoom(const RoomKey& key, const std::string& tag);
    void stepRoom(uint32_t now);  // pollNet, under netLock_: the host answered
    void onFriendEvent(const FriendEvent& e);
    void sayFriendHello();        // on connecting
    void loadFriends();
    void saveFriends() const;
    std::string roomCode_, roomFriendName_;
    bool roomSeeking_ = false;
    PlayerId playerId_{};
    std::vector<Friend> friends_;
    bool friendsOn_ = true;  // [friends] remember
    PlayerId peerFriendId_{};
    bool peerFriendKnown_ = false;
    // S1.11b friends online (rooms.cpp). friendNet_, friendUdp_ and friendEvents_ under friendLock_ (I/O thread +
    // fiber); never take netLock_ while holding it.
    mutable std::mutex friendLock_;
    FriendNet friendNet_;
    Udp friendUdp_;
    std::vector<FriendNet::Event> friendEvents_;
    bool friendsOnline_ = true;           // [friends] online
    std::atomic<bool> friendNetWanted_{false};
    bool friendDhtSet_ = false;
    uint32_t friendIoAt_ = 0, friendSelfAt_ = 0, friendDhtAskedAt_ = 0, friendOpenTriedAt_ = 0;
    struct Knock {
        Addr to = 0;
        RoomKey key{};
        uint32_t until = 0, lastAt = 0;
    };
    std::vector<Knock> knocks_;           // under netLock_: the game socket opens the way to a joining friend
    PlayerId joinAskFor_{};
    bool joinAsking_ = false;
    uint32_t joinAskAt_ = 0;
    uint16_t friendPortLogged_ = 0;
    void tickFriends(uint32_t now);       // fiber: status, events
    void friendsChanged();                // the list changed: FriendNet hears of it
    void onFriendNetEvent(const FriendNet::Event& e);
    bool joinFriend(const PlayerId& id);
    bool joinByInvite(const std::string& code, Addr from, uint32_t now);  // under netLock_
    std::string friendName(const PlayerId& id) const;
    uint32_t linkGen_ = 0;
    uint32_t nextWorld_ = 0;  // host: when the world goes out next
    bool worldSaid_ = false;
    SkyCam sky_;              // the flight when you join (0.5.0)
    bool landPending_ = false;  // up in the sky, to be put beside the host
    bool customLandPending_ = false;
    Vec3 customLandPos_{};
    bool previewSkyPending_ = false;
    bool disconnectFadePending_ = false;
    void landBesideHost();
    Link::State linkWas_ = Link::State::Off;
    std::string name_;            // [net] name
    std::vector<ModInfo> mods_, peerMods_;
    std::recursive_mutex netLock_;            // protects link_, udp_, meet_, netSimIn/Out between script fiber and netIoThread
    std::atomic<bool> netActive_{false};      // true while Source::Net socket is open
    std::atomic<bool> netConnected_{false};   // true while Link::State::Connected
    void* netWakeEvent_ = nullptr;            // auto-reset Win32 event waking netIoThread on session start
    bool checksDirty_ = true;
    uint64_t checksMeModel_ = 0;
    uint32_t checksRefreshedAt_ = 0;
    uint32_t lastSlowTickLogAt_ = 0;
    bool pausedSent_ = false;     // we told the partner "paused"
    uint64_t lastResumeTick64_ = 0;  // updated inside netLock_ on every fiber pollNet() to prevent Pause TOCTOU flaps
    PauseDebouncer peerPause_;       // 1.2: suppresses transient <400 ms remote pause flaps
    uint32_t droppedAt_ = 0;         // the connection went (S1.7: the body waits for a reconnect)
    bool resumeOn_ = true;        // [net] resume
    Pacer pacer_;                 // S1.8: rates and congestion control
    FrameBudgetGovernor perf_;    // S12.5: priority-tiered sampling & soft frame-budget governor
    uint32_t uploadKb_ = 0;       // [net] upload, kB/s, 0: none
    float selfHz_ = 30.f;
    uint64_t sentPedModel_ = 0, sentVehModel_ = 0;  // the model sent last, and when (once a second at least)
    uint32_t sentPedModelAt_ = 0, sentVehModelAt_ = 0;
    uint16_t sentVehId_ = 0;
    uint64_t peerPedModel_ = 0, peerVehModel_ = 0;  // the partner's, for states without one
    uint16_t peerVehId_ = 0;
    uint32_t speechChecked_ = 0;  // S2.8: your figure's last line, polled every 100 ms
    int speechLogs_ = 0;
    bool speechOn_ = true;  // [ghost] speech=1 (S2.8 repaired via speechParamHash + allowRepeat)
    SpeechSync speech_;
    ResyncController resync_;  // S12.6 automatic + manual desync self-healing on Ev::Resync (26)
    void sendSpeech(uint32_t now);
    void rememberSession(bool hosting, const std::string& addr);
    void rolesTick(uint32_t now);
    Roles roles_;
    StorySession story_;
    bool storyAutoOfferTried_ = false;
    bool storyAutoStaged_ = false;
    bool offerHostStoryAuto(uint32_t now);
    bool wheelGuard_ = true;
    uint32_t switchSoloBlocked_ = 0;
    uint32_t lastSwitchBlockNotifyAt_ = 0;
    game::Body body_;
    uint32_t connectedAt_ = 0;    // S2.1: lets SkyCam wait briefly for RoleEvent::Assign before descending
    uint32_t holdSince_ = 0;     // the swap key held since (0: not)
    bool holdDone_ = false;
    bool peerHaveMods_ = false;
    uint8_t peerCoopFlags_ = 0;
    uint32_t turnedSeen_ = 0;
    uint32_t lastWeather_ = 0;    // host: the weather last sent as an event
    // The channel test.
    uint32_t probeRun_ = 0, probeStart_ = 0, probeNext_ = 0;
    bool probing_ = false, probeOrder_ = true, probeBlobOk_ = false;
    std::string probeResult_;
    bool probeOk_ = false;
    uint32_t probeAt_ = 0;
    static constexpr uint32_t kProbes = 200, kProbeBlob = 64 * 1024;
    // S1.9: per-second traffic log, desync monitor, optional CSV file and real-session simulated line.
    TrafficLog traffic_;
    SyncMonitor sync_;
    SimNet netSimIn_{kNetProfiles[0], 0x19A45C11u};
    SimNet netSimOut_{kNetProfiles[0], 0x73E92B05u};
    int simLine_ = 0;
    bool netLogOn_ = false;
    FILE* netLogFp_ = nullptr;
    std::string netLogName_;
    uint32_t netLogFlushAt_ = 0;
    float renderedSpeed_ = 0;
    uint32_t lastDrawNowMs_ = 0;
    uint32_t lastPeerSampleMs_ = 0;
    Vec3 lastPuppetRenderedPos_{};
    uint32_t worldCacheAt_ = 0;
    uint16_t worldCacheMin_ = kUnknownWorldMin;
    uint32_t worldCacheWeather_ = 0;
    // S2.7 vitals sender & receiver tracker.
    VitalsSender vitalsSender_;
    VitalsTracker peerVitals_;
    VitalsState myVitals_{};
    bool myVitalsValid_ = false;
    // S2.6 appearance reader, change detector & puppet applier.
    game::AppearanceSync appearance_;
    // S3.4 realistic co-op wanted & police controller.
    game::WantedController wanted_;
    // S3.5/S3.6 doors, pickups & destructible props controller.
    game::WorldPropController worldProps_;
    // S3.7 explosions & fire controller.
    game::ExplosionController explosions_;
    // S5.2-S5.4 aiming settings and projectiles seen by both.
    game::GunplayController gunplay_;
    game::GunplayController::Info gunplayInfo() const;  // the controller's numbers plus the puppet's
    // S5.5/S5.6/S5.7/S5.9 authoritative hit & damage sync, friendly fire & melee sync.
    game::DamageController damage_;
    // S5.8/S5.10 downed/bleedout/revive/co-op respawn & reload sync controller.
    game::DownedController downed_;
    bool reviveHeld_ = false;
    bool giveUpHeld_ = false;
    // S3.9 runtime world state (IPLs & interior entity sets) controller.
    game::WorldStateController worldState_;
    // S3.10 streaming, collision pre-load & 1 Hz far-range presence manager.
    game::StreamingManager streaming_;
    // S10 partner blip, shared waypoint, text chat.
    game::PartnerComms comms_;
    // S4.2/S4.3 passenger boarding, drive-by & driver swap controller.
    game::VehicleController vehCtrl_;
    // S4.4-S4.7 vehicle damage, lights/horn, live appearance & type profiles controller.
    game::VehicleDetailController vehDetail_;
    // S4.9/S4.10 personal vehicle & NPC carjacking controller.
    game::VehOwnerController vehOwner_;
    // S6.1-S6.5 co-op store robberies, hostages, loot splitting & hideout escape controller.
    game::RobberyController robbery_;
    // S7.1/S7.6/S7.7 cash, guest co-op profile, shared safehouses/garages & inventory controller.
    game::EconomyController economy_;
    // S7.2/S7.4/S7.5/S7.6 shops, weapon attachments, workshops, cooperative sleep & 4-slot garage controller.
    game::ShopController shops_;
    // S8.2/S8.3/S8.5/S8.10 co-op mission start, far mission range, switch mode & save sync controller.
    game::MissionController mission_;
    // S8.6 co-op dialogues, subtitles, phone calls & puppet speech replay controller.
    game::DialogueController dialogue_;
    // S8.1*/S8.4*/S8.7/S8.8/S8.9 story co-op controller.
    game::StoryCoopController storyCoop_;
    // S9.2/S9.3 interiors, portal-tracker refresh & parallel side activities controller.
    game::PresenceController presence_;
    // S11.2/S11.3 SkyCam switch filter/audio & smooth alpha/fade transitions controller.
    game::PresentationController presentation_;
    // Pre-connect save reminder, Jason/Lucia story-switch readiness & two-tier experimental unlock.
    game::PreflightManager preflight_;
    // S14: Native target-focus interaction bridge & resolver (Ev::Interaction = 32).
    InteractionPlugin interaction_;
    InteractionKeyState intKeys_{};
    bool intCardOpen_ = false;
    bool intChatOpen_ = false;
    // S16: Interactive Map UI, independent dual waypoints, passenger minimap adoption & FollowPartner (Ev::MapUi = 33).
    game::MapUiController mapUi_;
    bool hasMapProbe_ = false;
    PauseMapProbeSnapshot mapProbe_{};
    MapHoverTarget mapHover_ = MapHoverTarget::None;
    // S15: In-Game Smartphone, BuckMe Co-op & Cross-Save Trade Bridge (Ev::PhoneTrade = 34).
    game::PhoneTradeController phoneTrade_;
};

}  // namespace luzlink
