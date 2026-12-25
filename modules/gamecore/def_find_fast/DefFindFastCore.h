#pragma once

// DefFindFastCore.h - Lock-free O(1) open-addressed hash index for GameCore_XP2
// DefinitionCollectionWithTypeIndex<T>::Find (0x0678d0, 0x1af580, 0x2210a0).
//
// Strictly behavior-preserving (AffectsSavedGames=0):
//   - Vanilla Find(self, key) checks `if (key < indexCount) return idxBegin[key];`
//     and otherwise runs std::equal_range (TWO pointer-chasing binary searches:
//     lower_bound + upper_bound) over [hashBegin, hashEnd) comparing *(uint32_t*)(ptr + HashOff).
//   - Because DefinitionCollections are immutable after InitializeDatabase (and only
//     rebuilt on game/mod reload, which changes hashBegin/hashEnd), a flat power-of-2
//     hash table built lazily per collection replaces both binary searches with 1 L1 load.
//   - Duplicate hashes preserve the first matching pointer in [hashBegin, hashEnd),
//     matching std::equal_range::first bit-for-bit.
//   - Zero heap allocations, zero locks on steady-state lookup, zero hot-path LOCK INC,
//     zero static/atexit destructors.

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace civ6perf::def_find_fast {

// Exact GameCore_XP2 DefinitionCollectionWithTypeIndex layout (verified at 0x0678d0, 0x1af580, 0x2210a0).
struct DefCollectionRaw {
    void* const* idxBegin;   // +0x00
    void* const* idxEnd;     // +0x08
    void* const* idxCap;     // +0x10
    void* const* hashBegin;  // +0x18
    void* const* hashEnd;    // +0x20
};

struct FlatHashEntry {
    uint32_t hash;
    uint32_t pad;
    void* ptr;  // nullptr == empty slot (valid definition pointers are always non-null)
};
static_assert(sizeof(FlatHashEntry) == 16, "FlatHashEntry must be 16 bytes");

enum SlotState : uint8_t {
    kSlotEmpty = 0,
    kSlotBuilding = 1,
    kSlotReady = 2,
};

struct CollectionSlot {
    std::atomic<uint8_t> state;
    uint8_t hashOffset;
    uint16_t pad0;
    uint32_t mask;
    uintptr_t collAddr;
    const void* hashBegin;
    const void* hashEnd;
    FlatHashEntry* table;
};

inline uint32_t HashKey32(uint32_t k) noexcept {
    // Fibonacci mix: 1 multiply + shift, very low latency and excellent distribution.
    return (k * 0x9E3779B1u) ^ (k >> 16);
}

inline size_t HashPtr(uintptr_t p) noexcept {
    uint64_t x = static_cast<uint64_t>(p) >> 4;
    return static_cast<size_t>((x * 0xBF58476D1CE4E5B9ULL) >> 24);
}

// Exact vanilla std::equal_range::first binary search fallback over [hashBegin, hashEnd).
template <size_t HashOff>
inline void* FallbackLowerBound(const DefCollectionRaw* self, uint32_t key) noexcept {
    void* const* lo = self->hashBegin;
    ptrdiff_t count = self->hashEnd - lo;
    while (count > 0) {
        const ptrdiff_t half = count >> 1;
        void* const mid = lo[half];
        const uint32_t h = *reinterpret_cast<const uint32_t*>(
            static_cast<const uint8_t*>(mid) + HashOff);
        if (h < key) {
            lo += half + 1;
            count -= half + 1;
        } else {
            count = half;
        }
    }
    if (lo < self->hashEnd) {
        void* const cand = *lo;
        const uint32_t h = *reinterpret_cast<const uint32_t*>(
            static_cast<const uint8_t*>(cand) + HashOff);
        if (h == key) {
            return cand;
        }
    }
    return nullptr;
}

// Static POD registry + flat entry arena (zero heap allocations, zero atexit destructors).
template <size_t MaxCollections = 512, size_t ArenaEntries = 131072>
struct DefCollectionRegistry {
    static_assert((MaxCollections & (MaxCollections - 1)) == 0, "MaxCollections must be power of 2");
    static constexpr size_t kCollMask = MaxCollections - 1;
    static constexpr size_t kMaxCollProbe = 16;

    std::atomic<uint32_t> arenaUsed;
    CollectionSlot slots[MaxCollections];
    FlatHashEntry arena[ArenaEntries];

    void ResetAll() noexcept {
        for (size_t i = 0; i < MaxCollections; ++i) {
            slots[i].state.store(kSlotEmpty, std::memory_order_relaxed);
            slots[i].collAddr = 0;
            slots[i].hashBegin = nullptr;
            slots[i].hashEnd = nullptr;
            slots[i].table = nullptr;
            slots[i].mask = 0;
            slots[i].hashOffset = 0;
        }
        arenaUsed.store(0, std::memory_order_release);
    }

    static inline uint32_t NextPow2Ge(size_t v) noexcept {
        uint32_t cap = 8;
        while (cap < v && cap < 65536u) {
            cap <<= 1;
        }
        return cap;
    }

    // Looks up key in the O(1) table. Returns true if handled (outPtr is final result,
    // including nullptr for verified miss). Returns false only if caller should fall back
    // to vanilla (e.g. concurrent first build, arena full, or slot contention).
    template <size_t HashOff>
    inline bool LookupHash(const DefCollectionRaw* self, uint32_t key, void** outPtr) noexcept {
        const void* const* hb = self->hashBegin;
        const void* const* he = self->hashEnd;
        const ptrdiff_t n = he - hb;
        if (n <= 0) {
            *outPtr = nullptr;
            return true;
        }
        // Tiny collections (<= 8 entries): direct scan beats pointer-registry hash lookup.
        if (n <= 8) {
            for (ptrdiff_t i = 0; i < n; ++i) {
                void* entry = const_cast<void*>(hb[i]);
                if (entry && *reinterpret_cast<const uint32_t*>(
                                 static_cast<const uint8_t*>(entry) + HashOff) == key) {
                    *outPtr = entry;
                    return true;
                }
            }
            *outPtr = nullptr;
            return true;
        }

        const uintptr_t addr = reinterpret_cast<uintptr_t>(self);
        const size_t base = HashPtr(addr) & kCollMask;

        for (size_t p = 0; p < kMaxCollProbe; ++p) {
            CollectionSlot& s = slots[(base + p) & kCollMask];
            const uint8_t st = s.state.load(std::memory_order_acquire);

            if (st == kSlotReady) {
                if (s.collAddr == addr && s.hashOffset == HashOff) {
                    if (__builtin_expect(s.hashBegin == hb && s.hashEnd == he, 1)) {
                        return ProbeTable(s.table, s.mask, key, outPtr);
                    }
                    // Collection memory changed (e.g. game/mod reload): rebuild in place.
                    uint8_t expected = kSlotReady;
                    if (s.state.compare_exchange_strong(expected, kSlotBuilding,
                                                        std::memory_order_acq_rel,
                                                        std::memory_order_relaxed)) {
                        if (PopulateSlot<HashOff>(s, addr, hb, he, static_cast<size_t>(n))) {
                            s.state.store(kSlotReady, std::memory_order_release);
                            return ProbeTable(s.table, s.mask, key, outPtr);
                        }
                        s.state.store(kSlotEmpty, std::memory_order_release);
                    }
                    return false;
                }
                continue;
            }

            if (st == kSlotBuilding) {
                if (s.collAddr == addr) {
                    return false;  // Another thread is building this collection right now.
                }
                continue;
            }

            // st == kSlotEmpty: claim and populate this slot lazily.
            uint8_t expected = kSlotEmpty;
            if (s.state.compare_exchange_strong(expected, kSlotBuilding,
                                                std::memory_order_acq_rel,
                                                std::memory_order_relaxed)) {
                s.collAddr = addr;
                s.hashOffset = static_cast<uint8_t>(HashOff);
                if (PopulateSlot<HashOff>(s, addr, hb, he, static_cast<size_t>(n))) {
                    s.state.store(kSlotReady, std::memory_order_release);
                    return ProbeTable(s.table, s.mask, key, outPtr);
                }
                s.collAddr = 0;
                s.state.store(kSlotEmpty, std::memory_order_release);
            }
            return false;
        }
        return false;
    }

    static inline bool ProbeTable(const FlatHashEntry* tbl, uint32_t mask,
                                  uint32_t key, void** outPtr) noexcept {
        uint32_t idx = HashKey32(key) & mask;
        for (;;) {
            const FlatHashEntry& e = tbl[idx];
            if (!e.ptr) {
                *outPtr = nullptr;
                return true;
            }
            if (e.hash == key) {
                *outPtr = e.ptr;
                return true;
            }
            idx = (idx + 1u) & mask;
        }
    }

    template <size_t HashOff>
    bool PopulateSlot(CollectionSlot& s, uintptr_t addr,
                      const void* const* hb, const void* const* he, size_t n) noexcept {
        // Keep load factor <= 50% (at least 1 empty slot guaranteed for termination).
        const uint32_t cap = NextPow2Ge(n * 2 + 1);
        if (cap > 65536u || n * 2 >= cap) {
            return false;
        }

        uint32_t start = arenaUsed.load(std::memory_order_relaxed);
        for (;;) {
            if (static_cast<size_t>(start) + cap > ArenaEntries) {
                return false;
            }
            if (arenaUsed.compare_exchange_weak(start, start + cap,
                                                std::memory_order_acq_rel,
                                                std::memory_order_relaxed)) {
                break;
            }
        }

        FlatHashEntry* tbl = &arena[start];
        for (uint32_t i = 0; i < cap; ++i) {
            tbl[i].hash = 0;
            tbl[i].pad = 0;
            tbl[i].ptr = nullptr;
        }

        const uint32_t mask = cap - 1u;
        for (size_t i = 0; i < n; ++i) {
            void* entry = const_cast<void*>(hb[i]);
            if (!entry) continue;
            const uint32_t h = *reinterpret_cast<const uint32_t*>(
                static_cast<const uint8_t*>(entry) + HashOff);
            uint32_t idx = HashKey32(h) & mask;
            for (;;) {
                if (!tbl[idx].ptr) {
                    tbl[idx].hash = h;
                    tbl[idx].ptr = entry;
                    break;
                }
                if (tbl[idx].hash == h) {
                    // Duplicate hash: keep FIRST entry in [hashBegin, hashEnd) to match std::lower_bound.
                    break;
                }
                idx = (idx + 1u) & mask;
            }
        }

        s.collAddr = addr;
        s.hashOffset = static_cast<uint8_t>(HashOff);
        s.hashBegin = hb;
        s.hashEnd = he;
        s.mask = mask;
        s.table = tbl;
        return true;
    }
};

}  // namespace civ6perf::def_find_fast
