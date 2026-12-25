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

// ---- 10 Pure Function Key Definitions ----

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
        uint64_t h = Mix64(static_cast<uint64_t>(static_cast<uint32_t>(improvId)) |
                           (static_cast<uint64_t>(static_cast<uint32_t>(playerId)) << 32));
        return HashCombine(h, static_cast<uint64_t>(static_cast<uint32_t>(unitType)) |
                                  (static_cast<uint64_t>(checkUnits) << 32));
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
        uint64_t h = Mix64(plotPtr ^ (static_cast<uint64_t>(static_cast<uint32_t>(districtId)) << 40));
        h = HashCombine(h, cityPtr ^ (static_cast<uint64_t>(flags4) << 56));
        return HashCombine(h, mgrPtr ^ static_cast<uint64_t>(static_cast<uint32_t>(playerId)));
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
        uint64_t h = Mix64(plotPtr);
        h = HashCombine(h, adjChangeDef);
        h = HashCombine(h, static_cast<uint64_t>(static_cast<uint32_t>(yieldType)) |
                               (static_cast<uint64_t>(static_cast<uint32_t>(playerId)) << 32));
        return HashCombine(h, mgrPtr ^ (static_cast<uint64_t>(hypoKind) << 56));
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
        uint64_t h = Mix64(static_cast<uint64_t>(static_cast<uint32_t>(itemId)) |
                           (static_cast<uint64_t>(static_cast<uint32_t>(turns)) << 32));
        h = HashCombine(h, static_cast<uint64_t>(static_cast<uint32_t>(weight)) |
                               (static_cast<uint64_t>(static_cast<uint32_t>(maxTurns)) << 32));
        return HashCombine(h, cityPtr ^ playerPtr ^ modVecPtr);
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
        uint64_t h = Mix64(plotPtr ^ (static_cast<uint64_t>(static_cast<uint32_t>(improvId)) << 40));
        h = HashCombine(h, static_cast<uint64_t>(static_cast<uint32_t>(turns)) |
                               (static_cast<uint64_t>(static_cast<uint32_t>(weight)) << 32));
        return HashCombine(h, cityPtr ^ static_cast<uint64_t>(static_cast<uint32_t>(maxTurns)));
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
        uint64_t h = Mix64(static_cast<uint64_t>(static_cast<uint32_t>(buildingId)) |
                           (static_cast<uint64_t>(static_cast<uint32_t>(plotX)) << 16) |
                           (static_cast<uint64_t>(static_cast<uint32_t>(plotY)) << 40));
        h = HashCombine(h, static_cast<uint64_t>(static_cast<uint32_t>(turns)) |
                               (static_cast<uint64_t>(static_cast<uint32_t>(weight)) << 32));
        return HashCombine(h, cityPtr ^ playerPtr ^ static_cast<uint64_t>(static_cast<uint32_t>(maxTurns)));
    }
};

struct CanBuildBuildingKey {
    uintptr_t buildQueuePtr;
    int32_t buildingId;
    int32_t arg5;
    uint8_t flags3;  // bit0=b1, bit1=b6, bit2=b7

    bool operator==(const CanBuildBuildingKey& o) const noexcept {
        return buildingId == o.buildingId &&
               arg5 == o.arg5 &&
               flags3 == o.flags3 &&
               buildQueuePtr == o.buildQueuePtr;
    }

    uint64_t Hash() const noexcept {
        uint64_t h = Mix64(buildQueuePtr ^
                           (static_cast<uint64_t>(static_cast<uint32_t>(buildingId)) << 32));
        return HashCombine(h, static_cast<uint64_t>(static_cast<uint32_t>(arg5)) |
                                  (static_cast<uint64_t>(flags3) << 32));
    }
};

struct ScoreBuildingKey {
    uintptr_t playerPtr;
    uintptr_t cityPtr;
    int32_t buildingId;
    int32_t weight;
    int32_t turns;
    int32_t maxTurns;

    bool operator==(const ScoreBuildingKey& o) const noexcept {
        return buildingId == o.buildingId &&
               turns == o.turns &&
               weight == o.weight &&
               maxTurns == o.maxTurns &&
               cityPtr == o.cityPtr &&
               playerPtr == o.playerPtr;
    }

    uint64_t Hash() const noexcept {
        uint64_t h = Mix64(static_cast<uint64_t>(static_cast<uint32_t>(buildingId)) |
                           (static_cast<uint64_t>(static_cast<uint32_t>(turns)) << 32));
        h = HashCombine(h, static_cast<uint64_t>(static_cast<uint32_t>(weight)) |
                               (static_cast<uint64_t>(static_cast<uint32_t>(maxTurns)) << 32));
        return HashCombine(h, cityPtr ^ playerPtr);
    }
};

struct ScoreDistrictBaseKey {
    uintptr_t playerPtr;
    uintptr_t cityPtr;
    int32_t districtId;
    int32_t weight;
    int32_t turns;
    int32_t maxTurns;
    int32_t plotX;
    int32_t plotY;

    bool operator==(const ScoreDistrictBaseKey& o) const noexcept {
        return districtId == o.districtId &&
               plotX == o.plotX &&
               plotY == o.plotY &&
               turns == o.turns &&
               weight == o.weight &&
               maxTurns == o.maxTurns &&
               cityPtr == o.cityPtr &&
               playerPtr == o.playerPtr;
    }

    uint64_t Hash() const noexcept {
        uint64_t h = Mix64(static_cast<uint64_t>(static_cast<uint32_t>(districtId)) |
                           (static_cast<uint64_t>(static_cast<uint32_t>(plotX)) << 16) |
                           (static_cast<uint64_t>(static_cast<uint32_t>(plotY)) << 40));
        h = HashCombine(h, static_cast<uint64_t>(static_cast<uint32_t>(turns)) |
                               (static_cast<uint64_t>(static_cast<uint32_t>(weight)) << 32));
        return HashCombine(h, cityPtr ^ playerPtr ^ static_cast<uint64_t>(static_cast<uint32_t>(maxTurns)));
    }
};

// City::BuildQueue::CanBuildDistrict (0x0f61c0) reads and writes POD fields strictly
// within outResults[0x00..0x56). Hashing and comparing all 0x58 input bytes guarantees
// zero false cache hits even if a caller pre-populates any field in outResults.
static constexpr size_t kCanBuildDistrictOutBytes = 0x58;

inline uint64_t HashBytes58(const void* ptr) noexcept {
    uint64_t h = 0xcbf29ce484222325ULL;
    const uint8_t* p = static_cast<const uint8_t*>(ptr);
    for (size_t off = 0; off < kCanBuildDistrictOutBytes; off += 8) {
        uint64_t word = 0;
        std::memcpy(&word, p + off, sizeof(word));
        h = HashCombine(h, word);
    }
    return h;
}

struct CanBuildDistrictKey {
    uintptr_t buildQueuePtr;
    int32_t districtId;
    uint8_t flags5;  // bit0=b4, bit1=b5, bit2=b6, bit3=b7, bit4=b8
    uint64_t inHash;
    uint8_t inBytes[kCanBuildDistrictOutBytes];

    bool operator==(const CanBuildDistrictKey& o) const noexcept {
        return districtId == o.districtId &&
               flags5 == o.flags5 &&
               inHash == o.inHash &&
               buildQueuePtr == o.buildQueuePtr &&
               std::memcmp(inBytes, o.inBytes, kCanBuildDistrictOutBytes) == 0;
    }

    uint64_t Hash() const noexcept {
        uint64_t h = Mix64(buildQueuePtr ^
                           (static_cast<uint64_t>(static_cast<uint32_t>(districtId)) << 32) ^
                           (static_cast<uint64_t>(flags5) << 56));
        return HashCombine(h, inHash);
    }
};

struct CanBuildDistrictVal {
    uint8_t ret;
    uint8_t outBytes[kCanBuildDistrictOutBytes];
};

// Per-job POD memoization workspace (zero heap allocations, O(1) generation bump reset).
struct JobCache {
    uint32_t gen;
    uint32_t slotIndex;

    MemoTable<ImprovCanBuildKey, uint8_t, 256>                 improvCanBuild;
    MemoTable<CanHaveDistrictKey, uint8_t, 2048>               canHaveDistrict;
    MemoTable<GetAdjYieldKey, int32_t, 16384>                  adjYield;
    MemoTable<ScoreItemKey, int32_t, 512>                      scoreItem;
    MemoTable<ScoreImprovYieldKey, int32_t, 512>               scoreImprovYield;
    MemoTable<ScoreWonderKey, int32_t, 256>                    scoreWonder;
    MemoTable<CanBuildBuildingKey, uint8_t, 512>               canBuildBuilding;
    MemoTable<ScoreBuildingKey, int32_t, 512>                  scoreBuilding;
    MemoTable<ScoreDistrictBaseKey, int32_t, 256>              scoreDistrictBase;
    MemoTable<CanBuildDistrictKey, CanBuildDistrictVal, 256>   canBuildDistrict;

    void BeginJob() noexcept {
        ++gen;
        if (gen == 0) {
            improvCanBuild.ClearGenerations();
            canHaveDistrict.ClearGenerations();
            adjYield.ClearGenerations();
            scoreItem.ClearGenerations();
            scoreImprovYield.ClearGenerations();
            scoreWonder.ClearGenerations();
            canBuildBuilding.ClearGenerations();
            scoreBuilding.ClearGenerations();
            scoreDistrictBase.ClearGenerations();
            canBuildDistrict.ClearGenerations();
            gen = 1;
        }
    }
};

// Lock-free static pool of up to 32 concurrent JobCache slots (trivially destructible).
template <size_t MaxSlots = 32>
struct JobCachePool {
    static_assert(MaxSlots >= 1 && MaxSlots <= 32, "MaxSlots must be 1..32");

    std::atomic<uint32_t> inUseMask;
    JobCache slots[MaxSlots];

    JobCache* Acquire() noexcept {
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
                JobCache* c = &slots[idx];
                c->slotIndex = idx;
                c->BeginJob();
                return c;
            }
        }
    }

    void Release(JobCache* c) noexcept {
        if (!c) return;
        const uint32_t idx = c->slotIndex;
        if (idx >= MaxSlots) return;
        inUseMask.fetch_and(~(1u << idx), std::memory_order_release);
    }
};

struct CacheCounter {
    std::atomic<uint64_t> hits;
    std::atomic<uint64_t> misses;
    std::atomic<uint64_t> bypass;
    std::atomic<uint64_t> mismatches;
};

struct CityEvalStats {
    std::atomic<uint64_t> jobs;
    std::atomic<uint64_t> poolExhausted;
    CacheCounter improvCanBuild;
    CacheCounter canHaveDistrict;
    CacheCounter adjYield;
    CacheCounter scoreItem;
    CacheCounter scoreImprovYield;
    CacheCounter scoreWonder;
    CacheCounter canBuildBuilding;
    CacheCounter scoreBuilding;
    CacheCounter scoreDistrictBase;
    CacheCounter canBuildDistrict;
};

}  // namespace civ6perf::city_eval_cache
