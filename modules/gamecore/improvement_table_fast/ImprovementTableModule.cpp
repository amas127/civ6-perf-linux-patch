// ImprovementTableModule - O(1) pre-indexed lookup tables for Improvement_ValidTerrains
// (inside Map::Improvement::Builder::CanHaveImprovement @ 0x25b748) and
// Improvement_ValidFeatures (Map::Improvement::Builder::ValidFeature @ 0x25dbf0).
//
// Strictly behavior-preserving (AffectsSavedGames=0):
//   - Eliminates hundreds of redundant MakeHash(const char*) + linear scans per call
//     (~10-15% of total GameCore turn CPU time).
//   - Dynamically reads Firaxis definition vectors at runtime and auto-rebuilds if
//     storage changes across game/mod reloads, so all SQL/XML mods work seamlessly.
//   - Zero hot-path LOCK INC, zero heap allocations, zero static destructors.

#ifndef CIV6_PLUGIN_GAMECORE
#define CIV6_PLUGIN_GAMECORE
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "../GameCoreTargets.h"
#include "civ6_xp2_abi/GameCoreXP2Rvas.h"
#include "ImprovementTableCore.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

namespace civ6perf::improvement_table_fast {

namespace {

using namespace civ6perf::gamecore;

struct PtrVec {
    const void* const* begin;
    const void* const* end;
};

typedef const PtrVec*(__fastcall* FnGetDefs)();
typedef void*(__fastcall* FnDefFind)(const void* coll, uint32_t key);
typedef void*(__fastcall* FnEditPlayer)(int32_t playerId);
typedef uint8_t(__fastcall* FnHasCivic)(void* culture, int32_t civicId);
typedef uint8_t(__fastcall* FnHasTech)(void* techs, int32_t techId);
typedef uint8_t(__fastcall* FnValidAdjRes)(void* builder, void* plot, int32_t impId, int32_t playerId);
typedef uint8_t(__fastcall* FnValidFeature)(void* builder, int32_t playerId, int32_t impId, int32_t featId);

static constexpr const char* kMod = "ImprovementTableFast";

// Verified RVAs (checked via GC_PROLOGUES / GC_RELS in VerifyTargets)
static constexpr uintptr_t kRvaGetValidTerrains = 0x7d0fa0;
static constexpr uintptr_t kRvaGetTerrains      = civ6_xp2_abi::rva::kDefsTerrains;
static constexpr uintptr_t kRvaGetImprovements  = civ6_xp2_abi::rva::kDefsImprovements;
static constexpr uintptr_t kRvaGetValidFeatures = 0x7d0f80;
static constexpr uintptr_t kRvaGetFeatures      = civ6_xp2_abi::rva::kDefsFeatures;
static constexpr uintptr_t kRvaGetCivics        = civ6_xp2_abi::rva::kDefsCivics;
static constexpr uintptr_t kRvaGetTechs         = civ6_xp2_abi::rva::kDefsTechnologies;
static constexpr uintptr_t kRvaVtLoopSite       = 0x25b748;
static constexpr uintptr_t kRvaCanHaveEpilogue  = 0x25b4c8;

// Offsets verified in CanHaveImprovement (0x25b748..0x25baa0) and ValidFeature (0x25dbf0..0x25deec):
static constexpr size_t kOffDefIndex       = 0x14;
static constexpr size_t kOffHash18         = 0x18;  // Terrain, Feature, Civic, Technology
static constexpr size_t kOffHash1C         = 0x1c;  // Improvement
static constexpr size_t kOffRowImpStr_VT   = 0x18;  // ValidTerrains: ImprovementType
static constexpr size_t kOffRowTerStr_VT   = 0x20;  // ValidTerrains: TerrainType
static constexpr size_t kOffRowFeatStr_VF  = 0x18;  // ValidFeatures: FeatureType
static constexpr size_t kOffRowImpStr_VF   = 0x20;  // ValidFeatures: ImprovementType
static constexpr size_t kOffRowHasCivicStr = 0x28;
static constexpr size_t kOffRowCivicStr    = 0x30;
static constexpr size_t kOffRowHasTechStr  = 0x38;
static constexpr size_t kOffRowTechStr     = 0x40;
static constexpr size_t kOffRowCivicObj    = 0x50;
static constexpr size_t kOffRowTechObj     = 0x58;
static constexpr size_t kOffPlayerCulture  = civ6_xp2_abi::player::kCulture;
static constexpr size_t kOffPlayerTechs    = civ6_xp2_abi::player::kTechs;

static Logger* g_log = nullptr;
static bool g_cfgEnable = true;
static std::atomic<bool> g_active{false};

static FnGetDefs      g_getValidTerrains = nullptr;
static FnGetDefs      g_getTerrains = nullptr;
static FnGetDefs      g_getImprovements = nullptr;
static FnGetDefs      g_getValidFeatures = nullptr;
static FnGetDefs      g_getFeatures = nullptr;
static FnGetDefs      g_getCivics = nullptr;
static FnGetDefs      g_getTechs = nullptr;
static FnDefFind      g_find18 = nullptr;
static FnDefFind      g_find1C = nullptr;
static FnEditPlayer   g_editValidPlayer = nullptr;
static FnEditPlayer   g_editPlayer = nullptr;
static FnHasCivic     g_hasCivic = nullptr;
static FnHasTech      g_hasTech = nullptr;
static FnValidAdjRes  g_validAdjRes = nullptr;
static FnValidFeature g_origValidFeature = nullptr;

static void* g_vtPatchAddr = nullptr;
static bool  g_vtPatched = false;

// Trivially destructible global tables (zero atexit destructors).
static IndexedRuleTable<4096, 4096> g_vtTable{};
static IndexedRuleTable<4096, 4096> g_vfTable{};
static ValidRule g_vtScratch[4096]{};
static ValidRule g_vfScratch[4096]{};

inline int32_t FindDefIndexByStr(const PtrVec* vec, size_t hashOff, const char* str) noexcept {
    if (!vec || !str) return -2;
    const uint32_t h = CivCrc32Raw(str);
    for (const void* const* p = vec->begin; p != vec->end; ++p) {
        const auto* b = static_cast<const uint8_t*>(*p);
        if (!b) continue;
        if (*reinterpret_cast<const uint32_t*>(b + hashOff) == h) {
            return *reinterpret_cast<const int32_t*>(b + kOffDefIndex);
        }
    }
    return -2;
}

template <bool IsTerrain>
inline bool ParseValidRule(const uint8_t* row,
                           const PtrVec* impVec,
                           const PtrVec* tgtVec,
                           const PtrVec* civVec,
                           const PtrVec* tecVec,
                           ValidRule& out) noexcept {
    const char* impStr = *reinterpret_cast<const char* const*>(
        row + (IsTerrain ? kOffRowImpStr_VT : kOffRowImpStr_VF));
    const char* tgtStr = *reinterpret_cast<const char* const*>(
        row + (IsTerrain ? kOffRowTerStr_VT : kOffRowFeatStr_VF));

    const int32_t tgtId = FindDefIndexByStr(tgtVec, kOffHash18, tgtStr);
    if (tgtId < 0) return false;
    const int32_t impId = FindDefIndexByStr(impVec, kOffHash1C, impStr);
    if (impId < 0) return false;

    ValidRule r{};
    r.impId = impId;
    r.targetId = tgtId;
    r.hasCivicObj = (*reinterpret_cast<const void* const*>(row + kOffRowCivicObj) != nullptr) ? 1 : 0;
    r.hasTechObj  = (*reinterpret_cast<const void* const*>(row + kOffRowTechObj)  != nullptr) ? 1 : 0;

    const uint8_t hasCivFlag = *(row + kOffRowHasCivicStr);
    const char* civStr = hasCivFlag
        ? *reinterpret_cast<const char* const*>(row + kOffRowCivicStr)
        : nullptr;
    r.hasCivicStr = (civStr != nullptr) ? 1 : 0;
    r.prereqCivicId = civStr ? FindDefIndexByStr(civVec, kOffHash18, civStr) : -1;

    const uint8_t hasTecFlag = *(row + kOffRowHasTechStr);
    const char* tecStr = hasTecFlag
        ? *reinterpret_cast<const char* const*>(row + kOffRowTechStr)
        : nullptr;
    r.hasTechStr = (tecStr != nullptr) ? 1 : 0;
    r.prereqTechId = tecStr ? FindDefIndexByStr(tecVec, kOffHash18, tecStr) : -1;

    out = r;
    return true;
}

template <bool IsTerrain>
static bool EnsureTableBuilt(IndexedRuleTable<4096, 4096>& tbl, ValidRule* scratch,
                             const PtrVec* rowsVec) noexcept {
    if (!rowsVec) return false;
    const void* b = rowsVec->begin;
    const void* e = rowsVec->end;
    if (__builtin_expect(tbl.IsReadyFor(b, e), 1)) {
        return true;
    }
    if (__builtin_expect(tbl.IsFallbackFor(b, e), 0)) {
        return false;
    }

    for (;;) {
        uint8_t cur = tbl.state.load(std::memory_order_acquire);
        if (cur == 2 && tbl.srcBegin == b && tbl.srcEnd == e) {
            return true;
        }
        if (cur == 3 && tbl.srcBegin == b && tbl.srcEnd == e) {
            return false;
        }
        if (cur == 1) {
            __builtin_ia32_pause();
            continue;
        }
        if (tbl.state.compare_exchange_strong(cur, 1,
                                              std::memory_order_acq_rel,
                                              std::memory_order_relaxed)) {
            break;
        }
    }

    const PtrVec* impVec = g_getImprovements();
    const PtrVec* tgtVec = IsTerrain ? g_getTerrains() : g_getFeatures();
    const PtrVec* civVec = g_getCivics();
    const PtrVec* tecVec = g_getTechs();

    size_t count = 0;
    const size_t total = static_cast<size_t>(rowsVec->end - rowsVec->begin);
    bool ok = (total <= 4096 && impVec && tgtVec && civVec && tecVec);
    if (ok) {
        for (size_t i = 0; i < total; ++i) {
            const auto* row = static_cast<const uint8_t*>(rowsVec->begin[i]);
            if (!row) continue;

            // Match vanilla's row->index indirection (0x25b763..0x25b77e)
            const uint32_t rowIdx = *reinterpret_cast<const uint32_t*>(row + kOffDefIndex);
            if (rowIdx >= total) continue;
            row = static_cast<const uint8_t*>(rowsVec->begin[rowIdx]);
            if (!row) continue;

            ValidRule r{};
            if (!ParseValidRule<IsTerrain>(row, impVec, tgtVec, civVec, tecVec, r)) continue;
            scratch[count++] = r;
        }
        ok = tbl.BuildFromRules(b, e, scratch, count);
    }

    if (ok) {
        tbl.state.store(2, std::memory_order_release);
    } else {
        tbl.MarkFallback(b, e);
    }
    return ok;
}

inline bool ImprovementNeedsSpecialAdjCheck(const uint8_t* impDef) noexcept {
    // Check improvement special flags once (0x25b84a..0x25b872):
    //   (([r15+0x190] - [r15+0x188]) >> 3) != 0 || ([r15+0x108] & 1) != 0 || ([r15+0x10a] & 6) != 0
    const uintptr_t adjBegin = *reinterpret_cast<const uintptr_t*>(impDef + 0x188);
    const uintptr_t adjEnd   = *reinterpret_cast<const uintptr_t*>(impDef + 0x190);
    return (static_cast<int32_t>((adjEnd - adjBegin) >> 3) != 0) ||
           ((impDef[0x108] & 0x01u) != 0) ||
           ((impDef[0x10a] & 0x06u) != 0);
}

// Vanilla-equivalent linear scan fallback when Improvement_ValidTerrains exceeds the
// 4096-row indexed table capacity (e.g. mega-mods) or cannot be indexed.
static uint8_t FallbackScanValidTerrain(const PtrVec* vtRows,
                                        void* builder,
                                        void* plot,
                                        int32_t impId,
                                        int32_t playerId,
                                        int32_t plotTerrain,
                                        const uint8_t* impDef) noexcept {
    if (!vtRows) return 0;
    const PtrVec* impVec = g_getImprovements();
    const PtrVec* terVec = g_getTerrains();
    const PtrVec* civVec = g_getCivics();
    const PtrVec* tecVec = g_getTechs();
    if (!impVec || !terVec || !civVec || !tecVec) return 0;

    const bool needsSpecial = ImprovementNeedsSpecialAdjCheck(impDef);
    const size_t total = static_cast<size_t>(vtRows->end - vtRows->begin);

    uint8_t* playerPtr = nullptr;
    bool playerResolved = false;

    for (size_t i = 0; i < total; ++i) {
        const auto* row = static_cast<const uint8_t*>(vtRows->begin[i]);
        if (!row) continue;

        const uint32_t rowIdx = *reinterpret_cast<const uint32_t*>(row + kOffDefIndex);
        if (rowIdx >= total) continue;
        row = static_cast<const uint8_t*>(vtRows->begin[rowIdx]);
        if (!row) continue;

        const char* terStr = *reinterpret_cast<const char* const*>(row + kOffRowTerStr_VT);
        if (FindDefIndexByStr(terVec, kOffHash18, terStr) != plotTerrain) continue;

        const char* impStr = *reinterpret_cast<const char* const*>(row + kOffRowImpStr_VT);
        if (FindDefIndexByStr(impVec, kOffHash1C, impStr) != impId) continue;

        ValidRule r{};
        if (!ParseValidRule<true>(row, impVec, terVec, civVec, tecVec, r)) continue;

        if ((r.hasCivicObj || r.hasTechObj) && !playerResolved && playerId != -1) {
            playerPtr = static_cast<uint8_t*>(g_editValidPlayer(playerId));
            playerResolved = true;
        }
        const RuleEval ev = EvalRulePrereqs(
            r, playerId, playerPtr != nullptr,
            [&](int32_t civicId) -> bool {
                void* culture = *reinterpret_cast<void* const*>(playerPtr + kOffPlayerCulture);
                return g_hasCivic(culture, civicId) != 0;
            },
            [&](int32_t techId) -> bool {
                void* techs = *reinterpret_cast<void* const*>(playerPtr + kOffPlayerTechs);
                return g_hasTech(techs, techId) != 0;
            });

        if (ev == RuleEval::AbortFalse) {
            return 0;
        }
        if (ev == RuleEval::Match) {
            if (!needsSpecial) {
                return 1;
            }
            if (g_validAdjRes(builder, plot, impId, playerId) == 1) {
                return 1;
            }
        }
    }
    return 0;
}

// Replaces the ValidTerrain loop at 0x25b748..0x25baa0 inside CanHaveImprovement.
// Called via 26-byte patch: mov rcx, rbp; mov edx, r12d; mov r8, r15; movabs rax, fn; call rax; jmp 0x25b4c8.
static uint8_t __fastcall FastCheckValidTerrain(const uint8_t* callerRbp,
                                                int32_t plotTerrain,
                                                const uint8_t* impDef) noexcept {
    void* const builder    = *reinterpret_cast<void* const*>(callerRbp + 0x5f);
    void* const plot       = *reinterpret_cast<void* const*>(callerRbp + 0x67);
    const int32_t impId    = *reinterpret_cast<const int32_t*>(callerRbp + 0x6f);
    const int32_t playerId = *reinterpret_cast<const int32_t*>(callerRbp + 0x77);

    const PtrVec* vtRows = g_getValidTerrains();
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed), 0) ||
        !EnsureTableBuilt<true>(g_vtTable, g_vtScratch, vtRows)) {
        return FallbackScanValidTerrain(vtRows, builder, plot, impId, playerId, plotTerrain, impDef);
    }

    const auto* bk = g_vtTable.Find(impId, plotTerrain);
    if (!bk) {
        return 0;
    }

    const bool needsSpecial = ImprovementNeedsSpecialAdjCheck(impDef);

    uint8_t* playerPtr = nullptr;
    bool playerResolved = false;

    for (uint16_t i = 0; i < bk->count; ++i) {
        const ValidRule& r = g_vtTable.rules[bk->start + i];
        if ((r.hasCivicObj || r.hasTechObj) && !playerResolved && playerId != -1) {
            playerPtr = static_cast<uint8_t*>(g_editValidPlayer(playerId));
            playerResolved = true;
        }
        const RuleEval ev = EvalRulePrereqs(
            r, playerId, playerPtr != nullptr,
            [&](int32_t civicId) -> bool {
                void* culture = *reinterpret_cast<void* const*>(playerPtr + kOffPlayerCulture);
                return g_hasCivic(culture, civicId) != 0;
            },
            [&](int32_t techId) -> bool {
                void* techs = *reinterpret_cast<void* const*>(playerPtr + kOffPlayerTechs);
                return g_hasTech(techs, techId) != 0;
            });

        if (ev == RuleEval::AbortFalse) {
            return 0;
        }
        if (ev == RuleEval::Match) {
            if (!needsSpecial) {
                return 1;
            }
            if (g_validAdjRes(builder, plot, impId, playerId) == 1) {
                return 1;
            }
        }
    }
    return 0;
}

static uint8_t __fastcall Detour_ValidFeature(void* builder, int32_t playerId,
                                              int32_t impId, int32_t featId) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed), 0)) {
        return g_origValidFeature(builder, playerId, impId, featId);
    }
    // Match vanilla upfront validation (0x25dc11..0x25dc46)
    if (!g_find18(g_getFeatures(), static_cast<uint32_t>(featId))) {
        return 0;
    }
    if (!g_find1C(g_getImprovements(), static_cast<uint32_t>(impId))) {
        return 0;
    }

    const PtrVec* vfRows = g_getValidFeatures();
    if (!EnsureTableBuilt<false>(g_vfTable, g_vfScratch, vfRows)) {
        return g_origValidFeature(builder, playerId, impId, featId);
    }

    const auto* bk = g_vfTable.Find(impId, featId);
    if (!bk) {
        return 0;
    }

    uint8_t* playerPtr = nullptr;
    bool playerResolved = false;

    for (uint16_t i = 0; i < bk->count; ++i) {
        const ValidRule& r = g_vfTable.rules[bk->start + i];
        if ((r.hasCivicObj || r.hasTechObj) && !playerResolved && playerId != -1) {
            playerPtr = static_cast<uint8_t*>(g_editPlayer(playerId));
            playerResolved = true;
        }
        const RuleEval ev = EvalRulePrereqs(
            r, playerId, playerPtr != nullptr,
            [&](int32_t civicId) -> bool {
                void* culture = *reinterpret_cast<void* const*>(playerPtr + kOffPlayerCulture);
                return g_hasCivic(culture, civicId) != 0;
            },
            [&](int32_t techId) -> bool {
                void* techs = *reinterpret_cast<void* const*>(playerPtr + kOffPlayerTechs);
                return g_hasTech(techs, techId) != 0;
            });

        if (ev == RuleEval::AbortFalse) {
            return 0;
        }
        if (ev == RuleEval::Match) {
            return 1;
        }
    }
    return 0;
}

class ImprovementTableModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "O(1) pre-indexed Improvement_ValidTerrains & ValidFeatures tables (eliminates per-row CRC32 scans)";
    }
    ModuleDomain Domain() const override { return ModuleDomain::GameCore; }
    int Priority() const override { return 30; }

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgEnable = cfg.GetBool(kMod, "Enable", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
    }

    bool IsEnabled() const override { return g_cfgEnable; }

    bool VerifyTargets(const ModuleContext& ctx, std::string& failReason) override {
        if (!ctx.image.isGameCoreXP2) {
            failReason = "not GameCore_XP2";
            return false;
        }
        std::string f;
        bool ok = true;
        ok &= VerifyPrologue(ctx.image, kP_IT_ValidFeature, &f);
        ok &= VerifyPrologue(ctx.image, kP_IT_CanHaveImprov, &f);
        ok &= VerifyPrologue(ctx.image, kP_IT_EditValidPlayer, &f);
        ok &= VerifyPrologue(ctx.image, kP_EditPlayer, &f);
        ok &= VerifyPrologue(ctx.image, kP_IT_HasCivic, &f);
        ok &= VerifyPrologue(ctx.image, kP_IT_HasTech, &f);
        ok &= VerifyPrologue(ctx.image, kP_IT_ValidAdjRes, &f);
        ok &= VerifyPrologue(ctx.image, kP_DF_Find18, &f);
        ok &= VerifyPrologue(ctx.image, kP_DF_Find1C, &f);
        ok &= VerifySite(ctx.image, "IT_ValidTerrainLoop", &f);
        ok &= VerifySite(ctx.image, "IT_CanHaveEpilogue", &f);
        ok &= VerifyRel(ctx.image, "IT_VtGetValidTerrains", &f);
        ok &= VerifyRel(ctx.image, "IT_VtGetTerrains", &f);
        ok &= VerifyRel(ctx.image, "IT_VtGetImprovements", &f);
        ok &= VerifyRel(ctx.image, "IT_VtGetCivics", &f);
        ok &= VerifyRel(ctx.image, "IT_VtGetTechs", &f);
        ok &= VerifyRel(ctx.image, "IT_VtHasCivic", &f);
        ok &= VerifyRel(ctx.image, "IT_VtHasTech", &f);
        ok &= VerifyRel(ctx.image, "IT_VtValidAdjRes", &f);
        ok &= VerifyRel(ctx.image, "IT_VfGetFeatures", &f);
        ok &= VerifyRel(ctx.image, "IT_VfGetValidFeatures", &f);
        if (!ok) {
            failReason = "ImprovementTableFast:" + f;
        }
        return ok;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        g_vtTable.Reset();
        g_vfTable.Reset();
        g_vtPatched = false;

        g_getValidTerrains = reinterpret_cast<FnGetDefs>(ctx.image.MutPtr(kRvaGetValidTerrains));
        g_getTerrains      = reinterpret_cast<FnGetDefs>(ctx.image.MutPtr(kRvaGetTerrains));
        g_getImprovements  = reinterpret_cast<FnGetDefs>(ctx.image.MutPtr(kRvaGetImprovements));
        g_getValidFeatures = reinterpret_cast<FnGetDefs>(ctx.image.MutPtr(kRvaGetValidFeatures));
        g_getFeatures      = reinterpret_cast<FnGetDefs>(ctx.image.MutPtr(kRvaGetFeatures));
        g_getCivics        = reinterpret_cast<FnGetDefs>(ctx.image.MutPtr(kRvaGetCivics));
        g_getTechs         = reinterpret_cast<FnGetDefs>(ctx.image.MutPtr(kRvaGetTechs));
        g_find18           = reinterpret_cast<FnDefFind>(ctx.image.MutPtr(kPrologues[kP_DF_Find18].rva));
        g_find1C           = reinterpret_cast<FnDefFind>(ctx.image.MutPtr(kPrologues[kP_DF_Find1C].rva));
        g_editValidPlayer  = reinterpret_cast<FnEditPlayer>(ctx.image.MutPtr(kPrologues[kP_IT_EditValidPlayer].rva));
        g_editPlayer       = reinterpret_cast<FnEditPlayer>(ctx.image.MutPtr(kPrologues[kP_EditPlayer].rva));
        g_hasCivic         = reinterpret_cast<FnHasCivic>(ctx.image.MutPtr(kPrologues[kP_IT_HasCivic].rva));
        g_hasTech          = reinterpret_cast<FnHasTech>(ctx.image.MutPtr(kPrologues[kP_IT_HasTech].rva));
        g_validAdjRes      = reinterpret_cast<FnValidAdjRes>(ctx.image.MutPtr(kPrologues[kP_IT_ValidAdjRes].rva));

        std::string reason;
        bool okVf = ctx.mux->InstallExclusive(
            ctx.image.MutPtr(kPrologues[kP_IT_ValidFeature].rva),
            reinterpret_cast<void*>(&Detour_ValidFeature),
            reinterpret_cast<void**>(&g_origValidFeature), kMod, &reason);

        // Build 26-byte patch at 0x25b748 replacing the ValidTerrain O(N) CRC32 scan loop:
        //   mov rcx, rbp               ; 48 89 E9
        //   mov edx, r12d              ; 44 89 E2
        //   mov r8, r15                ; 4D 89 F8
        //   movabs rax, &FastCheckValidTerrain ; 48 B8 <imm64>
        //   call rax                   ; FF D0
        //   jmp 0x25b4c8               ; E9 <rel32>  (returns al directly via epilogue)
        uint8_t stub[26] = {
            0x48, 0x89, 0xE9,
            0x44, 0x89, 0xE2,
            0x4D, 0x89, 0xF8,
            0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,
            0xFF, 0xD0,
            0xE9, 0, 0, 0, 0
        };
        const uintptr_t fnAddr = reinterpret_cast<uintptr_t>(&FastCheckValidTerrain);
        std::memcpy(stub + 11, &fnAddr, sizeof(fnAddr));
        const int32_t relJmp = static_cast<int32_t>(
            static_cast<intptr_t>(kRvaCanHaveEpilogue) - static_cast<intptr_t>(kRvaVtLoopSite + 26));
        std::memcpy(stub + 22, &relJmp, sizeof(relJmp));

        g_vtPatchAddr = ctx.image.MutPtr(kRvaVtLoopSite);
        g_vtPatched = ctx.mux->ApplyPatch(g_vtPatchAddr, stub, sizeof(stub), kMod, &reason);

        if (!okVf && !g_vtPatched) {
            detail = "install failed: " + reason;
            return ModuleStatus::Yielded;
        }

        g_active.store(true, std::memory_order_release);
        char buf[96];
        snprintf(buf, sizeof buf, "active (ValidTerrains=%s, ValidFeatures=%s)",
                 g_vtPatched ? "indexed" : "off", okVf ? "indexed" : "off");
        detail = buf;
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& ctx) override {
        g_active.store(false, std::memory_order_release);
        if (g_vtPatched && g_vtPatchAddr) {
            if (ctx.mux) ctx.mux->RevertPatch(g_vtPatchAddr);
            g_vtPatched = false;
        }
        if (g_log && (g_vtTable.ruleCount > 0 || g_vfTable.ruleCount > 0)) {
            g_log->ModuleSay(kMod, "summary: validTerrainRules=%u validFeatureRules=%u",
                             g_vtTable.ruleCount, g_vfTable.ruleCount);
        }
    }

    void OnProcessExit() noexcept override {
        g_active.store(false, std::memory_order_relaxed);
    }
};

REGISTER_GAMECORE_PERF_MODULE(ImprovementTableModule);

}  // namespace
}  // namespace civ6perf::improvement_table_fast
