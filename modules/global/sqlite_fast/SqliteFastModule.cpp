// SqliteFastModule - SQLite PRAGMA tuner for DatabaseDLL_FinalRelease.dll.
//
// Hooks Database::CreateConnection (shared by both DX11 and DX12 executables) and applies
// strictly behavior-preserving SQLite PRAGMAs based on database category and open flags:
//   - All DBs (including :memory: and read-only):
//       PRAGMA temp_store = MEMORY;
//       PRAGMA cache_size = -32768;   (32 MiB page cache vs SQLite's 2 MiB default)
//   - Ephemeral debug cache dumps (DebugGameplay/DebugConfiguration/DebugLocalization.sqlite):
//       PRAGMA synchronous = OFF;
//       PRAGMA journal_mode = MEMORY;
//   - Writable persistent disk DBs (Mods.sqlite, HallOfFame.sqlite, etc.):
//       PRAGMA synchronous = NORMAL;  (never alters journal_mode, 100% file-format identical)

#ifndef CIV6_PLUGIN_GLOBAL
#define CIV6_PLUGIN_GLOBAL
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "core/Telemetry.h"
#include "SqliteFastTargets.h"
#include "SqlitePolicy.h"

#include <cstdio>
#include <string>

namespace civ6perf::sqlite_fast {

namespace {

typedef void*(__fastcall* FnCreateConnection)(const char* path, int flags, void* logger);
typedef bool(__fastcall* FnExecuteSingle)(void* self, const char* sql, int len);

static constexpr const char* kMod = "SqliteFast";

static Logger* g_log = nullptr;
static FnCreateConnection g_origCreateConnection = nullptr;
static void* g_expectedExecuteSingle = nullptr;

static bool g_cfgEnable = true;
static TuningOptions g_opts{};

static volatile LONG64 g_openedMemory = 0;
static volatile LONG64 g_openedDebug = 0;
static volatile LONG64 g_openedPersistent = 0;
static volatile LONG64 g_openedImmutable = 0;
static volatile LONG64 g_pragmasOk = 0;
static volatile LONG64 g_pragmasFail = 0;
static volatile LONG64 g_vtableMismatch = 0;
static volatile LONG g_active = 0;

static bool BuildModuleImageView(HMODULE mod, ImageView& out) {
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

static void* __fastcall Detour_CreateConnection(const char* path, int flags, void* logger) {
    void* conn = nullptr;
    if (g_active && ShouldUseImmutableUri(path, flags, g_opts)) {
        const DWORD attr = GetFileAttributesA(path);
        char uriBuf[1024];
        if (attr != INVALID_FILE_ATTRIBUTES &&
            (attr & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
            BuildImmutableUri(path, uriBuf, sizeof(uriBuf))) {
            // Note: Database::CreateConnection destroys `logger` on failure (0x1800010d7),
            // so if the URI open fails we MUST pass nullptr on fallback to avoid double-free.
            conn = g_origCreateConnection(uriBuf, flags | kSqliteOpenReadOnly | kSqliteOpenUri, logger);
            if (conn) {
                InterlockedIncrement64(&g_openedImmutable);
            } else {
                conn = g_origCreateConnection(path, flags, nullptr);
            }
        }
    }
    if (!conn) {
        conn = g_origCreateConnection(path, flags, logger);
    }
    if (!conn || !g_active) return conn;

    // Runtime vtable guard: confirm slot +0x20 is our verified ExecuteSingle before invoking it.
    void* const* vtable = *reinterpret_cast<void* const* const*>(conn);
    if (!vtable || vtable[kExecuteSingleSlot] != g_expectedExecuteSingle) {
        InterlockedIncrement64(&g_vtableMismatch);
        return conn;
    }

    PragmaPlan plan;
    BuildPragmaPlan(path, flags, g_opts, plan);

    switch (plan.kind) {
        case DbKind::Memory:         InterlockedIncrement64(&g_openedMemory); break;
        case DbKind::DebugCacheDump: InterlockedIncrement64(&g_openedDebug); break;
        case DbKind::PersistentDisk: InterlockedIncrement64(&g_openedPersistent); break;
    }

    const auto execSingle = reinterpret_cast<FnExecuteSingle>(vtable[kExecuteSingleSlot]);
    for (size_t i = 0; i < plan.count; ++i) {
        if (execSingle(conn, plan.sql[i], -1)) {
            InterlockedIncrement64(&g_pragmasOk);
        } else {
            InterlockedIncrement64(&g_pragmasFail);
        }
    }

    return conn;
}

class SqliteFastModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "SQLite 3.13 PRAGMA tuner (32 MiB cache, RAM temp_store, fast Debug*.sqlite dumps)";
    }
    ModuleDomain Domain() const override { return ModuleDomain::Global; }
    int Priority() const override { return 55; }

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgEnable = cfg.GetBool(kMod, "Enable", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_opts.cacheSizeKiB = ClampCacheSizeKiB(cfg.GetInt(kMod, "CacheSizeKiB", 32768, &w));
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_opts.mmapSizeMiB = ClampMmapSizeMiB(cfg.GetInt(kMod, "MmapSizeMiB", 32, &w));
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_opts.tempStoreMemory = cfg.GetBool(kMod, "TempStoreMemory", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_opts.fastDebugDumps = cfg.GetBool(kMod, "FastDebugDumps", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_opts.normalSyncPersistent = cfg.GetBool(kMod, "NormalSyncPersistent", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_opts.immutableReadOnly = cfg.GetBool(kMod, "ImmutableReadOnly", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
    }

    bool IsEnabled() const override { return g_cfgEnable; }

    bool VerifyTargets(const ModuleContext& /*ctx*/, std::string& failReason) override {
        HMODULE hDb = GetModuleHandleW(kDatabaseDllName);
        if (!hDb) {
            failReason = "DatabaseDLL_FinalRelease.dll not loaded";
            return false;
        }
        if (!BuildModuleImageView(hDb, dbImg_)) {
            failReason = "invalid PE header on DatabaseDLL_FinalRelease.dll";
            return false;
        }
        if (!VerifyRanges(dbImg_, kTargetsDatabaseDll, std::size(kTargetsDatabaseDll), &failReason)) {
            return false;
        }
        void* expAddr = reinterpret_cast<void*>(GetProcAddress(hDb, kCreateConnectionExport));
        if (expAddr != dbImg_.MutPtr(kR_CreateConnection)) {
            failReason = "CreateConnection export address mismatch";
            return false;
        }
        return true;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        g_expectedExecuteSingle = dbImg_.MutPtr(kR_ExecuteSingle);
        std::string reason;
        if (!ctx.mux->InstallExclusive(
                dbImg_.MutPtr(kR_CreateConnection),
                reinterpret_cast<void*>(&Detour_CreateConnection),
                reinterpret_cast<void**>(&g_origCreateConnection),
                kMod, &reason)) {
            detail = reason.empty() ? "hook install failed" : reason;
            return ModuleStatus::Yielded;
        }
        InterlockedExchange(&g_active, 1);
        char buf[224];
        snprintf(buf, sizeof buf, "active on DatabaseDLL (cache=%dKiB mmap=%dMiB immRO=%d tempMem=%d debugFast=%d normSync=%d)",
                 g_opts.cacheSizeKiB,
                 g_opts.mmapSizeMiB,
                 g_opts.immutableReadOnly ? 1 : 0,
                 g_opts.tempStoreMemory ? 1 : 0,
                 g_opts.fastDebugDumps ? 1 : 0,
                 g_opts.normalSyncPersistent ? 1 : 0);
        detail = buf;
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        InterlockedExchange(&g_active, 0);
        const long long total = g_openedMemory + g_openedDebug + g_openedPersistent;
        if (g_log && total > 0) {
            g_log->ModuleSay(kMod,
                             "summary: tuned=%lld (mem=%lld debug=%lld disk=%lld immRO=%lld) pragmas ok=%lld fail=%lld vtSkip=%lld",
                             total,
                             static_cast<long long>(g_openedMemory),
                             static_cast<long long>(g_openedDebug),
                             static_cast<long long>(g_openedPersistent),
                             static_cast<long long>(g_openedImmutable),
                             static_cast<long long>(g_pragmasOk),
                             static_cast<long long>(g_pragmasFail),
                             static_cast<long long>(g_vtableMismatch));
        }
    }

    void OnProcessExit() noexcept override {
        InterlockedExchange(&g_active, 0);
    }

private:
    ImageView dbImg_{};
};

REGISTER_GLOBAL_PERF_MODULE(SqliteFastModule);

}  // namespace
}  // namespace civ6perf::sqlite_fast
