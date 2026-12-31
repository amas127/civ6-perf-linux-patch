// CityEvalCacheModule - Per-job lock-free memoization for AI::CityEvaluationJob::Execute
// and AI::RegionEvaluator<CitySettleSiteEvaluation>::Execute in GameCore_XP2_FinalRelease.dll.
//
// Strictly behavior-preserving (AffectsSavedGames=0):
//   - AI::CityEvaluationJob::Execute (0x3e2300) evaluates 37 plots of a single city on a
//     worker thread against immutable turn state.
//   - AI::RegionEvaluator::Execute (0x4b2980) evaluates candidate settle sites across the
//     immutable map, visiting each tile up to 37x across overlapping radius-3 neighborhoods.
//   - Memoizes 8 high-hit pure queries with ZERO hot-path LOCK INC (plain per-slot counters
//     merged once per job):
//       1) PlayerCanBuildImprovement (0x259fd0): plot-independent (37x per city -> 97% hits)
//       2) CanHaveDistrict           (0x25a340): O(D^2) inside ScoreDistrictHelper (90%+ hits)
//       3) GetDistrictAdjacencyYield (0x25f870): repeated for every candidate D1 (90%+ hits)
//       4) ScoreItem                 (0x531270): plot-independent district unlocks (95%+ hits)
//       5) ScoreImprovYield          (0x530670): sentinel-hypo BEFORE neighbor scores (90%+ hits)
//       6) ScoreWonder               (0x52b8e0): sentinel-hypo BEFORE neighbor scores (95%+ hits)
//       7) City::Instance::GetYield  (0x1334c0): city yields via BuildQueue::GetTurnsLeft (99%+ hits)
//       8) Plot::Instance::GetYield  (0x05f6d0): tile yields in RegionEvaluator & CityEval (95%+ hits)
//   - Zero .tls section (Win32 explicit TlsAlloc), zero atexit destructors, zero heap allocations.

#ifndef CIV6_PLUGIN_GAMECORE
#define CIV6_PLUGIN_GAMECORE
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "../GameCoreTargets.h"
#include "civ6_xp2_abi/GameCoreXP2Rvas.h"
#include "CityEvalCacheCore.h"

#include <windows.h>
#include <atomic>
#include <cstdio>
#include <string>

namespace civ6perf::city_eval_cache {

namespace {

using namespace civ6perf::gamecore;

typedef void(__fastcall* FnCityEvalJobExecute)(void* job, uint32_t arg2);
typedef void(__fastcall* FnRegionEvalExecute)(void* job, uint32_t arg2);
typedef int32_t(__fastcall* FnGrandStratOffTurn)(void* grandStrat, void* stdFunc);
typedef uint8_t(__fastcall* FnImprovCanBuild)(int32_t improvId, int32_t playerId,
                                              int32_t unitType, uint8_t checkUnits);
typedef uint8_t(__fastcall* FnCanHaveDistrict)(void* mgrPtr, void* plotPtr,
                                               int32_t districtId, int32_t playerId,
                                               uint8_t b1, uint8_t b2, uint8_t b3,
                                               uint8_t needRemoveFeature, void* cityPtr);
typedef int32_t(__fastcall* FnGetAdjYield)(void* mgrPtr, int32_t playerId,
                                           const void* adjChangeDef, int32_t yieldType,
                                           void* plotPtr, const HypoVec* hypos,
                                           void* outContributors);
typedef int32_t*(__fastcall* FnScoreItem)(int32_t* outScore, int32_t itemId,
                                          const int32_t* weightPtr, int32_t turns,
                                          int32_t maxTurns, void* playerPtr,
                                          void* cityPtr, const void* modVec);
typedef int32_t*(__fastcall* FnScoreImprovYield)(int32_t* outScore, int32_t improvId,
                                                 const int32_t* weightPtr, int32_t turns,
                                                 int32_t maxTurns, void* plotPtr,
                                                 void* cityPtr, const HypoVec* hypos);
typedef int32_t*(__fastcall* FnScoreWonder)(int32_t* outScore, int32_t buildingId,
                                            const int32_t* weightPtr, int32_t turns,
                                            int32_t maxTurns, void* playerPtr,
                                            void* cityPtr, const int32_t* plotCoord,
                                            const HypoVec* hypos);
typedef int32_t*(__fastcall* FnCityGetYield)(void* cityPtr, int32_t* outYield,
                                             int32_t yieldType, int32_t arg4);
typedef int32_t(__fastcall* FnPlotGetYield)(void* plotPtr, int32_t yieldType,
                                            int32_t playerId, uint8_t bFlag);
typedef uint8_t(__fastcall* FnHasDistrict)(void* cityDistPtr, int32_t districtId,
                                           uint8_t bMustBeComplete, uint8_t bIncludeRepl);
typedef int32_t(__fastcall* FnGetNumDistType)(void* cityDistPtr, int32_t districtId,
                                              uint8_t bMustBeComplete, uint8_t bIncludeRepl);
typedef void(__fastcall* FnIterateNeighbors)(void* map, const int32_t* coord,
                                             int32_t radius, void* stdFunc);
typedef void(__fastcall* FnIterateNeighbors2)(void* map, void* plot,
                                              int32_t radius, void* stdFunc);
typedef void(__fastcall* FnLoyaltyLambda)(void* lambdaCtx, void* plotPtr);
typedef void(__fastcall* FnSettleLambda)(void* lambdaCtx, void* plotPtr);
typedef int32_t(__fastcall* FnGetPlotDistance)(void* map, int32_t x1, int32_t y1,
                                               int32_t x2, int32_t y2);
typedef void*(__fastcall* FnGetCityAt)(const int32_t* coord);
typedef void*(__fastcall* FnGetPlotByCoord)(void* map, const int32_t* coord);
typedef void(__fastcall* FnStdFuncDelete)(void* impl, uint8_t dealloc);
typedef int32_t*(__fastcall* FnYieldBonus)(void* grandStrat, int32_t* outVal, int32_t yieldType);
typedef int32_t(__fastcall* FnGetDistProdCost)(void* buildQueue, int32_t districtType,
                                               int32_t featureType, int32_t resourceType);
typedef int32_t(__fastcall* FnGetHousing)(void* cityGrowth);

static constexpr const char* kMod = "CityEvalCache";

static Logger* g_log = nullptr;
static bool g_cfgEnable = true;
static int g_cfgVerify = 0;

static DWORD g_tlsIndex = TLS_OUT_OF_INDEXES;
static DWORD g_regionTlsIndex = TLS_OUT_OF_INDEXES;
static bool  g_useFastTebTls = false;
static bool  g_useFastRegionTebTls = false;
static std::atomic<bool> g_active{false};
static std::atomic<int32_t> g_activeCityEvalJobs{0};
static std::atomic<int32_t> g_activeRegionJobs{0};
static std::atomic<int64_t> g_verifyRemaining{0};

static FnCityEvalJobExecute g_origCityEvalJob = nullptr;
static FnRegionEvalExecute  g_origRegionEval = nullptr;
static FnGrandStratOffTurn  g_origGrandStratOffTurn = nullptr;
static FnImprovCanBuild     g_origImprovCanBuild = nullptr;
static FnCanHaveDistrict    g_origCanHaveDistrict = nullptr;
static FnGetAdjYield        g_origGetAdjYield = nullptr;
static FnScoreItem          g_origScoreItem = nullptr;
static FnScoreImprovYield   g_origScoreImprovYield = nullptr;
static FnScoreWonder        g_origScoreWonder = nullptr;
static FnCityGetYield       g_origCityGetYield = nullptr;
static FnPlotGetYield       g_origPlotGetYield = nullptr;
static FnHasDistrict        g_origHasDistrict = nullptr;
static FnGetNumDistType     g_origGetNumDistType = nullptr;
static FnIterateNeighbors   g_origIterateNeighbors = nullptr;
static FnIterateNeighbors2  g_origIterateNeighbors2 = nullptr;
static FnLoyaltyLambda      g_loyaltyLambda = nullptr;
static FnSettleLambda       g_settleLambda = nullptr;
static FnGetPlotDistance    g_getPlotDistance = nullptr;
static FnGetCityAt          g_getCityAt = nullptr;
static FnGetPlotByCoord     g_getPlotByCoord = nullptr;
static FnYieldBonus         g_origYieldBonus = nullptr;
static FnGetDistProdCost    g_origGetDistProdCost = nullptr;
static FnGetHousing         g_origGetHousing = nullptr;
static const void*          g_loyaltyVtable = nullptr;
static const void*          g_settleVtable = nullptr;
static const uint8_t* const* g_gameParamsGlobal = nullptr;

static std::atomic<int32_t>  g_regionBatchDepth{0};
static std::atomic<uint32_t> g_regionBatchGen{1};

// Trivially destructible global pools & counters (zero atexit destructors).
static JobCachePool<32>    g_pool{};
static RegionCachePool<16> g_regionPool{};
static CityEvalStats       g_stats{};

static inline void* ReadWin64TebTlsSlot(DWORD idx) noexcept {
    void* val = nullptr;
    const uintptr_t off = 0x1480u + static_cast<uintptr_t>(idx) * 8u;
    __asm__ __volatile__("movq %%gs:(%1), %0" : "=r"(val) : "r"(off));
    return val;
}

static bool VerifyFastTebTls(DWORD idx) noexcept {
    if (idx >= 64) return false;
    void* saved = TlsGetValue(idx);
    void* sentinel = reinterpret_cast<void*>(static_cast<uintptr_t>(0x5A5A5A5A12345678ULL));
    TlsSetValue(idx, sentinel);
    const bool ok = (ReadWin64TebTlsSlot(idx) == sentinel);
    TlsSetValue(idx, saved);
    return ok;
}

inline JobCache* CurrentJobCache() noexcept {
    if (__builtin_expect(g_activeCityEvalJobs.load(std::memory_order_relaxed) == 0, 0)) return nullptr;
    const DWORD idx = g_tlsIndex;
    if (__builtin_expect(idx == TLS_OUT_OF_INDEXES, 0)) return nullptr;
    return static_cast<JobCache*>(g_useFastTebTls ? ReadWin64TebTlsSlot(idx) : TlsGetValue(idx));
}

inline RegionPlotCache* CurrentRegionCache() noexcept {
    if (__builtin_expect(g_activeRegionJobs.load(std::memory_order_relaxed) == 0, 0)) return nullptr;
    const DWORD idx = g_regionTlsIndex;
    if (__builtin_expect(idx == TLS_OUT_OF_INDEXES, 0)) return nullptr;
    return static_cast<RegionPlotCache*>(g_useFastRegionTebTls ? ReadWin64TebTlsSlot(idx) : TlsGetValue(idx));
}

inline bool ConsumeVerifyBudget() noexcept {
    int64_t rem = g_verifyRemaining.load(std::memory_order_relaxed);
    if (__builtin_expect(rem <= 0, 1)) return false;
    while (rem > 0) {
        if (g_verifyRemaining.compare_exchange_weak(rem, rem - 1, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

static void __fastcall Detour_CityEvaluationJobExecute(void* job, uint32_t arg2) {
    if (!g_active.load(std::memory_order_acquire) || g_tlsIndex == TLS_OUT_OF_INDEXES) {
        g_origCityEvalJob(job, arg2);
        return;
    }

    g_stats.jobs.fetch_add(1, std::memory_order_relaxed);

    JobCache* prev = static_cast<JobCache*>(TlsGetValue(g_tlsIndex));
    JobCache* slot = g_pool.Acquire();
    if (!slot) {
        g_stats.poolExhausted.fetch_add(1, std::memory_order_relaxed);
        g_origCityEvalJob(job, arg2);
        return;
    }

    TlsSetValue(g_tlsIndex, slot);
    g_activeCityEvalJobs.fetch_add(1, std::memory_order_relaxed);
    g_origCityEvalJob(job, arg2);
    g_activeCityEvalJobs.fetch_sub(1, std::memory_order_relaxed);
    TlsSetValue(g_tlsIndex, prev);

    // Flush per-job plain counters once per city job (zero hot-path LOCK INC!).
    g_stats.improvCanBuild.Merge(slot->cntImprovCanBuild);
    g_stats.canHaveDistrict.Merge(slot->cntCanHaveDistrict);
    g_stats.adjYield.Merge(slot->cntAdjYield);
    g_stats.scoreItem.Merge(slot->cntScoreItem);
    g_stats.scoreImprovYield.Merge(slot->cntScoreImprovYield);
    g_stats.scoreWonder.Merge(slot->cntScoreWonder);
    g_stats.cityGetYield.Merge(slot->cntCityGetYield);
    g_stats.plotGetYield.Merge(slot->cntPlotGetYield);
    g_stats.hasDistrict.Merge(slot->cntHasDistrict);
    g_stats.numDistricts.Merge(slot->cntNumDistricts);
    g_stats.yieldBonus.Merge(slot->cntYieldBonus);
    g_stats.distProdCost.Merge(slot->cntDistProdCost);
    g_stats.cityHousing.Merge(slot->cntCityHousing);

    g_pool.Release(slot);
}

inline uint32_t NextRegionBatchGen() noexcept {
    uint32_t g = g_regionBatchGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (g == 0) g = g_regionBatchGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    return g;
}

static int32_t __fastcall Detour_GrandStrategicDoOffTurn(void* grandStrat, void* stdFunc) {
    if (!g_active.load(std::memory_order_acquire)) {
        return g_origGrandStratOffTurn(grandStrat, stdFunc);
    }
    if (g_regionBatchDepth.fetch_add(1, std::memory_order_acq_rel) == 0) {
        NextRegionBatchGen();
    }
    const int32_t ret = g_origGrandStratOffTurn(grandStrat, stdFunc);
    if (g_regionBatchDepth.fetch_sub(1, std::memory_order_acq_rel) - 1 == 0) {
        NextRegionBatchGen();
    }
    return ret;
}

static void __fastcall Detour_RegionEvaluatorExecute(void* job, uint32_t arg2) {
    if (!g_active.load(std::memory_order_acquire) || g_regionTlsIndex == TLS_OUT_OF_INDEXES) {
        g_origRegionEval(job, arg2);
        return;
    }

    g_stats.regionJobs.fetch_add(1, std::memory_order_relaxed);

    RegionPlotCache* prev = static_cast<RegionPlotCache*>(TlsGetValue(g_regionTlsIndex));
    RegionPlotCache* slot = g_regionPool.AcquireRaw();
    if (!slot) {
        g_stats.poolExhausted.fetch_add(1, std::memory_order_relaxed);
        g_origRegionEval(job, arg2);
        return;
    }

    const bool inBatch = g_regionBatchDepth.load(std::memory_order_acquire) > 0;
    const uint32_t bGen = inBatch ? g_regionBatchGen.load(std::memory_order_acquire) : 0;
    slot->BeginJobForBatch(bGen, inBatch);

    TlsSetValue(g_regionTlsIndex, slot);
    g_activeRegionJobs.fetch_add(1, std::memory_order_relaxed);
    g_origRegionEval(job, arg2);
    g_activeRegionJobs.fetch_sub(1, std::memory_order_relaxed);
    TlsSetValue(g_regionTlsIndex, prev);

    g_stats.plotGetYield.Merge(slot->cntPlotGetYield);
    g_stats.loyaltyFast.Merge(slot->cntLoyaltyFast);
    g_stats.settleScanFast.Merge(slot->cntSettleScanFast);
    g_stats.yieldBonus.Merge(slot->cntYieldBonus);
    g_regionPool.Release(slot);
}

static uint8_t __fastcall Detour_ImprovCanBuild(int32_t improvId, int32_t playerId,
                                                int32_t unitType, uint8_t checkUnits) {
    JobCache* c = CurrentJobCache();
    if (!c) {
        return g_origImprovCanBuild(improvId, playerId, unitType, checkUnits);
    }

    const ImprovCanBuildKey key{
        improvId, playerId, unitType, static_cast<uint8_t>(checkUnits != 0 ? 1u : 0u)
    };
    const uint64_t h = key.Hash();
    uint8_t cached = 0;
    if (c->improvCanBuild.Find(c->gen, key, h, &cached)) {
        ++c->cntImprovCanBuild.hits;
        if (ConsumeVerifyBudget()) {
            const uint8_t actual = g_origImprovCanBuild(improvId, playerId, unitType, checkUnits);
            if ((actual != 0) != (cached != 0)) {
                ++c->cntImprovCanBuild.mismatches;
                return actual;
            }
        }
        return cached;
    }

    ++c->cntImprovCanBuild.misses;
    const uint8_t res = g_origImprovCanBuild(improvId, playerId, unitType, checkUnits);
    c->improvCanBuild.Insert(c->gen, key, h, res);
    return res;
}

static uint8_t __fastcall Detour_CanHaveDistrict(void* mgrPtr, void* plotPtr,
                                                 int32_t districtId, int32_t playerId,
                                                 uint8_t b1, uint8_t b2, uint8_t b3,
                                                 uint8_t needRemoveFeature, void* cityPtr) {
    JobCache* c = CurrentJobCache();
    if (!c) {
        return g_origCanHaveDistrict(mgrPtr, plotPtr, districtId, playerId,
                                     b1, b2, b3, needRemoveFeature, cityPtr);
    }

    const uint8_t flags4 = static_cast<uint8_t>(
        ((b1 != 0) ? 1u : 0u) |
        ((b2 != 0) ? 2u : 0u) |
        ((b3 != 0) ? 4u : 0u) |
        ((needRemoveFeature != 0) ? 8u : 0u));
    const CanHaveDistrictKey key{
        reinterpret_cast<uintptr_t>(mgrPtr),
        reinterpret_cast<uintptr_t>(plotPtr),
        reinterpret_cast<uintptr_t>(cityPtr),
        districtId,
        playerId,
        flags4
    };
    const uint64_t h = key.Hash();
    uint8_t cached = 0;
    if (c->canHaveDistrict.Find(c->gen, key, h, &cached)) {
        ++c->cntCanHaveDistrict.hits;
        if (ConsumeVerifyBudget()) {
            const uint8_t actual = g_origCanHaveDistrict(mgrPtr, plotPtr, districtId, playerId,
                                                         b1, b2, b3, needRemoveFeature, cityPtr);
            if ((actual != 0) != (cached != 0)) {
                ++c->cntCanHaveDistrict.mismatches;
                return actual;
            }
        }
        return cached;
    }

    ++c->cntCanHaveDistrict.misses;
    const uint8_t res = g_origCanHaveDistrict(mgrPtr, plotPtr, districtId, playerId,
                                              b1, b2, b3, needRemoveFeature, cityPtr);
    c->canHaveDistrict.Insert(c->gen, key, h, res);
    return res;
}

static int32_t __fastcall Detour_GetDistrictAdjacencyYield(void* mgrPtr, int32_t playerId,
                                                           const void* adjChangeDef,
                                                           int32_t yieldType, void* plotPtr,
                                                           const HypoVec* hypos,
                                                           void* outContributors) {
    JobCache* c = CurrentJobCache();
    if (!c) {
        return g_origGetAdjYield(mgrPtr, playerId, adjChangeDef, yieldType,
                                 plotPtr, hypos, outContributors);
    }

    const HypoKind hk = ClassifyHypo(hypos);
    if (outContributors != nullptr || hk == HypoKind::Active || !plotPtr) {
        ++c->cntAdjYield.bypass;
        return g_origGetAdjYield(mgrPtr, playerId, adjChangeDef, yieldType,
                                 plotPtr, hypos, outContributors);
    }

    const int32_t px = static_cast<int32_t>(*reinterpret_cast<const int16_t*>(static_cast<const uint8_t*>(plotPtr) + civ6_xp2_abi::plot::kX));
    const int32_t py = static_cast<int32_t>(*reinterpret_cast<const int16_t*>(static_cast<const uint8_t*>(plotPtr) + civ6_xp2_abi::plot::kY));
    uint32_t key32 = 0;
    if (__builtin_expect(!c->TryMakeCompactAdjKey(
            reinterpret_cast<uintptr_t>(mgrPtr), playerId,
            reinterpret_cast<uintptr_t>(adjChangeDef), yieldType,
            px, py, static_cast<uint8_t>(hk), &key32), 0)) {
        ++c->cntAdjYield.bypass;
        return g_origGetAdjYield(mgrPtr, playerId, adjChangeDef, yieldType,
                                 plotPtr, hypos, outContributors);
    }

    const uint64_t h = HashCompactAdjKey(key32);
    int32_t cached = 0;
    if (c->adjYield.Find(c->gen, key32, h, &cached)) {
        ++c->cntAdjYield.hits;
        if (ConsumeVerifyBudget()) {
            const int32_t actual = g_origGetAdjYield(mgrPtr, playerId, adjChangeDef, yieldType,
                                                     plotPtr, hypos, outContributors);
            if (actual != cached) {
                ++c->cntAdjYield.mismatches;
                return actual;
            }
        }
        return cached;
    }

    ++c->cntAdjYield.misses;
    const int32_t res = g_origGetAdjYield(mgrPtr, playerId, adjChangeDef, yieldType,
                                          plotPtr, hypos, outContributors);
    c->adjYield.Insert(c->gen, key32, h, res);
    return res;
}

static int32_t* __fastcall Detour_ScoreItem(int32_t* outScore, int32_t itemId,
                                            const int32_t* weightPtr, int32_t turns,
                                            int32_t maxTurns, void* playerPtr,
                                            void* cityPtr, const void* modVec) {
    JobCache* c = CurrentJobCache();
    if (!c || !outScore || !weightPtr) {
        return g_origScoreItem(outScore, itemId, weightPtr, turns, maxTurns,
                               playerPtr, cityPtr, modVec);
    }

    const ScoreItemKey key{
        reinterpret_cast<uintptr_t>(playerPtr),
        reinterpret_cast<uintptr_t>(cityPtr),
        reinterpret_cast<uintptr_t>(modVec),
        itemId,
        *weightPtr,
        turns,
        maxTurns
    };
    const uint64_t h = key.Hash();
    int32_t cached = 0;
    if (c->scoreItem.Find(c->gen, key, h, &cached)) {
        ++c->cntScoreItem.hits;
        if (ConsumeVerifyBudget()) {
            int32_t actualScore = 0;
            g_origScoreItem(&actualScore, itemId, weightPtr, turns, maxTurns,
                            playerPtr, cityPtr, modVec);
            if (actualScore != cached) {
                ++c->cntScoreItem.mismatches;
                *outScore = actualScore;
                return outScore;
            }
        }
        *outScore = cached;
        return outScore;
    }

    ++c->cntScoreItem.misses;
    int32_t* ret = g_origScoreItem(outScore, itemId, weightPtr, turns, maxTurns,
                                   playerPtr, cityPtr, modVec);
    c->scoreItem.Insert(c->gen, key, h, *outScore);
    return ret;
}

static int32_t* __fastcall Detour_ScoreImprovYield(int32_t* outScore, int32_t improvId,
                                                   const int32_t* weightPtr, int32_t turns,
                                                   int32_t maxTurns, void* plotPtr,
                                                   void* cityPtr, const HypoVec* hypos) {
    JobCache* c = CurrentJobCache();
    if (!c || !outScore || !weightPtr) {
        return g_origScoreImprovYield(outScore, improvId, weightPtr, turns, maxTurns,
                                      plotPtr, cityPtr, hypos);
    }

    if (!IsSentinelHypo(hypos)) {
        ++c->cntScoreImprovYield.bypass;
        return g_origScoreImprovYield(outScore, improvId, weightPtr, turns, maxTurns,
                                      plotPtr, cityPtr, hypos);
    }

    const ScoreImprovYieldKey key{
        reinterpret_cast<uintptr_t>(plotPtr),
        reinterpret_cast<uintptr_t>(cityPtr),
        improvId,
        *weightPtr,
        turns,
        maxTurns
    };
    const uint64_t h = key.Hash();
    int32_t cached = 0;
    if (c->scoreImprovYield.Find(c->gen, key, h, &cached)) {
        ++c->cntScoreImprovYield.hits;
        if (ConsumeVerifyBudget()) {
            int32_t actualScore = 0;
            g_origScoreImprovYield(&actualScore, improvId, weightPtr, turns, maxTurns,
                                   plotPtr, cityPtr, hypos);
            if (actualScore != cached) {
                ++c->cntScoreImprovYield.mismatches;
                *outScore = actualScore;
                return outScore;
            }
        }
        *outScore = cached;
        return outScore;
    }

    ++c->cntScoreImprovYield.misses;
    int32_t* ret = g_origScoreImprovYield(outScore, improvId, weightPtr, turns, maxTurns,
                                          plotPtr, cityPtr, hypos);
    c->scoreImprovYield.Insert(c->gen, key, h, *outScore);
    return ret;
}

static int32_t* __fastcall Detour_ScoreWonder(int32_t* outScore, int32_t buildingId,
                                              const int32_t* weightPtr, int32_t turns,
                                              int32_t maxTurns, void* playerPtr,
                                              void* cityPtr, const int32_t* plotCoord,
                                              const HypoVec* hypos) {
    JobCache* c = CurrentJobCache();
    if (!c || !outScore || !weightPtr || !plotCoord) {
        return g_origScoreWonder(outScore, buildingId, weightPtr, turns, maxTurns,
                                 playerPtr, cityPtr, plotCoord, hypos);
    }

    if (!IsSentinelHypo(hypos)) {
        ++c->cntScoreWonder.bypass;
        return g_origScoreWonder(outScore, buildingId, weightPtr, turns, maxTurns,
                                 playerPtr, cityPtr, plotCoord, hypos);
    }

    const ScoreWonderKey key{
        reinterpret_cast<uintptr_t>(playerPtr),
        reinterpret_cast<uintptr_t>(cityPtr),
        buildingId,
        *weightPtr,
        turns,
        maxTurns,
        plotCoord[0],
        plotCoord[1]
    };
    const uint64_t h = key.Hash();
    int32_t cached = 0;
    if (c->scoreWonder.Find(c->gen, key, h, &cached)) {
        ++c->cntScoreWonder.hits;
        if (ConsumeVerifyBudget()) {
            int32_t actualScore = 0;
            g_origScoreWonder(&actualScore, buildingId, weightPtr, turns, maxTurns,
                              playerPtr, cityPtr, plotCoord, hypos);
            if (actualScore != cached) {
                ++c->cntScoreWonder.mismatches;
                *outScore = actualScore;
                return outScore;
            }
        }
        *outScore = cached;
        return outScore;
    }

    ++c->cntScoreWonder.misses;
    int32_t* ret = g_origScoreWonder(outScore, buildingId, weightPtr, turns, maxTurns,
                                     playerPtr, cityPtr, plotCoord, hypos);
    c->scoreWonder.Insert(c->gen, key, h, *outScore);
    return ret;
}

static int32_t* __fastcall Detour_CityGetYield(void* cityPtr, int32_t* outYield,
                                               int32_t yieldType, int32_t arg4) {
    JobCache* c = CurrentJobCache();
    if (!c || !outYield) {
        return g_origCityGetYield(cityPtr, outYield, yieldType, arg4);
    }

    const CityGetYieldKey key{ reinterpret_cast<uintptr_t>(cityPtr), yieldType, arg4 };
    const uint64_t h = key.Hash();
    int32_t cached = 0;
    if (c->cityGetYield.Find(c->gen, key, h, &cached)) {
        ++c->cntCityGetYield.hits;
        if (ConsumeVerifyBudget()) {
            int32_t actual = 0;
            g_origCityGetYield(cityPtr, &actual, yieldType, arg4);
            if (actual != cached) {
                ++c->cntCityGetYield.mismatches;
                *outYield = actual;
                return outYield;
            }
        }
        *outYield = cached;
        return outYield;
    }

    ++c->cntCityGetYield.misses;
    int32_t* ret = g_origCityGetYield(cityPtr, outYield, yieldType, arg4);
    c->cityGetYield.Insert(c->gen, key, h, *outYield);
    return ret;
}

static int32_t __fastcall Detour_PlotGetYield(void* plotPtr, int32_t yieldType,
                                              int32_t playerId, uint8_t bFlag) {
    if (__builtin_expect(!plotPtr, 0)) {
        return g_origPlotGetYield(plotPtr, yieldType, playerId, bFlag);
    }

    // Fast path 1: AI::RegionEvaluator::Execute (37x overlapping radius-3 tile scans!)
    RegionPlotCache* rc = CurrentRegionCache();
    if (rc) {
        const uint32_t packed =
            (static_cast<uint32_t>(yieldType) & 0xFFu) |
            ((static_cast<uint32_t>(playerId + 1) & 0xFFFFu) << 8) |
            ((bFlag != 0 ? 1u : 0u) << 24);
        const PlotGetYieldKey key{ reinterpret_cast<uintptr_t>(plotPtr), packed };
        const uint64_t h = key.Hash();
        int32_t cached = 0;
        if (rc->plotGetYield.Find(rc->gen, key, h, &cached)) {
            ++rc->cntPlotGetYield.hits;
            if (ConsumeVerifyBudget()) {
                const int32_t actual = g_origPlotGetYield(plotPtr, yieldType, playerId, bFlag);
                if (actual != cached) {
                    ++rc->cntPlotGetYield.mismatches;
                    return actual;
                }
            }
            return cached;
        }
        ++rc->cntPlotGetYield.misses;
        const int32_t res = g_origPlotGetYield(plotPtr, yieldType, playerId, bFlag);
        rc->plotGetYield.Insert(rc->gen, key, h, res);
        return res;
    }

    // Fast path 2: AI::CityEvaluationJob::Execute
    JobCache* c = CurrentJobCache();
    if (c) {
        const uint32_t packed =
            (static_cast<uint32_t>(yieldType) & 0xFFu) |
            ((static_cast<uint32_t>(playerId + 1) & 0xFFFFu) << 8) |
            ((bFlag != 0 ? 1u : 0u) << 24);
        const PlotGetYieldKey key{ reinterpret_cast<uintptr_t>(plotPtr), packed };
        const uint64_t h = key.Hash();
        int32_t cached = 0;
        if (c->plotGetYield.Find(c->gen, key, h, &cached)) {
            ++c->cntPlotGetYield.hits;
            if (ConsumeVerifyBudget()) {
                const int32_t actual = g_origPlotGetYield(plotPtr, yieldType, playerId, bFlag);
                if (actual != cached) {
                    ++c->cntPlotGetYield.mismatches;
                    return actual;
                }
            }
            return cached;
        }
        ++c->cntPlotGetYield.misses;
        const int32_t res = g_origPlotGetYield(plotPtr, yieldType, playerId, bFlag);
        c->plotGetYield.Insert(c->gen, key, h, res);
        return res;
    }

    return g_origPlotGetYield(plotPtr, yieldType, playerId, bFlag);
}

static uint8_t __fastcall Detour_HasDistrict(void* cityDistPtr, int32_t districtId,
                                             uint8_t bMustBeComplete, uint8_t bIncludeRepl) {
    JobCache* c = CurrentJobCache();
    if (__builtin_expect(!c || !cityDistPtr, 1)) {
        return g_origHasDistrict(cityDistPtr, districtId, bMustBeComplete, bIncludeRepl);
    }

    const uint8_t flags = static_cast<uint8_t>(
        (bMustBeComplete != 0 ? 1u : 0u) |
        (bIncludeRepl != 0 ? 2u : 0u));
    const HasDistrictKey key{ reinterpret_cast<uintptr_t>(cityDistPtr), districtId, flags };
    const uint64_t h = key.Hash();
    uint8_t cached = 0;
    if (c->hasDistrict.Find(c->gen, key, h, &cached)) {
        ++c->cntHasDistrict.hits;
        if (ConsumeVerifyBudget()) {
            const uint8_t actual = g_origHasDistrict(cityDistPtr, districtId, bMustBeComplete, bIncludeRepl);
            if ((actual != 0) != (cached != 0)) {
                ++c->cntHasDistrict.mismatches;
                return actual;
            }
        }
        return cached;
    }

    ++c->cntHasDistrict.misses;
    const uint8_t res = g_origHasDistrict(cityDistPtr, districtId, bMustBeComplete, bIncludeRepl);
    c->hasDistrict.Insert(c->gen, key, h, res);
    return res;
}

static int32_t __fastcall Detour_GetNumDistrictsOfType(void* cityDistPtr, int32_t districtId,
                                                       uint8_t bMustBeComplete, uint8_t bIncludeRepl) {
    JobCache* c = CurrentJobCache();
    if (__builtin_expect(!c || !cityDistPtr, 1)) {
        return g_origGetNumDistType(cityDistPtr, districtId, bMustBeComplete, bIncludeRepl);
    }

    const uint8_t flags = static_cast<uint8_t>(
        (bMustBeComplete != 0 ? 1u : 0u) |
        (bIncludeRepl != 0 ? 2u : 0u));
    const HasDistrictKey key{ reinterpret_cast<uintptr_t>(cityDistPtr), districtId, flags };
    const uint64_t h = key.Hash();
    int32_t cached = 0;
    if (c->numDistricts.Find(c->gen, key, h, &cached)) {
        ++c->cntNumDistricts.hits;
        if (ConsumeVerifyBudget()) {
            const int32_t actual = g_origGetNumDistType(cityDistPtr, districtId, bMustBeComplete, bIncludeRepl);
            if (actual != cached) {
                ++c->cntNumDistricts.mismatches;
                return actual;
            }
        }
        return cached;
    }

    ++c->cntNumDistricts.misses;
    const int32_t res = g_origGetNumDistType(cityDistPtr, districtId, bMustBeComplete, bIncludeRepl);
    c->numDistricts.Insert(c->gen, key, h, res);
    return res;
}

static int32_t* __fastcall Detour_YieldBonus(void* grandStrat, int32_t* outVal, int32_t yieldType) {
    if (__builtin_expect(!grandStrat || !outVal, 0)) {
        return g_origYieldBonus(grandStrat, outVal, yieldType);
    }
    const uintptr_t gs = reinterpret_cast<uintptr_t>(grandStrat);

    if (JobCache* c = CurrentJobCache()) {
        int32_t cached = 0;
        if (__builtin_expect(c->yieldBonus.Find(gs, yieldType, &cached), 1)) {
            ++c->cntYieldBonus.hits;
            if (ConsumeVerifyBudget()) {
                int32_t actual = 0;
                g_origYieldBonus(grandStrat, &actual, yieldType);
                if (actual != cached) {
                    ++c->cntYieldBonus.mismatches;
                    *outVal = actual;
                    return outVal;
                }
            }
            *outVal = cached;
            return outVal;
        }
        ++c->cntYieldBonus.misses;
        int32_t* ret = g_origYieldBonus(grandStrat, outVal, yieldType);
        c->yieldBonus.Insert(gs, yieldType, *outVal);
        return ret;
    }

    if (RegionPlotCache* rc = CurrentRegionCache()) {
        int32_t cached = 0;
        if (__builtin_expect(rc->yieldBonus.Find(gs, yieldType, &cached), 1)) {
            ++rc->cntYieldBonus.hits;
            if (ConsumeVerifyBudget()) {
                int32_t actual = 0;
                g_origYieldBonus(grandStrat, &actual, yieldType);
                if (actual != cached) {
                    ++rc->cntYieldBonus.mismatches;
                    *outVal = actual;
                    return outVal;
                }
            }
            *outVal = cached;
            return outVal;
        }
        ++rc->cntYieldBonus.misses;
        int32_t* ret = g_origYieldBonus(grandStrat, outVal, yieldType);
        rc->yieldBonus.Insert(gs, yieldType, *outVal);
        return ret;
    }

    return g_origYieldBonus(grandStrat, outVal, yieldType);
}

static int32_t __fastcall Detour_GetDistrictProductionCost(void* buildQueue, int32_t districtType,
                                                           int32_t featureType, int32_t resourceType) {
    JobCache* c = CurrentJobCache();
    if (__builtin_expect(!c || !buildQueue, 1)) {
        return g_origGetDistProdCost(buildQueue, districtType, featureType, resourceType);
    }

    const DistProdCostKey key{
        reinterpret_cast<uintptr_t>(buildQueue), districtType, featureType, resourceType
    };
    const uint64_t h = key.Hash();
    int32_t cached = 0;
    if (c->distProdCost.Find(c->gen, key, h, &cached)) {
        ++c->cntDistProdCost.hits;
        if (ConsumeVerifyBudget()) {
            const int32_t actual = g_origGetDistProdCost(buildQueue, districtType, featureType, resourceType);
            if (actual != cached) {
                ++c->cntDistProdCost.mismatches;
                return actual;
            }
        }
        return cached;
    }

    ++c->cntDistProdCost.misses;
    const int32_t res = g_origGetDistProdCost(buildQueue, districtType, featureType, resourceType);
    c->distProdCost.Insert(c->gen, key, h, res);
    return res;
}

static int32_t __fastcall Detour_GetHousing(void* cityGrowth) {
    JobCache* c = CurrentJobCache();
    if (__builtin_expect(!c || !cityGrowth, 1)) {
        return g_origGetHousing(cityGrowth);
    }

    const uintptr_t key = reinterpret_cast<uintptr_t>(cityGrowth);
    const uint64_t h = ((key >> 4) * 0xBF58476D1CE4E5B9ULL) >> 24;
    int32_t cached = 0;
    if (c->cityHousing.Find(c->gen, key, h, &cached)) {
        ++c->cntCityHousing.hits;
        if (ConsumeVerifyBudget()) {
            const int32_t actual = g_origGetHousing(cityGrowth);
            if (actual != cached) {
                ++c->cntCityHousing.mismatches;
                return actual;
            }
        }
        return cached;
    }

    ++c->cntCityHousing.misses;
    const int32_t res = g_origGetHousing(cityGrowth);
    c->cityHousing.Insert(c->gen, key, h, res);
    return res;
}

static void EnsureCityCentersBuilt(RegionPlotCache* rc, const void* map) noexcept {
    if (rc->cityCentersBuilt) return;
    rc->cityCentersBuilt = true;
    rc->cityCenterCount = 0;
    rc->cityCentersOverflow = false;

    const auto* mb = static_cast<const uint8_t*>(map);
    const int32_t plotCount = *reinterpret_cast<const int32_t*>(mb + kOffMapPlotCount);
    const uint8_t* plots = *reinterpret_cast<const uint8_t* const*>(mb + kOffMapPlots);
    if (!plots || plotCount <= 0) return;

    for (int32_t i = 0; i < plotCount; ++i) {
        const uint8_t* p = plots + static_cast<size_t>(i) * kPlotStride;
        const uint16_t attrHandle = *reinterpret_cast<const uint16_t*>(p + kOffPlotAttrHandle);
        if (attrHandle == 0) continue;
        const int32_t pt[2] = {
            static_cast<int32_t>(*reinterpret_cast<const int16_t*>(p + civ6_xp2_abi::plot::kX)),
            static_cast<int32_t>(*reinterpret_cast<const int16_t*>(p + civ6_xp2_abi::plot::kY))
        };
        if (g_getCityAt(pt) != nullptr) {
            if (rc->cityCenterCount >= RegionPlotCache::kMaxCityCenters) {
                rc->cityCentersOverflow = true;
                return;
            }
            rc->cityCenters[rc->cityCenterCount++] = CityCenterEntry{
                pt[0], pt[1], const_cast<uint8_t*>(p)
            };
        }
    }
}

static void __fastcall Detour_IterateNeighbors(void* map, const int32_t* coord,
                                               int32_t radius, void* stdFunc) {
    RegionPlotCache* rc = CurrentRegionCache();
    if (!rc || !map || !coord || !stdFunc || radius < 0) {
        g_origIterateNeighbors(map, coord, radius, stdFunc);
        return;
    }

    // Intercept ONLY CulturalIdentity::GetLoyaltyPerTurnFromIdentityPressureRatio's
    // radius-9 neighbor scan when outContributors == nullptr (pure commutative integer sum!).
    auto* sf = static_cast<uint8_t*>(stdFunc);
    void* impl = *reinterpret_cast<void* const*>(sf + 0x38);
    if (!impl || *reinterpret_cast<const void* const*>(impl) != g_loyaltyVtable) {
        g_origIterateNeighbors(map, coord, radius, stdFunc);
        return;
    }

    auto* lambdaCtx = static_cast<uint8_t*>(impl) + 0x08;
    void* outContributors = *reinterpret_cast<void* const*>(lambdaCtx + 0x20);
    if (outContributors != nullptr) {
        ++rc->cntLoyaltyFast.bypass;
        g_origIterateNeighbors(map, coord, radius, stdFunc);
        return;
    }

    EnsureCityCentersBuilt(rc, map);
    if (rc->cityCentersOverflow) {
        ++rc->cntLoyaltyFast.bypass;
        g_origIterateNeighbors(map, coord, radius, stdFunc);
        return;
    }

    ++rc->cntLoyaltyFast.hits;
    const int32_t cx = coord[0];
    const int32_t cy = coord[1];

    // 1. Always visit center plot (handles hypothetical newly-settled city or city at center).
    void* centerPlot = g_getPlotByCoord(map, coord);
    if (centerPlot) {
        g_loyaltyLambda(lambdaCtx, centerPlot);
    }

    // 2. Visit only living city centers within hex distance <= radius (~2 cities vs 271 tiles!).
    const uint32_t nCities = rc->cityCenterCount;
    for (uint32_t i = 0; i < nCities; ++i) {
        const CityCenterEntry& e = rc->cityCenters[i];
        if (e.x == cx && e.y == cy) continue;
        if (g_getPlotDistance(map, cx, cy, e.x, e.y) <= radius) {
            g_loyaltyLambda(lambdaCtx, e.plotPtr);
        }
    }

    if (ConsumeVerifyBudget()) {
        int32_t* pFriendly = *reinterpret_cast<int32_t* const*>(lambdaCtx + 0x10);
        int32_t* pForeign  = *reinterpret_cast<int32_t* const*>(lambdaCtx + 0x18);
        const int32_t fastF = *pFriendly;
        const int32_t fastO = *pForeign;
        *pFriendly = 0;
        *pForeign = 0;
        g_origIterateNeighbors(map, coord, radius, stdFunc);
        if (*pFriendly != fastF || *pForeign != fastO) {
            ++rc->cntLoyaltyFast.mismatches;
        }
        return;
    }

    // 3. Destroy std::function exactly as vanilla Map::IInstance::IterateNeighbors (0x04f7ec..0x04f801).
    auto* vtbl = *reinterpret_cast<void* const* const*>(impl);
    auto fnDel = reinterpret_cast<FnStdFuncDelete>(vtbl[4]);  // +0x20
    fnDel(impl, (impl != stdFunc) ? 1u : 0u);
    *reinterpret_cast<void**>(sf + 0x38) = nullptr;
}

static void __fastcall Detour_IterateNeighbors2(void* map, void* plot,
                                                int32_t radius, void* stdFunc) {
    RegionPlotCache* rc = CurrentRegionCache();
    if (__builtin_expect(!rc || !map || !plot || !stdFunc || radius <= 0 || !g_gameParamsGlobal, 1)) {
        g_origIterateNeighbors2(map, plot, radius, stdFunc);
        return;
    }

    // Intercept ONLY AI::CityPlanner::EvaluateSettleLocation's radius-5 neighbor scan
    // (lambda 0x4b0110, vtable 0xa073c0). For dist > maxCityPlotRange (3), the lambda ONLY
    // computes min(out->+0x74, dist) over foreign city centers (commutative!), so visiting
    // radius maxPlotRange (37 tiles) + cached cityCenters in (maxPlotRange, radius] skips 59%
    // of all tiles while remaining 100% bit-exact!
    auto* sf = static_cast<uint8_t*>(stdFunc);
    void* impl = *reinterpret_cast<void* const*>(sf + 0x38);
    if (!impl || *reinterpret_cast<const void* const*>(impl) != g_settleVtable) {
        g_origIterateNeighbors2(map, plot, radius, stdFunc);
        return;
    }

    const uint8_t* gp = *g_gameParamsGlobal;
    const int32_t maxPlotRange = gp ? *reinterpret_cast<const int32_t*>(gp + 0x12c) : radius;
    if (radius <= maxPlotRange || maxPlotRange < 0) {
        g_origIterateNeighbors2(map, plot, radius, stdFunc);
        return;
    }

    EnsureCityCentersBuilt(rc, map);
    if (rc->cityCentersOverflow) {
        ++rc->cntSettleScanFast.bypass;
        g_origIterateNeighbors2(map, plot, radius, stdFunc);
        return;
    }

    ++rc->cntSettleScanFast.hits;
    auto* lambdaCtx = static_cast<uint8_t*>(impl) + 0x08;
    auto* outStruct = *reinterpret_cast<uint8_t* const*>(lambdaCtx + 0x08);
    int32_t* pMinDist = outStruct ? reinterpret_cast<int32_t*>(outStruct + 0x74) : nullptr;
    const int32_t savedMinDist = pMinDist ? *pMinDist : 0;

    const int32_t cx = static_cast<int32_t>(*reinterpret_cast<const int16_t*>(static_cast<const uint8_t*>(plot) + civ6_xp2_abi::plot::kX));
    const int32_t cy = static_cast<int32_t>(*reinterpret_cast<const int16_t*>(static_cast<const uint8_t*>(plot) + civ6_xp2_abi::plot::kY));
    for (uint32_t i = 0; i < rc->cityCenterCount; ++i) {
        const CityCenterEntry& cc = rc->cityCenters[i];
        const int32_t d = g_getPlotDistance(map, cx, cy, cc.x, cc.y);
        if (d > maxPlotRange && d <= radius) {
            g_settleLambda(lambdaCtx, cc.plotPtr);
        }
    }

    if (pMinDist && ConsumeVerifyBudget()) {
        const int32_t outerMin = *pMinDist;
        *pMinDist = savedMinDist;
        g_origIterateNeighbors2(map, plot, radius, stdFunc);
        const int32_t actualFinal = *pMinDist;
        if (outerMin < actualFinal || (actualFinal > maxPlotRange && outerMin != actualFinal)) {
            ++rc->cntSettleScanFast.mismatches;
        }
        return;
    }

    // Visit inner radius [0..maxPlotRange] normally (which also handles stdFunc destruction).
    g_origIterateNeighbors2(map, plot, maxPlotRange, stdFunc);
}

class CityEvalCacheModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "Lock-free per-job memoization for CityEvaluationJob & RegionEvaluator (8 pure queries)";
    }
    ModuleDomain Domain() const override { return ModuleDomain::GameCore; }
    int Priority() const override { return 35; }  // Runs before opt-in Profiler (Priority 95).

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgEnable = cfg.GetBool(kMod, "Enable", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_cfgVerify = cfg.GetInt(kMod, "Verify", 0, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        if (g_cfgVerify < 0) g_cfgVerify = 0;
        g_verifyRemaining.store(g_cfgVerify, std::memory_order_relaxed);
    }

    bool IsEnabled() const override { return g_cfgEnable; }

    bool VerifyTargets(const ModuleContext& ctx, std::string& failReason) override {
        if (!ctx.image.isGameCoreXP2) {
            failReason = "not GameCore_XP2";
            return false;
        }
        std::string f;
        bool ok = true;
        ok &= VerifyPrologue(ctx.image, kP_CE_CityEvalJobExec, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_RegionEvalExec, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_GrandStratOffTurn, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_ImprovCanBuild, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_CanHaveDistrict, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_GetAdjYield, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_ScoreItem, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_ScoreImprovYield, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_ScoreWonder, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_CityGetYield, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_PlotGetYield, &f);
        ok &= VerifyPrologue(ctx.image, kP_RT_HasDistrict, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_GetNumDistType, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_YieldBonus, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_GetDistProdCost, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_GetHousing, &f);
        ok &= VerifyPrologue(ctx.image, kP_CI_IterateNeighbors2, &f);
        ok &= VerifyPrologue(ctx.image, kP_CI_SettleEvalLambda, &f);
        ok &= VerifySite(ctx.image, "CI_SettleVtableLea", &f);
        ok &= VerifySite(ctx.image, "CI_SettleMaxRange", &f);
        ok &= VerifyPrologue(ctx.image, kP_CI_LoyaltyLambda, &f);
        ok &= VerifyPrologue(ctx.image, kP_CI_IterateNeighbors, &f);
        ok &= VerifyPrologue(ctx.image, kP_CI_GetPlotDistance, &f);
        ok &= VerifyPrologue(ctx.image, kP_CI_GetCityAt, &f);
        ok &= VerifyPrologue(ctx.image, kP_CI_GetPlotByCoord, &f);
        ok &= VerifySite(ctx.image, "CI_LoyaltyVtableLea", &f);
        ok &= VerifyRel(ctx.image, "CI_LoyaltyVtableTarget", &f);
        if (!ok) {
            failReason = "CityEvalCache:" + f;
        }
        return ok;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        g_tlsIndex = TlsAlloc();
        g_regionTlsIndex = TlsAlloc();
        if (g_tlsIndex == TLS_OUT_OF_INDEXES || g_regionTlsIndex == TLS_OUT_OF_INDEXES) {
            if (g_tlsIndex != TLS_OUT_OF_INDEXES) { TlsFree(g_tlsIndex); g_tlsIndex = TLS_OUT_OF_INDEXES; }
            if (g_regionTlsIndex != TLS_OUT_OF_INDEXES) { TlsFree(g_regionTlsIndex); g_regionTlsIndex = TLS_OUT_OF_INDEXES; }
            detail = "TlsAlloc failed";
            return ModuleStatus::Yielded;
        }

        std::string reason;
        bool okJob = ctx.mux->InstallExclusive(
            ctx.image.MutPtr(kPrologues[kP_CE_CityEvalJobExec].rva),
            reinterpret_cast<void*>(&Detour_CityEvaluationJobExecute),
            reinterpret_cast<void**>(&g_origCityEvalJob), kMod, &reason);
        if (!okJob) {
            TlsFree(g_tlsIndex); g_tlsIndex = TLS_OUT_OF_INDEXES;
            TlsFree(g_regionTlsIndex); g_regionTlsIndex = TLS_OUT_OF_INDEXES;
            detail = "scope hook failed: " + reason;
            return ModuleStatus::Yielded;
        }

        ctx.mux->InstallExclusive(
            ctx.image.MutPtr(kPrologues[kP_CE_RegionEvalExec].rva),
            reinterpret_cast<void*>(&Detour_RegionEvaluatorExecute),
            reinterpret_cast<void**>(&g_origRegionEval), kMod, &reason);
        ctx.mux->InstallExclusive(
            ctx.image.MutPtr(kPrologues[kP_CE_GrandStratOffTurn].rva),
            reinterpret_cast<void*>(&Detour_GrandStrategicDoOffTurn),
            reinterpret_cast<void**>(&g_origGrandStratOffTurn), kMod, &reason);

        int hooked = 0;
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CE_ImprovCanBuild].rva),
                reinterpret_cast<void*>(&Detour_ImprovCanBuild),
                reinterpret_cast<void**>(&g_origImprovCanBuild), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CE_CanHaveDistrict].rva),
                reinterpret_cast<void*>(&Detour_CanHaveDistrict),
                reinterpret_cast<void**>(&g_origCanHaveDistrict), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CE_GetAdjYield].rva),
                reinterpret_cast<void*>(&Detour_GetDistrictAdjacencyYield),
                reinterpret_cast<void**>(&g_origGetAdjYield), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CE_ScoreItem].rva),
                reinterpret_cast<void*>(&Detour_ScoreItem),
                reinterpret_cast<void**>(&g_origScoreItem), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CE_ScoreImprovYield].rva),
                reinterpret_cast<void*>(&Detour_ScoreImprovYield),
                reinterpret_cast<void**>(&g_origScoreImprovYield), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CE_ScoreWonder].rva),
                reinterpret_cast<void*>(&Detour_ScoreWonder),
                reinterpret_cast<void**>(&g_origScoreWonder), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CE_CityGetYield].rva),
                reinterpret_cast<void*>(&Detour_CityGetYield),
                reinterpret_cast<void**>(&g_origCityGetYield), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CE_PlotGetYield].rva),
                reinterpret_cast<void*>(&Detour_PlotGetYield),
                reinterpret_cast<void**>(&g_origPlotGetYield), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_RT_HasDistrict].rva),
                reinterpret_cast<void*>(&Detour_HasDistrict),
                reinterpret_cast<void**>(&g_origHasDistrict), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CE_GetNumDistType].rva),
                reinterpret_cast<void*>(&Detour_GetNumDistrictsOfType),
                reinterpret_cast<void**>(&g_origGetNumDistType), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CE_YieldBonus].rva),
                reinterpret_cast<void*>(&Detour_YieldBonus),
                reinterpret_cast<void**>(&g_origYieldBonus), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CE_GetDistProdCost].rva),
                reinterpret_cast<void*>(&Detour_GetDistrictProductionCost),
                reinterpret_cast<void**>(&g_origGetDistProdCost), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CE_GetHousing].rva),
                reinterpret_cast<void*>(&Detour_GetHousing),
                reinterpret_cast<void**>(&g_origGetHousing), kMod, &reason)) {
            ++hooked;
        }

        g_loyaltyLambda    = reinterpret_cast<FnLoyaltyLambda>(ctx.image.MutPtr(kPrologues[kP_CI_LoyaltyLambda].rva));
        g_settleLambda     = reinterpret_cast<FnSettleLambda>(ctx.image.MutPtr(kPrologues[kP_CI_SettleEvalLambda].rva));
        g_getPlotDistance  = reinterpret_cast<FnGetPlotDistance>(ctx.image.MutPtr(kPrologues[kP_CI_GetPlotDistance].rva));
        g_getCityAt        = reinterpret_cast<FnGetCityAt>(ctx.image.MutPtr(kPrologues[kP_CI_GetCityAt].rva));
        g_getPlotByCoord   = reinterpret_cast<FnGetPlotByCoord>(ctx.image.MutPtr(kPrologues[kP_CI_GetPlotByCoord].rva));
        g_loyaltyVtable    = ctx.image.Ptr(0x9c90b8, 8);
        g_settleVtable     = ctx.image.Ptr(0xa073c0, 8);
        g_gameParamsGlobal = reinterpret_cast<const uint8_t* const*>(ctx.image.Ptr(civ6_xp2_abi::rva::kGlobalParamsPtr, 8));
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CI_IterateNeighbors].rva),
                reinterpret_cast<void*>(&Detour_IterateNeighbors),
                reinterpret_cast<void**>(&g_origIterateNeighbors), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CI_IterateNeighbors2].rva),
                reinterpret_cast<void*>(&Detour_IterateNeighbors2),
                reinterpret_cast<void**>(&g_origIterateNeighbors2), kMod, &reason)) {
            ++hooked;
        }

        if (hooked == 0) {
            TlsFree(g_tlsIndex); g_tlsIndex = TLS_OUT_OF_INDEXES;
            TlsFree(g_regionTlsIndex); g_regionTlsIndex = TLS_OUT_OF_INDEXES;
            detail = "no cache hooks installed: " + reason;
            return ModuleStatus::Yielded;
        }

        g_useFastTebTls = VerifyFastTebTls(g_tlsIndex);
        g_useFastRegionTebTls = VerifyFastTebTls(g_regionTlsIndex);
        g_activeCityEvalJobs.store(0, std::memory_order_relaxed);
        g_activeRegionJobs.store(0, std::memory_order_relaxed);
        g_active.store(true, std::memory_order_release);

        char buf[96];
        snprintf(buf, sizeof buf, "active (%d/15 caches, Verify=%d)", hooked, g_cfgVerify);
        detail = buf;
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        g_active.store(false, std::memory_order_release);
        if (g_tlsIndex != TLS_OUT_OF_INDEXES) {
            TlsFree(g_tlsIndex);
            g_tlsIndex = TLS_OUT_OF_INDEXES;
        }
        if (g_regionTlsIndex != TLS_OUT_OF_INDEXES) {
            TlsFree(g_regionTlsIndex);
            g_regionTlsIndex = TLS_OUT_OF_INDEXES;
        }

        if (!g_log) return;
        const uint64_t jobs = g_stats.jobs.load(std::memory_order_relaxed);
        const uint64_t rjobs = g_stats.regionJobs.load(std::memory_order_relaxed);
        if (jobs == 0 && rjobs == 0) return;

        auto logOne = [](const char* label, const CacheCounter& c) {
            const uint64_t h = c.hits.load(std::memory_order_relaxed);
            const uint64_t m = c.misses.load(std::memory_order_relaxed);
            const uint64_t b = c.bypass.load(std::memory_order_relaxed);
            const uint64_t mm = c.mismatches.load(std::memory_order_relaxed);
            const uint64_t tot = h + m;
            const double pct = tot > 0 ? (100.0 * static_cast<double>(h) / static_cast<double>(tot)) : 0.0;
            g_log->ModuleFileLine(kMod,
                "  %-18s hits=%llu misses=%llu (%.1f%% hit) bypass=%llu mismatch=%llu",
                label,
                static_cast<unsigned long long>(h),
                static_cast<unsigned long long>(m),
                pct,
                static_cast<unsigned long long>(b),
                static_cast<unsigned long long>(mm));
        };

        g_log->ModuleSay(kMod, "summary: cityJobs=%llu regionJobs=%llu poolExhausted=%llu",
            static_cast<unsigned long long>(jobs),
            static_cast<unsigned long long>(rjobs),
            static_cast<unsigned long long>(g_stats.poolExhausted.load(std::memory_order_relaxed)));
        logOne("ImprovCanBuild",   g_stats.improvCanBuild);
        logOne("CanHaveDistrict",  g_stats.canHaveDistrict);
        logOne("GetAdjYield",      g_stats.adjYield);
        logOne("ScoreItem",        g_stats.scoreItem);
        logOne("ScoreImprovYield", g_stats.scoreImprovYield);
        logOne("ScoreWonder",      g_stats.scoreWonder);
        logOne("CityGetYield",     g_stats.cityGetYield);
        logOne("PlotGetYield",     g_stats.plotGetYield);
        logOne("HasDistrict",      g_stats.hasDistrict);
        logOne("NumDistricts",     g_stats.numDistricts);
        logOne("LoyaltyFast",      g_stats.loyaltyFast);
        logOne("SettleScanFast",   g_stats.settleScanFast);
        logOne("YieldBonus",       g_stats.yieldBonus);
        logOne("DistProdCost",     g_stats.distProdCost);
        logOne("CityHousing",      g_stats.cityHousing);
    }

    void OnProcessExit() noexcept override {
        g_active.store(false, std::memory_order_relaxed);
    }
};

REGISTER_GAMECORE_PERF_MODULE(CityEvalCacheModule);

}  // namespace
}  // namespace civ6perf::city_eval_cache
