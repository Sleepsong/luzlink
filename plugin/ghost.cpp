#include "ghost.h"
#include "luzlink/motion.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <ctime>

#include "luzlink/wire.h"
#include "notify.h"
#include "safe_ecs.h"

namespace luzlink {

namespace {
// The card's language: German when Windows shows German (as Luz decides).
bool german() {
    static const bool de = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_GERMAN;
    return de;
}
}  // namespace

namespace {

int iniInt(const std::wstring& ini, const wchar_t* section, const wchar_t* key, int def) {
    return static_cast<int>(GetPrivateProfileIntW(section, key, def, ini.c_str()));
}

std::wstring stamp() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t b[32];
    swprintf_s(b, L"%04u%02u%02u-%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return b;
}

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

// The newest ghost-*.lzlg in DIR (the names sort by time).
std::wstring newestRecording(const std::wstring& dir) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\ghost-*.lzlg").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::wstring best;
    do {
        if (best.empty() || wcscmp(fd.cFileName, best.c_str()) > 0) best = fd.cFileName;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return best.empty() ? best : dir + L"\\" + best;
}

// Keeps at most KEEP newest files matching PATTERN in DIR (names sort chronologically by timestamp).
void pruneOldFiles(const std::wstring& dir, const wchar_t* pattern, size_t keep) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\" + pattern).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    std::vector<std::wstring> names;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) names.push_back(fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (names.size() <= keep) return;
    std::sort(names.begin(), names.end());
    for (size_t i = 0; i + keep < names.size(); i++) DeleteFileW((dir + L"\\" + names[i]).c_str());
}

}  // namespace

void Ghost::load(const std::wstring& home) {
    dir_ = home + L"\\LuzLink";
    CreateDirectoryW(dir_.c_str(), nullptr);
    ini_ = home + L"\\settings\\LuzLink.ini";
    resumeOn_ = iniInt(ini_, L"net", L"resume", 1) != 0;
    followMs_ = static_cast<uint32_t>(std::clamp(iniInt(ini_, L"ghost", L"follow", 2000), 0, 10000));
    mode_ = static_cast<game::PuppetMode>(
        std::clamp(iniInt(ini_, L"ghost", L"mode", 1), 0, static_cast<int>(game::PuppetMode::Count) - 1));
    net_ = std::clamp(iniInt(ini_, L"ghost", L"net", 2), 0, kNetProfileCount - 1);
    const int hz = std::clamp(iniInt(ini_, L"ghost", L"rate", 30), 5, 60);
    // puppet: 1 the game's own other lead (VI_GET_SECONDARY_PLAYER_PED) while it is in the world, else LuzLink's own;
    // 0 always LuzLink's own. A spawned lead is fully dressed once shown (T32; T07 saw it hidden, alpha 0).
    adopt_ = iniInt(ini_, L"ghost", L"puppet", 1) != 0;
    wheelGuard_ = iniInt(ini_, L"story", L"wheel", 1) != 0;
    reader_.holdCover = iniInt(ini_, L"ghost", L"cover", 0) != 0;
    puppet_.detailOptions(iniInt(ini_, L"ghost", L"crouch", 1) != 0, reader_.holdCover,
                          iniInt(ini_, L"ghost", L"ragdoll", 1) != 0);
    // wake: 1 tries to bring a parked lead into the world (schedule 0, despawn, spawn; T26). Off by default: it
    // worked after a load, but with the story keeping the lead away (T28) it gave a new shell again, and it changes
    // the lead's schedule.
    wake_ = iniInt(ini_, L"ghost", L"wake", 0) != 0;
    game::setLook(iniInt(ini_, L"ghost", L"look", 1) != 0);
    speechOn_ = iniInt(ini_, L"ghost", L"speech", 1) != 0;
    {
        SpeechConfig sc{};
        sc.enabled = speechOn_;
        speech_.configure(sc);
    }
    sendEveryMs_ = static_cast<uint32_t>(1000 / hz);
    selfHz_ = static_cast<float>(hz);
    uploadKb_ = static_cast<uint32_t>(std::clamp(iniInt(ini_, L"net", L"upload", 0), 0, 10000));
    pacer_.configure(selfHz_, uploadKb_ * 1000);
    link_.setStateBudget(uploadKb_ * 1000);
    // [net] role=host|join, host=<ip or name of the host> (join), port=27315, delay=120 (ms the partner is shown late)
    wchar_t b[512] = {};
    GetPrivateProfileStringW(L"net", L"host", L"", b, 512, ini_.c_str());  // the last host joined (or invite code)
    netHost_ = narrow(b);
    meet_.load(dir_, ini_);
    loadFriends();  // S1.11
    netPort_ = static_cast<uint16_t>(std::clamp(iniInt(ini_, L"net", L"port", kDefaultPort), 1024, 65535));
    const int rawDelay = iniInt(ini_, L"net", L"delay", -1);
    delayCustom_ = rawDelay >= 30;
    netDelayMs_ = delayCustom_ ? static_cast<uint32_t>(std::clamp(rawDelay, 30, 1000)) : 90u;
    udp_.prepareEvent();
    GetPrivateProfileStringW(L"net", L"name", L"", b, 256, ini_.c_str());
    name_ = narrow(b).substr(0, 32);
    line_.setProfile(kNetProfiles[net_]);
    link_.setTrafficLog(&traffic_);
    const uint32_t now = game::nowMs();
    traffic_.reset(now);
    sync_.reset(now);
    resync_.reset(now);
    netLogOn_ = iniInt(ini_, L"diag", L"netlog", 0) != 0;
    body_.load(ini_);
    gestures_.load(ini_);
    appearance_.load(ini_);
    shared_.load(ini_);
    wanted_.load(ini_);
    worldProps_.load(ini_);
    explosions_.load(ini_);
    gunplay_.load(ini_);
    puppet_.setAimOptions(gunplay_.config().aim, gunplay_.config().armIk);
    damage_.load(ini_);
    shared_.setOnOwnedPedDied([this](NetId id, Vec3 pos, Vec3 vel) { damage_.onOwnedPedDied(id, pos, vel); });
    downed_.load(ini_);
    worldState_.load(ini_);
    streaming_.load(ini_);
    comms_.load(ini_);
    vehCtrl_.load(ini_);
    vehDetail_.load(ini_);
    vehOwner_.load(dir_, ini_);
    robbery_.load(ini_);
    economy_.load(dir_, ini_);
    shops_.load(dir_, ini_);
    mission_.load(ini_);
    dialogue_.load(ini_);
    wheelGuard_ = mission_.config().wheelGuard;
    storyCoop_.load(dir_, ini_);
    presence_.load(ini_);
    presentation_.load(ini_);
    interaction_.load(ini_, german());
    mapUi_.load(ini_, german());
    phoneTrade_.load(dir_, ini_, german());
    preflight_.load(home, ini_);
    worldProps_.setCashHook([this](uint32_t itemHash, uint32_t amount, Vec3 pos) {
        economy_.onPickupCashGrant(itemHash, amount, pos, game::nowMs());
    });
    shared_.setVehicleDetailOptions(vehDetail_.config().typeProfiles, vehDetail_.config().liveAppearance,
                                    [this]() { vehDetail_.noteAppearanceUpdate(); });
}

void Ghost::say(const std::string& text, bool popup, int tone) {
    status_.message = text;
    status_.messageAt = game::nowMs();
    logLine(("LuzLink: " + text).c_str());
    notify(text, tone, popup);
}

PeerInfo Ghost::whoAmI() {
    PeerInfo p;
    p.session = (static_cast<uint32_t>(GetTickCount64()) * 2654435761u) ^ (GetCurrentProcessId() | 1u);
    p.build = getGameVersion();
    p.hook = getHookVersion();
    const Entity me = PLAYER::PLAYER_PED_ID();
    p.model = me.valid() ? game::modelOf(me) : 0;
    p.name = name_;
    p.version = kLinkVersion;
    return p;
}

void Ghost::start(Source s) {
    stop();
    source_ = s;
    playout_.setDelay(s == Source::Live ? followMs_ + 100 : s == Source::Net ? netDelayMs_ : 100);
    nextSend_ = 0;
    wantSpawn_ = true;
}

void Ghost::stop() {
    animTrack_.clear();
    animSender_ = {};
    lastPeerPose_ = Pose::Off;
    vitalsSender_.reset();
    peerVitals_.reset();
    appearance_.reset();
    interaction_.onLeave();
    mapUi_.reset();
    phoneTrade_.onDisconnect(game::activeLocalPed(), game::nowMs(),
                             [this](const std::string& text, bool pop, int tone) { say(text, pop, tone); });
    if (source_ == Source::Net) {
        std::lock_guard<std::recursive_mutex> lock(netLock_);
        netActive_.store(false, std::memory_order_release);
        netConnected_.store(false, std::memory_order_release);
        link_.stop();  // a Bye, so the other one knows at once
        for (auto& o : link_.outbox()) udp_.send(o.to, o.data);
        link_.outbox().clear();
        udp_.close();
        linkWas_ = Link::State::Off;
        source_ = Source::Off;
        meet_.end();
        if (!keepMapping_) meet_.release();  // S1.10: the router closes the port again
    }
    roomSeeking_ = false;  // S1.11
    joinAsking_ = false;
    joinAskFor_ = PlayerId{};
    knocks_.clear();
    roomCode_.clear();
    roomFriendName_.clear();
    peerFriendKnown_ = false;
    game::releasePrewarmedModels();
    checksDirty_ = true;
    checksRefreshedAt_ = 0;
    netSimIn_.clear();
    netSimOut_.clear();
    closeNetLog();
    story_.start(false);
    wanted_.reset(!guest_, game::nowMs(), puppet_.ped());
    worldProps_.reset(!guest_, false);
    explosions_.reset(!guest_);
    gunplay_.reset();
    damage_.reset(!guest_, game::nowMs());
    downed_.onDisconnect(game::nowMs());
    worldState_.reset(!guest_);
    streaming_.reset();
    comms_.reset();
    vehCtrl_.reset(game::nowMs());
    vehDetail_.reset();
    vehOwner_.reset(!guest_, game::nowMs());
    robbery_.reset(!guest_, game::nowMs());
    economy_.onLeave(game::nowMs());
    mission_.onLeave(game::nowMs());
    dialogue_.onLeave(game::nowMs());
    shared_.setMissionRange(false);
    storyCoop_.onLeave(game::nowMs());
    presence_.onLeave(game::nowMs(), puppet_.ped());
    presentation_.onLeave();
    disconnectFadePending_ = false;
    previewSkyPending_ = false;
    shops_.reset(!guest_, game::nowMs());
    if (puppet_.ped().valid() && puppet_.ped() == body_.original()) puppet_.release();  // the player takes it back
    puppet_.destroy();
    shared_.reset(!guest_, false);
    roles_.stop();
    body_.restore();  // back into the game's own lead the session began with (delayed safely if dead/cutscene)
    peds_.clear();
    vehicles_.clear();
    combat_.clear();
    line_.clear();
    playout_.reset();
    source_ = Source::Off;
    wantSpawn_ = false;
}

void Ghost::storyAction(uint32_t generation, bool accept) {
    // Bind consent to this session. Keep disk access outside the network lock.
    std::unique_lock<std::recursive_mutex> lock(netLock_);
    if (source_!=Source::Net || link_.state()!=Link::State::Connected || !link_.encrypted() ||
        story_.view().switching || status_.peerPaused) return;
    if (generation!=link_.generation() || guest_!=accept) return;
    if (guest_ ? story_.view().phase!=StoryPhase::Offered : story_.view().phase!=StoryPhase::Idle) return;
    const auto session=link_.peerSession();
    const bool guest=guest_;
    lock.unlock();
    StoryBytes bytes;
    bool ok=false;
    if (guest) ok=savesBackup("before-luzlink-story")!=0;
    else {
        char path[4096]{};
        const int n=getSavesPath(path,sizeof(path));
        if (n>0 && n<int(sizeof(path))) bytes=readStorySlot(std::filesystem::path(std::u8string(path,path+n)));
        ok=!bytes.empty();
    }
    lock.lock();
    if (link_.state()!=Link::State::Connected || session!=link_.peerSession() || generation!=link_.generation() || guest!=guest_) return;
    const auto now=game::nowMs();
    if (!ok || !(guest ? story_.accept(now) : story_.offer(std::move(bytes),now)))
        say(german() ? "Story gestoppt. Spielstand oder Sicherung fehlt." : "Story stopped. Save or backup unavailable.",true,2);
}

bool Ghost::offerHostStoryAuto(uint32_t now) {
    // S8.1*/S3.9: Auto-offer the Host's committed SARC slot once per session when flow/story digests diverge.
    // Disk read happens strictly outside netLock_.
    std::unique_lock<std::recursive_mutex> lock(netLock_);
    if (source_ != Source::Net || link_.state() != Link::State::Connected || !link_.encrypted() || guest_ ||
        storyAutoOfferTried_ || story_.view().switching || status_.peerPaused ||
        story_.view().phase != StoryPhase::Idle || !storyCoop_.config().saveStaging) {
        return false;
    }
    const auto scStats = storyCoop_.info(now).stats;
    const bool mismatch = worldState_.info().stats.storyMismatch ||
                          (scStats.flowDigestKnown && !scStats.flowDigestMatch);
    if (!mismatch) return false;
    storyAutoOfferTried_ = true;
    const auto session = link_.peerSession();
    const uint32_t gen = link_.generation();
    lock.unlock();

    char path[4096]{};
    const int n = getSavesPath(path, sizeof(path));
    StoryBytes bytes;
    if (n > 0 && n < int(sizeof(path))) {
        bytes = readStorySlot(std::filesystem::path(std::u8string(path, path + n)));
    }
    if (bytes.empty()) return false;

    lock.lock();
    if (source_ != Source::Net || link_.state() != Link::State::Connected || !link_.encrypted() || guest_ ||
        session != link_.peerSession() || gen != link_.generation() || story_.view().switching ||
        status_.peerPaused || story_.view().phase != StoryPhase::Idle) {
        return false;
    }
    if (!story_.offer(std::move(bytes), game::nowMs())) return false;
    say(german() ? "Story-Fortschritt weicht ab - Host-Spielstand automatisch bereitgestellt (F4 -> Story übernehmen)."
                 : "Story progress differs - Host save automatically offered (F4 -> Accept Story).",
        true, 0);
    return true;
}

void Ghost::handsUp() {
    const Entity me = game::activeLocalPed();
    bool allowLockon = false;
    if (me.valid() && ENTITY::DOES_ENTITY_EXIST(me)) {
        const uint32_t cur = WEAPON::GET_SELECTED_PED_WEAPON(me);
        const uint32_t unarmed = WEAPON::_GET_DEFAULT_UNARMED_WEAPON_HASH(me);
        allowLockon = (cur == 0 || cur == unarmed);
    }
    if (source_ == Source::File || sky_.active() || !gestures_.handsUp(game::nowMs(), allowLockon))
        say(german() ? "Geste gerade nicht möglich" : "Gesture unavailable right now", true, 2);
}

NetId Ghost::testShare(Entity car, uint32_t now) {
    if (const NetId known = shared_.idOf(car)) return known;
    std::lock_guard<std::recursive_mutex> lock(netLock_);
    return shared_.adopt(car, Thing::Vehicle, now, EntityPriority::PlayerVehicle, false, &link_);
}

void Ghost::toggleLive() {
    if (source_ == Source::Net) return;  // a test for one player: in a session it threw the partner out
    if (source_ == Source::Live) {
        stop();
        say("ghost off");
    } else {
        start(Source::Live);
        say("ghost on: it follows you " + std::to_string(followMs_ / 1000.f).substr(0, 3) + " s behind");
    }
}

bool Ghost::host(bool keepKey) {
    keepMapping_ = true;
    stop();
    keepMapping_ = false;
    guest_ = false;
    // The port, or the next free one: another program, or a socket a reload left behind, may hold it.
    const PeerInfo me = whoAmI();
    Beacon about;
    about.protocol = kProtocol;
    about.version = me.version;
    about.build = me.build;
    about.model = me.model;
    about.name = me.name;
    uint16_t openedPort = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(netLock_);
        bool open = false;
        for (int i = 0; i < 10 && !open; i++)
            open = udp_.open(static_cast<uint16_t>(netPort_ + i), meet_.socketFlags(true));
        if (!open) {
            say("network: " + udp_.error());
            meet_.release();
            return false;
        }
        start(Source::Net);
        wantSpawn_ = false;  // the puppet comes with the other player's first state
        meet_.host(link_, udp_.port(), keepKey, udp_.dualStack(), about, game::nowMs());
        wrongKeySeen_ = 0;
        link_.start(Link::Role::Host, 0, me, game::nowMs());
        linkGen_ = link_.generation();
        linkWas_ = link_.state();
        traffic_.reset(game::nowMs());
        sync_.reset(game::nowMs());
        resync_.reset(game::nowMs());
        openedPort = udp_.port();
        netConnected_.store(false, std::memory_order_release);
        netActive_.store(true, std::memory_order_release);
    }
    if (netWakeEvent_) SetEvent(static_cast<HANDLE>(netWakeEvent_));
    if (netLogOn_) openNetLog();
    traffic_.note(game::nowMs(), "hosting on port " + std::to_string(openedPort));
    say(german() ? "Sitzung offen (Port " + std::to_string(openedPort) + "): F4 zeigt den Einladungscode"
                 : "hosting on port " + std::to_string(openedPort) + ": F4 shows the invite code",
        true, 0);
    rememberSession(true, "");
    return true;
}

// The guest's return code, pasted by the host.
bool Ghost::punchCode(const std::string& code) {
    if (source_ != Source::Net || guest_) {
        say(german() ? "Das ist ein Antwortcode: den fügt der Host ein" : "that is a return code: the host pastes it", true, 2);
        return false;
    }
    std::lock_guard<std::recursive_mutex> lock(netLock_);
    if (!meet_.punch(code, game::nowMs())) {
        say(german() ? "Der Antwortcode passt nicht zu dieser Sitzung (oder ist unvollständig)"
                     : "that return code is damaged or belongs to another session",
            true, 3);
        return false;
    }
    traffic_.note(game::nowMs(), "connect: punching towards the guest's return code");
    say(german() ? "Verbindung zum Gast wird geöffnet" : "opening the way to the guest", true, 0);
    return true;
}

bool Ghost::join(const std::string& target) {
    if (looksLikeReturn(target)) return punchCode(target);
    // S1.11: a room (six digits, or "room:…") or a friend.
    if (target.rfind("friendjoin:", 0) == 0) {  // S1.11b: a friend's session, by their invite code on request
        PlayerId id{};
        return playerIdOf(target.substr(11), id) && joinFriend(id);
    }
    if (target.rfind("room:", 0) == 0 || target.rfind("friend:", 0) == 0) return roomTarget(target, false, false);
    if (const std::string digits = roomCodeIn(target); !digits.empty()) return roomTarget("room:" + digits, false, false);
    // S1.10: an invite code names several addresses and the host's key.
    const bool code = looksLikeInvite(target);
    Invite invite;
    Addr peer = 0;
    if (code) {
        if (!decodeInvite(target, invite)) {
            say(german() ? "Der Einladungscode ist unvollständig oder vertippt: nochmal kopieren"
                         : "the invite code is damaged: copy it again",
                true, 3);
            return false;
        }
    } else if (peer = resolveTarget(target, netPort_); !peer) {
        say("cannot find " + target, true, 3);
        return false;
    }
    stop();
    guest_ = true;
    const Entity me = PLAYER::PLAYER_PED_ID();
    const PeerInfo myInfo = whoAmI();
    std::vector<Candidate> calls;
    Addr relay = 0;
    {
        std::lock_guard<std::recursive_mutex> lock(netLock_);
        if (!udp_.open(0, meet_.socketFlags(false))) {
            say("network: " + udp_.error());
            return false;
        }
        if (code) {
            for (const Candidate& c : candidatesOf(invite.addrs)) {
                if (isAddr6(c.addr) && !udp_.dualStack()) continue;
                if (c.kind == PathKind::Relay) relay = c.addr;
                calls.push_back(c);
            }
            if (calls.empty()) {
                say(german() ? "Der Code enthält keine erreichbare Adresse"
                             : "the code holds no address this PC can reach",
                    true, 3);
                udp_.close();
                return false;
            }
        }
        netHost_ = target;
        start(Source::Net);
        wantSpawn_ = false;
        link_.setIdentity(nullptr);
        wrongKeySeen_ = 0;
        if (code) {
            link_.start(Link::Role::Guest, calls, myInfo, game::nowMs(), &invite.fp);
            meet_.guest(invite.fp, relay, udp_.port(), udp_.dualStack(), game::nowMs());
        } else {
            link_.start(Link::Role::Guest, peer, myInfo, game::nowMs());
        }
        linkGen_ = link_.generation();
        linkWas_ = link_.state();
        traffic_.reset(game::nowMs());
        sync_.reset(game::nowMs());
        resync_.reset(game::nowMs());
        netConnected_.store(false, std::memory_order_release);
        netActive_.store(true, std::memory_order_release);
    }
    if (netWakeEvent_) SetEvent(static_cast<HANDLE>(netWakeEvent_));
    WritePrivateProfileStringW(L"net", L"host", std::wstring(target.begin(), target.end()).c_str(), ini_.c_str());
    rememberSession(false, target);
    if (netLogOn_) openNetLog();
    const std::string whom = code ? "with the invite code (" + std::to_string(calls.size()) + " addresses)" : addrText(peer);
    traffic_.note(game::nowMs(), "joining " + whom);
    say("joining " + whom, true, 0);
    // Up over the city while it connects; down beside the host (landBesideHost), or where you were after 15 s.
    if (me.valid()) {
        sky_.start(game::fromGame(ENTITY::GET_ENTITY_COORDS(me, FALSE)));
        landPending_ = true;
    }
    return true;
}

// Up in the sky and the host's first state is in: you are put beside the host, unseen, and the camera comes down
// there. In a car, the car goes with you (beside the host's); on foot 2 m behind the host.
void Ghost::landBesideHost() {
    if (!landPending_ && !customLandPending_ && !previewSkyPending_) return;
    if (!sky_.active()) {  // it gave up (no answer in 15 s) or never flew
        landPending_ = false;
        customLandPending_ = false;
        previewSkyPending_ = false;
        return;
    }
    if (previewSkyPending_) {
        if (!sky_.waiting()) return;
        previewSkyPending_ = false;
        const game::LocalFrameCache& lf = game::localFrame();
        sky_.land(lf.meValid ? lf.myPos : Vec3{});
        return;
    }
    if (customLandPending_) {
        if (!sky_.waiting()) return;
        customLandPending_ = false;
        const game::LocalFrameCache& lf = game::localFrame();
        if (lf.meValid) {
            const Entity mover = lf.inVehicle && lf.myCar.valid() ? lf.myCar : lf.me;
            STREAMING::REQUEST_COLLISION_AT_COORD(game::toGame(customLandPos_));
            ENTITY::SET_ENTITY_COORDS(mover, game::toGame(customLandPos_), FALSE, FALSE, FALSE, FALSE, -1.f);
            game::beginLocalFrame(game::nowMs());
        }
        sky_.land(customLandPos_);
        say(german() ? "am Missionsziel gelandet" : "landed at mission objective");
        return;
    }
    const bool havePed = peds_.newest() != nullptr;
    const bool haveFar = streaming_.hasPeerFarPresence();
    const bool netConnected = [&]() {
        std::lock_guard<std::recursive_mutex> lock(netLock_);
        return link_.state() == Link::State::Connected;
    }();
    if (!sky_.waiting() || !netConnected || (!havePed && !haveFar)) return;
    // S2.1: wait briefly for RoleEvent::Assign so the guest transforms unseen in the sky before descending.
    const uint32_t now = game::nowMs();
    if (guest_ && body_.config().transformInSkyCam && roles_.active() && roles_.mine() == Lead::None &&
        connectedAt_ && timeDiff(now, connectedAt_) < 1200)
        return;
    landPending_ = false;
    Vec3 targetPos{};
    float targetHeading = 0.f;
    bool targetInVeh = false;
    if (havePed && (!haveFar || timeDiff(peds_.newest()->timeMs, streaming_.peerFarPresence().timeMs) >= 0)) {
        const PedState host = *peds_.newest();
        targetPos = host.pos;
        targetHeading = host.heading;
        targetInVeh = host.move == Move::Vehicle;
    } else {
        const FarPresenceState& fp = streaming_.peerFarPresence();
        targetPos = fp.pos;
        targetHeading = fp.heading;
        targetInVeh = (fp.flags & kFarFlagInVehicle) != 0;
    }
    const game::LocalFrameCache& lf = game::localFrame();
    if (!lf.meValid) {
        sky_.land(targetPos);
        return;
    }
    const Vec3 fwd{-std::sin(targetHeading), std::cos(targetHeading), 0};
    const Vec3 right{std::cos(targetHeading), std::sin(targetHeading), 0};
    const bool driving = lf.inVehicle && lf.myCar.valid();
    const Vec3 to = targetInVeh || driving ? targetPos + right * 4.f : targetPos - fwd * 2.f;
    const Entity mover = driving ? lf.myCar : lf.me;
    ENTITY::SET_ENTITY_COORDS(mover, game::toGame(to), FALSE, FALSE, FALSE, FALSE, -1.f);
    ENTITY::SET_ENTITY_HEADING(mover, targetHeading);
    game::beginLocalFrame(now);
    // Transform unseen while the camera is still 750 m above the city (S2.1).
    if (body_.config().transformInSkyCam && roles_.active() && roles_.mine() != Lead::None) rolesTick(now);
    sky_.land(to);
    say(guest_ ? "landed beside the host" : "landed beside your partner");
}

bool Ghost::flyToPartner() {
    const bool connected = [&]() {
        std::lock_guard<std::recursive_mutex> lock(netLock_);
        return link_.state() == Link::State::Connected;
    }();
    if (source_ != Source::Net || !connected ||
        (!peds_.newest() && !streaming_.hasPeerFarPresence()) || sky_.active())
        return false;
    const game::LocalFrameCache& lf = game::localFrame();
    if (!lf.meValid) return false;
    sky_.start(lf.myPos);
    landPending_ = true;
    customLandPending_ = false;
    return true;
}

bool Ghost::flyToPosition(Vec3 target) {
    const bool connected = [&]() {
        std::lock_guard<std::recursive_mutex> lock(netLock_);
        return link_.state() == Link::State::Connected;
    }();
    if (source_ != Source::Net || !connected || sky_.active()) return false;
    const game::LocalFrameCache& lf = game::localFrame();
    if (!lf.meValid) return false;
    sky_.start(lf.myPos);
    landPending_ = false;
    customLandPending_ = true;
    customLandPos_ = target;
    return true;
}

void Ghost::setName(const std::string& name) {
    name_ = name.substr(0, 32);
    WritePrivateProfileStringW(L"net", L"name", std::wstring(name_.begin(), name_.end()).c_str(), ini_.c_str());
    checksDirty_ = true;
    std::lock_guard<std::recursive_mutex> lock(netLock_);
    if (link_.state() == Link::State::Connected) {
        const game::LocalFrameCache& lf = game::localFrame();
        const uint64_t meModel = lf.meValid ? lf.myModel : 0;
        link_.post(encodeEvent(ProfileEvent{name_, meModel, 0x000600}));
    }
}

void Ghost::setPort(uint16_t port) {
    netPort_ = port;
    WritePrivateProfileStringW(L"net", L"port", std::to_wstring(port).c_str(), ini_.c_str());
}

bool Ghost::probe() {
    std::lock_guard<std::recursive_mutex> lock(netLock_);
    if (source_ != Source::Net || link_.state() != Link::State::Connected || probing_) return false;
    probeRun_ = (game::nowMs() * 2654435761u) | 1u;
    probeStart_ = game::nowMs();
    probeNext_ = 0;
    probing_ = true;
    probeOrder_ = true;
    probeBlobOk_ = false;
    probeResult_.clear();
    for (uint32_t i = 0; i < kProbes; i++) link_.post(encodeEvent(ProbeEvent{probeRun_, i, kProbes + 1, {}}, false));
    link_.post(encodeEvent(ProbeEvent{probeRun_, kProbes, kProbes + 1, probeBlob(probeRun_, kProbeBlob)}, false));
    say("channel test: 200 events and 64 KB sent");
    return true;
}

void Ghost::probeTick(uint32_t now) {
    if (!probing_) return;
    bool timedOut = false;
    {
        std::lock_guard<std::recursive_mutex> lock(netLock_);
        timedOut = link_.state() != Link::State::Connected || timeDiff(now, probeStart_) > 15000;
    }
    if (timedOut) {
        probing_ = false;
        probeOk_ = false;
        probeAt_ = now;
        probeResult_ = german() ? "keine Antwort: " + std::to_string(probeNext_) + " von " + std::to_string(kProbes + 1) + " kamen zurück"
                                : "no answer: " + std::to_string(probeNext_) + " of " + std::to_string(kProbes + 1) + " came back";
        say((german() ? "Kanal-Test fehlgeschlagen: " : "channel test failed: ") + probeResult_, true, 3);
    }
}

void Ghost::takeEvent(const std::vector<uint8_t>& msg, uint32_t now) {
    switch (static_cast<Ev>(eventKind(msg))) {
    case Ev::Animation: {
        Animation a;
        if (!status_.peerPaused && readAnimation(msg, a, true)) animTrack_.push(a);
        break;
    }
    case Ev::Motion: {
        MotionEvent e;
        // A retransmission fills a hole, never rewinds the clock or changes the model cache.
        if (decodeEvent(msg, e) && !status_.peerPaused &&
            motionInTime(playout_, now, e.ped.timeMs))
            peds_.push(e.ped);
        break;
    }
    case Ev::Friend: {  // S1.11
        FriendEvent fe;
        if (decodeEvent(msg, fe)) onFriendEvent(fe);
        break;
    }
    case Ev::Profile: {
        ProfileEvent p;
        if (!decodeEvent(msg, p)) return;
        const bool news = p.name != status_.peerName;
        status_.peerName = p.name;
        if (news && !p.name.empty()) say(p.name + " is " + game::leadName(p.model));
        peerMods_ = p.mods;
        peerHaveMods_ = p.haveMods;
        peerCoopFlags_ = p.coopFlags;
        checksDirty_ = true;
        if (p.model == game::kLeadA || p.model == game::kLeadB) game::prewarmModel64(p.model, now);
        // What differs, once the list is there: said once per connection (the card keeps showing it).
        const game::LocalFrameCache& lf = game::localFrame();
        PeerInfo mine = link_.me();
        mine.model = lf.meValid ? lf.myModel : mine.model;
        PeerInfo theirs = link_.peerInfo();
        if (p.model) theirs.model = p.model;
        auto cmp = compare(mine, theirs, mods_, peerMods_, peerHaveMods_, game::leadName);
        appendReadinessCheck(cmp, preflight_.localCoopFlags(), peerCoopFlags_);
        std::string warn;
        for (const Check& c : cmp) {
            if (c.fit != Fit::Warn) continue;
            if (!warn.empty()) warn += "; ";
            if (c.kind == Check::Kind::Leads) warn += german() ? "ihr spielt beide " + c.mine + ": einer sollte wechseln" : "you both play " + c.mine + ": one should switch";
            else if (c.kind == Check::Kind::Mods) warn += std::to_string(c.diff.size()) + (german() ? " Mods unterschiedlich" : " mods differ");
            else if (c.kind == Check::Kind::Hook) warn += "LuzHook " + c.mine + " / " + c.theirs;
            else if (c.kind == Check::Kind::Link) warn += "LuzLink " + c.mine + " / " + c.theirs;
            else if (c.kind == Check::Kind::Readiness) {
                warn += german() ? "Jason/Lucia-Wechsel noch nicht beidseitig im Storymodus frei (" +
                                       formatCoopFlagsShort(peerCoopFlags_, true) + ")"
                                 : "Jason/Lucia story switch not naturally unlocked on both sides (" +
                                       formatCoopFlagsShort(peerCoopFlags_, false) + ")";
            }
        }
        if (!warn.empty()) say((german() ? "Hinweis: " : "note: ") + warn, true, 2);
        break;
    }
    case Ev::SaveTransfer:
    case Ev::Cutscene: {
        CutsceneEvent ce;
        if (decodeEvent(msg, ce)) {
            storyCoop_.onCutsceneEvent(ce, now);
            traffic_.note(now, std::string("cutscene (S8.7): rx ") + cutsceneOpName(ce.op));
            break;
        }
        if (link_.encrypted() && story_.receive(msg,now) && guest_ &&
            eventKind(msg)==uint8_t(Ev::SaveTransfer) && story_.view().phase==StoryPhase::Offered)
            say(german() ? "Story-Kopie angeboten. Annahme über F4." : "Story copy offered. Accept in F4.",true,1);
        break;
    }
    case Ev::Role: {
        RoleEvent e;
        if (decodeEvent(msg, e) && !(story_.view().switching && e.kind==RoleEvent::Kind::Ask)) roles_.onEvent(e, now);
        break;
    }
    case Ev::World: {
        WorldState s;
        if (!decodeEvent(msg, s) || !guest_) return;
        const std::string did = game::applyWorld(s);
        if (!did.empty()) logLine(("LuzLink: world (event): " + did).c_str());
        break;
    }
    case Ev::Probe: {  // the other one tests the channel: everything back, as it came
        ProbeEvent p;
        if (decodeEvent(msg, p)) link_.post(encodeEvent(p, true));
        break;
    }
    case Ev::ProbeEcho: {
        ProbeEvent p;
        if (!decodeEvent(msg, p) || !probing_ || p.run != probeRun_) return;
        if (p.index != probeNext_) probeOrder_ = false;
        probeNext_++;
        if (p.index == kProbes) probeBlobOk_ = p.blob == probeBlob(probeRun_, kProbeBlob);
        if (probeNext_ == kProbes + 1) {
            probing_ = false;
            probeAt_ = now;
            probeOk_ = probeOrder_ && probeBlobOk_;
            char b[200];
            if (german())
                snprintf(b, sizeof(b), "%u von %u zurück%s, 64 KB %s, %u ms hin und zurück", probeNext_, kProbes + 1,
                         probeOrder_ ? " in Reihenfolge" : ", FALSCHE REIHENFOLGE", probeBlobOk_ ? "unverändert" : "BESCHÄDIGT",
                         now - probeStart_);
            else
                snprintf(b, sizeof(b), "%u of %u back%s, 64 KB %s, %u ms there and back", probeNext_, kProbes + 1,
                         probeOrder_ ? " in order" : " OUT OF ORDER", probeBlobOk_ ? "intact" : "DAMAGED",
                         now - probeStart_);
            probeResult_ = b;
            traffic_.note(now, std::string("channel test: ") + (probeOk_ ? "passed" : "FAILED") + " (" +
                                   std::to_string(now - probeStart_) + " ms)");
            say((german() ? "Kanal-Test: " : "channel test: ") + probeResult_, true, probeOk_ ? 1 : 3);
        }
        break;
    }
    case Ev::Speech: {  // S2.8: ambient speech filtered through SpeechSync (dedup, 35 m hearing range, rate limit)
        SpeechEvent e;
        if (!speechOn_ || !decodeEvent(msg, e) || !puppet_.alive() || sky_.active()) return;
        const PedState* newest = peds_.newest();
        if (newest && timeDiff(newest->timeMs, e.timeMs) > 2000) return;  // too late to say
        const game::LocalFrameCache& lf = game::localFrame();
        const float distM = lf.meValid ? length(puppet_.position() - lf.myPos) : 0.f;
        if (!speech_.onRemote(e, distM, now)) return;
        const bool ok = game::speak(puppet_.ped(), e.context, e.voiceHash);
        speech_.noteReplayResult(ok);
        if (speechLogs_ < 40) {
            speechLogs_++;
            char b[140];
            std::snprintf(b, sizeof b, "LuzLink: speech (S2.8): rx 0x%08X voice 0x%08X (%.1f m) -> %s", e.context,
                          e.voiceHash, distM, ok ? "played" : "silent");
            logLine(b);
        }
        break;
    }
    case Ev::Pause: {
        PauseEvent p;
        if (!decodeEvent(msg, p)) return;
        const auto edge = peerPause_.onEvent(p.paused, now);
        if (edge == PauseDebouncer::Edge::Paused) applyPeerPauseState(true, now);
        else if (edge == PauseDebouncer::Edge::Resumed) applyPeerPauseState(false, now);
        break;
    }
    case Ev::SyncCheck: {
        SyncCheckEvent sc;
        if (decodeEvent(msg, sc)) sync_.onRemoteCheck(now, sc, buildSyncState(now));
        break;
    }
    case Ev::Resync: {
        ResyncEvent re;
        if (!decodeEvent(msg, re)) break;
        if (re.op == ResyncOp::Request) {
            uint16_t resent = 0;
            if ((re.mask & kResyncWorld) && !guest_) {
                nextWorld_ = 0;
                lastWeather_ = 0;
                WorldState ws = game::readWorld(now);
                Writer w;
                encode(ws, w);
                link_.send(w.bytes(), priorityOf(Channel::World), 4);
                link_.post(encodeEvent(ws));
            }
            if ((re.mask & kResyncRoles) && !guest_ && roles_.active()) {
                RoleEvent ra;
                ra.kind = RoleEvent::Kind::Assign;
                ra.host = roles_.mine();
                ra.guest = roles_.theirs();
                ra.serial = roles_.swaps();
                link_.post(encodeEvent(ra));
            }
            if ((re.mask & kResyncWorldState) && !guest_) {
                WorldStateEvent reqSnap{};
                reqSnap.action = WorldStateAction::AckRequest;
                bool dummy = false;
                worldState_.onEvent(reqSnap, link_, now, &dummy);
            }
            if (re.mask & kResyncEntities) {
                resent = shared_.resyncOwnedForPeer(link_, re.entityIds);
                ResyncEvent sum;
                sum.op = ResyncOp::EntitySummary;
                sum.mask = kResyncEntities;
                sum.seq = re.seq;
                sum.entitiesResent = resent;
                sum.entityIds = shared_.visibleOwnedIds();
                link_.post(encodeEvent(sum));
            }
            if (re.mask & kResyncPositions) nextSend_ = 0;
            ResyncEvent ack;
            ack.op = ResyncOp::Ack;
            ack.mask = re.mask;
            ack.seq = re.seq;
            ack.entitiesResent = resent;
            link_.post(encodeEvent(ack));
            resync_.noteRequestReceived(re.mask, resent, now);
            traffic_.note(now, "resync (S12.6): served " + resyncMaskText(re.mask, false) + " (ent=" +
                                   std::to_string(resent) + ")");
        } else if (re.op == ResyncOp::EntitySummary) {
            const uint16_t pruned = shared_.pruneOrphanRemotes(re.entityIds);
            resync_.noteSummaryReceived(pruned, now);
            if (pruned > 0)
                traffic_.note(now, "resync (S12.6): pruned " + std::to_string(pruned) + " orphan remote entities");
        } else if (re.op == ResyncOp::Ack) {
            resync_.noteAckReceived(re.mask, re.entitiesResent, now);
            traffic_.note(now, "resync (S12.6): healed " + resyncMaskText(re.mask, false));
            say(german() ? "Desync abgeglichen (S12.6)" : "World resynced (S12.6)", false, 0);
        }
        break;
    }
    case Ev::Vitals: {
        VitalsEvent ve;
        if (!status_.peerPaused && decodeEvent(msg, ve))
            handlePeerVitalEdge(peerVitals_.onEvent(ve, now), now);
        break;
    }
    case Ev::Appearance: {
        AppearanceState ap;
        if (!status_.peerPaused && decodeAppearancePacket(msg, ap, true)) appearance_.onRemoteImmediate(ap, now);
        break;
    }
    case Ev::Wanted: {
        WantedEvent we;
        if (decodeEvent(msg, we)) wanted_.onEvent(we, now);
        break;
    }
    case Ev::WorldProp: {
        WorldPropEvent wpe;
        if (decodeEvent(msg, wpe)) worldProps_.onEvent(wpe, now, shared_);
        break;
    }
    case Ev::ProjectileExplosion: {
        ProjectileExplosionEvent pe;
        ThrowEvent te;  // S5.4: the same event's sub-tags 5 and 6
        if (decodeEvent(msg, pe)) explosions_.onEvent(pe, now, !guest_, shared_, wanted_);
        else if (decodeEvent(msg, te)) {
            gunplay_.onEvent(te, now);
            if (te.sub == ExplosionSubKind::ThrowStart) traffic_.note(now, "combat (S5.4): partner projectile");
        }
        break;
    }
    case Ev::WorldState: {
        WorldStateEvent wse;
        bool mismatchNotice = false;
        if (decodeEvent(msg, wse) && worldState_.onEvent(wse, link_, now, &mismatchNotice) && mismatchNotice) {
            say(german() ? "Hinweis: anderer Story-Stand als der Host — IPLs & Innenräume werden live angeglichen"
                         : "Note: different story state than host — syncing IPLs & interiors live",
                true, 2);
        }
        break;
    }
    case Ev::Notice: {
        NoticeEvent n;
        if (decodeEvent(msg, n) && n.text.rfind("#log ", 0) == 0) {
            logLine(("PARTNER " + n.text.substr(5)).c_str());
            break;
        }
        if (n.text.rfind("#type ", 0) == 0) {
            game::takeDressType(std::strtoull(n.text.c_str() + 6, nullptr, 16));
            break;
        }
        if (decodeEvent(msg, n)) say((status_.peerName.empty() ? "partner" : status_.peerName) + ": " + n.text, true);
        break;
    }
    case Ev::VehicleAction: {
        RadioEvent radio;
        if (decodeEvent(msg, radio)) {
            vehCtrl_.onRadio(radio, now);
            break;
        }
        VehicleActionEvent ev;
        if (decodeEvent(msg, ev)) {
            vehCtrl_.onEvent(ev, shared_, peds_.newest(), puppet_.ped(), now);
        } else {
            VehicleDetailAction da;
            if (decodeEvent(msg, da)) {
                vehDetail_.onAction(da, link_, shared_, now);
            } else {
                VehOwnerEvent vo;
                if (decodeEvent(msg, vo)) vehOwner_.onEvent(vo, shared_, puppet_.ped(), now);
            }
        }
        break;
    }
    case Ev::Comms:  // S10: chat and the partner's waypoint
        comms_.onEvent(msg, status_.peerName, now,
                       [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
        break;
    case Ev::Damage: {  // S5.6 / S5.7 / S5.9: authoritative hits, NPC Killed confirmation, FriendlyFireSync
        DamageEvent de;
        if (decodeEvent(msg, de)) {
            damage_.onDamageEvent(de, now);
            if (de.op == DamageOp::Killed) traffic_.note(now, "combat (S5.7): ped killed confirmed");
        }
        break;
    }
    case Ev::Melee: {  // S5.5: melee strikes, kicks, shoves & takedowns
        MeleeEvent me;
        if (decodeEvent(msg, me)) {
            damage_.onMeleeEvent(me, now);
            if (me.kind == MeleeKind::Takedown) traffic_.note(now, "combat (S5.5): partner takedown");
        }
        break;
    }
    case Ev::Downed: {  // S5.8: downed/bleedout, partner revive & co-op respawn
        DownedEvent dwe;
        if (decodeEvent(msg, dwe)) {
            downed_.onEvent(dwe, now);
            traffic_.note(now, std::string("downed (S5.8): rx ") + downedOpName(dwe.op));
        }
        break;
    }
    case Ev::Robbery: {  // S6.1-S6.5: store robbery, hostages, loot split & hideout escape
        RobberyEvent re;
        if (decodeEvent(msg, re)) {
            robbery_.onEvent(re, shared_, now);
            traffic_.note(now, std::string("robbery (S6): rx ") + robberyOpName(re.op));
        }
        break;
    }
    case Ev::MissionState: {  // S8.2 (ops 1..7) & S8.1*/S8.4*/S8.8/S8.9 (ops 20..26)
        MissionEvent me;
        StoryCoopEvent sce;
        if (decodeEvent(msg, me)) {
            mission_.onEvent(me, now, [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
            traffic_.note(now, std::string("mission (S8.2): rx ") + missionOpName(me.op));
        } else if (decodeEvent(msg, sce)) {
            storyCoop_.onStoryCoopEvent(sce, now);
            traffic_.note(now, std::string("story (S8): rx ") + storyCoopOpName(sce.op));
        }
        break;
    }
    case Ev::Dialogue: {  // S8.6: mission/story dialogues, subtitles, phone calls & optional speech replay
        DialogueEvent de;
        if (decodeEvent(msg, de)) {
            dialogue_.onEvent(de, now, [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
            traffic_.note(now, std::string("dialogue (S8.6): rx ") + dialogueOpName(de.op));
        }
        break;
    }
    case Ev::Economy: {  // S7.1/S7.2/S7.4/S7.5/S7.6/S7.7: non-overlapping sub-ops on Ev::Economy (24)
        EconomyEvent ee;
        ShopEvent se;
        WeaponModsEvent wme;
        if (decodeEvent(msg, ee)) {
            economy_.onEvent(ee, now, [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
            traffic_.note(now, "economy (S7): rx op=" + std::to_string(static_cast<unsigned>(ee.op)));
        } else if (decodeEvent(msg, se)) {
            shops_.onEvent(se, now);
            traffic_.note(now, std::string("shops (S7): rx ") + shopOpName(se.op));
        } else if (decodeEvent(msg, wme)) {
            shops_.onWeaponModsEvent(wme, now);
            traffic_.note(now, "shops (S7.4): rx WeaponMods comps=" + std::to_string(wme.components.size()));
        }
        break;
    }
    case Ev::Presence: {  // S9.2/S9.3: interiors, portal-tracker refresh & parallel side activities
        PresenceEvent pe;
        if (decodeEvent(msg, pe)) {
            presence_.onEvent(pe, now);
            traffic_.note(now, std::string("presence (S9): rx ") + presenceOpName(pe.op));
        }
        break;
    }
    case Ev::Interaction: {  // S14 V2: target-focus Greet, Ack, CompanionHold, ActionHint, Kiss, HoldHands, CallOver
        InteractionEvent ie;
        if (decodeEvent(msg, ie)) {
            InteractionRemoteResult rr;
            if (interaction_.onRemoteEvent(ie, now, rr) && rr.valid) {
                traffic_.note(now, std::string("interaction (S14): rx ") + interactionOpName(ie.op));
                if (rr.playGreetGesture && puppet_.alive()) {
                    if (rr.greetVoiceContext != 0 && speechOn_) (void)game::speak(puppet_.ped(), rr.greetVoiceContext);
                    animTrack_.push(Animation{now, ie.seq, Pose::Hands});
                }
                if (rr.playKiss && puppet_.alive()) {
                    const auto& lf = game::localFrame();
                    if (lf.meValid && !lf.inVehicle) {
                        const Vec3 d = puppet_.position() - lf.myPos;
                        if (d.x * d.x + d.y * d.y > 1e-4f) {
                            const float faceRad = std::atan2(-d.x, d.y);
                            PED::SET_PED_DESIRED_HEADING(lf.me, faceRad);
                        }
                    }
                    if (rr.greetVoiceContext != 0 && speechOn_) (void)game::speak(puppet_.ped(), rr.greetVoiceContext);
                }
                if (rr.sendAck) {
                    std::lock_guard<std::recursive_mutex> lock(netLock_);
                    link_.post(encodeEvent(rr.ackEvent));
                }
                if (!rr.noticeDe.empty()) say(german() ? rr.noticeDe : rr.noticeEn, true, rr.noticeTone);
            }
        } else {
            interaction_.noteBadPacket();
        }
        break;
    }
    case Ev::MapUi: {  // S16: Independent dual waypoints, FollowNotify & RouteAck
        mapUi_.onEvent(msg, link_, now,
                       [this](const std::string& text, bool pop, int tone) { say(text, pop, tone); });
        traffic_.note(now, "mapui (S16): rx Ev::MapUi");
        break;
    }
    case Ev::PhoneTrade: {  // S15: In-Game Smartphone BuckMe / Pocket / Weapon+Mods / Ammo escrow bridge
        const auto& lf = game::localFrame();
        Vec3 pPos{};
        const bool havePeer = peerPosition(pPos, nullptr);
        const float distM = (lf.meValid && havePeer) ? length(pPos - lf.myPos) : -1.f;
        const bool sameVeh = vehCtrl_.info().sameVehicle;
        phoneTrade_.onEvent(
            msg,
            [this](std::vector<uint8_t> pkt) {
                std::lock_guard<std::recursive_mutex> lock(netLock_);
                if (link_.state() == Link::State::Connected) link_.post(std::move(pkt));
            },
            lf.meValid ? lf.me : game::activeLocalPed(), distM, sameVeh, now,
            [this](const std::string& text, bool pop, int tone) { say(text, pop, tone); });
        traffic_.note(now, "phonetrade (S15): rx Ev::PhoneTrade");
        break;
    }
    default: break;
    }
}

void Ghost::sendUdp(Addr to, const std::vector<uint8_t>& data, uint32_t now) {
    if (simLine_ > 0) netSimOut_.sendTagged(now, to, data);
    else udp_.send(to, data);
}

void Ghost::pumpUdp(uint32_t now, uint64_t nowUs) {
    Addr from;
    std::vector<uint8_t> pkt;
    if (simLine_ > 0) {
        while (udp_.receive(from, pkt)) netSimIn_.sendTagged(now, from, pkt);
        uint64_t tag = 0;
        while (netSimIn_.receiveTagged(now, tag, pkt)) {
            const uint64_t rxUs = game::nowUs();
            const uint32_t rxMs = static_cast<uint32_t>(rxUs / 1000);
            if (!meet_.onPacket(tag, pkt, rxMs, link_, traffic_))
                link_.onPacket(tag, pkt.data(), pkt.size(), rxMs, rxUs);
        }
        while (netSimOut_.receiveTagged(now, tag, pkt)) udp_.send(tag, pkt);
    } else {
        while (udp_.receive(from, pkt)) {
            const uint64_t rxUs = game::nowUs();
            const uint32_t rxMs = static_cast<uint32_t>(rxUs / 1000);
            if (!meet_.onPacket(from, pkt, rxMs, link_, traffic_))
                link_.onPacket(from, pkt.data(), pkt.size(), rxMs, rxUs);
        }
    }
    (void)nowUs;
}

void Ghost::flushNet(uint32_t now, uint64_t nowUs) {
    if (source_ != Source::Net) return;
    link_.flush(now, nowUs);
    for (auto& o : link_.outbox()) sendUdp(o.to, o.data, now);
    link_.outbox().clear();
    meet_.tick(link_, meetOut_, now, traffic_);  // S1.10: STUN, beacon, punches
    for (auto& o : meetOut_) sendUdp(o.to, o.data, now);
    meetOut_.clear();
    if (simLine_ > 0) {
        uint64_t tag = 0;
        std::vector<uint8_t> pkt;
        while (netSimOut_.receiveTagged(now, tag, pkt)) udp_.send(tag, pkt);
    }
}

void Ghost::leave() {
    if (source_ != Source::Net) return;
    rememberSession(false, "");  // left on purpose: no resume after a restart
    const bool hosted = !guest_;
    stop();
    if (hosted) meet_.forgetKey();  // the next session gets a new code
    say("left the session", true, 0);
}

void Ghost::applyPeerPauseState(bool paused, uint32_t now) {
    if (status_.peerPaused == paused) return;
    status_.peerPaused = paused;
    animTrack_.clear();
    combat_.clear();
    if (!paused) {
        // No extrapolation across the pause and no delayed replays of the last running frame.
        peds_.clear();
        vehicles_.clear();
        playout_.reset();
    }
    traffic_.note(now, paused ? "partner paused" : "partner resumed");
    const std::string who =
        status_.peerName.empty() ? std::string(german() ? "Dein Mitspieler" : "Your partner") : status_.peerName;
    say(who + (paused ? (german() ? " hat pausiert" : " paused") : (german() ? " spielt weiter" : " plays on")), true,
        0);
}

void Ghost::netIoStep(void* stopEvent, void* wakeEvent, const std::atomic<uint64_t>* tickAtMs) {
    if (stopEvent) tickFriendsIo();  // S1.11b: friends online, also while the game is paused (not from pauseBeat)
    if (!netActive_.load(std::memory_order_acquire)) {
        Udp::waitEvents(stopEvent, wakeEvent, 100);
        return;
    }
    const uint64_t preAt = tickAtMs ? tickAtMs->load(std::memory_order_acquire) : 0;
    const uint64_t preNow = GetTickCount64();
    const bool hintPaused = !tickAtMs || (preAt != 0 && preNow >= preAt && (preNow - preAt) > 1500);
    const uint32_t waitMs = hintPaused ? 50u : (netConnected_.load(std::memory_order_acquire) ? 10u : 50u);
    if (udp_.waitReadable(stopEvent, wakeEvent, waitMs) == Udp::WaitResult::Stopped) return;

    std::lock_guard<std::recursive_mutex> lock(netLock_);
    if (source_ != Source::Net || !udp_.isOpen()) return;
    // 1.2: evaluate gamePaused strictly inside netLock_ against both live g_tickAt and lastResumeTick64_
    // so an in-flight waitReadable cannot emit a stale PauseEvent{true} milliseconds after pollNet() resumes.
    const uint64_t nowTick64 = GetTickCount64();
    const uint64_t at = tickAtMs ? tickAtMs->load(std::memory_order_acquire) : 0;
    const bool tickStale = !tickAtMs || (at != 0 && nowTick64 >= at && (nowTick64 - at) > 1500);
    const bool resumeSettled =
        !tickAtMs || lastResumeTick64_ == 0 || (nowTick64 >= lastResumeTick64_ && (nowTick64 - lastResumeTick64_) > 1500);
    const bool gamePaused = tickStale && resumeSettled;
    const uint64_t nowUs = game::nowUs();
    const uint32_t now = static_cast<uint32_t>(nowUs / 1000);
    if (gamePaused && !pausedSent_ && link_.state() == Link::State::Connected) {
        pausedSent_ = true;
        status_.paused = true;
        link_.post(encodeEvent(PauseEvent{true}));
    }
    pumpUdp(now, nowUs);
    auto& in = link_.inbox();
    if (gamePaused) {
        // States are worth nothing later (the newest comes again); events wait for the fiber.
        in.erase(std::remove_if(in.begin(), in.end(), [](const Link::Delivery& d) { return !d.event; }), in.end());
    }
    if (in.size() > 4096) in.erase(in.begin(), in.begin() + static_cast<ptrdiff_t>(in.size() - 4096));
    if (gamePaused) link_.tick(now);
    // Fast path: answer kPing / reliable kEvent ACKs and emit due 4-Hz RTT probes in < 1 ms!
    if (gamePaused || link_.needsImmediateFlush() || link_.pingDue(now) || !link_.outbox().empty()) {
        const uint64_t fUs = game::nowUs();
        const uint32_t fNow = static_cast<uint32_t>(fUs / 1000);
        link_.flush(fNow, fUs);
        for (auto& o : link_.outbox()) sendUdp(o.to, o.data, fNow);
        link_.outbox().clear();
    }
    if (gamePaused) {
        meet_.tick(link_, meetOut_, now, traffic_);
        for (auto& o : meetOut_) sendUdp(o.to, o.data, now);
        meetOut_.clear();
    }
    if (simLine_ > 0) {
        uint64_t tag = 0;
        std::vector<uint8_t> out;
        while (netSimOut_.receiveTagged(now, tag, out)) udp_.send(tag, out);
    }
    netConnected_.store(link_.state() == Link::State::Connected, std::memory_order_release);
}

void Ghost::pauseBeat() { netIoStep(nullptr, nullptr, nullptr); }

void Ghost::rememberSession(bool hosting, const std::string& addr) {
    const std::wstring w(addr.begin(), addr.end());
    WritePrivateProfileStringW(L"session", L"mode", hosting ? L"host" : addr.empty() ? L"" : L"guest", ini_.c_str());
    WritePrivateProfileStringW(L"session", L"addr", w.c_str(), ini_.c_str());
    WritePrivateProfileStringW(L"session", L"at", hosting || !addr.empty() ? std::to_wstring(_time64(nullptr)).c_str() : L"0", ini_.c_str());
}

bool Ghost::resume() {
    if (!resumeOn_ || source_ == Source::Net) return false;
    wchar_t mode[16] = {}, addr[512] = {}, at[32] = {};
    GetPrivateProfileStringW(L"session", L"mode", L"", mode, 16, ini_.c_str());
    GetPrivateProfileStringW(L"session", L"addr", L"", addr, 512, ini_.c_str());
    GetPrivateProfileStringW(L"session", L"at", L"0", at, 32, ini_.c_str());
    const long long age = _time64(nullptr) - _wtoi64(at);
    if (!mode[0] || age < 0 || age > 15 * 60) return false;
    const std::wstring wa(addr);
    say(german() ? "Die letzte Sitzung geht weiter" : "back into the last session", true, 0);
    if (std::wstring(mode) == L"host") {
        // S1.11: a room comes back under the same code (the addresses in it may have changed: no matter).
        const std::string a(wa.begin(), wa.end());
        if (a.rfind("room:", 0) == 0 || a.rfind("friend:", 0) == 0) return hostRoom(a, true);
        return host(true);  // the same key: the code sent earlier still works
    }
    return join(std::string(wa.begin(), wa.end()));
}

// S2.8: ambient speech via SpeechSync (rate-limited, deduped, 35 m range on receiver).
void Ghost::sendSpeech(uint32_t now) {
    if (!speechOn_ || source_ != Source::Net || link_.state() != Link::State::Connected) return;
    if (speechChecked_ && timeDiff(now, speechChecked_) < 100) return;
    speechChecked_ = now;
    const Entity me = game::localFrame().me;
    const uint32_t said = game::lastSpeech(me);
    const uint32_t voiceHash = said ? game::activeVoice(me) : 0;
    SpeechEvent ev{};
    if (!speech_.observeLocal(said, now, ev, voiceHash)) return;
    link_.post(encodeEvent(ev));
    if (speechLogs_ < 40) {
        speechLogs_++;
        char b[112];
        std::snprintf(b, sizeof b, "LuzLink: speech (S2.8): sent 0x%08X voice 0x%08X", ev.context, ev.voiceHash);
        logLine(b);
    }
}

void Ghost::setUpload(uint32_t kbps) {
    uploadKb_ = kbps;
    pacer_.configure(selfHz_, kbps * 1000);
    {
        std::lock_guard<std::recursive_mutex> lock(netLock_);
        link_.setStateBudget(kbps * 1000);
    }
    WritePrivateProfileStringW(L"net", L"upload", std::to_wstring(kbps).c_str(), ini_.c_str());
}

void Ghost::setResume(bool on) {
    resumeOn_ = on;
    WritePrivateProfileStringW(L"net", L"resume", on ? L"1" : L"0", ini_.c_str());
}

void Ghost::openNetLog() {
    if (netLogFp_) return;
    pruneOldFiles(dir_, L"netlog-*.csv", 9);
    const std::wstring name = L"netlog-" + stamp() + L".csv";
    const std::wstring path = dir_ + L"\\" + name;
    if (_wfopen_s(&netLogFp_, path.c_str(), L"wb") != 0 || !netLogFp_) {
        netLogFp_ = nullptr;
        netLogName_.clear();
        return;
    }
    netLogName_ = narrow(name);
    const std::string hdr = TrafficLog::csvHeader() + "\n";
    std::fwrite(hdr.data(), 1, hdr.size(), netLogFp_);
    std::fflush(netLogFp_);
    netLogFlushAt_ = game::nowMs();
    logLine(("LuzLink: diag: netlog started (" + netLogName_ + ")").c_str());
}

void Ghost::closeNetLog() {
    if (!netLogFp_) return;
    std::fflush(netLogFp_);
    std::fclose(netLogFp_);
    netLogFp_ = nullptr;
    netLogName_.clear();
}

void Ghost::setNetLog(bool on) {
    netLogOn_ = on;
    WritePrivateProfileStringW(L"diag", L"netlog", on ? L"1" : L"0", ini_.c_str());
    if (on) {
        openNetLog();
        if (!netLogName_.empty())
            say((german() ? "Netz-Log gestartet: " : "net log started: ") + netLogName_, true, 0);
    } else {
        closeNetLog();
        say(german() ? "Netz-Log gestoppt" : "net log stopped", true, 0);
    }
}

void Ghost::setSimLine(int profile) {
    std::lock_guard<std::recursive_mutex> lock(netLock_);
    simLine_ = std::clamp(profile, 0, kNetProfileCount - 1);
    netSimIn_.clear();
    netSimOut_.clear();
    if (simLine_ > 0) {
        netSimIn_.setProfile(kNetProfiles[simLine_]);
        netSimOut_.setProfile(kNetProfiles[simLine_]);
        traffic_.note(game::nowMs(), std::string("sim line: ") + kNetProfiles[simLine_].name);
        say((german() ? "Simulierte Leitung: " : "simulated line: ") + std::string(kNetProfiles[simLine_].name), true, 2);
    } else {
        traffic_.note(game::nowMs(), "sim line: off");
        say(german() ? "Simulierte Leitung: aus" : "simulated line: off", true, 0);
    }
}

void Ghost::setWantedMode(WantedMode mode) {
    wanted_.setMode(mode, ini_);
    const uint32_t now = game::nowMs();
    traffic_.note(now, std::string("wanted mode: ") + wantedModeName(mode, false));
    say((german() ? "Fahndungs-Sync: " : "wanted sync: ") + std::string(wantedModeName(mode, german())), true, 0);
}

void Ghost::setWantedRadius(float radiusM) {
    wanted_.setRadius(radiusM, ini_);
    const uint32_t now = game::nowMs();
    const int r = static_cast<int>(std::lround(wanted_.config().radiusM));
    traffic_.note(now, "wanted radius: " + std::to_string(r) + " m");
    say((german() ? "Fahndungs-Radius: " : "wanted radius: ") + std::to_string(r) + " m", true, 0);
}

void Ghost::setDoorsEnabled(bool on) {
    worldProps_.setDoorsEnabled(on, ini_);
    const uint32_t now = game::nowMs();
    traffic_.note(now, std::string("doors sync (S3.5): ") + (on ? "on" : "off"));
    say(german() ? (on ? "Türen-Sync: an" : "Türen-Sync: aus") : (on ? "door sync: on" : "door sync: off"), true, 0);
}

void Ghost::setPickupsEnabled(bool on) {
    worldProps_.setPickupsEnabled(on, ini_);
    const uint32_t now = game::nowMs();
    traffic_.note(now, std::string("pickups sync (S3.6): ") + (on ? "on" : "off"));
    say(german() ? (on ? "Pickup-Sync: an" : "Pickup-Sync: aus") : (on ? "pickup sync: on" : "pickup sync: off"),
        true, 0);
}

void Ghost::setObjectsEnabled(bool on) {
    worldProps_.setObjectsEnabled(on, ini_);
    const uint32_t now = game::nowMs();
    traffic_.note(now, std::string("objects sync (S3.6): ") + (on ? "on" : "off"));
    say(german() ? (on ? "Objekt-Sync: an" : "Objekt-Sync: aus") : (on ? "object sync: on" : "object sync: off"),
        true, 0);
}

void Ghost::setAimEnabled(bool on) {
    gunplay_.setAim(on, ini_);
    puppet_.setAimOptions(gunplay_.config().aim, gunplay_.config().armIk);
    traffic_.note(game::nowMs(), std::string("combat (S5.3): partner aiming ") + (on ? "on" : "off"));
}

void Ghost::setArmIk(bool on) {
    gunplay_.setArmIk(on, ini_);
    puppet_.setAimOptions(gunplay_.config().aim, gunplay_.config().armIk);
    traffic_.note(game::nowMs(), std::string("combat (S5.3): arm IK ") + (on ? "on" : "off"));
}

void Ghost::setThrowables(bool on) {
    gunplay_.setThrowables(on, ini_);
    traffic_.note(game::nowMs(), std::string("combat (S5.4): projectiles ") + (on ? "on" : "off"));
}

void Ghost::setFriendlyFire(bool on) {
    const uint32_t now = game::nowMs();
    damage_.setFriendlyFire(on, ini_, now);
    traffic_.note(now, std::string("combat (S5.9): friendly fire ") + (on ? "on" : "off"));
    say(german() ? (on ? "Friendly Fire: an" : "Friendly Fire: aus")
                 : (on ? "Friendly fire: on" : "Friendly fire: off"),
        true, on ? 2 : 0);
}

void Ghost::setDownedEnabled(bool on) {
    const uint32_t now = game::nowMs();
    downed_.setEnabled(on, ini_, now);
    traffic_.note(now, std::string("combat (S5.8): downed/revive ") + (on ? "on" : "off"));
    say(german() ? (on ? "Niederschlag & Wiederbeleben: an" : "Niederschlag & Wiederbeleben: aus")
                 : (on ? "Downed & revive: on" : "Downed & revive: off"),
        true, 0);
}

void Ghost::setNoWheelSlowmo(bool on) {
    downed_.setNoWheelSlowmo(on, ini_);
    traffic_.note(game::nowMs(), std::string("combat (S5.10): no weapon-wheel slowmo ") + (on ? "on" : "off"));
}

void Ghost::setReloadSync(bool on) {
    downed_.setReloadSync(on, ini_);
    traffic_.note(game::nowMs(), std::string("combat (S5.10): reload sync ") + (on ? "on" : "off"));
}

void Ghost::triggerTestDown() {
    const uint32_t now = game::nowMs();
    if (source_ != Source::Net || link_.state() != Link::State::Connected || sky_.active()) {
        say(german() ? "Niederschlag-Test nur in laufender Sitzung möglich"
                     : "Downed test requires an active session",
            true, 2);
        return;
    }
    if (downed_.triggerLocalDownFromDamage(now, false)) traffic_.note(now, "downed (S5.8): manual test knockdown");
}

void Ghost::setRobberyEnabled(bool on) {
    robbery_.setEnabled(on, ini_);
    traffic_.note(game::nowMs(), std::string("robbery (S6): ") + (on ? "on" : "off"));
    say(german() ? (on ? "Koop-Überfälle: an" : "Koop-Überfälle: aus")
                 : (on ? "Co-op robberies: on" : "Co-op robberies: off"),
        true, 0);
}

void Ghost::setRobberyHostages(bool on) {
    robbery_.setHostages(on, ini_);
    traffic_.note(game::nowMs(), std::string("robbery (S6.3): hostages ") + (on ? "on" : "off"));
}

void Ghost::setRobberySplitMode(LootSplitMode mode) {
    robbery_.setSplitMode(mode, ini_);
    traffic_.note(game::nowMs(), std::string("robbery (S6.4): split ") + lootSplitModeName(mode, false));
    say(german() ? (std::string("Beute-Teilung: ") + lootSplitModeName(mode, true))
                 : (std::string("Loot split: ") + lootSplitModeName(mode, false)),
        true, 0);
}

void Ghost::setRobberyHideoutEscape(bool on) {
    robbery_.setHideoutEscape(on, ini_);
    traffic_.note(game::nowMs(), std::string("robbery (S6.5): hideout escape ") + (on ? "on" : "off"));
}

void Ghost::claimRobberyLoot() {
    const uint32_t now = game::nowMs();
    if (source_ != Source::Net || link_.state() != Link::State::Connected || sky_.active()) {
        say(german() ? "Beute-Anforderung nur in laufender Sitzung möglich"
                     : "Claiming loot requires an active session",
            true, 2);
        return;
    }
    if (robbery_.claimActiveLoot(now)) {
        traffic_.note(now, "robbery (S6.4): manual loot claim");
    } else {
        say(german() ? "Aktuell keine Kassen-Beute abholbereit"
                     : "No register loot ready to claim right now",
            true, 2);
    }
}

void Ghost::setEconomyEnabled(bool on) {
    economy_.setEnabled(on, ini_);
    traffic_.note(game::nowMs(), std::string("economy (S7): ") + (on ? "on" : "off"));
    say(german() ? (on ? "Wirtschaft & Inventar: an" : "Wirtschaft & Inventar: aus")
                 : (on ? "Economy & inventory: on" : "Economy & inventory: off"),
        true, 0);
}

void Ghost::setEconomyGuestProfile(bool on) {
    economy_.setGuestProfile(on, ini_);
    traffic_.note(game::nowMs(), std::string("economy (S7.1): guest profile ") + (on ? "on" : "off"));
}

void Ghost::setEconomyCashTransfers(bool on) {
    economy_.setCashTransfers(on, ini_);
    traffic_.note(game::nowMs(), std::string("economy (S7.1): cash transfers ") + (on ? "on" : "off"));
}

void Ghost::setEconomyStarterCash(uint32_t amount) {
    economy_.setStarterCash(amount, ini_);
    traffic_.note(game::nowMs(), "economy (S7.1): starter cash " + std::to_string(amount));
}

void Ghost::setEconomyProperties(bool on) {
    economy_.setPropertiesEnabled(on, ini_);
    traffic_.note(game::nowMs(), std::string("economy (S7.6): properties ") + (on ? "on" : "off"));
}

void Ghost::setEconomyPropertyAccess(PropertyAccess access) {
    const uint32_t now = game::nowMs();
    economy_.setPropertyAccess(access, ini_, now);
    traffic_.note(now, std::string("economy (S7.6): property access ") + propertyAccessName(access, false));
    say(german() ? (std::string("Unterkunft-Zugriff: ") + propertyAccessName(access, true))
                 : (std::string("Property access: ") + propertyAccessName(access, false)),
        true, 0);
}

void Ghost::setEconomyInventory(bool on) {
    economy_.setInventoryEnabled(on, ini_);
    traffic_.note(game::nowMs(), std::string("economy (S7.7): inventory ") + (on ? "on" : "off"));
}

void Ghost::sendCashToPartner(uint32_t amount) {
    const uint32_t now = game::nowMs();
    if (source_ != Source::Net || link_.state() != Link::State::Connected) {
        say(german() ? "Geld senden nur in laufender Sitzung möglich" : "Sending cash requires an active session", true,
            2);
        return;
    }
    if (economy_.sendCashToPartner(amount, now, [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); })) {
        traffic_.note(now, "economy (S7.1): sent $" + std::to_string(amount));
    }
}

void Ghost::registerCurrentProperty(PropertyKind kind) {
    const uint32_t now = game::nowMs();
    economy_.registerCurrentProperty(kind, "", now,
                                     [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
}

void Ghost::invitePartnerToProperty() {
    const uint32_t now = game::nowMs();
    if (source_ != Source::Net || link_.state() != Link::State::Connected) {
        say(german() ? "Immobilien-Einladung nur in laufender Sitzung möglich"
                     : "Property invite requires an active session",
            true, 2);
        return;
    }
    economy_.sendPropertyInvite(now, [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
}

void Ghost::replyPropertyInvite(bool accept) {
    const uint32_t now = game::nowMs();
    economy_.replyPropertyInvite(accept, now, [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
}

void Ghost::saveVehicleToGarageSlot(uint8_t slotIndex) {
    const uint32_t now = game::nowMs();
    economy_.saveCurrentVehicleToGarage(slotIndex, now,
                                        [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
}

void Ghost::useInventoryItem(ItemKind kind) {
    const uint32_t now = game::nowMs();
    economy_.useLocalItem(kind, now, [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
}

void Ghost::giveInventoryItem(ItemKind kind, uint16_t qty) {
    const uint32_t now = game::nowMs();
    if (source_ != Source::Net || link_.state() != Link::State::Connected) {
        say(german() ? "Item geben nur in laufender Sitzung möglich" : "Giving items requires an active session", true,
            2);
        return;
    }
    economy_.giveItemToPartner(kind, qty, now,
                               [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
}

void Ghost::setShopsEnabled(bool on) {
    shops_.setShopsEnabled(on, ini_);
    traffic_.note(game::nowMs(), std::string("shops (S7.2): ") + (on ? "on" : "off"));
}

void Ghost::setWeaponModsEnabled(bool on) {
    shops_.setWeaponModsEnabled(on, ini_);
    traffic_.note(game::nowMs(), std::string("shops (S7.4): weapon mods ") + (on ? "on" : "off"));
}

void Ghost::setWorkshopsEnabled(bool on) {
    shops_.setWorkshopsEnabled(on, ini_);
    traffic_.note(game::nowMs(), std::string("shops (S7.5): workshops ") + (on ? "on" : "off"));
}

void Ghost::setSafehousesEnabled(bool on) {
    shops_.setSafehousesEnabled(on, ini_);
    traffic_.note(game::nowMs(), std::string("shops (S7.6): safehouses ") + (on ? "on" : "off"));
}

void Ghost::setShopRealCash(bool on) {
    shops_.setRealCash(on, ini_);
    traffic_.note(game::nowMs(), std::string("shops (S7): real cash ") + (on ? "on" : "off"));
}

void Ghost::buyFallbackSnack() {
    shops_.buyFallbackSnack(game::nowMs(), [this](const std::string& en, const std::string& de, int tone) {
        say(german() ? de : en, true, tone);
    });
}

void Ghost::buyFallbackAmmo() {
    shops_.buyFallbackAmmo(game::nowMs(), [this](const std::string& en, const std::string& de, int tone) {
        say(german() ? de : en, true, tone);
    });
}

void Ghost::buyFallbackArmour() {
    shops_.buyFallbackArmour(game::nowMs(), [this](const std::string& en, const std::string& de, int tone) {
        say(german() ? de : en, true, tone);
    });
}

void Ghost::repairCurrentVehicle() {
    shops_.repairCurrentVehicle(shared_, game::nowMs(), [this](const std::string& en, const std::string& de, int tone) {
        say(german() ? de : en, true, tone);
    });
}

void Ghost::washCurrentVehicle() {
    shops_.washCurrentVehicle(shared_, game::nowMs(), [this](const std::string& en, const std::string& de, int tone) {
        say(german() ? de : en, true, tone);
    });
}

void Ghost::toggleSleepRequest() {
    if (source_ != Source::Net || link_.state() != Link::State::Connected) {
        say(german() ? "Gemeinsames Schlafen nur in laufender Sitzung möglich"
                     : "Cooperative sleep requires an active session",
            true, 2);
        return;
    }
    shops_.toggleSleepRequest(6, game::nowMs(), [this](const std::string& en, const std::string& de, int tone) {
        say(german() ? de : en, true, tone);
    });
}

void Ghost::cycleShopGarageSlot() { shops_.cycleActiveGarageSlot(); }

void Ghost::setMissionEnabled(bool on) {
    mission_.setEnabled(on, ini_);
    traffic_.note(game::nowMs(), std::string("mission (S8.2): ") + (on ? "on" : "off"));
    say(german() ? (on ? "Missions-Start-Sync: an" : "Missions-Start-Sync: aus")
                 : (on ? "Mission start sync: on" : "Mission start sync: off"),
        true, 0);
}

void Ghost::setMissionSuppressGuest(bool on) {
    mission_.setSuppressGuest(on, ini_);
    traffic_.note(game::nowMs(), std::string("mission (S8.2): suppress guest ") + (on ? "on" : "off"));
}

void Ghost::setMissionInviteOnStart(bool on) {
    mission_.setInviteOnStart(on, ini_);
    traffic_.note(game::nowMs(), std::string("mission (S8.2): invite on start ") + (on ? "on" : "off"));
}

void Ghost::setMissionCutsceneRelease(bool on) {
    mission_.setCutsceneRelease(on, ini_);
    traffic_.note(game::nowMs(), std::string("mission (S8.2): cutscene puppet release ") + (on ? "on" : "off"));
}

void Ghost::setMissionSaveSync(bool on) {
    mission_.setSaveSync(on, ini_);
    traffic_.note(game::nowMs(), std::string("save sync (S8.10): ") + (on ? "on" : "off"));
}

void Ghost::setMissionFarEntities(bool on) {
    mission_.setFarMissionEntities(on, ini_);
    traffic_.note(game::nowMs(), std::string("far mission entities (S8.3): ") + (on ? "on" : "off"));
}

void Ghost::setStoryWheelGuard(bool on) {
    wheelGuard_ = on;
    mission_.setWheelGuard(on, ini_);
    traffic_.note(game::nowMs(), std::string("story (S8.5): wheel guard ") + (on ? "on" : "off"));
    say(german() ? (on ? "Charakterrad-Sperre (S8.5): an" : "Charakterrad-Sperre (S8.5): aus")
                 : (on ? "Character wheel guard (S8.5): on" : "Character wheel guard (S8.5): off"),
        true, 0);
}

void Ghost::setStorySwitchMode(StorySwitchMode mode) {
    mission_.setSwitchMode(mode, ini_);
    traffic_.note(game::nowMs(), std::string("story (S8.5): switch_mode=") + storySwitchModeName(mode, false));
    say(german() ? std::string("Figurenwechsel-Modus: ") + storySwitchModeName(mode, true)
                 : std::string("Story switch mode: ") + storySwitchModeName(mode, false),
        true, 0);
}

void Ghost::saveCoopProgress() {
    const uint32_t now = game::nowMs();
    if (source_ != Source::Net || link_.state() != Link::State::Connected) {
        uint64_t d = 0;
        const bool ok = economy_.saveProfileNow(&d);
        say(german() ? (ok ? "Koop-Profil lokal gesichert" : "Koop-Profil konnte nicht gesichert werden")
                     : (ok ? "Co-op profile saved locally" : "Could not save co-op profile"),
            true, ok ? 1 : 2);
        return;
    }
    mission_.saveCoopProgress(
        now, [this](uint64_t* outDigest) { return economy_.saveProfileNow(outDigest); },
        [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
    traffic_.note(now, "save sync (S8.10): manual save checkpoint");
}

void Ghost::setDialogueEnabled(bool on) {
    dialogue_.setEnabled(on, ini_);
    traffic_.note(game::nowMs(), std::string("dialogue (S8.6): ") + (on ? "on" : "off"));
}

void Ghost::setDialogueSubtitles(bool on) {
    dialogue_.setSubtitles(on, ini_);
    traffic_.note(game::nowMs(), std::string("dialogue (S8.6): subtitles ") + (on ? "on" : "off"));
}

void Ghost::setDialoguePhoneCalls(bool on) {
    dialogue_.setPhoneCalls(on, ini_);
    traffic_.note(game::nowMs(), std::string("dialogue (S8.6): phone calls ") + (on ? "on" : "off"));
}

void Ghost::setDialogueSpeechReplay(bool on) {
    dialogue_.setSpeechReplay(on, ini_);
    traffic_.note(game::nowMs(), std::string("dialogue (S8.6): puppet speech replay ") + (on ? "on" : "off"));
}

void Ghost::sendTestDialogueLine() {
    const uint32_t now = game::nowMs();
    if (source_ != Source::Net || link_.state() != Link::State::Connected) {
        say(german() ? "Test-Dialog nur in laufender Sitzung möglich" : "Test dialogue requires an active session",
            true, 2);
        return;
    }
    const std::string who =
        !name_.empty() ? name_
                       : (roles_.mine() != Lead::None ? game::leadName(modelOfLead(roles_.mine())) : (guest_ ? "Gast" : "Host"));
    dialogue_.sendTestLine(who, now, [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
    traffic_.note(now, "dialogue (S8.6): manual test line sent");
}

void Ghost::sendMissionInvite() {
    const uint32_t now = game::nowMs();
    if (source_ != Source::Net || link_.state() != Link::State::Connected) {
        say(german() ? "Missions-Einladung nur in laufender Sitzung möglich"
                     : "Mission invite requires an active session",
            true, 2);
        return;
    }
    mission_.sendFlightInvite(now, [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
}

void Ghost::acceptMissionInvite() {
    const uint32_t now = game::nowMs();
    if (source_ != Source::Net || link_.state() != Link::State::Connected) {
        say(german() ? "Missions-Flug nur in laufender Sitzung möglich" : "Mission flight requires an active session",
            true, 2);
        return;
    }
    mission_.acceptFlightInvite(
        now, [this]() { return flyToPartner(); },
        [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
}

void Ghost::declineMissionInvite() {
    mission_.declineFlightInvite(game::nowMs(), [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
}

void Ghost::toggleManualTestMission() {
    const uint32_t now = game::nowMs();
    if (source_ != Source::Net || link_.state() != Link::State::Connected) {
        say(german() ? "Test-Mission nur in laufender Sitzung möglich" : "Test mission requires an active session",
            true, 2);
        return;
    }
    mission_.toggleManualTestMission(now, [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
}

void Ghost::setStoryAutosaveLock(bool on) { storyCoop_.setAutosaveLock(on, ini_); }
void Ghost::setStorySaveStaging(bool on) { storyCoop_.setSaveStaging(on, ini_); }
void Ghost::setStoryCompanionHints(bool on) { storyCoop_.setCompanionHints(on, ini_); }
void Ghost::setStoryCutsceneSync(bool on) { storyCoop_.setCutsceneSync(on, ini_); }
void Ghost::setStoryCutsceneSkipMutual(bool on) { storyCoop_.setCutsceneSkipMutual(on, ini_); }
void Ghost::setStoryMissionObjectives(bool on) { storyCoop_.setMissionObjectives(on, ini_); }
void Ghost::setStorySoloAutoSpectate(bool on) { storyCoop_.setSoloAutoSpectate(on, ini_); }

void Ghost::stageHostStorySave() {
    storyCoop_.stageHostSave(story_.guestSlot(), game::nowMs(),
                             [this](const std::string& en, const std::string& de, int tone) {
                                 say(german() ? de : en, true, tone);
                             });
}

void Ghost::restoreStorySaveGuard() {
    storyCoop_.restoreSaveGuardAction(game::nowMs(), [this](const std::string& en, const std::string& de, int tone) {
        say(german() ? de : en, true, tone);
    });
}

void Ghost::requestCutsceneSkip() {
    storyCoop_.requestSkipCutscene(game::nowMs(), [this](const std::string& en, const std::string& de, int tone) {
        say(german() ? de : en, true, tone);
    });
}

void Ghost::toggleManualCutscene() {
    storyCoop_.toggleManualCutscene(game::nowMs(), [this](const std::string& en, const std::string& de, int tone) {
        say(german() ? de : en, true, tone);
    });
}

void Ghost::markStoryObjectiveHere() {
    storyCoop_.markObjectiveHere(game::nowMs(), [this](const std::string& en, const std::string& de, int tone) {
        say(german() ? de : en, true, tone);
    });
}

void Ghost::triggerStoryCheckpoint() {
    storyCoop_.triggerCheckpointHere(game::nowMs(), [this](const std::string& en, const std::string& de, int tone) {
        say(german() ? de : en, true, tone);
    });
}

void Ghost::flyToStoryObjective() {
    storyCoop_.flyToPrimaryObjective([this](Vec3 pos) { return flyToPosition(pos); },
                                     [this](const std::string& en, const std::string& de, int tone) {
                                         say(german() ? de : en, true, tone);
                                     });
}

void Ghost::toggleStorySoloMission() {
    storyCoop_.toggleSoloMission(game::nowMs(), [this](const std::string& en, const std::string& de, int tone) {
        say(german() ? de : en, true, tone);
    });
}

void Ghost::toggleStorySpectator() {
    storyCoop_.toggleSpectator(game::nowMs(), [this](const std::string& en, const std::string& de, int tone) {
        say(german() ? de : en, true, tone);
    });
}

void Ghost::setPresenceInteriors(bool on) {
    presence_.setInteriorsEnabled(on, ini_);
    const uint32_t now = game::nowMs();
    traffic_.note(now, std::string("presence interiors (S9.2): ") + (on ? "on" : "off"));
    say(german() ? (on ? "Innenraum-Sync (S9.2): an" : "Innenraum-Sync (S9.2): aus")
                 : (on ? "interior sync (S9.2): on" : "interior sync (S9.2): off"),
        true, 0);
}

void Ghost::setPresencePortalRefresh(bool on) {
    presence_.setPortalRefreshEnabled(on, ini_);
    const uint32_t now = game::nowMs();
    traffic_.note(now, std::string("presence portal refresh (S9.2): ") + (on ? "on" : "off"));
    say(german() ? (on ? "Portal-Tracker-Refresh (S9.2): an" : "Portal-Tracker-Refresh (S9.2): aus")
                 : (on ? "portal-tracker refresh (S9.2): on" : "portal-tracker refresh (S9.2): off"),
        true, 0);
}

void Ghost::setPresenceSideActivities(bool on) {
    presence_.setSideActivitiesEnabled(on, ini_);
    const uint32_t now = game::nowMs();
    traffic_.note(now, std::string("presence side activities (S9.3): ") + (on ? "on" : "off"));
    say(german() ? (on ? "Parallele Nebenaktivitäten (S9.3): an" : "Parallele Nebenaktivitäten (S9.3): aus")
                 : (on ? "parallel side activities (S9.3): on" : "parallel side activities (S9.3): off"),
        true, 0);
}

void Ghost::cycleSideActivity() { presence_.cycleSelectedActivity(); }

void Ghost::toggleSideActivity() {
    const uint32_t now = game::nowMs();
    presence_.toggleManualActivity(now, [this](const std::string& en, const std::string& de, int tone) {
        say(german() ? de : en, true, tone);
    });
}

void Ghost::sendPresenceInvite() {
    const uint32_t now = game::nowMs();
    presence_.sendInvite(now, [this](const std::string& en, const std::string& de, int tone) {
        say(german() ? de : en, true, tone);
    });
}

void Ghost::acceptPresenceInvite() {
    const uint32_t now = game::nowMs();
    presence_.acceptInvite(
        now, [this](Vec3 target) { return flyToPosition(target); },
        [this](const std::string& en, const std::string& de, int tone) { say(german() ? de : en, true, tone); });
}

void Ghost::declinePresenceInvite() {
    const uint32_t now = game::nowMs();
    presence_.declineInvite(now, [this](const std::string& en, const std::string& de, int tone) {
        say(german() ? de : en, true, tone);
    });
}

void Ghost::forceRefreshPuppetPortal() {
    const uint32_t now = game::nowMs();
    presence_.forceRefreshPuppetPortal(
        puppet_.ped(), now, [this](const std::string& en, const std::string& de, int tone) {
            say(german() ? de : en, true, tone);
        });
}

void Ghost::setSkyCamFx(bool on) {
    presentation_.setSkyCamFx(on, ini_);
    const uint32_t now = game::nowMs();
    traffic_.note(now, std::string("presentation skycam_fx (S11.2): ") + (on ? "on" : "off"));
    say(german() ? (on ? "SkyCam-Filter (S11.2): an" : "SkyCam-Filter (S11.2): aus")
                 : (on ? "SkyCam filter (S11.2): on" : "SkyCam filter (S11.2): off"),
        true, 0);
}

void Ghost::setSkyCamSound(bool on) {
    presentation_.setSkyCamSound(on, ini_);
    const uint32_t now = game::nowMs();
    traffic_.note(now, std::string("presentation skycam_sound (S11.2): ") + (on ? "on" : "off"));
    say(german() ? (on ? "SkyCam-Ton (S11.2): an" : "SkyCam-Ton (S11.2): aus")
                 : (on ? "SkyCam audio (S11.2): on" : "SkyCam audio (S11.2): off"),
        true, 0);
}

void Ghost::setTransitions(bool on) {
    presentation_.setTransitions(on, ini_);
    const uint32_t now = game::nowMs();
    traffic_.note(now, std::string("presentation transitions (S11.3): ") + (on ? "on" : "off"));
    say(german() ? (on ? "Sanfte Übergänge (S11.3): an" : "Sanfte Übergänge (S11.3): aus")
                 : (on ? "smooth transitions (S11.3): on" : "smooth transitions (S11.3): off"),
        true, 0);
}

void Ghost::setSkyCamPostFxTrace(bool on) {
    presentation_.setSkyCamPostFxTrace(on, ini_);
    const uint32_t now = game::nowMs();
    traffic_.note(now, std::string("presentation skycam_postfx_trace: ") + (on ? "on" : "off"));
    say(german() ? (on ? "PostFX-Tracer aktiv — löse jetzt einen Charakterwechsel aus (Log: LuzHook.log)"
                       : "PostFX-Tracer gestoppt")
                 : (on ? "PostFX tracer armed — trigger a character switch now (log: LuzHook.log)"
                       : "PostFX tracer stopped"),
        true, on ? 1 : 0);
}

void Ghost::applyTracedPostFxHash() {
    uint32_t h = 0;
    int32_t layer = -1;
    presentation_.applyTracedPostFxHash(ini_, &h, &layer);
    char buf[160];
    std::snprintf(buf, sizeof(buf),
                  german() ? "SkyCam-PostFX gespeichert: 0x%08X (Layer %d)"
                           : "SkyCam PostFX saved: 0x%08X (layer %d)",
                  h, layer);
    traffic_.note(game::nowMs(), buf);
    say(buf, true, 1);
}

void Ghost::previewSkyCam() {
    if (sky_.active()) return;
    const game::LocalFrameCache& lf = game::localFrame();
    if (!lf.meValid) return;
    sky_.start(lf.myPos);
    landPending_ = false;
    customLandPending_ = false;
    previewSkyPending_ = true;
    say(german() ? "SkyCam-Vorschau (S11.2): Aufstieg → Schwenk → Landung"
                 : "SkyCam preview (S11.2): ascend -> pan -> land",
        true, 0);
}

void Ghost::previewTransition() {
    const uint32_t now = game::nowMs();
    const FadeKind kind = presentation_.triggerPreviewTransition(now, puppet_);
    if (kind == FadeKind::None) {
        say(german() ? "Sanfte Übergänge (S11.3) sind ausgeschaltet" : "Smooth transitions (S11.3) are disabled",
            true, 2);
        return;
    }
    say((german() ? "Übergang-Vorschau (S11.3): " : "Transition preview (S11.3): ") +
            std::string(fadeKindName(kind, german())),
        true, 0);
}

void Ghost::setLookEnabled(bool on) {
    game::setLook(on);
    WritePrivateProfileStringW(L"ghost", L"look", on ? L"1" : L"0", ini_.c_str());
    const uint32_t now = game::nowMs();
    traffic_.note(now, std::string("look (S2.5): ") + (on ? "on" : "off"));
    say(german() ? (on ? "Blick & Kopf (S2.5): an" : "Blick & Kopf (S2.5): aus")
                 : (on ? "Look & head IK (S2.5): on" : "Look & head IK (S2.5): off"),
        true, 0);
}

void Ghost::setSpeechEnabled(bool on) {
    speechOn_ = on;
    SpeechConfig sc = speech_.config();
    sc.enabled = on;
    speech_.configure(sc);
    WritePrivateProfileStringW(L"ghost", L"speech", on ? L"1" : L"0", ini_.c_str());
    const uint32_t now = game::nowMs();
    traffic_.note(now, std::string("speech (S2.8): ") + (on ? "on" : "off"));
    say(german() ? (on ? "Stimme / Ambient Speech (S2.8): an" : "Stimme / Ambient Speech (S2.8): aus")
                 : (on ? "Ambient speech (S2.8): on" : "Ambient speech (S2.8): off"),
        true, 0);
}

void Ghost::sendTestSpeechLine() {
    const uint32_t now = game::nowMs();
    const uint32_t cur = game::lastSpeech(game::localFrame().me);
    const uint32_t ctx = cur ? cur : 0x62739F6Cu;  // joaat("GENERIC_HI") fallback
    SpeechEvent ev{};
    if (!speech_.makeTestEvent(ctx, now, ev)) {
        say(german() ? "Stimme (S2.8) ist ausgeschaltet" : "Ambient speech (S2.8) is disabled", true, 2);
        return;
    }
    if (source_ == Source::Net) {
        std::lock_guard<std::recursive_mutex> lock(netLock_);
        if (link_.state() == Link::State::Connected) link_.post(encodeEvent(ev));
    }
    if (puppet_.alive()) {
        const bool ok = game::speak(puppet_.ped(), ctx);
        speech_.noteReplayResult(ok);
        say(german() ? (ok ? "Test-Sprachzeile (S2.8) gesendet & abgespielt"
                           : "Test-Sprachzeile (S2.8) gesendet (lokal stumm)")
                     : (ok ? "Test speech line (S2.8) sent & played" : "Test speech line (S2.8) sent (locally silent)"),
            true, ok ? 1 : 0);
    } else {
        say(german() ? "Test-Sprachzeile (S2.8) an Partner gesendet" : "Test speech line (S2.8) sent to partner", true,
            0);
    }
}

void Ghost::activateStagedHostSave() {
    storyCoop_.activateStagedHostSave(story_.guestSlot(), game::nowMs(),
                                      [this](const std::string& en, const std::string& de, int tone) {
                                          say(german() ? de : en, true, tone);
                                      });
}

void Ghost::saveShopGarageSlot() {
    const uint8_t slot = shops_.info(game::nowMs()).activeGarageSlot;
    shops_.saveGarageSlot(slot, shared_, [this](const std::string& en, const std::string& de, int tone) {
        say(german() ? de : en, true, tone);
    });
}

void Ghost::summonShopGarageSlot() {
    std::lock_guard<std::recursive_mutex> lock(netLock_);
    const uint8_t slot = shops_.info(game::nowMs()).activeGarageSlot;
    Link* evictLink = (source_ == Source::Net && link_.state() == Link::State::Connected) ? &link_ : nullptr;
    shops_.summonGarageSlot(slot, shared_, evictLink, game::nowMs(),
                            [this](const std::string& en, const std::string& de, int tone) {
                                say(german() ? de : en, true, tone);
                            });
}

game::GunplayController::Info Ghost::gunplayInfo() const {
    game::GunplayController::Info i = gunplay_.info();
    const GunplayStats& p = puppet_.gunplayStats();
    i.stats.shotsReplayed = p.shotsReplayed;
    i.stats.bulletsFired = p.bulletsFired;
    i.stats.silentShots = p.silentShots;
    i.stats.aimStarts = p.aimStarts;
    return i;
}

void Ghost::setStreamingEnabled(bool on) {
    streaming_.setEnabled(on, ini_);
    const uint32_t now = game::nowMs();
    traffic_.note(now, std::string("streaming (S3.10): ") + (on ? "on" : "off"));
    say(german() ? (on ? "Fern-Streaming: an" : "Fern-Streaming: aus") : (on ? "far streaming: on" : "far streaming: off"),
        true, 0);
}

void Ghost::setFarBlipEnabled(bool on) {
    streaming_.setFarBlip(on, ini_);
    const uint32_t now = game::nowMs();
    traffic_.note(now, std::string("far blip (S3.10): ") + (on ? "on" : "off"));
    say(german() ? (on ? "Fern-Blip: an" : "Fern-Blip: aus") : (on ? "far blip: on" : "far blip: off"), true, 0);
}

void Ghost::setStreamingHideDist(float hideDistM) {
    streaming_.setHideDist(hideDistM, ini_);
    const uint32_t now = game::nowMs();
    const int d = static_cast<int>(std::lround(streaming_.config().hideDistM));
    traffic_.note(now, "streaming hide dist: " + std::to_string(d) + " m");
    say((german() ? "Puppen-Reichweite: " : "puppet range: ") + std::to_string(d) + " m", true, 0);
}

void Ghost::driverSwap() {
    const uint32_t now = game::nowMs();
    if (source_ != Source::Net || link_.state() != Link::State::Connected || sky_.active()) {
        say(german() ? "Fahrersitz-Tausch nur im gemeinsamen Fahrzeug möglich"
                     : "Driver swap requires being in the same shared vehicle",
            true, 2);
        return;
    }
    if (vehCtrl_.triggerDriverSwap(now)) {
        traffic_.note(now, "driver swap triggered (S4.3)");
        say(german() ? "Fahrersitz-Tausch angefragt" : "Driver swap requested", true, 0);
    } else {
        say(german() ? "Kein gültiger Fahrer/Beifahrer-Tausch im aktuellen Fahrzeug"
                     : "Driver swap unavailable in current vehicle",
            true, 2);
    }
}

void Ghost::savePersonalVehicle() {
    std::lock_guard<std::recursive_mutex> lock(netLock_);
    const uint32_t now = game::nowMs();
    Link* evictLink = (source_ == Source::Net && link_.state() == Link::State::Connected) ? &link_ : nullptr;
    if (vehOwner_.saveCurrentVehicleAsPersonal(shared_, evictLink, now)) {
        traffic_.note(now, "personal vehicle saved (S4.9)");
        say(german() ? "Aktuelles Fahrzeug als eigenes gespeichert" : "Saved current vehicle as personal vehicle", true,
            1);
    } else {
        say(german() ? "Steige erst in dein eigenes Fahrzeug ein" : "Enter your own vehicle first", true, 2);
    }
}

void Ghost::summonPersonalVehicle() {
    std::lock_guard<std::recursive_mutex> lock(netLock_);
    const uint32_t now = game::nowMs();
    if (sky_.active()) return;
    Link* evictLink = (source_ == Source::Net && link_.state() == Link::State::Connected) ? &link_ : nullptr;
    if (vehOwner_.summonPersonalVehicle(shared_, evictLink, now)) {
        traffic_.note(now, "personal vehicle summoned (S4.9)");
        say(german() ? "Eigenes Fahrzeug gerufen" : "Personal vehicle summoned", true, 1);
    } else {
        say(german() ? "Kein gespeichertes eigenes Fahrzeug vorhanden" : "No saved personal vehicle yet", true, 2);
    }
}

void Ghost::setPersonalAccess(PersonalVehAccess access) {
    const uint32_t now = game::nowMs();
    vehOwner_.setPersonalAccess(access, ini_, now);
    traffic_.note(now, std::string("personal vehicle access: ") + personalVehAccessName(access, false));
    say((german() ? "Fahrzeug-Zugriff: " : "Vehicle access: ") + std::string(personalVehAccessName(access, german())),
        true, 0);
}

void Ghost::setVehDamage(bool on) { vehDetail_.setDamage(on, ini_); }
void Ghost::setVehRemoteDamage(bool on) { vehDetail_.setRemoteDamage(on, ini_); }
void Ghost::setVehLightsHorn(bool on) { vehDetail_.setLightsAndHorn(on, ini_); }
void Ghost::setVehTypeProfiles(bool on) {
    vehDetail_.setTypeProfiles(on, ini_);
    shared_.setVehicleDetailOptions(vehDetail_.config().typeProfiles, vehDetail_.config().liveAppearance,
                                    [this]() { vehDetail_.noteAppearanceUpdate(); });
}

MeetInfo Ghost::meetInfo() {
    std::lock_guard<std::recursive_mutex> lock(netLock_);
    return meet_.info(game::nowMs());
}

void Ghost::listenLan(bool cardOpen) {
    std::lock_guard<std::recursive_mutex> lock(netLock_);
    meet_.listen(cardOpen && source_ != Source::Net, game::nowMs());
}

void Ghost::setLan(bool on) {
    std::lock_guard<std::recursive_mutex> lock(netLock_);
    meet_.setLan(on);
}
void Ghost::setUpnp(bool on) {
    std::lock_guard<std::recursive_mutex> lock(netLock_);
    meet_.setUpnp(on);
}
void Ghost::setIpv6(bool on) {
    std::lock_guard<std::recursive_mutex> lock(netLock_);
    meet_.setIpv6(on);
}

void Ghost::requestResync() {
    std::lock_guard<std::recursive_mutex> lock(netLock_);
    if (source_ != Source::Net || link_.state() != Link::State::Connected) return;
    const uint32_t now = game::nowMs();
    ResyncEvent req;
    if (!resync_.requestManual(kResyncAll, now, shared_.visibleRemoteIds(), req)) return;
    link_.post(encodeEvent(req));
    traffic_.note(now, "resync (S12.6): manual request All");
    logLine("LuzLink: resync (S12.6): manual full resync requested");
}

std::string Ghost::saveDiagSnapshot(const DiscordStats* discord) {
    pruneOldFiles(dir_, L"diag-*.txt", 9);
    const std::wstring name = L"diag-" + stamp() + L".txt";
    const std::wstring path = dir_ + L"\\" + name;
    const std::string shortName = narrow(name);

    std::string header;
    header += "LuzLink " + versionText(kLinkVersion) + " (protocol " + std::to_string(kProtocol) + ")\n";
    header += "Role: " + std::string(source_ == Source::Net ? (guest_ ? "guest" : "host") : "no session") +
              "  |  State: " + link_.why() + "\n";
    {  // S1.10: how the two found each other. No codes: they would invite whoever reads the file.
        const MeetInfo m = meetInfo();
        const NetOptions& o = meet_.options();
        header += "Connection (S1.10): path=" + std::string(status_.path == PathKind::Unknown ? "-" : pathName(status_.path, false)) +
                  " | key=" + (status_.verified ? "confirmed by invite code" : "safety code") +
                  " | public=" + (m.publicAddr.empty() ? "?" : m.publicAddr) + " | stun=" + std::to_string(m.stunAnswered) + "/" +
                  std::to_string(m.stunSent) + " | router=" + (m.router.empty() ? "-" : m.router) + "\n";
        header += "  lan=" + std::to_string(o.lan) + " upnp=" + std::to_string(o.upnp) + " ipv6=" + std::to_string(o.ipv6) +
                  " relay=" + (o.relay.empty() ? "-" : o.relay) + (m.relaySeen ? " (answered)" : "") +
                  " | punches=" + std::to_string(m.punchesSent) + "/" + std::to_string(m.punchesIn) +
                  " | beacons=" + std::to_string(m.beaconsSent) + " | wrong key=" + std::to_string(link_.wrongKey()) + "\n";
    }
    if (!status_.peerAddr.empty()) {
        header += "Partner: " + (status_.peerName.empty() ? std::string("?") : status_.peerName) + " @ " +
                  status_.peerAddr + "  |  Link " + versionText(status_.peerInfo.version) + "  |  Build " +
                  std::to_string(status_.peerInfo.build) + "\n";
    }
    if (status_.peerVitalsValid) {
        char vb[160];
        std::snprintf(vb, sizeof(vb),
                      "Partner vitals: HP %u/%u (%u%%)  |  Armour %u/%u (%u%%)  |  Stamina %.1f/%.1f (%u%%)%s\n",
                      status_.peerVitals.health, status_.peerVitals.healthMax, status_.peerVitals.healthPct(),
                      status_.peerVitals.armour, status_.peerVitals.armourMax, status_.peerVitals.armourPct(),
                      staminaToFloat(status_.peerVitals.stamina), staminaToFloat(status_.peerVitals.staminaMax),
                      status_.peerVitals.staminaPct(), status_.peerVitals.dead() ? "  [DEAD]" : "");
        header += vb;
    }
    if (status_.myPose != Pose::Off || status_.peerPose != Pose::Off) {
        header += std::string("Active poses: local=") + poseName(status_.myPose, false) +
                  "  |  partner=" + poseName(status_.peerPose, false) + "\n";
    }
    {
        const auto ap = appearance_.info();
        header += "Appearance: " + std::string(ap.enabled ? "on" : "off") +
                  " | bridge=" + (ap.usingSdkBridge ? "LuzHook-SDK" : "direct-fallback") +
                  " | sent=" + std::to_string(ap.sentCount) + " recv=" + std::to_string(ap.recvCount) +
                  " applied=" + std::to_string(ap.outfitsApplied) + "/" + std::to_string(ap.outfitsFailed) +
                  " (" + (ap.lastMethod.empty() ? "-" : ap.lastMethod) + ")\n";
        if (ap.haveLocal) header += "  Local look:   " + formatAppearanceShort(ap.local, false) + "\n";
        if (ap.havePeer) header += "  Partner look: " + formatAppearanceShort(ap.peer, false) + "\n";
    }
    {
        const auto ei = shared_.info();
        const auto& es = ei.stats;
        char eb[256];
        std::snprintf(eb, sizeof(eb),
                      "Shared world (S3.1): %s | bridge=%s | total=%u (vis=%u hid=%u, mine=%u peer=%u) | "
                      "veh=%u ped=%u obj=%u pkp=%u mis=%u look=%u | handoff=%u/%u/%u upd=%u/%u evict=%u fail=%u | "
                      "hash=%016llX\n",
                      ei.config.enabled ? "on" : "off", ei.usingSdkBridge ? "LuzHook-SDK" : "direct-fallback",
                      unsigned(es.total), unsigned(es.visible), unsigned(es.hidden), unsigned(es.mine),
                      unsigned(es.remote), unsigned(es.vehicles), unsigned(es.peds), unsigned(es.objects),
                      unsigned(es.pickups), unsigned(es.missions), unsigned(es.withAppearance),
                      es.handoffsGiven, es.handoffsReceived, es.handoffsDenied, es.updatesSent, es.updatesReceived,
                      es.evictions, es.spawnFailures, static_cast<unsigned long long>(es.censusHash));
        header += eb;
        if (!es.lastError.empty()) header += "  Last spawn error: " + es.lastError + "\n";
        const auto& ps = ei.popStats;
        char pb[256];
        std::snprintf(pb, sizeof(pb),
                      "Traffic & peds (S3.3): %s | mode=%s | dist=%.0f m | budget=%u/%u (veh=%u ped=%u) | "
                      "adopt=%u trim=%u promo=%u | guestSuppress=%d (veh=%.2f ped=%.2f) cleaned=%u | tx/rx=%u/%u\n",
                      ei.popConfig.enabled ? "on" : "off", populationModeName(ps.mode, false),
                      ps.distanceM >= 0.f ? ps.distanceM : -1.f, unsigned(ps.ambientTotal),
                      unsigned(ps.effectiveBudget), unsigned(ps.ambientVehicles), unsigned(ps.ambientPeds),
                      ps.hostAdopted, ps.hostTrimmed, ps.hostPromoted, ps.suppressionActive ? 1 : 0, ps.targetVehCap,
                      ps.targetPedCap, ps.guestCleaned, ps.packetsSent, ps.packetsRecv);
        header += pb;
    }
    {
        const auto wi = wanted_.info();
        const auto& ws = wi.stats;
        char wb[256];
        std::snprintf(wb, sizeof(wb),
                      "Wanted (S3.4): mode=%s radius=%.0fm | %s | stars=%u (local=%u) | dist=%.0fm | "
                      "dispatch=%s puppetF5=%s shareCops=%s | st=%u/%u cr=%u/%u(far=%u) dec=%u/%u\n",
                      wantedModeName(ws.effectiveMode, false), ws.effectiveRadiusM,
                      ws.coupled ? "COUPLED" : "independent", unsigned(ws.authStars), unsigned(ws.localStars),
                      ws.distanceM >= 0.f ? ws.distanceM : -1.f,
                      ws.dispatchSuppressed ? "suppressed" : "local", ws.puppetTargeted ? "on" : "off",
                      ws.copsShared ? "on" : "off", ws.statesSent, ws.statesRecv, ws.crimesSent, ws.crimesRecv,
                      ws.crimesIgnoredFar, ws.decouplesSent, ws.decouplesRecv);
        header += wb;
    }
    {
        const auto wpi = worldProps_.info();
        const auto& wps = wpi.stats;
        char wpb[256];
        std::snprintf(wpb, sizeof(wpb),
                      "WorldProps (S3.5/S3.6): doors=%d pickups=%d objects=%d | activeDoors=%u (mis=%u watch=%u "
                      "defer=%u) upd=%u/%u snap=%u/%u echo=%u deny=%u | pkp claim=%u/%u grant=%u/%u deny=%u/%u "
                      "won=%u/%u | broken=%u/%u\n",
                      wpi.config.doorsEnabled ? 1 : 0, wpi.config.pickupsEnabled ? 1 : 0,
                      wpi.config.objectsEnabled ? 1 : 0, unsigned(wps.activeDoors), unsigned(wps.missionDoors),
                      unsigned(wpi.watchedDoors), unsigned(wpi.pendingDoorApplies), wps.doorUpdatesSent,
                      wps.doorUpdatesRecv, wps.doorSnapshotsSent, wps.doorSnapshotsRecv, wps.doorEchoSuppressed,
                      wps.doorConflictsDenied, wps.pickupClaimsSent, wps.pickupClaimsRecv, wps.pickupGrantsSent,
                      wps.pickupGrantsRecv, wps.pickupDeniesSent, wps.pickupDeniesRecv, wps.pickupWonLocal,
                      wps.pickupWonPeer, wps.propsBrokenSent, wps.propsBrokenRecv);
        header += wpb;
    }
    {
        const auto gi = gunplayInfo();
        char gp[256];
        std::snprintf(gp, sizeof(gp),
                      "Gunplay (S5): aim=%d armik=%d throwables=%d | puppet aim=%s starts=%u shots=%u bullets=%u "
                      "silent=%u | throws=%u/%u blasts=%u tracked=%u remote=%u\n",
                      gi.config.aim ? 1 : 0, gi.config.armIk ? 1 : 0, gi.config.throwables ? 1 : 0,
                      aimModeName(puppet_.aimMode()), gi.stats.aimStarts, gi.stats.shotsReplayed,
                      gi.stats.bulletsFired, gi.stats.silentShots, gi.stats.throwsSent, gi.stats.throwsSeen,
                      gi.stats.blastsSent, gi.tracked, gi.remote);
        header += gp;
    }
    {
        const auto di = damage_.info();
        const auto& ds = di.stats;
        char db[256];
        std::snprintf(db, sizeof(db),
                      "Combat & Melee (S5.5/S5.6): dmg=%d ff=%d(eff=%d) melee=%d kills=%d | hits=%u/%u agg=%u ded=%u "
                      "rate=%u ffBlk=%u | part=%u npc=%u kill=%u/%u | melee=%u/%u td=%u/%u st=%u/%u\n",
                      di.config.damageEnabled ? 1 : 0, di.config.friendlyFire ? 1 : 0,
                      di.effectiveFriendlyFire ? 1 : 0, di.config.meleeSync ? 1 : 0,
                      di.config.deathConfirm ? 1 : 0, ds.hitsSent, ds.hitsRecv, ds.hitsAggregated, ds.hitsDeduped,
                      ds.hitsRateDropped, ds.friendlyFireBlocked, ds.partnerHitsApplied, ds.npcHitsApplied,
                      ds.killsSent, ds.killsRecv, ds.meleeSent, ds.meleeRecv, ds.takedownsSent, ds.takedownsRecv,
                      ds.aimMeleeStateSent, ds.aimMeleeStateRecv);
        header += db;
    }
    {
        const auto dwi = downed_.info();
        const auto& dws = dwi.stats;
        char dwb[256];
        std::snprintf(dwb, sizeof(dwb),
                      "Downed & Reload (S5.8/S5.10): on=%d bleed=%us sky=%d reload=%d noSlow=%d | phase=%s/%s | "
                      "downs=%u/%u rev=%u/%u(can=%u) bleed=%u giveUp=%u resp=%u(both=%u inst=%u) reloads=%u\n",
                      dwi.config.enabled ? 1 : 0, dwi.config.bleedoutMs / 1000u, dwi.config.skyCamRespawn ? 1 : 0,
                      dwi.config.reloadSync ? 1 : 0, dwi.config.noWheelSlowmo ? 1 : 0,
                      downedPhaseName(dwi.localPhase, false), downedPhaseName(dwi.peerPhase, false), dws.localDowns,
                      dws.peerDowns, dws.revivesGiven, dws.revivesReceived, dws.revivesCancelled, dws.bleedouts,
                      dws.giveUps, dws.coopRespawns, dws.bothDownRespawns, dws.instantDeathFallbacks,
                      dws.reloadsReplayed);
        header += dwb;
    }
    {
        const auto rbi = robbery_.info();
        const auto& rbs = rbi.stats;
        char rbb[256];
        std::snprintf(rbb, sizeof(rbb),
                      "Robbery (S6.1-S6.5): on=%d host=%d split=%s hide=%d cashSdk=%d | phase=%s prog=%u%% | "
                      "robs=%u/%u hostages=%u(act=%u) | loot=%u/%u(den=%u) cash=%lld(shared=%lld,pend=%lld) | "
                      "hideEsc=%u(L=%d,P=%d,B=%d)\n",
                      rbi.config.enabled ? 1 : 0, rbi.config.hostages ? 1 : 0,
                      lootSplitModeName(rbi.config.splitMode, false), rbi.config.hideoutEscape ? 1 : 0,
                      rbi.cashSdkAvailable ? 1 : 0, robberyPhaseName(rbs.phase, false), unsigned(rbs.progressPct),
                      rbs.robberiesStarted, rbs.robberiesCompleted, rbs.hostagesIntimidated,
                      unsigned(rbs.activeHostages), rbs.lootClaimsWon, rbs.lootSplitsSent + rbs.lootSplitsRecv,
                      rbs.lootClaimsDenied, static_cast<long long>(rbs.totalCashEarned),
                      static_cast<long long>(rbs.totalCashShared), static_cast<long long>(rbi.pendingCashDelta),
                      rbs.hideoutEscapes, rbs.localHidden ? 1 : 0, rbs.peerHidden ? 1 : 0, rbs.bothHidden ? 1 : 0);
        header += rbb;
    }
    {
        const auto eci = economy_.info();
        const auto& ecs = eci.stats;
        char ecb[256];
        std::snprintf(ecb, sizeof(ecb),
                      "Economy (S7.1/S7.6/S7.7): on=%d guestProf=%d cashTx=%d props=%d(%s) inv=%d cashSdk=%d | "
                      "cash=%lld(peer=%lld,spBak=%lld) tx=%u/%u(den=%u,rb=%u,dup=%u) | "
                      "props=%u(peer=%u) gar=%u/4 invInv=%u/%u/%u | items=%u(tx=%u/%u,used=%u)\n",
                      eci.config.enabled ? 1 : 0, eci.config.guestProfile ? 1 : 0, eci.config.cashTransfers ? 1 : 0,
                      eci.config.propertiesEnabled ? 1 : 0, propertyAccessName(eci.config.propertyAccess, false),
                      eci.config.inventoryEnabled ? 1 : 0, eci.cashSdkAvailable ? 1 : 0,
                      static_cast<long long>(ecs.localCash), static_cast<long long>(ecs.peerCash),
                      static_cast<long long>(eci.spBackupCash), ecs.transfersSent, ecs.transfersReceived,
                      ecs.transfersDenied, ecs.rollbacks, ecs.dupesBlocked, unsigned(ecs.localPropertyCount),
                      unsigned(ecs.peerPropertyCount), unsigned(ecs.localGarageCount), ecs.invitesSent,
                      ecs.invitesReceived, ecs.invitesAccepted, unsigned(ecs.localItemCount), ecs.itemsSent,
                      ecs.itemsReceived, ecs.itemsUsed);
        header += ecb;
    }
    {
        const auto shi = shops_.info(game::nowMs());
        const auto& shs = shi.stats;
        char shb[256];
        std::snprintf(shb, sizeof(shb),
                      "Shops & Workshops (S7.2/S7.4/S7.5/S7.6): shops=%d wmods=%d work=%d safe=%d cash=%d(sdk=%d) | "
                      "buy=%u/%u spent=$%lld | wmod=%u/%u(L=%u,P=%u) | rep=%u wash=%u tune=%u | sleep=%u(L=%d,P=%d) gar=%u\n",
                      shi.config.shopsEnabled ? 1 : 0, shi.config.weaponModsEnabled ? 1 : 0,
                      shi.config.workshopsEnabled ? 1 : 0, shi.config.safehousesEnabled ? 1 : 0,
                      shi.config.realCash ? 1 : 0, shi.cashSdkAvailable ? 1 : 0, shs.purchasesLocal, shs.purchasesPeer,
                      static_cast<long long>(shs.totalSpentLocal), shs.weaponModsSent, shs.weaponModsRecv,
                      unsigned(shs.localWeaponCompCount), unsigned(shs.peerWeaponCompCount), shs.workshopRepairs,
                      shs.workshopWashes, shs.workshopTunes, shs.sleepsCompleted, shs.sleepLocalAsked ? 1 : 0,
                      shs.sleepPeerAsked ? 1 : 0, shs.garageRecalls);
        header += shb;
    }
    {
        const auto msi = mission_.info();
        const auto& mss = msi.stats;
        char msb[384];
        std::snprintf(msb, sizeof(msb),
                      "Mission & Save (S8.2/S8.3/S8.5/S8.10): on=%d supGuest=%d(applied=%d,base=%d) invStart=%d "
                      "cutRel=%d far250=%d(far=%u) wheel=%d swMode=%s saveSync=%d flowSdk=%d | "
                      "phase=%s id=%u ent=%u cut=%d/%d rel=%d | start/end=%u/%u inv=%u/%u(acc=%u,dec=%u) conf=%u | "
                      "saves=%u/%u ack=%u/%u\n",
                      msi.config.enabled ? 1 : 0, msi.config.suppressGuestMissions ? 1 : 0,
                      msi.guestFlagApplied ? 1 : 0, msi.guestFlagBaseline ? 1 : 0, msi.config.inviteOnStart ? 1 : 0,
                      msi.config.releasePuppetCutscene ? 1 : 0, msi.config.farMissionEntities ? 1 : 0,
                      unsigned(mss.farMissionEntities), msi.config.wheelGuard ? 1 : 0,
                      storySwitchModeName(msi.config.switchMode, false), msi.config.saveSync ? 1 : 0,
                      msi.flowSdkAvailable ? 1 : 0, missionPhaseName(mss.phase, false), mss.activeMissionId,
                      unsigned(mss.missionEntityCount), mss.hostCutscene ? 1 : 0, mss.localCutscene ? 1 : 0,
                      mss.puppetReleaseWanted ? 1 : 0, mss.missionsStarted, mss.missionsEnded, mss.invitesSent,
                      mss.invitesReceived, mss.invitesAccepted, mss.invitesDeclined, mss.guestConflicts,
                      mss.saveCheckpointsSent, mss.saveCheckpointsRecv, mss.saveAcksSent, mss.saveAcksRecv);
        header += msb;
    }
    {
        const auto dgi = dialogue_.info();
        const auto& dgs = dgi.stats;
        char dgb[256];
        std::snprintf(dgb, sizeof(dgb),
                      "Dialogue & Calls (S8.6): on=%d sub=%d phone=%d speech=%d | conv=%d/%d phone=%d/%d(mode=%u) "
                      "subAct=%d | lines=%u/%u calls=%u/%u replay=%u(ok=%u,sil=%u) dup=%u rate=%u\n",
                      dgi.config.enabled ? 1 : 0, dgi.config.subtitles ? 1 : 0, dgi.config.phoneCalls ? 1 : 0,
                      dgi.config.speechReplay ? 1 : 0, dgs.localConversation ? 1 : 0, dgs.peerConversation ? 1 : 0,
                      dgs.localOnPhone ? 1 : 0, dgs.peerOnPhone ? 1 : 0, unsigned(dgi.localPhoneMode),
                      dgs.subtitleActive ? 1 : 0, dgs.linesSent, dgs.linesRecv, dgs.callsSent, dgs.callsRecv,
                      dgs.speechReplaysQueued, dgi.speechReplayed, dgi.speechSilent, dgs.dupesBlocked,
                      dgs.rateLimited);
        header += dgb;
    }
    {
        const auto sci = storyCoop_.info(game::nowMs());
        const auto& scs = sci.stats;
        char scb[320];
        std::snprintf(scb, sizeof(scb),
                      "Story Co-op (S8.1*/S8.4*/S8.7/S8.8/S8.9): h10Lock=%d(files=%u) staged=%d/%d digestMatch=%d | "
                      "puppetRel=%d comp=%d(%u/%u) | cutMode=%u synced=%u(nat=%u,curt=%u,skip=%u) drift=%d ms | "
                      "objs=%u cp=%u | solo=%d spec=%d/%d camFresh=%d | stream=%u/%u\n",
                      scs.autosaveLocked ? 1 : 0, sci.lockedFileCount, scs.stagedReady ? 1 : 0,
                      scs.peerStagedReady ? 1 : 0, scs.flowDigestMatch ? 1 : 0, scs.puppetReleaseActive ? 1 : 0,
                      scs.companionHintActive ? 1 : 0, scs.companionHintsSent, scs.companionHintsRecv,
                      unsigned(scs.cutsceneMode), scs.cutscenesSynced, scs.cutscenesNative, scs.cutscenesCurtain,
                      scs.cutscenesSkipped, scs.cutsceneDriftMs, unsigned(scs.objectiveCount), scs.checkpointsSynced,
                      scs.soloMissionActive ? 1 : 0, scs.spectating ? 1 : 0, scs.peerSpectating ? 1 : 0,
                      scs.spectateCamFresh ? 1 : 0, scs.streamIn, scs.streamOut);
        header += scb;
    }
    {
        const auto pri = presence_.info(game::nowMs());
        const auto& prs = pri.stats;
        char prb[320];
        std::snprintf(prb, sizeof(prb),
                      "Interiors & Activities (S9.2/S9.3): int=%d port=%d act=%d | local=%u/%08X peer=%u/%08X "
                      "same=%d pin=%d(rdy=%d,in=%u,out=%u) | ent=%u/%u room=%u/%u portRef=%u | "
                      "actL=%s actP=%s par=%d inv=%u/%u(acc=%u) res=%u dup=%u\n",
                      pri.config.interiorsEnabled ? 1 : 0, pri.config.portalRefreshEnabled ? 1 : 0,
                      pri.config.sideActivitiesEnabled ? 1 : 0, prs.localInterior.interiorId, prs.localInterior.roomKey,
                      prs.peerInterior.interiorId, prs.peerInterior.roomKey, prs.sameInterior ? 1 : 0,
                      pri.pinnedLocalInterior, pri.pinnedInteriorReady ? 1 : 0, prs.interiorsPinned,
                      prs.interiorsUnpinned, prs.interiorEntersSent, prs.interiorEntersRecv, prs.roomChangesSent,
                      prs.roomChangesRecv, prs.portalRefreshesTriggered,
                      sideActivityName(prs.localActivity.kind, false), sideActivityName(prs.peerActivity.kind, false),
                      prs.parallelActivitiesActive ? 1 : 0, prs.invitesSent, prs.invitesRecv, prs.invitesAccepted,
                      prs.resultsShared, prs.dupesBlocked);
        header += prb;
    }
    {
        const auto pti = presentation_.info();
        const auto& pts = pti.stats;
        char ptb[256];
        std::snprintf(ptb, sizeof(ptb),
                      "Presentation (S11.2/S11.3): fx=%d snd=%d postfx=0x%08X trans=%d | "
                      "flights=%u cues=%u wavs=%u pfx=%u/%u | alphaIn=%u alphaOut=%u | "
                      "fades(rev=%u,cp=%u,disc=%u,body=%u)\n",
                      pti.config.skycamFx ? 1 : 0, pti.config.skycamSound ? 1 : 0, pti.config.skycamPostFxHash,
                      pti.config.transitions ? 1 : 0, pts.skyFlights, pts.skyHopCues, pts.skySoundsPlayed,
                      pts.postFxStarted, pts.postFxStopped, pts.puppetFadeIns, pts.puppetFadeOuts, pts.reviveFades,
                      pts.checkpointFades, pts.disconnectFades, pts.bodyRestoreFades);
        header += ptb;
    }
    {
        const auto ls = puppet_.lookStats();
        const auto& ss = speech_.stats();
        char lsb[256];
        std::snprintf(lsb, sizeof(lsb),
                      "Look & Speech (S2.5/S2.8) + Switch (S8.5): look=%d(upd=%u,eye=%u,aimYield=%u) | "
                      "speech=%d(tx=%u,rx=%u,play=%u,sil=%u,dup=%u,rng=%u) | switchBlk=%u mode=%s\n",
                      game::lookEnabled() ? 1 : 0, ls.updates, ls.eyeContacts, ls.yieldedToAim, speechOn_ ? 1 : 0,
                      ss.sent, ss.recv, ss.played, ss.silent, ss.dupesBlocked, ss.rangeFiltered, switchSoloBlocked_,
                      storySwitchModeName(mission_.config().switchMode, false));
        header += lsb;
    }
    {
        const auto exi = explosions_.info();
        const auto& exs = exi.stats;
        char exb[256];
        std::snprintf(exb, sizeof(exb),
                      "Explosions & Fires (S3.7): on=%d dmg=%d fires=%d | expl=%u/%u echo=%u rate=%u rep=%u | "
                      "fires=%u/%u act=%u/%u exp=%u | entFire=%u/%u\n",
                      exi.config.enabled ? 1 : 0, exi.config.allowRemoteDamage ? 1 : 0, exi.config.syncFires ? 1 : 0,
                      exs.explosionsSent, exs.explosionsRecv, exs.explosionsSuppressedEcho, exs.explosionsDroppedRate,
                      exs.explosionsRejectedReplay, exs.firesSent, exs.firesRecv, unsigned(exs.activeLocalFires),
                      unsigned(exs.activeRemoteFires), exs.firesExpired, exs.entityFiresSent, exs.entityFiresRecv);
        header += exb;
    }
    {
        const auto pf = perf_.stats();
        const auto& sec = traffic_.latest();
        char pfb[384];
        std::snprintf(pfb, sizeof(pfb),
                      "Frame Budget (S12.5): ema=%.2f ms last=%.2f ms dampen=%u sliceCap=%u trans=%u defer=%u | "
                      "avg(shared=%.2f send=%.2f ctrl=%.2f poll=%.2f draw=%.2f flush=%.2f) "
                      "peak(shared=%.2f send=%.2f ctrl=%.2f poll=%.2f draw=%.2f flush=%.2f) ms\n",
                      pf.emaTickUs / 1000.0, pf.lastTickUs / 1000.0, unsigned(pf.dampenLevel),
                      unsigned(pf.ambientSliceCap), pf.dampenTransitions, pf.heavyDeferrals,
                      sec.tickAvgPhasesUs.shared / 1000.0, sec.tickAvgPhasesUs.sendLocal / 1000.0,
                      sec.tickAvgPhasesUs.controllers / 1000.0, sec.tickAvgPhasesUs.pollNet / 1000.0,
                      sec.tickAvgPhasesUs.draw / 1000.0, sec.tickAvgPhasesUs.flushNet / 1000.0,
                      sec.tickPeakPhasesUs.shared / 1000.0, sec.tickPeakPhasesUs.sendLocal / 1000.0,
                      sec.tickPeakPhasesUs.controllers / 1000.0, sec.tickPeakPhasesUs.pollNet / 1000.0,
                      sec.tickPeakPhasesUs.draw / 1000.0, sec.tickPeakPhasesUs.flushNet / 1000.0);
        header += pfb;
    }
    if (discord) {
        char dcb[320];
        std::snprintf(dcb, sizeof(dcb),
                      "Discord RPC (S13): on=%d conn=%d ready=%d pipe=%d | allowJoin=%d inviteReady=%d uriReg=%d | "
                      "user=%s | sent=%u req=%u(acc=%u,dec=%u,pend=%u) joins=%u badSec=%u err=%u recon=%u\n",
                      discord->enabled ? 1 : 0, discord->connected ? 1 : 0, discord->ready ? 1 : 0, discord->pipeIndex,
                      discord->allowJoin ? 1 : 0, discord->inviteReady ? 1 : 0, discord->uriRegistered ? 1 : 0,
                      discord->discordUser.empty() ? "-" : discord->discordUser.c_str(), discord->activitiesSent,
                      discord->joinRequestsIn, discord->joinAccepted, discord->joinDeclined, discord->pendingRequests,
                      discord->joinsReceived, discord->invalidSecrets, discord->errorsIn, discord->reconnects);
        header += dcb;
        if (!discord->activeSummary.empty()) header += "  Active presence: " + discord->activeSummary + "\n";
        if (!discord->lastError.empty()) header += "  Last Discord error: " + discord->lastError + "\n";
    }
    {
        const auto wsi = worldState_.info();
        const auto& wss = wsi.stats;
        char wsb[256];
        std::snprintf(wsb, sizeof(wsb),
                      "WorldState (S3.9): on=%d bridge=%s | ep=%u seq=%u | ipls=%u/%u sets=%u/%u | "
                      "ovr=%u/%u snap=%u/%u diff=%u/%u ops=%u rest=%u | storyMismatch=%d digest=%016llX\n",
                      wsi.config.enabled ? 1 : 0, wss.usingSdkBridge ? "LuzHook-SDK" : "direct-fallback", wss.epoch,
                      wss.seq, unsigned(wss.activeIpls), unsigned(wss.trackedIpls), unsigned(wss.activeSets),
                      unsigned(wss.trackedSets), unsigned(wss.guestOverridesIpl), unsigned(wss.guestOverridesSet),
                      wss.snapshotsSent, wss.snapshotsRecv, wss.diffsSent, wss.diffsRecv, wss.opsApplied,
                      wss.opsRestored, wss.storyMismatch ? 1 : 0, static_cast<unsigned long long>(wss.worldDigest));
        header += wsb;
    }
    {
        const auto rs = resync_.stats();
        char rsb[220];
        std::snprintf(rsb, sizeof(rsb),
                      "Resync (S12.6): auto=%u manual=%u | txReq=%u rxReq=%u sum=%u ack=%u | "
                      "entResent=%u entPruned=%u | streak=%u lastMask=%s\n",
                      rs.autoTriggered, rs.manualTriggered, rs.requestsSent, rs.requestsRecv, rs.summariesRecv,
                      rs.acksRecv, rs.entitiesResent, rs.entitiesPruned, unsigned(rs.consecutiveDesync),
                      resyncMaskText(rs.lastMask, false).c_str());
        header += rsb;
    }
    {
        const auto sti = streaming_.info(game::nowMs());
        const auto& sts = sti.stats;
        char stb[256];
        std::snprintf(stb, sizeof(stb),
                      "Streaming (S3.10): on=%d range=%.0f/%.0fm blip=%d(%d) | zone=%s dist=%.0fm | peerInt=%u | "
                      "farIn=%u strIn=%u(to=%u) collReq=%u | farTx/Rx=%u/%u saved=%u\n",
                      sti.config.enabled ? 1 : 0, sti.config.showDistM, sti.config.hideDistM,
                      sti.config.farBlip ? 1 : 0, sti.farBlipActive ? 1 : 0, streamZoneName(sts.zone, false),
                      sts.distanceM >= 0.f ? sts.distanceM : -1.f, sts.peerInteriorId, sts.farEntries,
                      sts.streamInsCompleted, sts.streamInTimeouts, sts.collisionRequests, sts.farSent, sts.farRecv,
                      sts.nearPacketsSaved);
        header += stb;
    }
    {
        const auto ci = comms_.info(game::nowMs());
        const auto& cs = ci.stats;
        static const char* const blips[] = {"none", "figure", "coordinate"};
        char cb[320];
        std::snprintf(cb, sizeof(cb),
                      "Comms (S10): blip=%d(%s%s) colour=%d waypoint=%d chat=%d ping=%d(snd=%d) hud=%d edge=%d | "
                      "marker=%d peerWp=%d | chatTx/Rx=%u/%u limited=%u/%u | pingTx/Rx=%u/%u plim=%u/%u | "
                      "wpTx/Rx=%u/%u stale=%u bad=%u\n",
                      ci.config.blip ? 1 : 0, blips[static_cast<int>(ci.blip) % 3], ci.entityFailed ? ", no entity blip" : "",
                      ci.config.colour ? 1 : 0, static_cast<int>(ci.config.waypoint), ci.config.chat ? 1 : 0,
                      ci.config.pings ? 1 : 0, ci.config.pingSound ? 1 : 0, ci.config.hud ? 1 : 0,
                      ci.config.edgeArrows ? 1 : 0, ci.markerShown ? 1 : 0, ci.peerWaypoint ? 1 : 0, cs.chatSent,
                      cs.chatRecv, cs.chatLimitedOut, cs.chatLimitedIn, cs.pingSent, cs.pingRecv, cs.pingLimitedOut,
                      cs.pingLimitedIn, cs.waypointSent, cs.waypointRecv, cs.stale, cs.bad);
        header += cb;
    }
    {
        const auto vi = vehCtrl_.info();
        const auto& vs = vi.stats;
        char vb[256];
        std::snprintf(vb, sizeof(vb),
                      "Vehicles (S4.2/S4.3): redir=%d take=%d autoSwap=%d driveby=%d | veh=%u seats=%d/%d phase=%s | "
                      "claim=%u/%u grant=%u/%u deny=%u/%u(drvProt=%u) rel=%u/%u | swap=%u/%u/%u(ok=%u to=%u) take=%u "
                      "rdr=%u drvby=%u\n",
                      vi.config.passengerRedirect ? 1 : 0, vi.config.autoTakeover ? 1 : 0,
                      vi.config.autoAcceptSwap ? 1 : 0, vi.config.drivebySync ? 1 : 0, unsigned(vi.sharedVehId),
                      int(vi.localSeat), int(vi.peerSeat), swapPhaseName(vi.swapPhase, false), vs.claimsSent,
                      vs.claimsReceived, vs.grantsSent, vs.grantsReceived, vs.deniesSent, vs.deniesReceived,
                      vs.driverProtectedDenies, vs.releasesSent, vs.releasesReceived, vs.swapsRequested,
                      vs.swapsAccepted, vs.swapsDenied, vs.swapsCompleted, vs.swapsTimedOut, vs.takeoversRequested,
                      vs.redirectsTriggered, vs.drivebyShots);
        header += vb;
        std::snprintf(vb, sizeof vb, "Radio: tx=%u rx=%u applied=%u\n",
                      vs.radioSent, vs.radioReceived, vs.radioApplied);
        header += vb;
    }
    {
        const auto vdi = vehDetail_.info();
        const auto& vds = vdi.stats;
        char vdb[256];
        std::snprintf(vdb, sizeof(vdb),
                      "VehicleDetails (S4.4-S4.7): dmg=%d remDmg=%d lightsHorn=%d profiles=%d liveApp=%d | "
                      "kind=%s tracked=%u | det=%u/%u act=%u/%u | remRep=%u/%u(den=%u) expl=%u(sup=%u) "
                      "horn=%u door=%u appUpd=%u\n",
                      vdi.config.damage ? 1 : 0, vdi.config.remoteDamage ? 1 : 0,
                      vdi.config.lightsAndHorn ? 1 : 0, vdi.config.typeProfiles ? 1 : 0,
                      vdi.config.liveAppearance ? 1 : 0, vehicleKindName(vds.activeKind, false),
                      vds.trackedVehicles, vds.detailsSent, vds.detailsRecv, vds.actionsSent, vds.actionsRecv,
                      vds.remoteReportsSent, vds.remoteReportsAccepted, vds.remoteReportsDenied, vds.explosionsSynced,
                      vds.explosionsSuppressed, vds.hornsSynced, vds.doorsSynced, vds.appearanceUpdates);
        header += vdb;
    }
    {
        const auto voi = vehOwner_.info();
        const auto& vos = voi.stats;
        char vob[256];
        std::snprintf(vob, sizeof(vob),
                      "Personal & Carjack (S4.9/S4.10): pers=%d bring=%d saved=%d(%zu mods) local=%u(%s) peer=%u(%s) "
                      "spawn=%u blk=%u | jack=%d start=%u rx=%u grant=%u done=%u den=%u to=%u eject=%u crime=%u\n",
                      voi.config.personalEnabled ? 1 : 0, voi.config.bringOnJoin ? 1 : 0,
                      voi.hasSavedPersonal ? 1 : 0, voi.savedModCount, unsigned(voi.localPersonalId),
                      personalVehAccessName(voi.localAccess, false), unsigned(voi.peerPersonalId),
                      personalVehAccessName(voi.peerAccess, false), vos.personalSpawned, vos.personalAccessBlocked,
                      voi.config.carjackSync ? 1 : 0, vos.carjacksStarted, vos.carjacksReceived, vos.carjacksGranted,
                      vos.carjacksCompleted, vos.carjacksDenied, vos.carjacksTimedOut, vos.npcDriversEjected,
                      vos.crimeHooksFired);
        header += vob;
    }
    {
        const auto& is = interaction_.stats();
        const auto& ic = interaction_.config();
        char inb[280];
        std::snprintf(inb, sizeof(inb),
                      "Interaction (S14): on=%d style=%s ctx=%s page=%u input=%s | natFocus=%d natPrompts=%d(%u) "
                      "tauntHide=%d holdComp=%d | hits=%u pgSw=%u act=%u greet=%u/%u ack=%u/%u comp=%u/%u hint=%u/%u "
                      "abort=%u rate=%u bad=%u\n",
                      ic.enabled ? 1 : 0, interactionStyleName(ic.style, false),
                      interactionContextName(is.activeContext, false), unsigned(is.activePage),
                      inputKindName(is.inputKind, false), is.nativeFocusActive ? 1 : 0, is.nativePromptsActive ? 1 : 0,
                      unsigned(is.nativePromptCount), is.vanillaTauntHidden ? 1 : 0, is.companionHolding ? 1 : 0,
                      is.focusHits, is.pageSwitches, is.actionsTriggered, is.greetsSent, is.greetsRecv, is.acksSent,
                      is.acksRecv, is.companionHoldsSent, is.companionHoldsRecv, is.hintsSent, is.hintsRecv,
                      is.holdsAborted, is.rateLimited, is.badPackets);
        header += inb;
    }
    {
        const auto& ms = mapUi_.stats();
        const auto& mc = mapUi_.config();
        char mub[280];
        std::snprintf(mub, sizeof(mub),
                      "MapUi (S16): on=%d indep=%d passAdopt=%d(saved=%d,ovrd=%d) follow=%d | reOk=%d mapOpen=%d "
                      "hash=0x%08X hovBlip=%d | ownChg=%u peerChg=%u pAd=%u pRes=%u flw=%u/%u/%u clk=%u/%u "
                      "ev=%u/%u rate=%u bad=%u\n",
                      mc.enabled ? 1 : 0, mc.independentWaypoints ? 1 : 0, ms.passengerAdopted ? 1 : 0,
                      ms.savedOwnActive ? 1 : 0, ms.manualOverrideInRide ? 1 : 0, ms.followActive ? 1 : 0,
                      ms.pauseMapReOk ? 1 : 0, ms.pauseMapOpen ? 1 : 0, ms.lastMapStateHash, ms.lastHoveredBlip,
                      ms.ownWpChanges, ms.peerWpChanges, ms.passengerAdopts, ms.passengerRestores, ms.followStarts,
                      ms.followUpdates, ms.followArrivals, ms.dotClicksPartner, ms.dotClicksWaypoint, ms.eventsSent,
                      ms.eventsRecv, ms.rateLimited, ms.badPackets);
        header += mub;
    }
    {
        const auto& pt = phoneTrade_.view();
        const auto& ps = phoneTrade_.stats();
        char ptb[280];
        std::snprintf(ptb, sizeof(ptb),
                      "PhoneTrade (S15): on=%d tiles=%d buckMe=%d lm=%d | phone=%d home=%d bmApp=%d appOpen=%d | "
                      "bank=%lld pocket=%lld | out=%u/%u in=%u/%u rb=%u to=%u fb=%u dup=%u bad=%u rec=%u\n",
                      pt.enabled ? 1 : 0, pt.nativeTiles ? 1 : 0, pt.buckMePrompt ? 1 : 0,
                      pt.luzMenuAvailable ? 1 : 0, pt.phoneActive ? 1 : 0, pt.homeScreenActive ? 1 : 0,
                      pt.buckMeActive ? 1 : 0, pt.appOpen ? 1 : 0, static_cast<long long>(pt.bankCash),
                      static_cast<long long>(pt.pocketCash), ps.offersSent, ps.commitsOut, ps.offersRecv, ps.commitsIn,
                      ps.rollbacks, ps.timeouts, ps.pocketFallbacks, ps.duplicatesBlocked, ps.badPackets,
                      ps.ledgerRecoveries);
        header += ptb;
    }
    header += "Upload cap: " + (uploadKb_ ? std::to_string(uploadKb_) + " kB/s" : std::string("off")) +
              "  |  Pacer: " + std::to_string(static_cast<int>(pacer_.scale() * 100)) + "%  |  SimLine: " +
              (simLine_ > 0 ? kNetProfiles[simLine_].name : "off") + "\n";
    if (!status_.checks.empty()) {
        header += "Compatibility: ";
        for (size_t i = 0; i < status_.checks.size(); i++) {
            const Check& c = status_.checks[i];
            if (i) header += " | ";
            header += c.mine + "/" + c.theirs;
        }
        header += "\n";
    }

    const std::string text = traffic_.report(header, status_.sync);
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f) {
        say(german() ? "Diagnose konnte nicht gespeichert werden" : "could not write diagnostic snapshot", true, 3);
        return {};
    }
    const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    std::fclose(f);
    if (!ok) {
        say(german() ? "Diagnose konnte nicht gespeichert werden" : "could not write diagnostic snapshot", true, 3);
        return {};
    }
    traffic_.note(game::nowMs(), "snapshot saved: " + shortName);
    say((german() ? "Diagnose gespeichert: " : "diagnostics saved: ") + shortName, true, 1);
    return shortName;
}

LocalSyncState Ghost::buildSyncState(uint32_t now) {
    LocalSyncState st;
    const auto census = shared_.census();
    st.entityCount = census.count;
    st.entityHash = census.hash;
    if (roles_.active()) {
        st.hostLead = guest_ ? roles_.theirs() : roles_.mine();
        st.guestLead = guest_ ? roles_.mine() : roles_.theirs();
        st.swaps = roles_.swaps();
    }
    if (!worldCacheAt_ || timeDiff(now, worldCacheAt_) >= 1000) {
        worldCacheAt_ = now ? now : 1;
        const WorldState ws = game::readWorld(now);
        worldCacheMin_ = static_cast<uint16_t>(ws.hours * 60 + ws.minutes);
        worldCacheWeather_ = ws.weatherNext;
    }
    st.worldMin = worldCacheMin_;
    st.weather = worldCacheWeather_;
    if (puppet_.alive() && lastPeerSampleMs_) {
        st.peerSampleTimeMs = lastPeerSampleMs_;
        st.peerSeenPos = lastPuppetRenderedPos_;
    }
    return st;
}

void Ghost::goodbye(bool tryOnly) {
    preflight_.shutdown();
    std::unique_lock<std::recursive_mutex> lock(netLock_, std::defer_lock);
    if (tryOnly) {
        if (!lock.try_lock()) return;
    } else {
        lock.lock();
    }
    closeNetLog();
    if (source_ != Source::Net) return;
    link_.stop();
    for (auto& o : link_.outbox()) udp_.send(o.to, o.data);
    link_.outbox().clear();
    udp_.close();
}

// S1.5 + S2.1: what the roles decided, into the game via BodyController (safe context gating, vehicle seat & full
// weapon/ammo preservation, delayed restore, emergency unpark and post-reload PERSCHAR recovery).
void Ghost::rolesTick(uint32_t now) {
    if (story_.view().switching) return;
    roles_.tick(now);
    std::vector<Roles::Action> acts;
    acts.swap(roles_.actions());
    for (const auto& a : acts) {
        switch (a.kind) {
        case Roles::Action::Kind::Send: {
            std::lock_guard<std::recursive_mutex> lock(netLock_);
            link_.post(encodeEvent(a.event));
            break;
        }
        case Roles::Action::Kind::Become: body_.setTarget(a.lead, true, true); break;
        case Roles::Action::Kind::Say: {
            const std::string other = leadText(roles_.theirs(), true);
            std::string t = a.text;
            if (german()) {
                if (a.text == "swap: asked, waiting for the other") t = "Tausch gefragt: " + other + " muss auch tauschen wollen";
                else if (a.text == "swap: the other asks") t = other + " will die Figur tauschen: geh zu ihr/ihm und halte T";
                else if (a.text == "swap: no answer") t = "Tausch abgelaufen: keine Antwort";
                else if (a.text == "swapped") t = std::string("Getauscht: Du bist jetzt ") + leadText(roles_.mine(), true);
                else if (a.text == "swap: both agree") t = "Beide wollen tauschen";
            }
            say(t, true, a.text == "swapped" ? 1 : 0);
            break;
        }
        }
    }
    // Lost and not back within a minute: the player gets the game's own lead back.
    if (droppedAt_ && !roles_.active() && timeDiff(now, droppedAt_) > 60000) {
        droppedAt_ = 0;
        presentation_.onBodyRestored(now);
        body_.requestRestore();
    }
    if (roles_.active()) droppedAt_ = 0;

    struct BodyBridge {
        Ghost* self;
        Vec3 puppetPos;
        float puppetHeading = 0;
    } br{this, {}, 0.f};

    game::Body::Hooks hooks;
    hooks.skyCamActive = sky_.active();
    hooks.skyCamReady = sky_.waiting();
    hooks.puppetMatchesTarget = puppet_.alive() && roles_.active() && roles_.mine() != Lead::None &&
                                game::modelOf(puppet_.ped()) == modelOfLead(roles_.mine());
    hooks.ctx = &br;
    hooks.releasePuppet = [](void* ctx) -> Entity {
        auto* b = static_cast<BodyBridge*>(ctx);
        b->puppetPos = b->self->puppet_.position();
        b->puppetHeading = ENTITY::GET_ENTITY_HEADING(b->self->puppet_.ped());
        b->self->animTrack_.clear();
        return b->self->puppet_.release();
    };
    hooks.takePuppet = [](void* ctx, Entity ped, bool keep) {
        auto* b = static_cast<BodyBridge*>(ctx);
        b->self->puppet_.take(ped, b->puppetPos, b->puppetHeading, keep);
    };
    hooks.say = [](void* ctx, const std::string& text, bool popup, int tone) {
        static_cast<BodyBridge*>(ctx)->self->say(text, popup, tone);
    };

    const uint32_t switchesBefore = body_.info().switches;
    body_.tick(now, hooks);
    if (body_.info().switches != switchesBefore) {
        game::beginLocalFrame(now);
        if (roles_.active()) {
            wantSpawn_ = wantSpawn_ || !puppet_.alive();
            appearance_.onSessionOrBodyChange();
        }
    }
}

void Ghost::restoreBody() {
    if (source_ == Source::Net) return;
    presentation_.onBodyRestored(game::nowMs());
    body_.restore();
}

void Ghost::swapKey(bool held) {
    const uint32_t now = game::nowMs();
    // S14: when the bottom-right target-focus menu owns T/Y (PedFoot page 0 or SharedVehicle), avoid double-triggering.
    const auto& ifr = interaction_.frame();
    if (ifr.visible && ifr.suppressHeadPill &&
        ((ifr.context == InteractionContext::PedFoot && ifr.page == 0) ||
         ifr.context == InteractionContext::SharedVehicle)) {
        holdSince_ = 0;
        holdDone_ = false;
        status_.swapHold = 0;
        return;
    }
    const bool beside = status_.swapNear;
    if (!held || !beside || !roles_.active() || story_.view().switching) {
        holdSince_ = 0;
        holdDone_ = false;
        status_.swapHold = 0;
        return;
    }
    if (!holdSince_) holdSince_ = now;
    status_.swapHold = std::min(1.f, (now - holdSince_) / 700.f);
    if (status_.swapHold >= 1 && !holdDone_) {
        holdDone_ = true;
        if (roles_.asked()) roles_.cancel(now);
        else roles_.ask(now);
    }
}

void Ghost::swapToggle() {
    const uint32_t now = game::nowMs();
    if (!roles_.active() || story_.view().switching) return;
    if (roles_.asked()) roles_.cancel(now);
    else roles_.ask(now);
}

bool Ghost::peerPosition(Vec3& out, bool* inVehicle) const {
    const PedState* ped = peds_.newest();
    const bool parked = streaming_.hasPeerFarPresence();
    if (ped && (!parked || timeDiff(ped->timeMs, streaming_.peerFarPresence().timeMs) >= 0)) {
        out = ped->pos;
        if (inVehicle) *inVehicle = ped->move == Move::Vehicle;
        return true;
    }
    if (!parked) return false;
    out = streaming_.peerFarPresence().pos;
    if (inVehicle) *inVehicle = (streaming_.peerFarPresence().flags & kFarFlagInVehicle) != 0;
    return true;
}

// S10: partner blip, shared waypoint and the HUD's numbers. Also without a partner: then the blips go.
void Ghost::tickComms(uint32_t now) {
    game::CommsPeer p;
    p.connected = source_ == Source::Net && link_.state() == Link::State::Connected;
    p.host = !guest_;
    p.lead = roles_.theirs() != Lead::None ? roles_.theirs() : leadOfModel(link_.peerModel());
    p.name = status_.peerName;
    p.puppet = puppet_.ped();
    p.puppetShown = puppet_.alive() && !puppet_.farParked() && !sky_.active();
    p.farZone = streaming_.info(now).stats.zone == StreamZone::Far;
    p.farBlipWanted = streaming_.config().farBlip;
    p.havePos = p.connected && peerPosition(p.pos, &p.inVehicle);
    comms_.setIndependentWaypoints(mapUi_.config().enabled && mapUi_.config().independentWaypoints);
    comms_.setSuppressWaypointEcho(mapUi_.suppressCommsEcho());
    comms_.setExternalPeerWaypoint(mapUi_.hud().peerWpActive, mapUi_.hud().peerWpPos);
    comms_.tick(link_, p, shared_, now);
    streaming_.noteFarBlip(p.farZone && comms_.blipMode() == BlipMode::Coord);

    // S16: Independent dual waypoints, lossless passenger minimap adoption & FollowPartner live tracking.
    game::MapUiFiberContext mctx{};
    mctx.connected = p.connected;
    const auto& lf = game::localFrame();
    mctx.localValid = lf.meValid;
    mctx.localPos = lf.myPos;
    const auto vi = vehCtrl_.info();
    mctx.sameVehicle = vi.sameVehicle;
    mctx.localIsDriver = (vi.localSeat == kSeatDriver);
    mctx.partnerValid = p.havePos;
    mctx.partnerPos = p.pos;
    mctx.partnerBlipHandle = comms_.partnerBlipHandle();
    mctx.markerBlipHandle = comms_.markerBlipHandle();
    mctx.commsPeerWpActive = comms_.peerHasWaypoint();
    mctx.commsPeerWpPos = comms_.peerWaypointPos();
    mctx.hasProbeTelemetry = hasMapProbe_;
    mctx.probeTelemetry = mapProbe_;
    mctx.hoverTelemetry = mapHover_;
    mapUi_.tick(link_, mctx, now, [this](const std::string& text, bool pop, int tone) { say(text, pop, tone); });
    comms_.setSuppressWaypointEcho(mapUi_.suppressCommsEcho());
    comms_.setExternalPeerWaypoint(mapUi_.hud().peerWpActive, mapUi_.hud().peerWpPos);
    status_.mapUiCfg = mapUi_.config();
    status_.mapUiHud = mapUi_.hud();
    status_.mapUiStats = mapUi_.stats();
}

void Ghost::chat(const std::string& text) {
    std::lock_guard<std::recursive_mutex> lock(netLock_);
    if (source_ != Source::Net) return;
    comms_.say(link_, text, name_, game::nowMs(),
               [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
}

void Ghost::placePing() {
    if (source_ != Source::Net) return;
    const uint32_t now = game::nowMs();
    const std::string who =
        !name_.empty() ? name_
                       : (roles_.mine() == Lead::Lucia ? "Lucia"
                          : roles_.mine() == Lead::Jason ? "Jason"
                                                         : (guest_ ? "Gast" : "Host"));
    std::lock_guard<std::recursive_mutex> lock(netLock_);
    if (comms_.placePing(link_, shared_, who, now,
                         [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); })) {
        traffic_.note(now, "comms (S10.4): 3D ping sent");
    }
}

void Ghost::setCommsBlip(bool on) {
    comms_.setBlip(on);
    say(german() ? (on ? "Partner-Blip: an" : "Partner-Blip: aus") : (on ? "partner blip: on" : "partner blip: off"),
        true, 0);
}

void Ghost::setCommsColour(bool on) {
    comms_.setColour(on);
    say(german() ? (on ? "Blip in Rollenfarbe: an" : "Blip in Rollenfarbe: aus")
                 : (on ? "role colour on blips: on" : "role colour on blips: off"),
        true, 0);
}

void Ghost::setWaypointMode(int mode) {
    comms_.setWaypointMode(mode);
    static const char* const en[] = {"off", "partner marker", "adopt"};
    static const char* const de[] = {"aus", "Partner-Markierung", "übernehmen"};
    const int m = static_cast<int>(comms_.config().waypoint) % 3;
    say(german() ? std::string("Wegpunkt teilen: ") + de[m] : std::string("waypoint sharing: ") + en[m], true, 0);
}

void Ghost::setCommsChat(bool on) {
    comms_.setChat(on);
    say(german() ? (on ? "Text-Chat: an" : "Text-Chat: aus") : (on ? "text chat: on" : "text chat: off"), true, 0);
}

void Ghost::setCommsPings(bool on) {
    comms_.setPings(on);
    say(german() ? (on ? "3D-Pings (S10.4): an" : "3D-Pings (S10.4): aus")
                 : (on ? "3D pings (S10.4): on" : "3D pings (S10.4): off"),
        true, 0);
}

void Ghost::setCommsPingSound(bool on) {
    comms_.setPingSound(on);
    say(german() ? (on ? "Ping-Ton: an" : "Ping-Ton: aus") : (on ? "ping sound: on" : "ping sound: off"), true, 0);
}

void Ghost::setPartnerHud(bool on) {
    comms_.setHud(on);
    say(german() ? (on ? "Partner-HUD: an" : "Partner-HUD: aus") : (on ? "partner HUD: on" : "partner HUD: off"), true, 0);
}

void Ghost::setHudEdgeArrows(bool on) {
    comms_.setEdgeArrows(on);
    say(german() ? (on ? "Bildschirmrand-Pfeile (S10.8): an" : "Bildschirmrand-Pfeile (S10.8): aus")
                 : (on ? "screen-edge arrows (S10.8): on" : "screen-edge arrows (S10.8): off"),
        true, 0);
}

void Ghost::reset() {
    story_.start(!guest_);
    storyAutoOfferTried_ = false;
    storyAutoStaged_ = false;
    speech_.reset();
    puppet_.resetLookStats();
    animTrack_.clear();
    animSender_ = {};
    lastPeerPose_ = Pose::Off;
    vitalsSender_.reset();
    peerVitals_.reset();
    appearance_.reset();
    interaction_.onLeave();
    mapUi_.newPeer();
    phoneTrade_.onDisconnect(game::activeLocalPed(), game::nowMs(),
                             [this](const std::string& text, bool pop, int tone) { say(text, pop, tone); });
    phoneTrade_.newPeer(static_cast<uint64_t>(GetTickCount64()) ^ (static_cast<uint64_t>(linkGen_) << 24) ^ 0x5150ull);
    worldSaid_ = false;
    lastWeather_ = 0;
    probing_ = false;
    nextWorld_ = 0;
    lastPeerSampleMs_ = 0;
    lastDrawNowMs_ = 0;
    lastPeerStateTimeMs_ = 0;
    peerIntervalMs_ = 55.f;
    lastPuppetRenderedPos_ = {};
    peerPause_.reset();
    wanted_.reset(!guest_, game::nowMs(), puppet_.ped());
    worldProps_.reset(!guest_, true);  // Keep 64-door override ring table across reconnects for DoorSnapshot
    explosions_.reset(!guest_);
    gunplay_.reset();
    puppet_.resetGunplayStats();
    damage_.reset(!guest_, game::nowMs());
    downed_.reset(!guest_, game::nowMs());
    worldState_.reset(!guest_);
    streaming_.reset();
    comms_.newPeer();
    vehCtrl_.reset(game::nowMs());
    vehDetail_.reset();
    vehOwner_.reset(!guest_, game::nowMs());
    robbery_.reset(!guest_, game::nowMs());
    economy_.reset(!guest_, game::nowMs());
    mission_.reset(!guest_, game::nowMs());
    dialogue_.reset(!guest_, game::nowMs());
    shared_.setMissionRange(false);
    storyCoop_.reset(!guest_, game::nowMs());
    presence_.reset(game::nowMs(), puppet_.ped());
    shops_.reset(!guest_, game::nowMs());
    if (!disconnectFadePending_) {
        presentation_.reset(puppet_);
        puppet_.destroy();
    }
    shared_.reset(!guest_, true);
    combat_.clear();
    peds_.clear();
    vehicles_.clear();
    playout_.reset();
}

// The socket, every frame: what arrived through the link, Hellos and keep-alives out, connects and losses.
void Ghost::pollNet(uint32_t now, bool& justConnected) {
    justConnected = false;
    std::lock_guard<std::recursive_mutex> lock(netLock_);
    lastResumeTick64_ = GetTickCount64();
    if (pausedSent_) {  // scripts run again
        pausedSent_ = false;
        status_.paused = false;
        if (source_ == Source::Net) link_.post(encodeEvent(PauseEvent{false}));
        traffic_.note(now, "local game resumed");
        logLine("LuzLink: the game runs again: the partner knows");
    }
    if (source_ != Source::Net) return;
    pumpUdp(now, game::nowUs());
    stepRoom(now);  // S1.11: a room's host answered
    link_.tick(now);
    netConnected_.store(link_.state() == Link::State::Connected, std::memory_order_release);
    if (link_.generation() != linkGen_) {  // someone (new) is there
        if (disconnectFadePending_) {
            disconnectFadePending_ = false;
            presentation_.reset(puppet_);
            puppet_.destroy();
        }
        justConnected = true;
        checksDirty_ = true;
        linkGen_ = link_.generation();
        reset();
        pacer_.reset();
        sync_.reset(now);
        traffic_.note(now, "connected: " + link_.why());
        sentMove_ = Move::Still;
        sentPedModel_ = sentVehModel_ = peerPedModel_ = peerVehModel_ = 0;
        sentVehId_ = peerVehId_ = 0;
        wantSpawn_ = true;
        status_.peerName = link_.peerInfo().name;
        peerMods_.clear();
        peerHaveMods_ = false;
        const std::string way = pathName(link_.path(), german());
        say(link_.verified() ? link_.why() + (way.empty() ? "" : " (" + way + ")") +
                                   (german() ? ": Schlüssel durch den Einladungscode bestätigt" : ": key confirmed by the invite code")
                             : link_.why() + (way.empty() ? "" : " (" + way + ")") + ", safety code " + link_.safetyCode(),
            true, 1);
        const game::LocalFrameCache& lf = game::localFrame();
        const uint64_t meModel = lf.meValid ? lf.myModel : 0;
        link_.post(encodeEvent(ProfileEvent{name_, meModel, kLinkVersion, true, mods_, preflight_.localCoopFlags()}));
        sayFriendHello();  // S1.11
        // S1.5: the host keeps its lead and tells the guest the other; the guest waits for that.
        connectedAt_ = now ? now : 1;
        roles_.start(!guest_, leadOfModel(meModel), now);
        // S3.5: host queues a DoorSnapshot of active door overrides on join/reconnect.
        worldProps_.onConnected(!guest_, now);
        // S3.9: host queues initial IPL / interior entity-set snapshot; guest captures flow digest.
        worldState_.onConnected(!guest_, now);
        // S5.9: host broadcasts authoritative friendly-fire policy on join/reconnect.
        damage_.onConnected(!guest_, now);
        // S7.1/S7.6/S7.7: load Guest co-op profile (backing up SP cash) or sync Host sidecar/properties.
        economy_.onConnected(!guest_, guest_ ? "guest" : "host", now);
        // S8.2/S8.10: enable Host mission & save detector or Guest solo-mission suppression.
        mission_.onConnected(!guest_, now);
        // S8.6: reset dialogue/subtitle/phone-call sync for the connected session.
        dialogue_.onConnected(!guest_, now);
        // S8.1*/S8.4*/S8.7/S8.8/S8.9: engage Guest H10 save guard, digest sync, cutscenes, objectives & solo spectate.
        storyCoop_.onConnected(!guest_, now);
        // S9.2/S9.3: start interior/portal-tracker polling & parallel side activities.
        presence_.onConnected(now);
    } else if (linkWas_ == Link::State::Connected && link_.state() != Link::State::Connected) {
        checksDirty_ = true;
        const bool deferDestroy = presentation_.config().transitions && puppet_.alive();
        disconnectFadePending_ = deferDestroy;
        reset();
        presentation_.onConnectionDropped(now, puppet_);
        wantSpawn_ = false;
        roles_.stop();
        connectedAt_ = 0;
        body_.setTarget(Lead::None, false, false);
        status_.peerPaused = false;
        peerPause_.reset();
        droppedAt_ = now ? now : 1;  // the body stays a minute: a reconnect goes on from here (S1.7)
        sync_.reset(now);
        traffic_.note(now, "lost: " + link_.why());
        say(link_.why() + (guest_ ? ": calling again" : ": waiting for them"), true, 2);
    } else if (link_.state() == Link::State::Refused && linkWas_ != Link::State::Refused) {
        checksDirty_ = true;
        traffic_.note(now, "refused: " + link_.why());
        say(link_.why(), true, 3);
    }
    for (auto& d : link_.inbox()) {
        if (link_.state() != Link::State::Connected) break;
        const uint32_t recvAt = d.recvMs ? d.recvMs : now;
        if (d.event ? eventKind(d.data) == static_cast<uint8_t>(Ev::Entity)
                    : peekType(d.data.data(), d.data.size()) == static_cast<uint8_t>(Msg::Entity)) {
            shared_.receive(link_, d, recvAt);
            continue;
        }
        if (d.event) takeEvent(d.data, now);
        else take(d.data, recvAt);
    }
    link_.inbox().clear();
    if (link_.state() == Link::State::Connected && peerPause_.tick(now) == PauseDebouncer::Edge::Paused) {
        applyPeerPauseState(true, now);
    }
    linkWas_ = link_.state();
    netConnected_.store(linkWas_ == Link::State::Connected, std::memory_order_release);
}

void Ghost::togglePlayback() {
    if (source_ == Source::File) {
        stop();
        say("playback off");
        return;
    }
    const std::wstring path = newestRecording(dir_);
    if (path.empty() || !loadRecording(path, file_) || file_.messages.empty()) {
        say(path.empty() ? "no recording yet (Shift+F9 records one)" : "could not read " + narrow(path));
        return;
    }
    start(Source::File);
    fileNext_ = 0;
    fileStartLocal_ = file_.messages.front().localMs;
    fileStartNow_ = game::nowMs();
    say("playing " + narrow(path.substr(path.find_last_of(L'\\') + 1)) + " (" +
        std::to_string(file_.durationMs() / 1000) + " s)");
}

void Ghost::toggleRecording() {
    if (!recording_) {
        rec_ = Recording{};
        recStart_ = game::nowMs();
        recording_ = true;
        animSender_.forceRefresh();  // A07: capture active pose on the first recorded frame
        appearance_.onSessionOrBodyChange();
        say("recording");
        return;
    }
    recording_ = false;
    if (rec_.messages.size() < 2) {
        say("recording too short, not saved");
        return;
    }
    const std::wstring path = dir_ + L"\\ghost-" + stamp() + L".lzlg";
    say(saveRecording(path, rec_) ? "saved " + narrow(path.substr(path.find_last_of(L'\\') + 1)) + " (" +
                                        std::to_string(rec_.durationMs() / 1000) + " s)"
                                  : "could not write " + narrow(path));
}

void Ghost::cycleMode() {
    mode_ = static_cast<game::PuppetMode>((static_cast<int>(mode_) + 1) % static_cast<int>(game::PuppetMode::Count));
    say(std::string("puppet mode: ") + game::modeName(mode_));
}

void Ghost::cycleNet() {
    net_ = (net_ + 1) % kNetProfileCount;
    line_.setProfile(kNetProfiles[net_]);
    say(std::string("line: ") + kNetProfiles[net_].name);
}

// Your state, every sendEveryMs_: onto the pretend line (live ghost) and into the recording.
void Ghost::sendLocal(uint32_t now) {
    if (story_.view().switching) return;
    if (source_ != Source::Live && source_ != Source::Net && !recording_) return;
    if (source_ == Source::Net) {
        if (streaming_.throttleNear() && !recording_) {
            streaming_.noteNearPacketSaved();
            return;  // S3.10: partner is >320 m away; 1 Hz Msg::FarPresence (StateKey 9) replaces 30 Hz near streams
        }
        if (!pacer_.due(Channel::Self, now)) return;  // S1.8: its rate, slowed when the line is full
    } else {
        if (nextSend_ && timeDiff(now, nextSend_) < 0) return;
        nextSend_ = now + sendEveryMs_;
    }
    PedState ped;
    VehicleState veh;
    bool hasVeh = false;
    if (!reader_.read(now, ped, veh, hasVeh)) return;
    Animation a = gestures_.read(ped);
    if (source_ == Source::Net && gestures_.localObject.valid())
        a.targetId = shared_.idOf(gestures_.localObject);
    const Update update = animSender_.sample(a, now);
    if (update != Update::Quiet) {
        const auto packet = animationPacket(a, false);
        if (source_ == Source::Live) line_.send(now, packet);
        if (source_ == Source::Net && link_.state() == Link::State::Connected) {
            if (update == Update::Edge) link_.post(animationPacket(a, true));
            else link_.send(packet, priorityOf(Channel::Self), 5);
        }
        if (recording_) {
            Animation recorded = a;
            recorded.targetId = 0;  // network IDs expire with their session
            rec_.messages.push_back({now, animationPacket(recorded, false)});
        }
        if (update == Update::Edge) {
            char note[200];
            std::snprintf(note, sizeof(note), "LuzLink: pose %u #%u key %08X clip %08X target %016llX at %.2f %.2f %.2f",
                unsigned(a.pose), a.serial, a.key, a.clip, (unsigned long long)a.model, a.point.x, a.point.y, a.point.z);
            logLine(note);
        }
    }
    Writer w;
    encode(ped, w);
    std::vector<uint8_t> pedMsg = w.bytes();
    CombatState combat;
    std::vector<uint8_t> combatMsg;
    if (reader_.readCombat(now, combat)) {
        w.clear();
        encode(combat, w);
        combatMsg = w.bytes();
    }
    std::vector<uint8_t> vehMsg;
    if (hasVeh) {
        w.clear();
        encode(veh, w);
        vehMsg = w.bytes();
    }
    if (source_ == Source::Live) {
        if (!vehMsg.empty()) line_.send(now, vehMsg);
        line_.send(now, pedMsg);
        if (!combatMsg.empty()) line_.send(now, combatMsg);
    } else if (source_ == Source::Net) {
        sync_.recordSelf(ped.timeMs, ped.pos);
        // S1.8: the model only when it changed or once a second (8 bytes of 38).
        const game::LocalFrameCache& lf = game::localFrame();
        const NetId sharedId = hasVeh && lf.myCar.valid() ? shared_.idOf(lf.myCar) : 0;
        if (sharedId && ped.move == Move::Vehicle) {
            ped.sharedVehicle = true;
            ped.vehicle = sharedId;  // recording above keeps its local VehicleState
            link_.cancelState(2);
        } else if (hasVeh) {
            veh.hasModel = veh.model != sentVehModel_ || veh.id != sentVehId_ || !sentVehModelAt_ ||
                           timeDiff(now, sentVehModelAt_) >= 1000;
            if (veh.hasModel) sentVehModel_ = veh.model, sentVehId_ = veh.id, sentVehModelAt_ = now ? now : 1;
            w.clear();
            encode(veh, w);
            link_.send(w.bytes(), priorityOf(Channel::Vehicle), 2);
        }
        if (!hasVeh && ped.move != Move::Vehicle && lf.meValid && game::ecs::canUsePedIntelligence(lf.me) &&
            PED::IS_PED_GETTING_INTO_A_VEHICLE(lf.me)) {
            // Told from the first step to the door on: said only once seated, the partner never saw the door open.
            const Entity into = PED::GET_VEHICLE_PED_IS_ENTERING(lf.me, FALSE);
            const NetId intoId = into.valid() ? shared_.idOf(into) : 0;
            const int seat = PED::GET_SEAT_PED_IS_TRYING_TO_ENTER(lf.me);
            if (intoId && seat >= kSeatDriver && seat <= kSeatMaxPassenger) {
                ped.vehicle = intoId;
                ped.seat = static_cast<uint8_t>(seat + 1);
            }
        }
        if (link_.state() == Link::State::Connected &&
            (!motionEdge(sentMove_, ped.move) || hasVeh || link_.post(encodeEvent(MotionEvent{ped}))))
            sentMove_ = ped.move;
        ped.hasModel = ped.model != sentPedModel_ || !sentPedModelAt_ || timeDiff(now, sentPedModelAt_) >= 1000;
        if (ped.hasModel) sentPedModel_ = ped.model, sentPedModelAt_ = now ? now : 1;
        w.clear();
        encode(ped, w);
        link_.send(w.bytes(), priorityOf(Channel::Self), 1);
        if (!combatMsg.empty()) link_.send(combatMsg, priorityOf(Channel::Combat), 3);
    }
    if (recording_) {
        if (!vehMsg.empty()) rec_.messages.push_back({now, vehMsg});
        rec_.messages.push_back({now, pedMsg});
        if (!combatMsg.empty()) rec_.messages.push_back({now, combatMsg});
    }
    // S2.7: health, body-part armour and stamina (1 Hz heartbeat + immediate on change + reliable critical transitions).
    VitalsState localVitals;
    if (reader_.readVitals(now, localVitals)) {
        myVitals_ = localVitals;
        myVitalsValid_ = true;
        const auto vd = vitalsSender_.sample(localVitals, now);
        if (vd.sendState) {
            Writer vw;
            encode(vd.state, vw);
            if (source_ == Source::Live) line_.send(now, vw.bytes());
            if (source_ == Source::Net && link_.state() == Link::State::Connected)
                link_.send(vw.bytes(), priorityOf(Channel::Combat), 6);
            if (recording_) rec_.messages.push_back({now, vw.bytes()});
        }
        if (vd.sendEvent && source_ == Source::Net && link_.state() == Link::State::Connected) {
            link_.post(encodeEvent(VitalsEvent{vd.transition, vd.state}));
            if (vd.transition == VitalTransition::Died) traffic_.note(now, "local player died");
            else if (vd.transition == VitalTransition::Respawned) traffic_.note(now, "local player respawned");
            else if (vd.transition == VitalTransition::ArmourBroken) traffic_.note(now, "local armour broken");
        }
    }
    // S2.6: outfit hash, equipped kits and surface (dirt/wetness/sweat/cleanliness).
    AppearanceState localAppear;
    if (appearance_.pollLocal(game::localFrame().me, now, localAppear) != AppearanceTrigger::None) {
        const auto msgPacket = encodeAppearancePacket(localAppear, false);
        if (source_ == Source::Live) line_.send(now, msgPacket);
        if (source_ == Source::Net && link_.state() == Link::State::Connected)
            link_.post(encodeAppearancePacket(localAppear, true));
        if (recording_) rec_.messages.push_back({now, msgPacket});
    }
}

// The recording's messages, each when its time comes; from the start again 2 s after the end.
void Ghost::feedFile(uint32_t now) {
    if (source_ != Source::File) return;
    const uint32_t elapsed = now - fileStartNow_;
    while (fileNext_ < file_.messages.size() && file_.messages[fileNext_].localMs - fileStartLocal_ <= elapsed)
        line_.send(now, file_.messages[fileNext_++].message);
    if (fileNext_ >= file_.messages.size() && elapsed > file_.durationMs() + 2000) {
        fileNext_ = 0;
        fileStartNow_ = now;
        peds_.clear();
        vehicles_.clear();
        combat_.clear();
        animTrack_.clear();
        lastPeerPose_ = Pose::Off;
        peerVitals_.reset();
        appearance_.reset();
    interaction_.onLeave();
        playout_.reset();  // the sender's clock starts over
    }
}

void Ghost::receive(uint32_t now) {
    std::vector<uint8_t> pkt;
    while (line_.receive(now, pkt)) take(pkt, now);
}

// Host: time and weather once a second; the guest takes them (applyWorld).
void Ghost::sendWorld(uint32_t now) {
    if (source_ != Source::Net || guest_ || link_.state() != Link::State::Connected) return;
    if (nextWorld_ && timeDiff(now, nextWorld_) < 0) return;
    nextWorld_ = now + 1000;
    const WorldState ws = game::readWorld(now);
    if (!worldSaid_) {
        worldSaid_ = true;
        char b[160];
        snprintf(b, sizeof(b), "LuzLink: world: hosting %02u:%02u, weather 0x%08X>0x%08X at %.2f", ws.hours, ws.minutes,
                 ws.weatherPrev, ws.weatherNext, ws.weatherBlend);
        logLine(b);
    }
    Writer w;
    encode(ws, w);
    link_.send(w.bytes(), priorityOf(Channel::World), 4);
    // A weather change also goes as an event: it arrives for sure, not just likely.
    if (ws.weatherNext != lastWeather_) {
        lastWeather_ = ws.weatherNext;
        link_.post(encodeEvent(ws));
    }
}

void Ghost::take(const std::vector<uint8_t>& pkt, uint32_t now) {
    const uint8_t type = peekType(pkt.data(), pkt.size());
    if (source_ == Source::Net && status_.peerPaused &&
        (type == uint8_t(Msg::Ped) || type == uint8_t(Msg::Vehicle) || type == uint8_t(Msg::Combat))) return;
    if (type == static_cast<uint8_t>(Msg::Animation)) {
        Animation a;
        if ((source_ != Source::Net || !status_.peerPaused) && readAnimation(pkt, a, false)) animTrack_.push(a);
        return;
    }
    if (type == static_cast<uint8_t>(Msg::Appearance)) {
        AppearanceState ap;
        if ((source_ != Source::Net || !status_.peerPaused) && decodeAppearancePacket(pkt, ap, false))
            appearance_.onRemoteTimed(ap);
        return;
    }
    if (!type) return;
    Reader r(pkt.data() + 1, pkt.size() - 1);
    if (type == static_cast<uint8_t>(Msg::Ped)) {
        PedState s;
        if (!decode(r, s)) return;
        if (s.hasModel) {
            if (s.model != peerPedModel_ && (s.model == game::kLeadA || s.model == game::kLeadB))
                game::prewarmModel64(s.model, now);
            peerPedModel_ = s.model;  // S1.8: without one, the last known
        } else {
            s.model = peerPedModel_;
        }
        if (lastPeerStateTimeMs_) {
            const int32_t dt = timeDiff(s.timeMs, lastPeerStateTimeMs_);
            if (dt >= 10 && dt <= 250) peerIntervalMs_ = 0.9f * peerIntervalMs_ + 0.1f * static_cast<float>(dt);
        }
        lastPeerStateTimeMs_ = s.timeMs;
        playout_.onReceive(s.timeMs, now);
        peds_.push(s);
    } else if (type == static_cast<uint8_t>(Msg::Vehicle)) {
        VehicleState s;
        if (!decode(r, s)) return;
        if (s.hasModel) peerVehModel_ = s.model, peerVehId_ = s.id;
        else if (s.id == peerVehId_) s.model = peerVehModel_;
        else return;  // a car whose model has not come yet: it comes within a second
        if (vehicles_.newest() && vehicles_.newest()->id != s.id) vehicles_.clear();  // another car
        vehicles_.push(s);
    } else if (type == static_cast<uint8_t>(Msg::World)) {
        WorldState s;
        if (!decode(r, s) || source_ != Source::Net || !guest_) return;  // only a guest takes the host's world
        const std::string did = game::applyWorld(s);
        if (!did.empty()) {
            if (!worldSaid_) say("the host's world: " + did);
            else logLine(("LuzLink: world: " + did).c_str());
            worldSaid_ = true;
        }
    } else if (type == static_cast<uint8_t>(Msg::Combat)) {
        CombatState s;
        if (!decode(r, s)) return;
        if (combat_.size() < 128) combat_.push_back(s);
    } else if (type == static_cast<uint8_t>(Msg::Vitals)) {
        VitalsState vs;
        if (!decode(r, vs)) return;
        handlePeerVitalEdge(peerVitals_.onState(vs, now), now);
    } else if (type == static_cast<uint8_t>(Msg::Population)) {
        PopulationState ps;
        if (!decode(r, ps) || source_ != Source::Net || !guest_) return;
        shared_.onPopulation(ps, now);
    } else if (type == static_cast<uint8_t>(Msg::VehicleDetail)) {
        VehicleDetailState vd;
        if (!decode(r, vd) || source_ != Source::Net) return;
        vehDetail_.onDetail(vd, shared_, now);
    } else if (type == static_cast<uint8_t>(Msg::FarPresence)) {
        FarPresenceState fp;
        if (!decode(r, fp) || source_ != Source::Net) return;
        streaming_.onFarPresence(fp, now);
    } else if (type == static_cast<uint8_t>(Msg::AimOrMelee)) {
        AimOrMeleeState am;
        if (!decode(r, am)) return;
        damage_.onAimOrMelee(am, now);
    } else if (type == static_cast<uint8_t>(Msg::StorySync)) {
        StorySyncState ss;
        if (!decode(r, ss) || source_ != Source::Net) return;
        storyCoop_.onStreamFrame(ss, now);
    }
}

void Ghost::handlePeerVitalEdge(VitalEdge edge, uint32_t now) {
    if (source_ != Source::Net || edge == VitalEdge::None) return;
    const std::string who = status_.peerName.empty()
                                ? std::string(german() ? "Dein Mitspieler" : "Your partner")
                                : status_.peerName;
    if (edge == VitalEdge::Died) {
        traffic_.note(now, "partner died");
        say(who + (german() ? " ist am Boden" : " is down"), true, 3);
    } else if (edge == VitalEdge::Respawned) {
        traffic_.note(now, "partner respawned");
        say(who + (german() ? " ist wieder auf den Beinen" : " is back up"), true, 1);
    } else if (edge == VitalEdge::ArmourBroken) {
        traffic_.note(now, "partner armour broken");
    }
}

void Ghost::draw(uint32_t now) {
    status_.sample = Sample::Empty;
    renderedSpeed_ = 0;
    const bool paused = source_ == Source::Net && status_.peerPaused;
    puppet_.setPaused(paused);
    if (paused) return;
    if (source_ == Source::Net && (streaming_.parkPuppet() || streaming_.freezeForCollision())) {
        // S3.10: partner is parked (>320 m) or waiting for REQUEST_COLLISION_AT_COORD (<280 m re-entry).
        if (streaming_.hasPeerFarPresence() &&
            (!peds_.newest() || timeDiff(streaming_.peerFarPresence().timeMs, peds_.newest()->timeMs) >= 0))
            status_.puppetPos = streaming_.peerFarPresence().pos;
        else if (peds_.newest())
            status_.puppetPos = peds_.newest()->pos;
        return;
    }
    if (source_ == Source::Off || !playout_.ready()) return;
    const uint32_t t = playout_.renderTime(now);
    PedState ped;
    status_.sample = peds_.sample(t, ped);
    if (status_.sample == Sample::Empty) return;
    limitMotion(ped, status_.sample);

    // S1.5: the partner took the other lead (a swap): its puppet is that lead now.
    if (source_ == Source::Net && roles_.active() && puppet_.alive() && roles_.theirs() != Lead::None &&
        game::modelOf(puppet_.ped()) != modelOfLead(roles_.theirs())) {
        logLine((std::string("LuzLink: role: the partner is ") + leadText(roles_.theirs(), false) + " now: its puppet anew").c_str());
        animTrack_.clear();
        puppet_.destroy();
        wantSpawn_ = true;
    }
    if (!wantSpawn_ && !puppet_.alive() && (!lostAt_ || timeDiff(now, lostAt_) > 2000)) {  // gone (the game took it, a car swap): again
        lostAt_ = now ? now : 1;
        wantSpawn_ = true;
        say("the puppet was gone: spawning it again");
    }
    if (wantSpawn_) {  // the first state is in: the puppet appears where it is
        wantSpawn_ = false;
        const game::LocalFrameCache& lf = game::localFrame();
        uint64_t model = lf.meValid ? game::otherLead(lf.myModel) : game::kLeadB;
        // A real partner plays whom they play: both may be Lucia, each in their own story.
        if (source_ == Source::Net && (ped.model == game::kLeadA || ped.model == game::kLeadB)) model = ped.model;
        if (source_ == Source::Net && roles_.active() && roles_.theirs() != Lead::None) model = modelOfLead(roles_.theirs());
        const Entity second = adopt_ ? lf.secondaryPed : Entity{};
        // Parked (the story has the lead elsewhere): an unseen shell that nothing shows (T18). The game's own way
        // into the world (T26, its load script): schedule 0, then spawn. The shell is despawned in the same frame,
        // or the spawn finds it and does nothing. Waited for up to 4 s, then taken as it is.
        // While it respawns there is no lead for a few frames: that counts as still waking.
        const bool unseen = !second.valid() || !ENTITY::DOES_ENTITY_EXIST(second) ||
                            (game::modelOf(second) == model && !ENTITY::IS_ENTITY_VISIBLE(second));
        if (wake_ && adopt_ && source_ != Source::Net && !puppet_.spawning() && (unseen && (wakeAt_ || second.valid()))) {
            if (!wakeAt_) {
                wakeAt_ = now;
                game::wakeLead(second, model);
                say(std::string(game::leadName(model)) + " was parked: bringing him into the world (schedule 0)");
                wantSpawn_ = true;
                return;
            }
            if (timeDiff(now, wakeAt_) < 4000) {
                wantSpawn_ = true;
                return;
            }
            say("still unseen after 4 s: taken as it is");
        }
        wakeAt_ = 0;
        // The game's own lead only while it is in the world (and not owned/parked by Body, S2.1): parked, it is a
        // hidden shell nothing shows (T18-T31), and a spawned one is the whole character once shown (T32).
        const bool inWorld = !preflight_.forceSpawnedPuppet() && second.valid() && ENTITY::DOES_ENTITY_EXIST(second) &&
                             !body_.owns(second) && game::modelOf(second) == model && ENTITY::IS_ENTITY_VISIBLE(second);
        if (inWorld && puppet_.adopt(second, ped.pos, ped.heading)) {
            say(std::string("puppet: the game's own ") + game::leadName(model) + " (" + puppet_.adoptNote() + ")");
        } else {
            // Asynchronous model prewarm across ticks (OV-16): never block the script fiber inside spawnPed.
            const game::WarmState ws = game::prewarmModel64(model, now);
            if (ws == game::WarmState::Loading) {
                wantSpawn_ = true;
                return;
            }
            const game::SpawnStep spawned = puppet_.spawn(model, ped.pos, ped.heading);
            if (spawned == game::SpawnStep::Pending) {
                wantSpawn_ = true;
                return;
            }
            if (spawned == game::SpawnStep::Failed) {
                say("the game refused to spawn the puppet (LuzHook.log says why)");
                stop();
                return;
            } else if (adopt_) {
                say(std::string("the game's ") + game::leadName(model) + " is parked: LuzLink's own " +
                    game::leadName(model) + " instead");
            }
        }
        status_.puppetName = game::leadName(model);
        {
            const Entity pp = puppet_.ped();
            const Vec3 at = puppet_.position();
            char b[200];
            std::snprintf(b, sizeof(b), "LuzLink: puppet is %s: ped %llx:%llx, model %s, visible %d, at (%.1f, %.1f, %.1f)",
                          game::leadName(model), (unsigned long long)pp.a, (unsigned long long)pp.b,
                          game::leadName(game::modelOf(pp)), ENTITY::IS_ENTITY_VISIBLE(pp) ? 1 : 0, at.x, at.y, at.z);
            logLine(b);
        }
        status_.borrowed = puppet_.borrowed();
        presentation_.onPuppetAppeared(now, puppet_);
    }
    VehicleState veh;
    const Entity sharedCar = source_ == Source::Net && ped.sharedVehicle && ped.move == Move::Vehicle
        ? shared_.vehicle(ped.vehicle, veh, t) : Entity{};
    const bool hasVeh = sharedCar.valid() ||
        (!ped.sharedVehicle && ped.move == Move::Vehicle && vehicles_.sample(t, veh) != Sample::Empty && veh.id == ped.vehicle);
    // The live ghost follows your own path, so it would end up where you stand: it keeps a gap instead (2.5 m on
    // foot, 7 m in a car), on its side of you, and waits there (T10c, 2026-12-12: it always drove into you). Only
    // the ghost: a real second player has no such gap.
    if (source_ == Source::Live && puppet_.alive()) {
        const Vec3 mine = game::localFrame().myPos;
        const float gap = hasVeh ? 7.f : 2.5f;
        const Vec3 target = hasVeh ? veh.pos : ped.pos;
        if (lengthXY(target - mine) < gap) {
            Vec3 side = puppet_.position() - mine;
            side.z = 0;
            if (lengthXY(side) < 0.1f) side = Vec3{target.x - mine.x, target.y - mine.y, 0};
            const float n = lengthXY(side);
            const Vec3 held = n > 0.01f ? mine + side * (gap / n) : target;
            if (hasVeh) {  // the car stops where it is: sent aside, it slid sideways round you (T10e)
                const Vec3 at = puppet_.position();
                veh.pos = Vec3{at.x, at.y, veh.pos.z};
                veh.vel = Vec3{};
            } else {
                ped.pos = Vec3{held.x, held.y, ped.pos.z};
                ped.vel = Vec3{0, 0, ped.vel.z};
                if (ground(ped.move)) ped.move = Move::Still;
            }
        }
    }
    // Combat: every state the playout has reached, in order (a late one never undoes shots: they count up).
    if (!combat_.empty()) {
        std::sort(combat_.begin(), combat_.end(),
                  [](const CombatState& a, const CombatState& b) { return timeDiff(a.timeMs, b.timeMs) < 0; });
        size_t n = 0;
        while (n < combat_.size() && timeDiff(combat_[n].timeMs, t) <= 0) n++;
        if (n) {
            uint32_t drivebyShots = 0;
            bool reloadTriggered = false;
            puppet_.setCombat(combat_[n - 1], vehCtrl_.config().drivebySync, &drivebyShots,
                              downed_.config().reloadSync, &reloadTriggered);
            if (drivebyShots > 0) vehCtrl_.recordDrivebyShots(drivebyShots);
            if (reloadTriggered) downed_.noteReloadReplayed();
            combat_.erase(combat_.begin(), combat_.begin() + static_cast<long>(n));
        }
    }
    Animation pose = animTrack_.sample(t);
    if (!canPose(ped.move, false, puppet_.borrowed(), status_.sample) ||
        (source_ == Source::Net && status_.peerPaused)) pose = {};
    lastPeerPose_ = pose.pose;
    gestures_.remoteObject = pose.targetId && source_ == Source::Net ?
        shared_.interactionObject(pose.targetId) : Entity{};
    peerVitals_.onPedHealthFallback(ped.health, ped.timeMs, now);
    if (peerVitals_.valid()) puppet_.setVitals(peerVitals_.current());
    const Entity localPed = game::localFrame().me;
    renderedSpeed_ = lengthXY(hasVeh ? veh.vel : ped.vel);
    const Description* vehDesc =
        (source_ == Source::Net && ped.sharedVehicle && hasVeh && ped.vehicle != 0)
            ? shared_.findDescription(ped.vehicle)
            : nullptr;
    const bool gettingIn = source_ == Source::Net && !ped.sharedVehicle && ped.move != Move::Vehicle && ped.vehicle != 0 &&
                           ped.seat != kNoSeat;
    puppet_.gettingInto(gettingIn ? shared_.entityOf(ped.vehicle) : Entity{}, static_cast<int>(ped.seat) - 1);
    puppet_.apply(ped, hasVeh ? &veh : nullptr, mode_, localPed, pose, gestures_, sharedCar, vehDesc,
                  source_ == Source::Net && ped.sharedVehicle);
    if (puppet_.alive() && !(source_ == Source::Net && status_.peerPaused)) {
        appearance_.tickPuppet(puppet_.ped(), t, source_ != Source::Net, now);
    }
    PuppetHit hit;
    Entity hitDamager{};
    if (puppet_.pollHit(localPed, now, hit, &hitDamager) && source_ == Source::Net) {
        if (hit.byLocalPlayer) {
            damage_.onPuppetHit(hit, puppet_.ped(), now);
            traffic_.note(now, "local hit on puppet (S5.6)");
        } else if (hitDamager.valid() && ENTITY::DOES_ENTITY_EXIST(hitDamager) &&
                   !PED::IS_PED_A_PLAYER(hitDamager) &&
                   (wanted_.shouldShareCops() || game::ecs::isPedACopSafe(hitDamager) ||
                    PED::IS_PED_IN_COMBAT(hitDamager, puppet_.ped()) != FALSE)) {
            damage_.onPuppetHit(hit, puppet_.ped(), now, hitDamager, true);
            traffic_.note(now, "hostile NPC/cop hit on puppet");
        } else {
            traffic_.note(now, "ambient hit on puppet (ignored)");
        }
    }
    if (const std::string later = puppet_.takeLaterNote(); !later.empty()) say("puppet " + later);
    const bool showRealBoardingPos = puppet_.alive() && !puppet_.seated() && !puppet_.farParked() &&
                                     ped.move == Move::Vehicle && puppet_.boarding();
    status_.puppetPos = showRealBoardingPos ? puppet_.position() : ped.pos;
    if (puppet_.alive()) {
        status_.puppetEntityPtr = static_cast<uintptr_t>(game::ecs::safeEntityPtr(puppet_.ped()));
        const bool inVeh = (ped.move == Move::Vehicle);
        const bool crouched = (ped.move == Move::Duck || ped.move == Move::Cover);
        const bool downedOrDead = (ped.move == Move::Dead || ped.move == Move::Ragdoll);
        status_.puppetHeadDz = inVeh ? 0.94f : downedOrDead ? 0.65f : crouched ? 0.82f : 1.12f;
    } else {
        status_.puppetEntityPtr = 0;
        status_.puppetHeadDz = 1.12f;
    }
    const uint32_t drawDtMs =
        lastDrawNowMs_ ? static_cast<uint32_t>(std::max<int32_t>(0, timeDiff(now, lastDrawNowMs_))) : 0u;
    lastDrawNowMs_ = now ? now : 1u;
    const bool farParked = puppet_.farParked();
    if (puppet_.alive() && status_.sample == Sample::Interpolated && !paused && !sky_.active() && !farParked &&
        drawDtMs <= 200u) {
        lastPeerSampleMs_ = t;
        lastPuppetRenderedPos_ = puppet_.position();
    }
    peds_.trim(t);
    vehicles_.trim(t);
}

void Ghost::tick() {
    const uint64_t tickStartUs = game::nowUs();
    // Partition timing (2026-12-13 lag hunt): every top-level step over 1 ms lands in the PROF line.
    uint64_t markAt = tickStartUs; char marks[600]; int markLen = 0; marks[0] = 0;
    auto mark = [&](const char* n) { const uint64_t m = game::nowUs(); const uint64_t d = m - markAt; markAt = m; if (d >= 1000 && markLen < 560) markLen += std::snprintf(marks + markLen, sizeof(marks) - markLen, " %s=%llu", n, (unsigned long long)(d / 1000)); };
    const uint32_t now = static_cast<uint32_t>(tickStartUs / 1000);
    TickPhasesUs phases{};
    const game::LocalFrameCache& lfTop = game::beginLocalFrame(now);
    game::tickPrewarmCleanup(now);
    game::tickDeletions(game::nowMs());
    game::sweepSpawns();  // what cancelled or timed-out spawns created goes again
    {
        std::lock_guard<std::recursive_mutex> lock(netLock_);
        shared_.stepSummon(now);
    }
    tickFriends(now);  // S1.11b
    mark("gametickPrewarmCleanup");
    bool justConnected = false;
    {
        const uint64_t t0 = game::nowUs();
        pollNet(now, justConnected);
        phases.pollNet = static_cast<uint32_t>(game::nowUs() - t0);
    }
    mark("pollNet");
    reader_.frame();
    mark("reader_.frame");
    const bool netConnected = source_ == Source::Net && [&]() {
        std::lock_guard<std::recursive_mutex> lock(netLock_);
        return link_.state() == Link::State::Connected;
    }();
    mark("lockConnected");
    if (presentation_.config().skycamPostFxTrace) {
        constexpr uint64_t kGetSwitchStateTrace = 0xF138ABC713B17A4Cull;
        const bool swNow = STREAMING::IS_PLAYER_SWITCH_IN_PROGRESS() != 0 ||
                           (nativeExists(kGetSwitchStateTrace) && lh::invoke<int>(kGetSwitchStateTrace) != 0);
        GxtTextHook::setPlayerSwitchActive(swNow);
    }
    {
        std::lock_guard<std::recursive_mutex> ctrlLock(netLock_);
        const uint64_t ctrlStartUs = game::nowUs();
        if (netConnected) {
            constexpr uint64_t kGetPlayerSwitchState = 0xF138ABC713B17A4Cull;
            constexpr uint64_t kStopPlayerSwitch = 0xF96536DD12A0B022ull;
            constexpr uint64_t kDisableControlAction = 0xF863094301664992ull;
            const bool switchStateEarly =
                nativeExists(kGetPlayerSwitchState) && lh::invoke<int>(kGetPlayerSwitchState) != 0;
            bool switching = STREAMING::IS_PLAYER_SWITCH_IN_PROGRESS() != 0 || switchStateEarly;
            // S8.5* (F12): 2-stage solo switch protection.
            // Stage 1: block character wheel & quick-select inputs across keyboard + gamepad outside active missions.
            if (wheelGuard_ && !mission_.active() && nativeExists(kDisableControlAction)) {
                static constexpr uint32_t kWheelControls[5] = {
                    0x972F8D1Eu,  // INPUT_CHARACTER_WHEEL
                    0xEA9256B8u,  // INPUT_SELECT_CHARACTER_MICHAEL
                    0x8E8B08CBu,  // INPUT_SELECT_CHARACTER_FRANKLIN
                    0xB00CC093u,  // INPUT_SELECT_CHARACTER_TREVOR
                    0xDFB2B3B8u,  // INPUT_SELECT_CHARACTER_MULTIPLAYER
                };
                for (uint32_t ctrl : kWheelControls) PAD::DISABLE_CONTROL_ACTION(0, ctrl, TRUE);
            }
            // Stage 2: in Block mode outside active story missions, cleanly abort unplanned solo switches via verified
            // null-safe STOP_PLAYER_SWITCH (0xF96536DD12A0B022); forced story mission switches always run untouched!
            if (switching && !mission_.active() && mission_.config().switchMode == StorySwitchMode::Block &&
                nativeExists(kStopPlayerSwitch)) {
                lh::invoke<void>(kStopPlayerSwitch);
                switchSoloBlocked_++;
                switching = STREAMING::IS_PLAYER_SWITCH_IN_PROGRESS() != 0;
                if (!lastSwitchBlockNotifyAt_ || timeDiff(now, lastSwitchBlockNotifyAt_) > 4000) {
                    lastSwitchBlockNotifyAt_ = now ? now : 1u;
                    traffic_.note(now, "story switch (S8.5): blocked solo switch outside mission");
                    say(german() ? "Solo-Figurenwechsel im Koop blockiert (T halten für Rollentausch)"
                                 : "Solo character switch blocked in co-op (hold T to swap leads)",
                        true, 0);
                }
            }
            story_.observe(switching, now);
            auto packet = story_.next(now, status_.peerPaused || link_.stats().queued > 8 || link_.stats().inFlight > 24);
            if (!packet.empty()) link_.post(packet);
            const auto state = story_.view();
            if (state.switching != status_.story.switching) {
                traffic_.note(now, state.switching ? "story switch begin" : "story switch end");
                logLine(state.switching ? "LuzLink: story switch begin" : "LuzLink: story switch end");
                if (state.switching) {
                    roles_.cancel(now);
                    puppet_.setPaused(false);
                } else {
                    const auto swMode = mission_.config().switchMode;
                    const Lead actualLead = lfTop.meValid ? leadOfModel(lfTop.myModel) : Lead::None;
                    if (swMode == StorySwitchMode::Swap && roles_.active() && actualLead != Lead::None &&
                        actualLead == roles_.theirs()) {
                        roles_.ask(now);
                        traffic_.note(now, "story switch (S8.5): mode=swap -> requested cooperative role swap");
                        say(german() ? "Story-Figurenwechsel: Koop-Rollentausch angefragt"
                                     : "Story switch: cooperative role swap requested",
                            true, 0);
                    } else if (roles_.active() && roles_.mine() != Lead::None) {
                        body_.setTarget(roles_.mine(), true, true);
                    }
                    peds_.clear();
                    vehicles_.clear();
                    playout_.reset();
                    combat_.clear();
                    animTrack_.clear();
                }
            }
            if (puppet_.alive() && lfTop.meValid && puppet_.ped() == lfTop.me) {
                puppet_.release();
                wantSpawn_ = true;
            }
            const bool suspended = sky_.active() || status_.peerPaused || state.switching;
            bool sameVeh = false;
            const Entity myCar = lfTop.inVehicle ? lfTop.myCar : Entity{};
            if (myCar.valid()) {
                const NetId myCarId = shared_.idOf(myCar);
                if (myCarId != 0 && peds_.newest() && peds_.newest()->sharedVehicle && peds_.newest()->vehicle == myCarId)
                    sameVeh = true;
                else if (puppet_.alive() && PED::IS_PED_IN_ANY_VEHICLE(puppet_.ped(), FALSE, FALSE, FALSE) &&
                         PED::GET_VEHICLE_PED_IS_USING(puppet_.ped(), FALSE) == myCar)
                    sameVeh = true;
            }
            WantedNotice wNotice = WantedNotice::None;
            wanted_.setPolice(shared_.nearestPolice(now, lfTop.myPos), lfTop.inVehicle && lfTop.mySeat != kSeatDriver);
            wanted_.tick(link_, now, peds_.newest(), puppet_.ped(), sameVeh, suspended, &wNotice);
            if (wNotice == WantedNotice::CoupledJoin) {
                const uint8_t st = wanted_.info().stats.authStars;
                traffic_.note(now, "wanted coupled (" + std::to_string(st) + " stars)");
                const std::string starsDe = (st == 1) ? "1 Stern" : (std::to_string(st) + " Sterne");
                const std::string starsEn = (st == 1) ? "1 star" : (std::to_string(st) + " stars");
                say(german() ? "Gemeinsame Fahndung: " + starsDe
                             : "Shared wanted level: " + starsEn,
                    true, 2);
            } else if (wNotice == WantedNotice::EscapedTogether) {
                traffic_.note(now, "wanted cleared together");
                say(german() ? "Fahndung gemeinsam abgehängt" : "Escaped the police together", true, 1);
            } else if (wNotice == WantedNotice::SplitApart) {
                traffic_.note(now, "wanted decoupled (players split apart)");
                say(german() ? "Getrennte Flucht: jeder entkommt jetzt allein"
                             : "Split up: each player escapes independently now",
                    true, 0);
            }
            const NetId curCarId = myCar.valid() ? shared_.idOf(myCar) : 0;
            const bool allowTakeover =
                vehCtrl_.config().autoTakeover && !(curCarId != 0 && vehOwner_.peerPersonalBlocksDriving(curCarId));
            {
                std::string line;
                for (int k = 0; k < 3 && game::takeSharedLog(line); ++k) {
                    NoticeEvent n;
                    n.text = "#log " + line;
                    if (guest_ && link_.state() == Link::State::Connected) link_.post(encodeEvent(n));
                }
            }
            {
                static uint32_t typeAt = 0;
                if ((!typeAt || timeDiff(now, typeAt) >= 15000) && link_.state() == Link::State::Connected &&
                    appearance_.config().enabled) {
                    typeAt = now ? now : 1u;
                    if (const uint64_t type = game::learnDressType()) {
                        char b[40];
                        std::snprintf(b, sizeof(b), "#type %llX", static_cast<unsigned long long>(type));
                        NoticeEvent n;
                        n.text = b;
                        link_.post(encodeEvent(n));
                    }
                }
            }
            shared_.setMissionActive(mission_.active());
            shared_.setMissionRange(mission_.active() && mission_.config().farMissionEntities, 250.f);
            {
                const uint64_t ts0 = game::nowUs();
                shared_.tick(link_, pacer_, now, playout_.renderTime(now), peds_.newest(), puppet_.ped(), suspended,
                             [this](Entity e) { return body_.owns(e); }, wanted_.shouldShareCops(),
                             wanted_.shouldTargetPuppet(), allowTakeover, &perf_);
                phases.shared = static_cast<uint32_t>(game::nowUs() - ts0);
            }
            if (puppet_.pulledAt() && timeDiff(now, puppet_.pulledAt()) < 400) vehCtrl_.figurePulled(puppet_.pulledAt(), puppet_.pulledFrom());
            vehCtrl_.tick(link_, shared_, now, peds_.newest(), puppet_.ped(), suspended,
                          [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
            vehDetail_.tick(link_, shared_, now, suspended);
            vehOwner_.tick(
                link_, shared_, now, puppet_.ped(), guest_, sky_.active(), suspended,
                [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); },
                [this](uint8_t stars, Vec3 pos, uint32_t t) { wanted_.reportCrime(stars, pos, t); });
            if (gestures_.localObject.valid() && worldProps_.config().objectsEnabled)
                shared_.adoptInteractedObject(gestures_.localObject, now, &link_);
            worldProps_.tick(link_, shared_, now, gestures_.localObject, suspended,
                             [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
            const uint32_t thrown = gunplay_.info().stats.throwsSent;
            gunplay_.tick(link_, explosions_, reader_.shots(), now, suspended);  // S5.4: before the blast scanner
            if (gunplay_.info().stats.throwsSent != thrown) traffic_.note(now, "combat (S5.4): your projectile");
            damage_.tick(
                link_, shared_, now, puppet_.ped(), suspended, recording_, recording_ ? &rec_ : nullptr,
                [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); },
                [this](uint8_t stars, Vec3 pos, uint32_t t) { wanted_.reportCrime(stars, pos, t); },
                [this](uint32_t t) { return downed_.triggerLocalDownFromDamage(t, true); });
            {
                Vec3 dp{};
                const bool haveDp = peerPosition(dp, nullptr);
                const auto dwBefore = downed_.info().stats;
                downed_.tick(
                    link_, now, true, suspended, giveUpHeld_, reviveHeld_, haveDp, dp, puppet_.ped(), sky_.active(),
                    [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); },
                    [this]() { return flyToPartner(); });
                const auto dwAfter = downed_.info().stats;
                shared_.setDowned(downed_.localDowned(), downed_.peerDowned());
                static uint32_t calmAt = 0;
                if ((downed_.localDowned() || downed_.peerDowned()) && (!calmAt || timeDiff(now, calmAt) >= 500)) {
                    calmAt = now ? now : 1u;
                    int calmed = 0;
                    if (downed_.localDowned()) calmed += shared_.calmPolice(lfTop.me);
                    if (downed_.peerDowned()) calmed += shared_.calmPolice(puppet_.ped());
                    static int calmLogs = 0;
                    if (calmed && calmLogs < 20) {
                        ++calmLogs;
                        game::shareLog(("LuzLink: downed: " + std::to_string(calmed) + " officers told to stop").c_str());
                    }
                }
                if (dwAfter.revivesReceived != dwBefore.revivesReceived ||
                    dwAfter.revivesGiven != dwBefore.revivesGiven ||
                    (dwAfter.coopRespawns != dwBefore.coopRespawns && !sky_.active())) {
                    presentation_.onRevived(now, puppet_);
                }
            }
            explosions_.tick(link_, shared_, now, suspended);
            robbery_.tick(
                link_, shared_, wanted_, now, puppet_.ped(), suspended, [this](Entity e) { return body_.owns(e); },
                [this](const std::string& en, const std::string& de, int tone) { say(german() ? de : en, true, tone); });
            economy_.tick(link_, now, true, suspended,
                          [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
            shops_.tick(link_, shared_, now, puppet_.ped(), suspended,
                        [this](const std::string& en, const std::string& de, int tone) {
                            say(german() ? de : en, true, tone);
                        });
            {
                const uint64_t tw0 = game::nowUs();
                worldState_.tick(link_, now, suspended);
                phases.worldState = static_cast<uint32_t>(game::nowUs() - tw0);
            }
            mission_.tick(
                link_, shared_, now, true, suspended,
                [this](uint64_t* outDigest) { return economy_.saveProfileNow(outDigest); },
                [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
            {
                const std::string speakerName =
                    !name_.empty() ? name_
                                   : (roles_.mine() != Lead::None ? game::leadName(modelOfLead(roles_.mine())) : (guest_ ? "Gast" : "Host"));
                dialogue_.tick(link_, puppet_.ped(), speakerName, now, true, suspended,
                               [this](const std::string& t, bool pop, int tone) { say(t, pop, tone); });
            }
            const uint32_t cpBefore = storyCoop_.info(now).stats.checkpointsSynced;
            const game::StoryCoopController::BlipExcludeContext blipEx{
                comms_.partnerBlipHandle(),
                comms_.markerBlipHandle(),
                mapUi_.hud().ownWpActive,
                mapUi_.hud().ownWpPos,
            };
            storyCoop_.tick(
                link_, shared_, now, true, mission_.active(), suspended, [this](Vec3 pos) { return flyToPosition(pos); },
                [this](const std::string& en, const std::string& de, int tone) { say(german() ? de : en, true, tone); },
                blipEx);
            if (storyCoop_.info(now).stats.checkpointsSynced != cpBefore) {
                presentation_.onCheckpointTransition(now);
            }
            if (guest_ && state.phase == StoryPhase::Ready && !storyAutoStaged_ && story_.guestSlot()) {
                storyAutoStaged_ = true;
                storyCoop_.stageHostSave(
                    story_.guestSlot(), now,
                    [this](const std::string& en, const std::string& de, int tone) { say(german() ? de : en, true, tone); });
            }
            presence_.tick(link_, now, true, mission_.active(), suspended, puppet_.ped(),
                           [this](const std::string& en, const std::string& de, int tone) {
                               say(german() ? de : en, true, tone);
                           });

            // S3.10: streaming distance hysteresis (280/320 m), puppet parking, collision pre-load & 1 Hz FarPresence.
            Vec3 peerPos{};
            const bool havePeerPos = peerPosition(peerPos, nullptr);
            const StreamingDecision sd =
                streaming_.tick(link_, now, puppet_, sky_.active(), status_.peerPaused || state.switching, havePeerPos, peerPos);
            const Vec3 myPos = lfTop.myPos;
            if (status_.peerPaused || state.switching) {
                // Leave position control to the pause or story director.
            } else if (sd.parkPuppet) {
                puppet_.setFarParked(true, myPos);
            } else if (sd.freezeForCollision && havePeerPos) {
                puppet_.setCollisionFreeze(true, peerPos);
            } else {
                const bool wasHidden = puppet_.farParked();
                puppet_.setFarParked(false, myPos);
                puppet_.setCollisionFreeze(false, peerPos);
                if (wasHidden && puppet_.alive()) presentation_.onPuppetAppeared(now, puppet_);
            }
            if (sd.transitionChanged) {
                traffic_.note(now, std::string("streaming: ") + streamZoneName(sd.zone, false));
            }
        }
        tickComms(now);
        economy_.tickIdle(now);
        preflight_.tick(now, [this](const std::string& en, const std::string& de, int tone) {
            say(german() ? de : en, true, tone);
        });
        const uint32_t ctrlTotalUs = static_cast<uint32_t>(game::nowUs() - ctrlStartUs);
        const uint32_t subCtrlUs = phases.shared + phases.worldState;
        phases.controllers = ctrlTotalUs >= subCtrlUs ? ctrlTotalUs - subCtrlUs : 0;
        {
            const uint64_t ts = game::nowUs();
            sendLocal(now);
            phases.sendLocal = static_cast<uint32_t>(game::nowUs() - ts);
        }
        sendWorld(now);
        sendSpeech(now);
    }
    mark("controllers");
    landBesideHost();
    mark("landBesideHost");
    if (landPending_ && !netConnected) {
        sky_.abort();  // left or refused while up there: down where you were
        landPending_ = false;
    }
    mark("L245");
    sky_.tick();
    mark("sky_.tick");
    if (presentation_.tick(now, sky_.skyPhase(), sky_.phaseElapsedMs(now), puppet_) && disconnectFadePending_) {
        disconnectFadePending_ = false;
        puppet_.destroy();
    }
    mark("L250");
    rolesTick(now);
    mark("rolesTick");
    // S14: Native target-focus interaction resolver & action dispatch (0.03 ms native target poll).
    {
        const auto& lf = game::localFrame();
        InteractionInput ii;
        ii.inSession = (source_ == Source::Net);
        ii.connected = (source_ == Source::Net && link_.state() == Link::State::Connected);
        ii.flying = sky_.active();
        ii.paused = status_.paused || status_.peerPaused;
        ii.cardOpen = intCardOpen_;
        ii.chatOpen = intChatOpen_;
        ii.localDead = lf.meDead;
        ii.localDowned = (downed_.info().localPhase != DownedPhase::Alive);
        if (lf.meValid && puppet_.alive()) {
            const Vec3 ppos = puppet_.position();
            ii.distanceM = length(ppos - lf.myPos);
            ii.peerAlive = true;
            const float armedCheckMaxM = std::max(interaction_.config().maxRangeM, 25.0f) + 1.0f;
            if (ii.distanceM <= armedCheckMaxM && !lf.inVehicle) {
                const uint32_t curWep = WEAPON::GET_SELECTED_PED_WEAPON(lf.me);
                const uint32_t unarmed = WEAPON::_GET_DEFAULT_UNARMED_WEAPON_HASH(lf.me);
                ii.localArmed = (curWep != 0 && curWep != unarmed);
            }
            if (!lf.inVehicle) {
                ii.localSprinting = TASK::IS_PED_SPRINTING(lf.me) != FALSE;
            }
        }
        ii.localInVehicle = lf.inVehicle;
        ii.peerInVehicle = (peds_.newest() != nullptr && peds_.newest()->move == Move::Vehicle);
        ii.holdingHands = interaction_.holdingHands();
        ii.kissing = interaction_.kissing(now);
        if (peerVitals_.valid()) {
            const auto& pv = peerVitals_.current();
            ii.peerHealthLow = (!pv.dead() && pv.healthRatio() < 0.65f);
            ii.peerArmourLow = (pv.armourMax > 0 && pv.armourRatio() < 0.35f);
        }
        ii.inRobbery = (robbery_.info().stats.phase != RobberyPhase::Idle);
        ii.inMission = (mission_.info().stats.phase != MissionPhase::Idle);
        ii.wantedActive = (wanted_.info().stats.authStars > 0);
        ii.phoneTradeReady = phoneTrade_.view().enabled;
        ii.canFlyToPartner = (!sky_.active() && ii.distanceM > 9.0f);
        const auto di = downed_.info();
        ii.peerDowned = (di.peerPhase == DownedPhase::Downed || di.peerPhase == DownedPhase::BeingRevived);
        ii.peerBeingRevived = (di.peerPhase == DownedPhase::BeingRevived);
        ii.externalReviveHold = di.localReviveProgress;
        const auto vi = vehCtrl_.info();
        ii.sameVehicle = vi.sameVehicle;
        const auto voi = vehOwner_.info();
        ii.localIsVehOwner = (vi.sharedVehId != 0 && voi.localPersonalId == vi.sharedVehId);
        ii.vehLocked = (voi.localAccess == PersonalVehAccess::Locked);
        ii.peerIsCompanion = (status_.peerName == "fakepeer" || status_.peerName.find("Companion") != std::string::npos ||
                              status_.peerName.find("companion") != std::string::npos ||
                              interaction_.config().companionOrders);
        ii.companionHolding = interaction_.companionHolding();
        ii.peerRole = static_cast<int>(roles_.theirs());
        ii.peerName = status_.peerName;
        ii.swapAsked = roles_.asked();
        ii.swapPeerAsked = roles_.peerAsked();
        ii.externalSwapHold = status_.swapHold;
        const auto ei = economy_.info();
        ii.canAfford500 = (ei.stats.localCash >= 500 || !ei.config.cashTransfers);
        ii.localMedkits = economy_.sync().itemCount(ItemKind::Medkit);
        ii.localArmourPacks = economy_.sync().itemCount(ItemKind::BodyArmorLight) +
                              economy_.sync().itemCount(ItemKind::BodyArmorHeavy);

        const auto iOut = interaction_.tick(ii, intKeys_, puppet_.ped(), puppet_.alive() ? puppet_.position() : Vec3{}, now);
        switch (iOut.triggeredAction) {
        case InteractionAction::SwapLeads: swapToggle(); break;
        case InteractionAction::Greet: sendInteractionGreet(); break;
        case InteractionAction::GiveCash500: {
            sendCashToPartner(500);
            InteractionEvent hint;
            if (interaction_.makeOutgoing(InteractionOp::ActionHint, 0, 1, 0, 500, now, hint)) {
                std::lock_guard<std::recursive_mutex> lock(netLock_);
                link_.post(encodeEvent(hint));
            }
            break;
        }
        case InteractionAction::GiveMedkit: {
            giveInventoryItem(ItemKind::Medkit, 1);
            InteractionEvent hint;
            if (interaction_.makeOutgoing(InteractionOp::ActionHint, 0, 2, 0, 1, now, hint)) {
                std::lock_guard<std::recursive_mutex> lock(netLock_);
                link_.post(encodeEvent(hint));
            }
            break;
        }
        case InteractionAction::GiveArmour: {
            const ItemKind kind =
                economy_.sync().itemCount(ItemKind::BodyArmorHeavy) > 0 ? ItemKind::BodyArmorHeavy
                                                                        : ItemKind::BodyArmorLight;
            giveInventoryItem(kind, 1);
            InteractionEvent hint;
            if (interaction_.makeOutgoing(InteractionOp::ActionHint, 0, 3, 0, 1, now, hint)) {
                std::lock_guard<std::recursive_mutex> lock(netLock_);
                link_.post(encodeEvent(hint));
            }
            break;
        }
        case InteractionAction::Kiss: sendInteractionKiss(); break;
        case InteractionAction::HoldHands: toggleInteractionHoldHands(); break;
        case InteractionAction::CallOver: sendInteractionCallOver(); break;
        case InteractionAction::FlyToPartner: (void)flyToPartner(); break;
        case InteractionAction::PingPartner: placePing(); break;
        case InteractionAction::OpenBuckMe: openPhoneTradeApp(0); break;
        case InteractionAction::BoardTogether: {
            if (!lf.inVehicle && source_ != Source::File && !sky_.active()) {
                (void)gestures_.handsUp(now, /*allowWhileLockon=*/true);
            }
            InteractionEvent hint;
            if (interaction_.makeOutgoing(InteractionOp::ActionHint, 0, 4, 0, 0, now, hint)) {
                std::lock_guard<std::recursive_mutex> lock(netLock_);
                link_.post(encodeEvent(hint));
            }
            say(ii.localInVehicle ? (german() ? "Partner ins Auto gerufen" : "Called partner to car")
                                  : (german() ? "Partner gewinkt: Steige ein!" : "Signaled partner to hop in"),
                true, 0);
            break;
        }
        case InteractionAction::RobberySignal: {
            claimRobberyLoot();
            InteractionEvent hint;
            if (interaction_.makeOutgoing(InteractionOp::ActionHint, 0, 5, 0, 0, now, hint)) {
                std::lock_guard<std::recursive_mutex> lock(netLock_);
                link_.post(encodeEvent(hint));
            }
            break;
        }
        case InteractionAction::InviteActivity:
            if (mission_.info().stats.phase != MissionPhase::Idle) sendMissionInvite();
            else sendPresenceInvite();
            break;
        case InteractionAction::PartnerGesture: handsUp(); break;
        case InteractionAction::RevivePartner:
            // Driven by shared DownedController::reviveHeld_ (zero duplicate ReviveComplete!).
            break;
        case InteractionAction::DriverSwap: driverSwap(); break;
        case InteractionAction::ToggleVehLock:
            setPersonalAccess(ii.vehLocked ? PersonalVehAccess::Everyone : PersonalVehAccess::Locked);
            break;
        case InteractionAction::VehHazardPing: placePing(); break;
        case InteractionAction::CompanionHold: toggleCompanionHold(); break;
        default: break;
        }
        if (interaction_.takeHoldHandsAutoBroken() && source_ == Source::Net && link_.state() == Link::State::Connected) {
            InteractionEvent rel;
            if (interaction_.makeOutgoing(InteractionOp::HoldHands, 0, 6, 0, 0, now, rel)) {
                std::lock_guard<std::recursive_mutex> lock(netLock_);
                link_.post(encodeEvent(rel));
            }
            say(german() ? "Hände losgelassen" : "Let go of hands", true, 0);
        }
        status_.interactionCfg = interaction_.config();
        status_.interactionFrame = interaction_.frame();
        status_.interactionStats = interaction_.stats();
    }
    if (netConnected && !guest_ && !storyAutoOfferTried_) {
        offerHostStoryAuto(now);
    }
    // S15: In-Game Smartphone, BuckMe Co-op & Cross-Save Trade Bridge (runs OUTSIDE netLock_ — safe for giveWeapon!).
    {
        const auto& lf = game::localFrame();
        Vec3 pPos{};
        const bool havePeer = (source_ == Source::Net && link_.state() == Link::State::Connected) &&
                              peerPosition(pPos, nullptr);
        game::PhoneTradeFiberContext pctx{};
        pctx.connected = (source_ == Source::Net && link_.state() == Link::State::Connected);
        pctx.localValid = lf.meValid;
        pctx.me = lf.me;
        pctx.localPos = lf.myPos;
        pctx.sameVehicle = vehCtrl_.info().sameVehicle;
        pctx.partnerValid = havePeer;
        pctx.partnerDistM = (lf.meValid && havePeer) ? length(pPos - lf.myPos) : -1.f;
        pctx.f4CardOpen = intCardOpen_;
        pctx.chatOpen = intChatOpen_;
        phoneTrade_.tick(
            [this](std::vector<uint8_t> pkt) {
                std::lock_guard<std::recursive_mutex> lock(netLock_);
                if (link_.state() == Link::State::Connected) link_.post(std::move(pkt));
            },
            pctx, now, [this](const std::string& text, bool pop, int tone) { say(text, pop, tone); });
        status_.phoneTrade = phoneTrade_.view();
    }
    probeTick(now);
    mark("probeTick");
    feedFile(now);
    mark("feedFile");
    receive(now);
    mark("receive");
    if (!story_.view().switching && !mission_.shouldReleasePuppet() && !storyCoop_.shouldReleasePuppet(now)) {
        const uint64_t td0 = game::nowUs();
        draw(now);
        phases.draw = static_cast<uint32_t>(game::nowUs() - td0);
    }
    mark("draw");
    if (!wantSpawn_) puppet_.cancelSpawn();  // no puppet wanted any more while one was on its way
    {
        std::lock_guard<std::recursive_mutex> lock(netLock_);
        // S1.9: desync evaluation and 5 s reliable sync check.
        if (source_ == Source::Net && link_.state() == Link::State::Connected) {
            sync_.onFrame(now, status_.sample, puppet_.error(), puppet_.errorZ(), puppet_.alive(),
                          status_.peerPaused || story_.view().switching || mission_.shouldReleasePuppet() ||
                              storyCoop_.shouldReleasePuppet(now) || storyCoop_.isSpectating() ||
                              puppet_.boarding() || streaming_.muteSyncMonitor() ||
                              presence_.shouldMuteSyncMonitor(now),
                          sky_.active(), renderedSpeed_);
            if (sync_.checkDue(now)) link_.post(encodeEvent(sync_.makeCheck(now, buildSyncState(now))));
            std::string trans;
            status_.sync = sync_.evaluate(now, &trans);
            if (!trans.empty()) {
                traffic_.note(now, trans);
                logLine(("LuzLink: sync: " + trans).c_str());
            }
            // S12.6: targeted automatic self-healing after 2 consecutive 5 s DESYNC checks.
            ResyncEvent resyncReq;
            const bool muteResync =
                status_.peerPaused || story_.view().switching || mission_.shouldReleasePuppet() ||
                storyCoop_.shouldReleasePuppet(now) || storyCoop_.isSpectating() ||
                puppet_.boarding() || streaming_.muteSyncMonitor() || presence_.shouldMuteSyncMonitor(now);
            if (resync_.onSyncReport(status_.sync, now, muteResync, sky_.active(), shared_.visibleRemoteIds(),
                                     resyncReq)) {
                link_.post(encodeEvent(resyncReq));
                traffic_.note(now, "resync (S12.6): auto request " + resyncMaskText(resyncReq.mask, false));
                logLine(("LuzLink: resync (S12.6): requesting " + resyncMaskText(resyncReq.mask, false)).c_str());
                say(german() ? "Desync erkannt — gleiche automatisch ab (S12.6)" : "Desync detected — auto-resyncing (S12.6)",
                    false, 0);
            }
        } else {
            status_.sync = SyncReport{};
        }
        status_.resyncStats = resync_.stats();
        {
            const uint64_t tf0 = game::nowUs();
            const uint32_t flushNow = static_cast<uint32_t>(tf0 / 1000);
            flushNet(flushNow, tf0);
            phases.flushNet = static_cast<uint32_t>(game::nowUs() - tf0);
        }
        mark("syncFlush");
        const uint32_t tickUs = static_cast<uint32_t>(game::nowUs() - tickStartUs);
        phases.total = tickUs;
        perf_.observeTick(tickUs, now, justConnected);
        status_.perfStats = perf_.stats();
        if (!justConnected && tickUs > 5000 && (!lastSlowTickLogAt_ || timeDiff(now, lastSlowTickLogAt_) >= 5000)) {
            lastSlowTickLogAt_ = now ? now : 1;
            char slowBuf[900];
            std::snprintf(slowBuf, sizeof slowBuf,
                          "LuzLink: PROF slow tick %u us (poll=%u ctrl=%u shared=%u ws=%u send=%u draw=%u flush=%u) ms:%s",
                          tickUs, phases.pollNet, phases.controllers, phases.shared, phases.worldState,
                          phases.sendLocal, phases.draw, phases.flushNet, marks);
            logLine(slowBuf);
        }
        traffic_.onFrame(status_.sample, puppet_.error(), puppet_.errorZ(), puppet_.snapped(), tickUs, &phases);
        if (traffic_.advance(now, link_.stats(), pacer_.scale(), status_.sync.level) && netLogFp_) {
            const std::string row = TrafficLog::csvRow(traffic_.latest()) + "\n";
            std::fwrite(row.data(), 1, row.size(), netLogFp_);
            if (timeDiff(now, netLogFlushAt_) >= 5000) {
                std::fflush(netLogFp_);
                netLogFlushAt_ = now;
            }
        }
        status_.diagSec = traffic_.latest();
        status_.diagHaveSec = traffic_.hasLatest();
        status_.netLogOn = netLogOn_;
        status_.netLogFile = netLogName_;
        status_.simLine = simLine_;
        status_.myVitals = myVitals_;
        status_.myVitalsValid = myVitalsValid_;
        status_.peerVitals = peerVitals_.current();
        status_.peerVitalsValid = peerVitals_.valid();
        status_.peerVitalsDetailed = peerVitals_.detailed();
        status_.peerDamagedAgeMs = peerVitals_.lastDamagedAgeMs(now);
        status_.appearance = appearance_.info();
        status_.myPose = animSender_.last().pose;
        status_.peerPose = lastPeerPose_;
        status_.myHandsUp = gestures_.handsActive(now);

        status_.source = source_;
        status_.mode = mode_;
        status_.net = &kNetProfiles[net_];
        status_.buffered = peds_.size();
        status_.error = puppet_.error();
        status_.errorZ = puppet_.errorZ();
        status_.lost = line_.lost();
        status_.sent = line_.sent();
        status_.recording = recording_;
        status_.recordedMs = recording_ ? now - recStart_ : 0;
        status_.followMs = followMs_;
        status_.puppetAlive = puppet_.alive();
        status_.guest = guest_;
        const Link::State linkState = link_.state();
        status_.link = linkState;
        status_.peer = linkState == Link::State::Connected ? addrText(link_.peer())
                       : guest_                            ? netHost_
                                                           : "port " + std::to_string(udp_.port());
        status_.netIn = link_.received();
        status_.netOut = link_.sent();
        status_.silentMs = link_.silentMs(now);
        status_.stats = link_.stats();
        if (linkState == Link::State::Connected) {
            pacer_.observe(link_.stats().recentLoss, link_.stats().rttMs, now);
            if (source_ == Source::Net && !delayCustom_) {
                const float target = peerIntervalMs_ * 1.25f + link_.stats().rttVarMs * 2.5f + 10.f;
                playout_.adaptTarget(static_cast<uint32_t>(std::lround(target)), now, 75, 160);
            }
        }
        status_.sendHz = source_ == Source::Net ? pacer_.hz(Channel::Self) : 0;
        status_.paceScale = pacer_.scale();
        status_.congested = pacer_.congested();
        status_.slowdowns = pacer_.slowdowns();
        status_.refusal = link_.refusal();
        // S1.3: the comparison (throttled to <= 4 Hz or change events to avoid per-frame allocations).
        const game::LocalFrameCache& lfNow = game::localFrame();
        const uint64_t meModelNow = lfNow.meValid ? lfNow.myModel : 0;
        if (linkState == Link::State::Connected || linkState == Link::State::Refused) {
            if (checksDirty_ || meModelNow != checksMeModel_ || !checksRefreshedAt_ ||
                timeDiff(now, checksRefreshedAt_) >= 250) {
                checksDirty_ = false;
                checksMeModel_ = meModelNow;
                checksRefreshedAt_ = now ? now : 1;
                status_.meInfo = link_.me();
                status_.meInfo.version = kLinkVersion;
                if (meModelNow) status_.meInfo.model = meModelNow;
                status_.peerInfo = link_.peerInfo();
                status_.checks = compare(status_.meInfo, status_.peerInfo, mods_, peerMods_, peerHaveMods_, game::leadName);
                {
                    const auto scs = storyCoop_.info(now).stats;
                    appendStoryCheck(status_.checks, scs.flowDigestKnown, scs.flowDigestMatch, scs.localFlowDigest,
                                     scs.peerFlowDigest, guest_);
                    appendReadinessCheck(status_.checks, preflight_.localCoopFlags(), peerCoopFlags_);
                }
                status_.fit = worst(status_.checks);
            }
        } else if (!status_.checks.empty() || status_.fit != Fit::Unknown) {
            status_.checks.clear();
            status_.fit = Fit::Unknown;
            peerCoopFlags_ = 0;
            checksDirty_ = true;
        }
        // The host turned someone away: say who and why, once each.
        if (link_.turnedAway() != turnedSeen_) {
            turnedSeen_ = link_.turnedAway();
            const PeerInfo& t = link_.turnedInfo();
            const std::string who = t.name.empty() ? std::string(german() ? "Ein Spieler" : "A player") : t.name;
            if (link_.turnedWhy() == Link::Refusal::Version)
                say(who + (german() ? " wollte beitreten, hat aber LuzLink " : " tried to join with LuzLink ") + versionText(t.version) +
                        (german() ? " (du " : " (you ") + versionText(kLinkVersion) + ")", true, 3);
            else if (link_.turnedWhy() == Link::Refusal::Build)
                say(who + (german() ? " wollte beitreten, spielt aber Build " : " tried to join on game build ") + std::to_string(t.build) +
                        (german() ? " (du " : " (you ") + std::to_string(link_.me().build) + ")", true, 3);
            else
                say(who + (german() ? " wollte mit einer anderen LuzLink-Generation beitreten" : " tried to join with another LuzLink protocol"), true, 3);
        }
        status_.why = link_.why();
        status_.code = link_.safetyCode();
        status_.encrypted = link_.encrypted() && linkState == Link::State::Connected;
        status_.peerAddr = linkState == Link::State::Connected ? addrText(link_.peer()) : "";
        status_.path = link_.path();
        status_.verified = link_.verified();
        traffic_.setPath(link_.path());
        if (link_.wrongKey() && !wrongKeySeen_) {  // S1.10: someone answered who is not the host of the code
            wrongKeySeen_ = link_.wrongKey();
            traffic_.note(now, "connect: " + link_.why());
            say(german() ? "Eine Antwort kam mit fremdem Schlüssel (alter Code oder jemand dazwischen): nicht angenommen"
                         : link_.why(),
                true, 2);
        }
        status_.peerModel = link_.peerModel();
        if (linkState != Link::State::Connected) status_.peerName.clear();
        status_.flying = sky_.active();
        if (linkState != Link::State::Connected) {
            status_.peerPaused = false;
            peerPause_.reset();
        }
        status_.port = udp_.port();
    }
    status_.story = story_.view();
    status_.storyGeneration = linkGen_;
    status_.myLead = roles_.mine();
    status_.peerLead = roles_.theirs();
    status_.swapAsked = roles_.asked();
    status_.swapPeerAsked = roles_.peerAsked();
    status_.swapLeftMs = roles_.askLeftMs(now);
    status_.swaps = roles_.swaps();
    status_.body = body_.info();
    status_.entities = shared_.info();
    status_.wanted = wanted_.info();
    status_.worldProps = worldProps_.info();
    status_.explosions = explosions_.info();
    status_.gunplay = gunplayInfo();
    status_.puppetAim = puppet_.aimMode();
    status_.damage = damage_.info();
    status_.downed = downed_.info();
    status_.worldState = worldState_.info();
    status_.streaming = streaming_.info(now);
    status_.comms = comms_.info(now);
    status_.vehicles = vehCtrl_.info();
    status_.vehDetail = vehDetail_.info();
    status_.vehOwner = vehOwner_.info();
    status_.robbery = robbery_.info();
    status_.economy = economy_.info();
    status_.mission = mission_.info();
    status_.dialogue = dialogue_.info();
    status_.storyCoop = storyCoop_.info(now);
    status_.presence = presence_.info(now);
    status_.presentation = presentation_.info();
    status_.lookEnabled = game::lookEnabled();
    status_.lookStats = puppet_.lookStats();
    status_.speechEnabled = speechOn_;
    status_.speechStats = speech_.stats();
    status_.switchSoloBlocked = switchSoloBlocked_;
    status_.shops = shops_.info(now);
    status_.swapNear = false;
    if (roles_.active() && puppet_.alive() && !puppet_.farParked() && !sky_.active()) {
        const game::LocalFrameCache& lfNow = game::localFrame();
        if (lfNow.meValid) status_.swapNear = length(puppet_.position() - lfNow.myPos) < 3.5f;
    }
    status_.probing = probing_;
    status_.probeDone = probing_ ? static_cast<float>(probeNext_) / (kProbes + 1) : 0.f;
    status_.probeResult = probeResult_;
    status_.probeOk = probeOk_;
    status_.probeAt = probeAt_;
    status_.preflight = preflight_.snapshot();
    status_.peerCoopFlags = peerCoopFlags_;
}

void Ghost::requestHost(const std::string& what) {
    PendingConnect imm;
    if (preflight_.requestConnect(PendingConnectKind::Host, what, imm)) {
        hostRoom(imm.target);
    } else {
        status_.preflight = preflight_.snapshot();
        say(german() ? "Bitte vor dem ersten Verbinden Speicher- & Koop-Hinweis in F4 bestätigen"
                     : "Please confirm the save & co-op readiness check in F4 first",
            false, 2);
    }
}

void Ghost::requestJoin(const std::string& target) {
    PendingConnect imm;
    if (preflight_.requestConnect(PendingConnectKind::Join, target, imm)) {
        join(imm.target);
    } else {
        status_.preflight = preflight_.snapshot();
        say(german() ? "Bitte vor dem ersten Verbinden Speicher- & Koop-Hinweis in F4 bestätigen"
                     : "Please confirm the save & co-op readiness check in F4 first",
            true, 2);
    }
}

bool Ghost::requestDiscordPrepareInvite() {
    PendingConnect imm;
    if (preflight_.requestConnect(PendingConnectKind::DiscordPrepareInvite, {}, imm)) {
        return true;
    }
    status_.preflight = preflight_.snapshot();
    say(german() ? "Bitte vor dem ersten Verbinden Speicher- & Koop-Hinweis in F4 bestätigen"
                 : "Please confirm the save & co-op readiness check in F4 first",
        false, 2);
    return false;
}

bool Ghost::confirmPreflightAndProceed(bool& outDiscordPrepareInvite) {
    outDiscordPrepareInvite = false;
    PendingConnect act;
    if (!preflight_.confirmAndProceed(act)) {
        status_.preflight = preflight_.snapshot();
        say(german() ? "Jason/Lucia-Wechsel noch gesperrt — erst im Storymodus freischalten oder Experimentellen Unlock aktivieren"
                     : "Jason/Lucia story switch still locked — unlock in story or enable Experimental unlock",
            true, 2);
        return false;
    }
    status_.preflight = preflight_.snapshot();
    switch (act.kind) {
    case PendingConnectKind::Host: hostRoom(act.target); break;
    case PendingConnectKind::Join: join(act.target); break;
    case PendingConnectKind::DiscordPrepareInvite: outDiscordPrepareInvite = true; break;
    default: break;
    }
    return true;
}

void Ghost::cancelPreflight() {
    preflight_.cancelGate();
    status_.preflight = preflight_.snapshot();
}

void Ghost::setPreflightWarn(bool on) {
    preflight_.setWarnBeforeFirstConnect(on, ini_);
    status_.preflight = preflight_.snapshot();
}

void Ghost::setExperimentalUnlock(bool on) {
    preflight_.setExperimentalUnlock(on, ini_, [this](const std::string& en, const std::string& de, int tone) {
        say(german() ? de : en, true, tone);
    });
    status_.preflight = preflight_.snapshot();
    checksDirty_ = true;
}

void Ghost::setExperimentalRamSwitch(bool on) {
    preflight_.setExperimentalRamSwitch(on, ini_, [this](const std::string& en, const std::string& de, int tone) {
        say(german() ? de : en, true, tone);
    });
    status_.preflight = preflight_.snapshot();
    checksDirty_ = true;
}

void Ghost::runPreflightBackup() {
    preflight_.triggerSaveBackup("before-luzlink-session",
                                 [this](const std::string& en, const std::string& de, int tone) {
                                     say(german() ? de : en, true, tone);
                                 });
    status_.preflight = preflight_.snapshot();
}

void Ghost::runPreflightQuickSave() {
    preflight_.triggerInGameQuickSave(game::nowMs(),
                                      [this](const std::string& en, const std::string& de, int tone) {
                                          say(german() ? de : en, true, tone);
                                      });
    status_.preflight = preflight_.snapshot();
}

void Ghost::setInteractionEnabled(bool on) { interaction_.setEnabled(on); }
void Ghost::setInteractionStyle(InteractionStyle st) { interaction_.setStyle(st); }
void Ghost::setInteractionHideTaunt(bool on) { interaction_.setHideVanillaTaunt(on); }
void Ghost::setInteractionKeepPill(bool on) { interaction_.setKeepPillFallback(on); }
void Ghost::setInteractionMaxRange(float m) { interaction_.setMaxRangeM(m); }
void Ghost::setInteractionVehicleContext(bool on) { interaction_.setVehicleContext(on); }
void Ghost::setInteractionCompanionOrders(bool on) { interaction_.setCompanionOrders(on); }
void Ghost::setInteractionCoupleActions(bool on) { interaction_.setCoupleActions(on); }

void Ghost::sendInteractionKiss() {
    if (source_ != Source::Net || link_.state() != Link::State::Connected) return;
    const uint32_t now = game::nowMs();
    const auto& lf = game::localFrame();
    const uint32_t voiceCtx = lf.meValid ? game::lastSpeech(lf.me) : 0u;
    InteractionEvent ev;
    if (!interaction_.makeOutgoing(InteractionOp::Kiss, 0, 5, voiceCtx, 1, now, ev)) return;
    interaction_.startKissWindow(now);
    {
        std::lock_guard<std::recursive_mutex> lock(netLock_);
        link_.post(encodeEvent(ev));
    }
    if (lf.meValid && puppet_.alive() && !lf.inVehicle) {
        const Vec3 d = puppet_.position() - lf.myPos;
        if (d.x * d.x + d.y * d.y > 1e-4f) {
            const float faceRad = std::atan2(-d.x, d.y);
            PED::SET_PED_DESIRED_HEADING(lf.me, faceRad);
        }
    }
    traffic_.note(now, "interaction (S14 V2): tx Kiss");
    const std::string who = status_.peerName.empty() ? std::string(german() ? "Partner" : "partner") : status_.peerName;
    say(german() ? ("Du küsst " + who) : ("You kissed " + who), true, 1);
}

void Ghost::toggleInteractionHoldHands() {
    if (source_ != Source::Net || link_.state() != Link::State::Connected) return;
    const uint32_t now = game::nowMs();
    const bool active = interaction_.holdingHands();
    InteractionEvent ev;
    if (!interaction_.makeOutgoing(InteractionOp::HoldHands, active ? kIntFlagHold : 0u, 6, 0, active ? 1u : 0u, now,
                                   ev)) {
        return;
    }
    {
        std::lock_guard<std::recursive_mutex> lock(netLock_);
        link_.post(encodeEvent(ev));
    }
    traffic_.note(now, std::string("interaction (S14 V2): tx HoldHands=") + (active ? "1" : "0"));
    say(active ? (german() ? "Ihr haltet jetzt Händchen" : "Holding hands with your partner")
               : (german() ? "Hände losgelassen" : "Let go of hands"),
        true, active ? 1 : 0);
}

void Ghost::sendInteractionCallOver() {
    if (source_ != Source::Net || link_.state() != Link::State::Connected) return;
    const uint32_t now = game::nowMs();
    InteractionEvent ev;
    if (!interaction_.makeOutgoing(InteractionOp::CallOver, 0, 7, 0, 0, now, ev)) return;
    {
        std::lock_guard<std::recursive_mutex> lock(netLock_);
        link_.post(encodeEvent(ev));
    }
    if (source_ != Source::File && !sky_.active()) {
        (void)gestures_.handsUp(now, /*allowWhileLockon=*/true);
    }
    traffic_.note(now, "interaction (S14 V2): tx CallOver");
    say(german() ? "Partner hergewinkt" : "Waved partner over", true, 0);
}

void Ghost::sendInteractionGreet() {
    if (source_ != Source::Net || link_.state() != Link::State::Connected) return;
    const uint32_t now = game::nowMs();
    const auto& lf = game::localFrame();
    const uint32_t voiceCtx = lf.meValid ? game::lastSpeech(lf.me) : 0u;
    InteractionEvent ev;
    if (!interaction_.makeOutgoing(InteractionOp::Greet, 0, 1, voiceCtx, 0, now, ev)) return;
    {
        std::lock_guard<std::recursive_mutex> lock(netLock_);
        link_.post(encodeEvent(ev));
    }
    traffic_.note(now, "interaction (S14): tx Greet");
    // Try local wave/hands-up silently (works while unarmed-targeting with LT/RMB; never fail the greet with a warning toast!).
    if (source_ != Source::File && !sky_.active()) {
        (void)gestures_.handsUp(now, /*allowWhileLockon=*/true);
    }
    say(german() ? "Partner gegrüßt" : "Greeted partner", true, 0);
}

void Ghost::toggleCompanionHold() {
    if (source_ != Source::Net || link_.state() != Link::State::Connected) return;
    const uint32_t now = game::nowMs();
    const bool nextHold = !interaction_.companionHolding();
    InteractionEvent ev;
    if (!interaction_.makeOutgoing(InteractionOp::CompanionHold, nextHold ? kIntFlagHold : 0u, 0, 0, nextHold ? 1u : 0u,
                                   now, ev)) {
        return;
    }
    {
        std::lock_guard<std::recursive_mutex> lock(netLock_);
        link_.post(encodeEvent(ev));
    }
    traffic_.note(now, std::string("interaction (S14): tx CompanionHold=") + (nextHold ? "1" : "0"));
    say(nextHold ? (german() ? "Begleiter: Hier warten" : "Companion: Wait here")
                 : (german() ? "Begleiter: Mir folgen" : "Companion: Follow me"),
        true, 0);
}

void Ghost::setMapUiEnabled(bool on) { mapUi_.setEnabled(on); }
void Ghost::setMapUiIndependentWaypoints(bool on) { mapUi_.setIndependentWaypoints(on); }
void Ghost::setMapUiPassengerAdopt(bool on) { mapUi_.setPassengerAdopt(on); }
void Ghost::setMapUiClickableDots(bool on) { mapUi_.setClickableDots(on); }
void Ghost::setMapUiFollowPartnerWp(bool on) { mapUi_.setFollowPartnerWp(on); }
void Ghost::setMapUiHideHudOnMap(bool on) { mapUi_.setHideHudOnMap(on); }
void Ghost::setMapUiMinimapPill(bool on) { mapUi_.setMinimapPill(on); }
void Ghost::setMapUiHoverCard(bool on) { mapUi_.setHoverCard(on); }
void Ghost::setMapUiPauseMapRe(bool on) { mapUi_.setPauseMapRe(on); }
void Ghost::setMapUiDiagProbe(bool on) { mapUi_.setDiagProbe(on); }

void Ghost::triggerMapUiFollowPartner(bool fromMapDot) {
    if (source_ != Source::Net || link_.state() != Link::State::Connected) return;
    Vec3 pPos{};
    const bool havePos = peerPosition(pPos, nullptr);
    const uint32_t now = game::nowMs();
    std::lock_guard<std::recursive_mutex> lock(netLock_);
    mapUi_.triggerFollowPartner(link_, havePos, pPos, fromMapDot, now,
                                [this](const std::string& text, bool pop, int tone) { say(text, pop, tone); });
    traffic_.note(now, "mapui (S16): trigger FollowPartner");
}

void Ghost::triggerMapUiAdoptPeerWp(bool fromMapDot) {
    if (source_ != Source::Net || link_.state() != Link::State::Connected) return;
    const uint32_t now = game::nowMs();
    std::lock_guard<std::recursive_mutex> lock(netLock_);
    mapUi_.triggerAdoptPartnerWaypoint(link_, fromMapDot, now,
                                       [this](const std::string& text, bool pop, int tone) { say(text, pop, tone); });
    traffic_.note(now, "mapui (S16): trigger AdoptPartnerWaypoint");
}

void Ghost::stopMapUiFollow(bool clearWaypoint) {
    const uint32_t now = game::nowMs();
    std::lock_guard<std::recursive_mutex> lock(netLock_);
    mapUi_.stopFollowPartner(link_, clearWaypoint, now,
                             [this](const std::string& text, bool pop, int tone) { say(text, pop, tone); });
}

void Ghost::setPhoneTradeEnabled(bool on) { phoneTrade_.setEnabled(on); }
void Ghost::setPhoneTradeNativeTiles(bool on) { phoneTrade_.setNativeTiles(on); }
void Ghost::setPhoneTradeBuckMePrompt(bool on) { phoneTrade_.setBuckMePrompt(on); }
void Ghost::setPhoneTradeLuzMenuTile(bool on) { phoneTrade_.setLuzMenuTile(on); }
void Ghost::setPhoneTradeMaxDist(float distM) { phoneTrade_.setMaxHandoverDist(distM); }
void Ghost::setPhoneTradeEscrowTimeout(uint32_t sec) { phoneTrade_.setEscrowTimeoutSec(sec); }
void Ghost::setPhoneTradeMaxCash(uint32_t maxCash) { phoneTrade_.setMaxCashTx(maxCash); }
void Ghost::setPhoneTradeZeroBankFallback(bool on) { phoneTrade_.setZeroBankFallback(on); }

void Ghost::openPhoneTradeApp(uint8_t tab) {
    phoneTrade_.openApp(tab, game::activeLocalPed(), game::nowMs());
}

void Ghost::closePhoneTradeApp() { phoneTrade_.closeApp(); }

void Ghost::togglePhoneTradeApp(uint8_t tab) {
    phoneTrade_.toggleApp(tab, game::activeLocalPed(), game::nowMs());
}

void Ghost::setPhoneTradeTab(uint8_t tab) { phoneTrade_.setActiveTab(tab); }

void Ghost::togglePhoneLuzMenu() {
    phoneTrade_.toggleLuzMenu([this](const std::string& text, bool pop, int tone) { say(text, pop, tone); });
}

void Ghost::phoneTradeSendCash(bool buckMeBank, uint32_t amount, const std::string& note) {
    const uint32_t now = game::nowMs();
    const auto& lf = game::localFrame();
    Vec3 pPos{};
    const bool connected = (source_ == Source::Net && link_.state() == Link::State::Connected);
    const bool havePeer = connected && peerPosition(pPos, nullptr);
    const float distM = (lf.meValid && havePeer) ? length(pPos - lf.myPos) : -1.f;
    phoneTrade_.sendCash(
        [this](std::vector<uint8_t> pkt) {
            std::lock_guard<std::recursive_mutex> lock(netLock_);
            if (link_.state() == Link::State::Connected) link_.post(std::move(pkt));
        },
        connected, lf.meValid ? lf.me : game::activeLocalPed(), buckMeBank, amount, note, distM,
        vehCtrl_.info().sameVehicle, now, [this](const std::string& text, bool pop, int tone) { say(text, pop, tone); });
}

void Ghost::phoneTradeSendWeapon(uint32_t weaponHash) {
    const uint32_t now = game::nowMs();
    const auto& lf = game::localFrame();
    Vec3 pPos{};
    const bool connected = (source_ == Source::Net && link_.state() == Link::State::Connected);
    const bool havePeer = connected && peerPosition(pPos, nullptr);
    const float distM = (lf.meValid && havePeer) ? length(pPos - lf.myPos) : -1.f;
    phoneTrade_.sendWeapon(
        [this](std::vector<uint8_t> pkt) {
            std::lock_guard<std::recursive_mutex> lock(netLock_);
            if (link_.state() == Link::State::Connected) link_.post(std::move(pkt));
        },
        connected, lf.meValid ? lf.me : game::activeLocalPed(), weaponHash, distM, vehCtrl_.info().sameVehicle, now,
        [this](const std::string& text, bool pop, int tone) { say(text, pop, tone); });
}

void Ghost::phoneTradeSendAmmo(uint32_t ammoTypeHash, uint16_t count) {
    const uint32_t now = game::nowMs();
    const auto& lf = game::localFrame();
    Vec3 pPos{};
    const bool connected = (source_ == Source::Net && link_.state() == Link::State::Connected);
    const bool havePeer = connected && peerPosition(pPos, nullptr);
    const float distM = (lf.meValid && havePeer) ? length(pPos - lf.myPos) : -1.f;
    phoneTrade_.sendAmmo(
        [this](std::vector<uint8_t> pkt) {
            std::lock_guard<std::recursive_mutex> lock(netLock_);
            if (link_.state() == Link::State::Connected) link_.post(std::move(pkt));
        },
        connected, lf.meValid ? lf.me : game::activeLocalPed(), ammoTypeHash, count, distM, vehCtrl_.info().sameVehicle,
        now, [this](const std::string& text, bool pop, int tone) { say(text, pop, tone); });
}

void Ghost::phoneTradeAcceptOffer(uint64_t txId) {
    const uint32_t now = game::nowMs();
    const auto& lf = game::localFrame();
    phoneTrade_.acceptOffer(
        [this](std::vector<uint8_t> pkt) {
            std::lock_guard<std::recursive_mutex> lock(netLock_);
            if (link_.state() == Link::State::Connected) link_.post(std::move(pkt));
        },
        lf.meValid ? lf.me : game::activeLocalPed(), txId, now,
        [this](const std::string& text, bool pop, int tone) { say(text, pop, tone); });
}

void Ghost::phoneTradeDeclineOffer(uint64_t txId) {
    const uint32_t now = game::nowMs();
    phoneTrade_.declineOffer(
        [this](std::vector<uint8_t> pkt) {
            std::lock_guard<std::recursive_mutex> lock(netLock_);
            if (link_.state() == Link::State::Connected) link_.post(std::move(pkt));
        },
        txId, now, [this](const std::string& text, bool pop, int tone) { say(text, pop, tone); });
}

void Ghost::phoneTradeCancelOutgoing(uint64_t txId) {
    const uint32_t now = game::nowMs();
    const auto& lf = game::localFrame();
    phoneTrade_.cancelOutgoing(
        [this](std::vector<uint8_t> pkt) {
            std::lock_guard<std::recursive_mutex> lock(netLock_);
            if (link_.state() == Link::State::Connected) link_.post(std::move(pkt));
        },
        lf.meValid ? lf.me : game::activeLocalPed(), txId, now,
        [this](const std::string& text, bool pop, int tone) { say(text, pop, tone); });
}

}  // namespace luzlink
