// GreatWorksModule - Skips AI::CultureAi_GreatWorks::Execute search for human players.
// Still runs CalculateGreatWorkValues(this) and sets done flag [this+0x30]=1 identically
// to vanilla's single exit path. AI players run untouched.

#ifndef CIV6_PLUGIN_GAMECORE
#define CIV6_PLUGIN_GAMECORE
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "core/Telemetry.h"
#include "../GameCoreTargets.h"

#include <cstdio>
#include <string>

namespace civ6perf::gamecore {

namespace {

typedef void(__fastcall* FnExecute)(void* job, unsigned threadIndex);
typedef void(__fastcall* FnCalcValues)(void* job);
typedef bool(__fastcall* FnIsHuman)(const void* player);

static constexpr const char* kMod = "GreatWorks";

static Logger* g_log = nullptr;
static FnExecute g_origExecute = nullptr;
static FnCalcValues g_calcValues = nullptr;
static FnIsHuman g_isHuman = nullptr;
static void* const volatile* g_ppCurrentGame = nullptr;

static bool g_cfgEnable = true;

static SRWLOCK g_statsLock = SRWLOCK_INIT;
static int g_turn = -1;
static bool g_hasRow = false;
static int64_t g_turnSkipped = 0;
static int64_t g_turnAiCalls = 0;
static int64_t g_turnAiTicks = 0;
static int64_t g_totalSkipped = 0;
static int64_t g_totalAiCalls = 0;

static void FlushTurnLocked() {
    if (!g_hasRow) return;
    if (g_log) {
        g_log->ModuleFileLine(kMod, "turn=%d skipped=%lld ai_calls=%lld ai_ms=%.1f",
                              g_turn, static_cast<long long>(g_turnSkipped),
                              static_cast<long long>(g_turnAiCalls), Clock::ToMs(g_turnAiTicks));
    }
    g_totalSkipped += g_turnSkipped;
    g_totalAiCalls += g_turnAiCalls;
    g_turnSkipped = 0;
    g_turnAiCalls = 0;
    g_turnAiTicks = 0;
    g_hasRow = false;
}

static void RecordEvent(int turn, int64_t skip, int64_t aiCall, int64_t aiTicks) {
    AcquireSRWLockExclusive(&g_statsLock);
    if (g_hasRow && turn != g_turn) FlushTurnLocked();
    g_turn = turn;
    g_hasRow = true;
    g_turnSkipped += skip;
    g_turnAiCalls += aiCall;
    g_turnAiTicks += aiTicks;
    ReleaseSRWLockExclusive(&g_statsLock);
}

static void __fastcall Detour_Execute(void* job, unsigned threadIndex) {
    char* self = static_cast<char*>(job);
    const void* player = *reinterpret_cast<void* const*>(self + kOffJobPlayer);
    const int turn = ReadCurrentTurn(g_ppCurrentGame);
    if (player && g_isHuman(player)) {
        g_calcValues(job);
        *reinterpret_cast<volatile uint8_t*>(self + kOffJobDone) = 1;
        RecordEvent(turn, 1, 0, 0);
        return;
    }
    const int64_t t0 = Clock::Now();
    g_origExecute(job, threadIndex);
    RecordEvent(turn, 0, 1, Clock::Now() - t0);
}

class GreatWorksModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "Skips unused CultureAi_GreatWorks placement search for human players";
    }
    ModuleDomain Domain() const override { return ModuleDomain::GameCore; }
    int Priority() const override { return 10; }

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgEnable = cfg.GetBool(kMod, "Enable", true, &w);
        if (!w.empty()) log.ModuleSay(kMod, "config warning: %s", w.c_str());
    }

    bool IsEnabled() const override { return g_cfgEnable; }

    bool VerifyTargets(const ModuleContext& ctx, std::string& failReason) override {
        const ImageView& img = ctx.image;
        const bool humanOk = VerifyPrologue(img, kP_IsHuman, &failReason) &&
                             VerifyPrologue(img, kP_DoTurnActivate, &failReason) &&
                             VerifySite(img, "DtaLoadPlayer", &failReason) &&
                             VerifySite(img, "DtaCallIsHuman", &failReason) &&
                             VerifyRel(img, "DtaCallIsHuman", &failReason);
        const bool gwOk = humanOk &&
                          VerifyPrologue(img, kP_Execute, &failReason) &&
                          VerifyPrologue(img, kP_CalcValues, &failReason) &&
                          VerifySite(img, "ExecLoadPlayer", &failReason) &&
                          VerifySite(img, "ExecLoadThis", &failReason) &&
                          VerifySite(img, "ExecThisArg", &failReason) &&
                          VerifySite(img, "ExecCallCalc", &failReason) &&
                          VerifyRel(img, "ExecCallCalc", &failReason) &&
                          VerifySite(img, "ExecDoneFlag", &failReason);
        return gwOk;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        g_origExecute = nullptr;
        g_isHuman = reinterpret_cast<FnIsHuman>(ctx.image.MutPtr(kPrologues[kP_IsHuman].rva));
        g_calcValues = reinterpret_cast<FnCalcValues>(ctx.image.MutPtr(kPrologues[kP_CalcValues].rva));
        g_ppCurrentGame = VerifyCurrentGamePtr(ctx.image);
        g_turn = -1;
        g_hasRow = false;
        g_turnSkipped = g_turnAiCalls = g_turnAiTicks = g_totalSkipped = g_totalAiCalls = 0;

        std::string reason;
        if (!ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_Execute].rva),
                reinterpret_cast<void*>(&Detour_Execute),
                reinterpret_cast<void**>(&g_origExecute), kMod, &reason)) {
            const bool basePlugin = GetModuleHandleW(L"Civ6BasePlugin_GameCore.dll") != nullptr;
            detail = std::string("yielded Execute (") + reason +
                     (basePlugin ? "; Civ6BasePlugin_GameCore present)" : ")");
            return ModuleStatus::Yielded;
        }
        detail = g_ppCurrentGame ? "active (turn numbers verified)" : "active (turn numbers unverified)";
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        AcquireSRWLockExclusive(&g_statsLock);
        FlushTurnLocked();
        ReleaseSRWLockExclusive(&g_statsLock);
        if (g_log && (g_totalSkipped > 0 || g_totalAiCalls > 0)) {
            g_log->ModuleFileLine(kMod, "session summary: skipped=%lld ai_calls=%lld",
                                  static_cast<long long>(g_totalSkipped),
                                  static_cast<long long>(g_totalAiCalls));
        }
        g_origExecute = nullptr;
        g_calcValues = nullptr;
        g_isHuman = nullptr;
        g_ppCurrentGame = nullptr;
    }
};

REGISTER_GAMECORE_PERF_MODULE(GreatWorksModule);

}  // namespace
}  // namespace civ6perf::gamecore
