// EngineModule - EOS_Platform_Tick throttler + Hybrid CPU P-Core TBB worker affinity pinning.
//
// 1. EOSThrottleMs (default 250; 0=off, -1=skip):
//    Throttles per-frame EOS_Platform_Tick stalls observed under Proton/Wine.
// 2. HybridPCoreAffinity (default 1=DX11-only auto, 2=both DX11+DX12, 0=off):
//    Detects Intel hybrid P-cores via CPUID 0x1A and pins TBB worker threads to P-cores
//    while leaving the main thread unpinned so DXVK/driver threads can use E-cores.

#ifndef CIV6_PLUGIN_GLOBAL
#define CIV6_PLUGIN_GLOBAL
#endif
#include "HookAPI.h"
#include "../../../core/Module.h"
#include "../../../core/Platform.h"
#include "../../../core/Telemetry.h"
#include "../allocator_fast/AllocatorFastApi.h"
#include "EngineTargets.h"

#include <cstdio>
#include <string>

namespace civ6perf::engine {

namespace {

typedef void(__fastcall* FnEosTick)();
typedef DWORD(__fastcall* FnTbbWorker)(void* arg);

static constexpr const char* kMod = "Engine";

static Logger* g_log = nullptr;
static FnEosTick g_origEosTick = nullptr;
static FnTbbWorker g_origTbbWorker = nullptr;

static bool g_cfgEnable = true;
static int g_eosThrottleMs = 250;
static int g_hybridAffinityMode = 1;

static uint64_t g_pCoreMask = 0;
static int g_pCoreCount = 0;
static int g_eCoreCount = 0;

static int64_t g_throttleQpcTicks = 0;
static volatile LONG64 g_lastEosQpc = 0;
static volatile LONG g_tbbWorkersPinned = 0;
static volatile LONG64 g_eosForwarded = 0;
static volatile LONG64 g_eosSkipped = 0;
static volatile LONG64 g_eosForwardTicks = 0;
static volatile LONG g_exiting = 0;

static void __fastcall Detour_EosTick() {
    if (g_exiting) {
        g_origEosTick();
        return;
    }
    if (g_eosThrottleMs < 0) {
        InterlockedIncrement64(&g_eosSkipped);
        return;
    }
    if (g_eosThrottleMs == 0) {
        InterlockedIncrement64(&g_eosForwarded);
        g_origEosTick();
        return;
    }
    const int64_t now = Clock::Now();
    const int64_t prev = InterlockedCompareExchange64(&g_lastEosQpc, 0, 0);
    if (prev == 0 || (now - prev) >= g_throttleQpcTicks) {
        if (InterlockedCompareExchange64(&g_lastEosQpc, now, prev) == prev) {
            const int64_t t0 = Clock::Now();
            g_origEosTick();
            InterlockedAdd64(&g_eosForwardTicks, Clock::Now() - t0);
            InterlockedIncrement64(&g_eosForwarded);
            return;
        }
    }
    InterlockedIncrement64(&g_eosSkipped);
}

static DWORD __fastcall Detour_TbbWorker(void* arg) {
    if (!g_exiting) {
        civ6perf::allocator_fast::NotifyThreadpoolWorker();
        if (g_pCoreMask != 0) {
            SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(g_pCoreMask));
            InterlockedIncrement(&g_tbbWorkersPinned);
        }
    }
    return g_origTbbWorker(arg);
}

class EngineModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "EOS_Platform_Tick throttler + Hybrid P-core TBB worker affinity pinning";
    }
    ModuleDomain Domain() const override { return ModuleDomain::Global; }
    int Priority() const override { return 50; }

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgEnable = cfg.GetBool(kMod, "Enable", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_eosThrottleMs = cfg.GetInt(kMod, "EOSThrottleMs", 250, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_hybridAffinityMode = cfg.GetInt(kMod, "HybridPCoreAffinity", 1, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_throttleQpcTicks = (g_eosThrottleMs > 0) ? (Clock::Frequency() * g_eosThrottleMs) / 1000 : 0;
    }

    bool IsEnabled() const override { return g_cfgEnable; }

    bool VerifyTargets(const ModuleContext& ctx, std::string& failReason) override {
        tg_ = ctx.image.isDx12 ? &kTargetsDX12 : ctx.image.isDx11 ? &kTargetsDX11 : nullptr;
        if (!tg_) {
            failReason = "unknown executable";
            return false;
        }
        eosVerified_ = false;
        tbbVerified_ = false;

        // 1. Verify EOS target if throttling is requested.
        if (g_eosThrottleMs != 0) {
            const uint8_t* tickAddr = ctx.image.Ptr(tg_->tickRva, tg_->tickSpan);
            const uint8_t* eosAddr = ctx.image.Ptr(tg_->eosThunkRva, sizeof(kEosThunkBytes));
            const uint8_t* nbrAddr = ctx.image.Ptr(tg_->eosThunkRva + kEosNeighborOffset, sizeof(kEosNeighborBytes));
            const bool tickOk = tickAddr && PrologueUsable(tickAddr, kTickPrologue, sizeof(kTickPrologue));
            const bool callOk = tickOk && eosAddr && FindRel32CallTo(tickAddr, tg_->tickSpan, eosAddr);
            const bool eosOk  = callOk && MaskedMatch(eosAddr, kEosThunkBytes, kEosThunkMask, sizeof(kEosThunkBytes));
            const bool nbrOk  = eosOk && nbrAddr && memcmp(nbrAddr, kEosNeighborBytes, sizeof(kEosNeighborBytes)) == 0;
            eosVerified_ = nbrOk;
            if (!eosVerified_) {
                char buf[96];
                snprintf(buf, sizeof buf, "EOS(tick=%d call=%d eos=%d nbr=%d)", tickOk, callOk, eosOk, nbrOk);
                failReason += (failReason.empty() ? "" : ", ") + std::string(buf);
            }
        }

        // 2. Detect hybrid CPU & verify TBB worker if pinning OR AllocatorFast threadpool hint is needed.
        g_pCoreMask = 0;
        g_pCoreCount = 0;
        g_eCoreCount = 0;
        wantTbbPin_ = (g_hybridAffinityMode >= 2) || (g_hybridAffinityMode == 1 && ctx.image.isDx11);
        if (wantTbbPin_) {
            DWORD_PTR procMask = 0, sysMask = 0;
            if (GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask)) {
                g_pCoreMask = DetectHybridPCoreMask(static_cast<uint64_t>(procMask), &g_pCoreCount, &g_eCoreCount);
            }
        }
        wantTbbHint_ = civ6perf::allocator_fast::IsAllocatorFastActive();
        if (g_pCoreMask != 0 || wantTbbHint_) {
            const uint8_t* tbbAddr = ctx.image.Ptr(tg_->tbbWorkerRva, sizeof(kTbbWorkerPrologue));
            tbbVerified_ = tbbAddr && PrologueUsable(tbbAddr, kTbbWorkerPrologue, sizeof(kTbbWorkerPrologue));
            if (!tbbVerified_ && g_pCoreMask != 0) {
                failReason += (failReason.empty() ? "" : ", ") + std::string("TbbWorker prologue");
            }
        }

        return eosVerified_ || tbbVerified_ || (g_eosThrottleMs == 0 && g_pCoreMask == 0);
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        bool eosHooked = false;
        bool tbbHooked = false;
        std::string reason;

        if (eosVerified_) {
            eosHooked = ctx.mux->InstallExclusive(
                ctx.image.MutPtr(tg_->eosThunkRva),
                reinterpret_cast<void*>(&Detour_EosTick),
                reinterpret_cast<void**>(&g_origEosTick), kMod, &reason);
        }
        if (tbbVerified_ && (g_pCoreMask != 0 || wantTbbHint_)) {
            tbbHooked = ctx.mux->InstallExclusive(
                ctx.image.MutPtr(tg_->tbbWorkerRva),
                reinterpret_cast<void*>(&Detour_TbbWorker),
                reinterpret_cast<void**>(&g_origTbbWorker), kMod, &reason);
        }

        if (wantTbbPin_ && g_pCoreMask != 0 && g_log) {
            g_log->ModuleSay(kMod, "hybrid CPU (P=%d mask=0x%llx, E=%d): TBB worker pinning %s",
                             g_pCoreCount, static_cast<unsigned long long>(g_pCoreMask), g_eCoreCount,
                             tbbHooked ? "active" : "failed");
        } else if (g_hybridAffinityMode == 1 && ctx.image.isDx12 && g_log) {
            g_log->ModuleFileLine(kMod, "DX12 executable with HybridPCoreAffinity=1: skipping TBB pinning (use 2 to force)");
        }

        char buf[160];
        snprintf(buf, sizeof buf, "eos=%s(%dms) tbbPin=%s(P=%d/E=%d mask=0x%llx)",
                 eosHooked ? "on" : "off", g_eosThrottleMs,
                 tbbHooked ? "on" : "off", g_pCoreCount, g_eCoreCount,
                 static_cast<unsigned long long>(g_pCoreMask));
        detail = buf;

        if (!eosHooked && !tbbHooked && (eosVerified_ || tbbVerified_)) {
            return ModuleStatus::Yielded;
        }
        return (eosHooked || tbbHooked) ? ModuleStatus::Active : ModuleStatus::Disabled;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        InterlockedExchange(&g_exiting, 1);
        if (g_log && (g_eosForwarded > 0 || g_eosSkipped > 0 || g_tbbWorkersPinned > 0)) {
            g_log->ModuleSay(kMod, "summary: tbbWorkersPinned=%ld eosForwarded=%lld eosSkipped=%lld eosMs=%.2f",
                             g_tbbWorkersPinned,
                             static_cast<long long>(g_eosForwarded),
                             static_cast<long long>(g_eosSkipped),
                             Clock::ToMs(g_eosForwardTicks));
        }
    }

    void OnProcessExit() noexcept override {
        InterlockedExchange(&g_exiting, 1);
    }

private:
    const ExeTargets* tg_ = nullptr;
    bool eosVerified_ = false;
    bool tbbVerified_ = false;
    bool wantTbbPin_ = false;
    bool wantTbbHint_ = false;
};

REGISTER_GLOBAL_PERF_MODULE(EngineModule);

}  // namespace
}  // namespace civ6perf::engine
