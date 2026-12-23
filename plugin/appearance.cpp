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
    uint64_t createdMs = 0;
};

FallbackPendingCol g_fbPendingOutfits[16];

// The clothes go on the way the game's own shops do it (traced 2026-12-22): fill a collection, then one call that starts a
// background task. That call wants the task's type, a number that differs between script programs. Until then it got 0,
// some other type: the game wrote its result over the script heap and its allocator crashed within two seconds, on Proton
// and on Windows. [appearance] kits=0 turns the pieces off, and leaves only outfits as a whole, which the leads don't have.
bool g_kits = false;  // off: with the right type it crashed all the same. The run that survived had put in 4 pieces, the others 38
uint64_t g_typeHash = 0;  // the task type's name, the same in every program; learned once, kept in the ini
bool g_typeCame = false;  // from the partner, after clothes were turned down for want of it
int g_stagedLogs = 0;
constexpr uint64_t kHoldMs = 10000;  // how long the collection is kept: the task reads it

// Written to the ini while clothes are being put on and taken out after. Still there at the start: the game went down in
// between, and the clothes stay off until the user sets kits_crashed=0.
std::wstring g_ini;
bool g_marked = false;
void markDressing(bool on) {
    if (on == g_marked || g_ini.empty()) return;
    g_marked = on;
    WritePrivateProfileStringW(L"appearance", L"dressing", on ? L"1" : L"0", g_ini.c_str());
}

// Written before each step: after a crash the last line says which one it was.
void outfitLog(const char* what, int col, uint64_t value) {
    if (g_stagedLogs >= 80) return;
    ++g_stagedLogs;
    char b[160];
    std::snprintf(b, sizeof(b), "LuzLink: outfit: %s, collection %d (0x%llX)", what, col,
                  static_cast<unsigned long long>(value));
    shareLog(b);
}

// ---- The task's type (docs of LuzHook: SPAWNING.md) ----------------------------------------------------------------
struct TypeRange {
    uint64_t module, x;
    uint32_t first, end;
};

bool inGameImage(uint64_t p) {
    const uint64_t base = ecs::gameBaseAddr();
    if (!base || p < base) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    return p < base + nt->OptionalHeader.SizeOfImage;
}

uint64_t callProgram(uint64_t fn, uint64_t ctx) {
    __try {
        return reinterpret_cast<uint64_t (*)(uint64_t)>(fn)(ctx);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// The script program this thread runs, through the game's TLS block, whose slot differs from start to start.
uint64_t scriptProgram() {
    static int known = -1;
    for (int k = -1; k < 128; ++k) {
        const int slot = k < 0 ? known : k;
        uint64_t blk = 0, ctx = 0, vt = 0, fn = 0, tab = 0;
        uint32_t count = 0;
        if (slot < 0 || !memRead(__readgsqword(0x58) + static_cast<uint64_t>(slot) * 8, &blk, 8) || !blk ||
            !memRead(blk + 0x1478, &ctx, 8) || !ctx || !memRead(ctx, &vt, 8) || !inGameImage(vt) ||
            !memRead(vt + 0x20, &fn, 8) || !inGameImage(fn))
            continue;
        const uint64_t prog = callProgram(fn, ctx);
        if (!prog || !memRead(prog + 0x144, &count, 4) || !count || !memRead(prog + 0x148, &tab, 8) || !tab) continue;
        known = slot;
        return prog;
    }
    return 0;
}

bool pinObject(uint64_t fn, void* holder, uint64_t obj) {
    __try {
        reinterpret_cast<void (*)(void*, void*)>(fn)(holder, reinterpret_cast<void*>(obj));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// This program's number for the task that dresses somebody; 0 when it is not known for sure.
uint32_t dressTaskType() {
    static uint64_t forProgram = 0, forHash = 0;
    static uint32_t found = 0;
    if (!ecs::buildSupported()) return 0;
    const uint64_t prog = scriptProgram();
    if (!prog) return 0;
    if (prog == forProgram && forHash == g_typeHash) return found;
    uint64_t tab = 0;
    uint32_t count = 0;
    if (!memRead(prog + 0x148, &tab, 8) || !memRead(prog + 0x144, &count, 4) || count > 64) return 0;
    std::vector<TypeRange> ranges(count);
    if (!memRead(tab, ranges.data(), ranges.size() * sizeof(TypeRange))) return 0;
    static_assert(sizeof(TypeRange) == 24);
    // The game's own calls from this one program had 38325. The program is known by its table; in others that number is
    // another type.
    constexpr uint32_t kSeen = 38325;
    for (const TypeRange& r : ranges) {
        uint64_t recs = 0, hash = 0;
        if (r.first != 33336 || r.end != 44357 || !memRead(r.module + 0x30, &recs, 8) ||
            !memRead(recs + (kSeen - r.first) * 136ull + 0x10, &hash, 8) || !hash)
            continue;
        if (hash != g_typeHash) {
            g_typeHash = hash;
            wchar_t w[24];
            swprintf(w, 24, L"0x%016llX", static_cast<unsigned long long>(hash));
            if (!g_ini.empty()) WritePrivateProfileStringW(L"appearance", L"task_type", w, g_ini.c_str());
        }
        outfitLog("the task type read from the program", static_cast<int>(kSeen), hash);
        forProgram = prog;
        forHash = hash;
        return found = kSeen;
    }
    forProgram = prog;
    forHash = g_typeHash;
    found = 0;
    std::vector<uint8_t> buf;
    for (const TypeRange& r : ranges) {
        uint64_t recs = 0;
        if (!g_typeHash || r.end <= r.first || r.end - r.first > 100000 || !memRead(r.module + 0x30, &recs, 8)) continue;
        for (uint32_t at = r.first; at < r.end && !found; at += 1024) {
            const uint32_t n = std::min<uint32_t>(1024, r.end - at);
            buf.resize(n * 136ull);
            if (!memRead(recs + (at - r.first) * 136ull, buf.data(), buf.size())) break;
            for (uint32_t k = 0; k < n; ++k) {
                uint64_t h = 0;
                std::memcpy(&h, buf.data() + k * 136ull + 0x10, 8);
                if (h == g_typeHash) {
                    found = at + k;
                    break;
                }
            }
        }
        if (found) break;
    }
    if (!found) {
        char b[220];
        int at = std::snprintf(b, sizeof(b), "LuzLink: outfit: this program's types (%u):", count);
        for (size_t i = 0; i < ranges.size() && at > 0 && at < 190; ++i)
            at += std::snprintf(b + at, sizeof(b) - static_cast<size_t>(at), " %u-%u", ranges[i].first, ranges[i].end);
        shareLog(b);
    }
    outfitLog(found ? "the task type found in another program" : "the task type is not known in this program, no clothes",
              static_cast<int>(found), g_typeHash);
    return found;
}

void fbReleaseSlot(FallbackPendingCol& s) {
    outfitLog("releasing", s.col, 0);
    if (static_cast<int16_t>(s.col) != -1 && nativeExists(kReleaseOutfitCollection)) _UNNAMED::_RELEASE_OUTFIT_COLLECTION(s.col);
    s = FallbackPendingCol{};
}

void fbPumpPendingOutfits() {
    const uint64_t now = GetTickCount64();
    static uint64_t busyAt = 0;
    bool any = false;
    for (FallbackPendingCol& s : g_fbPendingOutfits) {
        if (!s.active) continue;
        any = true;
        if (now >= s.createdMs + kHoldMs) fbReleaseSlot(s);
    }
    if (any) busyAt = now;
    else if (g_marked && now >= busyAt + 3000) markDressing(false);
}

BOOL fallbackApplyPedOutfitKits(Ped ped, uint32_t, const LhOutfitKit* kits, int count, int) {
    if (!ecs::canApplyOutfitCollection(ped) || count <= 0 || !kits) return FALSE;
    if (!nativeExists(kRequestOutfitCollection) || !nativeExists(kInsertOutfitCollectionItem) ||
        !nativeExists(kAddInventoryItemToPed) || !nativeExists(kReleaseOutfitCollection))
        return FALSE;
    FallbackPendingCol* dst = nullptr;
    for (FallbackPendingCol& s : g_fbPendingOutfits)
        if (!s.active) dst = &s;
    if (!dst) return FALSE;  // sixteen under way
    const uint32_t type = dressTaskType();
    if (!type) return FALSE;

    const int col = PLAYER::_REQUEST_OUTFIT_COLLECTION();
    if (static_cast<int16_t>(col) == -1) return FALSE;
    int inserted = 0;
    const int n = std::min<int>(count, static_cast<int>(kMaxOutfitKits));
    for (int i = 0; i < n; ++i) {
        if (kits[i].kit == 0) continue;
        const uint64_t packed = static_cast<uint64_t>(kits[i].kit) | (static_cast<uint64_t>(kits[i].variant) << 32);
        if (MISC::_INSERT_OUTFIT_COLLECTION_ITEM(col, packed)) ++inserted;
        else if (kits[i].variant != 0 && MISC::_INSERT_OUTFIT_COLLECTION_ITEM(col, static_cast<uint64_t>(kits[i].kit))) ++inserted;
    }
    if (inserted == 0) {
        _UNNAMED::_RELEASE_OUTFIT_COLLECTION(col);
        return FALSE;
    }
    markDressing(true);
    dst->active = true;
    dst->ped = ped;
    dst->col = col;
    dst->createdMs = GetTickCount64();
    fbPumpPendingOutfits();
    outfitLog("filled, putting it on", col, static_cast<uint64_t>(inserted));
    const uint64_t task = _UNNAMED::_ADD_INVENTORY_ITEM_TO_PED(ped, col, 0, static_cast<int>(type));
    // Held for good, as a script that waits for it would: a few objects per session.
    if (task > 0x10000) {
        alignas(16) uint64_t holder[4] = {};
        if (!pinObject(ecs::gameBaseAddr() + 0x381A110ull, holder, task)) outfitLog("could not hold the task", col, task);
    }
    outfitLog("put on", col, task);
    return TRUE;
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
    const LhOutfitKit* ptr = raw.empty() ? nullptr : raw.data();
    const int cnt = static_cast<int>(raw.size());
    // Not LuzHook's own applyPedOutfitKits: it passes 0 as the task type.
    return fallbackApplyPedOutfitKits(ped, baseOutfitHash, ptr, cnt, flags);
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

uint64_t learnDressType() {
    if (g_kits && !g_typeHash) (void)dressTaskType();
    return g_typeHash;
}

void takeDressType(uint64_t hash) {
    if (!hash || g_typeHash) return;
    g_typeHash = hash;
    g_typeCame = true;
    outfitLog("the task type came from the partner", 0, hash);
}

void pollPendingOutfitsBridge() {
    auto& b = bridge();
    if (b.pollOutfits) b.pollOutfits();
    fbPumpPendingOutfits();
}

void AppearanceSync::load(const std::wstring& iniPath) {
    cfg_.enabled = iniInt(iniPath, L"appearance", L"enabled", 1) != 0;
    cfg_.syncSurface = iniInt(iniPath, L"appearance", L"surface", 1) != 0;
    cfg_.probe = iniInt(iniPath, L"appearance", L"probe", 1) != 0;
    g_ini = iniPath;
    wchar_t type[32] = {};
    GetPrivateProfileStringW(L"appearance", L"task_type", L"0", type, 32, iniPath.c_str());
    g_typeHash = wcstoull(type, nullptr, 0);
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
    std::snprintf(msg, sizeof(msg), "LuzLink: appearance: enabled=%d surface=%d probe=%d task_type=%d kits=%d bridge=%s",
                  cfg_.enabled ? 1 : 0, cfg_.syncSurface ? 1 : 0, cfg_.probe ? 1 : 0, g_typeHash ? 1 : 0, g_kits ? 1 : 0,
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
    if (g_typeCame) {
        g_typeCame = false;
        applier_.forceReapplyOutfit();
    }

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
                outfitLog("checked: pieces wanted (number), pieces on (hex)", static_cast<int>(target->kits.size()), overlap);
            }
        } else if (target->outfitHash != 0 && actualOutfit != target->outfitHash) {
            mismatch = true;
        }
        if (mismatch && verifyTries_ < 1) {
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
            if (g_kits) verifyAtMs_ = nowMs + 5000u;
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
