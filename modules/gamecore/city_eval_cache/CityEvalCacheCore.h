#pragma once

// CityEvalCacheCore.h - Lock-free, generation-stamped, fixed-size POD per-job memoization
// tables for AI::CityEvaluationJob::Execute (GameCore_XP2_FinalRelease.dll).
//
// Strictly behavior-preserving (AffectsSavedGames=0):
//   - Every cache is strictly scoped to a single AI::CityEvaluationJob::Execute invocation
//     (37 plots of one city on one AI worker thread while game state is immutable).
//   - Zero heap allocations, zero background threads, zero std::mutex/pthread_mutex,
//     zero static/atexit destructors, zero implicit .tls section.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace civ6perf::city_eval_cache {

// Exact GameCore_XP2 layout of the hypothetical placement entry (0x18 bytes) and vector.
// Verified at 0x526bf7..0x526c45, 0x52eb0c..0x52eb4a, 0x530f3c..0x530fb2.
struct HypoEntry {
    int32_t x;           // +0x00 (-9999 = 0xffffd8f1 for sentinel)
    int32_t y;           // +0x04 (-9999 for sentinel)
    int32_t plotIdx;     // +0x08 (-1 for sentinel)
    int32_t improvement; // +0x0c (-1 for sentinel)
    int32_t district;    // +0x10 (-1 for sentinel)
    int32_t wonder;      // +0x14 (-1 for sentinel)
};
static_assert(sizeof(HypoEntry) == 0x18, "HypoEntry must match GameCore 0x18 layout");

struct HypoVec {
    HypoEntry* data;     // +0x00
    int32_t capacity;    // +0x08
    int32_t pad0;        // +0x0c
    int32_t size;        // +0x10
};
static_assert(offsetof(HypoVec, size) == 0x10, "HypoVec::size must be at +0x10");

enum class HypoKind : uint8_t {
    Empty = 0,     // nullptr or size == 0
    Sentinel = 1,  // size == 1 and matches the dummy {-9999, -9999, -1, -1, -1, -1} entry
    Active = 2,    // contains real hypothetical placement(s) -> do not cache
};

static constexpr int32_t kHypoSentinelCoord = -9999;  // 0xffffd8f1

inline HypoKind ClassifyHypo(const HypoVec* v) noexcept {
    if (!v || v->size == 0) {
        return HypoKind::Empty;
    }
    if (v->size == 1 && v->data != nullptr) {
        const HypoEntry& e = v->data[0];
        if (e.x == kHypoSentinelCoord &&
            e.y == kHypoSentinelCoord &&
            e.plotIdx == -1 &&
            e.improvement == -1 &&
            e.district == -1 &&
            e.wonder == -1) {
            return HypoKind::Sentinel;
        }
    }
    return HypoKind::Active;
}

inline bool IsSentinelHypo(const HypoVec* v) noexcept {
    return ClassifyHypo(v) == HypoKind::Sentinel;
}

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
// Strictly O(1) lookup and insert (at most kMaxProbe probes); evicts primary bucket
// on pathological saturation so it never degrades or loops indefinitely.
template <typename Key, typename Val, size_t Capacity, size_t MaxProbe = 16>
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
        // Probe chain saturated: evict primary slot in O(1).
        Slot& evict = slots[base];
        evict.gen = gen;
        evict.key = key;
        evict.val = val;
    }
};

// ---- 6 Pure Function Key Definitions ----

struct ImprovCanBuildKey {
    int32_t improvId;
    int32_t playerId;
    int32_t unitType;
    uint8_t checkUnits;

    bool operator==(const ImprovCanBuildKey& o) const noexcept {
        return improvId == o.improvId &&
               playerId == o.playerId &&
               unitType == o.unitType &&
               checkUnits == o.checkUnits;
    }

    uint64_t Hash() const noexcept {
        const uint64_t a = static_cast<uint64_t>(static_cast<uint32_t>(improvId)) |
                           (static_cast<uint64_t>(static_cast<uint32_t>(playerId)) << 32);
        const uint64_t b = static_cast<uint64_t>(static_cast<uint32_t>(unitType)) |
                           (static_cast<uint64_t>(checkUnits) << 32);
        return ((a ^ (b * 0x9E3779B97F4A7C15ULL)) * 0xBF58476D1CE4E5B9ULL) >> 24;
    }
};

struct CanHaveDistrictKey {
    uintptr_t mgrPtr;
    uintptr_t plotPtr;
    uintptr_t cityPtr;
    int32_t districtId;
    int32_t playerId;
    uint8_t flags4;  // bit0=b1, bit1=b2, bit2=b3, bit3=needRemoveFeature

    bool operator==(const CanHaveDistrictKey& o) const noexcept {
        return plotPtr == o.plotPtr &&
               districtId == o.districtId &&
               flags4 == o.flags4 &&
               cityPtr == o.cityPtr &&
               playerId == o.playerId &&
               mgrPtr == o.mgrPtr;
    }

    uint64_t Hash() const noexcept {
        const uint64_t a = (plotPtr >> 4) ^ (cityPtr >> 5) ^ (mgrPtr >> 6);
        const uint64_t b = (static_cast<uint64_t>(static_cast<uint32_t>(districtId)) |
                            (static_cast<uint64_t>(static_cast<uint32_t>(playerId)) << 32)) ^
                           (static_cast<uint64_t>(flags4) << 56);
        return ((a ^ (b * 0x9E3779B97F4A7C15ULL)) * 0xBF58476D1CE4E5B9ULL) >> 24;
    }
};

// Per-job open-addressed pointer intern table for Adjacency_YieldChange* (up to 1023 unique defs).
// Shrinks adjYield slots from 48 B (768 KiB) -> 12 B (192 KiB, L2-resident, single 32-bit compare).
struct AdjDefIntern {
    static constexpr size_t kCap = 1024;
    static constexpr size_t kMask = kCap - 1;
    static constexpr uint32_t kMaxIds = 1023;

    struct Entry {
        uint32_t gen;
        uint32_t id;    // 1..1023
        uintptr_t ptr;
    };

    uint32_t nextId;
    Entry slots[kCap];

    void ClearGenerations() noexcept {
        for (size_t i = 0; i < kCap; ++i) {
            slots[i].gen = 0;
        }
    }

    void ResetJob() noexcept {
        nextId = 0;
    }

    uint32_t Intern(uint32_t gen, uintptr_t ptr) noexcept {
        const size_t base = static_cast<size_t>(((ptr >> 3) * 0x9E3779B97F4A7C15ULL) >> 54) & kMask;
        for (size_t p = 0; p < 16; ++p) {
            Entry& e = slots[(base + p) & kMask];
            if (e.gen != gen) {
                if (nextId >= kMaxIds) return 0;
                e.gen = gen;
                e.ptr = ptr;
                e.id = ++nextId;
                return e.id;
            }
            if (e.ptr == ptr) {
                return e.id;
            }
        }
        return 0;
    }
};

inline uint64_t HashCompactAdjKey(uint32_t key32) noexcept {
    return (static_cast<uint64_t>(key32) * 0x9E3779B97F4A7C15ULL) >> 32;
}

struct DistProdCostKey {
    uintptr_t buildQueue;
    int32_t districtType;
    int32_t featureType;
    int32_t resourceType;

    bool operator==(const DistProdCostKey& o) const noexcept {
        return districtType == o.districtType &&
               featureType == o.featureType &&
               resourceType == o.resourceType &&
               buildQueue == o.buildQueue;
    }

    uint64_t Hash() const noexcept {
        const uint64_t lo = static_cast<uint64_t>(static_cast<uint32_t>(districtType)) |
                            (static_cast<uint64_t>(static_cast<uint32_t>(featureType)) << 32);
        const uint64_t hi = (buildQueue >> 4) ^
                            (static_cast<uint64_t>(static_cast<uint32_t>(resourceType)) * 0x9E3779B97F4A7C15ULL);
        return HashCombine(hi, lo);
    }
};

struct YieldBonusCache {
    uintptr_t grandStrat;
    uint8_t valid[8];
    int32_t val[8];

    void Reset() noexcept {
        grandStrat = 0;
        std::memset(valid, 0, sizeof(valid));
    }

    bool Find(uintptr_t gs, int32_t yieldType, int32_t* outVal) const noexcept {
        if (__builtin_expect(gs != grandStrat || static_cast<uint32_t>(yieldType) >= 8u, 0)) {
            return false;
        }
        if (!valid[yieldType]) return false;
        *outVal = val[yieldType];
        return true;
    }

    void Insert(uintptr_t gs, int32_t yieldType, int32_t v) noexcept {
        if (static_cast<uint32_t>(yieldType) >= 8u) return;
        if (grandStrat == 0) {
            grandStrat = gs;
        } else if (grandStrat != gs) {
            return;
        }
        val[yieldType] = v;
        valid[yieldType] = 1;
    }
};

struct GetAdjYieldKey {
    uintptr_t mgrPtr;
    uintptr_t adjChangeDef;
    uintptr_t plotPtr;
    int32_t playerId;
    int32_t yieldType;
    uint8_t hypoKind;  // 0 = Empty, 1 = Sentinel

    bool operator==(const GetAdjYieldKey& o) const noexcept {
        return plotPtr == o.plotPtr &&
               adjChangeDef == o.adjChangeDef &&
               yieldType == o.yieldType &&
               hypoKind == o.hypoKind &&
               playerId == o.playerId &&
               mgrPtr == o.mgrPtr;
    }

    uint64_t Hash() const noexcept {
        const uint64_t a = (plotPtr >> 4) ^ ((adjChangeDef >> 3) * 0x9E3779B97F4A7C15ULL);
        const uint64_t b = static_cast<uint64_t>(static_cast<uint32_t>(yieldType)) |
                           (static_cast<uint64_t>(static_cast<uint32_t>(playerId)) << 24) |
                           (static_cast<uint64_t>(hypoKind) << 56);
        return (((a ^ (mgrPtr >> 5)) ^ (b * 0x94D049BB133111EBULL)) * 0xBF58476D1CE4E5B9ULL) >> 24;
    }
};

struct ScoreItemKey {
    uintptr_t playerPtr;
    uintptr_t cityPtr;
    uintptr_t modVecPtr;
    int32_t itemId;
    int32_t weight;
    int32_t turns;
    int32_t maxTurns;

    bool operator==(const ScoreItemKey& o) const noexcept {
        return itemId == o.itemId &&
               turns == o.turns &&
               weight == o.weight &&
               maxTurns == o.maxTurns &&
               cityPtr == o.cityPtr &&
               playerPtr == o.playerPtr &&
               modVecPtr == o.modVecPtr;
    }

    uint64_t Hash() const noexcept {
        const uint64_t a = static_cast<uint64_t>(static_cast<uint32_t>(itemId)) |
                           (static_cast<uint64_t>(static_cast<uint32_t>(turns)) << 32);
        const uint64_t b = static_cast<uint64_t>(static_cast<uint32_t>(weight)) |
                           (static_cast<uint64_t>(static_cast<uint32_t>(maxTurns)) << 32);
        return (((a ^ (b * 0x9E3779B97F4A7C15ULL)) ^ ((cityPtr ^ playerPtr ^ modVecPtr) >> 4)) *
                0xBF58476D1CE4E5B9ULL) >> 24;
    }
};

struct ScoreImprovYieldKey {
    uintptr_t plotPtr;
    uintptr_t cityPtr;
    int32_t improvId;
    int32_t weight;
    int32_t turns;
    int32_t maxTurns;

    bool operator==(const ScoreImprovYieldKey& o) const noexcept {
        return plotPtr == o.plotPtr &&
               improvId == o.improvId &&
               turns == o.turns &&
               weight == o.weight &&
               maxTurns == o.maxTurns &&
               cityPtr == o.cityPtr;
    }

    uint64_t Hash() const noexcept {
        const uint64_t a = (plotPtr >> 4) ^ (cityPtr >> 5) ^
                           (static_cast<uint64_t>(static_cast<uint32_t>(improvId)) << 40);
        const uint64_t b = static_cast<uint64_t>(static_cast<uint32_t>(turns)) |
                           (static_cast<uint64_t>(static_cast<uint32_t>(weight)) << 32);
        return (((a ^ (b * 0x9E3779B97F4A7C15ULL)) ^ static_cast<uint64_t>(static_cast<uint32_t>(maxTurns))) *
                0xBF58476D1CE4E5B9ULL) >> 24;
    }
};

struct ScoreWonderKey {
    uintptr_t playerPtr;
    uintptr_t cityPtr;
    int32_t buildingId;
    int32_t weight;
    int32_t turns;
    int32_t maxTurns;
    int32_t plotX;
    int32_t plotY;

    bool operator==(const ScoreWonderKey& o) const noexcept {
        return buildingId == o.buildingId &&
               plotX == o.plotX &&
               plotY == o.plotY &&
               turns == o.turns &&
               weight == o.weight &&
               maxTurns == o.maxTurns &&
               cityPtr == o.cityPtr &&
               playerPtr == o.playerPtr;
    }

    uint64_t Hash() const noexcept {
        const uint64_t a = static_cast<uint64_t>(static_cast<uint32_t>(buildingId)) |
                           (static_cast<uint64_t>(static_cast<uint32_t>(plotX)) << 16) |
                           (static_cast<uint64_t>(static_cast<uint32_t>(plotY)) << 40);
        const uint64_t b = static_cast<uint64_t>(static_cast<uint32_t>(turns)) |
                           (static_cast<uint64_t>(static_cast<uint32_t>(weight)) << 32);
        return (((a ^ (b * 0x9E3779B97F4A7C15ULL)) ^ ((cityPtr ^ playerPtr) >> 4) ^
                 static_cast<uint64_t>(static_cast<uint32_t>(maxTurns))) *
                0xBF58476D1CE4E5B9ULL) >> 24;
    }
};

struct CityGetYieldKey {
    uintptr_t cityPtr;
    int32_t yieldType;
    int32_t arg4;

    bool operator==(const CityGetYieldKey& o) const noexcept {
        return yieldType == o.yieldType && arg4 == o.arg4 && cityPtr == o.cityPtr;
    }

    uint64_t Hash() const noexcept {
        const uint64_t k = (cityPtr >> 4) ^
                           (static_cast<uint64_t>(static_cast<uint32_t>(yieldType)) << 40) ^
                           (static_cast<uint64_t>(static_cast<uint32_t>(arg4)) << 24);
        return (k * 0xBF58476D1CE4E5B9ULL) >> 24;
    }
};

struct PlotGetYieldKey {
    uintptr_t plotPtr;
    uint32_t packed;  // yieldType (8b) | (playerId+1) (16b) | (bFlag<<24)

    bool operator==(const PlotGetYieldKey& o) const noexcept {
        return plotPtr == o.plotPtr && packed == o.packed;
    }

    uint64_t Hash() const noexcept {
        // Fast single-multiply mix (much cheaper than SplitMix64 on 10M+ plot queries)
        const uint64_t k = (plotPtr >> 4) ^ (static_cast<uint64_t>(packed) * 0x9E3779B97F4A7C15ULL);
        return (k * 0xBF58476D1CE4E5B9ULL) >> 24;
    }
};

struct HasDistrictKey {
    uintptr_t cityDistPtr;
    int32_t districtId;
    uint8_t flags;  // bit0=bMustBeComplete, bit1=bIncludeReplacements

    bool operator==(const HasDistrictKey& o) const noexcept {
        return districtId == o.districtId && flags == o.flags && cityDistPtr == o.cityDistPtr;
    }

    uint64_t Hash() const noexcept {
        const uint64_t k = (cityDistPtr >> 4) ^
                           (static_cast<uint64_t>(static_cast<uint32_t>(districtId)) << 24) ^
                           (static_cast<uint64_t>(flags) << 56);
        return (k * 0xBF58476D1CE4E5B9ULL) >> 24;
    }
};

struct CityCenterEntry {
    int32_t x;
    int32_t y;
    void* plotPtr;
};

struct LocalCounter {
    uint64_t hits;
    uint64_t misses;
    uint64_t bypass;
    uint64_t mismatches;

    void Reset() noexcept {
        hits = 0;
        misses = 0;
        bypass = 0;
        mismatches = 0;
    }
};

struct CacheCounter {
    std::atomic<uint64_t> hits;
    std::atomic<uint64_t> misses;
    std::atomic<uint64_t> bypass;
    std::atomic<uint64_t> mismatches;

    void Merge(const LocalCounter& loc) noexcept {
        if (loc.hits)       hits.fetch_add(loc.hits, std::memory_order_relaxed);
        if (loc.misses)     misses.fetch_add(loc.misses, std::memory_order_relaxed);
        if (loc.bypass)     bypass.fetch_add(loc.bypass, std::memory_order_relaxed);
        if (loc.mismatches) mismatches.fetch_add(loc.mismatches, std::memory_order_relaxed);
    }
};

// Per-job POD memoization workspace (zero heap allocations, O(1) generation bump reset,
// zero hot-path LOCK INC: plain per-slot counters merged once on job release).
struct JobCache {
    uint32_t gen;
    uint32_t slotIndex;
    uintptr_t adjMgrPtr;
    int32_t adjPlayerId;
    uint8_t adjScopeSet;

    LocalCounter cntImprovCanBuild;
    LocalCounter cntCanHaveDistrict;
    LocalCounter cntAdjYield;
    LocalCounter cntScoreItem;
    LocalCounter cntScoreImprovYield;
    LocalCounter cntScoreWonder;
    LocalCounter cntCityGetYield;
    LocalCounter cntPlotGetYield;
    LocalCounter cntHasDistrict;
    LocalCounter cntNumDistricts;
    LocalCounter cntYieldBonus;
    LocalCounter cntDistProdCost;
    LocalCounter cntCityHousing;

    YieldBonusCache                                yieldBonus;
    AdjDefIntern                                   adjDefIntern;
    MemoTable<ImprovCanBuildKey, uint8_t, 256>     improvCanBuild;
    MemoTable<CanHaveDistrictKey, uint8_t, 2048>   canHaveDistrict;
    MemoTable<uint32_t, int32_t, 16384, 16>        adjYield;
    MemoTable<ScoreItemKey, int32_t, 512>          scoreItem;
    MemoTable<ScoreImprovYieldKey, int32_t, 512>   scoreImprovYield;
    MemoTable<ScoreWonderKey, int32_t, 256>        scoreWonder;
    MemoTable<CityGetYieldKey, int32_t, 64>        cityGetYield;
    MemoTable<PlotGetYieldKey, int32_t, 512, 8>    plotGetYield;
    MemoTable<HasDistrictKey, uint8_t, 64, 4>      hasDistrict;
    MemoTable<HasDistrictKey, int32_t, 64, 4>      numDistricts;
    MemoTable<DistProdCostKey, int32_t, 64, 8>     distProdCost;
    MemoTable<uintptr_t, int32_t, 16, 4>           cityHousing;

    bool TryMakeCompactAdjKey(uintptr_t mgrPtr, int32_t playerId, uintptr_t adjChangeDef,
                              int32_t yieldType, int32_t plotX, int32_t plotY,
                              uint8_t hypoKind, uint32_t* outKey) noexcept {
        if (!adjScopeSet) {
            adjMgrPtr = mgrPtr;
            adjPlayerId = playerId;
            adjScopeSet = 1;
        } else if (mgrPtr != adjMgrPtr || playerId != adjPlayerId) {
            return false;
        }
        if (static_cast<uint32_t>(plotX) > 255u ||
            static_cast<uint32_t>(plotY) > 255u ||
            static_cast<uint32_t>(yieldType) > 31u ||
            hypoKind > 1u) {
            return false;
        }
        const uint32_t adjId = adjDefIntern.Intern(gen, adjChangeDef);
        if (adjId == 0) return false;
        *outKey = (adjId << 22) |
                  (static_cast<uint32_t>(hypoKind) << 21) |
                  (static_cast<uint32_t>(yieldType) << 16) |
                  (static_cast<uint32_t>(plotY) << 8) |
                  static_cast<uint32_t>(plotX);
        return true;
    }

    void BeginJob() noexcept {
        adjMgrPtr = 0;
        adjPlayerId = 0;
        adjScopeSet = 0;
        yieldBonus.Reset();
        adjDefIntern.ResetJob();
        cntImprovCanBuild.Reset();
        cntCanHaveDistrict.Reset();
        cntAdjYield.Reset();
        cntScoreItem.Reset();
        cntScoreImprovYield.Reset();
        cntScoreWonder.Reset();
        cntCityGetYield.Reset();
        cntPlotGetYield.Reset();
        cntHasDistrict.Reset();
        cntNumDistricts.Reset();
        cntYieldBonus.Reset();
        cntDistProdCost.Reset();
        cntCityHousing.Reset();
        ++gen;
        if (gen == 0) {
            adjDefIntern.ClearGenerations();
            improvCanBuild.ClearGenerations();
            canHaveDistrict.ClearGenerations();
            adjYield.ClearGenerations();
            scoreItem.ClearGenerations();
            scoreImprovYield.ClearGenerations();
            scoreWonder.ClearGenerations();
            cityGetYield.ClearGenerations();
            plotGetYield.ClearGenerations();
            hasDistrict.ClearGenerations();
            numDistricts.ClearGenerations();
            distProdCost.ClearGenerations();
            cityHousing.ClearGenerations();
            gen = 1;
        }
    }
};

// Large per-job plot yield cache + immutable city-center list scoped to AI::RegionEvaluator::Execute
// and shared across all regions in the same AI::GrandStrategic::DoOffTurn batch.
struct RegionPlotCache {
    static constexpr size_t kMaxCityCenters = 512;

    uint32_t gen;
    uint32_t slotIndex;
    uint32_t lastBatchGen;
    bool cityCentersBuilt;
    bool cityCentersOverflow;
    uint32_t cityCenterCount;
    LocalCounter cntPlotGetYield;
    LocalCounter cntLoyaltyFast;
    LocalCounter cntSettleScanFast;
    LocalCounter cntYieldBonus;
    YieldBonusCache yieldBonus;
    CityCenterEntry cityCenters[kMaxCityCenters];
    MemoTable<PlotGetYieldKey, int32_t, 32768, 4> plotGetYield;

    void BeginJob() noexcept {
        lastBatchGen = 0;
        cityCentersBuilt = false;
        cityCentersOverflow = false;
        cityCenterCount = 0;
        yieldBonus.Reset();
        cntPlotGetYield.Reset();
        cntLoyaltyFast.Reset();
        cntSettleScanFast.Reset();
        cntYieldBonus.Reset();
        ++gen;
        if (gen == 0) {
            plotGetYield.ClearGenerations();
            gen = 1;
        }
    }

    void BeginJobForBatch(uint32_t batchGen, bool inBatch) noexcept {
        cntPlotGetYield.Reset();
        cntLoyaltyFast.Reset();
        cntSettleScanFast.Reset();
        cntYieldBonus.Reset();
        if (inBatch && batchGen != 0 && lastBatchGen == batchGen && gen != 0) {
            return;  // Reuse warm PlotGetYield & CityCenters across regions of same DoOffTurn!
        }
        lastBatchGen = inBatch ? batchGen : 0;
        cityCentersBuilt = false;
        cityCentersOverflow = false;
        cityCenterCount = 0;
        yieldBonus.Reset();
        ++gen;
        if (gen == 0) {
            plotGetYield.ClearGenerations();
            gen = 1;
        }
    }
};

// Lock-free static pool of up to MaxSlots concurrent POD caches (trivially destructible).
template <typename SlotT, size_t MaxSlots = 32>
struct StaticCachePool {
    static_assert(MaxSlots >= 1 && MaxSlots <= 32, "MaxSlots must be 1..32");

    std::atomic<uint32_t> inUseMask;
    SlotT slots[MaxSlots];

    SlotT* AcquireRaw() noexcept {
        const uint32_t fullMask = (MaxSlots == 32) ? 0xFFFFFFFFu : ((1u << MaxSlots) - 1u);
        uint32_t cur = inUseMask.load(std::memory_order_relaxed);
        for (;;) {
            const uint32_t avail = (~cur) & fullMask;
            if (avail == 0) {
                return nullptr;
            }
            const uint32_t idx = static_cast<uint32_t>(__builtin_ctz(avail));
            const uint32_t bit = 1u << idx;
            if (inUseMask.compare_exchange_weak(cur, cur | bit,
                                                std::memory_order_acquire,
                                                std::memory_order_relaxed)) {
                SlotT* c = &slots[idx];
                c->slotIndex = idx;
                return c;
            }
        }
    }

    SlotT* Acquire() noexcept {
        SlotT* c = AcquireRaw();
        if (c) c->BeginJob();
        return c;
    }

    void Release(SlotT* c) noexcept {
        if (!c) return;
        const uint32_t idx = c->slotIndex;
        if (idx >= MaxSlots) return;
        inUseMask.fetch_and(~(1u << idx), std::memory_order_release);
    }
};

template <size_t MaxSlots = 32>
using JobCachePool = StaticCachePool<JobCache, MaxSlots>;

template <size_t MaxSlots = 16>
using RegionCachePool = StaticCachePool<RegionPlotCache, MaxSlots>;

struct CityEvalStats {
    std::atomic<uint64_t> jobs;
    std::atomic<uint64_t> regionJobs;
    std::atomic<uint64_t> poolExhausted;
    CacheCounter improvCanBuild;
    CacheCounter canHaveDistrict;
    CacheCounter adjYield;
    CacheCounter scoreItem;
    CacheCounter scoreImprovYield;
    CacheCounter scoreWonder;
    CacheCounter cityGetYield;
    CacheCounter plotGetYield;
    CacheCounter hasDistrict;
    CacheCounter numDistricts;
    CacheCounter loyaltyFast;
    CacheCounter settleScanFast;
    CacheCounter yieldBonus;
    CacheCounter distProdCost;
    CacheCounter cityHousing;
};

}  // namespace civ6perf::city_eval_cache
