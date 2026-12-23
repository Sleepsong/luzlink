#include "appearance.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "game.h"
#include "safe_ecs.h"

namespace luzlink::game {

namespace {

// Verified GTA VI 1.0.2.1 native IDs (docs/research/aussehen.md).
constexpr uint64_t kGetEquippedOutfitForPed = 0xC876053467457493ull;
constexpr uint64_t kGetEntityAppearanceHash = 0x191D55E268D66BAEull;
constexpr uint64_t kGetActivePerscharOutfitHash = 0x191BF9A5317725A0ull;  // read-only diagnostic/fallback
constexpr uint64_t kGetEquippedItemKitDataForPed = 0x21657BA953693A3Bull;
constexpr uint64_t kRequestOutfitCollection = 0xF3C87E2F9F2FF6B1ull;
constexpr uint64_t kInsertOutfitCollectionItem = 0x702229C7017811F7ull;
constexpr uint64_t kForceApplyOutfitFromCollection = 0x445E49C55E96BD9Eull;
constexpr uint64_t kFetchOutfitCollectionKitsAsync = 0x7CB2C44217AD78A0ull;
constexpr uint64_t kAddInventoryItemToPed = 0xCB938A84ADA7AA53ull;
constexpr uint64_t kHasOutfitRequestLoaded = 0xFCB8DFE9665755DBull;
constexpr uint64_t kReleaseOutfitRequest = 0x73D9CF64D8561193ull;
constexpr uint64_t kReleaseOutfitCollection = 0x8D7FC24751107432ull;
constexpr uint64_t kRequestOutfitPreload = 0xF2713A2FA9ED06ECull;
constexpr uint64_t kSetPresetOutfitForPed = 0x047A20AA90AD25A6ull;

// Surface natives (all plain scalar).
constexpr uint64_t kGetPedDirtLevel = 0xE9FD50E9639E69CCull;
constexpr uint64_t kSetOutfitDirtLevel = 0x93CA7214A2F6FBF2ull;
constexpr uint64_t kClearPedEnvDirt = 0x597BAD5A9A7A26AAull;

constexpr uint64_t kGetPedWetnessLevel = 0x0D0B08D30A857C71ull;
constexpr uint64_t kGetPedWetnessAmount = 0x4C68AA237855126Aull;
constexpr uint64_t kSetPedWetnessAmount = 0x8F175D3406300A44ull;
constexpr uint64_t kSetOutfitWetnessLevel = 0xF035151831499B64ull;
constexpr uint64_t kSetPedHairWetness = 0x10128FD6A87EE4A5ull;
constexpr uint64_t kSetPedWetnessHeight = 0x2DA8E55FBB349BB8ull;
constexpr uint64_t kClearPedWetness = 0x255BC181638DF889ull;

constexpr uint64_t kGetPedSweat = 0x3EBFABE9D5A7677Eull;
constexpr uint64_t kSetPedSweat = 0xA69C82E0D84FBFA0ull;
constexpr uint64_t kClearPedSweat = 0xEBD9415696ACCF5Cull;

constexpr uint64_t kGetPedDamageCleanliness = 0x0174F4B57710012Aull;
constexpr uint64_t kSetPedDamageCleanliness = 0xFE57F85A8AD78DFEull;
constexpr uint64_t kApplyPedBloodDamageByZone = 0x4D5D9DF525455468ull;
constexpr uint64_t kClearPedBloodDamage = 0x5A5BA7E8701DD98Aull;

using GetKitsFn = int (*)(Ped, LhOutfitKit*, int);
using ApplyKitsFn = BOOL (*)(Ped, uint32_t, const LhOutfitKit*, int, int);
using PollOutfitsFn = void (*)();

struct BridgeFns {
    bool resolved = false;
    GetKitsFn getKits = nullptr;
    ApplyKitsFn applyKits = nullptr;
    PollOutfitsFn pollOutfits = nullptr;
};

BridgeFns& bridge() {
    static BridgeFns b;
    if (!b.resolved) {
        b.resolved = true;
        if (HMODULE h = GetModuleHandleW(L"LuzHook.dll")) {
            b.getKits = reinterpret_cast<GetKitsFn>(GetProcAddress(h, "getPedOutfitKits"));
            b.applyKits = reinterpret_cast<ApplyKitsFn>(GetProcAddress(h, "applyPedOutfitKits"));
            b.pollOutfits = reinterpret_cast<PollOutfitsFn>(GetProcAddress(h, "pollPendingOutfits"));
        }
    }
    return b;
}

// Direct SEH-protected fallback when hot-reloading LuzLink.asi before LuzHook.dll has been restarted.
bool memReadable(uint64_t p, size_t n) { return ecs::readableRange(p, n); }

bool memRead(uint64_t p, void* out, size_t n) {
    if (!memReadable(p, n)) return false;
    __try {
        std::memcpy(out, reinterpret_cast<const void*>(p), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

int fallbackGetPedOutfitKits(Ped ped, LhOutfitKit* out, int cap) {
    if (!ecs::canUsePedKitData(ped) || !nativeExists(kGetEquippedItemKitDataForPed)) return -1;
    const uint64_t arr = MISC::_GET_EQUIPPED_ITEM_KIT_DATA_FOR_PED(ped);
    if (!arr) return 0;
    uint8_t hdr[0x28] = {};
    if (!memRead(arr, hdr, sizeof(hdr))) return -1;
    uint32_t count = 0, stride = 0;
    std::memcpy(&count, hdr + 0x08, 4);
    std::memcpy(&stride, hdr + 0x10, 4);
    const uint8_t arrFlags = hdr[0x14];
    if (count == 0) return 0;
    if (count > 512 || stride < 8 || stride > 64 || (arrFlags & 1u) != 0) return -1;
    const uint32_t toRead = (out && cap > 0) ? std::min<uint32_t>(count, static_cast<uint32_t>(cap)) : 0u;
    if (toRead == 0) return static_cast<int>(count);
    const size_t copyBytes = std::min<size_t>(stride, sizeof(LhOutfitKit));
    // Single bulk SEH copy (zero VirtualQuery, zero per-element __try overhead).
    std::vector<uint8_t> bulk(static_cast<size_t>(toRead) * stride);
    if (memRead(arr + 0x28ull, bulk.data(), bulk.size())) {
        for (uint32_t i = 0; i < toRead; ++i) {
            LhOutfitKit k{};
            std::memcpy(&k, bulk.data() + static_cast<size_t>(i) * stride, copyBytes);
            out[i] = k;
        }
        return static_cast<int>(count);
    }
    for (uint32_t i = 0; i < toRead; ++i) {
        uint8_t elem[64] = {};
        if (!memRead(arr + 0x28ull + static_cast<uint64_t>(i) * stride, elem, stride)) return static_cast<int>(i);
        LhOutfitKit k{};
        std::memcpy(&k, elem, copyBytes);
        out[i] = k;
    }
    return static_cast<int>(count);
}

struct FallbackPendingCol {
    bool active = false;
    Ped ped{};
    int32_t col = -1;
    uint64_t reqHandle = 0;
    uint64_t addHandle = 0;
    uint64_t createdMs = 0;
    uint64_t equippedAtMs = 0;
    bool equippedAfterLoad = false;
};

FallbackPendingCol g_fbPendingOutfits[16];

// Staged outfits: the clothes are put on once, after the game has loaded them, instead of at once and again after.
// The first way crashed the game (its allocator) on Proton and on Windows alike, a quarter of a second after a partner's
// clothes were put on. [appearance] staged=: 1 always (default), 0 never.
bool g_staged = true;
// [appearance] kits=1: the exact clothes, piece by piece. Off: the _ASYNC calls below get 0 as their task type, which is no
// valid one, and the game's allocator crashes within two seconds (seen on Proton and Windows). 0 only an outfit as a
// whole, which the two leads do not have: theirs reads 0.
bool g_kits = false;
// Written to the ini while clothes are being put on and taken out after. Still there at the start: the game went down in
// between, and the clothes stay off until the user sets kits_crashed=0.
std::wstring g_ini;
bool g_marked = false;
void markDressing(bool on) {
    if (on == g_marked || g_ini.empty()) return;
    g_marked = on;
    WritePrivateProfileStringW(L"appearance", L"dressing", on ? L"1" : L"0", g_ini.c_str());
}
int g_stagedLogs = 0;
constexpr uint64_t kStagedLoadMs = 10000;  // how long the clothes may take to load
constexpr uint64_t kStagedHoldMs = 1500;   // how long the collection is kept after they are put on

// Written before each step: after a crash the last line says which one it was.
void stagedLog(const char* what, int col, uint64_t value) {
    if (!g_staged || g_stagedLogs >= 80) return;
    ++g_stagedLogs;
    char b[160];
    std::snprintf(b, sizeof(b), "LuzLink: outfit (staged): %s, collection %d (0x%llX)", what, col,
                  static_cast<unsigned long long>(value));
    shareLog(b);
}

void fbReleaseSlot(FallbackPendingCol& s) {
    stagedLog(s.equippedAfterLoad ? "releasing" : "releasing, never put on", s.col, s.reqHandle);
    if (s.reqHandle != 0 && nativeExists(kReleaseOutfitRequest)) {
        MISC::_RELEASE_OUTFIT_REQUEST(s.reqHandle & 0xFFFFFFFFull, static_cast<int>((s.reqHandle >> 32) & 0xFFFFFFFFull));
    }
    if (s.addHandle != 0 && nativeExists(kReleaseOutfitRequest)) {
        MISC::_RELEASE_OUTFIT_REQUEST(s.addHandle & 0xFFFFFFFFull, static_cast<int>((s.addHandle >> 32) & 0xFFFFFFFFull));
    }
    if (static_cast<int16_t>(s.col) != -1 && nativeExists(kReleaseOutfitCollection)) {
        _UNNAMED::_RELEASE_OUTFIT_COLLECTION(s.col);
    }
    s = FallbackPendingCol{};
}

void fbPumpPendingOutfits(const Ped* releaseForPed) {
    const uint64_t now = GetTickCount64();
    const bool hasLoaded = nativeExists(kHasOutfitRequestLoaded);
    const bool hasAddInv = nativeExists(kAddInventoryItemToPed);
    for (FallbackPendingCol& s : g_fbPendingOutfits) {
        if (!s.active) continue;
        if (releaseForPed && s.ped.a == releaseForPed->a && s.ped.b == releaseForPed->b) {
            fbReleaseSlot(s);
            continue;
        }
        const uint64_t age = now >= s.createdMs ? (now - s.createdMs) : 0;
        if (!s.ped.valid() || !ENTITY::DOES_ENTITY_EXIST(s.ped) ||
            (g_staged ? !s.equippedAfterLoad && age >= kStagedLoadMs : age >= 2500)) {
            fbReleaseSlot(s);
            continue;
        }
        bool loaded = false;
        if (s.reqHandle != 0 && hasLoaded) {
            loaded = MISC::_HAS_OUTFIT_REQUEST_LOADED(s.reqHandle & 0xFFFFFFFFull,
                                                       static_cast<int>((s.reqHandle >> 32) & 0xFFFFFFFFull)) != 0;
        } else if (age >= 250) {
            loaded = true;
        }
        if (loaded && !s.equippedAfterLoad && hasAddInv) {
            s.equippedAfterLoad = true;
            s.equippedAtMs = now;
            stagedLog("loaded, putting it on", s.col, age);
            const uint64_t h = _UNNAMED::_ADD_INVENTORY_ITEM_TO_PED(s.ped, s.col, 0, 0);
            if (s.addHandle == 0) s.addHandle = h;
            stagedLog("put on", s.col, h);
        }
        if (s.equippedAfterLoad && age >= 1200 && now >= s.equippedAtMs + (g_staged ? kStagedHoldMs : 450)) fbReleaseSlot(s);
    }
    static uint64_t busyAt = 0;
    if (releaseForPed) busyAt = now;  // about to dress somebody
    if (std::any_of(std::begin(g_fbPendingOutfits), std::end(g_fbPendingOutfits), [](const auto& s) { return s.active; }))
        busyAt = now;
    else if (g_marked && now >= busyAt + 3000)
        markDressing(false);
}

BOOL fallbackApplyPedOutfitKits(Ped ped, uint32_t baseOutfitHash, const LhOutfitKit* kits, int count, int flags) {
    if (!ecs::canApplyOutfitCollection(ped) || count < 0 || (count > 0 && !kits)) return FALSE;
    if (baseOutfitHash == 0 && count == 0) return FALSE;
    if (!nativeExists(kRequestOutfitCollection) || !nativeExists(kInsertOutfitCollectionItem) ||
        !nativeExists(kForceApplyOutfitFromCollection) || !nativeExists(kReleaseOutfitCollection))
        return FALSE;

    markDressing(true);
    fbPumpPendingOutfits(&ped);

    if (baseOutfitHash != 0 && nativeExists(kRequestOutfitPreload)) {
        (void)MISC::_REQUEST_OUTFIT_PRELOAD(static_cast<int>(baseOutfitHash));
    }
    const int col = PLAYER::_REQUEST_OUTFIT_COLLECTION();
    if (static_cast<int16_t>(col) == -1) return FALSE;

    int inserted = 0;
    const int n = std::min<int>(count, static_cast<int>(kMaxOutfitKits));
    for (int i = 0; i < n; ++i) {
        if (kits[i].kit == 0) continue;
        const uint64_t packed = static_cast<uint64_t>(kits[i].kit) | (static_cast<uint64_t>(kits[i].variant) << 32);
        if (MISC::_INSERT_OUTFIT_COLLECTION_ITEM(col, packed)) {
            ++inserted;
        } else if (kits[i].variant != 0) {
            const uint64_t packedZero = static_cast<uint64_t>(kits[i].kit);
            if (MISC::_INSERT_OUTFIT_COLLECTION_ITEM(col, packedZero)) ++inserted;
        }
        if (kits[i].extra != 0 && kits[i].extra != kits[i].kit) {
            const uint64_t packedExtra = static_cast<uint64_t>(kits[i].extra);
            if (MISC::_INSERT_OUTFIT_COLLECTION_ITEM(col, packedExtra)) ++inserted;
        }
    }
    stagedLog("filled (pieces)", col, static_cast<uint64_t>(inserted));
    const BOOL filtered = MISC::_FORCE_APPLY_OUTFIT_FROM_COLLECTION_TO_PED(col, static_cast<uint64_t>(baseOutfitHash), ped, flags);

    BOOL applied = FALSE;
    uint64_t reqHandle = 0;
    uint64_t addHandle = 0;
    if ((filtered || inserted > 0) && nativeExists(kFetchOutfitCollectionKitsAsync) &&
        nativeExists(kAddInventoryItemToPed)) {
        stagedLog("loading", col, filtered ? 1 : 0);
        reqHandle = MISC::_FETCH_OUTFIT_COLLECTION_KITS_ASYNC(col, 0, 0);
        if (!g_staged) addHandle = _UNNAMED::_ADD_INVENTORY_ITEM_TO_PED(ped, col, 0, 0);
        applied = TRUE;
    }
    if (!applied && baseOutfitHash != 0) {
        if (nativeExists(kSetPresetOutfitForPed) && PED::_SET_PRESET_OUTFIT_FOR_PED(ped, static_cast<int>(baseOutfitHash))) {
            applied = TRUE;
        }
    }
    if (applied) {
        FallbackPendingCol* dst = nullptr;
        FallbackPendingCol* oldest = &g_fbPendingOutfits[0];
        for (FallbackPendingCol& s : g_fbPendingOutfits) {
            if (!s.active) {
                dst = &s;
                break;
            }
            if (s.createdMs < oldest->createdMs) oldest = &s;
        }
        if (!dst) {
            fbReleaseSlot(*oldest);
            dst = oldest;
        }
        dst->active = true;
        dst->ped = ped;
        dst->col = col;
        dst->reqHandle = reqHandle;
        dst->addHandle = addHandle;
        dst->createdMs = GetTickCount64();
        dst->equippedAtMs = 0;
        dst->equippedAfterLoad = false;
        return TRUE;
    }
    if (reqHandle != 0 && nativeExists(kReleaseOutfitRequest)) {
        MISC::_RELEASE_OUTFIT_REQUEST(reqHandle & 0xFFFFFFFFull, static_cast<int>((reqHandle >> 32) & 0xFFFFFFFFull));
    }
    if (addHandle != 0 && nativeExists(kReleaseOutfitRequest)) {
        MISC::_RELEASE_OUTFIT_REQUEST(addHandle & 0xFFFFFFFFull, static_cast<int>((addHandle >> 32) & 0xFFFFFFFFull));
    }
    _UNNAMED::_RELEASE_OUTFIT_COLLECTION(col);
    return applied;
}

int readKits(Ped ped, std::vector<OutfitKit>& out) {
    out.clear();
    if (!ecs::canUsePedKitData(ped)) return -1;
    std::array<LhOutfitKit, kMaxOutfitKits> buf{};
    // Always use our VirtualQuery-free bulk SEH reader directly so hot-reloading LuzLink.asi never inherits
    // VirtualQuery stalls from an older LuzHook.dll still loaded in the game process.
    const int n = fallbackGetPedOutfitKits(ped, buf.data(), static_cast<int>(buf.size()));
    if (n <= 0) return n;
    const int take = std::min<int>(n, static_cast<int>(buf.size()));
    out.reserve(static_cast<size_t>(take));
    for (int i = 0; i < take; ++i) {
        if (buf[i].kit != 0) out.push_back({buf[i].kit, buf[i].variant, buf[i].flags, buf[i].extra});
    }
    return n;
}

BOOL applyKits(Ped ped, uint32_t baseOutfitHash, const std::vector<OutfitKit>& kits, int flags) {
    if (!ecs::canApplyOutfitCollection(ped)) return FALSE;
    std::vector<LhOutfitKit> raw;
    raw.reserve(kits.size());
    for (const OutfitKit& k : kits) {
        if (k.kit != 0) raw.push_back({k.kit, k.variant, k.flags, k.extra});
    }
    auto& b = bridge();
    const LhOutfitKit* ptr = raw.empty() ? nullptr : raw.data();
    const int cnt = static_cast<int>(raw.size());
    // LuzHook's own does the same as the one here, but puts the clothes on at once.
    return b.applyKits && !g_staged ? b.applyKits(ped, baseOutfitHash, ptr, cnt, flags)
                       : fallbackApplyPedOutfitKits(ped, baseOutfitHash, ptr, cnt, flags);
}

int iniInt(const std::wstring& ini, const wchar_t* sec, const wchar_t* key, int def) {
    return static_cast<int>(GetPrivateProfileIntW(sec, key, def, ini.c_str()));
}

}  // namespace

int readPedOutfitKitsBridge(Entity ped, std::vector<OutfitKit>& outKits, uint32_t* outOutfitHash,
                            uint32_t* outAppearanceHash) {
    if (outOutfitHash) *outOutfitHash = 0;
    if (outAppearanceHash) *outAppearanceHash = 0;
    if (!ped.valid() || !ENTITY::DOES_ENTITY_EXIST(ped)) return -1;
    if (outOutfitHash && nativeExists(kGetEquippedOutfitForPed))
        *outOutfitHash = static_cast<uint32_t>(PED::_GET_EQUIPPED_OUTFIT_FOR_PED(ped));
    if (outAppearanceHash && nativeExists(kGetEntityAppearanceHash))
        *outAppearanceHash = static_cast<uint32_t>(ENTITY::_GET_ENTITY_APPEARANCE_HASH(ped));
    return readKits(ped, outKits);
}

bool applyPedOutfitKitsBridge(Entity ped, uint32_t baseOutfitHash, const std::vector<OutfitKit>& kits,
                              std::string* methodOut) {
    if (!ped.valid() || !ENTITY::DOES_ENTITY_EXIST(ped)) return false;
    if (baseOutfitHash == 0 && kits.empty()) return false;
    if (g_kits && !kits.empty()) {
        if (applyKits(ped, baseOutfitHash, kits, 0)) {
            if (methodOut) *methodOut = baseOutfitHash ? "collection+base" : "collection";
            return true;
        }
        if (baseOutfitHash != 0 && applyKits(ped, 0, kits, 0)) {
            if (methodOut) *methodOut = "collection-only";
            return true;
        }
    }
    if (g_kits && baseOutfitHash != 0 && applyKits(ped, baseOutfitHash, {}, 0)) {
        if (methodOut) *methodOut = "base-via-collection";
        return true;
    }
    if (baseOutfitHash != 0 && nativeExists(kSetPresetOutfitForPed)) {
        if (PED::_SET_PRESET_OUTFIT_FOR_PED(ped, static_cast<int>(baseOutfitHash))) {
            if (methodOut) *methodOut = "preset";
            return true;
        }
    }
    if (methodOut) *methodOut = "none";
    return false;
}

void pollPendingOutfitsBridge() {
    auto& b = bridge();
    if (b.pollOutfits) b.pollOutfits();
    fbPumpPendingOutfits(nullptr);
}

void AppearanceSync::load(const std::wstring& iniPath) {
    cfg_.enabled = iniInt(iniPath, L"appearance", L"enabled", 1) != 0;
    cfg_.syncSurface = iniInt(iniPath, L"appearance", L"surface", 1) != 0;
    cfg_.probe = iniInt(iniPath, L"appearance", L"probe", 1) != 0;
    g_ini = iniPath;
    g_staged = iniInt(iniPath, L"appearance", L"staged", 1) != 0;
    g_kits = iniInt(iniPath, L"appearance", L"kits", 0) != 0;
    if (iniInt(iniPath, L"appearance", L"dressing", 0) != 0) {
        WritePrivateProfileStringW(L"appearance", L"dressing", L"0", iniPath.c_str());
        WritePrivateProfileStringW(L"appearance", L"kits_crashed", L"1", iniPath.c_str());
    }
    if (iniInt(iniPath, L"appearance", L"kits_crashed", 0) != 0) {
        g_kits = false;
        shareLog("LuzLink: outfit: the game went down while clothes were put on, so they stay off (kits_crashed=0 tries again)");
    }
    const auto& b = bridge();
    char msg[176];
    std::snprintf(msg, sizeof(msg), "LuzLink: appearance: enabled=%d surface=%d probe=%d staged=%d kits=%d bridge=%s",
                  cfg_.enabled ? 1 : 0, cfg_.syncSurface ? 1 : 0, cfg_.probe ? 1 : 0, g_staged ? 1 : 0, g_kits ? 1 : 0,
                  (b.getKits && b.applyKits) ? "LuzHook-SDK" : "direct-fallback");
    logLine(msg);
}

void AppearanceSync::setEnabled(bool on, const std::wstring& iniPath) {
    cfg_.enabled = on;
    WritePrivateProfileStringW(L"appearance", L"enabled", on ? L"1" : L"0", iniPath.c_str());
    if (on) onSessionOrBodyChange();
}

void AppearanceSync::setSyncSurface(bool on, const std::wstring& iniPath) {
    cfg_.syncSurface = on;
    WritePrivateProfileStringW(L"appearance", L"surface", on ? L"1" : L"0", iniPath.c_str());
    if (on) onSessionOrBodyChange();
}

void AppearanceSync::reset() {
    markDressing(false);
    sender_.reset();
    track_.clear();
    applier_.reset();
    haveLocal_ = false;
    lastLocal_ = AppearanceState{};
    lastReadMs_ = 0;
    lastKitsReadMs_ = 0;
    lastSurfaceReadMs_ = 0;
    forceRead_ = true;
    lastModelMismatch_ = false;
    lastMethod_.clear();
    probeReadLogs_ = 0;
    probeApplyLogs_ = 0;
    verifyPedA_ = 0;
    verifyPedB_ = 0;
    verifyRevision_ = 0;
    verifyAtMs_ = 0;
    verifyTries_ = 0;
}

void AppearanceSync::onSessionOrBodyChange() {
    sender_.forceResend();
    applier_.invalidatePed();
    forceRead_ = true;
    verifyPedA_ = verifyPedB_ = 0;
    verifyRevision_ = 0;
    verifyAtMs_ = 0;
    verifyTries_ = 0;
}

bool AppearanceSync::readLocalPed(Entity ped, uint32_t nowMs, AppearanceState& out) {
    if (!ped.valid() || !ENTITY::DOES_ENTITY_EXIST(ped)) return false;
    AppearanceState s;
    s.timeMs = nowMs;
    s.model = modelOf(ped);

    if (nativeExists(kGetEquippedOutfitForPed)) {
        s.outfitHash = static_cast<uint32_t>(PED::_GET_EQUIPPED_OUTFIT_FOR_PED(ped));
    }
    if (nativeExists(kGetEntityAppearanceHash)) {
        s.appearanceHash = static_cast<uint32_t>(ENTITY::_GET_ENTITY_APPEARANCE_HASH(ped));
    }
    const uint32_t ch = leadCharacter(s.model);
    if (ch != 0 && nativeExists(kGetActivePerscharOutfitHash)) {
        s.perscharOutfitHash = static_cast<uint32_t>(_UNNAMED::_GET_ACTIVE_PERSCHAR_OUTFIT_HASH(ch, FALSE));
    }
    // Reading all 42 outfit kits costs native spinlock work; only re-read when forced,
    // when any cheap outfit/appearance hash changed, or on a 15 s background safety check.
    const bool hashesChanged = !haveLocal_ || s.model != lastLocal_.model || s.outfitHash != lastLocal_.outfitHash ||
                               s.appearanceHash != lastLocal_.appearanceHash ||
                               s.perscharOutfitHash != lastLocal_.perscharOutfitHash;
    const bool kitsDue = forceRead_ || hashesChanged || !lastKitsReadMs_ || timeDiff(nowMs, lastKitsReadMs_) >= 1500;
    if (kitsDue) {
        (void)readKits(ped, s.kits);
        lastKitsReadMs_ = nowMs ? nowMs : 1u;
    } else {
        s.kits = lastLocal_.kits;
    }

    if (cfg_.syncSurface) {
        const bool surfaceDue = forceRead_ || hashesChanged || !lastSurfaceReadMs_ ||
                                timeDiff(nowMs, lastSurfaceReadMs_) >= 1000;
        if (surfaceDue) {
            lastSurfaceReadMs_ = nowMs ? nowMs : 1u;
            if (nativeExists(kGetPedDirtLevel)) {
                s.surface.dirt = PED::_GET_PED_DIRT_LEVEL(ped);
                s.surface.flags |= kSurfaceHasDirt;
            }
            bool haveWet = false;
            if (nativeExists(kGetPedWetnessLevel)) {
                s.surface.wetness = PED::_GET_PED_WETNESS_LEVEL(ped);
                haveWet = true;
            }
            if (nativeExists(kGetPedWetnessAmount)) {
                s.surface.wetnessAmount = PED::_GET_PED_WETNESS_AMOUNT(ped);
                haveWet = true;
            }
            if (haveWet) s.surface.flags |= kSurfaceHasWetness;
            if (nativeExists(kGetPedSweat)) {
                s.surface.sweat = PED::_GET_PED_SWEAT(ped);
                s.surface.flags |= kSurfaceHasSweat;
            }
            if (nativeExists(kGetPedDamageCleanliness)) {
                const int cl = PED::_GET_PED_DAMAGE_CLEANLINESS(ped);
                if (cl >= 0 && cl <= 3) {
                    s.surface.cleanliness = static_cast<uint8_t>(cl);
                    s.surface.flags |= kSurfaceHasCleanliness;
                }
            }
        } else {
            s.surface = lastLocal_.surface;
        }
    }

    sanitizeAppearance(s);
    out = std::move(s);
    return true;
}

AppearanceTrigger AppearanceSync::pollLocal(Entity localPed, uint32_t nowMs, AppearanceState& out) {
    if (!cfg_.enabled) return AppearanceTrigger::None;
    if (!forceRead_ && lastReadMs_ != 0 && timeDiff(nowMs, lastReadMs_) < 500) return AppearanceTrigger::None;

    AppearanceState cur;
    if (!readLocalPed(localPed, nowMs, cur)) return AppearanceTrigger::None;
    lastReadMs_ = nowMs;
    forceRead_ = false;
    lastLocal_ = cur;
    haveLocal_ = true;

    const AppearanceTrigger trig = sender_.poll(cur, nowMs, cfg_);
    if (trig != AppearanceTrigger::None) {
        out = cur;
        if (cfg_.probe) logProbeRead(out, trig);
    }
    return trig;
}

void AppearanceSync::onRemoteImmediate(const AppearanceState& s, uint32_t) {
    track_.pushImmediate(s);
}

void AppearanceSync::onRemoteTimed(const AppearanceState& s) {
    track_.pushTimed(s);
}

bool AppearanceSync::applyOutfitToPed(Entity ped, const AppearanceState& target, std::string& methodOut) {
    // When full kit list is present and outfitHash == 0, apply the equipped kit collection directly rather than
    // letting stock perscharOutfitHash reset custom clothes. Only fall back to perschar when kits are empty/rejected.
    const uint32_t primaryBase = target.outfitHash ? target.outfitHash : (target.kits.empty() ? target.perscharOutfitHash : 0u);

    // 1. Primary path: temporary outfit collection with explicit outfitHash + every equipped kit (clothing/hair/tattoo/jewelry/glasses).
    if (g_kits && (primaryBase != 0 || !target.kits.empty())) {
        if (applyKits(ped, primaryBase, target.kits, 0)) {
            methodOut = primaryBase != 0 && !target.kits.empty() ? "collection+base"
                      : !target.kits.empty()                     ? "collection"
                                                                 : "base-via-collection";
            return true;
        }
        // 2. If base+kits rejected, try collection-only kits OR fallback perschar+kits.
        if (primaryBase != 0 && !target.kits.empty() && applyKits(ped, 0, target.kits, 0)) {
            methodOut = "collection-only";
            return true;
        }
        if (primaryBase == 0 && target.perscharOutfitHash != 0 && !target.kits.empty() &&
            applyKits(ped, target.perscharOutfitHash, target.kits, 0)) {
            methodOut = "collection+perschar";
            return true;
        }
    }

    const uint32_t fallbackBase = target.outfitHash ? target.outfitHash : target.perscharOutfitHash;
    // 3. Scalar fallback: _REQUEST_OUTFIT_PRELOAD + _SET_PRESET_OUTFIT_FOR_PED (never mutates story PERSCHAR or zero-delegate async).
    if (fallbackBase != 0) {
        if (nativeExists(kRequestOutfitPreload)) {
            (void)MISC::_REQUEST_OUTFIT_PRELOAD(static_cast<int>(fallbackBase));
        }
        if (nativeExists(kSetPresetOutfitForPed) && PED::_SET_PRESET_OUTFIT_FOR_PED(ped, static_cast<int>(fallbackBase))) {
            methodOut = "preset";
            return true;
        }
    }

    methodOut = "none";
    return false;
}

void AppearanceSync::applySurfaceToPed(Entity ped, const SurfaceState& s, const AppearancePlan& plan) {
    // Note: SET_PED_WETNESS_ENABLED_THIS_FRAME (0xF84ACFE64AB7A1B6) is a verified no-op stub in 1.0.2.1 (0x4BDAB50).
    (void)plan.keepWetThisFrame;
    const bool hasWetComp = ecs::canUsePedWetness(ped);
    if (plan.applyDirt) {
        if (s.dirt <= 0.005f) {
            if (hasWetComp && nativeExists(kClearPedEnvDirt)) PED::CLEAR_PED_ENV_DIRT(ped);
            if (nativeExists(kSetOutfitDirtLevel)) PED::_SET_OUTFIT_DIRT_LEVEL(ped, 0.f);
        } else if (nativeExists(kSetOutfitDirtLevel)) {
            PED::_SET_OUTFIT_DIRT_LEVEL(ped, std::clamp(s.dirt, 0.f, 1.f));
        }
    }
    if (plan.applyWetness) {
        const float level = std::clamp(std::max(s.wetness, s.wetnessAmount), 0.f, 1.f);
        if (level <= 0.005f) {
            if (hasWetComp && nativeExists(kClearPedWetness)) PED::CLEAR_PED_WETNESS(ped);
            if (nativeExists(kSetOutfitWetnessLevel)) PED::_SET_OUTFIT_WETNESS_LEVEL(ped, 0.f);
            if (nativeExists(kSetPedHairWetness)) PED::_SET_PED_HAIR_WETNESS(ped, 0.f);
        } else {
            const float amt = std::clamp(s.wetnessAmount > 0.005f ? s.wetnessAmount : level, 0.f, 1.f);
            const float hgt = std::clamp(s.wetness > 0.005f ? s.wetness : level, 0.f, 1.f);
            if (nativeExists(kSetPedWetnessAmount)) PED::_SET_PED_WETNESS_AMOUNT(ped, amt);
            if (nativeExists(kSetOutfitWetnessLevel)) PED::_SET_OUTFIT_WETNESS_LEVEL(ped, level);
            if (nativeExists(kSetPedHairWetness)) PED::_SET_PED_HAIR_WETNESS(ped, level);
            if (hasWetComp && nativeExists(kSetPedWetnessHeight)) PED::SET_PED_WETNESS_HEIGHT(ped, hgt);
        }
    }
    if (plan.applySweat) {
        if (s.sweat <= 0.005f) {
            if (nativeExists(kClearPedSweat)) PED::_CLEAR_PED_SWEAT(ped);
            if (nativeExists(kSetPedSweat)) PED::SET_PED_SWEAT(ped, 0.f);
        } else if (nativeExists(kSetPedSweat)) {
            PED::SET_PED_SWEAT(ped, s.sweat);
        }
    }
    if (plan.applyCleanliness && s.cleanliness <= 3 && nativeExists(kSetPedDamageCleanliness)) {
        PED::_SET_PED_DAMAGE_CLEANLINESS(ped, static_cast<int>(s.cleanliness));
    }
    if (plan.applyBlood) {
        if (s.blood <= 0.005f) {
            if (nativeExists(kClearPedBloodDamage)) PED::CLEAR_PED_BLOOD_DAMAGE(ped);
        } else if (nativeExists(kApplyPedBloodDamageByZone)) {
            PED::APPLY_PED_BLOOD_DAMAGE_BY_ZONE(ped, std::clamp(s.blood, 0.f, 1.f), 1.0f, 0.0f, 1.0f);
        }
    }
}

void AppearanceSync::tickPuppet(Entity puppetPed, uint32_t playoutMs, bool timed, uint32_t nowMs) {
    pollPendingOutfitsBridge();
    if (!cfg_.enabled || !puppetPed.valid() || !ENTITY::DOES_ENTITY_EXIST(puppetPed)) return;
    const AppearanceState* target = track_.sample(playoutMs, timed);
    if (!target) return;

    // Post-stream readback verification (~650 ms after outfit apply): if async equip didn't stick, re-trigger apply.
    if (verifyAtMs_ != 0 && verifyPedA_ == puppetPed.a && verifyPedB_ == puppetPed.b &&
        verifyRevision_ == target->revision && timeDiff(nowMs, verifyAtMs_) >= 0) {
        verifyAtMs_ = 0;
        std::vector<OutfitKit> actualKits;
        uint32_t actualOutfit = 0;
        const int actualN = readPedOutfitKitsBridge(puppetPed, actualKits, &actualOutfit, nullptr);
        bool mismatch = false;
        if (!target->kits.empty()) {
            if (actualN <= 0) {
                mismatch = true;
            } else {
                size_t overlap = 0;
                for (const OutfitKit& tk : target->kits) {
                    for (const OutfitKit& ak : actualKits) {
                        if (ak.kit == tk.kit) {
                            ++overlap;
                            break;
                        }
                    }
                }
                const size_t minNeeded = std::min<size_t>(target->kits.size(), 4);
                if (overlap < minNeeded && actualKits.size() != target->kits.size()) mismatch = true;
            }
        } else if (target->outfitHash != 0 && actualOutfit != target->outfitHash) {
            mismatch = true;
        }
        if (mismatch && verifyTries_ < 4) {
            ++verifyTries_;
            char wb[192];
            std::snprintf(wb, sizeof(wb),
                          "LuzLink: appearance verify mismatch rev #%u (try=%u): target kits=%zu actual=%d outfit=0x%08X",
                          target->revision, static_cast<unsigned>(verifyTries_), target->kits.size(), actualN,
                          actualOutfit);
            logLine(wb);
            applier_.forceReapplyOutfit();
        }
    }

    const uint64_t pedModel = modelOf(puppetPed);
    const AppearancePlan p = applier_.plan(puppetPed.a, puppetPed.b, pedModel, *target, true, nowMs, cfg_);
    lastModelMismatch_ = p.modelMismatch;
    if (!p.hasAnyWork()) return;

    bool outfitOk = false;
    if (p.applyOutfit) {
        std::string method;
        outfitOk = applyOutfitToPed(puppetPed, *target, method);
        lastMethod_ = method;
        if (outfitOk) {
            if (verifyPedA_ != puppetPed.a || verifyPedB_ != puppetPed.b || verifyRevision_ != target->revision) {
                verifyTries_ = 0;
            }
            verifyPedA_ = puppetPed.a;
            verifyPedB_ = puppetPed.b;
            verifyRevision_ = target->revision;
            if (g_kits) verifyAtMs_ = nowMs + (g_staged ? static_cast<uint32_t>(kStagedLoadMs) + 1000u : 650u);
            if (g_kits && verifyAtMs_ == 0) verifyAtMs_ = 1u;
        }
        if (cfg_.probe) logProbeApply(puppetPed, *target, method, outfitOk);
    }

    if (p.applyDirt || p.applyWetness || p.keepWetThisFrame || p.applySweat || p.applyCleanliness || p.applyBlood) {
        applySurfaceToPed(puppetPed, target->surface, p);
    }

    applier_.markApplied(puppetPed.a, puppetPed.b, pedModel, *target, p, outfitOk, nowMs);
}

void AppearanceSync::logProbeRead(const AppearanceState& s, AppearanceTrigger trig) {
    if (probeReadLogs_ >= 24 && trig == AppearanceTrigger::Surface) return;
    if (probeReadLogs_ >= 48) return;
    ++probeReadLogs_;
    char b[280];
    std::snprintf(b, sizeof(b),
                  "LuzLink: appearance send #%u (%s): model=%s outfit=0x%08X app=0x%08X perschar=0x%08X kits=%zu "
                  "dirt=%.2f wet=%.2f/%.2f sweat=%.2f clean=%u",
                  s.revision, appearanceTriggerName(trig), leadName(s.model), s.outfitHash, s.appearanceHash,
                  s.perscharOutfitHash, s.kits.size(), s.surface.dirt, s.surface.wetness, s.surface.wetnessAmount,
                  s.surface.sweat, static_cast<unsigned>(s.surface.cleanliness));
    logLine(b);
}

void AppearanceSync::logProbeApply(Entity ped, const AppearanceState& target, const std::string& method, bool ok) {
    if (probeApplyLogs_ >= 32) return;
    ++probeApplyLogs_;
    uint32_t afterOutfit = 0;
    if (nativeExists(kGetEquippedOutfitForPed)) {
        afterOutfit = static_cast<uint32_t>(PED::_GET_EQUIPPED_OUTFIT_FOR_PED(ped));
    }
    std::vector<OutfitKit> afterKits;
    const int afterCount = readKits(ped, afterKits);
    char b[280];
    std::snprintf(b, sizeof(b),
                  "LuzLink: appearance apply rev #%u (%s -> %s): target outfit=0x%08X kits=%zu | readback outfit=0x%08X kits=%d",
                  target.revision, method.c_str(), ok ? "ok" : "fail", target.outfitHash, target.kits.size(),
                  afterOutfit, afterCount);
    shareLog(b);
}

AppearanceSync::Info AppearanceSync::info() const {
    Info out;
    out.enabled = cfg_.enabled;
    out.syncSurface = cfg_.syncSurface;
    out.probe = cfg_.probe;
    const auto& b = bridge();
    out.usingSdkBridge = b.getKits != nullptr && b.applyKits != nullptr;
    out.haveLocal = haveLocal_;
    out.local = lastLocal_;
    if (const AppearanceState* peer = track_.latest()) {
        out.havePeer = true;
        out.peer = *peer;
    }
    out.sentCount = sender_.sendCount();
    out.recvCount = track_.receivedCount();
    out.outfitsApplied = applier_.appliedOutfits();
    out.outfitsFailed = applier_.failedOutfits();
    out.surfacesApplied = applier_.appliedSurfaces();
    out.lastOutfitOk = applier_.lastOutfitOk();
    out.modelMismatch = lastModelMismatch_;
    out.lastMethod = lastMethod_;
    return out;
}

}  // namespace luzlink::game
