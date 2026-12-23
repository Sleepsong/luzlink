// LuzLink.asi: LuzHook loads it from mods\Luz. M1 the ghost, M2 a real second player over the encrypted channel
// (protocol 4, docs/kanal.md). The co-op card (F4) is a Luz card, drawn by luzui on its own render thread (card.h);
// this file is the script fiber: it runs the ghost and the link, and passes a View to the card (view.h).
//
// Keys (game in front): F4 co-op card, F9 ghost on/off, F10 puppet mode, F11 pretend line, Shift+F9 record,
// Shift+F10 play the newest recording.
#include <windows.h>

#include <atomic>
#include <cmath>
#include <ctime>
#include <memory>
#include <string>

#include "selftest.h"
#include "card.h"
#include "discord_rpc.h"
#include "ghost.h"
#include "gxt_hook.h"
#include "modlist.h"
#include "natives.h"
#include "notify.h"
#include "view.h"

namespace {

enum Action : uint32_t {
    kToggleLive = 1,
    kCycleMode = 2,
    kCycleNet = 4,
    kToggleRecord = 8,
    kTogglePlayback = 16,
    kHands = 32,
    kPing3D = 64,
};
std::atomic<uint32_t> g_actions{0};
std::atomic<bool> g_swapHeld{false};
std::atomic<bool> g_reviveHeld{false};
std::atomic<bool> g_giveUpHeld{false};
// S14: live keyboard/controller detection & edge-pressed interaction slots (zero extra natives).
std::atomic<uint8_t> g_inputKind{0};  // 0 Keyboard, 1 Controller
std::atomic<bool> g_intLtHeld{false};
std::atomic<bool> g_intPadSwapHeld{false};
std::atomic<uint32_t> g_intPresses{0};
enum IntPressBit : uint32_t {
    kIntPressGreet = 1u << 0,
    kIntPressGive = 1u << 1,
    kIntPressPage = 1u << 2,
    kIntPressCompanion = 1u << 3,
    kIntPressAlt = 1u << 4,
    kIntPressNative0 = 1u << 5,
    kIntPressNative1 = 1u << 6,
};
// S1.7: the script fiber's last frame, and LuzLink's own thread that keeps the link alive while there is none.
std::atomic<uint64_t> g_tickAt{0};
std::atomic<bool> g_beatStop{false};
std::atomic<bool> g_unloading{false};
std::atomic<bool> g_unregDone{false}, g_goodbyeDone{false}, g_socketsClosed{false};
HANDLE g_beatStopEvent = nullptr;
HANDLE g_netWakeEvent = nullptr;
luzlink::Bridge g_bridge;
luzlink::DiscordRpc g_discord;
std::unique_ptr<luzlink::Card> g_card;
DWORD g_fls = FLS_OUT_OF_INDEXES;
HMODULE g_module;
std::atomic<luzlink::Ghost*> g_ghost{nullptr};  // never deleted: its destructor would call natives off the fiber

wchar_t typed(DWORD key, BYTE scan, bool text = false) {
    // TEXT (the chat line): whatever the layout makes of the key.
    // An address needs digits, dots and a colon: those straight from the key, whatever the layout and Shift say (T60:
    // on a German layout "127.0.0.1:27320" arrived as "127.0.0.1.2320").
    const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    if (!text) {
        if (key >= '0' && key <= '9' && !shift) return static_cast<wchar_t>(key);
        if (key >= VK_NUMPAD0 && key <= VK_NUMPAD9) return static_cast<wchar_t>(L'0' + (key - VK_NUMPAD0));
        if (key == VK_DECIMAL) return L'.';
        if (key == VK_OEM_PERIOD) return shift ? L':' : L'.';
    }
    BYTE state[256] = {};
    for (int vk : {VK_SHIFT, VK_LSHIFT, VK_RSHIFT, VK_CONTROL, VK_LCONTROL, VK_RCONTROL, VK_MENU, VK_LMENU, VK_RMENU})
        if (GetAsyncKeyState(vk) & 0x8000) state[vk] = 0x80;
    if (GetKeyState(VK_CAPITAL) & 1) state[VK_CAPITAL] = 1;
    wchar_t buf[4] = {};
    const int n = ToUnicode(key, scan, state, buf, 4, 0x4);  // 0x4: leaves dead-key state alone
    return n == 1 && buf[0] >= 32 ? buf[0] : 0;
}

void onKey(DWORD key, WORD, BYTE scan, BOOL, BOOL, BOOL wasDownBefore, BOOL isUpNow);

void shutdownPlugin(bool isProcessExit) {
    g_unloading.store(true, std::memory_order_release);
    g_beatStop.store(true, std::memory_order_release);
    if (HANDLE ev = g_beatStopEvent) SetEvent(ev);
    if (HANDLE ev = g_netWakeEvent) SetEvent(ev);
    g_discord.stop();
    luzlink::Meeting::stopWorkers();
    if (!g_unregDone.exchange(true, std::memory_order_acq_rel)) keyboardHandlerUnregister(onKey);
    if (!g_goodbyeDone.exchange(true, std::memory_order_acq_rel)) {
        if (luzlink::Ghost* g = g_ghost.load(std::memory_order_acquire)) g->goodbye(isProcessExit);
    }
    if (!g_socketsClosed.exchange(true, std::memory_order_acq_rel)) luzlink::closeAllSockets();
    luz::ui::requestStop();
}

void onKey(DWORD key, WORD, BYTE scan, BOOL, BOOL, BOOL wasDownBefore, BOOL isUpNow) {
    if (g_unloading.load(std::memory_order_acquire)) return;
    // S14.3: auto-detect Keyboard vs Controller (VK_GAMEPAD_* = 0xC3..0xDA) with zero game natives.
    if (key >= 0xC3 && key <= 0xDA) g_inputKind.store(1, std::memory_order_relaxed);
    else if (key >= 0x08 && key <= 0xBE) g_inputKind.store(0, std::memory_order_relaxed);
    if (key == VK_GAMEPAD_LEFT_TRIGGER) g_intLtHeld = !isUpNow && !g_bridge.open && !g_bridge.chatOpen;
    if (key == VK_GAMEPAD_Y) g_intPadSwapHeld = !isUpNow && !g_bridge.open && !g_bridge.chatOpen;
    if (key == 'T' || key == VK_GAMEPAD_DPAD_LEFT) g_swapHeld = !isUpNow && !g_bridge.open && !g_bridge.chatOpen;
    if (key == 'E' || key == VK_GAMEPAD_X) g_reviveHeld = !isUpNow && !g_bridge.open && !g_bridge.chatOpen;
    if (key == VK_BACK || key == VK_GAMEPAD_B) g_giveUpHeld = !isUpNow && !g_bridge.open && !g_bridge.chatOpen;
    static std::atomic<uint32_t> s_opener{0};  // S10.5: the key that opened the chat, until it is let go
    if (isUpNow && key == s_opener) s_opener = 0;
    luzlink::Card* const card = g_card.get();
    if (isUpNow || !card) return;
    const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    if (key == VK_F4 && !shift) {  // F4: F8 belongs to World Smith
        if (!wasDownBefore) card->toggle();
        return;
    }
    const bool altGr = (GetAsyncKeyState(VK_RMENU) & 0x8000) != 0;
    const bool ctrl = ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) && !altGr;
    if (g_bridge.open) {  // the card takes every key, repeats included (holding Backspace)
        card->key(key, ctrl ? 0 : typed(key, scan), ctrl, shift);
        return;
    }
    if (g_bridge.chatOpen) {  // S10.5: the chat line takes every key; its own opening key does not repeat into it
        if (wasDownBefore && (key == s_opener || key == VK_RETURN || key == VK_ESCAPE)) return;
        card->key(key, ctrl ? 0 : typed(key, scan, true), ctrl, shift);
        return;
    }
    if (g_bridge.phoneAppOpen.load(std::memory_order_acquire)) {  // S15: smartphone app takes every key while open
        card->key(key, ctrl ? 0 : typed(key, scan, true), ctrl, shift);
        return;
    }
    if (wasDownBefore) return;
    if (!shift && !(GetAsyncKeyState(VK_CONTROL) & 0x8000) && !(GetAsyncKeyState(VK_MENU) & 0x8000)) {
        const bool dockAct = g_bridge.phoneDockActive.load(std::memory_order_acquire);
        const bool buckAct = g_bridge.buckMePromptActive.load(std::memory_order_acquire);
        const bool lmAvail = g_bridge.phoneLuzMenuAvail.load(std::memory_order_acquire);
        if (key == 'L' && (dockAct || buckAct)) {
            g_bridge.phoneVirtualSlot.store(-1, std::memory_order_release);
            g_bridge.push({luzlink::Cmd::PhoneTradeOpenApp, "", 0});
            return;
        }
        if (key == 'M' && dockAct && lmAvail) {
            g_bridge.phoneVirtualSlot.store(-1, std::memory_order_release);
            g_bridge.push({luzlink::Cmd::PhoneTradeToggleLuzMenu, "", 0});
            return;
        }
        // Native Row-4 grid slot navigation extension (from Settings #13 / Weather #10 / Home #11 or Tab into Slots 14 & 15).
        if (dockAct) {
            const int vs = g_bridge.phoneVirtualSlot.load(std::memory_order_acquire);
            const int nf = g_bridge.phoneNativeFocusIdx.load(std::memory_order_acquire);
            const bool kRight = (key == VK_RIGHT || key == 'D' || key == VK_GAMEPAD_DPAD_RIGHT);
            const bool kLeft = (key == VK_LEFT || key == 'A' || key == VK_GAMEPAD_DPAD_LEFT);
            const bool kUp = (key == VK_UP || key == 'W' || key == VK_GAMEPAD_DPAD_UP);
            const bool kDown = (key == VK_DOWN || key == 'S' || key == VK_GAMEPAD_DPAD_DOWN);
            const bool kSel = (key == VK_RETURN || key == VK_SPACE || key == VK_GAMEPAD_A);
            const bool kBack = (key == VK_ESCAPE || key == VK_BACK || key == VK_GAMEPAD_B);
            if (key == VK_TAB) {
                int next = (vs == -1) ? 14 : (vs == 14 && lmAvail ? 15 : -1);
                g_bridge.phoneVirtualSlot.store(next, std::memory_order_release);
                return;
            }
            if (vs == -1) {
                if (nf == 13 && kRight) {
                    g_bridge.phoneVirtualSlot.store(14, std::memory_order_release);
                    return;
                }
                if (nf == 10 && kDown) {
                    g_bridge.phoneVirtualSlot.store(14, std::memory_order_release);
                    return;
                }
                if (nf == 11 && kDown) {
                    g_bridge.phoneVirtualSlot.store(lmAvail ? 15 : 14, std::memory_order_release);
                    return;
                }
            } else {
                if (vs == 14 && kRight && lmAvail) {
                    g_bridge.phoneVirtualSlot.store(15, std::memory_order_release);
                    return;
                }
                if (vs == 15 && kLeft) {
                    g_bridge.phoneVirtualSlot.store(14, std::memory_order_release);
                    return;
                }
                if ((vs == 14 && kLeft) || kUp || kBack) {
                    g_bridge.phoneVirtualSlot.store(-1, std::memory_order_release);
                    return;
                }
                if (kSel) {
                    g_bridge.phoneVirtualSlot.store(-1, std::memory_order_release);
                    g_bridge.push({vs == 15 ? luzlink::Cmd::PhoneTradeToggleLuzMenu : luzlink::Cmd::PhoneTradeOpenApp, "", 0});
                    return;
                }
            }
        }
    }
    if (key == g_bridge.chatKey && g_bridge.chatReady && !shift && !(GetAsyncKeyState(VK_CONTROL) & 0x8000) &&
        !(GetAsyncKeyState(VK_MENU) & 0x8000)) {
        s_opener = key;
        card->openChat();
        return;
    }
    if (key == g_bridge.pingKey && g_bridge.pingReady && !shift && !(GetAsyncKeyState(VK_CONTROL) & 0x8000) &&
        !(GetAsyncKeyState(VK_MENU) & 0x8000)) {
        g_actions.fetch_or(kPing3D);
        return;
    }
    // S16.3: Gamepad A pulse while Pause-Map hover is active on a co-op dot.
    if (key == VK_GAMEPAD_A && g_bridge.mapUiHoverActive.load(std::memory_order_acquire)) {
        g_bridge.mapUiGamepadAPulse.store(true, std::memory_order_release);
    }
    // S14.3: capture interaction tap keys ONLY while the target-focus menu is active!
    if (g_bridge.interactionActive.load(std::memory_order_acquire) && !shift &&
        !(GetAsyncKeyState(VK_CONTROL) & 0x8000) && !(GetAsyncKeyState(VK_MENU) & 0x8000)) {
        const bool nativeMenu = g_bridge.interactionNativeMode.load(std::memory_order_acquire);
        if (nativeMenu) {
            // Native GTA VI prompt bar shows (A) = Slot 0 (Swap Leads), (X) = Slot 1 (Greet / Quip), (RB/Tab) = Page!
            if (key == VK_GAMEPAD_A) g_intPresses.fetch_or(kIntPressNative0, std::memory_order_acq_rel);
            else if (key == VK_GAMEPAD_X) g_intPresses.fetch_or(kIntPressNative1, std::memory_order_acq_rel);
            else if (key == 'Q') g_intPresses.fetch_or(kIntPressGreet, std::memory_order_acq_rel);
            else if (key == 'G') g_intPresses.fetch_or(kIntPressGive, std::memory_order_acq_rel);
            else if (key == VK_TAB || key == VK_GAMEPAD_RIGHT_SHOULDER) g_intPresses.fetch_or(kIntPressPage, std::memory_order_acq_rel);
            else if (key == 'H') g_intPresses.fetch_or(kIntPressCompanion, std::memory_order_acq_rel);
            else if (key == 'T' || key == VK_GAMEPAD_Y) g_intPresses.fetch_or(kIntPressAlt, std::memory_order_acq_rel);
        } else {
            if (key == 'Q' || key == VK_GAMEPAD_A) g_intPresses.fetch_or(kIntPressGreet, std::memory_order_acq_rel);
            else if (key == 'G' || key == VK_GAMEPAD_X) g_intPresses.fetch_or(kIntPressGive, std::memory_order_acq_rel);
            else if (key == VK_TAB || key == VK_GAMEPAD_RIGHT_SHOULDER) g_intPresses.fetch_or(kIntPressPage, std::memory_order_acq_rel);
            else if (key == 'H') g_intPresses.fetch_or(kIntPressCompanion, std::memory_order_acq_rel);
            else if (key == 'T' || key == VK_GAMEPAD_Y) g_intPresses.fetch_or(kIntPressAlt, std::memory_order_acq_rel);
        }
    }
    uint32_t a = 0;
    if (key == VK_F9) a = shift ? kToggleRecord : kToggleLive;
    else if (key == VK_F10) a = shift ? kTogglePlayback : kCycleMode;
    else if (key == VK_F11) a = shift ? kHands : kCycleNet;
    if (a) g_actions.fetch_or(a);
}

// LuzHook deletes a plugin's script fibers before it frees the plugin: the fiber's FLS value going away is the sign
// to end the render thread and tear down input & sockets immediately before any reload copy starts.
void WINAPI onScriptGone(void* value) {
    if (value) {
        luzlink::InteractionPlugin::deleteAllPromptsSafe();
        luzlink::GxtTextHook::shutdown();
        luzlink::game::PresentationController::stopAudio();
        shutdownPlugin(false);
    }
}

// Dedicated event-driven UDP I/O & pause-heartbeat thread: wakes immediately on WSAEventSelect(FD_READ) to answer
// kPing/ACKs in < 1 ms (decoupled from the ~18 Hz VODKA script fiber), emits 4-Hz RTT probes, and keeps the link
// alive with "paused" heartbeats while the game runs no scripts. Holds a module reference released via
// FreeLibraryAndExitThread so hot-reload waits cleanly for it (OV-15).
DWORD WINAPI netIoThread(void*) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    while (!g_beatStop.load(std::memory_order_acquire) && !g_unloading.load(std::memory_order_acquire)) {
        luzlink::Ghost* const g = g_ghost.load(std::memory_order_acquire);
        if (!g) {
            if (HANDLE ev = g_beatStopEvent) WaitForSingleObject(ev, 50);
            else Sleep(50);
            continue;
        }
        g->netIoStep(g_beatStopEvent, g_netWakeEvent, &g_tickAt);
    }
    FreeLibraryAndExitThread(g_module, 0);
}

// mods\Luz: LuzHook's answer, not the folder of the copy it may load this module from.
std::wstring homePath() {
    char b[MAX_PATH] = {};
    if (getHomePath(b, sizeof(b)) <= 0) return L".";
    wchar_t w[MAX_PATH] = {};
    MultiByteToWideChar(CP_UTF8, 0, b, -1, w, MAX_PATH);
    return w;
}

// World to screen (0..1). The native's two outputs are pointers; 16-byte buffers in case it writes vectors.
bool toScreen(luzlink::Vec3 p, float& x, float& y) {
    alignas(16) float bx[4] = {}, by[4] = {};
    const BOOL ok = GRAPHICS::GET_SCREEN_COORD_FROM_WORLD_COORD(luzlink::game::toGame(p), reinterpret_cast<uint64_t>(bx),
                                                                reinterpret_cast<uint64_t>(by));
    x = bx[0], y = by[0];
    return ok && x > 0 && x < 1 && y > 0 && y < 1;
}

std::string leadOf(uint64_t model) {
    const char* n = luzlink::game::leadName(model);
    return std::string(n) == "ped" ? std::string() : n;
}

void scriptBody() {
    using namespace luzlink;
    if (g_fls != FLS_OUT_OF_INDEXES) FlsSetValue(g_fls, reinterpret_cast<void*>(1));
    if (!luz::ui::start(g_card.get(), 0.f)) logLine("LuzLink: could not start the card's renderer");
    const std::wstring home = homePath();
    static luzlink::SelfTest selfTest(home);
    const std::wstring ini = home + L"\\settings\\LuzLink.ini";
    // On the heap, not the fiber's stack: LuzHook deletes the fiber before DllMain, which still says goodbye with it.
    auto* const ghostPtr = new Ghost();
    ghostPtr->setNetWakeEvent(g_netWakeEvent);
    ghostPtr->load(home);
    g_ghost.store(ghostPtr, std::memory_order_release);
    Ghost& ghost = *ghostPtr;
    const bool uiGerman = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_GERMAN;
    g_discord.load(home + L"\\LuzLink", ini, uiGerman);
    g_discord.start(&g_bridge);
    {
        HMODULE self = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&netIoThread), &self)) {
            if (HANDLE th = CreateThread(nullptr, 0, netIoThread, nullptr, 0, nullptr)) CloseHandle(th);
            else FreeLibrary(self);
        }
    }
    uint64_t inWorldSince = 0;
    bool resumeTried = false;
    {
        std::vector<ModInfo> mods = installedMods(home);
        std::string list;
        for (const auto& md : mods) list += (list.empty() ? "" : ", ") + md.name + " " + md.version;
        logLine(("LuzLink: mods compared with the partner: " + list).c_str());
        ghost.setMods(std::move(mods));
    }
    bool panel = GetPrivateProfileIntW(L"hud", L"panel", 1, ini.c_str()) != 0;
    bool tags = GetPrivateProfileIntW(L"hud", L"tags", 1, ini.c_str()) != 0;
    std::vector<LocalAddress> addrs;
    uint32_t addrsAt = 0;
    logLine("LuzLink: loaded (0.19.2, protocol 5: S1-S16, S1.11 Rooms/Friends, EntitySync 512/Combat, S14 V2, S15 PhoneTrade, Preflight & S12.6 resync; F4 co-op card, F9 ghost, F10 mode, "
            "F11 line, Shift+F9 record, Shift+F10 play, Shift+F11 hands up)");
    for (;;) {
        uint32_t a = g_actions.exchange(0);
        // F9 to F11 are for trying things out alone. VODKA has menus on F10 and F11, and with a partner connected F9
        // ended the session and F10 changed how the partner's figure moves.
        if (ghost.inSession()) a &= ~(kToggleLive | kCycleMode | kCycleNet | kToggleRecord | kTogglePlayback);
        if (a & kToggleLive) ghost.toggleLive();
        if (a & kCycleMode) ghost.cycleMode();
        if (a & kCycleNet) ghost.cycleNet();
        if (a & kHands) ghost.handsUp();
        if (a & kPing3D) ghost.placePing();
        if (a & kToggleRecord) ghost.toggleRecording();
        if (a & kTogglePlayback) ghost.togglePlayback();
        for (const Command& c : g_bridge.take()) {
            switch (c.cmd) {
            case Cmd::Host: ghost.requestHost(c.text); break;  // "", "room" (S1.11) or "friend:<id>"
            case Cmd::FriendForget: ghost.forgetFriend(c.text); break;
            case Cmd::FriendsOn: ghost.setFriendsOn(c.value != 0); break;
            case Cmd::FriendAction: ghost.friendAction(c.text); break;  // S1.11b
            case Cmd::FriendsOnline: ghost.setFriendsOnline(c.value != 0); break;
            case Cmd::Join: {
                ghost.requestJoin(c.text);
                if (ghost.status().preflight.gateOpen && !g_bridge.open && g_card) g_card->toggle();
                break;
            }
            case Cmd::Leave: ghost.leave(); break;
            case Cmd::Fly: ghost.flyToPartner(); break;
            case Cmd::Probe: ghost.probe(); break;
            case Cmd::Swap: ghost.swapToggle(); break;
            case Cmd::RestoreBody: ghost.restoreBody(); break;
            case Cmd::StorySlot: ghost.storyAction(static_cast<uint32_t>(c.value),c.text=="accept"); break;
            case Cmd::HandsUp: ghost.handsUp(); break;
            case Cmd::Resume: ghost.setResume(c.value != 0); break;
            case Cmd::Upload: ghost.setUpload(static_cast<uint32_t>(c.value)); break;
            case Cmd::NetLog: ghost.setNetLog(c.value != 0); break;
            case Cmd::DiagSave: {
                const auto dState = g_discord.state();
                ghost.saveDiagSnapshot(&dState.stats);
                break;
            }
            case Cmd::ResyncNow: ghost.requestResync(); break;
            case Cmd::SimLine: ghost.setSimLine(c.value); break;
            case Cmd::WantedMode:
                ghost.setWantedMode(static_cast<WantedMode>(std::clamp(c.value, 0, 2)));
                break;
            case Cmd::WantedRadius:
                ghost.setWantedRadius(static_cast<float>(c.value));
                break;
            case Cmd::WorldDoors: ghost.setDoorsEnabled(c.value != 0); break;
            case Cmd::WorldPickups: ghost.setPickupsEnabled(c.value != 0); break;
            case Cmd::WorldObjects: ghost.setObjectsEnabled(c.value != 0); break;
            case Cmd::CombatAim: ghost.setAimEnabled(c.value != 0); break;
            case Cmd::CombatArmIk: ghost.setArmIk(c.value != 0); break;
            case Cmd::CombatThrows: ghost.setThrowables(c.value != 0); break;
            case Cmd::FriendlyFire: ghost.setFriendlyFire(c.value != 0); break;
            case Cmd::DownedEnabled: ghost.setDownedEnabled(c.value != 0); break;
            case Cmd::NoWheelSlowmo: ghost.setNoWheelSlowmo(c.value != 0); break;
            case Cmd::ReloadSync: ghost.setReloadSync(c.value != 0); break;
            case Cmd::RobberyEnabled: ghost.setRobberyEnabled(c.value != 0); break;
            case Cmd::RobberyHostages: ghost.setRobberyHostages(c.value != 0); break;
            case Cmd::RobberySplitMode:
                ghost.setRobberySplitMode(c.value == 1 ? LootSplitMode::TakerKeepsAll : LootSplitMode::Split5050);
                break;
            case Cmd::RobberyHideoutEscape: ghost.setRobberyHideoutEscape(c.value != 0); break;
            case Cmd::RobberyClaimLoot: ghost.claimRobberyLoot(); break;
            case Cmd::EconEnabled: ghost.setEconomyEnabled(c.value != 0); break;
            case Cmd::EconGuestProfile: ghost.setEconomyGuestProfile(c.value != 0); break;
            case Cmd::EconCashTransfers: ghost.setEconomyCashTransfers(c.value != 0); break;
            case Cmd::EconProperties: ghost.setEconomyProperties(c.value != 0); break;
            case Cmd::EconPropertyAccess:
                ghost.setEconomyPropertyAccess(static_cast<PropertyAccess>(std::clamp(c.value, 0, 2)));
                break;
            case Cmd::EconInventory: ghost.setEconomyInventory(c.value != 0); break;
            case Cmd::EconSendCash: ghost.sendCashToPartner(static_cast<uint32_t>(std::max(100, c.value))); break;
            case Cmd::EconRegisterProp: ghost.registerCurrentProperty(PropertyKind::Safehouse); break;
            case Cmd::EconInviteProp: ghost.invitePartnerToProperty(); break;
            case Cmd::EconReplyPropInvite: ghost.replyPropertyInvite(c.value != 0); break;
            case Cmd::EconSaveGarage: ghost.saveVehicleToGarageSlot(static_cast<uint8_t>(std::clamp(c.value, 0, 3))); break;
            case Cmd::EconUseSnack: ghost.useInventoryItem(ItemKind::Snack); break;
            case Cmd::EconGiveMedkit: ghost.giveInventoryItem(ItemKind::Medkit, 1); break;
            case Cmd::ShopShops: ghost.setShopsEnabled(c.value != 0); break;
            case Cmd::ShopWeaponMods: ghost.setWeaponModsEnabled(c.value != 0); break;
            case Cmd::ShopWorkshops: ghost.setWorkshopsEnabled(c.value != 0); break;
            case Cmd::ShopSafehouses: ghost.setSafehousesEnabled(c.value != 0); break;
            case Cmd::ShopRealCash: ghost.setShopRealCash(c.value != 0); break;
            case Cmd::ShopBuySnack: ghost.buyFallbackSnack(); break;
            case Cmd::ShopBuyAmmo: ghost.buyFallbackAmmo(); break;
            case Cmd::ShopBuyArmour: ghost.buyFallbackArmour(); break;
            case Cmd::ShopRepairVeh: ghost.repairCurrentVehicle(); break;
            case Cmd::ShopWashVeh: ghost.washCurrentVehicle(); break;
            case Cmd::ShopToggleSleep: ghost.toggleSleepRequest(); break;
            case Cmd::ShopGarageCycle: ghost.cycleShopGarageSlot(); break;
            case Cmd::ShopGarageSave: ghost.saveShopGarageSlot(); break;
            case Cmd::ShopGarageSummon: ghost.summonShopGarageSlot(); break;
            case Cmd::MissionEnabled: ghost.setMissionEnabled(c.value != 0); break;
            case Cmd::MissionSuppressGuest: ghost.setMissionSuppressGuest(c.value != 0); break;
            case Cmd::MissionInviteOnStart: ghost.setMissionInviteOnStart(c.value != 0); break;
            case Cmd::MissionCutsceneRelease: ghost.setMissionCutsceneRelease(c.value != 0); break;
            case Cmd::MissionSendInvite: ghost.sendMissionInvite(); break;
            case Cmd::MissionAcceptInvite: ghost.acceptMissionInvite(); break;
            case Cmd::MissionDeclineInvite: ghost.declineMissionInvite(); break;
            case Cmd::MissionToggleTest: ghost.toggleManualTestMission(); break;
            case Cmd::MissionSaveSync: ghost.setMissionSaveSync(c.value != 0); break;
            case Cmd::MissionFarEntities: ghost.setMissionFarEntities(c.value != 0); break;
            case Cmd::StoryWheelGuard: ghost.setStoryWheelGuard(c.value != 0); break;
            case Cmd::StorySwitchMode:
                ghost.setStorySwitchMode(
                    c.value == 1 ? StorySwitchMode::Swap
                    : c.value == 2 ? StorySwitchMode::Block
                                   : StorySwitchMode::Restore);
                break;
            case Cmd::SaveCoopProgress: ghost.saveCoopProgress(); break;
            case Cmd::DialogueEnabled: ghost.setDialogueEnabled(c.value != 0); break;
            case Cmd::DialogueSubtitles: ghost.setDialogueSubtitles(c.value != 0); break;
            case Cmd::DialoguePhoneCalls: ghost.setDialoguePhoneCalls(c.value != 0); break;
            case Cmd::DialogueSpeechReplay: ghost.setDialogueSpeechReplay(c.value != 0); break;
            case Cmd::DialogueTestLine: ghost.sendTestDialogueLine(); break;
            case Cmd::StoryAutosaveLock: ghost.setStoryAutosaveLock(c.value != 0); break;
            case Cmd::StorySaveStaging: ghost.setStorySaveStaging(c.value != 0); break;
            case Cmd::StoryCompanionHints: ghost.setStoryCompanionHints(c.value != 0); break;
            case Cmd::StoryCutsceneSync: ghost.setStoryCutsceneSync(c.value != 0); break;
            case Cmd::StoryCutsceneSkipMutual: ghost.setStoryCutsceneSkipMutual(c.value != 0); break;
            case Cmd::StoryMissionObjectives: ghost.setStoryMissionObjectives(c.value != 0); break;
            case Cmd::StorySoloAutoSpectate: ghost.setStorySoloAutoSpectate(c.value != 0); break;
            case Cmd::StoryStageSave: ghost.stageHostStorySave(); break;
            case Cmd::StoryRestoreGuard: ghost.restoreStorySaveGuard(); break;
            case Cmd::StoryCutsceneSkip: ghost.requestCutsceneSkip(); break;
            case Cmd::StoryCutsceneToggle: ghost.toggleManualCutscene(); break;
            case Cmd::StoryMarkObjective: ghost.markStoryObjectiveHere(); break;
            case Cmd::StoryTriggerCheckpoint: ghost.triggerStoryCheckpoint(); break;
            case Cmd::StoryFlyToObjective: ghost.flyToStoryObjective(); break;
            case Cmd::StoryToggleSolo: ghost.toggleStorySoloMission(); break;
            case Cmd::StoryToggleSpectate: ghost.toggleStorySpectator(); break;
            case Cmd::PresenceInteriors: ghost.setPresenceInteriors(c.value != 0); break;
            case Cmd::PresencePortalRefresh: ghost.setPresencePortalRefresh(c.value != 0); break;
            case Cmd::PresenceSideActivities: ghost.setPresenceSideActivities(c.value != 0); break;
            case Cmd::PresenceCycleAct: ghost.cycleSideActivity(); break;
            case Cmd::PresenceToggleAct: ghost.toggleSideActivity(); break;
            case Cmd::PresenceSendInvite: ghost.sendPresenceInvite(); break;
            case Cmd::PresenceAcceptInvite: ghost.acceptPresenceInvite(); break;
            case Cmd::PresenceDeclineInvite: ghost.declinePresenceInvite(); break;
            case Cmd::PresenceRefreshPortal: ghost.forceRefreshPuppetPortal(); break;
            case Cmd::SkyCamFx: ghost.setSkyCamFx(c.value != 0); break;
            case Cmd::SkyCamSound: ghost.setSkyCamSound(c.value != 0); break;
            case Cmd::Transitions: ghost.setTransitions(c.value != 0); break;
            case Cmd::SkyCamPostFxTrace: ghost.setSkyCamPostFxTrace(c.value != 0); break;
            case Cmd::SkyCamPostFxApply: ghost.applyTracedPostFxHash(); break;
            case Cmd::PreviewSkyCam: ghost.previewSkyCam(); break;
            case Cmd::PreviewTransition: ghost.previewTransition(); break;
            case Cmd::LookEnabled: ghost.setLookEnabled(c.value != 0); break;
            case Cmd::SpeechEnabled: ghost.setSpeechEnabled(c.value != 0); break;
            case Cmd::SpeechTestLine: ghost.sendTestSpeechLine(); break;
            case Cmd::StoryActivateSave: ghost.activateStagedHostSave(); break;
            case Cmd::StreamEnabled: ghost.setStreamingEnabled(c.value != 0); break;
            case Cmd::StreamFarBlip: ghost.setFarBlipEnabled(c.value != 0); break;
            case Cmd::StreamHideDist: ghost.setStreamingHideDist(static_cast<float>(c.value)); break;
            case Cmd::DriverSwap: ghost.driverSwap(); break;
            case Cmd::SavePersonalVeh: ghost.savePersonalVehicle(); break;
            case Cmd::SummonPersonalVeh: ghost.summonPersonalVehicle(); break;
            case Cmd::PersonalVehAccess:
                ghost.setPersonalAccess(static_cast<PersonalVehAccess>(std::clamp(c.value, 0, 2)));
                break;
            case Cmd::VehDamage: ghost.setVehDamage(c.value != 0); break;
            case Cmd::VehRemoteDamage: ghost.setVehRemoteDamage(c.value != 0); break;
            case Cmd::VehLightsHorn: ghost.setVehLightsHorn(c.value != 0); break;
            case Cmd::VehTypeProfiles: ghost.setVehTypeProfiles(c.value != 0); break;
            case Cmd::Chat: ghost.chat(c.text); break;
            case Cmd::CommsBlip: ghost.setCommsBlip(c.value != 0); break;
            case Cmd::CommsColour: ghost.setCommsColour(c.value != 0); break;
            case Cmd::CommsWaypoint: ghost.setWaypointMode(c.value); break;
            case Cmd::CommsChat: ghost.setCommsChat(c.value != 0); break;
            case Cmd::HudPartner: ghost.setPartnerHud(c.value != 0); break;
            case Cmd::PlacePing: ghost.placePing(); break;
            case Cmd::CommsPings: ghost.setCommsPings(c.value != 0); break;
            case Cmd::CommsPingSound: ghost.setCommsPingSound(c.value != 0); break;
            case Cmd::HudEdgeArrows: ghost.setHudEdgeArrows(c.value != 0); break;
            case Cmd::NetLan: ghost.setLan(c.value != 0); break;
            case Cmd::NetUpnp: ghost.setUpnp(c.value != 0); break;
            case Cmd::NetIpv6: ghost.setIpv6(c.value != 0); break;
            case Cmd::DiscordEnabled: g_discord.setEnabled(c.value != 0); break;
            case Cmd::DiscordAllowJoin: g_discord.setAllowJoin(c.value != 0); break;
            case Cmd::DiscordAutoAccept: g_discord.setAutoAcceptFriends(c.value != 0); break;
            case Cmd::DiscordShowCharacter: g_discord.setShowCharacter(c.value != 0); break;
            case Cmd::DiscordShowActivity: g_discord.setShowActivity(c.value != 0); break;
            case Cmd::DiscordShowPartner: g_discord.setShowPartner(c.value != 0); break;
            case Cmd::DiscordStatusDisplay:
                g_discord.setStatusDisplay(static_cast<uint8_t>(std::clamp(c.value, 0, 2)));
                break;
            case Cmd::DiscordAcceptReq: g_discord.respondJoinRequest(c.text, true); break;
            case Cmd::DiscordDeclineReq: g_discord.respondJoinRequest(c.text, false); break;
            case Cmd::DiscordPrepareInvite:
                if (ghost.requestDiscordPrepareInvite()) {
                    g_discord.setEnabled(true);
                    g_discord.setAllowJoin(true);
                    if (!ghost.inSession()) ghost.host();
                    notify(uiGerman ? "Discord-Einladung bereit: Nutze + -> Zum Spielen einladen in Discord."
                                    : "Discord invite ready: use + -> Invite to Play in Discord.",
                           1, true);
                }
                break;
            case Cmd::PreflightConfirm: {
                bool runDiscordInvite = false;
                if (ghost.confirmPreflightAndProceed(runDiscordInvite) && runDiscordInvite) {
                    g_discord.setEnabled(true);
                    g_discord.setAllowJoin(true);
                    if (!ghost.inSession()) ghost.host();
                    notify(uiGerman ? "Discord-Einladung bereit: Nutze + -> Zum Spielen einladen in Discord."
                                    : "Discord invite ready: use + -> Invite to Play in Discord.",
                           1, true);
                }
                break;
            }
            case Cmd::PreflightCancel: ghost.cancelPreflight(); break;
            case Cmd::PreflightBackup: ghost.runPreflightBackup(); break;
            case Cmd::PreflightQuickSave: ghost.runPreflightQuickSave(); break;
            case Cmd::PreflightWarn: ghost.setPreflightWarn(c.value != 0); break;
            case Cmd::PreflightExpUnlock: ghost.setExperimentalUnlock(c.value != 0); break;
            case Cmd::PreflightExpRamSwitch: ghost.setExperimentalRamSwitch(c.value != 0); break;
            case Cmd::DiscordRegisterUri: {
                std::string uriMsg;
                const bool ok = c.value != 0 ? g_discord.registerUriHandler(uriMsg)
                                             : g_discord.unregisterUriHandler(uriMsg);
                notify(uriMsg, ok ? 1 : 3, true);
                break;
            }
            case Cmd::IntEnabled: ghost.setInteractionEnabled(c.value != 0); break;
            case Cmd::IntStyle:
                ghost.setInteractionStyle(static_cast<InteractionStyle>(std::clamp(c.value, 0, 2)));
                break;
            case Cmd::IntHideTaunt: ghost.setInteractionHideTaunt(c.value != 0); break;
            case Cmd::IntKeepPill: ghost.setInteractionKeepPill(c.value != 0); break;
            case Cmd::IntMaxRange: ghost.setInteractionMaxRange(static_cast<float>(std::clamp(c.value, 4, 30))); break;
            case Cmd::IntVehicleCtx: ghost.setInteractionVehicleContext(c.value != 0); break;
            case Cmd::IntCompanionOrders: ghost.setInteractionCompanionOrders(c.value != 0); break;
            case Cmd::IntCoupleActions: ghost.setInteractionCoupleActions(c.value != 0); break;
            case Cmd::IntGreetTest: ghost.sendInteractionGreet(); break;
            case Cmd::IntCompanionToggle: ghost.toggleCompanionHold(); break;
            case Cmd::MapUiEnabled: ghost.setMapUiEnabled(c.value != 0); break;
            case Cmd::MapUiIndepWp: ghost.setMapUiIndependentWaypoints(c.value != 0); break;
            case Cmd::MapUiPassengerAdopt: ghost.setMapUiPassengerAdopt(c.value != 0); break;
            case Cmd::MapUiClickableDots: ghost.setMapUiClickableDots(c.value != 0); break;
            case Cmd::MapUiFollowWp: ghost.setMapUiFollowPartnerWp(c.value != 0); break;
            case Cmd::MapUiHideHud: ghost.setMapUiHideHudOnMap(c.value != 0); break;
            case Cmd::MapUiMinimapPill: ghost.setMapUiMinimapPill(c.value != 0); break;
            case Cmd::MapUiHoverCard: ghost.setMapUiHoverCard(c.value != 0); break;
            case Cmd::MapUiPauseMapRe: ghost.setMapUiPauseMapRe(c.value != 0); break;
            case Cmd::MapUiDiagProbe: ghost.setMapUiDiagProbe(c.value != 0); break;
            case Cmd::MapUiFollowPartner: ghost.triggerMapUiFollowPartner(c.value != 0); break;
            case Cmd::MapUiAdoptPeerWp: ghost.triggerMapUiAdoptPeerWp(c.value != 0); break;
            case Cmd::MapUiStopFollow: ghost.stopMapUiFollow(c.value != 0); break;
            case Cmd::PhoneTradeEnabled: ghost.setPhoneTradeEnabled(c.value != 0); break;
            case Cmd::PhoneTradeNativeTiles: ghost.setPhoneTradeNativeTiles(c.value != 0); break;
            case Cmd::PhoneTradeBuckMePrompt: ghost.setPhoneTradeBuckMePrompt(c.value != 0); break;
            case Cmd::PhoneTradeLuzMenuTile: ghost.setPhoneTradeLuzMenuTile(c.value != 0); break;
            case Cmd::PhoneTradeMaxDist: ghost.setPhoneTradeMaxDist(static_cast<float>(c.value)); break;
            case Cmd::PhoneTradeEscrowTimeout: ghost.setPhoneTradeEscrowTimeout(static_cast<uint32_t>(c.value)); break;
            case Cmd::PhoneTradeMaxCash: ghost.setPhoneTradeMaxCash(static_cast<uint32_t>(c.value)); break;
            case Cmd::PhoneTradeZeroBankFallback: ghost.setPhoneTradeZeroBankFallback(c.value != 0); break;
            case Cmd::PhoneTradeOpenApp: ghost.openPhoneTradeApp(static_cast<uint8_t>(std::clamp(c.value, 0, 2))); break;
            case Cmd::PhoneTradeCloseApp: ghost.closePhoneTradeApp(); break;
            case Cmd::PhoneTradeSetTab: ghost.setPhoneTradeTab(static_cast<uint8_t>(std::clamp(c.value, 0, 2))); break;
            case Cmd::PhoneTradeToggleLuzMenu: ghost.togglePhoneLuzMenu(); break;
            case Cmd::PhoneTradeSendBuckMe:
                ghost.phoneTradeSendCash(true, static_cast<uint32_t>(std::max(0, c.value)), c.text);
                break;
            case Cmd::PhoneTradeSendPocket:
                ghost.phoneTradeSendCash(false, static_cast<uint32_t>(std::max(0, c.value)), c.text);
                break;
            case Cmd::PhoneTradeSendWeapon: {
                const uint32_t h = static_cast<uint32_t>(std::strtoull(c.text.c_str(), nullptr, 10));
                if (h != 0) ghost.phoneTradeSendWeapon(h);
                break;
            }
            case Cmd::PhoneTradeSendAmmo: {
                const uint32_t h = static_cast<uint32_t>(std::strtoull(c.text.c_str(), nullptr, 10));
                if (h != 0 && c.value > 0) ghost.phoneTradeSendAmmo(h, static_cast<uint16_t>(c.value));
                break;
            }
            case Cmd::PhoneTradeAcceptOffer: {
                const uint64_t txId = std::strtoull(c.text.c_str(), nullptr, 10);
                if (txId != 0) ghost.phoneTradeAcceptOffer(txId);
                break;
            }
            case Cmd::PhoneTradeDeclineOffer: {
                const uint64_t txId = std::strtoull(c.text.c_str(), nullptr, 10);
                if (txId != 0) ghost.phoneTradeDeclineOffer(txId);
                break;
            }
            case Cmd::PhoneTradeCancelOutgoing: {
                const uint64_t txId = std::strtoull(c.text.c_str(), nullptr, 10);
                if (txId != 0) ghost.phoneTradeCancelOutgoing(txId);
                break;
            }
            case Cmd::Name: ghost.setName(c.text); break;
            case Cmd::Port: ghost.setPort(static_cast<uint16_t>(c.value)); break;
            case Cmd::Panel:
                panel = c.value != 0;
                WritePrivateProfileStringW(L"hud", L"panel", panel ? L"1" : L"0", ini.c_str());
                break;
            case Cmd::Tags:
                tags = c.value != 0;
                WritePrivateProfileStringW(L"hud", L"tags", tags ? L"1" : L"0", ini.c_str());
                break;
            default: break;
            }
        }
        g_tickAt = GetTickCount64();
        g_bridge.lastFiberTickMs.store(g_tickAt.load(std::memory_order_relaxed), std::memory_order_release);
        {
            PauseMapProbeSnapshot ps{};
            MapHoverTarget ht = MapHoverTarget::None;
            if (g_bridge.readMapProbe(ps, ht)) ghost.setMapUiProbeTelemetry(ps, ht);
        }
        ghost.swapKey(g_swapHeld);
        ghost.downedKeys(g_reviveHeld, g_giveUpHeld);
        {
            const uint32_t ip = g_intPresses.exchange(0, std::memory_order_acq_rel);
            InteractionKeyState ik;
            ik.inputKind = g_inputKind.load(std::memory_order_relaxed) ? InputKind::Controller : InputKind::Keyboard;
            ik.swapHeld = g_swapHeld || g_intPadSwapHeld;
            ik.reviveHeld = g_reviveHeld;
            ik.greetPressed = (ip & kIntPressGreet) != 0;
            ik.givePressed = (ip & kIntPressGive) != 0;
            ik.pagePressed = (ip & kIntPressPage) != 0;
            ik.companionPressed = (ip & kIntPressCompanion) != 0;
            ik.altPressed = (ip & kIntPressAlt) != 0;
            ik.nativeSlot0Pressed = (ip & kIntPressNative0) != 0;
            ik.nativeSlot1Pressed = (ip & kIntPressNative1) != 0;
            const bool rmbHeld = !g_bridge.open && !g_bridge.chatOpen && ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0);
            ik.ltHeld = g_intLtHeld || rmbHeld;
            ghost.interactionKeys(ik, g_bridge.open, g_bridge.chatOpen);
        }
        if (ghost.status().swapNear) blockGameKey('T');  // beside the partner T is the swap's
        if (ghost.status().downed.peerNearRevivable) blockGameKey('E');  // S5.8: beside downed partner E revives
        ghost.tick();
        selfTest.tick(ghost);
        g_bridge.interactionActive.store(ghost.status().interactionFrame.visible, std::memory_order_release);
        g_bridge.interactionNativeMode.store(ghost.status().interactionFrame.nativeMenuReplaced, std::memory_order_release);
        {
            const auto& pt = ghost.status().phoneTrade;
            const bool appNow = pt.enabled && pt.appOpen;
            const bool buckNow = pt.enabled && !appNow && pt.buckMeActive && pt.buckMePrompt;
            const bool dockNow = pt.enabled && !appNow && !buckNow && pt.homeScreenActive && pt.tilesInjected;
            g_bridge.phoneAppOpen.store(appNow, std::memory_order_release);
            g_bridge.buckMePromptActive.store(buckNow, std::memory_order_release);
            g_bridge.phoneDockActive.store(dockNow, std::memory_order_release);
            g_bridge.phoneLuzMenuAvail.store(pt.luzMenuTile && pt.luzMenuAvailable, std::memory_order_release);
            g_bridge.phoneNativeFocusIdx.store(pt.focusedTileIdx, std::memory_order_release);
            if (!dockNow) g_bridge.phoneVirtualSlot.store(-1, std::memory_order_release);
            if (!g_bridge.open && !g_bridge.chatOpen) {
                if (appNow) {
                    blockGameInput(LH_BLOCK_KEYBOARD | LH_BLOCK_PAD_NAV | LH_BLOCK_MOUSE);
                } else if (dockNow || buckNow) {
                    blockGameKey('L');
                    if (dockNow) blockGameKey(VK_TAB);
                    if (dockNow && pt.luzMenuTile && pt.luzMenuAvailable) blockGameKey('M');
                    if (dockNow && g_bridge.phoneVirtualSlot.load(std::memory_order_acquire) >= 14) {
                        blockGameInput(LH_BLOCK_PAD_NAV);
                        blockGameKey(VK_RETURN);
                        blockGameKey(VK_SPACE);
                        blockGameKey(VK_ESCAPE);
                        blockGameKey(VK_BACK);
                        blockGameKey(VK_LEFT);
                        blockGameKey(VK_RIGHT);
                        blockGameKey(VK_UP);
                        blockGameKey(VK_DOWN);
                    } else if (dockNow && pt.focusedTileIdx >= 10 && pt.focusedTileIdx <= 13) {
                        if (pt.focusedTileIdx == 13) blockGameKey(VK_RIGHT);
                        else if (pt.focusedTileIdx == 10 || pt.focusedTileIdx == 11) blockGameKey(VK_DOWN);
                    }
                }
            }
        }
        g_tickAt = GetTickCount64();
        g_bridge.lastFiberTickMs.store(g_tickAt.load(std::memory_order_relaxed), std::memory_order_release);
        // S13.5 / S1.7: cold-start Discord pending-discord-join.txt takes priority over last-session resume once in world.
        if (!resumeTried) {
            if (!game::localFrame().meValid) inWorldSince = 0;
            else if (!inWorldSince) inWorldSince = GetTickCount64();
            else if (GetTickCount64() - inWorldSince > 3000) {
                resumeTried = true;
                std::string pendingDiscordCode;
                if (DiscordRpc::consumePendingJoinFile(home + L"\\LuzLink", pendingDiscordCode)) {
                    logLine("LuzLink: S13.5 cold-start pending-discord-join.txt -> auto-joining host");
                    notify(uiGerman ? "Discord-Kaltstart: Verbinde automatisch mit Koop-Einladung..."
                                    : "Discord cold-start: auto-joining co-op invite...",
                           1, true);
                    ghost.requestJoin(pendingDiscordCode);
                    if (ghost.status().preflight.gateOpen && !g_bridge.open && g_card) g_card->toggle();
                } else {
                    ghost.resume();
                }
            }
        }

        // The card: keys and the pad stay away from the game. LuzHook hands the pad's buttons to onKey as VK_GAMEPAD_*.
        const bool open = g_bridge.open;
        // S10.5: the chat line has the keyboard, and a moment longer, so Enter or Esc do not reach the game.
        static uint64_t chatAt = 0;
        if (g_bridge.chatOpen) chatAt = GetTickCount64();
        if (!open && chatAt && GetTickCount64() - chatAt < 400) blockGameInput(LH_BLOCK_KEYBOARD);
        bool addrsUpdated = false;
        if (open) {
            blockGameInput(LH_BLOCK_KEYBOARD | LH_BLOCK_PAD_NAV);
            if (!addrsAt || GetTickCount() - addrsAt > 5000) {
                addrs = localAddresses();
                addrsAt = GetTickCount();
                addrsUpdated = true;
            }
        }

        ghost.listenLan(open);  // S1.10: hosts on the LAN, for the open card
        const Ghost::Status& s = ghost.status();
        auto vp = std::make_shared<View>();
        View& v = *vp;

        // Throttle slow View fields (meet, addresses) to 4 Hz or change events instead of rebuilding at 60+ Hz.
        static uint32_t nextMeetAt = 0;
        static MeetInfo cachedMeet;
        static bool prevOpen = false, prevSession = false, prevGuest = false;
        static int prevLinkState = -1;
        static uint16_t prevListenPort = 0, prevCfgPort = 0;
        static std::vector<View::Address> cachedAddrs;
        const uint32_t frameNowMs = game::nowMs();
        const bool curSession = (s.source == Ghost::Source::Net);
        const int curLinkState = static_cast<int>(s.link);
        const uint16_t curDisplayPort = (curSession && !s.guest) ? s.port : ghost.port();
        const bool meetVisible = open || (curSession && s.link != Link::State::Connected);
        if (meetVisible && (!nextMeetAt || luzlink::timeDiff(frameNowMs, nextMeetAt) >= 0 || open != prevOpen ||
                            curSession != prevSession || curLinkState != prevLinkState)) {
            nextMeetAt = frameNowMs + 250;
            cachedMeet = ghost.meetInfo();
            for (auto& h : cachedMeet.lan) h.lead = leadOf(h.model);
        } else if (!meetVisible) {
            nextMeetAt = 0;
        }
        if (open && (addrsUpdated || open != prevOpen || curSession != prevSession || s.guest != prevGuest ||
                     s.port != prevListenPort || ghost.port() != prevCfgPort)) {
            cachedAddrs.clear();
            for (const auto& ad : addrs)
                cachedAddrs.push_back({ad.ip + ":" + std::to_string(curDisplayPort), ad.kind});
        }
        prevOpen = open;
        prevSession = curSession;
        prevGuest = s.guest;
        prevLinkState = curLinkState;
        prevListenPort = s.port;
        prevCfgPort = ghost.port();

        if (meetVisible) v.meet = cachedMeet;
        v.path = s.path;
        v.verified = s.verified;
        {
            const NetOptions o = ghost.netOptions();
            v.netLan = o.lan, v.netUpnp = o.upnp, v.netIpv6 = o.ipv6;
        }
        v.session = curSession;
        v.guest = s.guest;
        v.flying = s.flying;
        v.state = curLinkState;
        v.refusal = static_cast<int>(s.refusal);
        v.why = s.why;
        v.peerAddr = s.peerAddr;
        v.peerName = s.peerName;
        v.peerLead = leadOf(s.peerModel);
        v.lastJoined = ghost.lastJoined();
        v.roomCode = ghost.roomCode();  // S1.11
        v.roomFriend = ghost.roomFriend();
        v.roomSeeking = ghost.roomSeeking();
        v.friendsOn = ghost.friendsOn();
        v.friendsOnline = ghost.friendsOnline();
        if (open) {
            v.nowUnix = _time64(nullptr);
            for (const auto& f : ghost.friendList())
                v.friends.push_back({f.id, f.name, leadOf(f.model), f.lastPlayed, f.youHost, static_cast<int>(f.status),
                                     f.requestIn, f.requestOut, f.requestInHosting});
        }
        v.message = s.message;
        v.messageAge = frameNowMs - s.messageAt;
        v.port = ghost.port();
        v.listenPort = s.port;
        v.name = ghost.name();
        v.addresses = cachedAddrs;
        v.encrypted = s.encrypted;
        v.code = s.code;
        v.rttMs = s.stats.rttMs;
        v.rttVarMs = s.stats.rttVarMs;
        v.loss = s.stats.loss;
        v.upBps = s.stats.upBps;
        v.downBps = s.stats.downBps;
        v.inFlight = s.stats.inFlight;
        v.queued = s.stats.queued;
        v.resent = s.stats.resent;
        v.eventsIn = s.stats.eventsIn;
        v.eventsOut = s.stats.eventsOut;
        v.packetsIn = s.netIn;
        v.packetsOut = s.netOut;
        v.rejected = s.stats.rejected;
        v.silentMs = s.silentMs;
        v.probing = s.probing;
        v.probeDone = s.probeDone;
        v.probeResult = s.probeResult;
        v.probeOk = s.probeOk;
        v.me = s.meInfo;
    v.peer = s.peerInfo;
    v.checks = s.checks;
    v.fit = s.fit;
    v.myRole = static_cast<int>(s.myLead);
    v.peerRole = static_cast<int>(s.peerLead);
    v.swapAsked = s.swapAsked;
    v.swapPeerAsked = s.swapPeerAsked;
    v.swapNear = s.swapNear;
    v.swapHold = s.swapHold;
    v.swapLeftMs = s.swapLeftMs;
    v.bodyPhase = static_cast<int>(s.body.phase);
    v.bodyOriginalLead = static_cast<int>(s.body.originalLead);
    v.bodyTransformed = s.body.transformed;
    v.bodyBackedUp = s.body.backedUp;
    v.bodyBackupOk = s.body.backupOk;
    v.bodyBlocked = static_cast<int>(s.body.blocked);
    v.bodyWeaponsQueued = static_cast<uint32_t>(s.body.weaponsQueued);
    v.bodyWeaponsTotal = static_cast<uint32_t>(s.body.weaponsTotal);
    v.peerPaused = s.peerPaused;
    v.sendHz = s.sendHz;
    v.paceScale = s.paceScale;
    v.congested = s.congested;
    v.slowdowns = s.slowdowns;
    v.stateBps = s.stats.stateBps;
    v.statesHeld = s.stats.statesHeld;
    v.upload = ghost.upload();
    v.diagSec = s.diagSec;
    v.diagHaveSec = s.diagHaveSec;
    v.sync = s.sync;
    v.perfStats = s.perfStats;
    v.netLogOn = s.netLogOn;
    v.netLogFile = s.netLogFile;
    v.simLine = s.simLine;
    v.myVitals = s.myVitals;
    v.myVitalsValid = s.myVitalsValid;
    v.peerVitals = s.peerVitals;
    v.peerVitalsValid = s.peerVitalsValid;
    v.peerVitalsDetailed = s.peerVitalsDetailed;
    v.peerDamagedAgeMs = s.peerDamagedAgeMs;
    v.appearEnabled = s.appearance.enabled;
    v.appearSurface = s.appearance.syncSurface;
    v.appearSdkBridge = s.appearance.usingSdkBridge;
    v.appearHaveLocal = s.appearance.haveLocal;
    v.appearHavePeer = s.appearance.havePeer;
    v.appearLastOk = s.appearance.lastOutfitOk;
    v.appearMismatch = s.appearance.modelMismatch;
    v.appearLocal = s.appearance.local;
    v.appearPeer = s.appearance.peer;
    v.appearSent = s.appearance.sentCount;
    v.appearRecv = s.appearance.recvCount;
    v.appearApplied = s.appearance.outfitsApplied;
    v.appearFailed = s.appearance.outfitsFailed;
    v.appearSurfApplied = s.appearance.surfacesApplied;
    v.appearMethod = s.appearance.lastMethod;
    v.entEnabled = s.entities.config.enabled;
    v.entMissions = s.entities.config.missions;
    v.entPedHandoff = s.entities.config.pedHandoff;
    v.entAppearance = s.entities.config.appearance;
    v.entSdkBridge = s.entities.usingSdkBridge;
    v.entStats = s.entities.stats;
    v.popEnabled = s.entities.popConfig.enabled;
    v.popSuppressGuest = s.entities.popConfig.suppressGuest;
    v.popMaxAmbient = s.entities.popConfig.maxAmbient;
    v.popEnterDist = s.entities.popConfig.enterDist;
    v.popLeaveDist = s.entities.popConfig.leaveDist;
    v.popStats = s.entities.popStats;
    v.wantedMode = s.wanted.config.mode;
    v.wantedRadiusM = s.wanted.config.radiusM;
    v.wantedStats = s.wanted.stats;
    v.wantedIncidentSuppressed = s.wanted.incidentSuppressed;
    v.worldDoorsEnabled = s.worldProps.config.doorsEnabled;
    v.worldPickupsEnabled = s.worldProps.config.pickupsEnabled;
    v.worldObjectsEnabled = s.worldProps.config.objectsEnabled;
    v.worldWatchedDoors = s.worldProps.watchedDoors;
    v.worldDeferredDoors = s.worldProps.pendingDoorApplies;
    v.worldPropStats = s.worldProps.stats;
    v.explEnabled = s.explosions.config.enabled;
    v.explAllowDamage = s.explosions.config.allowRemoteDamage;
    v.explSyncFires = s.explosions.config.syncFires;
    v.explStats = s.explosions.stats;
    v.gunAim = s.gunplay.config.aim;
    v.gunArmIk = s.gunplay.config.armIk;
    v.gunThrows = s.gunplay.config.throwables;
    v.gunMode = s.puppetAim;
    v.gunStats = s.gunplay.stats;
    v.gunTracked = s.gunplay.tracked;
    v.gunRemote = s.gunplay.remote;
    v.combatDamageEnabled = s.damage.config.damageEnabled;
    v.combatFriendlyFire = s.damage.config.friendlyFire;
    v.combatEffectiveFF = s.damage.effectiveFriendlyFire;
    v.combatMeleeSync = s.damage.config.meleeSync;
    v.combatPeerInMelee = s.damage.peerInMelee;
    v.combatStats = s.damage.stats;
    v.downedEnabled = s.downed.config.enabled;
    v.downedNoWheelSlowmo = s.downed.config.noWheelSlowmo;
    v.downedReloadSync = s.downed.config.reloadSync;
    v.downedLocalPhase = s.downed.localPhase;
    v.downedPeerPhase = s.downed.peerPhase;
    v.downedLocalBleedMs = s.downed.localBleedoutLeftMs;
    v.downedPeerBleedMs = s.downed.peerBleedoutLeftMs;
    v.downedGiveUpHold = s.downed.localGiveUpProgress;
    v.downedReviveHold = s.downed.localReviveProgress;
    v.downedPeerNear = s.downed.peerNearRevivable;
    v.downedRevivingPeer = s.downed.localRevivingPeer;
    v.downedStats = s.downed.stats;
    v.worldStateEnabled = s.worldState.config.enabled;
    v.worldStateStats = s.worldState.stats;
    v.streamEnabled = s.streaming.config.enabled;
    v.streamFarBlip = s.streaming.config.farBlip;
    v.streamBlipActive = s.streaming.farBlipActive;
    v.streamShowDistM = s.streaming.config.showDistM;
    v.streamHideDistM = s.streaming.config.hideDistM;
    v.streamStats = s.streaming.stats;
    v.vehRedirect = s.vehicles.config.passengerRedirect;
    v.vehAutoTakeover = s.vehicles.config.autoTakeover;
    v.vehAutoSwap = s.vehicles.config.autoAcceptSwap;
    v.vehDriveby = s.vehicles.config.drivebySync;
    v.vehInSharedCar = s.vehicles.inSharedCar;
    v.vehSameVehicle = s.vehicles.sameVehicle;
    v.vehCanSwapDriver = s.vehicles.canSwapDriver;
    v.vehSharedId = s.vehicles.sharedVehId;
    v.vehLocalSeat = s.vehicles.localSeat;
    v.vehPeerSeat = s.vehicles.peerSeat;
    v.vehSwapPhase = s.vehicles.swapPhase;
    v.vehStats = s.vehicles.stats;
    v.vehDamage = s.vehDetail.config.damage;
    v.vehRemoteDamage = s.vehDetail.config.remoteDamage;
    v.vehLightsHorn = s.vehDetail.config.lightsAndHorn;
    v.vehTypeProfiles = s.vehDetail.config.typeProfiles;
    v.vehLiveAppearance = s.vehDetail.config.liveAppearance;
    v.vehDetailStats = s.vehDetail.stats;
    v.vehPersonalEnabled = s.vehOwner.config.personalEnabled;
    v.vehBringOnJoin = s.vehOwner.config.bringOnJoin;
    v.vehCarjackSync = s.vehOwner.config.carjackSync;
    v.vehHasSavedPersonal = s.vehOwner.hasSavedPersonal;
    v.vehSavedModCount = static_cast<uint32_t>(s.vehOwner.savedModCount);
    v.vehLocalPersonalId = s.vehOwner.localPersonalId;
    v.vehLocalAccess = s.vehOwner.localAccess;
    v.vehPeerPersonalId = s.vehOwner.peerPersonalId;
    v.vehPeerAccess = s.vehOwner.peerAccess;
    v.vehOwnerStats = s.vehOwner.stats;
    v.robEnabled = s.robbery.config.enabled;
    v.robHostages = s.robbery.config.hostages;
    v.robSplitMode = s.robbery.config.splitMode;
    v.robHideoutEscape = s.robbery.config.hideoutEscape;
    v.robCashSdk = s.robbery.cashSdkAvailable;
    v.robPendingCash = s.robbery.pendingCashDelta;
    v.robStats = s.robbery.stats;
    v.econEnabled = s.economy.config.enabled;
    v.econGuestProfile = s.economy.config.guestProfile;
    v.econCashTransfers = s.economy.config.cashTransfers;
    v.econStarterCash = s.economy.config.starterCash;
    v.econProperties = s.economy.config.propertiesEnabled;
    v.econPropertyAccess = s.economy.config.propertyAccess;
    v.econInventory = s.economy.config.inventoryEnabled;
    v.econCashSdk = s.economy.cashSdkAvailable;
    v.econGuestProfileLoaded = s.economy.guestProfileLoaded;
    v.econSpCashBackedUp = s.economy.spCashBackedUp;
    v.econSpBackupCash = s.economy.spBackupCash;
    v.econPendingCash = s.economy.pendingCashDelta;
    v.econPendingInvite = s.economy.pendingInvite;
    v.econStats = s.economy.stats;
    v.shopShops = s.shops.config.shopsEnabled;
    v.shopWeaponMods = s.shops.config.weaponModsEnabled;
    v.shopWorkshops = s.shops.config.workshopsEnabled;
    v.shopSafehouses = s.shops.config.safehousesEnabled;
    v.shopRealCash = s.shops.config.realCash;
    v.shopCashSdk = s.shops.cashSdkAvailable;
    v.shopGarageSlot = s.shops.activeGarageSlot;
    v.shopGarageOccupied = s.shops.garageOccupied;
    v.shopGarageLabels = s.shops.garageLabels;
    v.shopStats = s.shops.stats;
    {
        const auto& cm = s.comms;
        v.commsChat = cm.config.chat;
        v.commsBlip = cm.config.blip;
        v.commsColour = cm.config.colour;
        v.hudPartner = cm.config.hud;
        v.commsPings = cm.config.pings;
        v.commsPingSound = cm.config.pingSound;
        v.hudEdgeArrows = cm.config.edgeArrows;
        v.commsWaypoint = static_cast<int>(cm.config.waypoint);
        v.chatKey = cm.config.chatKey;
        v.pingKey = cm.config.pingKey;
        const uint32_t now = game::nowMs();
        for (const auto& line : cm.chat) v.chat.push_back({line.mine, line.name, line.text, now - line.atMs});
        v.commsStats = cm.stats;
        v.commsBlipMode = static_cast<int>(cm.blip);
        v.commsEntityFailed = cm.entityFailed;
        v.commsMarker = cm.markerShown;
        v.commsPeerWaypoint = cm.peerWaypoint;
        v.commsWaypointM = cm.waypointDistanceM;
        v.partnerDistanceM = cm.distanceM;
        v.partnerBearing = cm.bearing;
        v.partnerInVehicle = cm.inVehicle;
        v.partnerFar = cm.farAway;
        auto projectPing = [&](const game::ResolvedPing& src) {
            View::PingHudEntry out{};
            if (!src.active || !cm.config.pings) return out;
            out.active = true;
            out.mine = src.mine;
            out.kind = src.kind;
            out.targetNetId = src.targetNetId;
            out.distanceM = src.distanceM;
            out.ageMs = src.ageMs;
            out.ttlMs = src.ttlMs;
            out.sender = src.sender;
            float sx = 0.5f, sy = 0.5f;
            out.onScreen = toScreen(src.worldPos, sx, sy);
            out.screenX = sx;
            out.screenY = sy;
            out.worldPos = src.worldPos;
            out.edge = computeEdgeArrow(out.onScreen, sx, sy, src.bearing);
            return out;
        };
        v.localPing = projectPing(cm.localPing);
        v.peerPing = projectPing(cm.peerPing);
        g_bridge.chatKey = static_cast<uint32_t>(cm.config.chatKey);
        g_bridge.chatReady = v.session && v.state == 2 && cm.config.chat;
        g_bridge.pingKey = static_cast<uint32_t>(cm.config.pingKey);
        g_bridge.pingReady = v.session && v.state == 2 && cm.config.pings;
    }
    v.myPose = s.myPose;
    v.peerPose = s.peerPose;
    v.story = s.story;
    v.storyGeneration = s.storyGeneration;
    v.missionEnabled = s.mission.config.enabled;
    v.missionSuppressGuest = s.mission.config.suppressGuestMissions;
    v.missionInviteOnStart = s.mission.config.inviteOnStart;
    v.missionCutsceneRelease = s.mission.config.releasePuppetCutscene;
    v.missionSaveSync = s.mission.config.saveSync;
    v.missionFarEntities = s.mission.config.farMissionEntities;
    v.storyWheelGuard = s.mission.config.wheelGuard;
    v.storySwitchMode = s.mission.config.switchMode;
    v.missionGuestSuppressedApplied = s.mission.guestFlagApplied;
    v.missionFlowSdk = s.mission.flowSdkAvailable;
    v.missionInvite = s.mission.pendingInvite;
    v.missionObjective = s.mission.objective;
    v.missionStats = s.mission.stats;
    v.dlgEnabled = s.dialogue.config.enabled;
    v.dlgSubtitles = s.dialogue.config.subtitles;
    v.dlgPhoneCalls = s.dialogue.config.phoneCalls;
    v.dlgSpeechReplay = s.dialogue.config.speechReplay;
    v.dlgSubtitle = s.dialogue.subtitle;
    v.dlgPeerPhone = s.dialogue.peerPhone;
    v.dlgLocalPhoneMode = s.dialogue.localPhoneMode;
    v.dlgSpeechReplayed = s.dialogue.speechReplayed;
    v.dlgSpeechSilent = s.dialogue.speechSilent;
    v.dlgStats = s.dialogue.stats;
    v.storyCoopCfg = s.storyCoop.config;
    v.storyCoopStats = s.storyCoop.stats;
    v.storyCoopCurtain = s.storyCoop.curtainActive;
    v.storyCoopSpecCam = s.storyCoop.spectatorCamCreated;
    v.storyCoopLockedFiles = s.storyCoop.lockedFileCount;
    v.presenceCfg = s.presence.config;
    v.presenceStats = s.presence.stats;
    v.presenceInvite = s.presence.pendingInvite;
    v.presencePinnedInterior = s.presence.pinnedLocalInterior;
    v.presencePinnedReady = s.presence.pinnedInteriorReady;
    v.presenceSelectedAct = s.presence.selectedActivity;
    v.presCfg = s.presentation.config;
    v.presStats = s.presentation.stats;
    v.presOverlay = s.presentation.overlay;
    v.presTraceActive = s.presentation.postFxTrace.active;
    v.presTraceCalls = s.presentation.postFxTrace.totalCalls;
    v.presTraceLastHash = s.presentation.postFxTrace.lastHash;
    v.presTraceLastLayer = s.presentation.postFxTrace.lastLayer;
    v.presTraceSwitchHash = s.presentation.postFxTrace.switchHash;
    v.presTraceSwitchLayer = s.presentation.postFxTrace.switchLayer;
    v.presTraceSwitchCalls = s.presentation.postFxTrace.switchCalls;
    v.lookEnabled = s.lookEnabled;
    v.lookStats = s.lookStats;
    v.speechEnabled = s.speechEnabled;
    v.speechStats = s.speechStats;
    v.storyCoopSaveActivated = s.storyCoop.coopSaveActivated;
    v.storyCoopActivatedSlot = s.storyCoop.activatedSlotName;
    v.switchSoloBlocked = s.switchSoloBlocked;
    v.resyncStats = s.resyncStats;
    v.preflight = s.preflight;
    v.peerCoopFlags = s.peerCoopFlags;
    {
        const auto dState = g_discord.state();
        v.discordCfg = dState.cfg;
        v.discordStats = dState.stats;
        v.discordJoinRequests = dState.pendingRequests;
    }
    v.intCfg = s.interactionCfg;
    v.intFrame = s.interactionFrame;
    v.intStats = s.interactionStats;
    v.mapUiCfg = s.mapUiCfg;
    v.mapUiHud = s.mapUiHud;
    v.mapUiStats = s.mapUiStats;
    v.phoneTrade = s.phoneTrade;
    v.myHandsUp = s.myHandsUp;
    v.resume = ghost.resumeOn();
    v.panel = panel;
        v.tags = tags;
        if (s.source == Ghost::Source::Live) v.ghost = "ghost: " + std::string(s.puppetName ? s.puppetName : "") + " follows you";
        else if (s.source == Ghost::Source::File) v.ghost = "playing a recording";
        if (s.puppetAlive && s.source == Ghost::Source::Net && !s.flying &&
            s.streaming.stats.zone == StreamZone::Near) {
            const auto& lf = game::localFrame();
            const Vec3 mine = lf.meValid ? lf.myPos : s.puppetPos;
            v.tagLiveActive = true;
            v.tagEntityPtr = s.puppetEntityPtr;
            v.tagWorldRoot = s.puppetPos;
            v.tagHeadDz = s.puppetHeadDz;
            v.localWorldPos = mine;
            v.tagMetres = length(s.puppetPos - mine);
            float x, y;
            if (toScreen(s.puppetPos + Vec3{0, 0, s.puppetHeadDz}, x, y)) {
                v.tagShown = true;
                v.tagX = x;
                v.tagY = y;
            }
        }
        // S10.8*: compute off-screen partner edge compass arrow from existing tagShown + partnerBearing (zero extra natives!).
        if (v.session && v.state == 2 && !s.flying && v.hudEdgeArrows && v.partnerDistanceM >= 0.f) {
            v.partnerEdge = computeEdgeArrow(v.tagShown, v.tagX, v.tagY, v.partnerBearing);
        }
        g_bridge.publish(std::move(vp));
        WAIT(0);
    }
}

// A fault inside LuzLink's script: where, as an offset into this module (build/Release/LuzLink.map names it), so a
// crash on start is found from the log alone (2026-12-13, 01:25: "faulted (0xC0000005)" and no more).
int noteFault(EXCEPTION_POINTERS* e) {
    const auto at = reinterpret_cast<uintptr_t>(e->ExceptionRecord->ExceptionAddress);
    HMODULE in = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(at), &in);
    wchar_t name[MAX_PATH] = L"?";
    if (in) GetModuleFileNameW(in, name, MAX_PATH);
    char b[512];
    std::snprintf(b, sizeof b, "LuzLink: FAULT 0x%08lX at %ls+0x%llX (LuzLink+0x%llX)%s", e->ExceptionRecord->ExceptionCode,
                  wcsrchr(name, L'\\') ? wcsrchr(name, L'\\') + 1 : name,
                  static_cast<unsigned long long>(at - reinterpret_cast<uintptr_t>(in)),
                  static_cast<unsigned long long>(at - reinterpret_cast<uintptr_t>(g_module)),
                  e->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && e->ExceptionRecord->NumberParameters >= 2
                      ? (e->ExceptionRecord->ExceptionInformation[0] ? " writing" : " reading")
                      : "");
    logLine(b);
    return EXCEPTION_EXECUTE_HANDLER;
}

// The script: a fault is logged and LuzLink then idles (its threads told to end), so a reload still unloads it
// instead of hanging on threads that never heard the end (01:26: the game stopped responding).
void scriptMain() {
    __try {
        scriptBody();
    } __except (noteFault(GetExceptionInformation())) {
    }
    g_ghost.store(nullptr, std::memory_order_release);  // half-done: nobody touches it any more
    luzlink::game::PresentationController::stopAudio();
    shutdownPlugin(false);
    for (;;) WAIT(0);
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = module;
        DisableThreadLibraryCalls(module);
        g_beatStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        g_netWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        g_card = std::make_unique<luzlink::Card>(homePath(), &g_bridge);
        g_fls = FlsAlloc(onScriptGone);
        scriptRegister(module, scriptMain);
        keyboardHandlerRegister(onKey);
    } else if (reason == DLL_PROCESS_DETACH) {
        if (!reserved) luzlink::GxtTextHook::shutdown();
        shutdownPlugin(reserved != nullptr);
        scriptUnregister(module);
        if (g_fls != FLS_OUT_OF_INDEXES) FlsFree(g_fls);
        if (!reserved) {
            if (g_beatStopEvent) {
                CloseHandle(g_beatStopEvent);
                g_beatStopEvent = nullptr;
            }
            if (g_netWakeEvent) {
                CloseHandle(g_netWakeEvent);
                g_netWakeEvent = nullptr;
            }
            g_card.reset();
        } else {
            (void)g_card.release();  // the process ends: leave the GPU objects to it
        }
    }
    return TRUE;
}
