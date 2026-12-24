// FtsFastModule - FullTextSearch deferred SQLite transaction batching (DX11 + DX12).
//
// In Civilization VI, FullTextSearch::AddData executes each FTS5 INSERT in SQLite autocommit mode,
// causing thousands of individual FTS5 segment writes during GameViewState::LoadUI (Civilopedia,
// TechTree, CivicsTree, MapSearch, MapSearchSuggestions) and during in-game Map Search.
//
// This module lazily opens a SQLite transaction on the FullTextSearch :memory: connection on the
// first AddData call and commits it automatically before Optimize, Search, ClearData,
// DestroyContext, CreateContext, or Shutdown. Strictly behavior-preserving and fail-closed on
// DatabaseDLL vtable verification.

#ifndef CIV6_PLUGIN_GLOBAL
#define CIV6_PLUGIN_GLOBAL
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "core/Telemetry.h"
#include "FtsBatchState.h"
#include "FtsFastTargets.h"

#include <cstdio>
#include <string>

namespace civ6perf::fts_fast {

namespace {

typedef bool(__fastcall* FnAddData)(void* self, const char* ctx, const char* type,
                                    const char* name, const char* desc, const void* tagsVec);
typedef bool(__fastcall* FnCtxOp)(void* self, const char* ctx);
typedef bool(__fastcall* FnCreateCtx)(void* self, const char* ctx, const char* hlStart, const char* hlEnd);
typedef bool(__fastcall* FnSearch)(void* self, const char* ctx, const char* query, int maxResults, void* outVec);
typedef void(__fastcall* FnShutdown)(void* self);
typedef bool(__fastcall* FnDbNoArg)(void* conn);

static constexpr const char* kMod = "FtsFast";

static Logger* g_log = nullptr;
static FnAddData g_origAddData = nullptr;
static FnCtxOp g_origClearData = nullptr;
static FnCreateCtx g_origCreateCtx = nullptr;
static FnCtxOp g_origDestroyCtx = nullptr;
static FnCtxOp g_origOptimize = nullptr;
static FnSearch g_origSearch = nullptr;
static FnShutdown g_origShutdown = nullptr;

static void* g_expectedBeginTxn = nullptr;
static void* g_expectedCommit = nullptr;

static bool g_cfgEnable = true;
static uint64_t g_cfgMaxBatch = 4096;
static volatile LONG g_active = 0;

static SRWLOCK g_stateLock = SRWLOCK_INIT;
static FtsBatchState* g_state = nullptr;  // Immortal process-lifetime state (zero atexit destructor)

static bool BuildDbImageView(HMODULE mod, ImageView& out) {
    if (!mod) return false;
    const auto base = reinterpret_cast<uintptr_t>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    out = ImageView{};
    out.name = "DatabaseDLL_FinalRelease.dll";
    out.base = base;
    out.size = nt->OptionalHeader.SizeOfImage;
    return out.size > 0;
}

static void* GetFtsConn(void* ftsSelf) {
    if (!ftsSelf) return nullptr;
    return *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(ftsSelf) + kFtsConnOffset);
}

static bool VerifyConnVtable(void* conn) {
    if (!conn) return false;
    void* const* vt = *reinterpret_cast<void* const* const*>(conn);
    return vt && vt[kBeginTransactionSlot] == g_expectedBeginTxn && vt[kCommitSlot] == g_expectedCommit;
}

static bool CallBeginTxn(void* conn) {
    if (!VerifyConnVtable(conn)) return false;
    void* const* vt = *reinterpret_cast<void* const* const*>(conn);
    return reinterpret_cast<FnDbNoArg>(vt[kBeginTransactionSlot])(conn);
}

static bool CallCommit(void* conn) {
    if (!VerifyConnVtable(conn)) return false;
    void* const* vt = *reinterpret_cast<void* const* const*>(conn);
    return reinterpret_cast<FnDbNoArg>(vt[kCommitSlot])(conn);
}

static void FlushActiveTxn(const char* reason, const char* ctxName) {
    if (!g_state) return;
    uint64_t flushed = 0;
    AcquireSRWLockExclusive(&g_stateLock);
    flushed = g_state->Flush(CallCommit);
    ReleaseSRWLockExclusive(&g_stateLock);
    if (flushed >= 64 && g_log) {
        g_log->ModuleFileLine(kMod, "committed %llu batched FTS inserts before %s(%s)",
                              static_cast<unsigned long long>(flushed),
                              reason ? reason : "op",
                              ctxName ? ctxName : "");
    }
}

static bool __fastcall Detour_AddData(void* self, const char* ctx, const char* type,
                                      const char* name, const char* desc, const void* tagsVec) {
    if (g_active && g_state && self && ctx) {
        void* conn = GetFtsConn(self);
        if (conn) {
            AcquireSRWLockExclusive(&g_stateLock);
            if (VerifyConnVtable(conn)) {
                g_state->BeforeInsert(conn, CallBeginTxn, CallCommit);
            } else {
                g_state->RecordVtableSkip();
            }
            ReleaseSRWLockExclusive(&g_stateLock);
        }
    }
    return g_origAddData(self, ctx, type, name, desc, tagsVec);
}

static bool __fastcall Detour_Optimize(void* self, const char* ctx) {
    if (g_active) FlushActiveTxn("Optimize", ctx);
    return g_origOptimize(self, ctx);
}

static bool __fastcall Detour_Search(void* self, const char* ctx, const char* query, int maxResults, void* outVec) {
    if (g_active) FlushActiveTxn("Search", ctx);
    return g_origSearch(self, ctx, query, maxResults, outVec);
}

static bool __fastcall Detour_ClearData(void* self, const char* ctx) {
    if (g_active) FlushActiveTxn("ClearData", ctx);
    return g_origClearData(self, ctx);
}

static bool __fastcall Detour_CreateCtx(void* self, const char* ctx, const char* hlStart, const char* hlEnd) {
    if (g_active) FlushActiveTxn("CreateContext", ctx);
    return g_origCreateCtx(self, ctx, hlStart, hlEnd);
}

static bool __fastcall Detour_DestroyCtx(void* self, const char* ctx) {
    if (g_active) FlushActiveTxn("DestroyContext", ctx);
    return g_origDestroyCtx(self, ctx);
}

static void __fastcall Detour_Shutdown(void* self) {
    if (g_active) FlushActiveTxn("Shutdown", "");
    g_origShutdown(self);
}

class FtsFastModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "FullTextSearch deferred SQLite transaction batching (eliminates autocommit-per-row FTS5 builds)";
    }
    ModuleDomain Domain() const override { return ModuleDomain::Global; }
    int Priority() const override { return 65; }

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgEnable = cfg.GetBool(kMod, "Enable", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        int mb = cfg.GetInt(kMod, "MaxBatchSize", 4096, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        if (mb < 64) mb = 64;
        if (mb > 65536) mb = 65536;
        g_cfgMaxBatch = static_cast<uint64_t>(mb);
    }

    bool IsEnabled() const override { return g_cfgEnable; }

    bool VerifyTargets(const ModuleContext& ctx, std::string& failReason) override {
        const bool dx12 = ctx.image.isDx12;
        const RangeRef* ranges = dx12 ? kTargetsDX12 : kTargetsDX11;
        const size_t count = dx12 ? std::size(kTargetsDX12) : std::size(kTargetsDX11);
        if (!VerifyRanges(ctx.image, ranges, count, &failReason)) {
            return false;
        }
        HMODULE hDb = GetModuleHandleW(kDatabaseDllName);
        if (!hDb) {
            failReason = "DatabaseDLL_FinalRelease.dll not loaded";
            return false;
        }
        if (!BuildDbImageView(hDb, dbImg_)) {
            failReason = "invalid PE header on DatabaseDLL_FinalRelease.dll";
            return false;
        }
        if (!VerifyRanges(dbImg_, kTargetsDatabaseDll, std::size(kTargetsDatabaseDll), &failReason)) {
            return false;
        }
        return true;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        g_expectedBeginTxn = dbImg_.MutPtr(kR_DbBeginTransaction);
        g_expectedCommit = dbImg_.MutPtr(kR_DbCommit);
        if (!g_state) {
            g_state = new FtsBatchState(g_cfgMaxBatch);
        } else {
            g_state->SetMaxBatch(g_cfgMaxBatch);
        }

        const bool dx12 = ctx.image.isDx12;
        struct HookSpec {
            uint32_t rva;
            void* detour;
            void** orig;
            const char* name;
        };
        const HookSpec specs[] = {
            {dx12 ? kR_AddData_DX12    : kR_AddData_DX11,    reinterpret_cast<void*>(&Detour_AddData),    reinterpret_cast<void**>(&g_origAddData),    "FTS_AddData"},
            {dx12 ? kR_ClearData_DX12  : kR_ClearData_DX11,  reinterpret_cast<void*>(&Detour_ClearData),  reinterpret_cast<void**>(&g_origClearData),  "FTS_ClearData"},
            {dx12 ? kR_CreateCtx_DX12  : kR_CreateCtx_DX11,  reinterpret_cast<void*>(&Detour_CreateCtx),  reinterpret_cast<void**>(&g_origCreateCtx),  "FTS_CreateCtx"},
            {dx12 ? kR_DestroyCtx_DX12 : kR_DestroyCtx_DX11, reinterpret_cast<void*>(&Detour_DestroyCtx), reinterpret_cast<void**>(&g_origDestroyCtx), "FTS_DestroyCtx"},
            {dx12 ? kR_Optimize_DX12   : kR_Optimize_DX11,   reinterpret_cast<void*>(&Detour_Optimize),   reinterpret_cast<void**>(&g_origOptimize),   "FTS_Optimize"},
            {dx12 ? kR_Search_DX12     : kR_Search_DX11,     reinterpret_cast<void*>(&Detour_Search),     reinterpret_cast<void**>(&g_origSearch),     "FTS_Search"},
            {dx12 ? kR_Shutdown_DX12   : kR_Shutdown_DX11,   reinterpret_cast<void*>(&Detour_Shutdown),   reinterpret_cast<void**>(&g_origShutdown),   "FTS_Shutdown"},
        };

        std::string reason;
        for (const auto& s : specs) {
            if (!ctx.mux->InstallExclusive(ctx.image.MutPtr(s.rva), s.detour, s.orig, kMod, &reason)) {
                detail = std::string(s.name) + ": " + (reason.empty() ? "hook install failed" : reason);
                return ModuleStatus::Yielded;
            }
        }

        InterlockedExchange(&g_active, 1);
        char buf[160];
        snprintf(buf, sizeof buf, "FTS5 transaction batching active (7 hooks, maxBatch=%llu)",
                 static_cast<unsigned long long>(g_cfgMaxBatch));
        detail = buf;
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        InterlockedExchange(&g_active, 0);
        if (g_state) {
            AcquireSRWLockExclusive(&g_stateLock);
            g_state->Flush(CallCommit);
            const FtsBatchStats st = g_state->Stats();
            ReleaseSRWLockExclusive(&g_stateLock);
            if (g_log && st.totalInserts > 0) {
                g_log->ModuleSay(
                    kMod,
                    "summary: inserts=%llu batched=%llu txns=%llu/%llu fail=%llu/%llu vtSkip=%llu",
                    static_cast<unsigned long long>(st.totalInserts),
                    static_cast<unsigned long long>(st.batchedInserts),
                    static_cast<unsigned long long>(st.txnsStarted),
                    static_cast<unsigned long long>(st.txnsCommitted),
                    static_cast<unsigned long long>(st.beginFailures),
                    static_cast<unsigned long long>(st.commitFailures),
                    static_cast<unsigned long long>(st.vtableSkips));
            }
        }
    }

    void OnProcessExit() noexcept override {
        InterlockedExchange(&g_active, 0);
    }

private:
    ImageView dbImg_{};
};

REGISTER_GLOBAL_PERF_MODULE(FtsFastModule);

}  // namespace
}  // namespace civ6perf::fts_fast
