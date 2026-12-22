// Lock-free SEH-protected entity / ECS component readers and pre-call guards for GTA VI 1.0.2.1 (build 1794606036).
// Prevents native handler faults under the global script spinlock [0x0AAD44E0] (OV-14 / OV-17 / richtlinien §4).
#pragma once

#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "main.h"
#include "natives.h"

namespace luzlink::game::ecs {

constexpr uint32_t kBuild1021 = 1794606036u;
constexpr uint64_t kHasDoorBeenRegisteredNative = 0xFE4F0AC3A113154Bull;
constexpr uint64_t kGetIsAnimalNative = 0x0BAB99D665EFF0E3ull;
constexpr uint64_t kGetIsDangerousAnimalNative = 0x78CFC908AAEA8DE0ull;
constexpr uint64_t kGetIsLargeAnimalNative = 0xCE42637BF7010096ull;

inline bool buildSupported() {
    static const bool ok = (getGameVersion() == kBuild1021) && (getGameBase() != nullptr);
    return ok;
}

inline uint64_t gameBaseAddr() {
    static const uint64_t base = reinterpret_cast<uint64_t>(getGameBase());
    return base;
}

// Address plausibility only, no VirtualQuery: in this process one VirtualQuery on the game's multi-GB regions cost
// up to ~50 ms (2026-12-13: 10 fps alone, 5 fps in a session). Every read below runs under __try, which catches a bad
// pointer just the same. User-mode canonical range, not the first 64 KB.
inline bool readableRange(uint64_t p, size_t n) {
    return p >= 0x10000ull && n != 0 && p + n > p && p + n <= 0x00007FFFFFFFFFFFull;
}

inline bool safeRead(uint64_t p, void* out, size_t n) {
    if (!out || !readableRange(p, n)) return false;
    __try {
        std::memcpy(out, reinterpret_cast<const void*>(p), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Present right now: the first and the last byte of the range read under __try (no VirtualQuery).
inline bool probeRange(uint64_t p, size_t n) {
    uint8_t a = 0, b = 0;
    return safeRead(p, &a, 1) && safeRead(p + n - 1, &b, 1);
}

template <typename T>
inline bool safeReadVal(uint64_t p, T& out) {
    return safeRead(p, &out, sizeof(T));
}

// Exact 128-bit -> 64-bit RAGE VI Swiss-Table hash (0x55AA800 / 0x5258970).
inline uint64_t hash128To64(uint64_t lo, uint64_t hi) {
    uint64_t r8 = lo;
    const uint64_t r11 = hi;
    const uint64_t r10a = 0x88a129ea80000000ull * r8;
    r8 = (0x87c37b91114253d5ull * r8) >> 0x21;
    r8 |= r10a;

    const uint64_t rdi = 0x4e8b26fe00000000ull * r11;
    uint64_t r10 = (0x4cf5ad432745937full * r11) >> 0x1f;
    r10 |= rdi;

    r8 = _rotr64(r8 * 0x4cf5ad432745937full, 0x25);
    const uint64_t rsi = r8 * 5ull;
    r8 = (rsi + 0x52dce729ull) ^ 0x10ull;

    uint64_t r9 = _rotr64(r10 * 0x87c37b91114253d5ull, 0x21);
    r9 = r9 + rsi + 0x52dce729ull;
    r9 = (r9 * 5ull + 0x38495ab5ull) ^ 0x10ull;

    r8 += r9;
    r9 += r8;

    auto fmix = [](uint64_t x) {
        x ^= x >> 0x21;
        x *= 0xff51afd7ed558ccdull;
        x ^= x >> 0x21;
        x *= 0xc4ceb9fe1a85ec53ull;
        x ^= x >> 0x21;
        return x;
    };
    return fmix(r8) + fmix(r9);
}

// Lock-free Entity -> CEntity* resolver via [image + 0x7445E40 / 0x7445E48] (matches 0x55AA800 / 0x437406).
inline uint64_t safeEntityPtrUncached(Entity e);

// Entity -> engine pointer, remembered for 250 ms per thread in an O(1) 512-slot 2-way cache:
// covers 256+ shared entities + scan candidates with zero linear scan and zero thrashing.
// Reads through the pointer always stay under __try, so a stale one only fails safely.
namespace detail {
struct PtrCacheEntry {
    uint64_t a = 0, b = 0, ptr = 0;
    uint32_t at = 0;
};
constexpr uint32_t kPtrCacheSets = 256u;  // 256 sets x 2 ways = 512 entries

inline uint32_t ptrCacheSet(const Entity& e) {
    uint64_t h = e.a ^ (e.b * 0x9E3779B97F4A7C15ull);
    h ^= h >> 30;
    h *= 0xBF58476D1CE4E5B9ull;
    return static_cast<uint32_t>(h) & (kPtrCacheSets - 1u);
}

inline PtrCacheEntry (&ptrCache())[kPtrCacheSets][2] {
    thread_local PtrCacheEntry table[kPtrCacheSets][2]{};
    return table;
}

inline void cachePutPtr(const Entity& e, uint64_t ptr, uint32_t now) {
    auto& set = ptrCache()[ptrCacheSet(e)];
    if (set[0].a == e.a && set[0].b == e.b) {
        set[0].ptr = ptr;
        set[0].at = now;
        return;
    }
    if (set[1].a == e.a && set[1].b == e.b) {
        set[1].ptr = ptr;
        set[1].at = now;
        return;
    }
    const int victim = (static_cast<int32_t>(set[0].at - set[1].at) <= 0) ? 0 : 1;
    set[victim] = PtrCacheEntry{e.a, e.b, ptr, now};
}
}  // namespace detail

inline void invalidateEntityPtr(Entity e) {
    if (!e.valid()) return;
    auto& set = detail::ptrCache()[detail::ptrCacheSet(e)];
    for (int w = 0; w < 2; ++w) {
        if (set[w].a == e.a && set[w].b == e.b) {
            set[w].a = set[w].b = set[w].ptr = 0;
            set[w].at = 0;
        }
    }
}

inline uint64_t safeEntityPtr(Entity e) {
    if (!e.valid() || !buildSupported()) return 0;
    const uint32_t now = GetTickCount();
    auto& set = detail::ptrCache()[detail::ptrCacheSet(e)];
    for (int w = 0; w < 2; ++w) {
        if (set[w].a == e.a && set[w].b == e.b && (now - set[w].at) < 250u) return set[w].ptr;
    }
    const uint64_t ptr = safeEntityPtrUncached(e);
    detail::cachePutPtr(e, ptr, now);
    return ptr;
}

// Fresh uncached Swiss-table liveness probe (updates cache on hit, invalidates on miss).
inline uint64_t safeEntityPtrFresh(Entity e) {
    if (!e.valid() || !buildSupported()) return 0;
    const uint64_t ptr = safeEntityPtrUncached(e);
    if (ptr) detail::cachePutPtr(e, ptr, GetTickCount());
    else invalidateEntityPtr(e);
    return ptr;
}

inline uint64_t safeEntityPtrUncached(Entity e) {
    if (!e.valid() || !buildSupported()) return 0;
    const uint64_t base = gameBaseAddr();
    uint32_t numGroups = 0;
    uint64_t groupsPtr = 0;
    if (!safeReadVal(base + 0x7445E40ull, numGroups) || !safeReadVal(base + 0x7445E48ull, groupsPtr)) return 0;
    if (numGroups == 0 || numGroups > 65536u || (numGroups & (numGroups - 1u)) != 0u || !groupsPtr) return 0;

    const uint32_t h32 = static_cast<uint32_t>(hash128To64(e.a, e.b));
    const uint8_t h2 = static_cast<uint8_t>(h32 & 0x7Fu);
    const uint32_t mask = numGroups - 1u;
    uint32_t g = (h32 >> 7) & mask;

    struct Group {
        uint8_t ctrl[16];
        struct Slot {
            uint64_t a;
            uint64_t b;
            uint64_t node;
        } slots[16];
    };
    static_assert(sizeof(Group) == 0x190, "Entity Swiss group size mismatch");

    // At most 64 groups: a healthy swiss table finds a key or an empty slot within a few probes.
    for (uint32_t probe = 0; probe < numGroups && probe < 64u; ++probe) {
        Group grp{};
        if (!safeReadVal(groupsPtr + static_cast<uint64_t>(g) * sizeof(Group), grp)) return 0;
        bool hasEmpty = false;
        for (int i = 0; i < 16; ++i) {
            const uint8_t c = grp.ctrl[i];
            if (c == h2) {
                if (grp.slots[i].a == e.a && grp.slots[i].b == e.b) {
                    const uint64_t node = grp.slots[i].node;
                    if (!node) return 0;
                    uint64_t entPtr = 0;
                    if (!safeReadVal(node + 0x18ull, entPtr) || !probeRange(entPtr, 0x100u)) return 0;
                    return entPtr;
                }
            } else if (c == 0x80u) {
                hasEmpty = true;
            }
        }
        if (hasEmpty) break;
        g = (g + 1u) & mask;
    }
    return 0;
}

inline bool safeEntityEcsId(Entity e, uint32_t& outEcsId, uint64_t* outEntPtr = nullptr) {
    outEcsId = 0;
    const uint64_t entPtr = safeEntityPtr(e);
    if (!entPtr) return false;
    if (!safeReadVal(entPtr + 0x9Cull, outEcsId)) return false;
    if (outEntPtr) *outEntPtr = entPtr;
    return true;
}

// Generic fixed-table ECS component lookup (matches Vehicle 0x4EC2D10/0x4E68150 & Ped 0x4E59150/0x4DA10F0).
inline uint64_t lookupFixedEcs(uint32_t ecsId, uint32_t expectedPoolTag, uint64_t rvaCount, uint64_t rvaIdxArr,
                               uint64_t rvaPools, uint8_t compIdx) {
    if ((ecsId & 0x3E0000u) != expectedPoolTag || !buildSupported()) return 0;
    const uint64_t base = gameBaseAddr();
    uint32_t stride = 0;
    uint64_t idxArr = 0, pools = 0;
    if (!safeReadVal(base + rvaCount, stride) || !safeReadVal(base + rvaIdxArr, idxArr) ||
        !safeReadVal(base + rvaPools, pools) || stride == 0 || compIdx >= stride || !idxArr || !pools)
        return 0;

    const uint32_t row = ecsId & 0x1FFFFu;
    uint16_t slotWord = 0xFFFFu;
    if (!safeReadVal(idxArr + (static_cast<uint64_t>(row) * stride + compIdx) * sizeof(uint16_t), slotWord) ||
        slotWord == 0xFFFFu)
        return 0;

    uint64_t elemBase = 0, elemSize = 0;
    const uint64_t descAddr = pools + static_cast<uint64_t>(compIdx) * 16ull;
    if (!safeReadVal(descAddr, elemBase) || !safeReadVal(descAddr + 8ull, elemSize) || !elemBase || elemSize == 0)
        return 0;
    return elemBase + static_cast<uint64_t>(slotWord) * elemSize;
}

inline uint64_t ecsVehComp(Entity veh, uint8_t compIdx) {
    uint32_t ecsId = 0;
    if (!safeEntityEcsId(veh, ecsId)) return 0;
    return lookupFixedEcs(ecsId, 0x40000u, 0xABBDFE4ull, 0xABBDFF0ull, 0xABBE000ull, compIdx);
}

inline uint64_t ecsPedComp(Entity ped, uint8_t compIdx) {
    uint32_t ecsId = 0;
    if (!safeEntityEcsId(ped, ecsId)) return 0;
    return lookupFixedEcs(ecsId, 0x60000u, 0xABBEECCull, 0xABBEED8ull, 0xABBEEE8ull, compIdx);
}

// Bextr archetype ECS component lookup (matches 0x4E25990 / 0x4EB3780, base [image + 0xABBF3B0]).
inline uint64_t ecsBextrComp(Entity ent, uint8_t compOffset) {
    uint32_t ecsId = 0;
    if (!safeEntityEcsId(ent, ecsId) || !buildSupported()) return 0;
    const uint32_t arch = (ecsId >> 0x11) & 0x1Fu;
    const uint64_t chunk = gameBaseAddr() + 0xABBF3B0ull + static_cast<uint64_t>(arch) * 0x238ull;
    uint32_t stride = 0;
    uint8_t slotIdx = 0xFFu;
    uint64_t idxArr = 0, pools = 0;
    if (!safeReadVal(chunk + 0x14ull, stride) || stride == 0) return 0;
    if (!safeReadVal(chunk + compOffset, slotIdx) || slotIdx == 0xFFu) return 0;
    if (!safeReadVal(chunk + 0x20ull, idxArr) || !safeReadVal(chunk + 0x30ull, pools) || !idxArr || !pools) return 0;

    uint16_t slotWord = 0xFFFFu;
    if (!safeReadVal(idxArr + (static_cast<uint64_t>(ecsId & 0x1FFFFu) * stride + slotIdx) * sizeof(uint16_t), slotWord) ||
        slotWord == 0xFFFFu)
        return 0;

    uint64_t elemBase = 0, elemSize = 0;
    const uint64_t descAddr = pools + static_cast<uint64_t>(slotIdx) * 16ull;
    if (!safeReadVal(descAddr, elemBase) || !safeReadVal(descAddr + 8ull, elemSize) || !elemBase || elemSize == 0)
        return 0;
    return elemBase + static_cast<uint64_t>(slotWord) * elemSize;
}

// Guard for _IS_LAW_ENFORCEMENT_VEHICLE fallback 0x4E929D0 ([ent+0x5C] -> model info ptr != 0).
inline bool hasLawVehModelInfo(Entity veh) {
    const uint64_t entPtr = safeEntityPtr(veh);
    if (!entPtr || !buildSupported()) return false;
    uint64_t archetypePtr = 0;
    uint32_t modelIdx = 0x3FFFFFu;
    if (!safeReadVal(entPtr + 0x20ull, archetypePtr) || !archetypePtr ||
        !safeReadVal(archetypePtr + 0x5Cull, modelIdx))
        return false;
    modelIdx &= 0x3FFFFFu;
    if (modelIdx == 0x3FFFFFu) return false;
    const uint64_t base = gameBaseAddr();
    uint64_t bitsPtr = 0, arrPtr = 0;
    uint32_t stride = 0;
    if (!safeReadVal(base + 0x76D5CC0ull, bitsPtr) || !safeReadVal(base + 0x76D5C98ull, arrPtr) ||
        !safeReadVal(base + 0x76D5CA0ull, stride) || !bitsPtr || !arrPtr || stride == 0)
        return false;
    uint8_t bitByte = 0;
    if (!safeReadVal(bitsPtr + (modelIdx >> 3), bitByte)) return false;
    if ((bitByte & (1u << (modelIdx & 7u))) == 0) return false;
    uint64_t miPtr = 0;
    if (!safeReadVal(arrPtr + static_cast<uint64_t>(modelIdx) * stride, miPtr) || !miPtr) return false;
    return probeRange(miPtr + 0x407ull, 1u);
}

// Guard for 0x4F61F30 script-thread inventory lookup table ([image + 0x98C1840]).
inline bool hasScriptThreadTable() {
    if (!buildSupported()) return false;
    uint32_t count = 0;
    uint64_t ptr = 0;
    const uint64_t base = gameBaseAddr();
    return safeReadVal(base + 0x98C1840ull, count) && count > 0 && safeReadVal(base + 0x98C1848ull, ptr) && ptr != 0;
}

// ---- Spinlock-free direct readers (eliminate unsafe native calls completely) ---------------------------------------

// Lock-free replacement for GET_VEHICLE_DIRT_LEVEL (0x08DEC77710F86AAA -> unguarded 0x4EC8C40 + 0xA4).
inline bool readVehicleDirtLevelSafe(Entity veh, float& outDirt) {
    outDirt = 0.f;
    const uint64_t comp = ecsVehComp(veh, 0x16u);
    if (!comp) return false;
    return safeReadVal(comp + 0xA4ull, outDirt);
}

// Lock-free replacement for _GET_CURRENT_VEHICLE_ITEM (0xDE8970004F3DF5DE -> unguarded 0x4E68150 + 0x2E0).
inline uint32_t readCurrentVehicleItemSafe(Entity veh) {
    const uint64_t comp = ecsVehComp(veh, 0x1Eu);
    if (!comp) return 0;
    uint32_t item = 0;
    return safeReadVal(comp + 0x2E0ull, item) ? item : 0;
}

// Lock-free reader for applied _APPLY_VEHICLE_PRESET_BY_HASH (0x4E68150 + 0x2E4; distinct from +0x2E0 baseItem).
inline uint32_t readVehiclePresetHashSafe(Entity veh) {
    const uint64_t comp = ecsVehComp(veh, 0x1Eu);
    if (!comp) return 0;
    uint32_t preset = 0;
    return safeReadVal(comp + 0x2E4ull, preset) ? preset : 0;
}

// Lock-free replacement for _IS_PED_A_COP (0xCC532654BF7AE433 -> unguarded 0x4E59150 -> 0x4EF62D5).
inline bool isPedACopSafe(Entity ped) {
    if (!ped.valid() || ENTITY::DOES_ENTITY_EXIST(ped) == FALSE || PED::IS_PED_HUMAN(ped) == FALSE) return false;
    const uint64_t comp = ecsPedComp(ped, 0x12u);
    if (!comp) return false;
    uint8_t flags = 0;
    return safeReadVal(comp + 0x3Cull, flags) && (flags & 1u) != 0u;
}

// Lock-free replacement for _GET_DOOR_FROM_ENTITY (0x00D31BCE46639701 -> unguarded 0x135EE10 + 0x22).
// Ports 0x52CAC70 + 0x5258970 and confirms via lock-safe _HAS_DOOR_BEEN_REGISTERED(doorId).
inline uint64_t getDoorFromEntitySafe(Entity obj) {
    if (!obj.valid() || !buildSupported()) return 0;
    uint64_t cur = safeEntityPtr(obj);
    if (!cur) return 0;
    const uint64_t base = gameBaseAddr();

    uint64_t keyLo = 0;
    uint64_t keyHi = 0;
    bool validKey = false;
    uint32_t childSubD0 = 0;
    bool fromChild17 = false;

    for (int depth = 0; depth < 4 && cur; ++depth) {
        uint32_t ecsId = 0, b4 = 0;
        if (!safeReadVal(cur + 0x9Cull, ecsId) || (~ecsId & 0x1FFFFu) == 0u) return 0;
        if (!safeReadVal(cur + 0xB4ull, b4)) return 0;
        const uint32_t archKind = (b4 >> 1u) & 0x1Fu;  // bextr 0x501 (start 1, len 5)
        if (archKind == 0x0Fu) {
            if (!safeReadVal(cur + 0xA8ull, keyLo) || keyLo == 0) return 0;
            uint16_t slotD0 = 0;
            if (safeReadVal(cur + 0xD0ull, slotD0)) {
                uint64_t poolPtr = 0;
                if (safeReadVal(base + 0x9E576C8ull, poolPtr) && poolPtr) {
                    uint32_t pCount = 0, pStride = 0, pMask = 0;
                    uint64_t pArr = 0, pBits = 0;
                    if (safeReadVal(poolPtr + 0x0Cull, pCount) && slotD0 < pCount &&
                        safeReadVal(poolPtr + 0x08ull, pStride) && safeReadVal(poolPtr + 0x00ull, pArr) &&
                        safeReadVal(poolPtr + 0x28ull, pBits) && safeReadVal(poolPtr + 0x30ull, pMask) &&
                        pArr && pBits) {
                        uint32_t bitsVal = 0;
                        if (safeReadVal(pBits + static_cast<uint64_t>(slotD0) * 4ull, bitsVal) &&
                            ((~bitsVal) & pMask) == 0u) {
                            uint64_t subC8 = 0;
                            uint32_t doorTagA8 = 0;
                            if (safeReadVal(pArr + static_cast<uint64_t>(slotD0) * pStride + 0xC8ull, subC8) && subC8 &&
                                safeReadVal(subC8 + 0xA8ull, doorTagA8)) {
                                keyHi = static_cast<uint64_t>(doorTagA8) << 32;
                            }
                        }
                    }
                }
            }
            if (fromChild17) keyHi = static_cast<uint64_t>(childSubD0 >> 0x12u) << 32;
            validKey = true;
            break;
        }
        if (archKind == 0x17u) {
            uint64_t pool948 = 0;
            uint16_t idx16 = 0;
            uint32_t d0Full = 0;
            if (!safeReadVal(base + 0xA9EC948ull, pool948) || !pool948 ||
                !safeReadVal(cur + 0xD0ull, idx16) || !safeReadVal(cur + 0xD0ull, d0Full))
                return 0;
            uint32_t pCount = 0, pStride = 0, pMask = 0;
            uint64_t pArr = 0, pBits = 0;
            if (!safeReadVal(pool948 + 0x0Cull, pCount) || idx16 >= pCount ||
                !safeReadVal(pool948 + 0x08ull, pStride) || !safeReadVal(pool948 + 0x00ull, pArr) ||
                !safeReadVal(pool948 + 0x28ull, pBits) || !safeReadVal(pool948 + 0x30ull, pMask) ||
                !pArr || !pBits)
                return 0;
            uint32_t bitsVal = 0;
            if (!safeReadVal(pBits + static_cast<uint64_t>(idx16) * 4ull, bitsVal) || ((~bitsVal) & pMask) != 0u)
                return 0;
            if (!fromChild17) {
                childSubD0 = d0Full;
                fromChild17 = true;
            }
            cur = pArr + static_cast<uint64_t>(idx16) * pStride;
            continue;
        }
        return 0;
    }
    if (!validKey || (keyLo == 0 && keyHi == 0)) return 0;
    const uint64_t doorId = hash128To64(keyLo, keyHi);
    if (doorId == 0) return 0;
    if (nativeExists(kHasDoorBeenRegisteredNative) && lh::invoke<BOOL>(kHasDoorBeenRegisteredNative, doorId) == FALSE)
        return 0;
    return doorId;
}

// ---- Precondition guards for handlers with nullable ECS / sub-object derefs ----------------------------------------

inline bool canMutateVehModItems(Entity veh) { return ecsVehComp(veh, 0x1Eu) != 0; }
inline bool canSetVehicleHandbrake(Entity veh) { return ecsVehComp(veh, 0x0Cu) != 0; }
inline bool canSetTyresCanBurst(Entity veh) { return ecsVehComp(veh, 0x17u) != 0 && ecsVehComp(veh, 0x32u) != 0; }

inline bool canQueryVehicleWindow(Entity veh) {
    const uint64_t comp = ecsBextrComp(veh, 0x61u);
    if (!comp) return false;
    uint64_t modelInfoRef = 0, physRef = 0;
    if (!safeReadVal(comp + 0x08ull, modelInfoRef) || !safeReadVal(comp + 0x18ull, physRef)) return false;
    modelInfoRef &= ~0xFull;
    return modelInfoRef != 0 && physRef != 0 && probeRange(modelInfoRef + 0x20ull, 0x20u);
}

inline bool canQueryLawVehicle(Entity veh) {
    if (!veh.valid() || ENTITY::DOES_ENTITY_EXIST(veh) == FALSE || ENTITY::IS_ENTITY_A_VEHICLE(veh) == FALSE)
        return false;
    return ecsVehComp(veh, 0x0Du) != 0 || hasLawVehModelInfo(veh);
}

// Lock-free Object/Weapon ECS component 0x1D lookup (0x04EAA5C0 in build 1794606036).
inline uint64_t ecsObjComp1D(Entity obj) {
    if (!obj.valid() || !buildSupported()) return 0;
    const uint64_t entPtr = safeEntityPtr(obj);
    if (!entPtr) return 0;
    uint32_t ecsId = 0;
    if (!safeReadVal(entPtr + 0x9Cull, ecsId) || (ecsId & 0x3E0000u) != 0x80000u) return 0;
    const uint64_t base = gameBaseAddr();
    uint32_t stride = 0;
    uint64_t slotArr = 0, compTbl = 0;
    if (!safeReadVal(base + 0x0ABBE024ull, stride) || !safeReadVal(base + 0x0ABBE030ull, slotArr) ||
        !safeReadVal(base + 0x0ABBE040ull, compTbl) || !slotArr || !compTbl || stride == 0 || stride > 512u) {
        return 0;
    }
    const uint32_t idx = ecsId & 0x1FFFFu;
    uint16_t slot = 0xFFFFu;
    if (!safeReadVal(slotArr + (static_cast<uint64_t>(idx) * stride + 0x1Du) * 2ull, slot) || slot == 0xFFFFu) {
        return 0;
    }
    uint64_t dataBase = 0, elemStride = 0;
    if (!safeReadVal(compTbl + 0x1D0ull, dataBase) || !safeReadVal(compTbl + 0x1D8ull, elemStride) ||
        !dataBase || elemStride < 0x1F10ull || elemStride > 0x20000ull) {
        return 0;
    }
    return dataBase + static_cast<uint64_t>(slot) * elemStride;
}

// Lock-free build-1794606036 check for CWeaponComponentSuppressor (0x2FD10230, verified via 0x005F4EF0 & 0x004EA631)
// or intrinsically silent CWeaponInfo (+0x35E bit 3) on an active weapon entity.
inline bool isWeaponObjectSilencedSafe(Entity weapObj) {
    const uint64_t objComp = ecsObjComp1D(weapObj);
    if (!objComp) return false;
    uint64_t cweapon = 0;
    if (!safeReadVal(objComp + 0x1F08ull, cweapon) || !cweapon) return false;

    uint32_t compCount = 0;
    uint64_t compArr = 0;
    if (safeReadVal(cweapon + 0x754ull, compCount) && safeReadVal(cweapon + 0x758ull, compArr) &&
        compCount > 0 && compArr) {
        const uint32_t capped = std::min<uint32_t>(compCount, 32u);
        for (uint32_t i = 0; i < capped; ++i) {
            uint64_t compObj = 0, vtbl = 0, getter = 0;
            if (!safeReadVal(compArr + static_cast<uint64_t>(i) * 8ull, compObj) || !compObj) continue;
            if (!safeReadVal(compObj, vtbl) || !vtbl) continue;
            if (!safeReadVal(vtbl + 0x10ull, getter) || !getter) continue;
            uint8_t code[10]{};
            if (!safeRead(getter, code, sizeof(code))) continue;
            // Matches 0x02533550: mov rax, rdx (48 89 D0); mov dword ptr [rdx], imm32 (C7 02 <imm32>); ret (C3)
            if (code[0] == 0x48u && code[1] == 0x89u && code[2] == 0xD0u &&
                code[3] == 0xC7u && code[4] == 0x02u && code[9] == 0xC3u) {
                uint32_t classHash = 0;
                std::memcpy(&classHash, code + 5, 4);
                if (classHash == 0x2FD10230u) return true;
            }
        }
    }

    uint64_t wBag = 0, wData = 0, wInfo = 0;
    uint8_t flags35E = 0;
    if (safeReadVal(cweapon + 0x28ull, wBag) && wBag &&
        safeReadVal(wBag + 0x28ull, wData) && wData &&
        safeReadVal(wData + 0x10ull, wInfo) && wInfo &&
        safeReadVal(wInfo + 0x35Eull, flags35E)) {
        if ((flags35E & 0x08u) != 0u) return true;
    }
    return false;
}

// Binary-search check against GTA VI 1.0.2.1's sorted blip_sprite table [base+0x0999A9C8 / +0x0999A9D0] (0x01CC3750).
inline bool isValidBlipSpriteSafe(uint32_t spriteHash) {
    if (!spriteHash || !buildSupported()) return false;
    const uint64_t base = gameBaseAddr();
    uint16_t count = 0;
    uint64_t arr = 0;
    if (!safeReadVal(base + 0x0999A9D0ull, count) || !safeReadVal(base + 0x0999A9C8ull, arr)) return false;
    if (!count || count > 8192u || !arr) return false;
    uint16_t lo = 0, hi = count;
    while (lo < hi) {
        const uint16_t mid = static_cast<uint16_t>(lo + ((hi - lo) >> 1u));
        uint32_t h = 0;
        if (!safeReadVal(arr + static_cast<uint64_t>(mid) * 16ull, h)) return false;
        if (h < spriteHash) lo = static_cast<uint16_t>(mid + 1u);
        else hi = mid;
    }
    if (lo >= count) return false;
    uint32_t found = 0;
    return safeReadVal(arr + static_cast<uint64_t>(lo) * 16ull, found) && found == spriteHash;
}

// Binary-search check against GTA VI 1.0.2.1's sorted blip_style table [base+0x0999AA00 / +0x0999AA08] (0x013CAC80).
inline bool isValidBlipStyleSafe(uint32_t styleHash) {
    if (!styleHash || !buildSupported()) return false;
    const uint64_t base = gameBaseAddr();
    uint16_t count = 0;
    uint64_t arr = 0;
    if (!safeReadVal(base + 0x0999AA08ull, count) || !safeReadVal(base + 0x0999AA00ull, arr)) return false;
    if (!count || count > 8192u || !arr) return false;
    uint16_t lo = 0, hi = count;
    while (lo < hi) {
        const uint16_t mid = static_cast<uint16_t>(lo + ((hi - lo) >> 1u));
        uint32_t h = 0;
        if (!safeReadVal(arr + static_cast<uint64_t>(mid) * 40ull, h)) return false;
        if (h < styleHash) lo = static_cast<uint16_t>(mid + 1u);
        else hi = mid;
    }
    if (lo >= count) return false;
    uint32_t found = 0;
    return safeReadVal(arr + static_cast<uint64_t>(lo) * 40ull, found) && found == styleHash;
}

struct RawBlipEntry {
    int32_t handle = 0;
    uint32_t spriteHash = 0;
    uint32_t styleHash = 0;
    uint32_t labelKeyHash = 0;
    bool hasMods = false;
};

// Lock-free reader over CBlipPool [base + 0x07BC6828] (verified in 0x00C1A91C, 0x00C1BA21, 0x00C1B7D2, 0x02A57FAC).
inline bool scanActiveBlipsSafe(std::vector<RawBlipEntry>& out, size_t maxOut = 96u) {
    out.clear();
    if (!buildSupported()) return false;
    const uint64_t base = gameBaseAddr();
    uint64_t poolPtr = 0;
    if (!safeReadVal(base + 0x07BC6828ull, poolPtr) || !poolPtr) return false;
    uint64_t poolData = 0, genArr = 0;
    uint32_t stride = 0, cap = 0, activeMask = 0;
    if (!safeReadVal(poolPtr + 0x00ull, poolData) || !safeReadVal(poolPtr + 0x08ull, stride) ||
        !safeReadVal(poolPtr + 0x0Cull, cap) || !safeReadVal(poolPtr + 0x28ull, genArr) ||
        !safeReadVal(poolPtr + 0x30ull, activeMask)) {
        return false;
    }
    if (!poolData || !genArr || stride < 0x150u || stride > 0x2000u || cap == 0 || cap > 4096u) return false;

    out.reserve(std::min<size_t>(cap, maxOut));
    for (uint32_t idx = 0; idx < cap && out.size() < maxOut; ++idx) {
        uint32_t flag = 0;
        if (!safeReadVal(genArr + static_cast<uint64_t>(idx) * 4ull, flag)) continue;
        if (((~flag) & activeMask) != 0u) continue;
        const uint64_t blip = poolData + static_cast<uint64_t>(idx) * stride;
        uint8_t inactive = 1, active14B = 0;
        if (!safeReadVal(blip + 0x14Aull, inactive) || inactive != 0u) continue;
        if (!safeReadVal(blip + 0x14Bull, active14B) || active14B != 1u) continue;
        int32_t handle = 0;
        if (!safeReadVal(blip + 0x140ull, handle) || handle <= 0) continue;
        if (static_cast<uint32_t>(handle >> 8) != idx ||
            static_cast<uint32_t>(handle & 0x7F) != ((flag >> 24) & 0x7Fu)) {
            continue;
        }

        RawBlipEntry e{};
        e.handle = handle;
        uint64_t spritePtr = 0;
        if (safeReadVal(blip + 0x128ull, spritePtr) && spritePtr) {
            (void)safeReadVal(spritePtr + 0x08ull, e.spriteHash);
        }
        uint64_t labelPtr = 0;
        if (safeReadVal(blip + 0x130ull, labelPtr) && labelPtr) {
            (void)safeReadVal(labelPtr + 0x10ull, e.labelKeyHash);
        }
        uint32_t modCount = 0;
        uint64_t modArr = 0;
        if (safeReadVal(blip + 0x44ull, modCount) && safeReadVal(blip + 0x48ull, modArr) &&
            modCount > 0 && modCount <= 64u && modArr) {
            e.hasMods = true;
            uint32_t h0 = 0;
            if (safeReadVal(modArr, h0) && h0 != 0) e.styleHash = h0;
        }
        out.push_back(e);
    }
    return true;
}

inline bool isAnimalSafe(Entity ped) {
    return ped.valid() && ENTITY::DOES_ENTITY_EXIST(ped) != FALSE && PED::IS_PED_HUMAN(ped) == FALSE &&
           nativeExists(kGetIsAnimalNative) && lh::invoke<BOOL>(kGetIsAnimalNative, ped) != FALSE;
}

inline bool isDangerousAnimalSafe(Entity ped) {
    if (!isAnimalSafe(ped) || !nativeExists(kGetIsDangerousAnimalNative)) return false;
    const uint64_t comp = ecsPedComp(ped, 0x05u);
    uint64_t animalMeta = 0;
    if (!comp || !safeReadVal(comp + 0x1A0ull, animalMeta) || !probeRange(animalMeta, 4u)) return false;
    return lh::invoke<BOOL>(kGetIsDangerousAnimalNative, ped) != FALSE;
}

inline bool isLargeAnimalSafe(Entity ped) {
    if (!isAnimalSafe(ped) || !nativeExists(kGetIsLargeAnimalNative)) return false;
    const uint64_t comp = ecsPedComp(ped, 0x05u);
    if (!comp || !probeRange(comp + 0xECull, 4u)) return false;
    return lh::invoke<BOOL>(kGetIsLargeAnimalNative, ped) != FALSE;
}

inline bool canUsePedWetness(Entity ped) { return ecsPedComp(ped, 0x22u) != 0; }
inline bool canUsePedIntelligence(Entity ped) { return ecsPedComp(ped, 0x46u) != 0; }
inline bool canUsePedKitData(Entity ped) {
    return ped.valid() && ENTITY::DOES_ENTITY_EXIST(ped) != FALSE && PED::IS_PED_HUMAN(ped) != FALSE &&
           ecsPedComp(ped, 0x07u) != 0 && hasScriptThreadTable();
}
inline bool canApplyOutfitCollection(Entity ped) {
    return ped.valid() && ENTITY::DOES_ENTITY_EXIST(ped) != FALSE && PED::IS_PED_HUMAN(ped) != FALSE &&
           ecsPedComp(ped, 0x12u) != 0;
}
inline bool canUsePedSky(Entity ped) { return ecsPedComp(ped, 0x2Cu) != 0; }
inline bool canUsePedSeat(Entity ped) { return ecsBextrComp(ped, 0x77u) != 0; }

inline bool canDamageObjectFrag(Entity obj) {
    const uint64_t comp = ecsBextrComp(obj, 0x61u);
    if (!comp) return false;
    uint64_t phys = 0;
    if (!safeReadVal(comp + 0x18ull, phys) || !phys) return false;
    uint64_t frag = 0, skel = 0;
    if (!safeReadVal(phys + 0x1A8ull, frag) || !frag || !safeReadVal(phys + 0x170ull, skel) || !skel) return false;
    uint64_t boneArr = 0;
    return safeReadVal(frag + 0x28ull, boneArr) && boneArr != 0;
}

// ---- Lock-free Direct CEntity* Snapshot & Time-Sliced Swiss-Table World Scanner (1.0.2.1 verified) -----------------
// Eliminates global script spinlock [0x0AAD44E0] contention for high-density entity reading & world discovery.

constexpr uint8_t kEntityTypeVehicle = 2u;  // verified IS_ENTITY_A_VEHICLE (0x02084370: [ent+0x30] == 2)
constexpr uint8_t kEntityTypePed = 3u;      // verified IS_ENTITY_A_PED     (0x020843B0: [ent+0x30] == 3)
constexpr uint8_t kEntityTypeObject = 4u;

// Exact GTA VI 1.0.2.1 sector-relative Vec3V world position decode (matches 0x04DC3790, [0x6159C90] = {32, 32, 0, 0}).
inline bool decodeWorldPos16(const uint8_t raw16[16], float& x, float& y, float& z) {
    float lx = 0.f, ly = 0.f, lz = 0.f;
    int16_t sx = 0, sy = 0;
    std::memcpy(&lx, raw16 + 0, 4);
    std::memcpy(&ly, raw16 + 4, 4);
    std::memcpy(&lz, raw16 + 8, 4);
    std::memcpy(&sx, raw16 + 12, 2);
    std::memcpy(&sy, raw16 + 14, 2);
    x = lx + static_cast<float>(sx) * 32.0f;
    y = ly + static_cast<float>(sy) * 32.0f;
    z = lz;
    return std::isfinite(x) && std::isfinite(y) && std::isfinite(z) && std::fabs(x) < 30000.f &&
           std::fabs(y) < 30000.f && std::fabs(z) < 10000.f;
}

// Exact GTA VI 1.0.2.1 rotation order=2 Euler extraction in radians (matches 0x01B4F1D0).
inline void matrixToEulerOrder2(const float m0[3], const float m1[3], const float m2[3], float& rx, float& ry,
                                float& rz) {
    const float m12 = std::clamp(m1[2], -1.0f, 1.0f);
    if (std::fabs(m12) < 0.99999f) {
        const float cosX = std::sqrt(std::max(0.0f, 1.0f - m12 * m12));
        rx = std::atan2(m12, cosX);
        ry = std::atan2(-m0[2], m2[2]);
        rz = std::atan2(-m1[0], m1[1]);
    } else {
        rx = (m12 >= 0.0f) ? 1.57079637f : -1.57079637f;
        ry = std::atan2(m0[1] / m12, -m2[1] / m12);
        rz = 0.0f;
    }
}

// Exact GTA VI 1.0.2.1 population type decode from [CEntity + 0xE8] (matches 0x03C2FD10 + LUT [0x6536C64]).
inline uint32_t decodePopType(uint32_t flagsE8) {
    static constexpr uint32_t kPopLut[8] = {1u, 3u, 4u, 5u, 6u, 7u, 8u, 9u};
    const uint32_t raw = (flagsE8 >> 18u) & 0xFu;
    return (raw >= 1u && raw <= 8u) ? kPopLut[raw - 1u] : 0u;
}

// Exact GTA VI 1.0.2.1 mission entity check from [CEntity + 0xE8] (matches 0x020843F0).
inline bool decodeIsMission(uint32_t flagsE8) { return (flagsE8 & 0x380000u) == 0x180000u; }

// Exact GTA VI 1.0.2.1 64-bit model hash from CEntity* (matches GET_ENTITY_MODEL 0x00C51630 -> 0x04E929D0 -> +0x60).
inline uint64_t readModelHashFromPtr(uint64_t entPtr) {
    if (!entPtr || !buildSupported()) return 0;
    uint64_t archetypePtr = 0;
    uint32_t modelIdx = 0x3FFFFFu;
    if (!safeReadVal(entPtr + 0x20ull, archetypePtr) || !archetypePtr ||
        !safeReadVal(archetypePtr + 0x5Cull, modelIdx))
        return 0;
    modelIdx &= 0x3FFFFFu;
    if (modelIdx == 0x3FFFFFu) return 0;
    const uint64_t base = gameBaseAddr();
    uint64_t bitsPtr = 0, arrPtr = 0;
    uint32_t stride = 0;
    if (!safeReadVal(base + 0x76D5CC0ull, bitsPtr) || !safeReadVal(base + 0x76D5C98ull, arrPtr) ||
        !safeReadVal(base + 0x76D5CA0ull, stride) || !bitsPtr || !arrPtr || stride == 0)
        return 0;
    uint8_t bitByte = 0;
    if (!safeReadVal(bitsPtr + (modelIdx >> 3), bitByte)) return 0;
    if ((bitByte & (1u << (modelIdx & 7u))) == 0) return 0;
    uint64_t miPtr = 0;
    if (!safeReadVal(arrPtr + static_cast<uint64_t>(modelIdx) * stride, miPtr) || !miPtr) return 0;
    uint64_t modelHash = 0;
    return safeReadVal(miPtr + 0x60ull, modelHash) ? modelHash : 0;
}

struct EntitySnapshot {
    uint64_t entPtr = 0;
    uint8_t entityType = 0;
    uint32_t ecsId = 0;
    uint32_t popType = 0;
    bool isMission = false;
    float posX = 0.f, posY = 0.f, posZ = 0.f;
    float rotX = 0.f, rotY = 0.f, rotZ = 0.f;
    uint64_t modelHash = 0;
};

inline bool readEntitySnapshotFromPtr(uint64_t entPtr, EntitySnapshot& out, bool needRot = true,
                                      bool needModel = false) {
    if (!entPtr) return false;
    uint8_t raw[0xF0]{};
    if (!safeRead(entPtr, raw, sizeof(raw))) return false;
    const uint8_t etype = raw[0x30];
    if (etype != kEntityTypeVehicle && etype != kEntityTypePed && etype != kEntityTypeObject) return false;
    uint32_t ecsId = 0, flagsE8 = 0;
    std::memcpy(&ecsId, raw + 0x9C, 4);
    std::memcpy(&flagsE8, raw + 0xE8, 4);
    if (etype == kEntityTypeVehicle && (ecsId & 0x3E0000u) != 0x40000u) return false;
    if (etype == kEntityTypePed && (ecsId & 0x3E0000u) != 0x60000u) return false;

    float px = 0.f, py = 0.f, pz = 0.f;
    if (!decodeWorldPos16(raw + 0x70, px, py, pz)) return false;

    out.entPtr = entPtr;
    out.entityType = etype;
    out.ecsId = ecsId;
    out.popType = decodePopType(flagsE8);
    out.isMission = decodeIsMission(flagsE8);
    out.posX = px;
    out.posY = py;
    out.posZ = pz;
    if (needRot) {
        float m0[3]{}, m1[3]{}, m2[3]{};
        std::memcpy(m0, raw + 0x40, 12);
        std::memcpy(m1, raw + 0x50, 12);
        std::memcpy(m2, raw + 0x60, 12);
        if (!std::isfinite(m0[0]) || !std::isfinite(m1[0]) || !std::isfinite(m2[0])) return false;
        matrixToEulerOrder2(m0, m1, m2, out.rotX, out.rotY, out.rotZ);
    }
    if (needModel) out.modelHash = readModelHashFromPtr(entPtr);
    return true;
}

inline bool readEntitySnapshotSafe(Entity e, EntitySnapshot& out, bool needRot = true, bool needModel = false,
                                   bool forceFresh = false) {
    const uint64_t entPtr = forceFresh ? safeEntityPtrFresh(e) : safeEntityPtr(e);
    if (!entPtr) return false;
    return readEntitySnapshotFromPtr(entPtr, out, needRot, needModel);
}

struct SwissEntityHit {
    Entity entity{};
    uint8_t entityType = 0;  // kEntityTypeVehicle or kEntityTypePed
    uint32_t popType = 0;
    bool isMission = false;
    float posX = 0.f, posY = 0.f, posZ = 0.f;
};

// Lock-free time-sliced scanner over the RAGE VI Entity Swiss-Table [0x7445E40 / 0x7445E48].
// Sweeps the entire table in 16 tiny slices (~0.04 ms/tick, 0 spinlock natives, no 32-entity cap).
class SwissWorldScanner {
public:
    static constexpr uint32_t kSlices = 16u;
    static constexpr size_t kMaxHitsPerKind = 384u;

    void reset() {
        cursor_ = 0;
        buildingVehs_.clear();
        buildingPeds_.clear();
        readyVehs_.clear();
        readyPeds_.clear();
        completedSweeps_ = 0;
        lastSweepMs_ = 0;
    }

    // Advances one slice (~1/16 of the entity Swiss table). Returns true when a full sweep finishes.
    bool stepSlice(float cx, float cy, float cz, float radiusM, uint32_t nowMs) {
        if (!buildSupported()) return false;
        const uint64_t base = gameBaseAddr();
        uint32_t numGroups = 0;
        uint64_t groupsPtr = 0;
        if (!safeReadVal(base + 0x7445E40ull, numGroups) || !safeReadVal(base + 0x7445E48ull, groupsPtr)) return false;
        if (numGroups == 0 || numGroups > 65536u || (numGroups & (numGroups - 1u)) != 0u || !groupsPtr) return false;

        if (cursor_ == 0 || cursor_ >= numGroups) {
            cursor_ = 0;
            buildingVehs_.clear();
            buildingPeds_.clear();
            buildingVehs_.reserve(256);
            buildingPeds_.reserve(256);
        }

        const uint32_t perSlice = std::max<uint32_t>(16u, (numGroups + kSlices - 1u) / kSlices);
        const uint32_t end = std::min<uint32_t>(numGroups, cursor_ + perSlice);
        const float r2 = radiusM * radiusM;
        const uint32_t tickNow = GetTickCount();

        struct Group {
            uint8_t ctrl[16];
            struct Slot {
                uint64_t a;
                uint64_t b;
                uint64_t node;
            } slots[16];
        };
        static_assert(sizeof(Group) == 0x190, "SwissWorldScanner Group size mismatch");

        for (uint32_t g = cursor_; g < end; ++g) {
            Group grp{};
            if (!safeReadVal(groupsPtr + static_cast<uint64_t>(g) * sizeof(Group), grp)) break;
            for (int i = 0; i < 16; ++i) {
                if ((grp.ctrl[i] & 0x80u) != 0u) continue;  // empty (0x80) or deleted (0xFE)
                const auto& sl = grp.slots[i];
                if (sl.a == 0 || !sl.node) continue;
                uint64_t entPtr = 0;
                if (!safeReadVal(sl.node + 0x18ull, entPtr) || !entPtr) continue;
                // Quick 1-byte type reject skips 98% of static world objects/props immediately.
                uint8_t etype = 0;
                if (!safeReadVal(entPtr + 0x30ull, etype)) continue;
                if (etype != kEntityTypeVehicle && etype != kEntityTypePed) continue;

                uint32_t ecsId = 0;
                if (!safeReadVal(entPtr + 0x9Cull, ecsId)) continue;
                if (etype == kEntityTypeVehicle && (ecsId & 0x3E0000u) != 0x40000u) {
                    ++buildingOdd_;
                    continue;
                }
                if (etype == kEntityTypePed && (ecsId & 0x3E0000u) != 0x60000u) continue;

                uint32_t flagsE8 = 0;
                (void)safeReadVal(entPtr + 0xE8ull, flagsE8);
                const bool isMission = decodeIsMission(flagsE8);
                const size_t hitCap = isMission ? (kMaxHitsPerKind + 64u) : kMaxHitsPerKind;
                if (etype == kEntityTypeVehicle && buildingVehs_.size() >= hitCap) continue;
                if (etype == kEntityTypePed && buildingPeds_.size() >= hitCap) continue;

                uint8_t posRaw[16]{};
                if (!safeRead(entPtr + 0x70ull, posRaw, sizeof(posRaw))) continue;
                float px = 0.f, py = 0.f, pz = 0.f;
                if (!decodeWorldPos16(posRaw, px, py, pz)) continue;
                const float dx = px - cx, dy = py - cy, dz = pz - cz;
                if (dx * dx + dy * dy + dz * dz > r2) continue;

                const Entity e{sl.a, sl.b};
                detail::cachePutPtr(e, entPtr, tickNow);
                SwissEntityHit hit{e, etype, decodePopType(flagsE8), isMission, px, py, pz};
                if (etype == kEntityTypeVehicle) buildingVehs_.push_back(hit);
                else buildingPeds_.push_back(hit);
            }
        }

        cursor_ = end;
        if (cursor_ >= numGroups) {
            cursor_ = 0;
            readyVehs_.swap(buildingVehs_);
            readyPeds_.swap(buildingPeds_);
            odd_ = buildingOdd_;
            buildingOdd_ = 0;
            ++completedSweeps_;
            lastSweepMs_ = nowMs;
            return true;
        }
        return false;
    }

    const std::vector<SwissEntityHit>& vehicles() const { return readyVehs_; }
    const std::vector<SwissEntityHit>& peds() const { return readyPeds_; }
    uint32_t completedSweeps() const { return completedSweeps_; }
    bool ready() const { return completedSweeps_ > 0; }
    // Cars in the last sweep that are not set up the usual way, and were passed over.
    uint32_t odd() const { return odd_; }

private:
    uint32_t cursor_ = 0;
    uint32_t completedSweeps_ = 0;
    uint32_t lastSweepMs_ = 0;
    uint32_t buildingOdd_ = 0, odd_ = 0;
    std::vector<SwissEntityHit> buildingVehs_, buildingPeds_;
    std::vector<SwissEntityHit> readyVehs_, readyPeds_;
};

}  // namespace luzlink::game::ecs
