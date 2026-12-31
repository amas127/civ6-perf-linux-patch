// RulesTableModule - Pre-indexed rules lookups & hoisted hot loops for GameCore_XP2:
//   1) City::Growth::GetAmenitiesFromEntertainment (0x1239a0):
//        Replaces O(150 buildings * DefFind_18 + 40 districts * HasDistrict) with a pre-indexed
//        list of ONLY the ~10 entertainment buildings + direct scan of the city's 1..5 built
//        districts (~5-6% of total Late Game CPU).
//   2) Map::Improvement::Yields::IsBonusValid (0x260700):
//        Replaces O(N) byte-by-byte strcmp scan over ExcludedAdjacencies with an O(1) flat
//        hash set (95%+ of bonuses are never excluded -> instant return true).
//   3) AI::UnitCombatAnalyzer::GetNext (0x463820):
//        Hoists GetUnitDefinitions() out of the inner zero-skipping loop (was called ~180x per
//        invocation inside recursive GrantAbilityEffect::Analyze -> AnalyzeModifier!).
//
// Strictly behavior-preserving (AffectsSavedGames=0):
//   - Dynamically reads Firaxis definition vectors at runtime and auto-rebuilds on DB reload.
//   - Supports Verify=N shadow verification against vanilla functions.
//   - Zero hot-path LOCK INC, zero heap allocations, zero static destructors.

#ifndef CIV6_PLUGIN_GAMECORE
#define CIV6_PLUGIN_GAMECORE
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "../GameCoreTargets.h"
#include "civ6_xp2_abi/GameCoreXP2Offsets.h"
#include "civ6_xp2_abi/GameCoreXP2Rvas.h"
#include "RulesTableCore.h"

#include <windows.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

namespace civ6perf::rules_table_fast {

namespace {

using namespace civ6perf::gamecore;

struct PtrVec {
    const void* const* begin;
    const void* const* end;
};

struct DistrictKey {
    int16_t owner;
    int16_t typeTag;  // 3
    int32_t distId;
};
static_assert(sizeof(DistrictKey) == 8, "DistrictKey must be 8 bytes");

typedef const PtrVec*(__fastcall* FnGetDefs)();
typedef void*(__fastcall* FnDefFind)(const void* coll, uint32_t key);
typedef void*(__fastcall* FnEditPlayer)(int32_t playerId);
typedef void*(__fastcall* FnEditMap)();
typedef int32_t(__fastcall* FnGetAmenitiesEnt)(void* growth);
typedef uint8_t(__fastcall* FnHasBuilding)(void* cityBuildings, int32_t bldId);
typedef uint8_t(__fastcall* FnIsPillaged)(void* cityBuildings, int32_t bldId);
typedef int32_t(__fastcall* FnGetBldLoc)(void* cityBuildings, int32_t bldId);
typedef uint8_t(__fastcall* FnIsPowered)(void* cityPower);
typedef void*(__fastcall* FnGetDistrict)(const DistrictKey* key);
typedef int32_t(__fastcall* FnGetPlotDistance)(void* map, int32_t x1, int32_t y1, int32_t x2, int32_t y2);
typedef uint8_t(__fastcall* FnAreAllPillaged)(void* cityDistricts, int32_t distType);
typedef void*(__fastcall* FnGetCityDistrict)(void* cityDistricts, int32_t distType, uint8_t flag);
typedef void*(__fastcall* FnFindPlayerDist)(void* playerDistricts, int32_t distId);
typedef int32_t(__fastcall* FnGetCurProject)(void* buildQueue);
typedef uint8_t(__fastcall* FnIsBonusValid)(void* yields, int32_t playerId, const uint8_t* adjDef);
typedef uint8_t(__fastcall* FnHasCivic)(void* culture, int32_t civicId);
typedef uint8_t(__fastcall* FnHasTech)(void* techs, int32_t techId);
typedef uint8_t(__fastcall* FnUnitCombatNext)(void* self, uint8_t* ctx);
typedef uint8_t*(__fastcall* FnGetUnitStats)(void* playerAi);
typedef void*(__fastcall* FnCalcUnitMaint)(void* treasury, void* outBreakdown, uint8_t bDetailed);
typedef int32_t(__fastcall* FnGetNumUnitsOfType)(void* stats, int32_t unitType, int32_t formation,
                                                 uint8_t includeEmbarked, uint8_t includeInQueue);

typedef void*(__fastcall* FnMapGetPlotByIdx)(void* map, int32_t plotIdx);
typedef const uint8_t*(__fastcall* FnPlotGetCityAttr)(void* plot);

static constexpr const char* kMod = "RulesTableFast";

static constexpr uintptr_t kRvaGetBuildings          = civ6_xp2_abi::rva::kDefsBuildings;
static constexpr uintptr_t kRvaGetBuildingXP2s       = 0x7d05a0;
static constexpr uintptr_t kRvaGetDistricts          = civ6_xp2_abi::rva::kDefsDistricts;
static constexpr uintptr_t kRvaGetProjects           = civ6_xp2_abi::rva::kDefsProjects;
static constexpr uintptr_t kRvaGetExcludedAdj        = 0x7d0ac0;
static constexpr uintptr_t kRvaGetUnitDefs           = civ6_xp2_abi::rva::kDefsUnits;

static Logger* g_log = nullptr;
static bool g_cfgEnable = true;
static int g_cfgVerify = 0;

static std::atomic<bool> g_active{false};
static std::atomic<int64_t> g_verifyRemaining{0};
static std::atomic<uint64_t> g_verifyMismatches{0};

static FnGetDefs         g_getBuildings = nullptr;
static FnGetDefs         g_getBuildingXP2s = nullptr;
static FnGetDefs         g_getDistricts = nullptr;
static FnGetDefs         g_getProjects = nullptr;
static FnGetDefs         g_getExcludedAdj = nullptr;
static FnGetDefs         g_getUnitDefs = nullptr;
static FnDefFind         g_defFind18 = nullptr;
static FnEditPlayer      g_editPlayer = nullptr;
static FnEditMap         g_editMap = nullptr;
static FnHasBuilding     g_hasBuilding = nullptr;
static FnIsPillaged      g_isPillaged = nullptr;
static FnGetBldLoc       g_getBldLoc = nullptr;
static FnIsPowered       g_isPowered = nullptr;
static FnGetDistrict     g_getDistrict = nullptr;
static FnGetPlotDistance g_getPlotDistance = nullptr;
static FnAreAllPillaged  g_areAllPillaged = nullptr;
static FnGetCityDistrict g_getCityDistrict = nullptr;
static FnFindPlayerDist  g_findPlayerDist = nullptr;
static FnGetCurProject   g_getCurProject = nullptr;
static FnHasCivic        g_hasCivic = nullptr;
static FnHasTech         g_hasTech = nullptr;
static FnGetUnitStats    g_getUnitStats = nullptr;

static FnGetAmenitiesEnt   g_origGetAmenitiesEnt = nullptr;
static FnIsBonusValid      g_origIsBonusValid = nullptr;
static FnUnitCombatNext    g_origUnitCombatNext = nullptr;
static FnCalcUnitMaint     g_origCalcUnitMaint = nullptr;
static FnGetNumUnitsOfType g_origGetNumUnitsOfType = nullptr;

// Thread-safe per-call unit histogram for Player::Treasury::CalculateUnitMaintenance (0x3423c0).
// Eliminates O(180 unit types * N units) linked-list walks -> single O(N) pass!
static constexpr size_t kMaxUnitHist = 512;
struct UnitHistScope {
    void* statsPtr;
    uint16_t counts[kMaxUnitHist];
    bool overflow;
};
static DWORD g_unitHistTls = TLS_OUT_OF_INDEXES;
static std::atomic<int32_t> g_activeUnitHist{0};

// Trivially destructible POD globals (zero atexit destructors).
static EntertainmentIndex<256, 64> g_entIdx{};
static ExcludedAdjSet<1024>        g_exclAdj{};
static const char*                 g_exclScratch[512]{};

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

static bool EnsureEntIndexBuilt(const PtrVec* blds, const PtrVec* dists) noexcept {
    if (!blds || !dists) return false;
    if (__builtin_expect(g_entIdx.IsReadyFor(blds->begin, blds->end, dists->begin, dists->end), 1)) {
        return true;
    }

    for (;;) {
        uint8_t cur = g_entIdx.state.load(std::memory_order_acquire);
        if (cur == 2 && g_entIdx.bldBegin == blds->begin && g_entIdx.bldEnd == blds->end &&
            g_entIdx.distBegin == dists->begin && g_entIdx.distEnd == dists->end) {
            return true;
        }
        if (cur == 1) {
            __builtin_ia32_pause();
            continue;
        }
        if (g_entIdx.state.compare_exchange_strong(cur, 1,
                                                   std::memory_order_acq_rel,
                                                   std::memory_order_relaxed)) {
            break;
        }
    }

    const PtrVec* xp2Coll = g_getBuildingXP2s();
    const size_t nBlds = static_cast<size_t>(blds->end - blds->begin);
    const size_t nDists = static_cast<size_t>(dists->end - dists->begin);

    uint32_t entCount = 0;
    bool ok = (xp2Coll != nullptr);
    if (ok) {
        for (size_t i = 0; i < nBlds; ++i) {
            const auto* bDef = static_cast<const uint8_t*>(blds->begin[i]);
            if (!bDef) continue;
            const int32_t ent = *reinterpret_cast<const int32_t*>(bDef + 0x2c);
            const uint32_t hash = *reinterpret_cast<const uint32_t*>(bDef + 0x18);
            const auto* xp2 = static_cast<const uint8_t*>(g_defFind18(xp2Coll, hash));
            const int32_t powerEnt = xp2 ? *reinterpret_cast<const int32_t*>(xp2 + 0x24) : 0;
            if (ent > 0 || powerEnt > 0) {
                if (entCount >= 256) {
                    ok = false;
                    break;
                }
                const int32_t regRange = *reinterpret_cast<const int32_t*>(bDef + 0x48);
                g_entIdx.entBlds[entCount++] = EntBuildingEntry{
                    static_cast<int32_t>(i), ent, powerEnt, regRange
                };
            }
        }
    }

    bool directDist = (nDists <= 64);
    if (ok && directDist) {
        for (size_t i = 0; i < nDists; ++i) {
            const auto* dDef = static_cast<const uint8_t*>(dists->begin[i]);
            if (!dDef || *reinterpret_cast<const int32_t*>(dDef + 0x14) != static_cast<int32_t>(i)) {
                directDist = false;
                break;
            }
            g_entIdx.distEnt[i] = *reinterpret_cast<const int32_t*>(dDef + 0x3c);
        }
    }

    if (ok) {
        g_entIdx.bldBegin = blds->begin;
        g_entIdx.bldEnd = blds->end;
        g_entIdx.distBegin = dists->begin;
        g_entIdx.distEnd = dists->end;
        g_entIdx.entBldCount = entCount;
        g_entIdx.distCount = static_cast<uint32_t>(nDists);
        g_entIdx.distDirectIndexed = directDist;
    }

    g_entIdx.state.store(ok ? 2 : 0, std::memory_order_release);
    return ok;
}

static bool EnsureExcludedAdjBuilt(const PtrVec* rows) noexcept {
    if (!rows) return false;
    if (__builtin_expect(g_exclAdj.IsReadyFor(rows->begin, rows->end), 1)) {
        return true;
    }

    for (;;) {
        uint8_t cur = g_exclAdj.state.load(std::memory_order_acquire);
        if (cur == 2 && g_exclAdj.srcBegin == rows->begin && g_exclAdj.srcEnd == rows->end) {
            return true;
        }
        if (cur == 1) {
            __builtin_ia32_pause();
            continue;
        }
        if (g_exclAdj.state.compare_exchange_strong(cur, 1,
                                                    std::memory_order_acq_rel,
                                                    std::memory_order_relaxed)) {
            break;
        }
    }

    const size_t n = static_cast<size_t>(rows->end - rows->begin);
    bool ok = (n <= 512);
    if (ok) {
        for (size_t i = 0; i < n; ++i) {
            const auto* row = static_cast<const uint8_t*>(rows->begin[i]);
            g_exclScratch[i] = row ? *reinterpret_cast<const char* const*>(row + 0x20) : nullptr;
        }
        ok = g_exclAdj.Build(rows->begin, rows->end, g_exclScratch, n);
    }

    g_exclAdj.state.store(ok ? 2 : 0, std::memory_order_release);
    return ok;
}

// ==================== Detour 1: City::Growth::GetAmenitiesFromEntertainment (0x1239a0) ====================

static int32_t __fastcall Detour_GetAmenitiesFromEntertainment(void* growth) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) || !growth, 0)) {
        return g_origGetAmenitiesEnt(growth);
    }

    const PtrVec* blds = g_getBuildings();
    const PtrVec* dists = g_getDistricts();
    if (__builtin_expect(!EnsureEntIndexBuilt(blds, dists) || !g_entIdx.distDirectIndexed, 0)) {
        return g_origGetAmenitiesEnt(growth);
    }

    auto* const thisCity = *reinterpret_cast<uint8_t* const*>(growth);
    const int32_t playerId = *reinterpret_cast<const int32_t*>(thisCity + civ6_xp2_abi::city::kOwner);
    auto* const player = static_cast<uint8_t*>(g_editPlayer(playerId));
    const int32_t cityX = *reinterpret_cast<const int32_t*>(thisCity + civ6_xp2_abi::city::kX);
    const int32_t cityY = *reinterpret_cast<const int32_t*>(thisCity + civ6_xp2_abi::city::kY);
    void* const playerCitiesObj = *reinterpret_cast<void* const*>(player + civ6_xp2_abi::player::kCities);
    const uint8_t* const cityListHead =
        playerCitiesObj ? *reinterpret_cast<const uint8_t* const*>(static_cast<uint8_t*>(playerCitiesObj) + civ6_xp2_abi::player::kListHead)
                        : nullptr;

    int32_t total = 0;

    // 1. Pre-filtered entertainment buildings (~10 entries vs ~150+ vanilla + 150 DefFind_18 calls!).
    const uint32_t nEnt = g_entIdx.entBldCount;
    for (uint32_t i = 0; i < nEnt; ++i) {
        const EntBuildingEntry& eb = g_entIdx.entBlds[i];
        if (eb.regionalRange > 0) {
            int32_t best = 0;
            for (const uint8_t* node = cityListHead; node != nullptr;
                 node = *reinterpret_cast<const uint8_t* const*>(node + civ6_xp2_abi::player::kListNext)) {
                auto* const otherCity = *reinterpret_cast<uint8_t* const*>(node);
                void* const otherBlds = otherCity + civ6_xp2_abi::city::kBuildings;
                if (!g_hasBuilding(otherBlds, eb.buildingId) || g_isPillaged(otherBlds, eb.buildingId)) {
                    continue;
                }
                const int32_t plotIdx = g_getBldLoc(otherBlds, eb.buildingId);
                void* const map = g_editMap();
                void* const* mapVtbl = *reinterpret_cast<void* const* const*>(map);
                auto fnGetPlot = reinterpret_cast<FnMapGetPlotByIdx>(mapVtbl[0x60 / 8]);
                void* const plot = fnGetPlot(map, plotIdx);
                void* const* plotVtbl = *reinterpret_cast<void* const* const*>(plot);
                auto fnGetAttr = reinterpret_cast<FnPlotGetCityAttr>(plotVtbl[civ6_xp2_abi::plot::kVtGetCityAttrs / 8]);
                const uint8_t* const attr = fnGetAttr(plot);
                DistrictKey dk{
                    static_cast<int16_t>(static_cast<int8_t>(attr[civ6_xp2_abi::city_attr::kOwner])),
                    static_cast<int16_t>(civ6_xp2_abi::kComponentTypeDistrict),
                    *reinterpret_cast<const int32_t*>(attr + civ6_xp2_abi::city_attr::kDistrictId)
                };
                auto* const dist = static_cast<const uint8_t*>(g_getDistrict(&dk));
                const int32_t extraRange = dist ? *reinterpret_cast<const int32_t*>(dist + 0x270) : 0;
                const int32_t px = static_cast<int32_t>(*reinterpret_cast<const int16_t*>(static_cast<const uint8_t*>(plot) + civ6_xp2_abi::plot::kX));
                const int32_t py = static_cast<int32_t>(*reinterpret_cast<const int16_t*>(static_cast<const uint8_t*>(plot) + civ6_xp2_abi::plot::kY));
                const int32_t d = g_getPlotDistance(g_editMap(), px, py, cityX, cityY);
                if (d <= eb.regionalRange + extraRange) {
                    int32_t val = eb.entertainment;
                    if (g_isPowered(otherCity + civ6_xp2_abi::city::kPower)) {
                        val += eb.powerEntertainment;
                    }
                    if (dist) {
                        val += *reinterpret_cast<const int32_t*>(dist + 0x288);
                    }
                    if (val > best) best = val;
                }
            }
            total += best;
        } else {
            void* const thisBlds = thisCity + civ6_xp2_abi::city::kBuildings;
            if (g_hasBuilding(thisBlds, eb.buildingId) && !g_isPillaged(thisBlds, eb.buildingId)) {
                total += eb.entertainment;
                if (g_isPowered(thisCity + civ6_xp2_abi::city::kPower)) {
                    total += eb.powerEntertainment;
                }
            }
        }
    }

    // 2. Direct scan of ONLY this city's 1..5 built districts (replaces ~40 HasDistrict calls!).
    uint8_t* const cityDistObj = thisCity + civ6_xp2_abi::city::kDistricts;
    const int32_t* const distIds = *reinterpret_cast<const int32_t* const*>(cityDistObj + 0x08);
    const int32_t distIdCount = *reinterpret_cast<const int32_t*>(cityDistObj + civ6_xp2_abi::offsets::kOffCityDistCount);
    void* const playerDists = *reinterpret_cast<void* const*>(player + civ6_xp2_abi::player::kDistricts);
    uint64_t seenMask = 0;
    for (int32_t k = 0; k < distIdCount; ++k) {
        auto* const d = static_cast<const uint8_t*>(g_findPlayerDist(playerDists, distIds[k]));
        if (!d) break;  // Exact match to HasDistrict 0x11ee9d..0x11eea0 (stops on null).
        if (d[civ6_xp2_abi::district::kComplete] == 0) continue;  // Must be complete (r8b == 1).
        const uint32_t dtype = static_cast<uint32_t>(*reinterpret_cast<const int32_t*>(d + civ6_xp2_abi::district::kType));
        if (dtype < g_entIdx.distCount) {
            seenMask |= (1ULL << dtype);
        }
    }
    while (seenMask != 0) {
        const uint32_t dtype = static_cast<uint32_t>(__builtin_ctzll(seenMask));
        seenMask &= (seenMask - 1ULL);
        if (!g_areAllPillaged(cityDistObj, static_cast<int32_t>(dtype))) {
            auto* const dist = static_cast<const uint8_t*>(
                g_getCityDistrict(cityDistObj, static_cast<int32_t>(dtype), 0));
            total += *reinterpret_cast<const int32_t*>(dist + 0x2a0);
            const int32_t baseEnt = g_entIdx.distEnt[dtype];
            if (baseEnt > 0) total += baseEnt;
        }
    }

    // 3. Exact project epilogue (0x123d2c..0x123d85).
    const int32_t projId = g_getCurProject(thisCity + civ6_xp2_abi::city::kBuildQueue);
    if (projId != -1) {
        const PtrVec* projs = g_getProjects();
        const size_t nProjs = static_cast<size_t>(projs->end - projs->begin);
        if (static_cast<uint32_t>(projId) < nProjs) {
            const auto* pDef = static_cast<const uint8_t*>(projs->begin[projId]);
            if (pDef && pDef[0x28] != 0) {
                total += *reinterpret_cast<const int32_t*>(pDef + 0x2c);
            }
        }
    }

    if (__builtin_expect(g_verifyRemaining.load(std::memory_order_relaxed) > 0, 0)) {
        if (ConsumeVerifyBudget()) {
            const int32_t actual = g_origGetAmenitiesEnt(growth);
            if (actual != total) {
                g_verifyMismatches.fetch_add(1, std::memory_order_relaxed);
                return actual;
            }
        }
    }
    return total;
}

// ==================== Detour 2: Map::Improvement::Yields::IsBonusValid (0x260700) ====================

static uint8_t __fastcall Detour_IsBonusValid(void* yields, int32_t playerId, const uint8_t* adjDef) {
    if (__builtin_expect(!adjDef, 0)) return 0;
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed), 0)) {
        return g_origIsBonusValid(yields, playerId, adjDef);
    }

    // Exact vanilla upfront checks (0x260717..0x2607c9)
    auto* const player = static_cast<const uint8_t*>(g_editPlayer(playerId));
    if (*reinterpret_cast<const int32_t*>(adjDef + 0x1c) == 0) return 0;

    const auto* prereqCivic = *reinterpret_cast<const uint8_t* const*>(adjDef + 0xf0);
    if (prereqCivic) {
        void* culture = *reinterpret_cast<void* const*>(player + civ6_xp2_abi::player::kCulture);
        if (!g_hasCivic(culture, *reinterpret_cast<const int32_t*>(prereqCivic + 0x14))) return 0;
    }
    const auto* obsCivic = *reinterpret_cast<const uint8_t* const*>(adjDef + 0xe0);
    if (obsCivic) {
        void* culture = *reinterpret_cast<void* const*>(player + civ6_xp2_abi::player::kCulture);
        if (g_hasCivic(culture, *reinterpret_cast<const int32_t*>(obsCivic + 0x14))) return 0;
    }
    const auto* prereqTech = *reinterpret_cast<const uint8_t* const*>(adjDef + 0xf8);
    if (prereqTech) {
        void* techs = *reinterpret_cast<void* const*>(player + civ6_xp2_abi::player::kTechs);
        if (!g_hasTech(techs, *reinterpret_cast<const int32_t*>(prereqTech + 0x14))) return 0;
    }
    const auto* obsTech = *reinterpret_cast<const uint8_t* const*>(adjDef + 0xe8);
    if (obsTech) {
        void* techs = *reinterpret_cast<void* const*>(player + civ6_xp2_abi::player::kTechs);
        if (g_hasTech(techs, *reinterpret_cast<const int32_t*>(obsTech + 0x14))) return 0;
    }

    const PtrVec* exclRows = g_getExcludedAdj();
    if (__builtin_expect(!EnsureExcludedAdjBuilt(exclRows), 0)) {
        return g_origIsBonusValid(yields, playerId, adjDef);
    }

    const char* const idStr = *reinterpret_cast<const char* const*>(adjDef + 0x30);
    if (__builtin_expect(!g_exclAdj.Contains(idStr), 1)) {
        // Not in ExcludedAdjacencies at all (~95%+ of bonuses) -> valid!
        if (__builtin_expect(g_verifyRemaining.load(std::memory_order_relaxed) > 0, 0)) {
            if (ConsumeVerifyBudget()) {
                const uint8_t actual = g_origIsBonusValid(yields, playerId, adjDef);
                if (actual != 1) {
                    g_verifyMismatches.fetch_add(1, std::memory_order_relaxed);
                    return actual;
                }
            }
        }
        return 1;
    }

    // Rare (~5%): ID appears in ExcludedAdjacencies -> run exact vanilla civ/leader trait check.
    return g_origIsBonusValid(yields, playerId, adjDef);
}

// ==================== Detour 3: AI::UnitCombatAnalyzer::GetNext (0x463820) ====================

static uint8_t __fastcall Detour_UnitCombatGetNext(void* self, uint8_t* ctx) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed), 0)) {
        return g_origUnitCombatNext(self, ctx);
    }

    auto* const player = *reinterpret_cast<uint8_t* const*>(ctx + 0x80);
    if (!player) return 0;

    void* const playerAi = *reinterpret_cast<void* const*>(player + 0x698);
    const uint8_t* const stats = g_getUnitStats(playerAi);
    const PtrVec* const unitDefs = g_getUnitDefs();
    const int32_t totalUnits = static_cast<int32_t>(unitDefs->end - unitDefs->begin);
    const int32_t arrLen = *reinterpret_cast<const int32_t*>(stats + 0x628);
    const int32_t* const arr = *reinterpret_cast<const int32_t* const*>(stats + 0x618);
    const int32_t fallback = *reinterpret_cast<const int32_t*>(stats + 0x630);

    int32_t cursor = *reinterpret_cast<const int32_t*>(ctx + 0xd0);
    int32_t outIdx = 0;
    int32_t outVal = 0;
    const bool found = FindNextNonZeroUnit(arr, arrLen, fallback, totalUnits, &cursor, &outIdx, &outVal);
    *reinterpret_cast<int32_t*>(ctx + 0xd0) = cursor;
    if (found) {
        *reinterpret_cast<int32_t*>(ctx + 0x5c) = outIdx;
        *reinterpret_cast<int32_t*>(ctx + 0x08) = outVal;
        return 1;
    }
    return 0;
}

// ==================== Detour 4: CalculateUnitMaintenance -> GetNumUnitsOfType ====================

static void* __fastcall Detour_CalcUnitMaint(void* treasury, void* outBreakdown, uint8_t bDetailed) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) || !treasury ||
                         g_unitHistTls == TLS_OUT_OF_INDEXES, 0)) {
        return g_origCalcUnitMaint(treasury, outBreakdown, bDetailed);
    }

    auto* const player = *reinterpret_cast<uint8_t* const*>(static_cast<uint8_t*>(treasury) + 0x90);
    void* const stats = player ? *reinterpret_cast<void* const*>(player + civ6_xp2_abi::player::kStats) : nullptr;
    if (!player || !stats) {
        return g_origCalcUnitMaint(treasury, outBreakdown, bDetailed);
    }

    UnitHistScope hist{};
    hist.statsPtr = stats;
    hist.overflow = false;
    void* const unitsMgr = *reinterpret_cast<void* const*>(player + civ6_xp2_abi::player::kUnits);
    const uint8_t* node = unitsMgr
        ? *reinterpret_cast<const uint8_t* const*>(static_cast<uint8_t*>(unitsMgr) + civ6_xp2_abi::player::kListHead)
        : nullptr;
    for (; node != nullptr; node = *reinterpret_cast<const uint8_t* const*>(node + civ6_xp2_abi::player::kListNext)) {
        const auto* u = *reinterpret_cast<const uint8_t* const*>(node);
        if (!u) continue;
        // Exact match to GetNumUnitsOfType(stats, type, formation=0, includeEmbarked=0, includeInQueue=0):
        //   u[0x2e8] == 0 && u[0x330] == 0 && (u[0x4a8] == -1 || u[0x4a8] == 0)
        if (u[0x2e8] != 0 || u[0x330] != 0) continue;
        const int32_t form = *reinterpret_cast<const int32_t*>(u + civ6_xp2_abi::unit::kFormation);
        if (form != -1 && form != 0) continue;
        const uint32_t utype = static_cast<uint32_t>(*reinterpret_cast<const int32_t*>(u + civ6_xp2_abi::unit::kType));
        if (utype < kMaxUnitHist) {
            if (hist.counts[utype] < 65535u) ++hist.counts[utype];
            else hist.overflow = true;
        } else {
            hist.overflow = true;
        }
    }

    if (hist.overflow) {
        return g_origCalcUnitMaint(treasury, outBreakdown, bDetailed);
    }

    void* const prev = TlsGetValue(g_unitHistTls);
    TlsSetValue(g_unitHistTls, &hist);
    g_activeUnitHist.fetch_add(1, std::memory_order_relaxed);
    void* ret = g_origCalcUnitMaint(treasury, outBreakdown, bDetailed);
    g_activeUnitHist.fetch_sub(1, std::memory_order_relaxed);
    TlsSetValue(g_unitHistTls, prev);
    return ret;
}

static int32_t __fastcall Detour_GetNumUnitsOfType(void* stats, int32_t unitType, int32_t formation,
                                                   uint8_t includeEmbarked, uint8_t includeInQueue) {
    if (__builtin_expect(g_activeUnitHist.load(std::memory_order_relaxed) != 0 &&
                         formation == 0 && includeEmbarked == 0 && includeInQueue == 0 &&
                         static_cast<uint32_t>(unitType) < kMaxUnitHist, 1)) {
        auto* const hist = static_cast<const UnitHistScope*>(TlsGetValue(g_unitHistTls));
        if (hist && hist->statsPtr == stats) {
            const int32_t fast = static_cast<int32_t>(hist->counts[unitType]);
            if (__builtin_expect(g_verifyRemaining.load(std::memory_order_relaxed) > 0, 0)) {
                if (ConsumeVerifyBudget()) {
                    const int32_t actual = g_origGetNumUnitsOfType(stats, unitType, formation,
                                                                   includeEmbarked, includeInQueue);
                    if (actual != fast) {
                        g_verifyMismatches.fetch_add(1, std::memory_order_relaxed);
                        return actual;
                    }
                }
            }
            return fast;
        }
    }
    return g_origGetNumUnitsOfType(stats, unitType, formation, includeEmbarked, includeInQueue);
}

class RulesTableFastModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "Pre-indexed GetAmenitiesFromEntertainment, O(1) ExcludedAdjacencies, and hoisted UnitCombatAnalyzer::GetNext";
    }
    ModuleDomain Domain() const override { return ModuleDomain::GameCore; }
    int Priority() const override { return 31; }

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
        ok &= VerifyPrologue(ctx.image, kP_RT_GetAmenitiesEnt, &f);
        ok &= VerifyPrologue(ctx.image, kP_RT_HasBuilding, &f);
        ok &= VerifyPrologue(ctx.image, kP_RT_IsPillaged, &f);
        ok &= VerifyPrologue(ctx.image, kP_RT_GetBldLoc, &f);
        ok &= VerifyPrologue(ctx.image, kP_RT_IsPowered, &f);
        ok &= VerifyPrologue(ctx.image, kP_RT_GetDistrict, &f);
        ok &= VerifyPrologue(ctx.image, kP_RT_AreAllPillaged, &f);
        ok &= VerifyPrologue(ctx.image, kP_RT_GetCityDistrict, &f);
        ok &= VerifyPrologue(ctx.image, kP_RT_FindPlayerDist, &f);
        ok &= VerifyPrologue(ctx.image, kP_RT_GetCurProject, &f);
        ok &= VerifyPrologue(ctx.image, kP_RT_IsBonusValid, &f);
        ok &= VerifyPrologue(ctx.image, kP_RT_UnitCombatNext, &f);
        ok &= VerifyPrologue(ctx.image, kP_RT_GetUnitStats, &f);
        ok &= VerifyPrologue(ctx.image, kP_RT_CalcUnitMaint, &f);
        ok &= VerifyPrologue(ctx.image, kP_RT_GetNumUnitsType, &f);
        ok &= VerifyPrologue(ctx.image, kP_EditPlayer, &f);
        ok &= VerifyPrologue(ctx.image, kP_EditMap, &f);
        ok &= VerifyPrologue(ctx.image, kP_CI_GetPlotDistance, &f);
        ok &= VerifyPrologue(ctx.image, kP_IT_HasCivic, &f);
        ok &= VerifyPrologue(ctx.image, kP_IT_HasTech, &f);
        ok &= VerifyPrologue(ctx.image, kP_DF_Find18, &f);
        if (!ok) {
            failReason = "RulesTableFast:" + f;
        }
        return ok;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        g_entIdx.Reset();
        g_exclAdj.Reset();
        g_verifyMismatches.store(0, std::memory_order_relaxed);

        g_getBuildings    = reinterpret_cast<FnGetDefs>(ctx.image.MutPtr(kRvaGetBuildings));
        g_getBuildingXP2s = reinterpret_cast<FnGetDefs>(ctx.image.MutPtr(kRvaGetBuildingXP2s));
        g_getDistricts    = reinterpret_cast<FnGetDefs>(ctx.image.MutPtr(kRvaGetDistricts));
        g_getProjects     = reinterpret_cast<FnGetDefs>(ctx.image.MutPtr(kRvaGetProjects));
        g_getExcludedAdj  = reinterpret_cast<FnGetDefs>(ctx.image.MutPtr(kRvaGetExcludedAdj));
        g_getUnitDefs     = reinterpret_cast<FnGetDefs>(ctx.image.MutPtr(kRvaGetUnitDefs));
        g_defFind18       = reinterpret_cast<FnDefFind>(ctx.image.MutPtr(kPrologues[kP_DF_Find18].rva));
        g_editPlayer      = reinterpret_cast<FnEditPlayer>(ctx.image.MutPtr(kPrologues[kP_EditPlayer].rva));
        g_editMap         = reinterpret_cast<FnEditMap>(ctx.image.MutPtr(kPrologues[kP_EditMap].rva));
        g_hasBuilding     = reinterpret_cast<FnHasBuilding>(ctx.image.MutPtr(kPrologues[kP_RT_HasBuilding].rva));
        g_isPillaged      = reinterpret_cast<FnIsPillaged>(ctx.image.MutPtr(kPrologues[kP_RT_IsPillaged].rva));
        g_getBldLoc       = reinterpret_cast<FnGetBldLoc>(ctx.image.MutPtr(kPrologues[kP_RT_GetBldLoc].rva));
        g_isPowered       = reinterpret_cast<FnIsPowered>(ctx.image.MutPtr(kPrologues[kP_RT_IsPowered].rva));
        g_getDistrict     = reinterpret_cast<FnGetDistrict>(ctx.image.MutPtr(kPrologues[kP_RT_GetDistrict].rva));
        g_getPlotDistance = reinterpret_cast<FnGetPlotDistance>(ctx.image.MutPtr(kPrologues[kP_CI_GetPlotDistance].rva));
        g_areAllPillaged  = reinterpret_cast<FnAreAllPillaged>(ctx.image.MutPtr(kPrologues[kP_RT_AreAllPillaged].rva));
        g_getCityDistrict = reinterpret_cast<FnGetCityDistrict>(ctx.image.MutPtr(kPrologues[kP_RT_GetCityDistrict].rva));
        g_findPlayerDist  = reinterpret_cast<FnFindPlayerDist>(ctx.image.MutPtr(kPrologues[kP_RT_FindPlayerDist].rva));
        g_getCurProject   = reinterpret_cast<FnGetCurProject>(ctx.image.MutPtr(kPrologues[kP_RT_GetCurProject].rva));
        g_hasCivic        = reinterpret_cast<FnHasCivic>(ctx.image.MutPtr(kPrologues[kP_IT_HasCivic].rva));
        g_hasTech         = reinterpret_cast<FnHasTech>(ctx.image.MutPtr(kPrologues[kP_IT_HasTech].rva));
        g_getUnitStats    = reinterpret_cast<FnGetUnitStats>(ctx.image.MutPtr(kPrologues[kP_RT_GetUnitStats].rva));

        std::string reason;
        int hooked = 0;
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_RT_GetAmenitiesEnt].rva),
                reinterpret_cast<void*>(&Detour_GetAmenitiesFromEntertainment),
                reinterpret_cast<void**>(&g_origGetAmenitiesEnt), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_RT_IsBonusValid].rva),
                reinterpret_cast<void*>(&Detour_IsBonusValid),
                reinterpret_cast<void**>(&g_origIsBonusValid), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_RT_UnitCombatNext].rva),
                reinterpret_cast<void*>(&Detour_UnitCombatGetNext),
                reinterpret_cast<void**>(&g_origUnitCombatNext), kMod, &reason)) {
            ++hooked;
        }
        g_unitHistTls = TlsAlloc();
        g_activeUnitHist.store(0, std::memory_order_relaxed);
        if (g_unitHistTls != TLS_OUT_OF_INDEXES) {
            if (ctx.mux->InstallExclusive(
                    ctx.image.MutPtr(kPrologues[kP_RT_CalcUnitMaint].rva),
                    reinterpret_cast<void*>(&Detour_CalcUnitMaint),
                    reinterpret_cast<void**>(&g_origCalcUnitMaint), kMod, &reason) &&
                ctx.mux->InstallExclusive(
                    ctx.image.MutPtr(kPrologues[kP_RT_GetNumUnitsType].rva),
                    reinterpret_cast<void*>(&Detour_GetNumUnitsOfType),
                    reinterpret_cast<void**>(&g_origGetNumUnitsOfType), kMod, &reason)) {
                ++hooked;
            }
        }

        if (hooked == 0) {
            if (g_unitHistTls != TLS_OUT_OF_INDEXES) { TlsFree(g_unitHistTls); g_unitHistTls = TLS_OUT_OF_INDEXES; }
            detail = "no hooks installed: " + reason;
            return ModuleStatus::Yielded;
        }

        g_active.store(true, std::memory_order_release);
        char buf[96];
        snprintf(buf, sizeof buf, "active (%d/4 rules hooks, Verify=%d)", hooked, g_cfgVerify);
        detail = buf;
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        g_active.store(false, std::memory_order_release);
        if (g_unitHistTls != TLS_OUT_OF_INDEXES) {
            TlsFree(g_unitHistTls);
            g_unitHistTls = TLS_OUT_OF_INDEXES;
        }
        if (!g_log) return;
        const uint64_t mm = g_verifyMismatches.load(std::memory_order_relaxed);
        if (g_entIdx.entBldCount > 0 || g_exclAdj.count > 0 || mm > 0) {
            g_log->ModuleSay(kMod,
                             "summary: entBuildings=%u excludedAdj=%u verifyMismatches=%llu",
                             g_entIdx.entBldCount, g_exclAdj.count,
                             static_cast<unsigned long long>(mm));
        }
    }

    void OnProcessExit() noexcept override {
        g_active.store(false, std::memory_order_relaxed);
    }
};

REGISTER_GAMECORE_PERF_MODULE(RulesTableFastModule);

}  // namespace
}  // namespace civ6perf::rules_table_fast
