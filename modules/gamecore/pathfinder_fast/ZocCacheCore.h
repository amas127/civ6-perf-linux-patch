#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace civ6perf::pathfinder_fast {

// Per-GeneratePath flat ZOC memoization table (trivially destructible POD).
//
// Mathematical invariant (verified in Rules::Movement::Instance::IsInEnemyZOC 0x378330):
//   - Inside IsInEnemyZOC(rules, playerId, domain, param4, coord3{x, y, layer}, fromPlot, stackFull),
//     fromPlot and stackFull are ONLY consulted when an adjacent enemy ZOC source is found
//     (at 0x378521 and 0x37865b: if neighbor == fromPlot && !stackFull -> return 0).
//   - Therefore, if IsInEnemyZOC(..., fromPlot=nullptr, stackFull=1) == 0, then for ALL
//     (fromPlot, stackFull) pairs, IsInEnemyZOC(...) == 0 — AND IsSlowedByZOC can also skip
//     Unit::Placement::GetFriendlyUnitsOfTypeCount_1 (0x3afd50) completely!
//   - If IsInEnemyZOC(..., fromPlot=nullptr, stackFull=1) != 0 (~2% of map tiles), we mark
//     HasZoc and delegate to vanilla IsSlowedByZOC so exact fromPlot/stackFull rules apply.

static constexpr size_t kMaxZocPlots = 16384;  // Covers up to 128x128 Huge+ maps

// Exact O(1) non-wrapped hex adjacency check matching Map::IsAdjacentPlotCoord (0x063ff0)
// with dx=(0,1,1,0,-1,-1), dy=(1,0,-1,-1,0,1). Returns false on negative or wrap-around pairs
// so CrossingPortal safely falls through to vanilla for map-edge wraps and actual portals.
inline bool AreNonWrappedHexAdjacent(int32_t ax, int32_t ay, int32_t bx, int32_t by) noexcept {
    if (ax < 0 || ay < 0 || bx < 0 || by < 0) return false;
    const int32_t dr = by - ay;
    if (static_cast<uint32_t>(dr + 1) > 2u) return false;
    const int32_t dq = (bx - (by >> 1)) - (ax - (ay >> 1));
    if (dr == 0) return dq == 1 || dq == -1;
    if (dr == 1) return dq == 0 || dq == -1;
    return dq == 0 || dq == 1;  // dr == -1
}

enum class ZocState : uint8_t {
    Unknown = 0,
    NoZoc   = 1,
    HasZoc  = 2,
};

struct ZocMetaKey {
    int32_t playerId;
    int32_t domain;
    int32_t param4;
    int32_t layer;

    bool operator==(const ZocMetaKey& o) const noexcept {
        return playerId == o.playerId && domain == o.domain &&
               param4 == o.param4 && layer == o.layer;
    }
};

struct ZocLocalStats {
    uint64_t noZocHits;
    uint64_t hasZocHits;
    uint64_t missesNoZoc;
    uint64_t missesHasZoc;
    uint64_t mismatches;

    void Reset() noexcept {
        noZocHits = hasZocHits = missesNoZoc = missesHasZoc = mismatches = 0;
    }
};

struct ZocSearchCache {
    std::atomic<uint32_t> inUse;
    uint32_t gen;
    int32_t  mapW;
    int32_t  mapH;
    int32_t  plotCount;
    bool     metaValid;
    ZocMetaKey meta;

    // Tiny 1-entry cache for IsSlowedByZOC_1 unit -> (param4, layer) within a search.
    const void* lastUnitPtr;
    int32_t     lastUnitParam4;
    int32_t     lastUnitLayer;

    ZocLocalStats stats;

    // Each entry packs (gen << 2) | static_cast<uint32_t>(ZocState).
    uint32_t entries[kMaxZocPlots];

    void BumpGen() noexcept {
        ++gen;
        if (gen == 0 || gen >= (1u << 30)) {
            std::memset(entries, 0, sizeof(entries));
            gen = 1;
        }
    }

    void BeginSearch(int32_t w, int32_t h) noexcept {
        mapW = w;
        mapH = h;
        plotCount = (w > 0 && h > 0) ? (w * h) : 0;
        metaValid = false;
        lastUnitPtr = nullptr;
        stats.Reset();
        BumpGen();
    }

    inline int32_t PlotIndex(int32_t x, int32_t y) const noexcept {
        if (x < 0 || y < 0 || x >= mapW || y >= mapH) return -1;
        const int32_t idx = y * mapW + x;
        if (static_cast<uint32_t>(idx) >= static_cast<uint32_t>(plotCount) ||
            static_cast<uint32_t>(idx) >= static_cast<uint32_t>(kMaxZocPlots)) {
            return -1;
        }
        return idx;
    }

    inline void EnsureMeta(const ZocMetaKey& m) noexcept {
        if (!metaValid) {
            meta = m;
            metaValid = true;
        } else if (!(meta == m)) {
            meta = m;
            BumpGen();
        }
    }

    inline ZocState LookupIndex(int32_t idx) const noexcept {
        const uint32_t e = entries[idx];
        if ((e >> 2) == gen) {
            return static_cast<ZocState>(e & 3u);
        }
        return ZocState::Unknown;
    }

    inline void StoreIndex(int32_t idx, ZocState st) noexcept {
        entries[idx] = (gen << 2) | static_cast<uint32_t>(st);
    }
};

template <size_t MaxSlots = 16>
struct ZocCachePool {
    ZocSearchCache slots[MaxSlots];

    ZocSearchCache* Acquire(int32_t w, int32_t h) noexcept {
        for (size_t i = 0; i < MaxSlots; ++i) {
            uint32_t expected = 0;
            if (slots[i].inUse.compare_exchange_strong(
                    expected, 1u, std::memory_order_acquire, std::memory_order_relaxed)) {
                slots[i].BeginSearch(w, h);
                return &slots[i];
            }
        }
        return nullptr;
    }

    void Release(ZocSearchCache* slot) noexcept {
        if (slot) {
            slot->inUse.store(0u, std::memory_order_release);
        }
    }

    void ResetAll() noexcept {
        for (size_t i = 0; i < MaxSlots; ++i) {
            slots[i].inUse.store(0u, std::memory_order_release);
            slots[i].gen = 0;
            slots[i].metaValid = false;
            slots[i].lastUnitPtr = nullptr;
            slots[i].stats.Reset();
        }
    }
};

}  // namespace civ6perf::pathfinder_fast
