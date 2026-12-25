#pragma once

// RulesTableCore.h - Portable POD indexes & fast helpers for RulesTableFast
// (tested natively on Linux via ctest).
//
// Strictly behavior-preserving (AffectsSavedGames=0):
//   1) EntertainmentIndex: pre-filters the ~10 buildings (out of ~150+) that actually have
//      Entertainment > 0 or EntertainmentBonusWithPower > 0, plus checks whether GetDistricts()
//      is 1:1 indexed (<= 64 districts) so GetAmenitiesFromEntertainment visits ONLY built
//      districts instead of calling HasDistrict() across all ~40 district definitions.
//   2) ExcludedAdjSet: flat open-addressed hash set over ExcludedAdjacencies::YieldChangeId
//      so Map::Improvement::Yields::IsBonusValid avoids O(N) byte-by-byte strcmp scans on
//      the 95%+ of adjacency bonuses that are never excluded by any civilization/leader.
//   3) FindNextNonZeroUnit: hoisted scan for AI::UnitCombatAnalyzer::GetNext that eliminates
//      calling GetUnitDefinitions() ~180x inside the inner zero-skipping loop.
//   - Zero heap allocations, zero locks on steady-state lookup, zero static destructors.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace civ6perf::rules_table_fast {

inline uint32_t HashCStrFnv1a(const char* s) noexcept {
    uint32_t h = 2166136261u;
    if (!s) return h;
    for (const auto* p = reinterpret_cast<const uint8_t*>(s); *p != 0; ++p) {
        h ^= *p;
        h *= 16777619u;
    }
    return h;
}

struct EntBuildingEntry {
    int32_t buildingId;
    int32_t entertainment;
    int32_t powerEntertainment;
    int32_t regionalRange;
};

template <size_t MaxEntBuildings = 256, size_t MaxDistricts = 64>
struct EntertainmentIndex {
    std::atomic<uint8_t> state;  // 0 = empty, 1 = building, 2 = ready
    const void* bldBegin;
    const void* bldEnd;
    const void* distBegin;
    const void* distEnd;
    uint32_t entBldCount;
    uint32_t distCount;
    bool distDirectIndexed;  // true iff distCount <= MaxDistricts and every d->index == pos
    EntBuildingEntry entBlds[MaxEntBuildings];
    int32_t distEnt[MaxDistricts];

    void Reset() noexcept {
        state.store(0, std::memory_order_relaxed);
        bldBegin = bldEnd = nullptr;
        distBegin = distEnd = nullptr;
        entBldCount = 0;
        distCount = 0;
        distDirectIndexed = false;
    }

    inline bool IsReadyFor(const void* bb, const void* be,
                           const void* db, const void* de) const noexcept {
        return state.load(std::memory_order_acquire) == 2 &&
               bldBegin == bb && bldEnd == be &&
               distBegin == db && distEnd == de;
    }
};

// Lock-free open-addressed string set for ExcludedAdjacencies::YieldChangeId.
template <size_t Capacity = 1024>
struct ExcludedAdjSet {
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be power of 2");
    static constexpr size_t kMask = Capacity - 1;

    struct Slot {
        uint32_t hash;
        const char* str;  // nullptr == empty
    };

    std::atomic<uint8_t> state;  // 0 = empty, 1 = building, 2 = ready
    const void* srcBegin;
    const void* srcEnd;
    uint32_t count;
    Slot slots[Capacity];

    void Reset() noexcept {
        state.store(0, std::memory_order_relaxed);
        srcBegin = srcEnd = nullptr;
        count = 0;
        std::memset(slots, 0, sizeof(slots));
    }

    inline bool IsReadyFor(const void* b, const void* e) const noexcept {
        return state.load(std::memory_order_acquire) == 2 &&
               srcBegin == b && srcEnd == e;
    }

    bool Build(const void* b, const void* e, const char* const* ids, size_t n) noexcept {
        if (n * 2 >= Capacity) {
            return false;
        }
        std::memset(slots, 0, sizeof(slots));
        uint32_t inserted = 0;
        for (size_t i = 0; i < n; ++i) {
            const char* s = ids[i];
            if (!s) continue;
            const uint32_t h = HashCStrFnv1a(s);
            size_t idx = static_cast<size_t>(h) & kMask;
            for (;;) {
                if (!slots[idx].str) {
                    slots[idx].hash = h;
                    slots[idx].str = s;
                    ++inserted;
                    break;
                }
                if (slots[idx].hash == h && std::strcmp(slots[idx].str, s) == 0) {
                    break;  // Deduplicate identical YieldChangeId across multiple traits.
                }
                idx = (idx + 1u) & kMask;
            }
        }
        srcBegin = b;
        srcEnd = e;
        count = inserted;
        return true;
    }

    inline bool Contains(const char* s) const noexcept {
        if (!s || count == 0) return false;
        const uint32_t h = HashCStrFnv1a(s);
        size_t idx = static_cast<size_t>(h) & kMask;
        for (;;) {
            const Slot& sl = slots[idx];
            if (!sl.str) return false;
            if (sl.hash == h && (sl.str == s || std::strcmp(sl.str, s) == 0)) {
                return true;
            }
            idx = (idx + 1u) & kMask;
        }
    }
};

// Pure hoisted loop matching AI::UnitCombatAnalyzer::GetNext (0x463820..0x4638dd) bit-for-bit.
// Advances *ioCursor by +1 initially and finds the next unit index < totalUnits whose count != 0.
inline bool FindNextNonZeroUnit(const int32_t* arr, int32_t arrLen, int32_t fallback,
                                int32_t totalUnits, int32_t* ioCursor,
                                int32_t* outUnitIdx, int32_t* outCount) noexcept {
    int32_t idx = *ioCursor + 1;
    *ioCursor = idx;
    if (idx >= totalUnits) {
        return false;
    }

    // Negative cursor (if ever passed): uses fallback until idx == 0.
    while (idx < 0 && idx < totalUnits) {
        if (fallback != 0) {
            *ioCursor = idx;
            *outUnitIdx = idx;
            *outCount = fallback;
            return true;
        }
        ++idx;
    }

    // In-bounds array region [max(0, idx), min(totalUnits, arrLen)).
    const int32_t inEnd = (arrLen < totalUnits) ? arrLen : totalUnits;
    if (arr) {
        while (idx < inEnd) {
            const int32_t v = arr[idx];
            if (v != 0) {
                *ioCursor = idx;
                *outUnitIdx = idx;
                *outCount = v;
                return true;
            }
            ++idx;
        }
    }

    // Tail region [idx, totalUnits) uses fallback value.
    if (idx < totalUnits) {
        if (fallback != 0) {
            *ioCursor = idx;
            *outUnitIdx = idx;
            *outCount = fallback;
            return true;
        }
        // fallback == 0 -> all remaining slots up to totalUnits are 0!
        idx = totalUnits;
    }

    *ioCursor = idx;
    return false;
}

}  // namespace civ6perf::rules_table_fast
