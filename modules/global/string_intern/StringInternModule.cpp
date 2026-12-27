// StringInternModule - 64-way sharded flat cache for String::Global::Intern (DX11 + DX12).
//
// Firaxis's GlobalStringTable::Intern (called across 5,976+ call sites during BLP deserialization,
// ArtDef consumer configuration, UI loading, and GameViewState::StartupGame) acquires a single
// global exclusive spinlock and walks a pointer-chasing red-black tree on every lookup, serializing
// parallel JobManager/TBB worker threads.
//
// Because GlobalStringTable entries are allocated from a process-immortal bump arena and never
// freed or moved, this module caches interned Entry* pointers in a 64-way sharded open-addressed
// flat table (each shard on its own 64B cache line with a Win32 SRWLOCK). Cache misses delegate to
// Firaxis's original Intern so the game's own arena, red-black tree, and ID table remain 100%
// populated and every returned Entry* is bit-for-bit identical.

#ifndef CIV6_PLUGIN_GLOBAL
#define CIV6_PLUGIN_GLOBAL
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "core/Telemetry.h"
#include "ShardedInternCache.h"
#include "StringInternTargets.h"

#include <cstdio>
#include <cstring>
#include <string>

namespace civ6perf::string_intern {

namespace {

struct SrwLockPolicy {
    struct Lock {
        SRWLOCK srw = SRWLOCK_INIT;
    };
    static void LockShared(Lock& l) { AcquireSRWLockShared(&l.srw); }
    static void UnlockShared(Lock& l) { ReleaseSRWLockShared(&l.srw); }
    static void LockExclusive(Lock& l) { AcquireSRWLockExclusive(&l.srw); }
    static void UnlockExclusive(Lock& l) { ReleaseSRWLockExclusive(&l.srw); }
};

using CacheType = ShardedInternCache<SrwLockPolicy, kEntryTextOffset>;

typedef void*(__fastcall* FnIntern)(void* tbl, const char* str, size_t len);
typedef void*(__fastcall* FnGetGlobalTable)();

static constexpr const char* kMod = "StringInternFast";

static Logger* g_log = nullptr;
static FnIntern g_origIntern = nullptr;
static FnGetGlobalTable g_getGlobalTable = nullptr;
static void* volatile g_primaryTable = nullptr;
static CacheType* g_cache = nullptr;  // Immortal process-lifetime cache (zero atexit destructor)

static bool g_cfgEnable = true;
static int g_cfgVerify = 0;

static volatile LONG g_active = 0;
static volatile LONG g_verifyLeft = 0;
static volatile LONG64 g_hits = 0;
static volatile LONG64 g_misses = 0;
static volatile LONG64 g_passthrough = 0;
static volatile LONG64 g_mismatches = 0;

static void* __fastcall Detour_GlobalStrIntern(void* tbl, const char* str, size_t len) {
    if (!g_active || !g_cache || !tbl || !str || len > CacheType::kMaxCacheableLen) {
        return g_origIntern(tbl, str, len);
    }

    void* primary = g_primaryTable;
    if (!primary && g_getGlobalTable) {
        primary = g_getGlobalTable();
        InterlockedCompareExchangePointer(&g_primaryTable, primary, nullptr);
    }
    if (tbl != primary) {
        InterlockedIncrement64(&g_passthrough);
        return g_origIntern(tbl, str, len);
    }

    // Embedded NUL safety: Firaxis uses strncmp + NUL check; delegate rare binary strings to vanilla.
    if (len > 0 && std::memchr(str, '\0', len) != nullptr) {
        InterlockedIncrement64(&g_passthrough);
        return g_origIntern(tbl, str, len);
    }

    const uint64_t h = HashStringBytes(str, len);
    const void* cached = g_cache->Lookup(str, len, h);
    if (cached) {
        if (g_verifyLeft > 0 && InterlockedDecrement(&g_verifyLeft) >= 0) {
            void* orig = g_origIntern(tbl, str, len);
            if (orig != cached) {
                InterlockedIncrement64(&g_mismatches);
                if (InterlockedExchange(&g_active, 0) == 1 && g_log) {
                    g_log->ModuleSay(kMod,
                                     "VERIFY MISMATCH (cached=%p != orig=%p, len=%zu) - fast path OFF for session",
                                     cached, orig, len);
                }
                return orig;
            }
        }
#if CIV6PERF_DEV_BUILD
        InterlockedIncrement64(&g_hits);
#endif
        return const_cast<void*>(cached);
    }

    void* entry = g_origIntern(tbl, str, len);
#if CIV6PERF_DEV_BUILD
    InterlockedIncrement64(&g_misses);
#endif
    if (entry) {
        g_cache->Insert(str, len, h, entry);
    }
    return entry;
}

class StringInternModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "64-way sharded flat cache for String::Global::Intern (eliminates spinlock + RB-tree contention)";
    }
    ModuleDomain Domain() const override { return ModuleDomain::Global; }
    int Priority() const override { return 58; }

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgEnable = cfg.GetBool(kMod, "Enable", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_cfgVerify = cfg.GetInt(kMod, "Verify", 0, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        if (g_cfgVerify < 0) g_cfgVerify = 0;
    }

    bool IsEnabled() const override { return g_cfgEnable; }

    bool VerifyTargets(const ModuleContext& ctx, std::string& failReason) override {
        const bool dx12 = ctx.image.isDx12;
        const RangeRef* ranges = dx12 ? kTargetsDX12 : kTargetsDX11;
        const size_t count = dx12 ? std::size(kTargetsDX12) : std::size(kTargetsDX11);
        return VerifyRanges(ctx.image, ranges, count, &failReason);
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        const bool dx12 = ctx.image.isDx12;
        const uint32_t rIntern = dx12 ? kR_GlobalStrIntern_DX12 : kR_GlobalStrIntern_DX11;
        const uint32_t rGetTbl = dx12 ? kR_GlobalStrGetTbl_DX12 : kR_GlobalStrGetTbl_DX11;

        g_getGlobalTable = reinterpret_cast<FnGetGlobalTable>(ctx.image.MutPtr(rGetTbl));
        if (!g_cache) {
            g_cache = new CacheType();
        }
        g_verifyLeft = g_cfgVerify;

        std::string reason;
        if (!ctx.mux->InstallExclusive(
                ctx.image.MutPtr(rIntern),
                reinterpret_cast<void*>(&Detour_GlobalStrIntern),
                reinterpret_cast<void**>(&g_origIntern),
                kMod, &reason)) {
            detail = reason.empty() ? "GlobalStr_Intern hook failed" : reason;
            return ModuleStatus::Yielded;
        }

        InterlockedExchange(&g_active, 1);
        char buf[160];
        snprintf(buf, sizeof buf, "64-shard flat cache active (Verify=%d)", g_cfgVerify);
        detail = buf;
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        InterlockedExchange(&g_active, 0);
        const long long hits = g_hits;
        const long long misses = g_misses;
        if (g_log && g_cache) {
            const CacheType::Summary sum = g_cache->GetSummary();
            if (hits + misses > 0) {
                const double hitPct = 100.0 * static_cast<double>(hits) / static_cast<double>(hits + misses);
                g_log->ModuleSay(
                    kMod,
                    "summary: hits=%lld misses=%lld (%.1f%% hit) unique=%llu cap=%llu pass=%lld mismatch=%lld",
                    hits, misses, hitPct,
                    static_cast<unsigned long long>(sum.uniqueEntries),
                    static_cast<unsigned long long>(sum.totalCapacity),
                    static_cast<long long>(g_passthrough),
                    static_cast<long long>(g_mismatches));
            } else if (sum.uniqueEntries > 0) {
                g_log->ModuleSay(
                    kMod,
                    "summary: unique=%llu cap=%llu inserts=%llu pass=%lld mismatch=%lld",
                    static_cast<unsigned long long>(sum.uniqueEntries),
                    static_cast<unsigned long long>(sum.totalCapacity),
                    static_cast<unsigned long long>(sum.misses),
                    static_cast<long long>(g_passthrough),
                    static_cast<long long>(g_mismatches));
            }
        }
    }

    void OnProcessExit() noexcept override {
        InterlockedExchange(&g_active, 0);
    }
};

REGISTER_GLOBAL_PERF_MODULE(StringInternModule);

}  // namespace
}  // namespace civ6perf::string_intern
