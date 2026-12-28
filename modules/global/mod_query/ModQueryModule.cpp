// ModQueryModule - Single shared Mods.sqlite lock per UI burst + fast Workshop path compare.
// Enable=0: disabled; Enable=1: active optimization; Enable=2: measure-only (no lock pin / no fast cmp).
// Portions derived from bingyang1132/civ6-performance (MIT).

#ifndef CIV6_PLUGIN_GLOBAL
#define CIV6_PLUGIN_GLOBAL
#endif
#include "HookAPI.h"
#include "../../../core/Module.h"
#include "../../../core/Telemetry.h"
#include "ModQueryTargets.h"

#include <cstdio>
#include <string>

namespace civ6perf::modquery {

namespace {

struct StatementCache { void* connection; };
struct Statement { void** vtable; };

typedef uint64_t(__fastcall* FnProcessInput)(void* ui, void* event);
typedef uint64_t(__fastcall* FnEnabledMods)(void* self, void* group, void* out, void* unused);
typedef Statement*(__fastcall* FnGetStatement)(StatementCache* cache, const char* sql);
typedef uint64_t(__fastcall* FnShutdown)(void* self);
typedef uint64_t(__fastcall* FnUIUpdate)(void* ui, float delta, bool flag);
typedef int(__fastcall* FnCompareNoCase)(const wchar_t* a, const wchar_t* b, size_t n);

static bool Step(Statement* s) { return reinterpret_cast<bool(__fastcall*)(Statement*)>(s->vtable[0x20 / 8])(s); }
static void Reset(Statement* s) { reinterpret_cast<void(__fastcall*)(Statement*)>(s->vtable[0x38 / 8])(s); }

static constexpr const char* kMod = "ModQuery";
static const char kPinSql[] = "SELECT ModRowId FROM Mods";

struct Scope {
    Statement* pin;
    int64_t queries;
};

static Logger* g_log = nullptr;
static FnProcessInput g_origProcessInput = nullptr;
static FnEnabledMods g_origEnabledMods = nullptr;
static FnGetStatement g_origGetStatement = nullptr;
static FnShutdown g_origShutdown = nullptr;
static FnUIUpdate g_origUIUpdate = nullptr;
static FnCompareNoCase g_origCompareNoCase = nullptr;

static int g_cfgMode = 1;  // 0=off, 1=active, 2=measure-only
static volatile LONG g_active = 0;
static volatile LONG g_pinOwner = 0;
static volatile LONG g_logLines = 0;
static thread_local Scope* t_scope = nullptr;

static void Pin(Scope* s, StatementCache* cache) {
    if (!cache || !cache->connection) return;
    if (InterlockedCompareExchange(&g_pinOwner, static_cast<LONG>(GetCurrentThreadId()), 0) != 0) return;
    Statement* const st = g_origGetStatement(cache, kPinSql);
    if (st && Step(st)) {
        s->pin = st;
        return;
    }
    if (st) Reset(st);
    InterlockedExchange(&g_pinOwner, 0);
}

static void Unpin(Scope* s) {
    if (!s->pin) return;
    Statement* const st = s->pin;
    s->pin = nullptr;
    Reset(st);
    InterlockedExchange(&g_pinOwner, 0);
}

static Statement* __fastcall Detour_GetStatement(StatementCache* cache, const char* sql) {
    Scope* const s = t_scope;
    if (s) {
        ++s->queries;
        if (!s->pin && g_active == 1) Pin(s, cache);
    }
    return g_origGetStatement(cache, sql);
}

static void EndScope(Scope* s, const char* what, int64_t t0) {
    t_scope = nullptr;
    const bool pinned = s->pin != nullptr;
    Unpin(s);
    const double ms = Clock::ToMs(Clock::Now() - t0);
    if (!g_log || (ms < 20.0 && s->queries < 200) || InterlockedIncrement(&g_logLines) > 1000) return;
    g_log->ModuleFileLine(kMod, "%s: %.1f ms, %lld mod database queries%s",
                          what, ms, static_cast<long long>(s->queries), pinned ? ", one lock" : "");
}

static uint64_t __fastcall Detour_ProcessInput(void* ui, void* event) {
    if (t_scope) return g_origProcessInput(ui, event);
    Scope s{};
    const int64_t t0 = Clock::Now();
    uint64_t ret = 0;
    t_scope = &s;
    __try {
        ret = g_origProcessInput(ui, event);
    } __finally {
        EndScope(&s, "input", t0);
    }
    return ret;
}

static uint64_t __fastcall Detour_UIUpdate(void* ui, float delta, bool flag) {
    if (t_scope) return g_origUIUpdate(ui, delta, flag);
    Scope s{};
    const int64_t t0 = Clock::Now();
    uint64_t ret = 0;
    t_scope = &s;
    __try {
        ret = g_origUIUpdate(ui, delta, flag);
    } __finally {
        EndScope(&s, "ui update", t0);
    }
    return ret;
}

static uint64_t __fastcall Detour_EnabledMods(void* self, void* group, void* out, void* unused) {
    if (t_scope) return g_origEnabledMods(self, group, out, unused);
    Scope s{};
    const int64_t t0 = Clock::Now();
    uint64_t ret = 0;
    t_scope = &s;
    __try {
        ret = g_origEnabledMods(self, group, out, unused);
    } __finally {
        EndScope(&s, "enabled mods", t0);
    }
    return ret;
}

static int __fastcall Detour_CompareNoCase(const wchar_t* a, const wchar_t* b, size_t n) {
    if (g_active != 1) return g_origCompareNoCase(a, b, n);
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i]) {
            if (a[i] >= L'0' && a[i] <= L'9' && b[i] >= L'0' && b[i] <= L'9') return a[i] > b[i] ? 1 : -1;
            const int r = g_origCompareNoCase(a + i, b + i, 1);
            if (r != 0) return r;
        }
        if (!a[i]) return 0;
    }
    return 0;
}

static uint64_t __fastcall Detour_Shutdown(void* self) {
    InterlockedExchange(&g_active, 0);
    if (t_scope) Unpin(t_scope);
    return g_origShutdown(self);
}

class ModQueryModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "Single Mods.sqlite read lock per UI burst + fast Workshop path prefix compare";
    }
    ModuleDomain Domain() const override { return ModuleDomain::Global; }
    int Priority() const override { return 30; }

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgMode = cfg.GetInt(kMod, "Enable", 1, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        if (g_cfgMode < 0 || g_cfgMode > 2) g_cfgMode = 1;
    }

    bool IsEnabled() const override { return g_cfgMode != 0; }

    bool VerifyTargets(const ModuleContext& ctx, std::string& failReason) override {
        tg_ = ctx.image.isDx12 ? &kTargetsDX12 : ctx.image.isDx11 ? &kTargetsDX11 : nullptr;
        if (!tg_) {
            failReason = "unknown executable";
            return false;
        }
        return VerifyRanges(ctx.image, tg_->r, kRangeCount, &failReason);
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        std::string reason;
        auto hook = [&](RangeId id, void* detour, void** orig, const char* label) -> bool {
            if (!ctx.mux->InstallExclusive(ctx.image.MutPtr(tg_->r[id].rva), detour, orig, kMod, &reason)) {
                detail = std::string("yielded ") + label + " (" + reason + ")";
                return false;
            }
            return true;
        };

        if (!hook(kR_GetStatement, reinterpret_cast<void*>(&Detour_GetStatement), reinterpret_cast<void**>(&g_origGetStatement), "GetStatement"))
            return ModuleStatus::Yielded;
        if (!hook(kR_Shutdown, reinterpret_cast<void*>(&Detour_Shutdown), reinterpret_cast<void**>(&g_origShutdown), "Shutdown"))
            return ModuleStatus::Yielded;
        if (!hook(kR_EnabledMods, reinterpret_cast<void*>(&Detour_EnabledMods), reinterpret_cast<void**>(&g_origEnabledMods), "EnabledMods"))
            return ModuleStatus::Yielded;
        if (!hook(kR_ProcessInput, reinterpret_cast<void*>(&Detour_ProcessInput), reinterpret_cast<void**>(&g_origProcessInput), "ProcessInput"))
            return ModuleStatus::Yielded;
        if (!hook(kR_UIUpdate, reinterpret_cast<void*>(&Detour_UIUpdate), reinterpret_cast<void**>(&g_origUIUpdate), "UIUpdate"))
            return ModuleStatus::Yielded;
        if (!hook(kR_CompareNoCase, reinterpret_cast<void*>(&Detour_CompareNoCase), reinterpret_cast<void**>(&g_origCompareNoCase), "CompareNoCase"))
            return ModuleStatus::Yielded;

        InterlockedExchange(&g_active, g_cfgMode == 1 ? 1 : 2);
        detail = (g_cfgMode == 1) ? "active (7 functions verified)" : "measure-only mode (Enable=2)";
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        InterlockedExchange(&g_active, 0);
    }

    void OnProcessExit() noexcept override {
        InterlockedExchange(&g_active, 0);
    }

private:
    const ExeTargets* tg_ = nullptr;
};

REGISTER_GLOBAL_PERF_MODULE(ModQueryModule);

}  // namespace
}  // namespace civ6perf::modquery
