// ProfilerModule - Lightweight GameCore_XP2 hotspot profiler (Enable=1 dev default).
//
// Hooks curated high-level turn / AI / AI-job / GameEffects / Pathfinder / Lua functions
// via HookMux (at low priority so optimization modules always take precedence) and logs
// per-turn and session Top-N hotspot summaries to Civ6PerfLinux_GameCore.log.

#ifndef CIV6_PLUGIN_GAMECORE
#define CIV6_PLUGIN_GAMECORE
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "core/Telemetry.h"
#include "ProfilerStats.h"
#include "ProfilerTargets.h"

#include <atomic>
#include <cstdio>
#include <string>
#include <utility>

#ifndef CIV6PERF_PROFILER_DEFAULT_ENABLE
#define CIV6PERF_PROFILER_DEFAULT_ENABLE 1
#endif

namespace civ6perf::profiler {

namespace {

typedef uintptr_t(__fastcall* FnGeneric)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
typedef bool(__fastcall* FnGeneratePath)(void*, int, int, int, int, int, bool);

static constexpr const char* kMod = "Profiler";
static constexpr bool kDefaultProfilerEnable = (CIV6PERF_PROFILER_DEFAULT_ENABLE != 0);

static Logger* g_log = nullptr;
static std::atomic<bool> g_active{false};
static void* g_orig[kProbeCount] = {};
static ProfilerAggregator<kProbeCount> g_agg{};
static std::atomic<uint64_t> g_turnCount{0};

static bool g_cfgEnable = kDefaultProfilerEnable;
static char g_cfgGroups[128] = "turn,ai,aijob,effects,path,lua";
static int g_cfgTopN = 20;
static bool g_cfgLogEveryTurn = kDefaultProfilerEnable;
// Civ6DllLoader's HookAPI has no runtime RemoveHook/UninstallHook entry; setting
// [Profiler] YieldAiControlHooks=1 skips the 12 kProbeFlagAiControl probes at load
// time so [Profiler] Enable=1 co-exists with civ6-rules regardless of DLL load order.
static bool g_cfgYieldAiControlHooks = false;
static double g_ticksToMs = 0.0;

static void LogHotspotTable(const char* header, const HotspotEntry* rows, size_t n, bool showMax) {
    if (!g_log || n == 0) return;
    g_log->ModuleFileLine(kMod, "%s (top %zu):", header, n);
    for (size_t i = 0; i < n; ++i) {
        const auto& r = rows[i];
        const auto& def = kProbes[r.index];
        if (showMax) {
            g_log->ModuleFileLine(kMod, "  #%zu %-44s [%s] %8.2f ms (%llu calls, max %.2f ms)",
                                  i + 1, def.name, def.group, r.ms,
                                  static_cast<unsigned long long>(r.calls), r.maxMs);
        } else {
            g_log->ModuleFileLine(kMod, "  #%zu %-44s [%s] %8.2f ms (%llu calls)",
                                  i + 1, def.name, def.group, r.ms,
                                  static_cast<unsigned long long>(r.calls));
        }
    }
}

template <size_t Idx>
static uintptr_t __fastcall GenericThunk(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed), 0)) {
        return reinterpret_cast<FnGeneric>(g_orig[Idx])(a, b, c, d);
    }
    const int64_t t0 = Clock::Now();
    const uintptr_t ret = reinterpret_cast<FnGeneric>(g_orig[Idx])(a, b, c, d);
    const int64_t dt = Clock::Now() - t0;
    if (dt > 0) g_agg.Record(Idx, static_cast<uint64_t>(dt));

    if constexpr ((kProbes[Idx].flags & kProbeFlagTurnEnd) != 0) {
        const uint64_t turn = g_turnCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (g_cfgLogEveryTurn && g_log) {
            HotspotEntry top[kProbeCount];
            const size_t limit = static_cast<size_t>(g_cfgTopN > 0 ? g_cfgTopN : 10);
            const size_t n = g_agg.SnapshotTurnTop(kProbeCount, g_ticksToMs, top, limit);
            char hdr[64];
            snprintf(hdr, sizeof hdr, "turn #%llu hotspots", static_cast<unsigned long long>(turn));
            LogHotspotTable(hdr, top, n, false);
        }
    }
    return ret;
}

template <size_t Idx>
static bool __fastcall PathThunk(void* self, int a, int b, int c, int d, int e, bool f) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed), 0)) {
        return reinterpret_cast<FnGeneratePath>(g_orig[Idx])(self, a, b, c, d, e, f);
    }
    const int64_t t0 = Clock::Now();
    const bool ret = reinterpret_cast<FnGeneratePath>(g_orig[Idx])(self, a, b, c, d, e, f);
    const int64_t dt = Clock::Now() - t0;
    if (dt > 0) g_agg.Record(Idx, static_cast<uint64_t>(dt));
    return ret;
}

template <size_t Idx>
constexpr void* MakeDetourPtr() {
    if constexpr ((kProbes[Idx].flags & kProbeFlagPathSig) != 0) {
        return reinterpret_cast<void*>(&PathThunk<Idx>);
    } else {
        return reinterpret_cast<void*>(&GenericThunk<Idx>);
    }
}

template <size_t... Is>
static void* GetDetourTableEntry(size_t idx, std::index_sequence<Is...>) {
    static void* const kTable[kProbeCount] = { MakeDetourPtr<Is>()... };
    return idx < kProbeCount ? kTable[idx] : nullptr;
}

class ProfilerModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "Opt-in GameCore_XP2 per-turn & session Top-N hotspot profiler";
    }
    ModuleDomain Domain() const override { return ModuleDomain::GameCore; }
    int Priority() const override { return 95; }  // Always run after optimization modules.

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgEnable = cfg.GetBool(kMod, "Enable", kDefaultProfilerEnable, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        const std::string groups = cfg.GetString(kMod, "Groups", "turn,ai,aijob,effects,path,lua");
        snprintf(g_cfgGroups, sizeof g_cfgGroups, "%s", groups.c_str());
        g_cfgTopN = cfg.GetInt(kMod, "TopN", 20, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        if (g_cfgTopN < 1) g_cfgTopN = 1;
        if (g_cfgTopN > static_cast<int>(kProbeCount)) g_cfgTopN = static_cast<int>(kProbeCount);
        g_cfgLogEveryTurn = cfg.GetBool(kMod, "LogEveryTurn", kDefaultProfilerEnable, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_cfgYieldAiControlHooks = cfg.GetBool(kMod, "YieldAiControlHooks", false, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
    }

    bool IsEnabled() const override { return g_cfgEnable; }

    bool VerifyTargets(const ModuleContext& ctx, std::string& failReason) override {
        if (!ctx.image.isGameCoreXP2) {
            failReason = "not GameCore_XP2";
            return false;
        }
        size_t matched = 0;
        for (size_t i = 0; i < kProbeCount; ++i) {
            eligible_[i] = false;
            if (!MatchesGroup(g_cfgGroups, kProbes[i].group)) continue;
            if (ShouldSkipProbeForYield(kProbes[i].flags, g_cfgYieldAiControlHooks)) continue;
            const uint8_t* p = ctx.image.Ptr(kProbes[i].rva, kProbes[i].prologueLen);
            if (p && PrologueUsable(p, kProbes[i].prologue, kProbes[i].prologueLen)) {
                eligible_[i] = true;
                ++matched;
            }
        }
        if (matched == 0) {
            failReason = std::string("no matching verified probes for Groups=") + g_cfgGroups;
            return false;
        }
        return true;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        g_agg.ResetAll();
        g_turnCount.store(0, std::memory_order_relaxed);
        const int64_t freq = Clock::Frequency();
        g_ticksToMs = (freq > 0) ? (1000.0 / static_cast<double>(freq)) : 0.0;

        size_t installed = 0;
        size_t yielded = 0;
        size_t yieldedAiControl = 0;
        for (size_t i = 0; i < kProbeCount; ++i) {
            if (ShouldSkipProbeForYield(kProbes[i].flags, g_cfgYieldAiControlHooks)) {
                if (MatchesGroup(g_cfgGroups, kProbes[i].group)) ++yieldedAiControl;
                continue;
            }
            if (!eligible_[i]) continue;
            void* detour = GetDetourTableEntry(i, std::make_index_sequence<kProbeCount>{});
            if (!detour) continue;
            std::string reason;
            if (ctx.mux->InstallExclusive(ctx.image.MutPtr(kProbes[i].rva), detour, &g_orig[i], kMod, &reason)) {
                ++installed;
            } else {
                ++yielded;
            }
        }
        if (installed > 0) {
            g_active.store(true, std::memory_order_release);
        }
        char buf[192];
        if (yieldedAiControl > 0) {
            snprintf(buf, sizeof buf,
                     "active (%zu probes hooked, %zu yielded to optimizers, %zu AI-control yielded, Groups=%s)",
                     installed, yielded, yieldedAiControl, g_cfgGroups);
        } else {
            snprintf(buf, sizeof buf, "active (%zu probes hooked, %zu yielded to optimizers, Groups=%s)",
                     installed, yielded, g_cfgGroups);
        }
        detail = buf;
        return installed > 0 ? ModuleStatus::Active : ModuleStatus::Yielded;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        g_active.store(false, std::memory_order_release);
        if (!g_log) return;
        HotspotEntry top[kProbeCount];
        const size_t limit = static_cast<size_t>(g_cfgTopN > 0 ? g_cfgTopN : 10);
        const size_t n = g_agg.SnapshotTotalTop(kProbeCount, g_ticksToMs, top, limit);
        if (n > 0) {
            char hdr[96];
            snprintf(hdr, sizeof hdr, "session cumulative hotspots (%llu turns)",
                     static_cast<unsigned long long>(g_turnCount.load(std::memory_order_relaxed)));
            LogHotspotTable(hdr, top, n, true);
        }
    }

    void OnProcessExit() noexcept override {
        g_active.store(false, std::memory_order_relaxed);
    }

private:
    bool eligible_[kProbeCount] = {};
};

REGISTER_GAMECORE_PERF_MODULE(ProfilerModule);

}  // namespace
}  // namespace civ6perf::profiler
