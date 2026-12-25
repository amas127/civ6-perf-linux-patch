#pragma once

// TradePathCore.h - Lock-free, generation-stamped, fixed-size POD memoization tables
// for Trade::Pathfinder (GameCore_XP2_FinalRelease.dll).
//
// Strictly behavior-preserving (AffectsSavedGames=0):
//   - Scoped to synchronous Trade::Manager::CacheRoutesForCity (0x387c60) batches
//     (where the map, cities, districts, tunnels, trading posts, diplomacy, and
//     visibility are 100% immutable across all Trade::PathfinderCachingJob workers),
//     plus per-search isolation for standalone Trade::Pathfinder queries.
//   - Zero heap allocations, zero background threads, zero std::mutex/pthread_mutex,
//     zero static/atexit destructors, zero implicit .tls section.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace civ6perf::trade_path_fast {

inline uint64_t Mix64(uint64_t x) noexcept {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}

inline uint64_t HashCombine(uint64_t h, uint64_t v) noexcept {
    return Mix64(h ^ (v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2)));
}

// Bounded-probe generation-stamped open-addressed POD hash table.
template <typename Key, typename Val, size_t Capacity, size_t MaxProbe = 8>
struct MemoTable {
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be power of 2");
    static_assert(MaxProbe > 0 && MaxProbe <= Capacity, "MaxProbe out of range");

    struct Slot {
        uint32_t gen;
        Val val;
        Key key;
    };

    static constexpr size_t kMask = Capacity - 1;

    Slot slots[Capacity];

    void ClearGenerations() noexcept {
        for (size_t i = 0; i < Capacity; ++i) {
            slots[i].gen = 0;
        }
    }

    bool Find(uint32_t gen, const Key& key, uint64_t hash, Val* outVal) const noexcept {
        const size_t base = static_cast<size_t>(hash) & kMask;
        for (size_t p = 0; p < MaxProbe; ++p) {
            const Slot& s = slots[(base + p) & kMask];
            if (s.gen != gen) {
                return false;
            }
            if (s.key == key) {
                *outVal = s.val;
                return true;
            }
        }
        return false;
    }

    void Insert(uint32_t gen, const Key& key, uint64_t hash, const Val& val) noexcept {
        const size_t base = static_cast<size_t>(hash) & kMask;
        for (size_t p = 0; p < MaxProbe; ++p) {
            Slot& s = slots[(base + p) & kMask];
            if (s.gen != gen || s.key == key) {
                s.gen = gen;
                s.key = key;
                s.val = val;
                return;
            }
        }
        Slot& evict = slots[base];
        evict.gen = gen;
        evict.key = key;
        evict.val = val;
    }
};

// ---- 1. TradePF_GetTunnelCount (0x3930b0) ----
struct TunnelKey {
    int16_t x;
    int16_t y;

    bool operator==(const TunnelKey& o) const noexcept {
        return x == o.x && y == o.y;
    }

    uint64_t Hash() const noexcept {
        return Mix64(static_cast<uint64_t>(static_cast<uint16_t>(x)) |
                     (static_cast<uint64_t>(static_cast<uint16_t>(y)) << 16));
    }
};

// ---- 2. TradePF_CanEnter static edge passability + child flag bytes (0x393100) ----
// Exact flag bitmasks written by 0x393100 to childNode[0x50..0x52]:
static constexpr uint8_t kMaskChild50 = 0x1Eu;  // bits 1,2,3,4
static constexpr uint8_t kMaskChild51 = 0x67u;  // bits 0,1,2,5,6
static constexpr uint8_t kMaskChild52 = 0x01u;  // bit 0

struct CanEnterKey {
    int32_t playerId;
    int16_t px;
    int16_t py;
    int16_t cx;
    int16_t cy;
    uint8_t flags;  // bit0=destCoordMatch (cx==destX || cy==destY), bit1=isMajor, bit2=canEmbark

    bool operator==(const CanEnterKey& o) const noexcept {
        return px == o.px && py == o.py && cx == o.cx && cy == o.cy &&
               flags == o.flags && playerId == o.playerId;
    }

    uint64_t Hash() const noexcept {
        const uint64_t coords =
            static_cast<uint64_t>(static_cast<uint16_t>(px)) |
            (static_cast<uint64_t>(static_cast<uint16_t>(py)) << 16) |
            (static_cast<uint64_t>(static_cast<uint16_t>(cx)) << 32) |
            (static_cast<uint64_t>(static_cast<uint16_t>(cy)) << 48);
        return HashCombine(Mix64(coords),
                           static_cast<uint64_t>(static_cast<uint32_t>(playerId)) |
                               (static_cast<uint64_t>(flags) << 32));
    }
};

struct CanEnterVal {
    uint8_t b50;
    uint8_t b51;
    uint8_t b52;
    uint8_t staticPassable;  // 0 = rejected before ComputeMovesLeft, 1 = passed to ComputeMovesLeft
};

// ---- 3. TradePF_ComputeMovesLeft (0x3921c0) ----
// Exact algebraic decomposition of 0x3921c0 for parentMoves >= 0:
//   - Reset (didReset=1): output is always resetMovesOut regardless of parentMoves >= 0.
//   - Clamp256 (didReset=0, clamp=1): output is (parentMoves > 0x100 ? 0 : parentMoves - 0x100).
//   - Unclamped (didReset=0, clamp=0): output is (parentMoves - 0x100).
//   - NoResetLow (didReset=0, observed only for parentMoves <= 0x100): valid only when
//     parentMoves <= 0x100; upgraded to Clamp256/Unclamped on first parentMoves > 0x100 call.
enum class MovesKind : uint8_t {
    Reset = 1,
    Clamp256 = 2,
    Unclamped = 3,
    NoResetLow = 4,
};

struct MovesEdgeKey {
    int32_t playerId;
    int16_t px;
    int16_t py;
    int16_t cx;
    int16_t cy;
    int16_t startX;  // -1 when parentPlot has no CityAttributes (attrHandle == 0)
    int16_t startY;
    int16_t destX;   // -1 when parentPlot has no CityAttributes (attrHandle == 0)
    int16_t destY;
    uint8_t canOcean;

    bool operator==(const MovesEdgeKey& o) const noexcept {
        return px == o.px && py == o.py && cx == o.cx && cy == o.cy &&
               destX == o.destX && destY == o.destY &&
               startX == o.startX && startY == o.startY &&
               canOcean == o.canOcean && playerId == o.playerId;
    }

    uint64_t Hash() const noexcept {
        const uint64_t coords =
            static_cast<uint64_t>(static_cast<uint16_t>(px)) |
            (static_cast<uint64_t>(static_cast<uint16_t>(py)) << 16) |
            (static_cast<uint64_t>(static_cast<uint16_t>(cx)) << 32) |
            (static_cast<uint64_t>(static_cast<uint16_t>(cy)) << 48);
        const uint64_t sd =
            static_cast<uint64_t>(static_cast<uint16_t>(startX)) |
            (static_cast<uint64_t>(static_cast<uint16_t>(startY)) << 16) |
            (static_cast<uint64_t>(static_cast<uint16_t>(destX)) << 32) |
            (static_cast<uint64_t>(static_cast<uint16_t>(destY)) << 48);
        uint64_t h = HashCombine(Mix64(coords), sd);
        return HashCombine(h, static_cast<uint64_t>(static_cast<uint32_t>(playerId)) |
                                  (static_cast<uint64_t>(canOcean) << 32));
    }
};

struct MovesEdgeVal {
    int32_t resetMovesOut;
    MovesKind kind;
};

inline bool EvalMovesEdge(const MovesEdgeVal& v, int32_t parentMoves,
                          int32_t* outMoves, uint8_t* outDidReset) noexcept {
    switch (v.kind) {
        case MovesKind::Reset:
            *outMoves = v.resetMovesOut;
            *outDidReset = 1;
            return true;
        case MovesKind::Clamp256:
            *outMoves = (parentMoves > 0x100) ? 0 : (parentMoves - 0x100);
            *outDidReset = 0;
            return true;
        case MovesKind::Unclamped:
            *outMoves = parentMoves - 0x100;
            *outDidReset = 0;
            return true;
        case MovesKind::NoResetLow:
            if (parentMoves <= 0x100) {
                *outMoves = parentMoves - 0x100;
                *outDidReset = 0;
                return true;
            }
            return false;  // Needs one > 0x100 observation to determine Clamp256 vs Unclamped.
        default:
            return false;
    }
}

inline MovesEdgeVal ClassifyMovesResult(int32_t parentMoves, int32_t outMoves,
                                        uint8_t didReset) noexcept {
    if (didReset != 0) {
        return MovesEdgeVal{outMoves, MovesKind::Reset};
    }
    if (parentMoves > 0x100) {
        // When parentMoves > 0x100 and didReset == 0:
        //   clamped   -> min(parentMoves, 0x100) - 0x100 == 0
        //   unclamped -> parentMoves - 0x100 > 0
        return MovesEdgeVal{0, (outMoves == 0) ? MovesKind::Clamp256 : MovesKind::Unclamped};
    }
    return MovesEdgeVal{0, MovesKind::NoResetLow};
}

// ---- 4. TradePF_GetCost (0x392d30) ----
struct GetCostKey {
    int16_t px;
    int16_t py;
    int16_t cx;
    int16_t cy;
    int32_t bestRouteType;
    uint8_t didReset;

    bool operator==(const GetCostKey& o) const noexcept {
        return px == o.px && py == o.py && cx == o.cx && cy == o.cy &&
               didReset == o.didReset && bestRouteType == o.bestRouteType;
    }

    uint64_t Hash() const noexcept {
        const uint64_t coords =
            static_cast<uint64_t>(static_cast<uint16_t>(px)) |
            (static_cast<uint64_t>(static_cast<uint16_t>(py)) << 16) |
            (static_cast<uint64_t>(static_cast<uint16_t>(cx)) << 32) |
            (static_cast<uint64_t>(static_cast<uint16_t>(cy)) << 48);
        return HashCombine(Mix64(coords),
                           static_cast<uint64_t>(static_cast<uint32_t>(bestRouteType)) |
                               (static_cast<uint64_t>(didReset) << 32));
    }
};

// Per-TradePF-instance lock-free POD cache (owned exclusively by one thread while
// that TradePF* is checked out from g_tradePfPool).
struct TradePfCache {
    std::atomic<uintptr_t> pfPtr;
    uint32_t slotGen;
    uint32_t lastBatchGen;
    bool sawComputeMoves;
    bool inVerify;

    MemoTable<TunnelKey, int32_t, 4096>        tunnelCount;
    MemoTable<CanEnterKey, CanEnterVal, 8192>  canEnter;
    MemoTable<MovesEdgeKey, MovesEdgeVal, 8192> movesLeft;
    MemoTable<GetCostKey, int32_t, 8192>       getCost;

    void BumpGen() noexcept {
        ++slotGen;
        if (slotGen == 0) {
            tunnelCount.ClearGenerations();
            canEnter.ClearGenerations();
            movesLeft.ClearGenerations();
            getCost.ClearGenerations();
            slotGen = 1;
        }
    }

    void BeginSearch(uint32_t currentBatchGen, bool inBatch) noexcept {
        if (inBatch && currentBatchGen != 0) {
            if (lastBatchGen != currentBatchGen || slotGen == 0) {
                lastBatchGen = currentBatchGen;
                BumpGen();
            }
        } else {
            lastBatchGen = 0;
            BumpGen();
        }
    }
};

// Fixed-size lock-free mapping from TradePF* -> TradePfCache* (trivially destructible).
template <size_t MaxSlots = 24>
struct TradePfCachePool {
    TradePfCache slots[MaxSlots];

    TradePfCache* Find(uintptr_t pf) noexcept {
        if (pf == 0) return nullptr;
        for (size_t i = 0; i < MaxSlots; ++i) {
            if (slots[i].pfPtr.load(std::memory_order_acquire) == pf) {
                return &slots[i];
            }
        }
        return nullptr;
    }

    TradePfCache* FindOrBind(uintptr_t pf) noexcept {
        if (pf == 0) return nullptr;
        for (size_t i = 0; i < MaxSlots; ++i) {
            const uintptr_t cur = slots[i].pfPtr.load(std::memory_order_acquire);
            if (cur == pf) {
                return &slots[i];
            }
            if (cur == 0) {
                uintptr_t expected = 0;
                if (slots[i].pfPtr.compare_exchange_strong(
                        expected, pf, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    slots[i].slotGen = 0;
                    slots[i].lastBatchGen = 0;
                    slots[i].sawComputeMoves = false;
                    slots[i].inVerify = false;
                    return &slots[i];
                }
                if (expected == pf) {
                    return &slots[i];
                }
            }
        }
        return nullptr;
    }

    void ResetAll() noexcept {
        for (size_t i = 0; i < MaxSlots; ++i) {
            slots[i].pfPtr.store(0, std::memory_order_release);
            slots[i].slotGen = 0;
            slots[i].lastBatchGen = 0;
            slots[i].sawComputeMoves = false;
            slots[i].inVerify = false;
        }
    }
};

struct CacheCounter {
    std::atomic<uint64_t> hits;
    std::atomic<uint64_t> misses;
    std::atomic<uint64_t> bypass;
    std::atomic<uint64_t> mismatches;
};

struct TradePathStats {
    std::atomic<uint64_t> batches;
    std::atomic<uint64_t> searchesBatch;
    std::atomic<uint64_t> searchesStandalone;
    std::atomic<uint64_t> poolFull;
    CacheCounter tunnelCount;
    CacheCounter canEnter;
    CacheCounter movesLeft;
    CacheCounter getCost;
};

}  // namespace civ6perf::trade_path_fast
