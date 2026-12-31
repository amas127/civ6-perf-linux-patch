// WorldCongressFixModule - Guards against 3 verified vanilla Gathering Storm World Congress
// null/empty-vector crash paths in GameCore_XP2_FinalRelease.dll:
//   1) Congress::ResolutionGovernmentTarget::SetPlayerChoiceToDefault (0x3d02e0)
//   2) Congress::Resolution::CalculateWinningPlayer (0x3c5810)
//   3) Congress::Manager::ApplyResolution (0x3bb380)
//
// Zero runtime overhead outside World Congress resolution turns, zero gameplay changes on
// valid resolutions, AffectsSavedGames=0.

#ifndef CIV6_PLUGIN_GAMECORE
#define CIV6_PLUGIN_GAMECORE
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "../GameCoreTargets.h"
#include "civ6_xp2_abi/GameCoreXP2Rvas.h"
#include "WorldCongressFixCore.h"

#include <atomic>
#include <cstdio>
#include <string>

namespace civ6perf::world_congress_fix {

namespace {

using namespace civ6perf::gamecore;

typedef int32_t(__fastcall* FnCalcWinningPlayer)(void* res);
typedef void(__fastcall* FnApplyResolution)(void* mgr, void* res);
typedef void(__fastcall* FnGovSetDefault)(void* targetObj, int32_t playerId);
typedef void*(__fastcall* FnGetPlayerMgr)();
typedef int32_t(__fastcall* FnGetChosenTargetIndices)(const void* targetObj, int32_t* outIndices);

static constexpr const char* kMod = "WorldCongressFix";
static constexpr uintptr_t kRvaGetPlayerMgr = civ6_xp2_abi::rva::kPlayerMgrGetInstance;

static Logger* g_log = nullptr;
static bool g_cfgEnable = true;
static std::atomic<bool> g_active{false};

static FnCalcWinningPlayer g_origCalcWin = nullptr;
static FnApplyResolution   g_origApplyRes = nullptr;
static FnGovSetDefault     g_origGovSetDefault = nullptr;
static FnGetPlayerMgr      g_getPlayerMgr = nullptr;

static std::atomic<uint64_t> g_sanitizedVotes{0};
static std::atomic<uint64_t> g_emptyTargetSuppressed{0};
static std::atomic<uint64_t> g_abortedCalcWin{0};
static std::atomic<uint64_t> g_skippedApply{0};
static std::atomic<uint64_t> g_guardedGovDefault{0};

static uint64_t GetAliveMajorMask() noexcept {
    if (!g_getPlayerMgr) return ~0ULL;  // fail-open (never falsely abort if helper unavailable)
    const auto* mgr = static_cast<const uint8_t*>(g_getPlayerMgr());
    if (!mgr) return 0ULL;
    const auto* begin = *reinterpret_cast<const int32_t* const*>(mgr + kOffPmAliveBegin);
    const auto* end   = *reinterpret_cast<const int32_t* const*>(mgr + kOffPmAliveEnd);
    if (!begin || !end || end <= begin) return 0ULL;
    uint64_t mask = 0ULL;
    for (const int32_t* p = begin; p < end; ++p) {
        const int32_t pid = *p;
        if (pid >= 0 && static_cast<size_t>(pid) < kMaxPlayers) {
            mask |= (1ULL << static_cast<uint32_t>(pid));
        }
    }
    return mask;
}

static int32_t __fastcall Detour_CalcWinningPlayer(void* res) {
    if (g_active.load(std::memory_order_relaxed) && res) {
        const auto* base = static_cast<const uint8_t*>(res);
        const void* targetObj = *reinterpret_cast<const void* const*>(base + kOffResTargetPtr);
        int32_t tgtIdx[kMaxPlayers];
        for (size_t i = 0; i < kMaxPlayers; ++i) tgtIdx[i] = -1;
        int32_t numTargets = 0;
        if (targetObj) {
            void* const* vtbl = *reinterpret_cast<void* const* const*>(targetObj);
            if (vtbl && vtbl[kResTargetVtblGetChosen]) {
                auto fnGetChosen = reinterpret_cast<FnGetChosenTargetIndices>(vtbl[kResTargetVtblGetChosen]);
                numTargets = fnGetChosen(targetObj, tgtIdx);
            }
        }
        const uint64_t aliveMask = GetAliveMajorMask();
        CalcWinPrepStats st{};
        const bool abort = PrepareCalcWinningPlayer(res, targetObj, numTargets, tgtIdx, aliveMask, &st);
        if (st.sanitizedVotes > 0u) {
            g_sanitizedVotes.fetch_add(st.sanitizedVotes, std::memory_order_relaxed);
        }
        if (st.emptyTargetSuppressed > 0u) {
            g_emptyTargetSuppressed.fetch_add(st.emptyTargetSuppressed, std::memory_order_relaxed);
        }
        if (abort) {
            g_abortedCalcWin.fetch_add(1, std::memory_order_relaxed);
            return -1;
        }
    }
    return g_origCalcWin(res);
}

static void __fastcall Detour_ApplyResolution(void* mgr, void* res) {
    if (g_active.load(std::memory_order_relaxed) && ShouldSkipApplyResolution(res)) {
        g_skippedApply.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_origApplyRes(mgr, res);
}

static void __fastcall Detour_GovSetDefault(void* targetObj, int32_t playerId) {
    if (g_active.load(std::memory_order_relaxed) && GuardGovSetDefault(targetObj, playerId)) {
        g_guardedGovDefault.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_origGovSetDefault(targetObj, playerId);
}

class WorldCongressFixModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "Null/empty-vector crash guards for Gathering Storm World Congress resolution processing";
    }
    ModuleDomain Domain() const override { return ModuleDomain::GameCore; }
    int Priority() const override { return 20; }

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
        ok &= VerifyPrologue(ctx.image, kP_WC_CalcWinningPlayer, &f);
        ok &= VerifyPrologue(ctx.image, kP_WC_ApplyResolution, &f);
        ok &= VerifyPrologue(ctx.image, kP_WC_GovSetDefault, &f);
        ok &= VerifyRel(ctx.image, "WC_CalcWinGetPlayerMgr", &f);
        if (!ok) {
            failReason = "WorldCongressFix:" + f;
        }
        return ok;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        g_getPlayerMgr = reinterpret_cast<FnGetPlayerMgr>(ctx.image.MutPtr(kRvaGetPlayerMgr));
        g_sanitizedVotes.store(0, std::memory_order_relaxed);
        g_emptyTargetSuppressed.store(0, std::memory_order_relaxed);
        g_abortedCalcWin.store(0, std::memory_order_relaxed);
        g_skippedApply.store(0, std::memory_order_relaxed);
        g_guardedGovDefault.store(0, std::memory_order_relaxed);

        int hooked = 0;
        std::string reason;
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_WC_CalcWinningPlayer].rva),
                reinterpret_cast<void*>(&Detour_CalcWinningPlayer),
                reinterpret_cast<void**>(&g_origCalcWin), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_WC_ApplyResolution].rva),
                reinterpret_cast<void*>(&Detour_ApplyResolution),
                reinterpret_cast<void**>(&g_origApplyRes), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_WC_GovSetDefault].rva),
                reinterpret_cast<void*>(&Detour_GovSetDefault),
                reinterpret_cast<void**>(&g_origGovSetDefault), kMod, &reason)) {
            ++hooked;
        }

        if (hooked == 0) {
            detail = "yielded: " + reason;
            return ModuleStatus::Yielded;
        }

        g_active.store(true, std::memory_order_release);
        char buf[64];
        snprintf(buf, sizeof buf, "active (%d/3 guards)", hooked);
        detail = buf;
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        g_active.store(false, std::memory_order_release);
        const uint64_t sv = g_sanitizedVotes.load(std::memory_order_relaxed);
        const uint64_t es = g_emptyTargetSuppressed.load(std::memory_order_relaxed);
        const uint64_t ac = g_abortedCalcWin.load(std::memory_order_relaxed);
        const uint64_t sa = g_skippedApply.load(std::memory_order_relaxed);
        const uint64_t gg = g_guardedGovDefault.load(std::memory_order_relaxed);
        if (g_log && (sv > 0 || es > 0 || ac > 0 || sa > 0 || gg > 0)) {
            g_log->ModuleSay(kMod,
                             "prevented crash edge cases: sanitizedVotes=%llu emptyTargetSuppressed=%llu abortedCalcWin=%llu skippedApply=%llu guardedDefault=%llu",
                             static_cast<unsigned long long>(sv),
                             static_cast<unsigned long long>(es),
                             static_cast<unsigned long long>(ac),
                             static_cast<unsigned long long>(sa),
                             static_cast<unsigned long long>(gg));
        }
    }

    void OnProcessExit() noexcept override {
        g_active.store(false, std::memory_order_relaxed);
    }
};

REGISTER_GAMECORE_PERF_MODULE(WorldCongressFixModule);

}  // namespace
}  // namespace civ6perf::world_congress_fix
