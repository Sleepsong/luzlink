#include "shared.h"

#include <windows.h>

#include <algorithm>
#include <utility>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "appearance.h"
#include "safe_ecs.h"
#include "spawnlist.h"
#include "vehdetail.h"

namespace luzlink::game {
namespace {

// Verified GTA VI 1.0.2.1 native IDs (docs/research/entities.md).
// Note: _GET_CURRENT_VEHICLE_ITEM, GET_VEHICLE_DIRT_LEVEL, and _IS_PED_A_COP are replaced by lock-free SEH ECS readers
// in safe_ecs.h; SET_VEHICLE_STEER_BIAS is removed (unguarded 0x04EC2D10).
constexpr uint64_t kGetModItemsOnVehicle = 0xA94B764BC661FD57ull;
constexpr uint64_t kAddModItemToVehicle = 0xF8D9720AB9633C40ull;
constexpr uint64_t kRemoveModItemFromVehicle = 0xBAF45734DD937C4Eull;
constexpr uint64_t kApplyVehiclePresetByHash = 0x6641A3E95C5A9BCFull;
constexpr uint64_t kSetVehicleDirtLevel = 0x116EA2F58A73CB9Full;
constexpr uint64_t kGetVehicleWindowTint = 0x7B4F18B61EF608ECull;
constexpr uint64_t kGetVehiclePlateType = 0x326D86CE4371B078ull;
constexpr uint64_t kGetPedNearbyPeds = 0x8173B594DC070A03ull;
constexpr uint64_t kGetPedNearbyVehicles = 0x05DEF27D30079634ull;
constexpr uint64_t kIsModelValid = 0xF848F103C6D37271ull;
constexpr uint64_t kIsModelInCdimage = 0x8E930071290C4928ull;
constexpr uint64_t kIsModelAVehicle = 0xD21824F5CAB09D98ull;
constexpr uint64_t kIsModelAPed = 0x292E82253C0F6216ull;
constexpr uint64_t kIsModelAnObject = 0xF3059961D8B11E46ull;
// Verified GTA VI 1.0.2.1 police/law checks for S3.4 (docs/research/fahndung.md).
constexpr uint64_t kIsLawEnforcementVehicle = 0x1A222320871FDED3ull;
// Verified GTA VI 1.0.2.1 population & density native IDs for S3.3 (docs/research/verkehr.md, F13).
// Persistent upper caps (never reset per render frame -> gap-free at ~17-21 Hz VODKA script tickrate):
constexpr uint64_t kSetVehicleDensityMultiplierCap = 0x5500241FDEFFE663ull;
constexpr uint64_t kClearAmbientVehicleRangeMultiplier = 0x3210EACB106ACAB4ull;
constexpr uint64_t kClearParkedVehicleDensityMultiplier = 0xEDDCDDDD92A5C845ull;
constexpr uint64_t kSetMaxAmbientPedDensityMultiplier = 0x370CEFE995818886ull;
// Per-frame belt-and-suspenders multipliers (reset every engine frame by 0x0062F310 / 0x0095C700):
constexpr uint64_t kSetVehicleDensityThisFrame = 0x03D84ECC9F9C8B14ull;
constexpr uint64_t kSetRandomVehicleDensityThisFrame = 0x6F1E15F3E06E2BBBull;
constexpr uint64_t kSetParkedVehicleDensityThisFrame = 0xC729E2B501205689ull;
constexpr uint64_t kSetVehicleDensityOnRoadsThisFrame = 0x48E24B3273B0167Dull;
constexpr uint64_t kSetPedDensityThisFrame = 0x20E10293D13ADD21ull;
constexpr uint64_t kSetAmbientPedDensityThisFrame = 0x1DF591DA54F2AAC0ull;
constexpr uint64_t kSetScenarioPedDensityThisFrame = 0x5E3FC76785AA9EBCull;
constexpr uint64_t kGetEntityPopulationType = 0x492847A4521D779Dull;
// Verified GTA VI 1.0.2.1 pickup protection & OV-07 interior/scenario guards (docs/research/welt-props.md).
constexpr uint64_t kBlockPickupFromPlayerCollection = 0x8F449242470AF9DFull;
constexpr uint64_t kSetPickupNotLootable = 0x0DE5F3C56D17809Full;
constexpr uint64_t kPreventCollectionOfPortablePickup = 0x91D6BFDC6D5104A0ull;
constexpr uint64_t kIsDynamicObject = 0x1FC35DBBC3E4B1EFull;
constexpr uint64_t kGetInteriorFromEntity = 0xA89B909E4BE89767ull;
constexpr uint64_t kIsPedUsingAnyScenario = 0x7F07AEBCA854B5CFull;
// Verified GTA VI 1.0.2.1 S3.8 wildlife & S3.7 fire-flag native IDs (docs/research/tiere.md, explosionen.md).
constexpr uint64_t kGetIsAnimal = 0x0BAB99D665EFF0E3ull;
constexpr uint64_t kGetIsDangerousAnimal = 0x78CFC908AAEA8DE0ull;
constexpr uint64_t kGetIsLargeAnimal = 0xCE42637BF7010096ull;
constexpr uint64_t kIsEntityOnFire = 0x31DA83C1E4283C8Eull;
// Verified GTA VI 1.0.2.1 S4.6 light-channel state & setter (docs/research/fahrzeuge.md).
constexpr uint64_t kGetLightsStateS46 = 0x67AB7A0838693A63ull;
constexpr uint64_t kSetVehLightsS46 = 0x6AD351829D60F5F1ull;
constexpr int kHeadlightChannelHash = static_cast<int>(0xC6A2C4F2u);
// Verified GTA VI 1.0.2.1 S5.5/S5.6/S5.7 damage & ragdoll impulse natives (docs/research/kampf.md).
constexpr uint64_t kApplyDamageToPed = 0x29C0E72B968EA831ull;
constexpr uint64_t kApplyForceToEntity = 0xCCC0F63B0EA170A2ull;
// Verified GTA VI 1.0.2.1 police combat & weapon sync natives (natives.h).
constexpr uint64_t kIsPedInCombat = 0x9959D871B7A60E03ull;
constexpr uint64_t kIsPedShooting = 0x32F80E5ECB9E97D7ull;
constexpr uint64_t kGetSelectedPedWeapon = 0xA8FED2547BDA3A0Full;
constexpr uint64_t kSetCurrentPedWeapon = 0xAB6883F352096D4Dull;
constexpr uint64_t kSetPedInfiniteAmmoClip = 0x494358BE0455E1F9ull;
constexpr uint64_t kRegisterTarget = 0x05CB045DD0DA2651ull;
constexpr uint64_t kTaskCombatPed = 0xF8453B7B0E991B7Bull;
constexpr uint64_t kTaskGoToWhileAiming = 0xC7A4753FEECEA54Cull;
constexpr uint64_t kShootSingleBullet = 0x389F90D37989AB34ull;
constexpr uint64_t kSetPedCanArmIk = 0xEC4B37BE93C4B292ull;
constexpr uint64_t kSetIkTarget = 0x903113263CD8863Eull;

bool isAnimalEntity(Entity e) { return ecs::isAnimalSafe(e); }

void protectRemotePickupCopy(Entity e) {
    if (!e.valid()) return;
    if (nativeExists(kBlockPickupFromPlayerCollection)) OBJECT::BLOCK_PICKUP_FROM_PLAYER_COLLECTION(e, TRUE);
    if (nativeExists(kSetPickupNotLootable)) OBJECT::SET_PICKUP_NOT_LOOTABLE(e, TRUE);
    if (nativeExists(kPreventCollectionOfPortablePickup)) OBJECT::PREVENT_COLLECTION_OF_PORTABLE_PICKUP(e, TRUE, TRUE);
}

using GetVehModsFn = int (*)(Vehicle, uint32_t*, int, uint32_t*);
using ApplyVehModsFn = BOOL (*)(Vehicle, uint32_t, const uint32_t*, int);
using GetNearbyFn = int (*)(Ped, BOOL, Entity*, int);
using BeginSpawnObjFn = uint32_t (*)(uint64_t, Vector3);
using BeginSpawnVehFn = uint32_t (*)(uint64_t, Vector3, float);
using BeginSpawnPedFn = uint32_t (*)(uint64_t, Vector3, float);
using PollSpawnFn = int (*)(uint32_t, Entity*);
using CancelSpawnFn = void (*)(uint32_t);

struct EntityBridge {
    bool resolved = false;
    GetVehModsFn getVehMods = nullptr;
    ApplyVehModsFn applyVehMods = nullptr;
    GetNearbyFn getNearby = nullptr;
    BeginSpawnObjFn beginSpawnObj = nullptr;
    BeginSpawnVehFn beginSpawnVeh = nullptr;
    BeginSpawnPedFn beginSpawnPed = nullptr;
    PollSpawnFn pollSpawn = nullptr;
    CancelSpawnFn cancelSpawn = nullptr;
};

EntityBridge& bridge() {
    static EntityBridge b;
    if (!b.resolved) {
        b.resolved = true;
        if (HMODULE h = GetModuleHandleW(L"LuzHook.dll")) {
            b.getVehMods = reinterpret_cast<GetVehModsFn>(GetProcAddress(h, "getVehicleModItems"));
            b.applyVehMods = reinterpret_cast<ApplyVehModsFn>(GetProcAddress(h, "applyVehicleModItems"));
            b.getNearby = reinterpret_cast<GetNearbyFn>(GetProcAddress(h, "getNearbyEntities"));
            b.beginSpawnObj = reinterpret_cast<BeginSpawnObjFn>(GetProcAddress(h, "beginSpawnObject"));
            b.beginSpawnVeh = reinterpret_cast<BeginSpawnVehFn>(GetProcAddress(h, "beginSpawnVehicle"));
            b.beginSpawnPed = reinterpret_cast<BeginSpawnPedFn>(GetProcAddress(h, "beginSpawnPed"));
            b.pollSpawn = reinterpret_cast<PollSpawnFn>(GetProcAddress(h, "pollSpawn"));
            b.cancelSpawn = reinterpret_cast<CancelSpawnFn>(GetProcAddress(h, "cancelSpawn"));
        }
    }
    return b;
}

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

// Identical SEH direct fallbacks so LuzLink.asi hot-reloads cleanly before LuzHook.dll is restarted.
int fallbackGetVehicleModItems(Vehicle veh, uint32_t* outItems, int cap, uint32_t* outBaseItem) {
    if (outBaseItem) *outBaseItem = 0;
    if (!veh.valid()) return -1;
    if (outBaseItem) *outBaseItem = ecs::readCurrentVehicleItemSafe(veh);
    if (!nativeExists(kGetModItemsOnVehicle)) return -1;
    alignas(16) uint64_t arr = 0;
    VEHICLE::_GET_MOD_ITEMS_ON_VEHICLE(veh, reinterpret_cast<Any>(&arr));
    if (!arr) return 0;
    uint8_t hdr[0x28] = {};
    if (!memRead(arr, hdr, sizeof(hdr))) return -1;
    uint32_t count = 0, stride = 0;
    std::memcpy(&count, hdr + 0x08, 4);
    std::memcpy(&stride, hdr + 0x10, 4);
    const uint8_t arrFlags = hdr[0x14];
    if (count == 0) return 0;
    if (count > 512 || stride < 4 || stride > 32 || (arrFlags & 1u) != 0) return -1;
    const uint32_t toRead = (outItems && cap > 0) ? std::min<uint32_t>(count, static_cast<uint32_t>(cap)) : 0u;
    if (toRead == 0) return static_cast<int>(count);
    std::vector<uint8_t> bulk(static_cast<size_t>(toRead) * stride);
    if (memRead(arr + 0x28ull, bulk.data(), bulk.size())) {
        for (uint32_t i = 0; i < toRead; ++i) {
            uint32_t item = 0;
            std::memcpy(&item, bulk.data() + static_cast<size_t>(i) * stride, 4);
            outItems[i] = item;
        }
        return static_cast<int>(count);
    }
    for (uint32_t i = 0; i < toRead; ++i) {
        uint32_t item = 0;
        if (!memRead(arr + 0x28ull + static_cast<uint64_t>(i) * stride, &item, 4)) return static_cast<int>(i);
        outItems[i] = item;
    }
    return static_cast<int>(count);
}

// A car can have more parts than a description carries (a description holds 255). Of such a car only the
// parts sent are put on. Taking off "the others" stripped it of parts nobody had meant, on some the whole body.
constexpr size_t kReadVehicleMods = 384;

BOOL fallbackApplyVehicleModItems(Vehicle veh, uint32_t presetHash, const uint32_t* items, int count) {
    if (!veh.valid() || count < 0 || (count > 0 && !items)) return FALSE;
    const int n = std::min<int>(count, static_cast<int>(kMaxEntityVehicleMods));
    BOOL did = FALSE;
    if (presetHash != 0 && nativeExists(kApplyVehiclePresetByHash)) {
        _UNNAMED::_APPLY_VEHICLE_PRESET_BY_HASH(veh, static_cast<int>(presetHash));
        did = TRUE;
    }
    std::array<uint32_t, kReadVehicleMods> cur{};
    const int curCount = fallbackGetVehicleModItems(veh, cur.data(), static_cast<int>(cur.size()), nullptr);
    const int curN = (curCount > 0) ? std::min<int>(curCount, static_cast<int>(cur.size())) : 0;
    auto has = [](const uint32_t* p, int len, uint32_t v) {
        for (int i = 0; i < len; ++i)
            if (p[i] == v) return true;
        return false;
    };
    // A list much shorter than what the copy came with was read before the owner's game had put that car together. Taking
    // the rest off left a SWAT truck as a set of wheels.
    const bool wholeList = n < static_cast<int>(kMaxEntityVehicleMods) && n * 10 >= curN * 8;
    if (wholeList && curN > 0 && nativeExists(kRemoveModItemFromVehicle) && ecs::canMutateVehModItems(veh)) {
        for (int i = 0; i < curN; ++i) {
            if (cur[i] != 0 && !has(items, n, cur[i])) {
                VEHICLE::_REMOVE_MOD_ITEM_FROM_VEHICLE(veh, static_cast<int>(cur[i]));
                did = TRUE;
            }
        }
    }
    if (n > 0 && nativeExists(kAddModItemToVehicle) && ecs::canMutateVehModItems(veh)) {
        for (int i = 0; i < n; ++i) {
            if (items[i] != 0 && !(curN > 0 && has(cur.data(), curN, items[i]))) {
                VEHICLE::_ADD_MOD_ITEM_TO_VEHICLE(veh, static_cast<int>(items[i]));
                did = TRUE;
            }
        }
    }
    return did || (presetHash == 0 && n == 0 && curN == 0);
}

int fallbackGetNearbyEntities(Ped center, BOOL vehicles, Entity* out, int cap) {
    if (!center.valid()) return -1;
    alignas(16) uint64_t arr = 0;
    if (vehicles) {
        if (!nativeExists(kGetPedNearbyVehicles)) return -1;
        PED::GET_PED_NEARBY_VEHICLES(center, reinterpret_cast<Any>(&arr));
    } else {
        if (!nativeExists(kGetPedNearbyPeds)) return -1;
        PED::GET_PED_NEARBY_PEDS(center, reinterpret_cast<Any>(&arr), -1);
    }
    if (!arr) return 0;
    uint8_t hdr[0x28] = {};
    if (!memRead(arr, hdr, sizeof(hdr))) return -1;
    uint32_t count = 0, stride = 0;
    std::memcpy(&count, hdr + 0x08, 4);
    std::memcpy(&stride, hdr + 0x10, 4);
    const uint8_t arrFlags = hdr[0x14];
    if (count == 0) return 0;
    if (count > 512 || stride != sizeof(Entity) || (arrFlags & 1u) != 0) return -1;
    const uint32_t toRead = (out && cap > 0) ? std::min<uint32_t>(count, static_cast<uint32_t>(cap)) : 0u;
    if (toRead == 0) return 0;
    uint32_t written = 0;
    std::vector<Entity> bulk(toRead);
    if (memRead(arr + 0x28ull, bulk.data(), static_cast<size_t>(toRead) * sizeof(Entity))) {
        for (uint32_t i = 0; i < toRead; ++i) {
            if (bulk[i].valid()) out[written++] = bulk[i];
        }
        return static_cast<int>(written);
    }
    for (uint32_t i = 0; i < toRead; ++i) {
        Entity e{};
        if (!memRead(arr + 0x28ull + static_cast<uint64_t>(i) * sizeof(Entity), &e, sizeof(e))) break;
        if (e.valid()) out[written++] = e;
    }
    return static_cast<int>(written);
}

int readVehMods(Vehicle v, std::vector<uint32_t>& outItems, uint32_t& outBase, uint32_t& outPreset) {
    outItems.clear();
    outBase = ecs::readCurrentVehicleItemSafe(v);
    outPreset = ecs::readVehiclePresetHashSafe(v);
    std::array<uint32_t, kReadVehicleMods> buf{};
    // Always use our VirtualQuery-free bulk SEH reader directly so hot-reloading LuzLink.asi never inherits
    // VirtualQuery stalls from an older LuzHook.dll still loaded in the game process.
    const int n = fallbackGetVehicleModItems(v, buf.data(), static_cast<int>(buf.size()), nullptr);
    if (n <= 0) return n;
    const int take = std::min<int>(n, static_cast<int>(buf.size()));
    outItems.reserve(static_cast<size_t>(take));
    for (int i = 0; i < take; ++i)
        if (buf[i] != 0) outItems.push_back(buf[i]);
    return n;
}

bool applyVehMods(Vehicle v, uint32_t presetHash, const std::vector<uint32_t>& items) {
    if (!ecs::canMutateVehModItems(v)) return presetHash == 0 && items.empty();
    const uint32_t* ptr = items.empty() ? nullptr : items.data();
    const int cnt = static_cast<int>(items.size());
    // Not LuzHook's own: it takes off whatever is not among the first 128.
    return fallbackApplyVehicleModItems(v, presetHash, ptr, cnt) != FALSE;
}

int scanNearby(Ped center, bool vehicles, Entity* out, int cap) {
    return fallbackGetNearbyEntities(center, vehicles ? TRUE : FALSE, out, cap);
}

bool exists(Entity e) {
    if (!e.valid()) return false;
    if (ecs::buildSupported()) return ecs::safeEntityPtrFresh(e) != 0;
    return ENTITY::DOES_ENTITY_EXIST(e) != FALSE;
}

Vec3 position(Entity e) {
    if (ecs::buildSupported()) {
        ecs::EntitySnapshot snap{};
        if (ecs::readEntitySnapshotSafe(e, snap, false, false)) return Vec3{snap.posX, snap.posY, snap.posZ};
    }
    return fromGame(ENTITY::GET_ENTITY_COORDS(e, FALSE));
}

uint64_t modelOfFast(Entity e) {
    if (ecs::buildSupported()) {
        const uint64_t ptr = ecs::safeEntityPtr(e);
        if (ptr) {
            if (const uint64_t m = ecs::readModelHashFromPtr(ptr)) return m;
        }
    }
    return modelOf(e);
}

bool contains(const SpawnShelf& shelf, uint64_t model) {
    for (int i = 0; i < shelf.count; ++i) {
        const auto& group = shelf.groups[i];
        for (int j = 0; j < group.count; ++j)
            if (group.models[j].key == model) return true;
    }
    return false;
}

Thing objectKind(Entity e) {
    // The SDK catalogue separates pickup props from the rest of the level assets.
    const auto model = modelOf(e);
    for (auto& shelf : kProps)
        for (int i = 0; i < shelf.count; ++i) {
            const auto& group = shelf.groups[i];
            if (std::strcmp(group.title, "Ld pickups") != 0) continue;
            for (int j = 0; j < group.count; ++j)
                if (group.models[j].key == model) return Thing::Pickup;
        }
    return Thing::Object;
}

EntityFrame sampleFrame(const SharedThing& s, uint32_t t, uint32_t maxExtrapMs = 250) {
    EntityFrame f = s.frame;
    if (!s.mine && s.history.sample(t, f, maxExtrapMs) == Sample::Empty) f.vel = {};
    return f;
}

int iniInt(const std::wstring& ini, const wchar_t* sec, const wchar_t* key, int def) {
    return static_cast<int>(GetPrivateProfileIntW(sec, key, def, ini.c_str()));
}

void writeIniBool(const std::wstring& ini, const wchar_t* key, bool on) {
    if (!ini.empty()) WritePrivateProfileStringW(L"entities", key, on ? L"1" : L"0", ini.c_str());
}

}  // namespace

std::string modelName(uint64_t model) {
    for (const auto& shelf : kProps)
        for (int i = 0; i < shelf.count; ++i)
            for (int j = 0; j < shelf.groups[i].count; ++j)
                if (shelf.groups[i].models[j].key == model) return shelf.groups[i].models[j].name;
    return {};
}

Entity playerCar() {
    const auto& lf = localFrame();
    if (lf.valid) return lf.myCar;
    const Entity me = PLAYER::PLAYER_PED_ID();
    return me.valid() && PED::IS_PED_IN_ANY_VEHICLE(me, FALSE, FALSE, FALSE)
        ? PED::GET_VEHICLE_PED_IS_USING(me, FALSE) : Entity{};
}

void SharedWorld::indexBind(NetId id, Entity e) {
    if (id != 0 && e.valid()) byEntity_[e] = id;
}

void SharedWorld::indexUnbind(Entity e) {
    if (e.valid()) {
        byEntity_.erase(e);
        ecs::invalidateEntityPtr(e);
    }
}

void SharedWorld::rebuildIndex() {
    byEntity_.clear();
    for (const auto& [id, b] : bindings_) {
        if (b.ref.valid()) byEntity_[b.ref] = id;
    }
}

void SharedWorld::queueAdoption(Entity e, Thing kind, EntityPriority priority, bool mission) {
    if (!e.valid() || idOf(e) != 0) return;
    for (const auto& q : pendingAdoptions_) {
        if (q.entity == e) return;
    }
    if (pendingAdoptions_.size() >= 32) return;
    pendingAdoptions_.push_back({e, kind, priority, mission});
}

bool SharedWorld::allowedModel(const Description& d) const {
    if (!d.model || d.model == kLeadA || d.model == kLeadB) return false;
    const uint64_t cacheKey = d.model ^ (static_cast<uint64_t>(d.kind) << 61);
    if (const auto it = allowedCache_.find(cacheKey); it != allowedCache_.end()) return it->second;
    bool ok = false;
    if (d.kind == Thing::Vehicle) {
        if (contains(kVehicles, d.model)) ok = true;
        else if (nativeExists(kIsModelValid) && nativeExists(kIsModelAVehicle))
            ok = lh::invoke<BOOL>(kIsModelValid, d.model) != FALSE &&
                 lh::invoke<BOOL>(kIsModelAVehicle, d.model) != FALSE;
    } else if (d.kind == Thing::Ped) {
        if (contains(kPeds, d.model)) ok = true;
        else if (nativeExists(kIsModelValid) && nativeExists(kIsModelAPed))
            ok = lh::invoke<BOOL>(kIsModelValid, d.model) != FALSE &&
                 lh::invoke<BOOL>(kIsModelAPed, d.model) != FALSE;
    } else {
        for (auto& shelf : kProps) {
            if (contains(shelf, d.model)) {
                ok = true;
                break;
            }
        }
        if (!ok && nativeExists(kIsModelValid) && nativeExists(kIsModelInCdimage) && nativeExists(kIsModelAnObject))
            ok = lh::invoke<BOOL>(kIsModelValid, d.model) != FALSE &&
                 lh::invoke<BOOL>(kIsModelInCdimage, d.model) != FALSE &&
                 lh::invoke<BOOL>(kIsModelAnObject, d.model) != FALSE;
    }
    if (allowedCache_.size() < 512) allowedCache_[cacheKey] = ok;
    return ok;
}

void SharedWorld::configureSpawnedCopy(Entity e, const Description& d) const {
    if (!exists(e)) return;
    entityTrack(e);
    ENTITY::SET_ENTITY_AS_MISSION_ENTITY(e, TRUE, TRUE);
    ENTITY::SET_ENTITY_INVINCIBLE(e, TRUE);
    if (d.kind == Thing::Ped) {
        ENTITY::SET_ENTITY_CAN_BE_DAMAGED(e, TRUE);  // S5.6: allow local hit detection on invincible remote ped copy
        PED::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(e, TRUE);
        PED::SET_PED_CAN_RAGDOLL(e, FALSE);
        ENTITY::SET_ENTITY_VISIBLE(e, TRUE);
        ENTITY::SET_ENTITY_ALPHA(e, 255, FALSE);
    } else if (d.kind == Thing::Pickup) {
        protectRemotePickupCopy(e);
    }
}

Entity SharedWorld::spawnCopy(const Description& d, const EntityFrame& f, uint32_t now, bool& outLoading) {
    outLoading = false;
    Entity e{};
    if (!allowedModel(d)) return {};
    const WarmState ws = prewarmModel64(d.model, now);
    if (ws == WarmState::Loading) {
        outLoading = true;
        return {};
    }
    if (ws == WarmState::Failed) return {};
    const Vector3 p = toGame(f.pos);
    const float headingRad = f.rot.z * (kPi / 180.f);
    const bool ok = d.kind == Thing::Vehicle ? spawnVehicle(d.model, p, headingRad, &e) :
                    d.kind == Thing::Ped     ? spawnPed(d.model, p, headingRad, &e) :
                                               spawnObject(d.model, p, &e);
    if (!ok || !exists(e)) return {};
    configureSpawnedCopy(e, d);
    return e;
}

void SharedWorld::load(const std::wstring& iniPath) {
    cfg_.enabled = iniInt(iniPath, L"entities", L"enabled", 1) != 0;
    cfg_.missions = iniInt(iniPath, L"entities", L"missions", 1) != 0;
    cfg_.pedHandoff = iniInt(iniPath, L"entities", L"ped_handoff", 1) != 0;
    cfg_.appearance = iniInt(iniPath, L"entities", L"appearance", 1) != 0;
    // Paint and parts of vehicles have nothing to do with the clothes that crash the game: their own switch.
    vehicleLooks_ = cfg_.appearance || iniInt(iniPath, L"entities", L"vehicle_looks", 1) != 0;
    cfg_.probe = iniInt(iniPath, L"entities", L"probe", 0) != 0;
    const auto& b = bridge();
    char line[192];
    std::snprintf(line, sizeof(line),
                  "LuzLink: entities (S3.1): enabled=%d missions=%d ped_handoff=%d appearance=%d probe=%d bridge=%s",
                  cfg_.enabled ? 1 : 0, cfg_.missions ? 1 : 0, cfg_.pedHandoff ? 1 : 0,
                  cfg_.appearance ? 1 : 0, cfg_.probe ? 1 : 0,
                  (b.getVehMods && b.applyVehMods && b.getNearby) ? "LuzHook-SDK" : "direct-fallback");
    logLine(line);

    // S3.3 traffic & pedestrian sharing ([world] in LuzLink.ini).
    cfg_.maxReliablePerTick = 16;
    PopulationConfig pcfg;
    pcfg.enabled = iniInt(iniPath, L"world", L"traffic", 1) != 0;
    pcfg.maxAmbient = static_cast<uint8_t>(std::clamp(iniInt(iniPath, L"world", L"traffic_budget", 224), 0,
                                                      static_cast<int>(kMaxAmbientBudget)));
    pcfg.enterDist = static_cast<float>(std::clamp(iniInt(iniPath, L"world", L"traffic_radius", 190), 80, 240));
    pcfg.leaveDist = std::min(265.f, pcfg.enterDist + 20.f);
    pcfg.carRange = static_cast<float>(std::clamp(iniInt(iniPath, L"world", L"traffic_car_radius", 280), 80, 320));
    pcfg.suppressGuest = iniInt(iniPath, L"world", L"traffic_suppress", 1) != 0;
    pcfg.guestCleanupRadius = std::clamp(pcfg.enterDist - 5.f, 60.f, 235.f);
    pcfg.maxCleanupsPerScan = 16;
    pcfg.probe = iniInt(iniPath, L"world", L"traffic_probe", 0) != 0;
    pop_.configure(pcfg);
    pop_.reset(true);
    cfg_.enterDist = std::max(EntitySync::kEnter, pop_.config().carRange + 15.f);
    cfg_.leaveDist = std::max(EntitySync::kLeave, pop_.config().carLeave + 15.f);
    restoreDensityCaps();  // hot-reload safety: never leave persistent caps stuck at 0 after Insert reload
    wildlifeEnabled_ = iniInt(iniPath, L"world", L"wildlife", 1) != 0;
    std::snprintf(line, sizeof(line),
                  "LuzLink: traffic (S3.3) & wildlife (S3.8): enabled=%d budget=%u radius=%.0f/%.0f m cars=%.0f m suppress=%d "
                  "wildlife=%d probe=%d",
                  pop_.config().enabled ? 1 : 0, unsigned(pop_.config().maxAmbient), pop_.config().enterDist,
                  pop_.config().leaveDist, pop_.config().carRange, pop_.config().suppressGuest ? 1 : 0, wildlifeEnabled_ ? 1 : 0,
                  pop_.config().probe ? 1 : 0);
    logLine(line);
}

void SharedWorld::setWildlifeEnabled(bool on, const std::wstring& iniPath) {
    wildlifeEnabled_ = on;
    if (!iniPath.empty()) WritePrivateProfileStringW(L"world", L"wildlife", on ? L"1" : L"0", iniPath.c_str());
}

void SharedWorld::setMissionRange(bool active, float farRangeM) {
    missionFarActive_ = active;
    missionFarRangeM_ = std::clamp(farRangeM, 80.f, 250.f);
    cfg_.missionEnterDist = active ? std::min(missionFarRangeM_, 235.f) : EntitySync::kEnter;
    cfg_.missionLeaveDist = active ? missionFarRangeM_ : EntitySync::kLeave;
}

void SharedWorld::setEnabled(bool on, const std::wstring& iniPath) {
    cfg_.enabled = on;
    writeIniBool(iniPath, L"enabled", on);
}

void SharedWorld::setMissions(bool on, const std::wstring& iniPath) {
    cfg_.missions = on;
    writeIniBool(iniPath, L"missions", on);
}

void SharedWorld::setPedHandoff(bool on, const std::wstring& iniPath) {
    cfg_.pedHandoff = on;
    writeIniBool(iniPath, L"ped_handoff", on);
}

void SharedWorld::setAppearance(bool on, const std::wstring& iniPath) {
    cfg_.appearance = on;
    writeIniBool(iniPath, L"appearance", on);
}

SharedWorld::Info SharedWorld::info() const {
    Info out;
    out.config = cfg_;
    out.stats = sync_.stats();
    out.stats.spawnFailures = spawnFailures_;
    out.stats.lastError = lastError_;
    out.popConfig = pop_.config();
    out.popStats = pop_.stats();
    const auto& b = bridge();
    out.usingSdkBridge = b.getVehMods && b.applyVehMods && b.getNearby;
    return out;
}

bool SharedWorld::isProtected(Entity e, Entity me, Entity puppet, Entity secondary,
                              const std::function<bool(Entity)>& bodyOwns) const {
    if (!e.valid() || e == me || e == puppet || (secondary.valid() && e == secondary)) return true;
    if (bodyOwns && bodyOwns(e)) return true;
    if (ecs::buildSupported()) {
        ecs::EntitySnapshot snap{};
        if (ecs::readEntitySnapshotSafe(e, snap, false, true)) {
            if (!snap.modelHash || snap.modelHash == kLeadA || snap.modelHash == kLeadB) return true;
            if (snap.entityType == ecs::kEntityTypePed) {
                if (PED::IS_PED_A_PLAYER(e)) return true;
                if (PERSCHAR::_GET_PERSCHAR_INDEX_FROM_PED_INDEX(e).valid()) return true;
            }
            return false;
        }
    }
    if (ENTITY::IS_ENTITY_A_PED(e)) {
        if (PED::IS_PED_A_PLAYER(e)) return true;
        if (PERSCHAR::_GET_PERSCHAR_INDEX_FROM_PED_INDEX(e).valid()) return true;
    }
    const uint64_t m = modelOfFast(e);
    if (!m || m == kLeadA || m == kLeadB) return true;
    return false;
}

Description SharedWorld::readDescription(Entity e, Thing kind, bool mission, bool allowHeavy) const {
    Description d;
    d.kind = kind;
    d.model = modelOfFast(e);
    if (mission) d.flags |= kDescMission;
    if (kind == Thing::Object || kind == Thing::Pickup) {
        d.colour = static_cast<uint16_t>(std::clamp(OBJECT::GET_OBJECT_TINT_INDEX(e), 0, 31));
    } else if (kind == Thing::Vehicle && vehicleLooks_ && allowHeavy) {
        readVehMods(e, d.modItems, d.baseItem, d.presetHash);
        float dirt = 0.f;
        if (ecs::readVehicleDirtLevelSafe(e, dirt) && std::isfinite(dirt))
            d.dirt = static_cast<uint8_t>(std::lround(std::clamp(dirt, 0.f, 1.f) * 255.f));
        if (nativeExists(kGetVehicleWindowTint)) {
            const int tint = VEHICLE::_GET_VEHICLE_WINDOW_TINT(e);
            if (tint >= -1 && tint <= 31) d.windowTint = static_cast<int8_t>(tint);
        }
        if (nativeExists(kGetVehiclePlateType))
            d.plateType = static_cast<uint32_t>(VEHICLE::GET_VEHICLE_PLATE_TYPE(e));
    } else if (kind == Thing::Ped) {
        if (isAnimalEntity(e)) {
            d.flags |= kDescAnimal;
            if (ecs::isDangerousAnimalSafe(e)) d.flags |= kDescDangerousAnimal;
            if (ecs::isLargeAnimalSafe(e)) d.flags |= kDescLargeAnimal;
        } else if (cfg_.appearance && allowHeavy) {
            readPedOutfitKitsBridge(e, d.kits, &d.outfitHash, &d.appearanceHash);
        }
    }
    sanitizeDescription(d);
    return d;
}

int SharedWorld::calmPolice(Entity target) {
    if (!exists(target)) return 0;
    const Vec3 at = position(target);
    int calmed = 0;
    for (const auto& h : swissScanner_.peds()) {
        if (calmed >= 24) break;
        if (length(Vec3{h.posX, h.posY, h.posZ} - at) > 150.f || !exists(h.entity) || h.entity == target) continue;
        const NetId id = idOf(h.entity);
        const auto* s = id ? sync_.find(id) : nullptr;
        if (s && !s->mine) continue;
        if (!ecs::isPedACopSafe(h.entity) || PED::IS_PED_DEAD_OR_DYING(h.entity, TRUE) ||
            !PED::IS_PED_IN_COMBAT(h.entity, target))
            continue;
        TASK::CLEAR_PED_TASKS(h.entity, FALSE, FALSE);
        ++calmed;
    }
    return calmed;
}

float SharedWorld::nearestPolice(uint32_t now, Vec3 here) {
    if (policeAt_ && timeDiff(now, policeAt_) < 1000) return policeDist_;
    policeAt_ = now ? now : 1u;
    policeDist_ = 9999.f;
    if (!swissScanner_.ready()) return policeDist_ = -1.f;  // not known
    for (const auto& h : swissScanner_.peds()) {
        const float d = length(Vec3{h.posX, h.posY, h.posZ} - here);
        if (d < policeDist_ && exists(h.entity) && ecs::isPedACopSafe(h.entity) &&
            !PED::IS_PED_DEAD_OR_DYING(h.entity, TRUE))
            policeDist_ = d;
    }
    return policeDist_;
}

bool SharedWorld::applyDescription(Entity e, const Description& d, std::string* methodOut) const {
    if (!exists(e)) return false;
    if (d.kind == Thing::Object || d.kind == Thing::Pickup) {
        if (d.colour <= 31) OBJECT::SET_OBJECT_TINT_INDEX(e, d.colour);
        if (methodOut) *methodOut = "tint";
        return true;
    }
    if (d.kind == Thing::Vehicle ? !vehicleLooks_ : !cfg_.appearance) {
        if (methodOut) *methodOut = "appearance-off";
        return true;
    }
    if (d.kind == Thing::Vehicle) {
        bool ok = true;
        if (d.flags & kDescHasVehicleMods) {
            if (d.presetHash != 0 || !d.modItems.empty())
                ok = applyVehMods(e, d.presetHash, d.modItems);
            if (methodOut) *methodOut = ok ? "veh-mods" : "veh-mods-fail";
        } else {
            if (methodOut) *methodOut = "veh-default";
        }
        // S4.4: always sync dirt level [0..1] even on stock vehicles with no mod items.
        if (nativeExists(kSetVehicleDirtLevel))
            VEHICLE::SET_VEHICLE_DIRT_LEVEL(e, std::clamp(d.dirt / 255.f, 0.f, 1.f));
        return ok;
    }
    if (d.kind == Thing::Ped) {
        if (d.flags & kDescAnimal) {
            if (methodOut) *methodOut = "animal-default";
            return true;
        }
        if ((d.flags & kDescHasPedKits) && (d.outfitHash != 0 || !d.kits.empty()))
            return applyPedOutfitKitsBridge(e, d.outfitHash, d.kits, methodOut);
        if (methodOut) *methodOut = "ped-default";
        return true;
    }
    return true;
}

EntityFrame SharedWorld::readFrame(Entity e, Thing kind, uint32_t now, bool fullFlags, bool lightweightAmbient,
                                   Binding* cache, Entity me, Entity puppet, bool shareCops) const {
    EntityFrame f;
    f.timeMs = now;
    bool gotFastTransform = false;
    if (ecs::buildSupported()) {
        ecs::EntitySnapshot snap{};
        if (ecs::readEntitySnapshotSafe(e, snap, true, false)) {
            f.pos = Vec3{snap.posX, snap.posY, snap.posZ};
            f.rot = rotRadToDeg(Vec3{snap.rotX, snap.rotY, snap.rotZ});
            gotFastTransform = true;
        }
    }
    if (!gotFastTransform) {
        f.pos = position(e);
        f.rot = rotRadToDeg(fromGame(ENTITY::GET_ENTITY_ROTATION(e, 2)));
    }
    if (kind == Thing::Vehicle) {
        if (!fullFlags && cache) {
            f.seats = cache->lastFrame.seats;
            f.vehFlags = cache->lastFrame.vehFlags;
            return f;
        }
        // Steering stays 0: 0x44C7D18B3358FD04 ("_GET_VEHICLE_STEERING_ANGLE", only a medium-confidence name) faulted
        // on live cars twice on 2026-12-13 and the game froze each time. Never call it (richtlinien §4).
        int maxPass = cache ? static_cast<int>(cache->maxPassengers) : -1;
        if (maxPass < 0) {
            maxPass = std::clamp(VEHICLE::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(e), 0, 15);
            if (cache) cache->maxPassengers = static_cast<int8_t>(maxPass);
        }
        const int scanSeats = lightweightAmbient ? std::min(maxPass, 3) : maxPass;
        for (int i = 0; i <= scanSeats; ++i)
            if (VEHICLE::GET_PED_IN_VEHICLE_SEAT(e, i - 1).valid()) f.seats |= static_cast<uint16_t>(1u << i);
        if (VEHICLE::GET_IS_VEHICLE_ENGINE_RUNNING(e)) f.vehFlags |= kVehFlagEngineOn;
        if (nativeExists(kGetLightsStateS46) && VEHICLE::_GET_LIGHTS_STATE(e, kHeadlightChannelHash) != FALSE)
            f.vehFlags |= kVehFlagLightsOn;
        if (VEHICLE::IS_VEHICLE_SIREN_ON(e)) f.vehFlags |= kVehFlagSirenOn;
        if (ENTITY::IS_ENTITY_DEAD(e)) f.vehFlags |= kVehFlagDead;
    } else if (kind == Thing::Ped) {
        if (!fullFlags && cache) {
            f.gait = cache->lastFrame.gait;
            f.pedFlags = cache->lastFrame.pedFlags;
            f.vehicleId = cache->lastFrame.vehicleId;
            f.seat = cache->lastFrame.seat;
            f.combatFlags = cache->lastFrame.combatFlags;
            f.combatTarget = cache->lastFrame.combatTarget;
            f.combatWeapon = cache->lastFrame.combatWeapon;
            return f;
        }
        const bool inVeh = PED::IS_PED_IN_ANY_VEHICLE(e, FALSE, FALSE, FALSE) != FALSE;
        bool dead = PED::IS_PED_DEAD_OR_DYING(e, TRUE) != FALSE;
        if (lightweightAmbient && cache) {
            // A single look may say so of someone the game is only just putting on the road: the partner's copy would
            // be killed for it.
            const bool twice = dead && cache->deadSeen;
            cache->deadSeen = dead;
            dead = twice;
        }
        if (dead) f.pedFlags |= kPedFlagDead;
        if (PED::IS_PED_RAGDOLL(e)) f.pedFlags |= kPedFlagRagdoll;
        if (lightweightAmbient) {
            // Avoid 14-native movementOf() on ambient traffic pedestrians; ground gait is refined from computed velocity.
            f.gait = inVeh ? Move::Vehicle
                           : ((f.pedFlags & (kPedFlagDead | kPedFlagRagdoll)) ? Move::Ragdoll : Move::Still);
        } else {
            f.gait = movementOf(e, inVeh);
            if (PED::IS_PED_FLEEING(e)) f.pedFlags |= kPedFlagFleeing;
            if (nativeExists(kIsPedInCombat) && PED::IS_PED_IN_COMBAT(e, Entity{}) != FALSE)
                f.pedFlags |= kPedFlagCombat;
            if (nativeExists(kIsEntityOnFire) && FIRE::IS_ENTITY_ON_FIRE(e) != FALSE) f.pedFlags |= kPedFlagOnFire;
            const bool animal = cache ? cache->isAnimal : isAnimalEntity(e);
            if (animal && (f.pedFlags & (kPedFlagCombat | kPedFlagFleeing))) f.pedFlags |= kPedFlagAnimalAlerted;
            if (!animal && !(f.pedFlags & kPedFlagDead) && (f.pedFlags & kPedFlagCombat)) {
                if (ecs::isPedACopSafe(e) || shareCops) {
                    if (ecs::isPedACopSafe(e)) f.combatFlags |= kCombatFlagPolice;
                }
                if (nativeExists(kIsPedShooting) && PED::IS_PED_SHOOTING(e) != FALSE)
                    f.combatFlags |= kCombatFlagShooting;
                if (nativeExists(kGetSelectedPedWeapon)) {
                    const uint32_t wep = static_cast<uint32_t>(WEAPON::GET_SELECTED_PED_WEAPON(e));
                    if (wep != 0) f.combatWeapon = wep;
                }
                const bool vsMe = exists(me) && PED::IS_PED_IN_COMBAT(e, me) != FALSE;
                const bool vsPup = exists(puppet) && PED::IS_PED_IN_COMBAT(e, puppet) != FALSE;
                if (vsMe && vsPup) {
                    const float dMe = length(f.pos - position(me));
                    const float dPup = length(f.pos - position(puppet));
                    f.combatTarget = (dPup + 4.f < dMe) ? CombatTarget::Peer : CombatTarget::Owner;
                } else if (vsPup) {
                    f.combatTarget = CombatTarget::Peer;
                } else if (vsMe) {
                    f.combatTarget = CombatTarget::Owner;
                } else if (f.combatFlags & kCombatFlagPolice) {
                    if (exists(me) && exists(puppet)) {
                        const float dMe = length(f.pos - position(me));
                        const float dPup = length(f.pos - position(puppet));
                        f.combatTarget = (dPup + 4.f < dMe) ? CombatTarget::Peer : CombatTarget::Owner;
                    } else {
                        f.combatTarget = CombatTarget::Auto;
                    }
                } else {
                    f.combatTarget = CombatTarget::Auto;
                }
            }
        }
        if (inVeh) {
            const Entity veh = PED::GET_VEHICLE_PED_IS_USING(e, FALSE);
            const NetId vid = idOf(veh);
            if (vid != 0) {
                f.pedFlags |= kPedFlagInVehicle;
                f.vehicleId = vid;
                f.seat = static_cast<int8_t>(std::clamp(seatOf(e, veh), -1, 15));
            }
        }
    }
    return f;
}

void SharedWorld::followEntity(Entity e, Thing kind, const Description& desc, const EntityFrame& f, Binding& b,
                               uint32_t now, bool localRidingOrEntering, Entity localPed, Entity puppet,
                               Vec3 peerPos) {
    if (kind == Thing::Ped) {
        const bool isAnimal = (desc.flags & kDescAnimal) != 0;
        // Seated in a shared vehicle: seat cleanly and skip ground velocity / walking tasks.
        if ((f.pedFlags & kPedFlagInVehicle) && f.vehicleId != 0) {
            const auto vit = bindings_.find(f.vehicleId);
            if (vit != bindings_.end() && exists(vit->second.ref)) {
                const Entity car = vit->second.ref;
                const bool inCar = PED::IS_PED_IN_ANY_VEHICLE(e, FALSE, FALSE, FALSE) != FALSE &&
                                   PED::GET_VEHICLE_PED_IS_USING(e, FALSE) == car;
                if (!inCar || seatOf(e, car) != f.seat) {
                    const Entity occupant = VEHICLE::GET_PED_IN_VEHICLE_SEAT(car, f.seat);
                    if (!occupant.valid() || occupant == e) PED::SET_PED_INTO_VEHICLE(e, car, f.seat);
                }
                if ((b.killedConfirmed || (f.pedFlags & kPedFlagDead)) && !b.deadApplied) {
                    ENTITY::SET_ENTITY_INVINCIBLE(e, FALSE);
                    ENTITY::SET_ENTITY_HEALTH(e, 0, Entity{}, FALSE, FALSE);
                    b.deadApplied = true;
                }
                b.lastGait = Move::Vehicle;
                return;
            }
            // The car is still on its way: wait for it, do not run along the road at its speed.
            if (const auto* cs = sync_.find(f.vehicleId); cs && cs->visible && !cs->mine) return;
        }
        // Exited vehicle: detach immediately if still seated.
        if (PED::IS_PED_IN_ANY_VEHICLE(e, FALSE, FALSE, FALSE)) {
            TASK::CLEAR_PED_TASKS_IMMEDIATELY(e, FALSE, FALSE);
            ENTITY::SET_ENTITY_COORDS_NO_OFFSET(e, toGame(f.pos), FALSE, FALSE, FALSE, -1.f);
        }

        const bool dead = b.killedConfirmed || (f.pedFlags & kPedFlagDead) != 0;
        const bool rag = (f.pedFlags & kPedFlagRagdoll) != 0 || f.gait == Move::Ragdoll;
        if (dead || rag) {
            PED::SET_PED_CAN_RAGDOLL(e, TRUE);
            if (dead && !b.deadApplied) {
                ENTITY::SET_ENTITY_INVINCIBLE(e, FALSE);
                ENTITY::SET_ENTITY_HEALTH(e, 0, Entity{}, FALSE, FALSE);
                b.deadApplied = true;
            }
            const Vec3 miss = f.pos - position(e);
            // Carried, dragged or thrown it has to follow closely; at rest it may lie a little differently.
            const bool moved = length(f.vel) > 0.3f;
            if (length(miss) > (moved ? 0.5f : 2.f))
                ENTITY::SET_ENTITY_COORDS_NO_OFFSET(e, toGame(f.pos), FALSE, FALSE, FALSE, -1.f);
            if (moved) ENTITY::SET_ENTITY_VELOCITY(e, toGame(f.vel));
            b.lastGait = Move::Ragdoll;
            return;
        }

        if (b.deadApplied) {
            ENTITY::SET_ENTITY_INVINCIBLE(e, TRUE);
            ENTITY::SET_ENTITY_CAN_BE_DAMAGED(e, TRUE);
            b.deadApplied = false;
        }
        PED::SET_PED_CAN_RAGDOLL(e, FALSE);

        const Vec3 here = position(e);
        const Vec3 miss = f.pos - here;
        const float error = length(miss);
        const bool snap = error > 8.f;
        if (snap) {
            TASK::CLEAR_PED_TASKS_IMMEDIATELY(e, FALSE, FALSE);
            ENTITY::SET_ENTITY_COORDS_NO_OFFSET(e, toGame(f.pos), FALSE, FALSE, FALSE, -1.f);
            ENTITY::SET_ENTITY_HEADING(e, f.rot.z * kPi / 180.f);
        }

        // S3.8: Airborne wildlife (birds / leaping predators) uses direct 3D velocity & attitude guidance instead of
        // ground-clamped TASK_GO_TO_COORD_ANY_MEANS so birds stay in flight.
        const bool airborneAnimal =
            isAnimal && (std::fabs(f.vel.z) > 0.4f || ((desc.flags & kDescLargeAnimal) == 0 && std::fabs(miss.z) > 1.0f));
        if (airborneAnimal) {
            if (error > 4.f) ENTITY::SET_ENTITY_COORDS_NO_OFFSET(e, toGame(f.pos), FALSE, FALSE, FALSE, -1.f);
            ENTITY::SET_ENTITY_ROTATION(e, toGame(rotDegToRad(f.rot)), 2, FALSE);
            const Vec3 pull = snap ? Vec3{} : miss * (error > 2.5f ? 5.f / error : 2.f);
            ENTITY::SET_ENTITY_VELOCITY(e, toGame(f.vel + pull));
            b.lastGait = f.gait;
            return;
        }

        const float speed = length(Vec3{f.vel.x, f.vel.y, 0.f});
        const float missXY = length(Vec3{miss.x, miss.y, 0.f});
        const bool moving = f.gait == Move::Walk || f.gait == Move::Run || f.gait == Move::Sprint || speed > 0.35f;

        // Remote hostile/cop combat replay on Guest: keep weapon equipped, aim smoothly without TASK_STAND_STILL
        // cancelling the aim stance, and emit visual/audible 0-damage shots while Host owns authoritative damage.
        if (!isAnimal && !(f.pedFlags & (kPedFlagDead | kPedFlagRagdoll)) && (f.pedFlags & kPedFlagCombat)) {
            b.combatModeApplied = true;
            if (f.combatWeapon != 0 && nativeExists(kGetSelectedPedWeapon) && nativeExists(kSetCurrentPedWeapon)) {
                const uint32_t held = static_cast<uint32_t>(WEAPON::GET_SELECTED_PED_WEAPON(e));
                if (held != f.combatWeapon && (!b.nextWeaponSyncMs || timeDiff(now, b.nextWeaponSyncMs) >= 0)) {
                    b.nextWeaponSyncMs = now + 180u;
                    if (WEAPON::HAS_PED_GOT_WEAPON(e, f.combatWeapon, 0, FALSE) != FALSE) {
                        b.combatGive.cancel();
                        WEAPON::SET_CURRENT_PED_WEAPON(e, f.combatWeapon, TRUE, 0, FALSE, FALSE, 0);
                        if (nativeExists(kSetPedInfiniteAmmoClip)) WEAPON::SET_PED_INFINITE_AMMO_CLIP(e, TRUE);
                        b.lastCombatWeapon = f.combatWeapon;
                    } else if (b.combatGive.step(e, f.combatWeapon) == SpawnStep::Ready) {
                        WEAPON::SET_CURRENT_PED_WEAPON(e, f.combatWeapon, TRUE, 0, FALSE, FALSE, 0);
                        if (nativeExists(kSetPedInfiniteAmmoClip)) WEAPON::SET_PED_INFINITE_AMMO_CLIP(e, TRUE);
                        b.lastCombatWeapon = f.combatWeapon;
                    }
                }
            }

            const float hdgRad = f.rot.z * (kPi / 180.f);
            const Vec3 fwd{-std::sin(hdgRad), std::cos(hdgRad), 0.f};
            Vec3 aimPos = f.pos + fwd * 18.f + Vec3{0.f, 0.f, 1.35f};
            Entity targetEnt{};
            if (f.combatTarget == CombatTarget::Owner && exists(puppet)) {
                targetEnt = puppet;
            } else if (f.combatTarget == CombatTarget::Peer && exists(localPed)) {
                targetEnt = localPed;
            } else {
                const bool haveL = exists(localPed);
                const bool haveP = exists(puppet);
                if (haveL && haveP) {
                    const float dL = length(f.pos - position(localPed));
                    const float dP = length(f.pos - position(puppet));
                    targetEnt = (dL <= dP) ? localPed : puppet;
                } else if (haveL) {
                    targetEnt = localPed;
                } else if (haveP) {
                    targetEnt = puppet;
                }
            }
            if (targetEnt.valid()) {
                aimPos = position(targetEnt) + Vec3{0.f, 0.f, 0.45f};
            } else if (f.combatTarget == CombatTarget::Owner && length(peerPos) > 1.f) {
                aimPos = peerPos + Vec3{0.f, 0.f, 0.45f};
            }

            const float pace = (f.gait == Move::Sprint) ? 3.f : (f.gait == Move::Run) ? 2.f : moving ? 1.f : 0.f;
            if (!b.nextAimTaskMs || timeDiff(now, b.nextAimTaskMs) >= 0) {
                const Vec3 goTo = moving ? (f.pos + Vec3{f.vel.x, f.vel.y, 0.f} * 0.45f) : f.pos;
                if (nativeExists(kTaskGoToWhileAiming)) {
                    TASK::TASK_GO_TO_COORD_WHILE_AIMING_AT_COORD(e, toGame(goTo), toGame(aimPos), pace, 0.25f, 0, 0,
                                                                 0u, Entity{});
                } else if (moving) {
                    TASK::TASK_GO_TO_COORD_ANY_MEANS(e, toGame(goTo), pace, Entity{}, FALSE, 0, 0.f);
                }
                b.nextAimTaskMs = now + (moving ? 280u : 450u);
            }
            if (nativeExists(kSetPedCanArmIk) && nativeExists(kSetIkTarget)) {
                PED::SET_PED_CAN_ARM_IK(e, TRUE);
                PED::SET_IK_TARGET(e, 4, Entity{}, -1, toGame(aimPos), 0, 180, 220);
                PED::SET_IK_TARGET(e, 1, Entity{}, -1, toGame(aimPos), 0, 180, 220);
            }
            if (!snap && (missXY >= 0.85f || std::fabs(miss.z) > 0.75f)) {
                Vec3 pull = miss * (error > 2.5f ? 5.f / error : 1.8f);
                Vec3 vel = moving ? (f.vel + pull) : pull;
                if (std::fabs(miss.z) <= 0.75f) vel.z = entityVelocity(e).z;
                ENTITY::SET_ENTITY_VELOCITY(e, toGame(vel));
            }
            if ((f.combatFlags & kCombatFlagShooting) != 0 && f.combatWeapon != 0 &&
                nativeExists(kShootSingleBullet) && (!b.nextShotAtMs || timeDiff(now, b.nextShotAtMs) >= 0)) {
                b.nextShotAtMs = now + 220u;
                Vec3 dir = aimPos - (here + Vec3{0.f, 0.f, 1.38f});
                const float dlen = length(dir);
                dir = (dlen > 0.1f) ? (dir * (1.f / dlen)) : fwd;
                const Vec3 muzzle = here + dir * 0.48f + Vec3{0.f, 0.f, 1.38f};
                const uint32_t j = (now >> 4) ^ static_cast<uint32_t>(e.a);
                const float jx = static_cast<float>(static_cast<int>(j & 7u) - 3) * 0.06f;
                const float jy = static_cast<float>(static_cast<int>((j >> 3) & 7u) - 3) * 0.06f;
                const float jz = static_cast<float>(static_cast<int>((j >> 6) & 7u) - 3) * 0.04f;
                const Vec3 shotEnd = aimPos + Vec3{jx, jy, jz};
                // Damage = 0: visual tracer & gunshot sound on Guest only; Host owns authoritative damage.
                MISC::SHOOT_SINGLE_BULLET_BETWEEN_COORDS(toGame(muzzle), toGame(shotEnd), 0, TRUE, f.combatWeapon, e,
                                                         TRUE, -1.f, FALSE);
            }
            b.lastGait = f.gait;
            return;
        }
        if (b.combatModeApplied) {
            b.combatModeApplied = false;
            b.nextShotAtMs = 0;
            b.nextAimTaskMs = 0;
            b.combatGive.cancel();
        }

        if (moving) {
            const float pace = f.gait == Move::Sprint ? 3.f : f.gait == Move::Run ? 2.f : 1.f;
            if (b.lastGait != f.gait || !b.nextTaskMs || timeDiff(now, b.nextTaskMs) >= 0) {
                const Vec3 ahead = f.pos + Vec3{f.vel.x, f.vel.y, 0.f} * 0.5f;
                TASK::TASK_GO_TO_COORD_ANY_MEANS(e, toGame(ahead), pace, Entity{}, FALSE, 0, 0.f);
                b.nextTaskMs = now + 400;
            }
            TASK::SET_PED_DESIRED_MOVE_BLEND_RATIO(e, pace);
            if (!snap && (missXY >= 0.6f || std::fabs(miss.z) > 0.75f)) {
                Vec3 pull = miss * (error > 2.5f ? 5.f / error : 1.8f);
                Vec3 vel = f.vel + pull;
                if (std::fabs(miss.z) <= 0.75f) vel.z = entityVelocity(e).z;
                ENTITY::SET_ENTITY_VELOCITY(e, toGame(vel));
            }
        } else {
            const float targetHdg = f.rot.z * kPi / 180.f;
            const float yawErr = std::fabs(std::remainder(targetHdg - ENTITY::GET_ENTITY_HEADING(e), 2.f * kPi));
            if (!(f.pedFlags & kPedFlagHandsUp) && !snap && b.lastGait == f.gait && missXY <= 0.45f &&
                std::fabs(miss.z) <= 0.75f && yawErr <= 0.55f) {
                b.lastGait = f.gait;
                return;
            }
            if ((b.lastGait == Move::Walk || b.lastGait == Move::Run || b.lastGait == Move::Sprint) &&
                speed < 0.15f && (!b.nextTaskMs || timeDiff(now, b.nextTaskMs) >= 0)) {
                TASK::TASK_STAND_STILL(e, 400);
            }
            TASK::SET_PED_DESIRED_MOVE_BLEND_RATIO(e, 0.f);
            if (!isAnimal && (f.pedFlags & kPedFlagHandsUp) && (!b.nextTaskMs || timeDiff(now, b.nextTaskMs) >= 0)) {
                TASK::TASK_HANDS_UP(e, 1500, Entity{}, -1, 0);
                b.nextTaskMs = now + 900;
            }
            if (!snap && (missXY > 0.5f || std::fabs(miss.z) > 0.75f)) {
                Vec3 pull = miss * (error > 2.f ? 4.f / error : 2.f);
                if (std::fabs(miss.z) <= 0.75f) pull.z = entityVelocity(e).z;
                ENTITY::SET_ENTITY_VELOCITY(e, toGame(pull));
            }
            PED::SET_PED_DESIRED_HEADING(e, targetHdg);
            if (snap || yawErr > 0.55f) {
                ENTITY::SET_ENTITY_HEADING(e, targetHdg);
            }
        }
        b.lastGait = f.gait;
        return;
    }

    // Vehicles, Objects, Pickups (S4.7 type-aware physics profiles).
    const VehicleProfile vprof =
        (kind == Thing::Vehicle && vehTypeProfiles_) ? vehicleProfile(VehicleDetailController::classifyModel(desc.model))
                                                     : VehicleProfile{};
    Vec3 curPos{};
    float curYaw = f.rot.z * (kPi / 180.f);
    bool haveCurSnap = false;
    if (ecs::buildSupported()) {
        ecs::EntitySnapshot snap{};
        if (ecs::readEntitySnapshotSafe(e, snap, true, false)) {
            curPos = Vec3{snap.posX, snap.posY, snap.posZ};
            curYaw = snap.rotZ;
            haveCurSnap = true;
        }
    }
    if (!haveCurSnap) curPos = position(e);
    const Vec3 miss = f.pos - curPos;
    const float error = length(miss);
    // Stationary/parked remote vehicle write-skip: zero spinlock natives when already settled in place!
    if (kind == Thing::Vehicle && !localRidingOrEntering && !(f.seats & 1u) && length(f.vel) < 0.15f && error < 0.25f) {
        const bool eng = (f.vehFlags & kVehFlagEngineOn) != 0;
        const bool lights = (f.vehFlags & kVehFlagLightsOn) != 0;
        const bool siren = (f.vehFlags & kVehFlagSirenOn) != 0;
        const float yawDiff = std::fabs(std::remainder(f.rot.z * (kPi / 180.f) - curYaw, 2.f * kPi));
        if (haveCurSnap && yawDiff < 0.05f && eng == b.lastEngine && lights == b.lastLights && siren == b.lastSiren)
            return;
    }
    // S4.2 + S4.7: raise snap threshold for high-speed aircraft or while local player rides/boards.
    float snapThreshold = kind == Thing::Vehicle ? vprof.snapDistanceM : 8.f;
    if (kind == Thing::Vehicle && localRidingOrEntering) snapThreshold = std::max(snapThreshold, 14.f);
    const bool place = error > snapThreshold || kind == Thing::Pickup || kind == Thing::Object;
    if (place) ENTITY::SET_ENTITY_COORDS_NO_OFFSET(e, toGame(f.pos), FALSE, FALSE, FALSE, -1.f);
    ENTITY::SET_ENTITY_ROTATION(e, toGame(rotDegToRad(f.rot)), 2, FALSE);
    const float maxPull = (kind == Thing::Vehicle && vprof.isAir) ? 14.f : 6.f;
    const float gain = kind == Thing::Vehicle ? vprof.pullGain : 2.f;
    Vec3 pull = place ? Vec3{} : miss * (error * gain > maxPull ? maxPull / error : gain);
    if (kind == Thing::Vehicle) pull.z *= vprof.pullZScale;
    ENTITY::SET_ENTITY_VELOCITY(e, toGame(f.vel + pull));
    if (kind == Thing::Vehicle) {
        ENTITY::SET_ENTITY_ANGULAR_VELOCITY(e, Vector3{});
        if ((f.seats & 1) && !vprof.isAir && !vprof.isWater && ecs::canSetVehicleHandbrake(e))
            VEHICLE::SET_VEHICLE_HANDBRAKE(e, FALSE);
        const bool eng = (f.vehFlags & kVehFlagEngineOn) != 0;
        if (eng != b.lastEngine) {
            VEHICLE::SET_VEHICLE_ENGINE_ON(e, eng ? TRUE : FALSE, TRUE, TRUE);
            b.lastEngine = eng;
        }
        const bool lights = (f.vehFlags & kVehFlagLightsOn) != 0;
        if (lights != b.lastLights) {
            if (nativeExists(kSetVehLightsS46)) VEHICLE::SET_VEHICLE_LIGHTS(e, lights ? 2 : 1);
            b.lastLights = lights;
        }
        const bool siren = (f.vehFlags & kVehFlagSirenOn) != 0;
        if (siren != b.lastSiren) {
            VEHICLE::SET_VEHICLE_SIREN(e, siren ? TRUE : FALSE);
            b.lastSiren = siren;
        }
    }
}

Entity SharedWorld::entityOf(NetId id) const {
    const auto it = bindings_.find(id);
    return (it != bindings_.end() && exists(it->second.ref)) ? it->second.ref : Entity{};
}

SharedWorld::VehicleMeta SharedWorld::vehicleMeta(NetId id) const {
    VehicleMeta m{};
    if (id == 0) return m;
    const auto sit = sync_.items().find(id);
    if (sit == sync_.items().end() || sit->second.desc.kind != Thing::Vehicle) return m;
    const auto& s = sit->second;
    m.known = true;
    m.mine = s.mine;
    m.pinned = s.pinned;
    m.asking = s.asking;
    m.engineOn = (s.frame.vehFlags & kVehFlagEngineOn) != 0;
    m.seatsMask = s.frame.seats;
    const auto bit = bindings_.find(id);
    if (bit != bindings_.end() && exists(bit->second.ref)) {
        m.ref = bit->second.ref;
        const int maxP = std::clamp(VEHICLE::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(m.ref), 0, 15);
        m.maxPassengers = static_cast<int8_t>(maxP);
        uint16_t liveMask = 0;
        for (int i = 0; i <= maxP; ++i) {
            if (VEHICLE::GET_PED_IN_VEHICLE_SEAT(m.ref, i - 1).valid()) liveMask |= static_cast<uint16_t>(1u << i);
        }
        m.seatsMask |= liveMask;
        if (VEHICLE::GET_IS_VEHICLE_ENGINE_RUNNING(m.ref)) m.engineOn = true;
    }
    return m;
}

bool SharedWorld::requestVehicleOwnership(Link& link, NetId id, uint32_t now) {
    if (id == 0) return false;
    auto it = bindings_.find(id);
    if (it == bindings_.end() || !exists(it->second.ref)) return false;
    if (it->second.asked && timeDiff(now, it->second.asked) < 500) return false;
    if (sync_.request(link, id)) {
        it->second.asked = now;
        return true;
    }
    return false;
}

bool SharedWorld::markPersonalVehicle(NetId id) {
    if (id == 0) return false;
    const auto* s = sync_.find(id);
    if (!s || !s->mine || s->desc.kind != Thing::Vehicle) return false;
    sync_.promote(id, EntityPriority::PlayerVehicle, false);
    if ((s->desc.flags & kDescPersonalVehicle) != 0) return true;
    Description updated = s->desc;
    updated.flags |= kDescPersonalVehicle;
    return sync_.updateDescription(id, std::move(updated));
}

bool SharedWorld::promoteEntity(NetId id, EntityPriority minPriority) {
    return id != 0 && sync_.promote(id, minPriority, false);
}

bool SharedWorld::readVehicleDescription(Entity veh, Description& out) const {
    if (!exists(veh) || !ENTITY::IS_ENTITY_A_VEHICLE(veh)) return false;
    out = readDescription(veh, Thing::Vehicle, false);
    if (out.model == 0) return false;
    out.flags |= kDescPersonalVehicle;
    sanitizeDescription(out);
    return true;
}

bool SharedWorld::summonVehicle(const Description& desc, Vec3 pos, float headingRad, uint32_t now, Link* evictLink,
                                SummonDone done) {
    if (summonDone_ || !done || desc.kind != Thing::Vehicle || !allowedModel(desc)) return false;
    summonDesc_ = desc;
    summonPos_ = pos;
    summonHeading_ = headingRad;
    summonEvict_ = evictLink;
    summonDone_ = std::move(done);
    stepSummon(now);
    return true;
}

void SharedWorld::stepSummon(uint32_t now) {
    if (!summonDone_) return;
    Entity veh{};
    const SpawnStep step =
        summonSpawn_.step(Thing::Vehicle, summonDesc_.model, toGame(summonPos_), summonHeading_, veh);
    if (step == SpawnStep::Pending) return;
    const SummonDone done = std::exchange(summonDone_, nullptr);
    if (step == SpawnStep::Failed || !exists(veh)) {
        done(Entity{}, 0);
        return;
    }
    VEHICLE::SET_VEHICLE_ON_GROUND_PROPERLY(veh, FALSE, 0, FALSE);
    ENTITY::SET_ENTITY_AS_MISSION_ENTITY(veh, TRUE, TRUE);
    applyDescription(veh, summonDesc_, nullptr);
    const NetId id = adopt(veh, Thing::Vehicle, now, EntityPriority::PlayerVehicle, false, summonEvict_);
    if (id != 0) markPersonalVehicle(id);
    done(veh, id);
}

void SharedWorld::classifyPickup(uint64_t model, PickupMeta& out) const {
    out.kind = PickupKind::GenericProp;
    out.itemHash = static_cast<uint32_t>(model & 0xFFFFFFFFull);
    out.amount = 1;
    // Infer typed pickup category from spawnlist prop name when known (safe fallback: GenericProp).
    for (const auto& shelf : kProps) {
        for (int i = 0; i < shelf.count; ++i) {
            const auto& group = shelf.groups[i];
            for (int j = 0; j < group.count; ++j) {
                if (group.models[j].key != model) continue;
                const char* n = group.models[j].name;
                if (!n) return;
                std::string low(n);
                std::transform(low.begin(), low.end(), low.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (low.find("cash") != std::string::npos || low.find("money") != std::string::npos ||
                    low.find("wallet") != std::string::npos || low.find("gold") != std::string::npos) {
                    out.kind = PickupKind::Cash;
                    out.amount = 100;
                } else if (low.find("med") != std::string::npos || low.find("health") != std::string::npos ||
                           low.find("firstaid") != std::string::npos) {
                    out.kind = PickupKind::Health;
                    out.amount = 50;
                } else if (low.find("armour") != std::string::npos || low.find("armor") != std::string::npos ||
                           low.find("vest") != std::string::npos) {
                    out.kind = PickupKind::Armour;
                    out.amount = 50;
                } else if (low.find("ammo") != std::string::npos || low.find("mag") != std::string::npos) {
                    out.kind = PickupKind::Ammo;
                    out.amount = 30;
                }
                return;
            }
        }
    }
}

bool SharedWorld::lookupOwnedPickup(NetId id, PickupMeta& out) const {
    out = {};
    const auto* s = sync_.find(id);
    if (!s || !s->mine || s->desc.kind != Thing::Pickup) return false;
    const auto it = bindings_.find(id);
    out.owned = true;
    classifyPickup(s->desc.model, out);
    out.pos = (it != bindings_.end() && exists(it->second.ref)) ? position(it->second.ref) : s->frame.pos;
    return true;
}

bool SharedWorld::removeById(Link& link, NetId id) {
    const auto it = bindings_.find(id);
    if (it != bindings_.end()) {
        release(it->second, true);
        bindings_.erase(it);
    }
    return sync_.remove(link, id);
}

void SharedWorld::forEachProp(
    const std::function<void(NetId, Thing, bool mine, bool visible, Entity, const Description&, Vec3)>& fn) const {
    if (!fn) return;
    for (const auto& [id, s] : sync_.items()) {
        if (s.desc.kind != Thing::Pickup && s.desc.kind != Thing::Object) continue;
        const auto it = bindings_.find(id);
        const Entity ref = it != bindings_.end() ? it->second.ref : Entity{};
        fn(id, s.desc.kind, s.mine, s.visible, ref, s.desc, s.frame.pos);
    }
}

void SharedWorld::forEachOwned(const std::function<void(NetId, Thing, Entity, Vec3)>& fn) const {
    if (!fn) return;
    for (const auto& [id, s] : sync_.items()) {
        if (!s.mine) continue;
        const auto it = bindings_.find(id);
        if (it == bindings_.end() || !exists(it->second.ref)) continue;
        fn(id, s.desc.kind, it->second.ref, position(it->second.ref));
    }
}

void SharedWorld::forEachVehicle(const std::function<void(NetId, bool mine, Entity, uint64_t model)>& fn) const {
    if (!fn) return;
    for (const auto& [id, s] : sync_.items()) {
        if (s.desc.kind != Thing::Vehicle) continue;
        if (!s.mine && !s.visible) continue;
        const auto it = bindings_.find(id);
        if (it == bindings_.end() || !exists(it->second.ref)) continue;
        fn(id, s.mine, it->second.ref, s.desc.model);
    }
}

void SharedWorld::setVehicleDetailOptions(bool typeProfiles, bool liveAppearance,
                                          std::function<void()> onAppearanceUpdate) {
    vehTypeProfiles_ = typeProfiles;
    vehLiveAppearance_ = liveAppearance;
    onAppearanceUpdate_ = std::move(onAppearanceUpdate);
}

void SharedWorld::forEachRemotePed(const std::function<void(NetId, Entity, Vec3)>& fn) const {
    if (!fn) return;
    for (const auto& [id, s] : sync_.items()) {
        if (s.mine || !s.visible || s.desc.kind != Thing::Ped) continue;
        const auto it = bindings_.find(id);
        if (it == bindings_.end() || !exists(it->second.ref)) continue;
        if (it->second.killedConfirmed || it->second.deadApplied) continue;
        fn(id, it->second.ref, position(it->second.ref));
    }
}

bool SharedWorld::applyRemotePedDamage(NetId id, float effectiveDamage, uint32_t weapon, int32_t /*bone*/,
                                       Vec3 impulse, Entity attacker, bool& outKilled, Vec3& outPos, bool& outIsCop) {
    outKilled = false;
    outPos = {};
    outIsCop = false;
    const auto* s = sync_.find(id);
    auto it = bindings_.find(id);
    if (!s || !s->mine || s->desc.kind != Thing::Ped || it == bindings_.end() || !exists(it->second.ref))
        return false;
    const Entity ped = it->second.ref;
    if (PED::IS_PED_A_PLAYER(ped) || PERSCHAR::_GET_PERSCHAR_INDEX_FROM_PED_INDEX(ped).valid()) return false;

    sync_.promote(id, EntityPriority::Interacted, false);
    const bool wasDead = PED::IS_PED_DEAD_OR_DYING(ped, TRUE) != FALSE || ENTITY::IS_ENTITY_DEAD(ped) != FALSE;
    outPos = position(ped);
    outIsCop = ecs::isPedACopSafe(ped);
    if (wasDead) return false;  // no second crime for shooting at a body

    const int intDmg = std::clamp(static_cast<int>(std::lround(effectiveDamage)), 1, 2000);
    const int hpBefore = ENTITY::GET_ENTITY_HEALTH(ped);
    const Entity instigator = exists(attacker) ? attacker : Entity{};
    if (nativeExists(kApplyDamageToPed)) {
        PED::APPLY_DAMAGE_TO_PED(ped, intDmg, 0, instigator, FALSE, weapon);
    }
    const int hpAfter = ENTITY::GET_ENTITY_HEALTH(ped);
    bool deadNow = PED::IS_PED_DEAD_OR_DYING(ped, TRUE) != FALSE || ENTITY::IS_ENTITY_DEAD(ped) != FALSE || hpAfter <= 0;
    if (!deadNow && hpAfter >= hpBefore) {
        const int targetHp = std::max(0, hpBefore - intDmg);
        ENTITY::SET_ENTITY_HEALTH(ped, targetHp, instigator, FALSE, FALSE);
        deadNow = targetHp == 0 || PED::IS_PED_DEAD_OR_DYING(ped, TRUE) != FALSE;
    }
    if (!deadNow && intDmg >= 1000) {  // dead on the partner's screen: no armour or limit keeps this one up
        ENTITY::SET_ENTITY_HEALTH(ped, 0, instigator, FALSE, FALSE);
        deadNow = true;
    }
    if (deadNow) {
        outKilled = true;
        it->second.wasAlive = false;
        PED::SET_PED_CAN_RAGDOLL(ped, TRUE);
        if (nativeExists(kApplyForceToEntity) && length(impulse) > 0.1f) {
            const float mag = length(impulse);
            const Vec3 clamped = mag > 12.f ? impulse * (12.f / mag) : impulse;
            ENTITY::APPLY_FORCE_TO_ENTITY(ped, 1, toGame(clamped), Vector3{}, 0, FALSE, FALSE, TRUE, FALSE, TRUE);
        }
    }
    return true;
}

bool SharedWorld::applyPedKilledConfirmation(NetId id, Vec3 deathPos, Vec3 impulse) {
    const auto* s = sync_.find(id);
    auto it = bindings_.find(id);
    if (!s || s->mine || s->desc.kind != Thing::Ped || it == bindings_.end() || !exists(it->second.ref)) return false;
    const Entity ped = it->second.ref;
    if (PED::IS_PED_A_PLAYER(ped) || PERSCHAR::_GET_PERSCHAR_INDEX_FROM_PED_INDEX(ped).valid()) return false;

    auto& b = it->second;
    b.killedConfirmed = true;
    if (!b.deadApplied) {
        ENTITY::SET_ENTITY_INVINCIBLE(ped, FALSE);
        PED::SET_PED_CAN_RAGDOLL(ped, TRUE);
        if (length(deathPos - position(ped)) > 4.f)
            ENTITY::SET_ENTITY_COORDS_NO_OFFSET(ped, toGame(deathPos), FALSE, FALSE, FALSE, -1.f);
        ENTITY::SET_ENTITY_HEALTH(ped, 0, Entity{}, FALSE, FALSE);
        if (nativeExists(kApplyForceToEntity) && length(impulse) > 0.1f) {
            const float mag = length(impulse);
            const Vec3 clamped = mag > 12.f ? impulse * (12.f / mag) : impulse;
            ENTITY::APPLY_FORCE_TO_ENTITY(ped, 1, toGame(clamped), Vector3{}, 0, FALSE, FALSE, TRUE, FALSE, TRUE);
        }
        b.deadApplied = true;
    }
    return true;
}

bool SharedWorld::applyMeleeImpulseOnPed(NetId id, Vec3 impulse, bool takedown) {
    const auto* s = sync_.find(id);
    auto it = bindings_.find(id);
    if (!s || !s->mine || s->desc.kind != Thing::Ped || it == bindings_.end() || !exists(it->second.ref))
        return false;
    const Entity ped = it->second.ref;
    if (PED::IS_PED_A_PLAYER(ped) || PERSCHAR::_GET_PERSCHAR_INDEX_FROM_PED_INDEX(ped).valid()) return false;
    sync_.promote(id, EntityPriority::Interacted, false);
    PED::SET_PED_CAN_RAGDOLL(ped, TRUE);
    if (nativeExists(kApplyForceToEntity) && length(impulse) > 0.1f) {
        const float cap = takedown ? 10.f : 6.f;
        const float mag = length(impulse);
        const Vec3 clamped = mag > cap ? impulse * (cap / mag) : impulse;
        ENTITY::APPLY_FORCE_TO_ENTITY(ped, 1, toGame(clamped), Vector3{}, 0, FALSE, FALSE, TRUE, FALSE, TRUE);
    }
    return true;
}

void SharedWorld::adoptInteractedObject(Entity obj, uint32_t now, Link* evictLink) {
    if (!cfg_.enabled || !exists(obj) || !ENTITY::IS_ENTITY_AN_OBJECT(obj) || idOf(obj) != 0) return;
    const Thing kind = objectKind(obj);
    // Adopt pickups and dynamic/mission objects that the player directly interacted with.
    const bool dynamicOrPickup = kind == Thing::Pickup || ENTITY::IS_ENTITY_A_MISSION_ENTITY(obj) != FALSE ||
                                 (nativeExists(kIsDynamicObject) && OBJECT::_IS_DYNAMIC_OBJECT(obj) != FALSE);
    if (!dynamicOrPickup) return;
    adopt(obj, kind, now, kind == Thing::Pickup ? EntityPriority::Interacted : EntityPriority::Prop, false, evictLink);
}

Entity SharedWorld::interactionObject(NetId id) const {
    const auto* s = sync_.find(id);
    const auto it = bindings_.find(id);
    if (!s || !s->visible || (s->desc.kind != Thing::Object && s->desc.kind != Thing::Pickup) ||
        it == bindings_.end() || !exists(it->second.ref))
        return {};
    return it->second.ref;
}

NetId SharedWorld::idOf(Entity e) const {
    if (!e.valid()) return 0;
    const auto it = byEntity_.find(e);
    return it != byEntity_.end() ? it->second : 0;
}

std::string SharedWorld::handoverState(NetId id) const {
    const auto* s = sync_.find(id);
    if (!s) return "unknown here";
    char b[200];
    std::snprintf(b, sizeof(b), "here: mine %d, shown %d, pinned %d, may go %d, seats %X, confirming %d, personal lock %d, sampled %u", s->mine ? 1 : 0,
                  s->visible ? 1 : 0, s->pinned ? 1 : 0, s->transferable ? 1 : 0, unsigned(s->frame.seats), s->confirming ? 1 : 0,
                  personalLockId_ == id ? 1 : 0, unsigned(s->frame.timeMs));
    return b;
}

NetId SharedWorld::adopt(Entity e, Thing kind, uint32_t now, EntityPriority priority, bool mission, Link* evictLink) {
    return adoptCore(e, kind, now, priority, mission, evictLink, true);
}

NetId SharedWorld::adoptCore(Entity e, Thing kind, uint32_t now, EntityPriority priority, bool mission, Link* evictLink,
                             bool allowHeavyDesc) {
    if (!cfg_.enabled || !exists(e) || e == activeLocalPed()) return 0;
    if (const auto id = idOf(e)) return id;
    if (kind == Thing::Vehicle ? !ENTITY::IS_ENTITY_A_VEHICLE(e) :
        kind == Thing::Ped     ? (!ENTITY::IS_ENTITY_A_PED(e) || PED::IS_PED_A_PLAYER(e)) :
                                 !ENTITY::IS_ENTITY_AN_OBJECT(e))
        return 0;
    Description d = readDescription(e, kind, mission, allowHeavyDesc);
    if (!allowedModel(d)) return 0;
    Binding b;
    b.ref = e;
    b.isAnimal = (kind == Thing::Ped) && ((d.flags & kDescAnimal) != 0);
    const bool lightAmb = priority == EntityPriority::Ambient;
    EntityFrame f = readFrame(e, kind, now, true, lightAmb, &b);
    const auto id = sync_.add(d, f, priority, evictLink);
    if (id) {
        const uint32_t stagger = (static_cast<uint32_t>(id) * 37u) % 250u;
        b.sampled = now;
        b.pos = f.pos;
        b.lastFrame = f;
        b.nextSlowFlags = now + (lightAmb ? 450u : 200u) + stagger;
        b.nextValidate = now + 500u + stagger;
        b.wasAlive = (kind == Thing::Ped) && ((f.pedFlags & kPedFlagDead) == 0);
        b.appliedDescVersion = 1;
        const bool isDeferredHeavy =
            !allowHeavyDesc && ((kind == Thing::Vehicle && vehicleLooks_) ||
                                (kind == Thing::Ped && cfg_.appearance && !(d.flags & kDescAnimal)));
        b.needsFullDesc = isDeferredHeavy;
        b.nextDescPoll = isDeferredHeavy ? now : (now + 2000u + stagger);
        bindings_[id] = b;
        indexBind(id, e);
        if (cfg_.probe) {
            char line[224];
            std::snprintf(line, sizeof(line),
                          "LuzLink: entity adopt id=%u kind=%u model=%016llX mission=%d mods=%zu kits=%zu deferred=%d",
                          unsigned(id), unsigned(kind), static_cast<unsigned long long>(d.model),
                          mission ? 1 : 0, d.modItems.size(), d.kits.size(), isDeferredHeavy ? 1 : 0);
            logLine(line);
        }
    }
    return id;
}

bool applyVehicleModsBridge(Vehicle v, uint32_t presetHash, const std::vector<uint32_t>& items, uint8_t dirt) {
    if (!exists(v)) return false;
    bool ok = true;
    if (presetHash != 0 || !items.empty()) ok = applyVehMods(v, presetHash, items);
    if (nativeExists(kSetVehicleDirtLevel))
        VEHICLE::SET_VEHICLE_DIRT_LEVEL(v, std::clamp(dirt / 255.f, 0.f, 1.f));
    return ok;
}

// What a car should look like and what it looks like: the first few, and police cars on a count of their own.
void SharedWorld::logLooks(const char* whose, NetId id, Entity e, const Description& want, uint32_t base, uint32_t preset,
                           int items, unsigned missing, unsigned tries) {
    const bool law = nativeExists(kIsLawEnforcementVehicle) && ecs::canQueryLawVehicle(e) &&
                     VEHICLE::_IS_LAW_ENFORCEMENT_VEHICLE(e) != FALSE;
    int& left = law ? lawLooksLeft_ : looksLeft_;
    // Every police model twice, however many came before it.
    const bool fresh = law && lawModelsLogged_[want.model]++ < 2;
    if (left <= 0 && !fresh) return;
    if (left > 0) --left;
    char line[256];
    std::snprintf(line, sizeof(line),
                  "LuzLink: looks (%s): car %u model %016llX%s: base %08X/%08X, preset %08X/%08X, parts %zu/%d, %u missing, "
                  "put on again %u times",
                  whose, unsigned(id), static_cast<unsigned long long>(want.model), law ? " POLICE" : "", want.baseItem, base,
                  want.presetHash, preset, want.modItems.size(), items, missing, tries);
    shareLog(line);
}

void SharedWorld::dropSpawn(Binding& b) {
    b.combatGive.cancel();
    if (b.spawnTask == 0) return;
    if (auto cfn = bridge().cancelSpawn) cfn(b.spawnTask);  // LuzHook deletes what it creates after all
    b.spawnTask = 0;
    b.spawnModel = 0;
}

void SharedWorld::release(Binding& b, bool remoteGone) {
    dropSpawn(b);
    if (b.ref.valid()) {
        indexUnbind(b.ref);
        // The car this player sits in or stands on stays, whatever became of it on the partner's side.
        bool keep = exists(b.ref) && (b.ref == playerCar() ||
                                      (ENTITY::IS_ENTITY_A_VEHICLE(b.ref) && standsOn(activeLocalPed(), b.ref)));
        if (!keep && exists(b.ref) && ENTITY::IS_ENTITY_A_PED(b.ref) &&
            PED::IS_PED_IN_ANY_VEHICLE(b.ref, FALSE, FALSE, FALSE)) {
            // Whoever sits in such a car stays with it.
            const Entity in = PED::GET_VEHICLE_PED_IS_USING(b.ref, FALSE);
            keep = in.valid() && (standsOn(activeLocalPed(), in) ||
                                  std::any_of(leftBehind_.begin(), leftBehind_.end(),
                                              [&](const auto& l) { return l.first == in; }));
        }
        if (keep) {
            // Not handed back to the game yet, which with traffic turned down here takes it away at once.
            ENTITY::SET_ENTITY_INVINCIBLE(b.ref, FALSE);
            leftBehind_.push_back({b.ref, b.created});
            if (ENTITY::IS_ENTITY_A_VEHICLE(b.ref))
                logLine("LuzLink: a car of the partner's is gone there, but you are on it: it stays");
        } else if (b.created) {
            deleteEntity(b.ref);
        } else if (b.handedAway && exists(b.ref)) {
            if (remoteGone) {
                // Ex-native entity handed to partner and later hidden/deleted remotely: remove duplicate cleanly.
                deleteEntity(b.ref);
            } else {
                // Session reset/leave: restore native entity back to normal game simulation.
                ENTITY::SET_ENTITY_INVINCIBLE(b.ref, FALSE);
                if (ENTITY::IS_ENTITY_A_PED(b.ref)) {
                    PED::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(b.ref, FALSE);
                    PED::SET_PED_CAN_RAGDOLL(b.ref, TRUE);
                }
                ENTITY::SET_ENTITY_AS_NO_LONGER_NEEDED(reinterpret_cast<uint64_t>(&b.ref));
            }
        }
    }
    b = {};
}

void SharedWorld::restoreDensityCaps() {
    if (nativeExists(kSetVehicleDensityMultiplierCap))
        VEHICLE::_SET_VEHICLE_DENSITY_MULTIPLIER_CAP(1.f);
    if (nativeExists(kClearAmbientVehicleRangeMultiplier))
        VEHICLE::_CLEAR_AMBIENT_VEHICLE_RANGE_MULTIPLIER();
    if (nativeExists(kClearParkedVehicleDensityMultiplier))
        VEHICLE::_CLEAR_PARKED_VEHICLE_DENSITY_MULTIPLIER();
    if (nativeExists(kSetMaxAmbientPedDensityMultiplier))
        POPULATION::_SET_MAX_AMBIENT_PED_DENSITY_MULTIPLIER(1.f);
    capsSuppressed_ = false;
    appliedVehCap_ = 1.f;
    appliedPedCap_ = 1.f;
    nextCapRefresh_ = 0;
}

void SharedWorld::applyDensityCaps(uint32_t now) {
    if (pop_.suppressionActive()) {
        const float vehCap = std::clamp(pop_.targetVehCap(), 0.f, 1.f);
        const float pedCap = std::clamp(pop_.targetPedCap(), 0.f, 1.f);
        const bool needPersistent = !capsSuppressed_ || std::fabs(vehCap - appliedVehCap_) > 0.01f ||
                                    std::fabs(pedCap - appliedPedCap_) > 0.01f ||
                                    (!nextCapRefresh_ || timeDiff(now, nextCapRefresh_) >= 0);
        if (needPersistent) {
            if (nativeExists(kSetVehicleDensityMultiplierCap))
                VEHICLE::_SET_VEHICLE_DENSITY_MULTIPLIER_CAP(vehCap);
            if (nativeExists(kSetMaxAmbientPedDensityMultiplier))
                POPULATION::_SET_MAX_AMBIENT_PED_DENSITY_MULTIPLIER(pedCap);
            capsSuppressed_ = true;
            appliedVehCap_ = vehCap;
            appliedPedCap_ = pedCap;
            nextCapRefresh_ = now + 2000;
        }
        // Per-tick belt-and-suspenders (covers scenario peds & road multipliers on script ticks).
        if (nativeExists(kSetVehicleDensityThisFrame)) VEHICLE::SET_VEHICLE_DENSITY_MULTIPLIER_THIS_FRAME(vehCap);
        if (nativeExists(kSetRandomVehicleDensityThisFrame))
            VEHICLE::SET_RANDOM_VEHICLE_DENSITY_MULTIPLIER_THIS_FRAME(vehCap);
        if (nativeExists(kSetParkedVehicleDensityThisFrame))
            VEHICLE::SET_PARKED_VEHICLE_DENSITY_MULTIPLIER_THIS_FRAME(vehCap);
        if (nativeExists(kSetVehicleDensityOnRoadsThisFrame))
            VEHICLE::_SET_VEHICLE_DENSITY_MULTIPLIER_ON_ROADS_THIS_FRAME(vehCap);
        if (nativeExists(kSetPedDensityThisFrame)) PED::SET_PED_DENSITY_MULTIPLIER_THIS_FRAME(pedCap);
        if (nativeExists(kSetAmbientPedDensityThisFrame))
            PED::_SET_AMBIENT_PED_DENSITY_MULTIPLIER_THIS_FRAME(pedCap);
        if (nativeExists(kSetScenarioPedDensityThisFrame))
            PED::SET_SCENARIO_PED_DENSITY_MULTIPLIER_THIS_FRAME(pedCap);
    } else if (capsSuppressed_) {
        restoreDensityCaps();
    }
}

void SharedWorld::releaseAllAmbient(Link& link) {
    std::vector<NetId> drop;
    for (const auto& [id, s] : sync_.items()) {
        if (s.mine && s.priority == EntityPriority::Ambient) drop.push_back(id);
    }
    uint32_t released = 0;
    for (NetId id : drop) {
        if (sync_.remove(link, id)) {
            auto it = bindings_.find(id);
            if (it != bindings_.end()) {
                dropSpawn(it->second);
                indexUnbind(it->second.ref);
                bindings_.erase(it);  // native host entities stay alive in host world (created == false)
            }
            ++released;
        }
    }
    if (released > 0) {
        pop_.noteTrimmed(released);
        if (pop_.config().probe) {
            char line[128];
            std::snprintf(line, sizeof(line), "LuzLink: traffic (S3.3): released %u ambient entities on split",
                          released);
            logLine(line);
        }
    }
}

std::vector<SharedWorld::FoundCar> SharedWorld::findCars(Entity me, Entity car, Vec3 here, Vec3 other, uint32_t now) {
    std::vector<FoundCar> out;
    trafficSeen_ = {};
    if (swissScanner_.ready()) {
        const auto& hits = swissScanner_.vehicles();
        out.reserve(hits.size() + 32);
        for (const auto& h : hits)
            if (h.entity != car) out.push_back({h.entity, Vec3{h.posX, h.posY, h.posZ}, h.popType, h.isMission, false});
    }
    trafficSeen_.scanned = static_cast<unsigned>(out.size());
    std::array<Entity, 32> nearBuf{};
    const int n = scanNearby(me, true, nearBuf.data(), static_cast<int>(nearBuf.size()));
    const size_t known = out.size();
    for (int i = 0; i < n && i < static_cast<int>(nearBuf.size()); ++i) {
        const Entity v = nearBuf[static_cast<size_t>(i)];
        if (!v.valid() || v == car) continue;
        if (std::any_of(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(known),
                        [&](const FoundCar& f) { return f.ref == v; }))
            continue;
        if (!exists(v)) continue;
        const uint32_t pt = nativeExists(kGetEntityPopulationType)
                                ? static_cast<uint32_t>(ENTITY::GET_ENTITY_POPULATION_TYPE(v)) : 0u;
        out.push_back({v, position(v), pt, ENTITY::IS_ENTITY_A_MISSION_ENTITY(v) != FALSE, false});
        ++trafficSeen_.extra;
    }
    for (auto& f : out) {
        f.moving = motion_.look(f.ref.a * 0x9E3779B97F4A7C15ull ^ f.ref.b, f.pos, now);
        if (!f.moving) continue;
        ++trafficSeen_.moving;
        if (idOf(f.ref) != 0) ++trafficSeen_.movingShared;
        else trafficSeen_.closest = std::min(trafficSeen_.closest, static_cast<unsigned>(length(f.pos - here)));
    }
    motion_.prune(now);
    // Moving cars first, the closest to either player before the others.
    auto nearest = [&](const FoundCar& f) { return std::min(length(f.pos - here), length(f.pos - other)); };
    std::stable_sort(out.begin(), out.end(), [&](const FoundCar& a, const FoundCar& b) {
        if (a.moving != b.moving) return a.moving;
        return nearest(a) < nearest(b);
    });
    return out;
}

void SharedWorld::tickHostAmbient(Link& link, uint32_t now, uint8_t ambPhase, Entity me, Vec3 here, Vec3 peerPos,
                                  Entity car, Entity puppet, Entity secondary,
                                  const std::function<bool(Entity)>& bodyOwns, int& adoptionsThisTick,
                                  int& heavyDescThisTick, int maxAdoptions, int maxHeavyDesc, uint8_t effectiveBudget) {
    const uint8_t budget = effectiveBudget;

    // 1. Trim excess ambient entities if Pacer throttled or budget dropped.
    const auto trimIds = PopulationController::selectAmbientTrim(sync_, here, peerPos, budget);
    uint32_t trimmed = 0;
    for (NetId id : trimIds) {
        if (sync_.remove(link, id)) {
            auto it = bindings_.find(id);
            if (it != bindings_.end()) {
                dropSpawn(it->second);
                indexUnbind(it->second.ref);
                bindings_.erase(it);
            }
            ++trimmed;
        }
    }
    if (trimmed > 0) {
        pop_.noteTrimmed(trimmed);
        if (pop_.config().probe) {
            char line[128];
            std::snprintf(line, sizeof(line), "LuzLink: traffic (S3.3): trimmed %u ambient entities (budget=%u)",
                          trimmed, unsigned(budget));
            logLine(line);
        }
    }

    if (adoptionsThisTick >= maxAdoptions) return;

    // 2. Lock-free Swiss-table ambient discovery (no 32-entity cap, 0 GET_PED_NEARBY spinlock calls; fallback to scanNearby).
    struct RefCandidate {
        Entity ref{};
        std::array<Entity, 4> occRefs{};
        uint8_t occCount = 0;
    };
    std::vector<AmbientCandidate> cands;
    std::vector<RefCandidate> refs;
    cands.reserve(64);
    refs.reserve(64);

    static constexpr int kMaxAmbientInspect = 64;  // lock-free ECS scan covers visible-radius traffic fast
    // Who sits in a car does not keep it off the partner's road, unless it is one of the players. Named characters
    // and mission peds drive traffic too, and a driver can be shared already: such a car used to be passed over whole.
    enum class Rider { Take, Leave, Player };
    auto riderOf = [&](Entity occ) {
        if (occ == me || occ == puppet || (secondary.valid() && occ == secondary) || (bodyOwns && bodyOwns(occ)) ||
            PED::IS_PED_A_PLAYER(occ))
            return Rider::Player;
        const uint64_t m = modelOfFast(occ);
        if (m == kLeadA || m == kLeadB) return Rider::Player;
        return idOf(occ) != 0 || ENTITY::IS_ENTITY_A_MISSION_ENTITY(occ) || PED::IS_PED_DEAD_OR_DYING(occ, TRUE)
                   ? Rider::Leave : Rider::Take;
    };
    // The game puts many drivers into their cars only after these are shared: take them in then.
    std::vector<Entity> lateRiders;
    if (ambPhase == 0) {
        const auto found = findCars(me, car, here, peerPos, now);
        // Every moving car each time, then the others that are not shared yet, the closest first.
        int looked = 0;
        for (const FoundCar& f : found) {
            const Entity v = f.ref;
            if (const NetId vid = idOf(v)) {
                const auto* s = sync_.find(vid);
                if (!s || !s->mine || s->priority != EntityPriority::Ambient || lateRiders.size() >= 12 || !exists(v))
                    continue;
                // The driver's seat of a moving car is looked at itself, what is known of the others may be old.
                for (int seat = -1; seat < 3; ++seat) {
                    if (!(s->frame.seats & (1u << (seat + 1))) && !(seat == -1 && f.moving)) continue;
                    const Entity occ = VEHICLE::GET_PED_IN_VEHICLE_SEAT(v, seat);
                    if (occ.valid() && idOf(occ) == 0 && exists(occ) && riderOf(occ) == Rider::Take)
                        lateRiders.push_back(occ);
                }
                continue;
            }
            if (!f.moving) {
                if (looked >= kMaxAmbientInspect) break;
                if (length(f.pos - here) > pop_.config().enterDist) continue;
                ++looked;
            }
            if (f.mission) {
                ++trafficSeen_.mission;
                continue;
            }
            if (!exists(v)) continue;
            const Entity drv = VEHICLE::GET_PED_IN_VEHICLE_SEAT(v, -1);
            const bool driven = drv.valid() && exists(drv);
            if (!PopulationController::isAmbientPopType(f.popType)) {
                ++trafficSeen_.unknownType;
                if (f.popType != 0u || (!driven && !f.moving)) continue;
            }
            if (isProtected(v, me, puppet, secondary, bodyOwns) || ENTITY::IS_ENTITY_DEAD(v)) continue;

            RefCandidate rc;
            rc.ref = v;
            bool playerIn = false;
            const float speed = ENTITY::GET_ENTITY_SPEED(v);
            if (driven) {
                const Rider who = riderOf(drv);
                if (who == Rider::Player) playerIn = true;
                else if (who == Rider::Take) rc.occRefs[rc.occCount++] = drv;
            }
            if (!playerIn && (driven || f.moving || speed >= 0.25f)) {
                const int maxPass = std::clamp(VEHICLE::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(v), 0, 3);
                for (int seat = 0; seat < maxPass; ++seat) {
                    const Entity occ = VEHICLE::GET_PED_IN_VEHICLE_SEAT(v, seat);
                    if (!occ.valid() || !exists(occ)) continue;
                    const Rider who = riderOf(occ);
                    if (who == Rider::Player) {
                        playerIn = true;
                        break;
                    }
                    if (who == Rider::Take && rc.occCount < rc.occRefs.size()) rc.occRefs[rc.occCount++] = occ;
                }
            }
            if (playerIn) {
                ++trafficSeen_.player;
                continue;
            }
            AmbientCandidate ac;
            ac.kind = Thing::Vehicle;
            ac.pos = f.pos;
            ac.occupants = rc.occCount;
            ac.moving = f.moving || speed > 1.f;
            ac.parked = !driven && !ac.moving && speed < 0.25f;
            if (ac.moving) {
                ++trafficSeen_.offered;
                if (speed > 1.f) ++trafficSeen_.ownSpeed;
                if (!driven) ++trafficSeen_.noDriver;
            }
            cands.push_back(ac);
            refs.push_back(rc);
        }
    } else {
        if (swissScanner_.ready()) {
            const auto& hits = swissScanner_.peds();
            const int total = static_cast<int>(hits.size());
            const int limit = std::min(total, kMaxAmbientInspect);
            const int start = total > 0 ? (ambPedCursor_ % total) : 0;
            if (total > 0) ambPedCursor_ = static_cast<uint16_t>((start + limit) % total);
            for (int step = 0; step < limit; ++step) {
                const auto& h = hits[static_cast<size_t>((start + step) % total)];
                const Entity p = h.entity;
                if (h.isMission || !PopulationController::isAmbientPopType(h.popType) || idOf(p)) continue;
                if (!exists(p) || isProtected(p, me, puppet, secondary, bodyOwns)) continue;
                if (PED::IS_PED_DEAD_OR_DYING(p, TRUE)) continue;
                if (PED::IS_PED_IN_ANY_VEHICLE(p, FALSE, FALSE, FALSE)) {
                    // Taken in with their car as a rule. Whoever was missed then, or got in later, is taken in here.
                    const Entity in = PED::GET_VEHICLE_PED_IS_USING(p, FALSE);
                    const NetId vid = in.valid() ? idOf(in) : 0;
                    const auto* vs = vid ? sync_.find(vid) : nullptr;
                    if (vs && vs->mine && lateRiders.size() < 12 && riderOf(p) == Rider::Take) lateRiders.push_back(p);
                    continue;
                }

                const float speed = ENTITY::GET_ENTITY_SPEED(p);
                const bool animal = isAnimalEntity(p);
                if (animal && !wildlifeEnabled_) continue;
                AmbientCandidate ac;
                ac.kind = Thing::Ped;
                ac.pos = Vec3{h.posX, h.posY, h.posZ};
                ac.moving = speed > 0.35f;
                ac.animal = animal;
                ac.dangerousAnimal = animal && ecs::isDangerousAnimalSafe(p);
                RefCandidate rc;
                rc.ref = p;
                cands.push_back(ac);
                refs.push_back(rc);
            }
        } else {
            std::array<Entity, 32> nearBuf{};
            const int nearPeds = scanNearby(me, false, nearBuf.data(), static_cast<int>(nearBuf.size()));
            const int limit = std::min(nearPeds, kMaxAmbientInspect);
            const int start = nearPeds > 0 ? (ambPedCursor_ % nearPeds) : 0;
            if (nearPeds > 0) ambPedCursor_ = static_cast<uint16_t>((start + limit) % nearPeds);
            for (int step = 0; step < limit; ++step) {
                const Entity p = nearBuf[static_cast<size_t>((start + step) % nearPeds)];
                if (idOf(p) || !exists(p) || isProtected(p, me, puppet, secondary, bodyOwns)) continue;
                if (ENTITY::IS_ENTITY_A_MISSION_ENTITY(p)) continue;
                if (nativeExists(kGetEntityPopulationType) &&
                    !PopulationController::isAmbientPopType(static_cast<uint32_t>(ENTITY::GET_ENTITY_POPULATION_TYPE(p))))
                    continue;
                if (PED::IS_PED_DEAD_OR_DYING(p, TRUE)) continue;
                if (PED::IS_PED_IN_ANY_VEHICLE(p, FALSE, FALSE, FALSE)) continue;  // seated peds are adopted via their vehicle

                const Vec3 pp = position(p);
                const float speed = ENTITY::GET_ENTITY_SPEED(p);
                const bool animal = isAnimalEntity(p);
                if (animal && !wildlifeEnabled_) continue;
                AmbientCandidate ac;
                ac.kind = Thing::Ped;
                ac.pos = pp;
                ac.moving = speed > 0.35f;
                ac.animal = animal;
                ac.dangerousAnimal = animal && ecs::isDangerousAnimalSafe(p);
                RefCandidate rc;
                rc.ref = p;
                cands.push_back(ac);
                refs.push_back(rc);
            }
        }
    }

    // Make room for moving cars, and keep parked cars and pedestrians from filling every slot again.
    {
        uint16_t needed = 0;
        for (const auto& c : cands) {
            if (c.kind == Thing::Vehicle && c.moving && length(c.pos - here) <= pop_.config().carRange)
                needed = static_cast<uint16_t>(needed + 1u + std::min<uint8_t>(c.occupants, 4u));
        }
        needed = static_cast<uint16_t>(needed + lateRiders.size());
        needed = std::min<uint16_t>(needed, 24u);
        const auto yieldIds = PopulationController::selectAmbientYield(sync_, here, peerPos, budget, needed,
                                                                       pop_.config().leaveDist, pop_.config().carLeave);
        uint32_t yielded = 0;
        auto giveUp = [&](const std::vector<NetId>& ids) {
            for (NetId id : ids) {
                if (!sync_.remove(link, id)) continue;
                if (auto it = bindings_.find(id); it != bindings_.end()) {
                    dropSpawn(it->second);
                    indexUnbind(it->second.ref);
                    bindings_.erase(it);
                }
                ++yielded;
            }
        };
        giveUp(yieldIds);
        if (yielded > 0) pop_.noteTrimmed(yielded);
        if (yielded > 0 && pop_.config().probe) {
            char line[128];
            std::snprintf(line, sizeof(line), "LuzLink: traffic (S3.3): gave up %u for %u slots of moving cars", yielded,
                          unsigned(needed));
            logLine(line);
        }
        size_t still = 0, walkers = 0;
        for (const auto& [id, s] : sync_.items()) {
            (void)id;
            if (!s.mine || s.priority != EntityPriority::Ambient || !PopulationController::isStillAmbient(s)) continue;
            ++still;
            if (s.desc.kind == Thing::Ped) ++walkers;
        }
        const size_t limit = PopulationController::stillIntake(budget);
        size_t room = still < limit ? limit - still : 0;
        if (ambPhase != 0) {
            const size_t most = PopulationController::walkerLimit(budget);
            room = std::min(room, walkers < most ? most - walkers : size_t{0});
        } else {
            // A full car park: rather the cars next to the players than those at its far end.
            std::vector<float> waiting;
            for (const auto& c : cands)
                if (c.parked) waiting.push_back(std::min(length(c.pos - here), length(c.pos - peerPos)));
            std::sort(waiting.begin(), waiting.end());
            const auto swaps = PopulationController::selectParkedSwap(sync_, here, peerPos, waiting, room);
            const uint32_t before = yielded;
            giveUp(swaps);
            // The partner's game makes some ninety cars and no more: those on the road first, then the closest parked.
            constexpr size_t kMostCars = 80;
            const size_t shared = static_cast<size_t>(std::count_if(sync_.items().begin(), sync_.items().end(), [](const auto& it) {
                return it.second.mine && it.second.desc.kind == Thing::Vehicle;
            }));
            const size_t movers = static_cast<size_t>(std::count_if(cands.begin(), cands.end(), [&](const AmbientCandidate& c) {
                return !c.parked && length(c.pos - here) <= pop_.config().carRange;
            }));
            if (shared + movers > kMostCars)
                giveUp(PopulationController::selectParkedSwap(sync_, here, peerPos, std::vector<float>(movers + 4, 0.f), 0, 16));
            const size_t left = shared + movers < kMostCars ? kMostCars - shared - movers : 0;
            pop_.noteTrimmed(yielded - before);
            room = std::min<size_t>(room + (yielded - before), left);
        }
        std::vector<AmbientCandidate> keptCands;
        std::vector<RefCandidate> keptRefs;
        for (size_t i = 0; i < cands.size(); ++i) {
            const bool stands = cands[i].kind == Thing::Ped || cands[i].parked;
            if (stands && room == 0) continue;
            if (stands) --room;
            keptCands.push_back(cands[i]);
            keptRefs.push_back(refs[i]);
        }
        cands.swap(keptCands);
        refs.swap(keptRefs);
    }
    for (const Entity occ : lateRiders) {
        if (sync_.ambientCount(true) >= budget || adoptionsThisTick >= maxAdoptions) break;
        if (adoptCore(occ, Thing::Ped, now, EntityPriority::Ambient, false, nullptr, false)) {
            ++adoptionsThisTick;
            ++trafficSeen_.lateRiders;
        }
    }
    const uint16_t curAmbient = sync_.ambientCount(true);
    if (curAmbient >= budget) return;

    const auto selected = PopulationController::selectAmbientCandidates(
        cands, here, peerPos, static_cast<uint8_t>(std::min<uint16_t>(curAmbient, 255u)), budget,
        pop_.config().enterDist, pop_.config().carRange);
    uint32_t adopted = 0;
    (void)heavyDescThisTick;
    (void)maxHeavyDesc;
    for (size_t idx : selected) {
        const auto& rc = refs[idx];
        const auto& ac = cands[idx];
        if (sync_.ambientCount(true) >= budget) break;
        if (adoptionsThisTick >= maxAdoptions) break;
        // Always defer heavy kit/mod reads (allowHeavy=false -> b.needsFullDesc=true) so ambient adoptions never stack
        // on scan ticks; the 400 ms heavy-description scheduler populates full visual kits/mods smoothly over quiet ticks.
        if (ac.kind == Thing::Vehicle) {
            const NetId vid = adoptCore(rc.ref, Thing::Vehicle, now, EntityPriority::Ambient, false, nullptr, false);
            if (vid) {
                ++adopted;
                ++adoptionsThisTick;
                for (uint8_t oi = 0; oi < rc.occCount; ++oi) {
                    if (sync_.ambientCount(true) >= budget) break;
                    if (adoptionsThisTick < maxAdoptions) {
                        if (adoptCore(rc.occRefs[oi], Thing::Ped, now, EntityPriority::Ambient, false, nullptr, false)) {
                            ++adopted;
                            ++adoptionsThisTick;
                        }
                    } else {
                        queueAdoption(rc.occRefs[oi], Thing::Ped, EntityPriority::Ambient, false);
                    }
                }
            }
        } else {
            if (adoptCore(rc.ref, Thing::Ped, now, EntityPriority::Ambient, false, nullptr, false)) {
                ++adopted;
                ++adoptionsThisTick;
            }
        }
    }
    if (adopted > 0) {
        pop_.noteAdopted(adopted);
        if (pop_.config().probe) {
            char line[160];
            std::snprintf(line, sizeof(line), "LuzLink: traffic (S3.3): adopted %u ambient (%u/%u budget)", adopted,
                          unsigned(sync_.ambientCount(true)), unsigned(budget));
            logLine(line);
        }
    }
}

void SharedWorld::tickGuestAmbientCleanup(uint32_t now, uint8_t ambPhase, Entity me, Vec3 here, Entity car,
                                          Entity puppet, Entity secondary,
                                          const std::function<bool(Entity)>& bodyOwns) {
    std::vector<GuestCleanupCandidate> cands;
    std::vector<Entity> refs;
    cands.reserve(32);
    refs.reserve(32);

    static constexpr int kMaxCleanInspect = 64;
    const float carCleanup = std::max(pop_.config().guestCleanupRadius, pop_.config().carRange - 5.f);
    if (ambPhase == 0) {
        auto inspectVeh = [&](Entity v, Vec3 vpos, uint32_t popType, bool isMission, bool moves) {
            if (v == car || idOf(v) != 0) return;
            if (isMission) {
                ++trafficSeen_.mission;
                return;
            }
            if (!exists(v)) return;
            const bool unknownDriven = popType == 0u && (moves || VEHICLE::GET_PED_IN_VEHICLE_SEAT(v, -1).valid());
            if (!PopulationController::isAmbientPopType(popType) && !unknownDriven) {
                ++trafficSeen_.unknownType;
                return;
            }
            GuestCleanupCandidate gc;
            gc.kind = Thing::Vehicle;
            gc.distM = length(vpos - here);
            if (gc.distM > carCleanup) {
                ++trafficSeen_.tooFar;
                return;
            }
            gc.popType = unknownDriven ? 5u : popType;
            gc.onScreen = ENTITY::IS_ENTITY_ON_SCREEN(v) != FALSE;
            gc.moving = moves || ENTITY::GET_ENTITY_SPEED(v) > 1.f;
            gc.protectedEntity = isProtected(v, me, puppet, secondary, bodyOwns);
            gc.missionEntity = isMission;
            gc.sharedEntity = false;
            const Entity drv = VEHICLE::GET_PED_IN_VEHICLE_SEAT(v, -1);
            if (drv.valid() && exists(drv) &&
                (idOf(drv) != 0 || isProtected(drv, me, puppet, secondary, bodyOwns) ||
                 ENTITY::IS_ENTITY_A_MISSION_ENTITY(drv))) {
                gc.hasProtectedOccupant = true;
            } else if (drv.valid() || ENTITY::GET_ENTITY_SPEED(v) >= 0.25f) {
                const int maxPass = std::clamp(VEHICLE::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(v), 0, 3);
                for (int seat = 0; seat < maxPass; ++seat) {
                    const Entity occ = VEHICLE::GET_PED_IN_VEHICLE_SEAT(v, seat);
                    if (!occ.valid() || !exists(occ)) continue;
                    if (idOf(occ) != 0 || isProtected(occ, me, puppet, secondary, bodyOwns) ||
                        ENTITY::IS_ENTITY_A_MISSION_ENTITY(occ)) {
                        gc.hasProtectedOccupant = true;
                        break;
                    }
                }
            }
            if (gc.hasProtectedOccupant) ++trafficSeen_.occupied;
            cands.push_back(gc);
            refs.push_back(v);
        };
        const auto found = findCars(me, car, here, here, now);
        const size_t movers = static_cast<size_t>(
            std::count_if(found.begin(), found.end(), [](const FoundCar& f) { return f.moving; }));
        const size_t others = found.size() - movers;
        const size_t limit = std::min<size_t>(found.size(), std::max<size_t>(kMaxCleanInspect, std::min<size_t>(movers, 96)));
        for (size_t step = 0; step < limit; ++step) {
            const auto& f = found[step < movers ? step : movers + (guestCleanVehCursor_ + step - movers) % others];
            inspectVeh(f.ref, f.pos, f.popType, f.mission, f.moving);
        }
        if (others > 0 && limit > movers)
            guestCleanVehCursor_ = static_cast<uint16_t>((guestCleanVehCursor_ + limit - movers) % others);
    } else {
        auto inspectPed = [&](Entity p, Vec3 ppos, uint32_t popType, bool isMission) {
            if (isMission || !PopulationController::isAmbientPopType(popType) || idOf(p) != 0) return;
            if (!exists(p)) return;
            if (PED::IS_PED_IN_ANY_VEHICLE(p, FALSE, FALSE, FALSE)) return;  // cleaned together with vehicle
            GuestCleanupCandidate gc;
            gc.kind = Thing::Ped;
            gc.distM = length(ppos - here);
            if (gc.distM > pop_.config().guestCleanupRadius) return;
            gc.popType = popType;
            gc.onScreen = ENTITY::IS_ENTITY_ON_SCREEN(p) != FALSE;
            // OV-07: preserve interior peds (store clerks) and stationary scenario peds unless already shared by host.
            const bool inInterior = nativeExists(kGetInteriorFromEntity) && INTERIOR::GET_INTERIOR_FROM_ENTITY(p) != 0;
            const bool usingScenario =
                nativeExists(kIsPedUsingAnyScenario) && PED::IS_PED_USING_ANY_SCENARIO(p, FALSE) != FALSE;
            gc.protectedEntity = isProtected(p, me, puppet, secondary, bodyOwns);
            gc.indoorScenario = inInterior || usingScenario;
            gc.missionEntity = isMission;
            gc.sharedEntity = false;
            cands.push_back(gc);
            refs.push_back(p);
        };
        if (swissScanner_.ready()) {
            const auto& hits = swissScanner_.peds();
            const int total = static_cast<int>(hits.size());
            const int limit = std::min(total, kMaxCleanInspect);
            const int start = total > 0 ? (guestCleanPedCursor_ % total) : 0;
            if (total > 0) guestCleanPedCursor_ = static_cast<uint16_t>((start + limit) % total);
            for (int step = 0; step < limit; ++step) {
                const auto& h = hits[static_cast<size_t>((start + step) % total)];
                inspectPed(h.entity, Vec3{h.posX, h.posY, h.posZ}, h.popType, h.isMission);
            }
        } else {
            std::array<Entity, 32> nearBuf{};
            const int nearPeds = scanNearby(me, false, nearBuf.data(), static_cast<int>(nearBuf.size()));
            const int limit = std::min(nearPeds, kMaxCleanInspect);
            const int start = nearPeds > 0 ? (guestCleanPedCursor_ % nearPeds) : 0;
            if (nearPeds > 0) guestCleanPedCursor_ = static_cast<uint16_t>((start + limit) % nearPeds);
            for (int step = 0; step < limit; ++step) {
                const Entity p = nearBuf[static_cast<size_t>((start + step) % nearPeds)];
                if (idOf(p) != 0 || !exists(p)) continue;
                const uint32_t pt = nativeExists(kGetEntityPopulationType)
                                        ? static_cast<uint32_t>(ENTITY::GET_ENTITY_POPULATION_TYPE(p))
                                        : 0u;
                inspectPed(p, position(p), pt, ENTITY::IS_ENTITY_A_MISSION_ENTITY(p) != FALSE);
            }
        }
    }

    const auto picks = PopulationController::selectGuestCleanups(cands, ambPhase == 0 ? carCleanup : pop_.config().guestCleanupRadius,
                                                                 pop_.config().maxCleanupsPerScan);
    uint32_t cleaned = 0;
    for (size_t idx : picks) {
        Entity e = refs[idx];
        if (!exists(e) || beingDeleted(e) || idOf(e) != 0 || ENTITY::IS_ENTITY_A_MISSION_ENTITY(e) ||
            isProtected(e, me, puppet, secondary, bodyOwns))
            continue;
        if (cands[idx].kind == Thing::Vehicle) {
            if (e == car) continue;
            // Next to this player on foot, who may be climbing on it: not taken away, least of all its driver first. The
            // partner gets to see it instead.
            if (!car.valid() && (cands[idx].distM <= 8.f || standsOn(me, e))) {
                queueAdoption(e, Thing::Vehicle, EntityPriority::Interacted, false);
                continue;
            }
            std::array<Entity, 16> occs{};
            int occN = 0;
            bool unsafe = false;
            const int maxPass = std::clamp(VEHICLE::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(e), 0, 15);
            for (int seat = -1; seat < maxPass; ++seat) {
                const Entity occ = VEHICLE::GET_PED_IN_VEHICLE_SEAT(e, seat);
                if (!occ.valid() || !exists(occ)) continue;
                if (isProtected(occ, me, puppet, secondary, bodyOwns) || ENTITY::IS_ENTITY_A_MISSION_ENTITY(occ) ||
                    idOf(occ) != 0) {
                    unsafe = true;
                    break;
                }
                if (occN < static_cast<int>(occs.size())) occs[static_cast<size_t>(occN++)] = occ;
            }
            if (unsafe) continue;
            for (int oi = 0; oi < occN; ++oi) {
                ENTITY::SET_ENTITY_AS_MISSION_ENTITY(occs[static_cast<size_t>(oi)], TRUE, TRUE);
                deleteEntity(occs[static_cast<size_t>(oi)]);
            }
            ENTITY::SET_ENTITY_AS_MISSION_ENTITY(e, TRUE, TRUE);
            deleteEntity(e);
            ++cleaned;
        } else {
            ENTITY::SET_ENTITY_AS_MISSION_ENTITY(e, TRUE, TRUE);
            deleteEntity(e);
            ++cleaned;
        }
    }
    if (cleaned > 0) {
        pop_.noteGuestCleaned(cleaned);
        if (pop_.config().probe) {
            char line[128];
            std::snprintf(line, sizeof(line), "LuzLink: traffic (S3.3): guest cleaned %u local ambient entities",
                          cleaned);
            logLine(line);
        }
    }
}

void SharedWorld::onPopulation(const PopulationState& st, uint32_t now) {
    pop_.onRemotePopulation(st, now);
}

void SharedWorld::reset(bool host, bool reconnect) {
    host_ = host;
    summonSpawn_.cancel();
    summonDone_ = nullptr;
    swapTransferId_ = 0;
    carjackYieldId_ = 0;
    personalLockId_ = 0;
    restoreDensityCaps();
    pop_.reset(host);
    lastLoggedPopMode_ = PopulationMode::Off;
    EntitySync fresh(host);
    std::map<NetId, Binding> kept;
    for (auto& [id, b] : bindings_) {
        const auto* s = sync_.find(id);
        if (reconnect && s && s->mine && s->priority != EntityPriority::Ambient && exists(b.ref) &&
            modelOf(b.ref) == s->desc.model) {
            if (const auto next = fresh.add(s->desc, s->frame, s->priority)) {
                b.handedAway = false;
                b.following = false;
                kept[next] = b;
                continue;
            }
        }
        release(b, false);
    }
    sync_ = std::move(fresh);
    bindings_ = std::move(kept);
    rebuildIndex();
    pendingAdoptions_.clear();
    tractor_ = trailer_ = 0;
    towSample_ = 0;
    nextScan_ = 0;
    nextAmbientScan_ = 0;
    scanPhase_ = 0;
    ambPhase_ = 0;
    sampleCursor_ = 0;
    lastHeavyDescAt_ = 0;
    lastApplyDescAt_ = 0;
    tickCounter_ = 0;
    swissScanner_.reset();
    remade_.clear();
    motion_.clear();
    if (!reconnect) {
        spawnFailures_ = 0;
        lastError_.clear();
    }
}

void SharedWorld::receive(Link& link, const Link::Delivery& delivery, uint32_t now) {
    // An entry into the car may have happened since the previous state sample.
    EntityMessage m;
    if (delivery.event && readEntity(delivery.data, true, m) && m.action == Life::Ask) {
        const auto* s = sync_.find(m.frame.id);
        const auto it = bindings_.find(m.frame.id);
        if (s && s->mine && s->desc.kind == Thing::Vehicle && it != bindings_.end()) {
            const auto e = it->second.ref;
            // The partner's figure at the wheel is no reason to refuse: the partner is the one who asks.
            const Entity driver = exists(e) ? VEHICLE::GET_PED_IN_VEHICLE_SEAT(e, -1) : Entity{};
            if (!exists(e) || e == playerCar() || (driver.valid() && driver != puppetSeen_))
                sync_.update(m.frame.id, s->frame, false);
        }
    }
    sync_.receive(link, delivery, now, cfg_);
}

const Description* SharedWorld::findDescription(NetId id) const {
    const auto* s = sync_.find(id);
    return s ? &s->desc : nullptr;
}

Entity SharedWorld::vehicle(NetId id, VehicleState& frame, uint32_t renderTime) const {
    const auto* s = sync_.find(id);
    const auto it = bindings_.find(id);
    if (!s || !s->visible || s->desc.kind != Thing::Vehicle || it == bindings_.end() || !exists(it->second.ref))
        return {};
    frame = sampleFrame(*s, renderTime);
    return it->second.ref;
}

void SharedWorld::tick(Link& link, const Pacer& pacer, uint32_t now, uint32_t renderTime,
                       const PedState* peer, Entity puppet, bool suspended,
                       const std::function<bool(Entity)>& bodyOwns, bool shareCops, bool targetPuppet,
                       bool autoVehTakeover, FrameBudgetGovernor* perf) {
    pollPendingOutfitsBridge();
    puppetSeen_ = puppet;
    if (!cfg_.enabled) return;
    const auto& lf = localFrame();
    const Entity me = lf.valid ? lf.me : PLAYER::PLAYER_PED_ID();
    if (!(lf.valid ? lf.meValid : exists(me))) return;
    const Vec3 here = lf.valid ? lf.myPos : position(me);
    const Entity car = playerCar();
    const Entity secondary = lf.valid ? lf.secondaryPed : PLAYER::VI_GET_SECONDARY_PLAYER_PED();
    const Vec3 peerPos = peer ? peer->pos : Vec3{};
    ++tickCounter_;
    // Cars that stayed only because this player was on them: gone once the player is well away.
    if (!leftBehind_.empty() && tickCounter_ % 16 == 0) {
        std::erase_if(leftBehind_, [&](std::pair<Entity, bool>& e) {
            if (!exists(e.first) || idOf(e.first) != 0) return true;
            if (e.first == car || length(position(e.first) - here) < 60.f) return false;
            deleteEntity(e.first);
            return true;
        });
    }

    // Advance 1/16 slice of lock-free Entity Swiss-Table world scanner (~0.04 ms, 0 spinlock natives, no 32-entity cap).
    if (!suspended && ecs::buildSupported()) {
        const float scanRad = std::max(cfg_.enterDist + 20.f, (host_ && cfg_.missions && missionFarActive_) ? missionFarRangeM_ : 235.f);
        swissScanner_.stepSlice(here.x, here.y, here.z, scanRad, now);
    }

    constexpr int kMaxAdoptionsPerTick = 12;
    constexpr int kMaxHeavyDescPerTick = 6;
    int adoptionsThisTick = 0;
    int heavyDescThisTick = 0;
    bool scanRanThisTick = false;

    auto tryAdoptBudgeted = [&](Entity target, Thing kind, EntityPriority prio, bool mission) -> NetId {
        if (!target.valid()) return 0;
        if (const NetId eid = idOf(target)) {
            if (sync_.promote(eid, prio, mission)) pop_.notePromoted();
            return eid;
        }
        if (prio < EntityPriority::Interacted && adoptionsThisTick >= kMaxAdoptionsPerTick) {
            queueAdoption(target, kind, prio, mission);
            return 0;
        }
        const bool isPriority = prio >= EntityPriority::Interacted;
        const bool allowHeavy = cfg_.appearance && heavyDescThisTick < kMaxHeavyDescPerTick &&
                                (isPriority || !lastHeavyDescAt_ || timeDiff(now, lastHeavyDescAt_) >= 40);
        const NetId id = adoptCore(target, kind, now, prio, mission, &link, allowHeavy);
        if (id != 0) {
            if (prio != EntityPriority::PlayerVehicle) ++adoptionsThisTick;
            if (allowHeavy && (kind == Thing::Vehicle || kind == Thing::Ped)) {
                ++heavyDescThisTick;
                lastHeavyDescAt_ = now ? now : 1u;
            }
        }
        return id;
    };

    auto adoptVehicleOccupants = [&](Entity veh, EntityPriority prio, bool mission) {
        if (!exists(veh)) return;
        const int maxPass = std::clamp(VEHICLE::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(veh), 0, 15);
        for (int seat = -1; seat < maxPass; ++seat) {
            const Entity occ = VEHICLE::GET_PED_IN_VEHICLE_SEAT(veh, seat);
            if (!occ.valid() || isProtected(occ, me, puppet, secondary, bodyOwns)) continue;
            if (const NetId oid = idOf(occ)) {
                if (sync_.promote(oid, prio, mission)) pop_.notePromoted();
            } else {
                tryAdoptBudgeted(occ, Thing::Ped, prio, mission);
            }
        }
    };

    // Bind player's current car first (PlayerVehicle always takes priority over pending queues).
    if (car.valid()) {
        if (const NetId cid = idOf(car)) {
            if (sync_.promote(cid, EntityPriority::PlayerVehicle)) pop_.notePromoted();
            adoptVehicleOccupants(car, EntityPriority::Interacted, false);
        } else if (tryAdoptBudgeted(car, Thing::Vehicle, EntityPriority::PlayerVehicle, false)) {
            adoptVehicleOccupants(car, EntityPriority::Interacted, false);
        }
    }

    // Drain queued adoptions from prior frames within the max 2/tick cap.
    while (!pendingAdoptions_.empty() && adoptionsThisTick < kMaxAdoptionsPerTick) {
        const PendingAdoption q = pendingAdoptions_.front();
        pendingAdoptions_.pop_front();
        if (!exists(q.entity) || isProtected(q.entity, me, puppet, secondary, bodyOwns)) continue;
        if (idOf(q.entity) != 0) continue;
        if (tryAdoptBudgeted(q.entity, q.kind, q.priority, q.mission) && q.kind == Thing::Vehicle) {
            adoptVehicleOccupants(q.entity, q.priority, q.mission);
        }
    }

    // Sample one local rig only. Never infer a hitch from nearby traffic.
    const NetId carId = car.valid() ? idOf(car) : 0;
    if (carId != tractor_ || suspended) tractor_ = trailer_ = 0;
    if (carId && !suspended && (!tractor_ || now - towSample_ >= 250)) {
        towSample_ = now;
        tractor_ = carId;
        trailer_ = 0;
        const auto* truck = sync_.find(carId);
        const int localSeat = lf.valid ? lf.mySeat : seatOf(me, car);
        if (truck && truck->mine && !truck->pinned && localSeat == -1) {
            alignas(16) Entity child{};
            if (!lh::invoke<BOOL>(0x613CF8BE307985DCull, car, reinterpret_cast<uint64_t>(&child)))
                child = VEHICLE::GET_ENTITY_ATTACHED_TO_TOW_TRUCK(car);
            if (child != car && exists(child) && ENTITY::IS_ENTITY_A_VEHICLE(child) &&
                !isProtected(child, me, puppet, secondary, bodyOwns) &&
                !ENTITY::IS_ENTITY_A_MISSION_ENTITY(child) &&
                !VEHICLE::GET_PED_IN_VEHICLE_SEAT(child, -1).valid()) {
                const auto tid = tryAdoptBudgeted(child, Thing::Vehicle, EntityPriority::PlayerVehicle, false);
                const auto* item = sync_.find(tid);
                if (item && item->mine && !item->pinned) {
                    sync_.promote(tid, EntityPriority::PlayerVehicle);
                    trailer_ = tid;
                }
            }
        }
    }

    // Bounded interaction + mission scanner: staggered Peds (phase 0) vs Vehicles (phase 1) across >= 250 ms ticks.
    if (!suspended && (!nextScan_ || timeDiff(now, nextScan_) >= 0)) {
        nextScan_ = now + (perf ? (250u + 100u * perf->dampenLevel()) : 250u);
        if (!car.valid() && ecs::canUsePedIntelligence(me) && PED::IS_PED_GETTING_INTO_A_VEHICLE(me)) {
            const Entity entering = PED::GET_VEHICLE_PED_IS_ENTERING(me, FALSE);
            if (entering.valid()) {
                if (const NetId eid = idOf(entering)) {
                    if (sync_.promote(eid, EntityPriority::PlayerVehicle)) pop_.notePromoted();
                    adoptVehicleOccupants(entering, EntityPriority::Interacted, false);
                } else if (tryAdoptBudgeted(entering, Thing::Vehicle, EntityPriority::PlayerVehicle, false)) {
                    adoptVehicleOccupants(entering, EntityPriority::Interacted, false);
                }
            }
        }

        // Only moving traffic reaches farther than this (see traffic_car_radius).
        const float nearRange = std::max(EntitySync::kEnter, pop_.config().enterDist + 15.f);
        const float promoteLimit =
            std::max(nearRange, (host_ && cfg_.missions && missionFarActive_) ? missionFarRangeM_ : EntitySync::kEnter);
        auto promote = [&](Entity target, EntityPriority prio, bool mission) {
            if (!exists(target) || isProtected(target, me, puppet, secondary, bodyOwns)) return;
            if (const NetId existing = idOf(target)) {
                if (sync_.promote(existing, prio, mission)) pop_.notePromoted();
                if (ENTITY::IS_ENTITY_A_VEHICLE(target)) adoptVehicleOccupants(target, prio, mission);
                return;
            }
            const Vec3 tp = position(target);
            const float effDist = peer ? std::min(length(tp - here), length(tp - peerPos)) : length(tp - here);
            if (effDist > promoteLimit) return;
            if (ENTITY::IS_ENTITY_A_PED(target))
                tryAdoptBudgeted(target, Thing::Ped, prio, mission);
            else if (ENTITY::IS_ENTITY_A_VEHICLE(target)) {
                if (tryAdoptBudgeted(target, Thing::Vehicle, prio, mission))
                    adoptVehicleOccupants(target, prio, mission);
            } else if (ENTITY::IS_ENTITY_AN_OBJECT(target))
                tryAdoptBudgeted(target, objectKind(target), prio, mission);
        };

        // 1. Entities that damaged me or my car.
        promote(ENTITY::GET_LAST_ENTITY_TO_DAMAGE_ENTITY(me), EntityPriority::Interacted, false);
        if (car.valid()) promote(ENTITY::GET_LAST_ENTITY_TO_DAMAGE_ENTITY(car), EntityPriority::Interacted, false);

        // 2. Entity I am free-aiming at.
        Entity aimTarget{};
        const int playerId = (lf.valid && lf.playerId >= 0) ? lf.playerId : PLAYER::PLAYER_ID();
        if (PLAYER::IS_PLAYER_FREE_AIMING(playerId) &&
            PLAYER::GET_ENTITY_PLAYER_IS_FREE_AIMING_AT(playerId, reinterpret_cast<uint64_t>(&aimTarget)))
            promote(aimTarget, EntityPriority::Interacted, false);

        static constexpr int kMaxScanInspect = 64;  // lock-free Swiss scanner covers police & mission peds fast
        scanRanThisTick = true;
        if (scanPhase_ == 0) {
            scanPhase_ = 1;
            // 3. Nearby peds that I damaged/touched, Host mission peds (S8.3 prep), or active Host cops (S3.4).
            int copPedsThisScan = 0;
            auto inspectPedScan = [&](Entity p, float dist, bool knownMission) {
                if (const NetId existing = idOf(p)) {
                    const auto* st = sync_.find(existing);
                    if (!st || !st->mine || st->priority >= EntityPriority::Interacted) return;
                }
                const float missionPedRange = (host_ && cfg_.missions && missionFarActive_) ? missionFarRangeM_ : 60.f;
                const float copPedRange = std::max(nearRange - 15.f, 185.f);
                const float maxPedDist = std::max(host_ && shareCops ? copPedRange : 60.f, missionPedRange);
                if (dist > maxPedDist) return;
                if (!exists(p) || isProtected(p, me, puppet, secondary, bodyOwns)) return;
                const bool touchedMe =
                    dist <= 60.f &&
                    (ENTITY::HAS_ENTITY_BEEN_DAMAGED_BY_ENTITY(p, me, TRUE, TRUE) != FALSE ||
                     (car.valid() && (ENTITY::HAS_ENTITY_BEEN_DAMAGED_BY_ENTITY(p, car, TRUE, TRUE) != FALSE ||
                                      ENTITY::IS_ENTITY_TOUCHING_ENTITY(p, car) != FALSE)));
                if (touchedMe) {
                    promote(p, EntityPriority::Interacted, false);
                } else if (host_ && cfg_.missions && dist <= missionPedRange &&
                           (knownMission || ENTITY::IS_ENTITY_A_MISSION_ENTITY(p))) {
                    promote(p, EntityPriority::Mission, true);
                } else if (host_ && shareCops && dist <= copPedRange && copPedsThisScan < 48 &&
                           (ecs::isPedACopSafe(p) ||
                            PED::IS_PED_IN_COMBAT(p, me) != FALSE ||
                            (exists(puppet) && PED::IS_PED_IN_COMBAT(p, puppet) != FALSE))) {
                    promote(p, EntityPriority::Interacted, false);
                    copPedsThisScan++;
                } else if (wildlifeEnabled_ && dist <= 45.f && isAnimalEntity(p) &&
                           ((ecs::isDangerousAnimalSafe(p) && dist <= 35.f) ||
                            PED::IS_PED_IN_COMBAT(p, me) != FALSE ||
                            (exists(puppet) && PED::IS_PED_IN_COMBAT(p, puppet) != FALSE))) {
                    promote(p, EntityPriority::Interacted, false);
                }
            };
            if (swissScanner_.ready()) {
                const auto& hits = swissScanner_.peds();
                // Scan mission entities and nearest entities first so dense ambient traffic never starves cops/missions.
                std::vector<size_t> order;
                order.reserve(hits.size());
                for (size_t i = 0; i < hits.size(); ++i) {
                    const auto& h = hits[i];
                    if (h.isMission || length(Vec3{h.posX, h.posY, h.posZ} - here) <= 135.f) order.push_back(i);
                }
                const int prioCount = static_cast<int>(order.size());
                for (size_t i = 0; i < hits.size(); ++i) {
                    const auto& h = hits[i];
                    if (!h.isMission && length(Vec3{h.posX, h.posY, h.posZ} - here) > 135.f) order.push_back(i);
                }
                const int total = static_cast<int>(order.size());
                const int limit = std::min(total, std::max(kMaxScanInspect, std::min(prioCount, 96)));
                const int start = (prioCount >= limit || total == 0) ? 0 : (scanPedCursor_ % total);
                if (total > 0 && prioCount < limit) scanPedCursor_ = static_cast<uint16_t>((start + limit) % total);
                for (int step = 0; step < limit; ++step) {
                    const auto& h = hits[order[static_cast<size_t>((start + step) % total)]];
                    inspectPedScan(h.entity, length(Vec3{h.posX, h.posY, h.posZ} - here), h.isMission);
                }
            } else {
                std::array<Entity, 32> nearBuf{};
                const int nearPeds = scanNearby(me, false, nearBuf.data(), static_cast<int>(nearBuf.size()));
                const int limit = std::min(nearPeds, kMaxScanInspect);
                const int start = nearPeds > 0 ? (scanPedCursor_ % nearPeds) : 0;
                if (nearPeds > 0) scanPedCursor_ = static_cast<uint16_t>((start + limit) % nearPeds);
                for (int step = 0; step < limit; ++step) {
                    const Entity p = nearBuf[static_cast<size_t>((start + step) % nearPeds)];
                    inspectPedScan(p, length(position(p) - here), false);
                }
            }
        } else {
            scanPhase_ = 0;
            // 4. Nearby vehicles that I damaged/touched, Host mission vehicles (S8.3 prep), or active Host police cars (S3.4).
            int copVehsThisScan = 0;
            auto inspectVehScan = [&](Entity v, float dist, bool knownMission) {
                if (v == car) return;
                if (const NetId existing = idOf(v)) {
                    const auto* st = sync_.find(existing);
                    if (!st || !st->mine || st->priority >= EntityPriority::Interacted) return;
                }
                const float missionVehRange = (host_ && cfg_.missions && missionFarActive_) ? missionFarRangeM_ : 80.f;
                const float copVehRange = std::max(nearRange, 205.f);
                const float maxVehDist = std::max(host_ && shareCops ? copVehRange : 80.f, missionVehRange);
                if (dist > maxVehDist) return;
                if (!exists(v) || isProtected(v, me, puppet, secondary, bodyOwns)) return;
                const bool touchedMe =
                    dist <= 80.f &&
                    (ENTITY::HAS_ENTITY_BEEN_DAMAGED_BY_ENTITY(v, me, TRUE, TRUE) != FALSE ||
                     (car.valid() && (ENTITY::HAS_ENTITY_BEEN_DAMAGED_BY_ENTITY(v, car, TRUE, TRUE) != FALSE ||
                                      ENTITY::IS_ENTITY_TOUCHING_ENTITY(v, car) != FALSE)) ||
                     (dist <= 15.f && standsOn(me, v)));
                if (touchedMe) {
                    promote(v, EntityPriority::Interacted, false);
                } else if (host_ && cfg_.missions && dist <= missionVehRange &&
                           (knownMission || ENTITY::IS_ENTITY_A_MISSION_ENTITY(v))) {
                    // Outside a mission this is a main character's own car: shared all the same, but for both to drive.
                    promote(v, missionActive_ ? EntityPriority::Mission : EntityPriority::Interacted, missionActive_);
                } else if (host_ && shareCops && dist <= copVehRange && copVehsThisScan < 40 &&
                           ((nativeExists(kIsLawEnforcementVehicle) && ecs::canQueryLawVehicle(v) &&
                             VEHICLE::_IS_LAW_ENFORCEMENT_VEHICLE(v) != FALSE) ||
                            VEHICLE::IS_VEHICLE_SIREN_ON(v) != FALSE)) {
                    promote(v, EntityPriority::Interacted, false);
                    copVehsThisScan++;
                }
            };
            if (swissScanner_.ready()) {
                const auto& hits = swissScanner_.vehicles();
                std::vector<size_t> order;
                order.reserve(hits.size());
                for (size_t i = 0; i < hits.size(); ++i) {
                    const auto& h = hits[i];
                    if (h.isMission || length(Vec3{h.posX, h.posY, h.posZ} - here) <= 150.f) order.push_back(i);
                }
                const int prioCount = static_cast<int>(order.size());
                for (size_t i = 0; i < hits.size(); ++i) {
                    const auto& h = hits[i];
                    if (!h.isMission && length(Vec3{h.posX, h.posY, h.posZ} - here) > 150.f) order.push_back(i);
                }
                const int total = static_cast<int>(order.size());
                const int limit = std::min(total, std::max(kMaxScanInspect, std::min(prioCount, 96)));
                const int start = (prioCount >= limit || total == 0) ? 0 : (scanVehCursor_ % total);
                if (total > 0 && prioCount < limit) scanVehCursor_ = static_cast<uint16_t>((start + limit) % total);
                for (int step = 0; step < limit; ++step) {
                    const auto& h = hits[order[static_cast<size_t>((start + step) % total)]];
                    inspectVehScan(h.entity, length(Vec3{h.posX, h.posY, h.posZ} - here), h.isMission);
                }
            } else {
                std::array<Entity, 32> nearBuf{};
                const int nearVehs = scanNearby(me, true, nearBuf.data(), static_cast<int>(nearBuf.size()));
                const int limit = std::min(nearVehs, kMaxScanInspect);
                const int start = nearVehs > 0 ? (scanVehCursor_ % nearVehs) : 0;
                if (nearVehs > 0) scanVehCursor_ = static_cast<uint16_t>((start + limit) % nearVehs);
                for (int step = 0; step < limit; ++step) {
                    const Entity v = nearBuf[static_cast<size_t>((start + step) % nearVehs)];
                    inspectVehScan(v, length(position(v) - here), false);
                }
            }
        }
    }

    // S3.3 shared ambient traffic & pedestrians (never run ambient scan in the same tick as an interaction scan).
    const bool connected = link.state() == Link::State::Connected;
    if (host_) {
        PopulationState ps;
        bool releaseAmb = false;
        if (pop_.tickHost(now, connected, suspended, peer != nullptr, here, peerPos, pacer, sync_, &ps, &releaseAmb)) {
            Writer w;
            encode(ps, w);
            link.send(w.bytes(), priorityOf(Channel::World), kStateKeyPopulation);
        }
        if (releaseAmb) releaseAllAmbient(link);
        if (capsSuppressed_) restoreDensityCaps();
        if (pop_.mode() == PopulationMode::NearShared && peer && !suspended && !scanRanThisTick &&
            (!nextAmbientScan_ || timeDiff(now, nextAmbientScan_) >= 0)) {
            nextAmbientScan_ = now + (perf ? (300u + 150u * perf->dampenLevel()) : 300u);
            scanRanThisTick = true;
            const uint8_t phase = ambPhase_;
            ambPhase_ = static_cast<uint8_t>(phase ^ 1u);
            const uint8_t effBudget = perf ? perf->effectiveAmbientBudget(pop_.currentBudget()) : pop_.currentBudget();
            tickHostAmbient(link, now, phase, me, here, peerPos, car, puppet, secondary, bodyOwns, adoptionsThisTick,
                            heavyDescThisTick, kMaxAdoptionsPerTick, kMaxHeavyDescPerTick, effBudget);
        }
    } else {
        pop_.tickGuest(now, connected, suspended, peer != nullptr, here, peerPos, sync_);
        applyDensityCaps(now);
        if (pop_.cleanupAllowed() && !suspended && !scanRanThisTick &&
            (!nextAmbientScan_ || timeDiff(now, nextAmbientScan_) >= 0)) {
            nextAmbientScan_ = now + (perf ? (250u + 150u * perf->dampenLevel()) : 250u);
            scanRanThisTick = true;
            const uint8_t phase = ambPhase_;
            ambPhase_ = static_cast<uint8_t>(phase ^ 1u);
            tickGuestAmbientCleanup(now, phase, me, here, car, puppet, secondary, bodyOwns);
        }
    }
    if (pop_.mode() != lastLoggedPopMode_) {
        lastLoggedPopMode_ = pop_.mode();
        char line[160];
        std::snprintf(line, sizeof(line), "LuzLink: traffic (S3.3): %s -> %s (dist=%.0f m, budget=%u, suppress=%d)",
                      host_ ? "host" : "guest", populationModeName(pop_.mode(), false),
                      pop_.stats().distanceM >= 0.f ? pop_.stats().distanceM : -1.f,
                      unsigned(pop_.currentBudget()), pop_.suppressionActive() ? 1 : 0);
        logLine(line);
    }

    // What became of the traffic, every 10 s while it is shared: how many cars there are, and why some are not shared.
    if (pop_.mode() == PopulationMode::NearShared && trafficLines_ < 90 &&
        (!nextTrafficLine_ || timeDiff(now, nextTrafficLine_) >= 0)) {
        nextTrafficLine_ = now + 10000u;
        ++trafficLines_;
        if (copsSeen_[0] + copsSeen_[1] + copsSeen_[2] + copsSeen_[3] > 0) {
            char cops[160];
            std::snprintf(cops, sizeof(cops), "LuzLink: police looks: %u at you, %u at the partner, %u at nobody, %u unknown",
                          copsSeen_[0], copsSeen_[1], copsSeen_[2], copsSeen_[3]);
            logLine(cops);
            copsSeen_ = {};
        }
        unsigned cars = 0, moving = 0, here2 = 0, waiting = 0, peds = 0;
        float farthest = 0.f;
        unsigned empty = 0, pedsHere = 0;
        for (const auto& [id, s] : sync_.items()) {
            if (s.mine != host_) continue;
            if (s.desc.kind == Thing::Ped) {
                ++peds;
                if (const auto pit = bindings_.find(id); pit != bindings_.end() && pit->second.ref.valid()) ++pedsHere;
            }
            if (s.desc.kind != Thing::Vehicle) continue;
            ++cars;
            if (length(s.frame.vel) > 1.f) {
                ++moving;
                if (!(s.frame.seats & 1u)) ++empty;
            }
            const auto it = bindings_.find(id);
            if (it != bindings_.end() && it->second.ref.valid()) {
                ++here2;
                farthest = std::max(farthest, length(s.frame.pos - here));
            }
            else ++waiting;
        }
        const auto& t = trafficSeen_;
        char line[640];
        if (host_) {
            std::snprintf(line, sizeof(line),
                          "LuzLink: traffic: sharing %u cars (%u moving), %u people; found %u+%u cars, %u odd, %u move "
                          "(%u shared, closest other %u m); offered %u (%u by own speed, %u driverless), left out: %u "
                          "mission, %u type, %u player; %u drive without a driver, %u joined late; %u ids used",
                          cars, moving, peds, t.scanned, t.extra, unsigned(swissScanner_.odd()), t.moving, t.movingShared,
                          t.closest, t.offered, t.ownSpeed, t.noDriver, t.mission, t.unknownType, t.player, empty, t.lateRiders, sync_.idsUsed());
        } else {
            std::snprintf(line, sizeof(line),
                          "LuzLink: traffic: host shares %u cars (%u moving), %u people; %u cars here, %u waiting, %u "
                          "failed; found %u+%u cars, %u odd, %u move (%u the host's, closest other %u m); kept: %u mission, "
                          "%u type, %u far, %u occupied; cleaned %u; farthest here %.0f m; %u drive without a driver; people here %u, made anew %u, shown again %u; models too slow %u, making refused %u, never finished %u, not removable %u; mode %s",
                          cars, moving, peds, here2, waiting, unsigned(spawnFailures_), t.scanned, t.extra,
                          unsigned(swissScanner_.odd()), t.moving, t.movingShared, t.closest, t.mission, t.unknownType,
                          t.tooFar, t.occupied, unsigned(pop_.stats().guestCleaned), farthest, empty,
                          pedsHere, revived_, unhidden_, modelFailures_, spawnRefused_, spawnLost_, undeletable(),
                          pop_.mode() == PopulationMode::NearShared ? "shared" : "split");
            shareLog(("LuzLink: " + deletionReport()).c_str());
        }
        shareLog(line);
    }

    // Release bindings whose remote entity was deleted or hidden.
    for (auto it = bindings_.begin(); it != bindings_.end();) {
        auto& b = it->second;
        const auto* s = sync_.find(it->first);
        if (!s || (!s->mine && !s->visible && (b.created || b.handedAway))) {
            release(b, true);
            it = bindings_.erase(it);
        } else {
            ++it;
        }
    }

    int appliedDescThisTick = 0;
    const bool hasAsyncSpawn = bridge().beginSpawnVeh && bridge().beginSpawnPed &&
                               bridge().beginSpawnObj && bridge().pollSpawn;

    // Priority non-blocking remote spawn pass: PlayerVehicle > Mission > Interacted (cops) > Ambient.
    if (!suspended) {
        struct SpawnCand {
            NetId id = 0;
            EntityPriority prio = EntityPriority::Ambient;
            float dist = 0.f;
        };
        std::vector<SpawnCand> spawnQueue;
        int activeAsync = 0, activePeds = 0;  // on their way: all, and people
        for (const auto& [id, s] : sync_.items()) {
            if (s.mine || !s.visible) {
                // Hidden or taken over while its copy was still on the way: nobody would ever poll that task.
                if (const auto it = bindings_.find(id); it != bindings_.end()) dropSpawn(it->second);
                continue;
            }
            auto& b = bindings_[id];
            if (b.ref.valid()) {
                dropSpawn(b);
                continue;
            }
            if (b.spawnTask != 0) {
                if (b.spawnModel != s.desc.model) {
                    if (auto cfn = bridge().cancelSpawn) cfn(b.spawnTask);
                    b.spawnTask = 0;
                    b.spawnModel = 0;
                } else {
                    Entity asyncEnt{};
                    const int st = bridge().pollSpawn(b.spawnTask, &asyncEnt);
                    if (st == 1 && exists(asyncEnt)) {
                        b.spawnTask = 0;
                        b.spawnModel = 0;
                        b.ref = asyncEnt;
                        b.created = true;
                        configureSpawnedCopy(b.ref, s.desc);
                        indexBind(id, b.ref);
                        b.retry = now + 5000;
                        b.appliedDescVersion = 0;
                        b.descRetryCount = 0;
                        if (cfg_.probe) {
                            char line[192];
                            std::snprintf(line, sizeof(line), "LuzLink: entity %u kind=%u model %016llX: async spawned",
                                          unsigned(id), unsigned(s.desc.kind),
                                          static_cast<unsigned long long>(s.desc.model));
                            logLine(line);
                        }
                    } else if (st != 0) {
                        b.spawnTask = 0;
                        b.spawnModel = 0;
                        b.retry = now + 5000;
                        ++spawnFailures_;
                        ++spawnLost_;
                        // The game is full or busy: more requests only fill the few places there are.
                        spawnPauseUntil_ = now + 3000;
                    } else {
                        ++activeAsync;
                        if (s.desc.kind == Thing::Ped) ++activePeds;
                    }
                    continue;
                }
            }
            // Someone in a car comes after the car.
            if (s.desc.kind == Thing::Ped && (s.frame.pedFlags & kPedFlagInVehicle) && s.frame.vehicleId != 0) {
                const auto* cs = sync_.find(s.frame.vehicleId);
                if (cs && !cs->mine && cs->visible && !exists(entityOf(s.frame.vehicleId))) continue;
            }
            const bool isMission = (s.desc.flags & kDescMission) != 0;
            const float baseSpawnLimit = std::max(EntitySync::kLeave, cfg_.leaveDist);
            const float spawnLimit =
                (isMission && missionFarActive_) ? std::max(baseSpawnLimit, missionFarRangeM_) : baseSpawnLimit;
            const float dHere = length(s.frame.pos - here);
            if ((!b.retry || timeDiff(now, b.retry) >= 0) && dHere <= spawnLimit) {
                spawnQueue.push_back({id, s.priority, PopulationController::spawnUrgency(s, dHere)});
            }
        }
        std::sort(spawnQueue.begin(), spawnQueue.end(), [](const SpawnCand& a, const SpawnCand& c) {
            if (a.prio != c.prio) return a.prio > c.prio;
            return a.dist < c.dist;
        });
        int startedThisTick = 0, loading = 0;
        bool spawned = false;
        for (const SpawnCand& sc : spawnQueue) {
            if (hasAsyncSpawn) {
                if (startedThisTick >= 6) break;
                if (sc.prio == EntityPriority::Ambient && spawnPauseUntil_ && timeDiff(now, spawnPauseUntil_) < 0) break;
            } else if (spawned) {
                break;
            }
            const auto* s = sync_.find(sc.id);
            if (!s) continue;
            auto& b = bindings_[sc.id];
            if (!allowedModel(s->desc)) {
                b.retry = now + 5000;
                ++spawnFailures_;
                continue;
            }
            if (hasAsyncSpawn) {
                // People and cars each have their own places, or a street full of cars keeps the pavement empty.
                const bool ped = s->desc.kind == Thing::Ped;
                const int busy = ped ? activePeds : activeAsync - activePeds;
                if (busy >= (sc.prio >= EntityPriority::Interacted ? 14 : 10)) continue;
            }
            // A limited number of models at a time, the most urgent first; what is loaded already goes ahead.
            if (loading >= 32 && !modelReady(s->desc.model)) continue;
            const WarmState ws = prewarmModel64(s->desc.model, now);
            if (ws == WarmState::Loading) {
                ++loading;
                continue;
            }
            if (ws == WarmState::Failed) {
                b.retry = now + 2000;
                ++modelFailures_;
                ++spawnFailures_;
                continue;
            }
            const auto f = sampleFrame(*s, renderTime, 250u);
            // Shared from far off so that its model is loaded in time, but made only where the game has the world loaded:
            // farther out the game may never finish making it, and every such attempt keeps one of its few places.
            if (s->priority == EntityPriority::Ambient && length(f.pos - here) > 225.f) continue;
            if (hasAsyncSpawn) {
                const Vector3 gp = toGame(f.pos);
                const float hdg = f.rot.z * (kPi / 180.f);
                const uint32_t tId =
                    s->desc.kind == Thing::Vehicle ? bridge().beginSpawnVeh(s->desc.model, gp, hdg)
                    : s->desc.kind == Thing::Ped   ? bridge().beginSpawnPed(s->desc.model, gp, hdg)
                                                   : bridge().beginSpawnObj(s->desc.model, gp);
                if (tId != 0) {
                    b.spawnTask = tId;
                    b.spawnModel = s->desc.model;
                    ++activeAsync;
                    if (s->desc.kind == Thing::Ped) ++activePeds;
                    ++startedThisTick;
                } else {
                    b.retry = now + 2000;
                    ++spawnRefused_;
                    spawnPauseUntil_ = now + 2000;
                    break;
                }
            } else {
                bool loading = false;
                const Entity spawnedEnt = spawnCopy(s->desc, f, now, loading);
                if (!loading) {
                    spawned = true;
                    b.ref = spawnedEnt;
                    b.created = b.ref.valid();
                    if (b.ref.valid()) indexBind(sc.id, b.ref);
                    b.retry = now + 5000;
                    b.appliedDescVersion = 0;
                    b.descRetryCount = 0;
                    if (!b.created) ++spawnFailures_;
                }
            }
        }
    }
    // Give local PlayerVehicle first priority for any heavy readDescription / remote apply this tick.
    if (carId != 0) {
        const auto* cs = sync_.find(carId);
        auto cbit = bindings_.find(carId);
        if (cs && cs->mine && cbit != bindings_.end() && cbit->second.ref.valid() && exists(cbit->second.ref)) {
            auto& cb = cbit->second;
            const bool pollVeh = vehLiveAppearance_ && vehicleLooks_;
            const bool due = cb.needsFullDesc || !cb.nextDescPoll || timeDiff(now, cb.nextDescPoll) >= 0;
            const bool heavyOk = perf ? perf->allowHeavyDescTimed(scanRanThisTick && !cb.needsFullDesc, now, lastHeavyDescAt_, 400u)
                                      : ((!scanRanThisTick || cb.needsFullDesc) && (!lastHeavyDescAt_ || timeDiff(now, lastHeavyDescAt_) >= 400));
            if (pollVeh && due && heavyOk && heavyDescThisTick < kMaxHeavyDescPerTick) {
                cb.needsFullDesc = false;
                cb.nextDescPoll = now + 1500u;
                ++heavyDescThisTick;
                lastHeavyDescAt_ = now ? now : 1u;
                Description fresh = readDescription(cb.ref, Thing::Vehicle, (cs->desc.flags & kDescMission) != 0, true);
                if (sync_.updateDescription(carId, std::move(fresh)) && onAppearanceUpdate_) onAppearanceUpdate_();
            }
        }
    }

    // Round-robin owned non-critical entity sampler: with lock-free Direct CEntity* ECS reads (~50 ns/entity),
    // up to 24 owned ambient/interacted entities refresh per tick in < 0.05 ms while slow-flag spinlock natives are
    // capped to max 4 entities/tick!
    std::array<NetId, 24> slicedIds{};
    uint8_t slicedCount = 0;
    const uint8_t rawSliceCap = ecs::buildSupported()
                                    ? (perf ? perf->maxLockFreeOwnedSamplesPerTick() : 24u)
                                    : (perf ? perf->maxOwnedSamplesPerTick() : 5u);
    const uint8_t sliceCap = std::min<uint8_t>(rawSliceCap, 24u);
    int slowFlagsRefreshedThisTick = 0;
    constexpr int kMaxSlowFlagsPerTick = 4;
    auto pickDueSlice = [&](bool afterCursor) {
        for (const auto& [id, s] : sync_.items()) {
            if (slicedCount >= sliceCap) break;
            if (!s.mine) continue;
            if (afterCursor ? (id <= sampleCursor_) : (id > sampleCursor_)) continue;
            const auto bit = bindings_.find(id);
            if (bit == bindings_.end() || !bit->second.ref.valid()) continue;
            const bool isPlayerVeh = s.desc.kind == Thing::Vehicle && bit->second.ref == car;
            if (isPlayerVeh || s.priority == EntityPriority::PlayerVehicle || s.priority == EntityPriority::Mission)
                continue;
            // Whichever player is closer: a car beside the partner matters as much as one beside us.
            float distHere = length(bit->second.pos - here);
            if (peer) distHere = std::min(distHere, length(bit->second.pos - peerPos));
            const bool rolling = s.desc.kind == Thing::Vehicle && length(bit->second.lastFrame.vel) > 1.f;
            uint32_t periodMs =
                perf ? perf->samplePeriodMs(s.priority, false, distHere, rolling)
                     : (s.priority == EntityPriority::Ambient ? (distHere > 75.f ? 350u : 220u) : 85u);
            // Parked cars are many and stay where they are: leave the reads to what moves.
            if (s.priority == EntityPriority::Ambient && s.desc.kind == Thing::Vehicle && distHere > 30.f &&
                PopulationController::isStillAmbient(s))
                periodMs *= 2u;
            if (!bit->second.sampled || (now - bit->second.sampled) >= periodMs) {
                slicedIds[slicedCount++] = id;
                sampleCursor_ = id;
            }
        }
    };
    pickDueSlice(true);
    if (slicedCount < sliceCap) pickDueSlice(false);
    auto isInSlice = [&](NetId id) {
        for (uint8_t i = 0; i < slicedCount; ++i)
            if (slicedIds[i] == id) return true;
        return false;
    };

    const int localSeat = lf.valid ? lf.mySeat : seatOf(me, car);
    uint16_t farMissionFound = 0;
    std::vector<NetId> gone;
    for (const auto& [id, s] : sync_.items()) {
        if ((s.desc.flags & kDescMission) != 0 && length(s.frame.pos - here) > 150.f) farMissionFound++;
        auto& b = bindings_[id];
        const Thing kind = s.desc.kind;

        if (s.mine) {
            const bool isPlayerVeh = kind == Thing::Vehicle && b.ref == car;
            const bool isCritical =
                isPlayerVeh || s.priority == EntityPriority::PlayerVehicle || s.priority == EntityPriority::Mission;
            bool wantSample = b.following;
            if (!wantSample) {
                if (isCritical) {
                    const float distHere = length(b.pos - here);
                    const uint32_t periodMs =
                        perf ? perf->samplePeriodMs(s.priority, isPlayerVeh, distHere)
                             : (isPlayerVeh ? 30u : 60u);
                    wantSample = !b.sampled || (now - b.sampled) >= periodMs;
                } else {
                    wantSample = isInSlice(id);
                }
            }
            const bool wantValidate =
                wantSample || !b.nextValidate || timeDiff(now, b.nextValidate) >= 0;
            if (b.ref.valid() && wantValidate) {
                if (!exists(b.ref)) {
                    indexUnbind(b.ref);
                    if (b.created) entityUntrack(b.ref);
                    b = {};
                } else {
                    b.nextValidate = now + 600u + ((static_cast<uint32_t>(id) * 29u) % 200u);
                }
            }
            if (!b.ref.valid()) {
                gone.push_back(id);
                continue;
            }
            if (b.following) {
                // Ownership transferred TO us: unlock local simulation cleanly.
                ENTITY::SET_ENTITY_INVINCIBLE(b.ref, FALSE);
                if (kind == Thing::Ped) {
                    PED::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(b.ref, FALSE);
                    PED::SET_PED_CAN_RAGDOLL(b.ref, TRUE);
                } else if (kind == Thing::Vehicle) {
                    // S4.3: preserve engine state and rolling speed across ownership handoff.
                    if ((s.frame.vehFlags & kVehFlagEngineOn) != 0)
                        VEHICLE::SET_VEHICLE_ENGINE_ON(b.ref, TRUE, TRUE, TRUE);
                    if (length(s.frame.vel) > 0.25f) ENTITY::SET_ENTITY_VELOCITY(b.ref, toGame(s.frame.vel));
                    if (ecs::canSetVehicleHandbrake(b.ref)) VEHICLE::SET_VEHICLE_HANDBRAKE(b.ref, FALSE);
                }
                b.following = false;
                b.handedAway = false;
                b.deadApplied = false;
                b.killedConfirmed = false;
                b.wasAlive = (kind == Thing::Ped) && !PED::IS_PED_DEAD_OR_DYING(b.ref, TRUE);
                b.sampled = 0;
                b.nextSlowFlags = 0;
            }
            if (kind == Thing::Vehicle && s.pinned && !missionActive_) {
                // A mission's car after the mission, or a main character's: no longer kept from the partner.
                Description open = s.desc;
                open.flags &= static_cast<decltype(open.flags)>(~kDescMission);
                sync_.updateDescription(id, std::move(open));
            }
            // Priority & ambient outfit/mod diff check (fast SEH reads allow 4/tick; priority bypasses 40 ms gap).
            const bool isAmbient = s.priority == EntityPriority::Ambient;
            const bool allowPeriodicVeh = kind == Thing::Vehicle && vehLiveAppearance_ && !isAmbient && !isPlayerVeh;
            const uint32_t pollPeriodMs = 4000u;
            const bool wantHeavyDesc =
                (kind == Thing::Vehicle ? vehicleLooks_ : cfg_.appearance) &&
                (b.needsFullDesc || (kind == Thing::Vehicle && !b.readAgain && b.nextDescPoll && timeDiff(now, b.nextDescPoll) >= 0) ||
                 (allowPeriodicVeh && (!b.nextDescPoll || timeDiff(now, b.nextDescPoll) >= 0)));
            const bool isPriority = s.priority >= EntityPriority::Interacted;
            const bool heavyGateOk =
                isPriority ||
                (perf ? perf->allowHeavyDescTimed(scanRanThisTick, now, lastHeavyDescAt_, 40u)
                      : (!scanRanThisTick && (!lastHeavyDescAt_ || timeDiff(now, lastHeavyDescAt_) >= 40)));
            if (wantHeavyDesc && (kind == Thing::Vehicle || (kind == Thing::Ped && !(s.desc.flags & kDescAnimal))) &&
                heavyDescThisTick < kMaxHeavyDescPerTick && heavyGateOk) {
                if (!b.needsFullDesc) b.readAgain = true;  // once more after four seconds: the car may not have been finished
                b.needsFullDesc = false;
                b.nextDescPoll = now + pollPeriodMs;
                ++heavyDescThisTick;
                lastHeavyDescAt_ = now ? now : 1u;
                Description fresh = readDescription(b.ref, kind, (s.desc.flags & kDescMission) != 0, true);
                if (kind == Thing::Vehicle)
                    logLooks("own", id, b.ref, fresh, fresh.baseItem, fresh.presetHash,
                             static_cast<int>(fresh.modItems.size()), 0, 0);
                if (sync_.updateDescription(id, std::move(fresh))) {
                    if (kind == Thing::Vehicle && onAppearanceUpdate_) onAppearanceUpdate_();
                    if (cfg_.probe) {
                        char line[160];
                        std::snprintf(line, sizeof(line), "LuzLink: entity %u description updated (Life::Update)",
                                      unsigned(id));
                        logLine(line);
                    }
                }
            }
            if (!wantSample) continue;
            const bool wantSlowFlags = !b.sampled || !b.nextSlowFlags || timeDiff(now, b.nextSlowFlags) >= 0;
            const bool fullFlags = wantSlowFlags && (isCritical || slowFlagsRefreshedThisTick < kMaxSlowFlagsPerTick);
            const bool lightAmb = isAmbient && !isPlayerVeh;
            EntityFrame f = readFrame(b.ref, kind, now, fullFlags, lightAmb, &b, me, puppet, shareCops);
            if (fullFlags) {
                if (!isCritical) ++slowFlagsRefreshedThisTick;
                const uint32_t sfPeriod =
                    perf ? perf->slowFlagsPeriodMs(s.priority, isPlayerVeh) : (lightAmb ? 500u : 200u);
                b.nextSlowFlags = now + sfPeriod;
            }
            if (id == trailer_ && kind == Thing::Vehicle && !(f.seats & 1)) {
                const auto* truck = sync_.find(tractor_);
                if (truck && truck->mine && !truck->frame.tractor) {
                    f.tractor = tractor_;
                    f.vehFlags |= kVehFlagTowed;
                }
            }
            const uint32_t dt = now - b.sampled;
            if (b.sampled && dt && dt <= 750) {
                f.vel = (f.pos - b.pos) * (1000.f / dt);
                if (length(f.vel) > 300.f) f.vel = {};
            }
            if (lightAmb && kind == Thing::Ped &&
                !(f.pedFlags & (kPedFlagInVehicle | kPedFlagDead | kPedFlagRagdoll))) {
                const float spd = std::hypot(f.vel.x, f.vel.y);
                f.gait = spd > 5.5f ? Move::Sprint : spd > 2.5f ? Move::Run : spd > 0.35f ? Move::Walk : Move::Still;
            }
            if (kind == Thing::Ped && (s.desc.flags & kDescAnimal) && std::fabs(f.vel.z) > 0.4f)
                f.pedFlags |= kPedFlagAnimalAlerted;
            if (kind == Thing::Ped) {
                const bool deadNow = (f.pedFlags & kPedFlagDead) != 0;
                if (b.wasAlive && deadNow) {
                    b.wasAlive = false;
                    if (onOwnedPedDied_) onOwnedPedDied_(id, f.pos, f.vel);
                } else if (!deadNow) {
                    b.wasAlive = true;
                }
            }
            b.lastFrame = f;
            b.pos = f.pos;
            b.sampled = now;
            const bool localDrivesThis = (kind == Thing::Vehicle && b.ref == car && localSeat == -1);
            const bool yielded = (id == swapTransferId_ || id == carjackYieldId_);
            const bool blockedByPersonal = (id == personalLockId_);
            // S4.3 / S4.10: clear seat-0 in the transfer frame when yielding or when partner's puppet is seated.
            if (kind == Thing::Vehicle && !suspended && !s.pinned && !blockedByPersonal) {
                if (yielded) {
                    f.seats &= ~1u;
                } else if (puppet.valid() && (f.seats & 1u) && !localDrivesThis && peer &&
                           length(f.pos - peerPos) < 12.f) {
                    const Entity drv = VEHICLE::GET_PED_IN_VEHICLE_SEAT(b.ref, -1);
                    if (drv.valid() && drv == puppet) f.seats &= ~1u;
                }
            }
            const bool isCopPed =
                (kind == Thing::Ped) && (((f.combatFlags & kCombatFlagPolice) != 0) || ecs::isPedACopSafe(b.ref));
            if (b.keptToPartner && (!shareCops || !targetPuppet || !exists(puppet)) && exists(b.ref)) {
                b.keptToPartner = false;  // the chase is over: the game's again
                PED::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(b.ref, FALSE);
            }
            if (host_ && shareCops && targetPuppet && isCopPed && exists(puppet) &&
                !(f.pedFlags & (kPedFlagDead | kPedFlagRagdoll | kPedFlagInVehicle)) &&
                (!b.nextTargetCheckMs || timeDiff(now, b.nextTargetCheckMs) >= 0)) {
                b.nextTargetCheckMs = now + 750u + ((static_cast<uint32_t>(id) * 43u) % 250u);
                if (ecs::canUsePedIntelligence(b.ref)) {
                    if (nativeExists(kRegisterTarget)) PED::REGISTER_TARGET(b.ref, puppet, TRUE);
                    const float dMe = length(f.pos - here);
                    const float dPup = length(f.pos - peerPos);
                    const bool targetingMe = PED::IS_PED_IN_COMBAT(b.ref, me) != FALSE;
                    const bool targetingPup = PED::IS_PED_IN_COMBAT(b.ref, puppet) != FALSE;
                    // The game's police only know this player as wanted. Whoever is clearly closer to the partner goes for
                    // the partner; with both side by side, every other one.
                    // Whoever lies on the ground is left alone: then all of them go for the other one.
                    const bool wanted = PLAYER::GET_PLAYER_WANTED_LEVEL(me) > 0;
                    const bool forPartner = wanted && !peerDown_ && dPup < 120.f &&
                                            (meDown_ || dPup + 6.f < dMe || (dPup < dMe + 6.f && (id & 1u) != 0));
                    // The game's police think again all the time and only know this player: kept to it meanwhile.
                    if (forPartner != b.keptToPartner) {
                        b.keptToPartner = forPartner;
                        PED::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(b.ref, forPartner ? TRUE : FALSE);
                        if (!forPartner && targetingPup) TASK::CLEAR_PED_TASKS(b.ref, FALSE, FALSE);
                    }
                    if (forPartner && !targetingPup && nativeExists(kTaskCombatPed))
                        TASK::TASK_COMBAT_PED(b.ref, puppet, 0, 0, 16, 0);
                    ++copsSeen_[targetingPup ? 1 : targetingMe ? 0 : 2];
                } else {
                    ++copsSeen_[3];
                }
            }
            const bool canTransfer =
                !suspended && !s.pinned && !blockedByPersonal &&
                ((kind == Thing::Vehicle && (!localDrivesThis || yielded)) ||
                 // The dead go to whoever carries them; they are only given when asked for.
                 (kind == Thing::Ped && cfg_.pedHandoff && !(f.pedFlags & kPedFlagInVehicle) &&
                  (!isCopPed || (f.pedFlags & kPedFlagDead))));
            sync_.update(id, f, canTransfer);
            continue;
        }

        // Validate remote entity liveness on a staggered 600 ms cadence (lock-free on 1.0.2.1).
        if (b.ref.valid() && (!b.nextValidate || timeDiff(now, b.nextValidate) >= 0)) {
            if (!exists(b.ref)) {
                indexUnbind(b.ref);
                if (b.created) entityUntrack(b.ref);
                b = {};
            } else {
                b.nextValidate = now + 600u + ((static_cast<uint32_t>(id) * 29u) % 200u);
            }
        }

        if (!s.visible || suspended) continue;
        const uint32_t maxExtrapMs =
            (kind == Thing::Vehicle && vehTypeProfiles_)
                ? static_cast<uint32_t>(vehicleProfile(VehicleDetailController::classifyModel(s.desc.model)).maxExtrapolateS * 1000.f)
                : 250u;
        auto f = sampleFrame(s, renderTime, maxExtrapMs);
        if (kind == Thing::Vehicle && f.tractor && !(f.seats & 1)) {
            const auto* truck = sync_.find(f.tractor);
            const Entity anchor = entityOf(f.tractor);
            if (truck && !truck->mine && truck->desc.kind == Thing::Vehicle &&
                !truck->frame.tractor && exists(anchor)) {
                const auto target = sampleFrame(*truck, renderTime, maxExtrapMs);
                // Preserve articulation from the trailer stream while following tractor playout error.
                f.pos = anchoredPosition(f, target, position(anchor));
            }
        }
        const bool isMission = (s.desc.flags & kDescMission) != 0;
        const float distHere = length(f.pos - here);
        if (isMission && missionFarActive_ && distHere > 150.f && distHere <= missionFarRangeM_ &&
            (!nextMissionColPreload_ || timeDiff(now, nextMissionColPreload_) >= 0)) {
            nextMissionColPreload_ = now + 2000;
            STREAMING::REQUEST_COLLISION_AT_COORD(toGame(f.pos));
        }
        if (!b.ref.valid()) continue;

        if (kind == Thing::Vehicle && b.created && (!b.nextCopyCheck || timeDiff(now, b.nextCopyCheck) >= 0)) {
            b.nextCopyCheck = now + 1000u + (static_cast<uint32_t>(id) * 13u) % 200u;
            if (exists(b.ref) && !ENTITY::IS_ENTITY_VISIBLE(b.ref)) {
                ENTITY::SET_ENTITY_VISIBLE(b.ref, TRUE);
                ENTITY::SET_ENTITY_ALPHA(b.ref, 255, FALSE);
                if (unhiddenCarLogs_ < 15) {
                    ++unhiddenCarLogs_;
                    char line[128];
                    std::snprintf(line, sizeof(line), "LuzLink: car %u model %016llX was invisible, shown again", unsigned(id),
                                  static_cast<unsigned long long>(s.desc.model));
                    shareLog(line);
                }
            }
        }

        // A copy that died or went invisible although the partner's person is well stays that way: the game does not
        // bring it back. Make it anew.
        if (kind == Thing::Ped && b.created && !b.killedConfirmed && !(f.pedFlags & kPedFlagDead) &&
            (!b.nextCopyCheck || timeDiff(now, b.nextCopyCheck) >= 0) && exists(b.ref)) {
            b.nextCopyCheck = now + 500u + (static_cast<uint32_t>(id) * 13u) % 100u;
            if (!PED::IS_PED_DEAD_OR_DYING(b.ref, TRUE)) {
                b.deadCopySince = 0;
                if (!ENTITY::IS_ENTITY_VISIBLE(b.ref)) {
                    ENTITY::SET_ENTITY_VISIBLE(b.ref, TRUE);
                    ENTITY::SET_ENTITY_ALPHA(b.ref, 255, FALSE);
                    ++unhidden_;
                }
            } else if (!b.deadCopySince) {
                b.deadCopySince = now ? now : 1u;
            } else if (timeDiff(now, b.deadCopySince) >= 1500 && remade_[id] < 2) {
                ++remade_[id];  // twice at most: better one lying there than one that comes and goes
                dropSpawn(b);
                indexUnbind(b.ref);
                deleteEntity(b.ref);
                b = {};
                b.retry = now + 1000;
                ++revived_;
                continue;
            }
        }

        // Transition into remote follower mode (also protects ex-local native entities handed away!).
        if (!b.following) {
            if (!b.created) b.handedAway = true;
            ENTITY::SET_ENTITY_AS_MISSION_ENTITY(b.ref, TRUE, TRUE);
            ENTITY::SET_ENTITY_INVINCIBLE(b.ref, TRUE);
            if (kind == Thing::Ped) {
                ENTITY::SET_ENTITY_CAN_BE_DAMAGED(b.ref, TRUE);
                PED::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(b.ref, TRUE);
                PED::SET_PED_CAN_RAGDOLL(b.ref, FALSE);
            } else if (kind == Thing::Pickup) {
                protectRemotePickupCopy(b.ref);
            }
            b.following = true;
            b.nextTaskMs = 0;
        }

        // Apply initial or updated appearance/mods (priority entities apply immediately; ambient capped to 4/tick).
        const bool isPriorityApply = s.priority >= EntityPriority::Interacted;
        const bool applyGateOk =
            appliedDescThisTick < 4 && (isPriorityApply || !lastApplyDescAt_ || timeDiff(now, lastApplyDescAt_) >= 40);
        if (applyGateOk && b.appliedDescVersion != s.descVersion && b.descRetryCount < 3 &&
            (!b.nextDescRetry || timeDiff(now, b.nextDescRetry) >= 0)) {
            ++appliedDescThisTick;
            lastApplyDescAt_ = now ? now : 1u;
            std::string method;
            const bool ok = applyDescription(b.ref, s.desc, &method);
            if (ok) {
                b.appliedDescVersion = s.descVersion;
                b.descRetryCount = 0;
                b.looksAt = kind == Thing::Vehicle && vehicleLooks_ ? now + 1500u : 0u;
                b.looksTries = 0;
            } else {
                ++b.descRetryCount;
                b.nextDescRetry = now + 750u * b.descRetryCount;
            }
            if (cfg_.probe) {
                char line[192];
                std::snprintf(line, sizeof(line), "LuzLink: entity %u apply desc v%u (%s -> %s)", unsigned(id),
                              s.descVersion, method.c_str(), ok ? "ok" : "retry");
                logLine(line);
            }
        }

        // Did the paint and parts stay on? Put on right after the car was made, some do not.
        if (kind == Thing::Vehicle && b.looksAt && timeDiff(now, b.looksAt) >= 0 && b.appliedDescVersion == s.descVersion) {
            b.looksAt = 0;
            std::vector<uint32_t> have;
            uint32_t base = 0, preset = 0;
            const int n = readVehMods(b.ref, have, base, preset);
            unsigned missing = 0;
            for (const uint32_t item : s.desc.modItems)
                if (item != 0 && std::find(have.begin(), have.end(), item) == have.end()) ++missing;
            const bool wrong = missing > 0 || (s.desc.presetHash != 0 && s.desc.presetHash != preset);
            if (wrong && b.looksTries < 3) {
                ++b.looksTries;
                applyDescription(b.ref, s.desc, nullptr);
                b.looksAt = now + 1500u;
            }
            logLooks("copy", id, b.ref, s.desc, base, preset, n, missing, b.looksTries);
        }

        // Local player entered driver seat of remote car -> ask for ownership (when autoTakeover is active).
        if (kind == Thing::Vehicle && b.ref == car && localSeat == -1) {
            if (autoVehTakeover && (!b.asked || now - b.asked >= 1000) && sync_.request(link, id)) b.asked = now;
            continue;
        }

        // A body this player moves (carries, drags, throws) while it lies still for its owner: it becomes this player's,
        // or it would be put back to where the owner has it.
        if (kind == Thing::Ped && (f.pedFlags & kPedFlagDead) && !(f.pedFlags & kPedFlagInVehicle) && !car.valid()) {
            const Vec3 at = position(b.ref);
            const bool held = ENTITY::IS_ENTITY_ATTACHED_TO_ENTITY(b.ref, me) != FALSE;
            if (length(at - here) < 4.f && (held || (length(f.pos - at) > 0.7f && length(f.vel) < 0.5f))) {
                if (!b.asked || now - b.asked >= 400) {
                    if (sync_.request(link, id) && bodyLogs_ < 20) {
                        ++bodyLogs_;
                        char line[128];
                        std::snprintf(line, sizeof(line), "LuzLink: body %u: you move it%s, asking for it", unsigned(id),
                                      held ? " (carried)" : "");
                        shareLog(line);
                    }
                    b.asked = now;
                }
                continue;
            }
        }

        const bool localRidingOrEntering =
            kind == Thing::Vehicle &&
            (b.ref == car || (ecs::canUsePedIntelligence(me) && PED::IS_PED_GETTING_INTO_A_VEHICLE(me) &&
                              PED::GET_VEHICLE_PED_IS_ENTERING(me, FALSE) == b.ref));
        // Distance-tiered Guest follow pacing keeps 112-160 remote entities smooth while combat/cops stay 1-tick crisp.
        const bool isCombatPed = (kind == Thing::Ped) && ((f.pedFlags & kPedFlagCombat) != 0);
        const uint32_t followStride =
            (localRidingOrEntering || isMission || isCombatPed || distHere <= 55.f)
                ? 1u
                : (distHere <= 120.f ? 2u : (distHere <= 170.f ? 3u : 4u));
        if (followStride > 1u && ((tickCounter_ + id) % followStride) != 0u) continue;
        followEntity(b.ref, kind, s.desc, f, b, now, localRidingOrEntering, me, puppet, peerPos);
    }

    farMissionCount_ = farMissionFound;

    for (auto id : gone) {
        if (sync_.remove(link, id)) {
            auto it = bindings_.find(id);
            if (it != bindings_.end()) {
                dropSpawn(it->second);
                indexUnbind(it->second.ref);
                bindings_.erase(it);
            }
        }
    }

    if (peer && !suspended) {
        sync_.evaluateHandoffs(link, here, peer->pos, now, cfg_);
        sync_.publish(link, pacer, peer->pos, now, cfg_);
    }
}

}  // namespace luzlink::game
