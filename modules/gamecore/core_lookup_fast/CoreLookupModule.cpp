// CoreLookupModule - Lock-free O(1) lookup accelerators for hot GameCore_XP2 queries:
//   1) Map::Terrain::CoastalLowlandDataModel::{GetCoastalLowLand, GetCoastalLowlandType,
//        IsFlooded, IsProtected, IsSubmerged} (0x738e70, 0x738ea0, 0x7392e0, 0x7393d0, 0x739400):
//        Replaces O(N) linear scans over all coastal lowland plots with a single shared O(1)
//        plotIdx -> entry index (zero extra memory) while always reading live entry fields.
//   2) Game::Techs::GetTechNode (0x1c8b00):
//        Replaces the O(N) fallback linear scan on non-identity tech/civic tables with an O(1)
//        flat index while returning the live TechNode*.
//   3) Player::Techs::HasTech (0x333ea0) & Player::Culture::HasCivic (0x281950):
//        Fast-false short-circuits reading m_abHasTech[techId] (+0x138/+0x148) and
//        m_abHasCivic[civicId] (+0x358/+0x368) BEFORE calling Game::*::Edit() -> HasTech()
//        -> GetTechNode() (eliminates ~90% of calls).
//   4) Configuration::Player::Instance::{GetCivilizationLevelTypeID, GetCivilizationTypeID,
//        GetLeaderTypeID} (0x169cc0, 0x169db0, 0x169ff0):
//        Lock-free seqlock per-turn cache eliminating repeated TypedVariantMap::FindVariant calls
//        inside Player::IsMajor, IsBonusValid, and CulturalIdentity loyalty scans.
//
// Strictly behavior-preserving (AffectsSavedGames=0):
//   - Zero heap allocations, zero background threads, zero locks, zero static destructors.
//   - Supports Verify=N shadow verification against vanilla functions.

#ifndef CIV6_PLUGIN_GAMECORE
#define CIV6_PLUGIN_GAMECORE
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "../GameCoreTargets.h"
#include "CoreLookupCore.h"

#include <atomic>
#include <cstdio>
#include <string>

namespace civ6perf::core_lookup_fast {

namespace {

using namespace civ6perf::gamecore;

typedef const void*(__fastcall* FnGetCoastalLowLand)(const void* self, int32_t plotIdx);
typedef int32_t(__fastcall* FnGetCoastalLowlandType)(const void* self, int32_t plotIdx);
typedef uint8_t(__fastcall* FnCoastalBool)(const void* self, int32_t plotIdx);
typedef const void*(__fastcall* FnGetTechNode)(const void* self, int32_t id);
typedef uint8_t(__fastcall* FnPlayerHasFlag)(const void* self, int32_t id);
typedef int32_t(__fastcall* FnCfgPlayerGetId)(const void* cfgPlayer);

static constexpr const char* kMod = "CoreLookupFast";

// Verified struct offsets from GameCore_XP2_FinalRelease.dll disassembly & symdb AOBs:
static constexpr size_t   kOffCoastalBegin     = civ6_xp2_abi::lowland::kVecBegin;
static constexpr size_t   kOffCoastalEnd       = civ6_xp2_abi::lowland::kVecEnd;
static constexpr size_t   kOffTechNodesBegin   = 0xb8;
static constexpr size_t   kOffTechNodesEnd     = 0xc0;
static constexpr size_t   kOffPlayerTechArr    = civ6_xp2_abi::player::kHasTechArr;
static constexpr size_t   kOffPlayerTechCount  = civ6_xp2_abi::player::kHasTechCount;
static constexpr size_t   kOffPlayerCivicArr   = civ6_xp2_abi::player::kHasCivicArr;
static constexpr size_t   kOffPlayerCivicCount = civ6_xp2_abi::player::kHasCivicCount;
static constexpr uint32_t kMaxDirectCivicCount = 0x800u;  // Types::GetIndex_8 direct-index bound (<= 0x7ff)
static constexpr size_t   kOffCfgVariantMap    = 0x10;

static Logger* g_log = nullptr;
static bool g_cfgEnable = true;
static int g_cfgVerify = 0;

static std::atomic<bool> g_active{false};
static std::atomic<int64_t> g_verifyRemaining{0};
static std::atomic<uint64_t> g_verifyMismatches{0};

static void* const volatile* g_ppCurrentGame = nullptr;

static FnGetCoastalLowLand     g_origGetCoastalLowLand = nullptr;
static FnGetCoastalLowlandType g_origGetCoastalLowlandType = nullptr;
static FnCoastalBool           g_origIsFlooded = nullptr;
static FnCoastalBool           g_origIsProtected = nullptr;
static FnCoastalBool           g_origIsSubmerged = nullptr;
static FnGetTechNode           g_origGetTechNode = nullptr;
static FnPlayerHasFlag         g_origPlayerHasTech = nullptr;
static FnPlayerHasFlag         g_origPlayerHasCivic = nullptr;
static FnCfgPlayerGetId        g_origCfgCivLevel = nullptr;
static FnCfgPlayerGetId        g_origCfgCivType = nullptr;
static FnCfgPlayerGetId        g_origCfgLeaderType = nullptr;

// Trivially destructible POD globals (zero atexit destructors).
static CoastalLowlandIndex<32768> g_floodIdx{};
static TechNodeIndex<4, 1024>     g_techNodeIdx{};
static PlayerConfigTurnCache<256> g_civLevelCache{};
static PlayerConfigTurnCache<256> g_civTypeCache{};
static PlayerConfigTurnCache<256> g_leaderTypeCache{};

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

static const void* __fastcall Detour_GetCoastalLowLand(const void* self, int32_t plotIdx) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) || !self, 0)) {
        return g_origGetCoastalLowLand(self, plotIdx);
    }
    const auto* sb = static_cast<const uint8_t*>(self);
    const uint8_t* begin = *reinterpret_cast<const uint8_t* const*>(sb + kOffCoastalBegin);
    const uint8_t* end   = *reinterpret_cast<const uint8_t* const*>(sb + kOffCoastalEnd);

    const uint8_t* entry = nullptr;
    if (__builtin_expect(g_floodIdx.LookupEntry(self, begin, end, plotIdx, &entry), 1)) {
        if (__builtin_expect(g_verifyRemaining.load(std::memory_order_relaxed) > 0, 0) &&
            ConsumeVerifyBudget()) {
            const void* actual = g_origGetCoastalLowLand(self, plotIdx);
            if (actual != static_cast<const void*>(entry)) {
                g_verifyMismatches.fetch_add(1, std::memory_order_relaxed);
                return actual;
            }
        }
        return entry;
    }
    return g_origGetCoastalLowLand(self, plotIdx);
}

static int32_t __fastcall Detour_GetCoastalLowlandType(const void* self, int32_t plotIdx) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) || !self, 0)) {
        return g_origGetCoastalLowlandType(self, plotIdx);
    }
    const auto* sb = static_cast<const uint8_t*>(self);
    const uint8_t* begin = *reinterpret_cast<const uint8_t* const*>(sb + kOffCoastalBegin);
    const uint8_t* end   = *reinterpret_cast<const uint8_t* const*>(sb + kOffCoastalEnd);

    int32_t res = -1;
    if (__builtin_expect(g_floodIdx.LookupType(self, begin, end, plotIdx, &res), 1)) {
        if (__builtin_expect(g_verifyRemaining.load(std::memory_order_relaxed) > 0, 0) &&
            ConsumeVerifyBudget()) {
            const int32_t actual = g_origGetCoastalLowlandType(self, plotIdx);
            if (actual != res) {
                g_verifyMismatches.fetch_add(1, std::memory_order_relaxed);
                return actual;
            }
        }
        return res;
    }
    return g_origGetCoastalLowlandType(self, plotIdx);
}

static uint8_t __fastcall Detour_IsFlooded(const void* self, int32_t plotIdx) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) || !self, 0)) {
        return g_origIsFlooded(self, plotIdx);
    }
    const auto* sb = static_cast<const uint8_t*>(self);
    const uint8_t* begin = *reinterpret_cast<const uint8_t* const*>(sb + kOffCoastalBegin);
    const uint8_t* end   = *reinterpret_cast<const uint8_t* const*>(sb + kOffCoastalEnd);

    uint8_t res = 0;
    if (__builtin_expect(g_floodIdx.Lookup(self, begin, end, plotIdx, &res), 1)) {
        if (__builtin_expect(g_verifyRemaining.load(std::memory_order_relaxed) > 0, 0) &&
            ConsumeVerifyBudget()) {
            const uint8_t actual = g_origIsFlooded(self, plotIdx);
            if ((actual != 0) != (res != 0)) {
                g_verifyMismatches.fetch_add(1, std::memory_order_relaxed);
                return actual;
            }
        }
        return res;
    }
    return g_origIsFlooded(self, plotIdx);
}

static uint8_t __fastcall Detour_IsProtected(const void* self, int32_t plotIdx) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) || !self, 0)) {
        return g_origIsProtected(self, plotIdx);
    }
    const auto* sb = static_cast<const uint8_t*>(self);
    const uint8_t* begin = *reinterpret_cast<const uint8_t* const*>(sb + kOffCoastalBegin);
    const uint8_t* end   = *reinterpret_cast<const uint8_t* const*>(sb + kOffCoastalEnd);

    uint8_t res = 0;
    if (__builtin_expect(g_floodIdx.LookupProtected(self, begin, end, plotIdx, &res), 1)) {
        if (__builtin_expect(g_verifyRemaining.load(std::memory_order_relaxed) > 0, 0) &&
            ConsumeVerifyBudget()) {
            const uint8_t actual = g_origIsProtected(self, plotIdx);
            if ((actual != 0) != (res != 0)) {
                g_verifyMismatches.fetch_add(1, std::memory_order_relaxed);
                return actual;
            }
        }
        return res;
    }
    return g_origIsProtected(self, plotIdx);
}

static uint8_t __fastcall Detour_IsSubmerged(const void* self, int32_t plotIdx) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) || !self, 0)) {
        return g_origIsSubmerged(self, plotIdx);
    }
    const auto* sb = static_cast<const uint8_t*>(self);
    const uint8_t* begin = *reinterpret_cast<const uint8_t* const*>(sb + kOffCoastalBegin);
    const uint8_t* end   = *reinterpret_cast<const uint8_t* const*>(sb + kOffCoastalEnd);

    uint8_t res = 0;
    if (__builtin_expect(g_floodIdx.LookupSubmerged(self, begin, end, plotIdx, &res), 1)) {
        if (__builtin_expect(g_verifyRemaining.load(std::memory_order_relaxed) > 0, 0) &&
            ConsumeVerifyBudget()) {
            const uint8_t actual = g_origIsSubmerged(self, plotIdx);
            if ((actual != 0) != (res != 0)) {
                g_verifyMismatches.fetch_add(1, std::memory_order_relaxed);
                return actual;
            }
        }
        return res;
    }
    return g_origIsSubmerged(self, plotIdx);
}

static const void* __fastcall Detour_GetTechNode(const void* self, int32_t id) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) || !self, 0)) {
        return g_origGetTechNode(self, id);
    }
    const auto* sb = static_cast<const uint8_t*>(self);
    const uint8_t* begin = *reinterpret_cast<const uint8_t* const*>(sb + kOffTechNodesBegin);
    const uint8_t* end   = *reinterpret_cast<const uint8_t* const*>(sb + kOffTechNodesEnd);

    const uint8_t* node = nullptr;
    if (__builtin_expect(g_techNodeIdx.Lookup(self, begin, end, id, &node), 1)) {
        if (__builtin_expect(g_verifyRemaining.load(std::memory_order_relaxed) > 0, 0) &&
            ConsumeVerifyBudget()) {
            const void* actual = g_origGetTechNode(self, id);
            if (actual != static_cast<const void*>(node)) {
                g_verifyMismatches.fetch_add(1, std::memory_order_relaxed);
                return actual;
            }
        }
        return node;
    }
    return g_origGetTechNode(self, id);
}

static uint8_t __fastcall Detour_PlayerHasTech(const void* self, int32_t techId) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) || !self, 0)) {
        return g_origPlayerHasTech(self, techId);
    }
    if (__builtin_expect(
            CheckPlayerBoolFastFalse(self, techId, kOffPlayerTechArr, kOffPlayerTechCount) ==
                FastBoolResult::KnownFalse,
            1)) {
        if (__builtin_expect(g_verifyRemaining.load(std::memory_order_relaxed) > 0, 0) &&
            ConsumeVerifyBudget()) {
            const uint8_t actual = g_origPlayerHasTech(self, techId);
            if (actual != 0) {
                g_verifyMismatches.fetch_add(1, std::memory_order_relaxed);
                return actual;
            }
        }
        return 0;
    }
    return g_origPlayerHasTech(self, techId);
}

static uint8_t __fastcall Detour_PlayerHasCivic(const void* self, int32_t civicId) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) || !self, 0)) {
        return g_origPlayerHasCivic(self, civicId);
    }
    if (__builtin_expect(
            CheckPlayerBoolFastFalse(self, civicId, kOffPlayerCivicArr, kOffPlayerCivicCount,
                                     kMaxDirectCivicCount) == FastBoolResult::KnownFalse,
            1)) {
        if (__builtin_expect(g_verifyRemaining.load(std::memory_order_relaxed) > 0, 0) &&
            ConsumeVerifyBudget()) {
            const uint8_t actual = g_origPlayerHasCivic(self, civicId);
            if (actual != 0) {
                g_verifyMismatches.fetch_add(1, std::memory_order_relaxed);
                return actual;
            }
        }
        return 0;
    }
    return g_origPlayerHasCivic(self, civicId);
}

template <PlayerConfigTurnCache<256>& Cache>
inline int32_t CachedCfgPlayerGetId(const void* cfgPlayer, FnCfgPlayerGetId origFn) noexcept {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) || !cfgPlayer || !g_ppCurrentGame, 0)) {
        return origFn(cfgPlayer);
    }
    const char* game = static_cast<const char*>(*g_ppCurrentGame);
    if (__builtin_expect(!game, 0)) {
        return origFn(cfgPlayer);
    }
    const int32_t turn = *reinterpret_cast<const volatile int32_t*>(game + kOffGameTurn);
    if (__builtin_expect(turn < 1, 0)) {
        return origFn(cfgPlayer);
    }
    const uintptr_t cp = reinterpret_cast<uintptr_t>(cfgPlayer);
    const uintptr_t vm = *reinterpret_cast<const uintptr_t*>(
        static_cast<const uint8_t*>(cfgPlayer) + kOffCfgVariantMap);
    const uintptr_t gp = reinterpret_cast<uintptr_t>(game);

    int32_t cached = 0;
    if (__builtin_expect(Cache.Find(cp, vm, gp, turn, &cached), 1)) {
        if (__builtin_expect(g_verifyRemaining.load(std::memory_order_relaxed) > 0, 0) &&
            ConsumeVerifyBudget()) {
            const int32_t actual = origFn(cfgPlayer);
            if (actual != cached) {
                g_verifyMismatches.fetch_add(1, std::memory_order_relaxed);
                return actual;
            }
        }
        return cached;
    }

    const int32_t res = origFn(cfgPlayer);
    Cache.Store(cp, vm, gp, turn, res);
    return res;
}

static int32_t __fastcall Detour_CfgCivLevel(const void* cfgPlayer) {
    return CachedCfgPlayerGetId<g_civLevelCache>(cfgPlayer, g_origCfgCivLevel);
}
static int32_t __fastcall Detour_CfgCivType(const void* cfgPlayer) {
    return CachedCfgPlayerGetId<g_civTypeCache>(cfgPlayer, g_origCfgCivType);
}
static int32_t __fastcall Detour_CfgLeaderType(const void* cfgPlayer) {
    return CachedCfgPlayerGetId<g_leaderTypeCache>(cfgPlayer, g_origCfgLeaderType);
}

class CoreLookupModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "O(1) CoastalLowland getters (5x), TechNode index, fast-false HasTech/HasCivic, and PlayerConfig ID caches";
    }
    ModuleDomain Domain() const override { return ModuleDomain::GameCore; }
    int Priority() const override { return 28; }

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
        ok &= VerifyPrologue(ctx.image, kP_CL_GetCoastalLowLand, &f);
        ok &= VerifyPrologue(ctx.image, kP_CL_GetCoastalLowlandType, &f);
        ok &= VerifyPrologue(ctx.image, kP_CL_IsFlooded, &f);
        ok &= VerifyPrologue(ctx.image, kP_CL_IsProtected, &f);
        ok &= VerifyPrologue(ctx.image, kP_CL_IsSubmerged, &f);
        ok &= VerifyPrologue(ctx.image, kP_CL_GetTechNode, &f);
        ok &= VerifyPrologue(ctx.image, kP_IT_HasTech, &f);
        ok &= VerifyPrologue(ctx.image, kP_IT_HasCivic, &f);
        ok &= VerifySite(ctx.image, "CL_HasCivicCount", &f);
        ok &= VerifySite(ctx.image, "CL_HasCivicArr", &f);
        ok &= VerifyPrologue(ctx.image, kP_CL_CfgGetCivLevel, &f);
        ok &= VerifyPrologue(ctx.image, kP_CL_CfgGetCivType, &f);
        ok &= VerifyPrologue(ctx.image, kP_CL_CfgGetLeaderType, &f);
        g_ppCurrentGame = VerifyCurrentGamePtr(ctx.image);
        if (!g_ppCurrentGame) {
            ok = false;
            f += (f.empty() ? "" : ",") + std::string("CurrentGamePtr");
        }
        if (!ok) {
            failReason = "CoreLookupFast:" + f;
        }
        return ok;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        g_floodIdx.Reset();
        g_techNodeIdx.Reset();
        g_civLevelCache.Reset();
        g_civTypeCache.Reset();
        g_leaderTypeCache.Reset();
        g_verifyMismatches.store(0, std::memory_order_relaxed);

        int hooked = 0;
        std::string reason;
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CL_GetCoastalLowLand].rva),
                reinterpret_cast<void*>(&Detour_GetCoastalLowLand),
                reinterpret_cast<void**>(&g_origGetCoastalLowLand), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CL_GetCoastalLowlandType].rva),
                reinterpret_cast<void*>(&Detour_GetCoastalLowlandType),
                reinterpret_cast<void**>(&g_origGetCoastalLowlandType), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CL_IsFlooded].rva),
                reinterpret_cast<void*>(&Detour_IsFlooded),
                reinterpret_cast<void**>(&g_origIsFlooded), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CL_IsProtected].rva),
                reinterpret_cast<void*>(&Detour_IsProtected),
                reinterpret_cast<void**>(&g_origIsProtected), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CL_IsSubmerged].rva),
                reinterpret_cast<void*>(&Detour_IsSubmerged),
                reinterpret_cast<void**>(&g_origIsSubmerged), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CL_GetTechNode].rva),
                reinterpret_cast<void*>(&Detour_GetTechNode),
                reinterpret_cast<void**>(&g_origGetTechNode), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_IT_HasTech].rva),
                reinterpret_cast<void*>(&Detour_PlayerHasTech),
                reinterpret_cast<void**>(&g_origPlayerHasTech), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_IT_HasCivic].rva),
                reinterpret_cast<void*>(&Detour_PlayerHasCivic),
                reinterpret_cast<void**>(&g_origPlayerHasCivic), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CL_CfgGetCivLevel].rva),
                reinterpret_cast<void*>(&Detour_CfgCivLevel),
                reinterpret_cast<void**>(&g_origCfgCivLevel), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CL_CfgGetCivType].rva),
                reinterpret_cast<void*>(&Detour_CfgCivType),
                reinterpret_cast<void**>(&g_origCfgCivType), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_CL_CfgGetLeaderType].rva),
                reinterpret_cast<void*>(&Detour_CfgLeaderType),
                reinterpret_cast<void**>(&g_origCfgLeaderType), kMod, &reason)) {
            ++hooked;
        }

        if (hooked == 0) {
            detail = "yielded: " + reason;
            return ModuleStatus::Yielded;
        }

        g_active.store(true, std::memory_order_release);
        char buf[96];
        snprintf(buf, sizeof buf, "active (%d/11 hooks, Verify=%d)", hooked, g_cfgVerify);
        detail = buf;
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        g_active.store(false, std::memory_order_release);
        if (g_log && g_verifyMismatches.load(std::memory_order_relaxed) > 0) {
            g_log->ModuleSay(kMod, "WARNING: verifyMismatches=%llu",
                             static_cast<unsigned long long>(g_verifyMismatches.load(std::memory_order_relaxed)));
        }
    }

    void OnProcessExit() noexcept override {
        g_active.store(false, std::memory_order_relaxed);
    }
};

REGISTER_GAMECORE_PERF_MODULE(CoreLookupModule);

}  // namespace
}  // namespace civ6perf::core_lookup_fast
