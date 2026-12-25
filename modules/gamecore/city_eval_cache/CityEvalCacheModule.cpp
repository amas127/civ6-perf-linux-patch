// CityEvalCacheModule - Per-job lock-free memoization for AI::CityEvaluationJob::Execute
// in GameCore_XP2_FinalRelease.dll.
//
// Strictly behavior-preserving (AffectsSavedGames=0):
//   - AI::CityEvaluationJob::Execute (0x3e2300) evaluates 37 plots of a single city on a
//     worker thread against immutable turn state.
//   - Inside that 37-plot loop, GameCore redundantly recomputes:
//       1) PlayerCanBuildImprovement (0x259fd0): plot-independent (37x per city -> 97% hits)
//       2) CanHaveDistrict           (0x25a340): O(D^2) inside ScoreDistrictHelper (90%+ hits)
//       3) GetDistrictAdjacencyYield (0x25f870): repeated for every candidate D1 (90%+ hits)
//       4) ScoreItem                 (0x531270): plot-independent district unlocks (95%+ hits)
//       5) ScoreImprovYield          (0x530670): sentinel-hypo BEFORE neighbor scores (90%+ hits)
//       6) ScoreWonder               (0x52b8e0): sentinel-hypo BEFORE neighbor scores (95%+ hits)
//       7) CanBuildBuilding          (0x0f86d0): plot-independent building eligibility (97% hits)
//       8) ScoreBuilding             (0x533170): plot-independent building score (97% hits)
//       9) ScoreDistrictBase         (0x52a030): plot-independent base district score (97% hits)
//      10) CanBuildDistrict          (0x0f61c0): plot-independent district eligibility + POD out (97% hits)
//   - Every cache is strictly scoped to a single CityEvaluationJob::Execute call via Win32
//     explicit TLS + a lock-free 32-slot static POD pool (zero .tls section, zero atexit
//     destructors, zero heap allocations, zero cross-job staleness).

#ifndef CIV6_PLUGIN_GAMECORE
#define CIV6_PLUGIN_GAMECORE
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "../GameCoreTargets.h"
#include "CityEvalCacheCore.h"

#include <windows.h>
#include <atomic>
#include <cstdio>
#include <string>

namespace civ6perf::city_eval_cache {

namespace {

using namespace civ6perf::gamecore;

typedef void(__fastcall* FnCityEvalJobExecute)(void* job, uint32_t arg2);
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
typedef uint8_t(__fastcall* FnCanBuildBuilding)(void* buildQueue, int32_t buildingId,
                                                uint8_t b1, void* outResults,
                                                int32_t arg5, uint8_t b6, uint8_t b7);
typedef int32_t*(__fastcall* FnScoreBuilding)(int32_t* outScore, int32_t buildingId,
                                              const int32_t* weightPtr, int32_t turns,
                                              int32_t maxTurns, void* playerPtr,
                                              void* cityPtr);
typedef int32_t*(__fastcall* FnScoreDistrictBase)(int32_t* outScore, int32_t districtId,
                                                  const int32_t* weightPtr, int32_t turns,
                                                  int32_t maxTurns, void* playerPtr,
                                                  void* cityPtr, const int32_t* plotCoord);
typedef uint8_t(__fastcall* FnCanBuildDistrict)(void* buildQueue, int32_t districtId,
                                                void* outResults, uint8_t b4,
                                                uint8_t b5, uint8_t b6,
                                                uint8_t b7, uint8_t b8);

static constexpr const char* kMod = "CityEvalCache";

static Logger* g_log = nullptr;
static bool g_cfgEnable = true;
static int g_cfgVerify = 0;

static DWORD g_tlsIndex = TLS_OUT_OF_INDEXES;
static std::atomic<bool> g_active{false};
static std::atomic<int64_t> g_verifyRemaining{0};

static FnCityEvalJobExecute g_origCityEvalJob = nullptr;
static FnImprovCanBuild     g_origImprovCanBuild = nullptr;
static FnCanHaveDistrict    g_origCanHaveDistrict = nullptr;
static FnGetAdjYield        g_origGetAdjYield = nullptr;
static FnScoreItem          g_origScoreItem = nullptr;
static FnScoreImprovYield   g_origScoreImprovYield = nullptr;
static FnScoreWonder        g_origScoreWonder = nullptr;
static FnCanBuildBuilding   g_origCanBuildBuilding = nullptr;
static FnScoreBuilding      g_origScoreBuilding = nullptr;
static FnScoreDistrictBase  g_origScoreDistrictBase = nullptr;
static FnCanBuildDistrict   g_origCanBuildDistrict = nullptr;

// Trivially destructible global pool & counters (zero atexit destructors).
static JobCachePool<32> g_pool{};
static CityEvalStats g_stats{};

inline JobCache* CurrentJobCache() noexcept {
    if (!g_active.load(std::memory_order_acquire)) return nullptr;
    const DWORD idx = g_tlsIndex;
    if (idx == TLS_OUT_OF_INDEXES) return nullptr;
    return static_cast<JobCache*>(TlsGetValue(idx));
}

inline bool ConsumeVerifyBudget() noexcept {
    int64_t rem = g_verifyRemaining.load(std::memory_order_relaxed);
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
    g_origCityEvalJob(job, arg2);
    TlsSetValue(g_tlsIndex, prev);
    g_pool.Release(slot);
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
        g_stats.improvCanBuild.hits.fetch_add(1, std::memory_order_relaxed);
        if (ConsumeVerifyBudget()) {
            const uint8_t actual = g_origImprovCanBuild(improvId, playerId, unitType, checkUnits);
            if ((actual != 0) != (cached != 0)) {
                g_stats.improvCanBuild.mismatches.fetch_add(1, std::memory_order_relaxed);
                return actual;
            }
        }
        return cached;
    }

    g_stats.improvCanBuild.misses.fetch_add(1, std::memory_order_relaxed);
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
        g_stats.canHaveDistrict.hits.fetch_add(1, std::memory_order_relaxed);
        if (ConsumeVerifyBudget()) {
            const uint8_t actual = g_origCanHaveDistrict(mgrPtr, plotPtr, districtId, playerId,
                                                         b1, b2, b3, needRemoveFeature, cityPtr);
            if ((actual != 0) != (cached != 0)) {
                g_stats.canHaveDistrict.mismatches.fetch_add(1, std::memory_order_relaxed);
                return actual;
            }
        }
        return cached;
    }

    g_stats.canHaveDistrict.misses.fetch_add(1, std::memory_order_relaxed);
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
    if (outContributors != nullptr || hk == HypoKind::Active) {
        g_stats.adjYield.bypass.fetch_add(1, std::memory_order_relaxed);
        return g_origGetAdjYield(mgrPtr, playerId, adjChangeDef, yieldType,
                                 plotPtr, hypos, outContributors);
    }

    const GetAdjYieldKey key{
        reinterpret_cast<uintptr_t>(mgrPtr),
        reinterpret_cast<uintptr_t>(adjChangeDef),
        reinterpret_cast<uintptr_t>(plotPtr),
        playerId,
        yieldType,
        static_cast<uint8_t>(hk)
    };
    const uint64_t h = key.Hash();
    int32_t cached = 0;
    if (c->adjYield.Find(c->gen, key, h, &cached)) {
        g_stats.adjYield.hits.fetch_add(1, std::memory_order_relaxed);
        if (ConsumeVerifyBudget()) {
            const int32_t actual = g_origGetAdjYield(mgrPtr, playerId, adjChangeDef, yieldType,
                                                     plotPtr, hypos, outContributors);
            if (actual != cached) {
                g_stats.adjYield.mismatches.fetch_add(1, std::memory_order_relaxed);
                return actual;
            }
        }
        return cached;
    }

    g_stats.adjYield.misses.fetch_add(1, std::memory_order_relaxed);
    const int32_t res = g_origGetAdjYield(mgrPtr, playerId, adjChangeDef, yieldType,
                                          plotPtr, hypos, outContributors);
    c->adjYield.Insert(c->gen, key, h, res);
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
        g_stats.scoreItem.hits.fetch_add(1, std::memory_order_relaxed);
        if (ConsumeVerifyBudget()) {
            int32_t actualScore = 0;
            g_origScoreItem(&actualScore, itemId, weightPtr, turns, maxTurns,
                            playerPtr, cityPtr, modVec);
            if (actualScore != cached) {
                g_stats.scoreItem.mismatches.fetch_add(1, std::memory_order_relaxed);
                *outScore = actualScore;
                return outScore;
            }
        }
        *outScore = cached;
        return outScore;
    }

    g_stats.scoreItem.misses.fetch_add(1, std::memory_order_relaxed);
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

    // Strictly cache ONLY the non-mutating sentinel BEFORE-score call (hypos->size == 1,
    // sentinel entry) where ScoreImprovYield skips both mutation and neighbor recursion.
    if (!IsSentinelHypo(hypos)) {
        g_stats.scoreImprovYield.bypass.fetch_add(1, std::memory_order_relaxed);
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
        g_stats.scoreImprovYield.hits.fetch_add(1, std::memory_order_relaxed);
        if (ConsumeVerifyBudget()) {
            int32_t actualScore = 0;
            g_origScoreImprovYield(&actualScore, improvId, weightPtr, turns, maxTurns,
                                   plotPtr, cityPtr, hypos);
            if (actualScore != cached) {
                g_stats.scoreImprovYield.mismatches.fetch_add(1, std::memory_order_relaxed);
                *outScore = actualScore;
                return outScore;
            }
        }
        *outScore = cached;
        return outScore;
    }

    g_stats.scoreImprovYield.misses.fetch_add(1, std::memory_order_relaxed);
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

    // Strictly cache ONLY the non-mutating sentinel BEFORE-score call (hypos->size == 1).
    if (!IsSentinelHypo(hypos)) {
        g_stats.scoreWonder.bypass.fetch_add(1, std::memory_order_relaxed);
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
        g_stats.scoreWonder.hits.fetch_add(1, std::memory_order_relaxed);
        if (ConsumeVerifyBudget()) {
            int32_t actualScore = 0;
            g_origScoreWonder(&actualScore, buildingId, weightPtr, turns, maxTurns,
                              playerPtr, cityPtr, plotCoord, hypos);
            if (actualScore != cached) {
                g_stats.scoreWonder.mismatches.fetch_add(1, std::memory_order_relaxed);
                *outScore = actualScore;
                return outScore;
            }
        }
        *outScore = cached;
        return outScore;
    }

    g_stats.scoreWonder.misses.fetch_add(1, std::memory_order_relaxed);
    int32_t* ret = g_origScoreWonder(outScore, buildingId, weightPtr, turns, maxTurns,
                                     playerPtr, cityPtr, plotCoord, hypos);
    c->scoreWonder.Insert(c->gen, key, h, *outScore);
    return ret;
}

static uint8_t __fastcall Detour_CanBuildBuilding(void* buildQueue, int32_t buildingId,
                                                  uint8_t b1, void* outResults,
                                                  int32_t arg5, uint8_t b6, uint8_t b7) {
    JobCache* c = CurrentJobCache();
    if (!c) {
        return g_origCanBuildBuilding(buildQueue, buildingId, b1, outResults, arg5, b6, b7);
    }
    if (outResults != nullptr) {
        g_stats.canBuildBuilding.bypass.fetch_add(1, std::memory_order_relaxed);
        return g_origCanBuildBuilding(buildQueue, buildingId, b1, outResults, arg5, b6, b7);
    }

    const uint8_t flags3 = static_cast<uint8_t>(
        ((b1 != 0) ? 1u : 0u) |
        ((b6 != 0) ? 2u : 0u) |
        ((b7 != 0) ? 4u : 0u));
    const CanBuildBuildingKey key{
        reinterpret_cast<uintptr_t>(buildQueue),
        buildingId,
        arg5,
        flags3
    };
    const uint64_t h = key.Hash();
    uint8_t cached = 0;
    if (c->canBuildBuilding.Find(c->gen, key, h, &cached)) {
        g_stats.canBuildBuilding.hits.fetch_add(1, std::memory_order_relaxed);
        if (ConsumeVerifyBudget()) {
            const uint8_t actual = g_origCanBuildBuilding(buildQueue, buildingId, b1, outResults,
                                                          arg5, b6, b7);
            if ((actual != 0) != (cached != 0)) {
                g_stats.canBuildBuilding.mismatches.fetch_add(1, std::memory_order_relaxed);
                return actual;
            }
        }
        return cached;
    }

    g_stats.canBuildBuilding.misses.fetch_add(1, std::memory_order_relaxed);
    const uint8_t res = g_origCanBuildBuilding(buildQueue, buildingId, b1, outResults,
                                               arg5, b6, b7);
    c->canBuildBuilding.Insert(c->gen, key, h, res);
    return res;
}

static int32_t* __fastcall Detour_ScoreBuilding(int32_t* outScore, int32_t buildingId,
                                                const int32_t* weightPtr, int32_t turns,
                                                int32_t maxTurns, void* playerPtr,
                                                void* cityPtr) {
    JobCache* c = CurrentJobCache();
    if (!c || !outScore || !weightPtr) {
        return g_origScoreBuilding(outScore, buildingId, weightPtr, turns, maxTurns,
                                   playerPtr, cityPtr);
    }

    const ScoreBuildingKey key{
        reinterpret_cast<uintptr_t>(playerPtr),
        reinterpret_cast<uintptr_t>(cityPtr),
        buildingId,
        *weightPtr,
        turns,
        maxTurns
    };
    const uint64_t h = key.Hash();
    int32_t cached = 0;
    if (c->scoreBuilding.Find(c->gen, key, h, &cached)) {
        g_stats.scoreBuilding.hits.fetch_add(1, std::memory_order_relaxed);
        if (ConsumeVerifyBudget()) {
            int32_t actualScore = 0;
            g_origScoreBuilding(&actualScore, buildingId, weightPtr, turns, maxTurns,
                                playerPtr, cityPtr);
            if (actualScore != cached) {
                g_stats.scoreBuilding.mismatches.fetch_add(1, std::memory_order_relaxed);
                *outScore = actualScore;
                return outScore;
            }
        }
        *outScore = cached;
        return outScore;
    }

    g_stats.scoreBuilding.misses.fetch_add(1, std::memory_order_relaxed);
    int32_t* ret = g_origScoreBuilding(outScore, buildingId, weightPtr, turns, maxTurns,
                                       playerPtr, cityPtr);
    c->scoreBuilding.Insert(c->gen, key, h, *outScore);
    return ret;
}

static int32_t* __fastcall Detour_ScoreDistrictBase(int32_t* outScore, int32_t districtId,
                                                    const int32_t* weightPtr, int32_t turns,
                                                    int32_t maxTurns, void* playerPtr,
                                                    void* cityPtr, const int32_t* plotCoord) {
    JobCache* c = CurrentJobCache();
    if (!c || !outScore || !weightPtr || !plotCoord) {
        return g_origScoreDistrictBase(outScore, districtId, weightPtr, turns, maxTurns,
                                       playerPtr, cityPtr, plotCoord);
    }

    const ScoreDistrictBaseKey key{
        reinterpret_cast<uintptr_t>(playerPtr),
        reinterpret_cast<uintptr_t>(cityPtr),
        districtId,
        *weightPtr,
        turns,
        maxTurns,
        plotCoord[0],
        plotCoord[1]
    };
    const uint64_t h = key.Hash();
    int32_t cached = 0;
    if (c->scoreDistrictBase.Find(c->gen, key, h, &cached)) {
        g_stats.scoreDistrictBase.hits.fetch_add(1, std::memory_order_relaxed);
        if (ConsumeVerifyBudget()) {
            int32_t actualScore = 0;
            g_origScoreDistrictBase(&actualScore, districtId, weightPtr, turns, maxTurns,
                                    playerPtr, cityPtr, plotCoord);
            if (actualScore != cached) {
                g_stats.scoreDistrictBase.mismatches.fetch_add(1, std::memory_order_relaxed);
                *outScore = actualScore;
                return outScore;
            }
        }
        *outScore = cached;
        return outScore;
    }

    g_stats.scoreDistrictBase.misses.fetch_add(1, std::memory_order_relaxed);
    int32_t* ret = g_origScoreDistrictBase(outScore, districtId, weightPtr, turns, maxTurns,
                                           playerPtr, cityPtr, plotCoord);
    c->scoreDistrictBase.Insert(c->gen, key, h, *outScore);
    return ret;
}

static uint8_t __fastcall Detour_CanBuildDistrict(void* buildQueue, int32_t districtId,
                                                  void* outResults, uint8_t b4,
                                                  uint8_t b5, uint8_t b6,
                                                  uint8_t b7, uint8_t b8) {
    JobCache* c = CurrentJobCache();
    if (!c) {
        return g_origCanBuildDistrict(buildQueue, districtId, outResults, b4, b5, b6, b7, b8);
    }
    if (!outResults) {
        g_stats.canBuildDistrict.bypass.fetch_add(1, std::memory_order_relaxed);
        return g_origCanBuildDistrict(buildQueue, districtId, outResults, b4, b5, b6, b7, b8);
    }

    const uint8_t flags5 = static_cast<uint8_t>(
        ((b4 != 0) ? 1u : 0u) |
        ((b5 != 0) ? 2u : 0u) |
        ((b6 != 0) ? 4u : 0u) |
        ((b7 != 0) ? 8u : 0u) |
        ((b8 != 0) ? 16u : 0u));

    CanBuildDistrictKey key{};
    key.buildQueuePtr = reinterpret_cast<uintptr_t>(buildQueue);
    key.districtId = districtId;
    key.flags5 = flags5;
    std::memcpy(key.inBytes, outResults, kCanBuildDistrictOutBytes);
    key.inHash = HashBytes58(key.inBytes);
    const uint64_t h = key.Hash();

    CanBuildDistrictVal cached{};
    if (c->canBuildDistrict.Find(c->gen, key, h, &cached)) {
        g_stats.canBuildDistrict.hits.fetch_add(1, std::memory_order_relaxed);
        if (ConsumeVerifyBudget()) {
            uint8_t actualOut[kCanBuildDistrictOutBytes];
            std::memcpy(actualOut, key.inBytes, kCanBuildDistrictOutBytes);
            const uint8_t actualRet = g_origCanBuildDistrict(
                buildQueue, districtId, actualOut, b4, b5, b6, b7, b8);
            if ((actualRet != 0) != (cached.ret != 0) ||
                std::memcmp(actualOut, cached.outBytes, kCanBuildDistrictOutBytes) != 0) {
                g_stats.canBuildDistrict.mismatches.fetch_add(1, std::memory_order_relaxed);
                std::memcpy(outResults, actualOut, kCanBuildDistrictOutBytes);
                return actualRet;
            }
        }
        std::memcpy(outResults, cached.outBytes, kCanBuildDistrictOutBytes);
        return cached.ret;
    }

    g_stats.canBuildDistrict.misses.fetch_add(1, std::memory_order_relaxed);
    const uint8_t res = g_origCanBuildDistrict(buildQueue, districtId, outResults,
                                               b4, b5, b6, b7, b8);
    CanBuildDistrictVal val{};
    val.ret = res;
    std::memcpy(val.outBytes, outResults, kCanBuildDistrictOutBytes);
    c->canBuildDistrict.Insert(c->gen, key, h, val);
    return res;
}

class CityEvalCacheModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "Lock-free per-job memoization for AI::CityEvaluationJob::Execute (10 pure queries)";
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
        ok &= VerifyPrologue(ctx.image, kP_CE_ImprovCanBuild, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_CanHaveDistrict, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_GetAdjYield, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_ScoreItem, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_ScoreImprovYield, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_ScoreWonder, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_CanBuildBuilding, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_ScoreBuilding, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_ScoreDistrictBase, &f);
        ok &= VerifyPrologue(ctx.image, kP_CE_CanBuildDistrict, &f);
        if (!ok) {
            failReason = "CityEvalCache:" + f;
        }
        return ok;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        g_tlsIndex = TlsAlloc();
        if (g_tlsIndex == TLS_OUT_OF_INDEXES) {
            detail = "TlsAlloc failed";
            return ModuleStatus::Yielded;
        }

        std::string reason;
        bool okJob = ctx.mux->InstallExclusive(
            ctx.image.MutPtr(kPrologues[kP_CE_CityEvalJobExec].rva),
            reinterpret_cast<void*>(&Detour_CityEvaluationJobExecute),
            reinterpret_cast<void**>(&g_origCityEvalJob), kMod, &reason);
        if (!okJob) {
            TlsFree(g_tlsIndex);
            g_tlsIndex = TLS_OUT_OF_INDEXES;
            detail = "scope hook failed: " + reason;
            return ModuleStatus::Yielded;
        }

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
                ctx.image.MutPtr(kPrologues[kP_CE_CanBuildBuilding].rva),
                reinterpret_cast<void*>(&Detour_CanBuildBuilding),
                reinterpret_cast<void**>(&g_origCanBuildBuilding), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CE_ScoreBuilding].rva),
                reinterpret_cast<void*>(&Detour_ScoreBuilding),
                reinterpret_cast<void**>(&g_origScoreBuilding), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CE_ScoreDistrictBase].rva),
                reinterpret_cast<void*>(&Detour_ScoreDistrictBase),
                reinterpret_cast<void**>(&g_origScoreDistrictBase), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CE_CanBuildDistrict].rva),
                reinterpret_cast<void*>(&Detour_CanBuildDistrict),
                reinterpret_cast<void**>(&g_origCanBuildDistrict), kMod, &reason)) {
            ++hooked;
        }

        if (hooked == 0) {
            TlsFree(g_tlsIndex);
            g_tlsIndex = TLS_OUT_OF_INDEXES;
            detail = "no cache hooks installed: " + reason;
            return ModuleStatus::Yielded;
        }

        g_active.store(true, std::memory_order_release);

        char buf[96];
        snprintf(buf, sizeof buf, "active (%d/10 caches, Verify=%d)", hooked, g_cfgVerify);
        detail = buf;
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        g_active.store(false, std::memory_order_release);
        if (g_tlsIndex != TLS_OUT_OF_INDEXES) {
            TlsFree(g_tlsIndex);
            g_tlsIndex = TLS_OUT_OF_INDEXES;
        }

        if (!g_log) return;
        const uint64_t jobs = g_stats.jobs.load(std::memory_order_relaxed);
        if (jobs == 0) return;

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

        g_log->ModuleSay(kMod, "summary: jobs=%llu poolExhausted=%llu",
            static_cast<unsigned long long>(jobs),
            static_cast<unsigned long long>(g_stats.poolExhausted.load(std::memory_order_relaxed)));
        logOne("ImprovCanBuild",   g_stats.improvCanBuild);
        logOne("CanHaveDistrict",  g_stats.canHaveDistrict);
        logOne("GetAdjYield",      g_stats.adjYield);
        logOne("ScoreItem",        g_stats.scoreItem);
        logOne("ScoreImprovYield", g_stats.scoreImprovYield);
        logOne("ScoreWonder",      g_stats.scoreWonder);
        logOne("CanBuildBuilding", g_stats.canBuildBuilding);
        logOne("ScoreBuilding",    g_stats.scoreBuilding);
        logOne("ScoreDistBase",    g_stats.scoreDistrictBase);
        logOne("CanBuildDistrict", g_stats.canBuildDistrict);
    }
};

REGISTER_GAMECORE_PERF_MODULE(CityEvalCacheModule);

}  // namespace
}  // namespace civ6perf::city_eval_cache
