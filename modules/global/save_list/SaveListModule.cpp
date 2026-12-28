// SaveListModule - Buffered read-ahead for Civ 6 FileIStream reads:
//   1. Save-header enumeration (ReadHeader, 64 KiB single-header scope): eliminates
//      Load/Save screen freezes (7,700+ tiny ReadFile calls per save -> ~3 disk reads).
//      (Portions derived from bingyang1132/civ6-performance, MIT.)
//   2. Full FileIStream::Read read-ahead (StreamReadAhead, 8-slot x 128 KiB LRU pool):
//      strictly scoped to Serialization::FileIStream::Read on read-only disk handles
//      (full .Civ6Save unserialization during GAMECORE_UNSERIALIZE_GAMESTATE), never
//      touching BLP textures, SQLite, or async engine files, and invalidated on exact
//      Platform::File::Close via HookMux's shared Close observer chain.

#ifndef CIV6_PLUGIN_GLOBAL
#define CIV6_PLUGIN_GLOBAL
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "core/SharedCloseHook.h"
#include "core/Telemetry.h"
#include "ReadAheadPool.h"
#include "SaveListTargets.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace civ6perf::savelist {

namespace {

struct GameFile {
    HANDLE handle;       // +0x00
    uint32_t mode;       // +0x08 (bitmask: 1=READ, 2=WRITE, 3=READ|WRITE)
    uint32_t share;      // +0x0c
    uint64_t position;   // +0x10
};

typedef uint32_t(__fastcall* FnReadFileAt)(GameFile* f, uint64_t offset, uint64_t length, void* dst, uint64_t* got);
typedef uint64_t(__fastcall* FnReadHeader)(void* stream, void* map);
typedef void(__fastcall* FnProcessQuery)();
typedef void(__fastcall* FnStreamRead)(void* stream, const void* req, void* a3, void* a4);

static constexpr const char* kMod = "SaveList";
static constexpr size_t kHeaderBlock = 64 * 1024;
static constexpr size_t kHeaderSmall = 8 * 1024;

struct Scope {
    GameFile* file;
    unsigned char* block;
    uint64_t start, size;
    uint64_t reads, diskReads;
    bool verify;
};

struct Totals {
    int64_t headers, reads, diskReads, ticks;
};

static Logger* g_log = nullptr;
static FnReadFileAt g_origReadFileAt = nullptr;
static FnReadHeader g_origReadHeader = nullptr;
static FnProcessQuery g_origProcessQuery = nullptr;
static FnStreamRead g_origStreamRead = nullptr;
static const void* g_streamVtable = nullptr;

static bool g_cfgEnable = true;
static int g_cfgVerify = 0;
static bool g_cfgStreamReadAhead = true;
static size_t g_cfgStreamBlockSize = 128 * 1024;

static volatile LONG g_fast = 0;
static volatile LONG g_streamFast = 0;
static volatile LONG g_verifyLeft = 0;
static volatile LONG g_mismatches = 0;
static volatile LONG g_logLines = 0;

static SRWLOCK g_poolLock = SRWLOCK_INIT;
static ReadAheadPool<8>* g_pool = nullptr;  // Immortal process-lifetime pool (zero atexit destructor)

static thread_local Scope* t_scope = nullptr;
static thread_local Totals* t_query = nullptr;
static thread_local int t_inFileIStream = 0;

static void LogStats(const char* what, const Totals& t, int64_t totalTicks) {
    if (!g_log || InterlockedIncrement(&g_logLines) > 500) return;
    g_log->ModuleFileLine(kMod,
                          "%s: %lld save headers in %.1f ms (%lld small reads, %lld disk reads); whole query %.1f ms; mismatch %ld",
                          what, static_cast<long long>(t.headers), Clock::ToMs(t.ticks),
                          static_cast<long long>(t.reads), static_cast<long long>(t.diskReads),
                          Clock::ToMs(totalTicks), g_mismatches);
}

static uint32_t __fastcall Detour_ReadFileAt(GameFile* f, uint64_t offset, uint64_t length, void* dst, uint64_t* got) {
    // Path 1: Active ReadHeader scope (Load/Save page header scan)
    if (Scope* s = t_scope; s && s->file == f) {
        ++s->reads;
        if (length == 0 || length > kHeaderSmall || !dst || !g_fast) {
            ++s->diskReads;
            return g_origReadFileAt(f, offset, length, dst, got);
        }
        if (offset < s->start || offset - s->start + length > s->size) {
            uint64_t n = 0;
            ++s->diskReads;
            s->start = offset;
            s->size = 0;
            if (g_origReadFileAt(f, offset, kHeaderBlock, s->block, &n) == 0 && n <= kHeaderBlock) s->size = n;
            if (length > s->size) {
                ++s->diskReads;
                return g_origReadFileAt(f, offset, length, dst, got);
            }
        }
        const unsigned char* src = s->block + (offset - s->start);
        if (s->verify) {
            uint64_t n = 0;
            const uint32_t rc = g_origReadFileAt(f, offset, length, dst, &n);
            if (rc != 0 || n != length || memcmp(dst, src, static_cast<size_t>(length)) != 0) {
                InterlockedIncrement(&g_mismatches);
                if (InterlockedExchange(&g_fast, 0) == 1 && g_log) {
                    g_log->ModuleSay(kMod, "VERIFY MISMATCH at offset %llu length %llu - fast path OFF for session",
                                     static_cast<unsigned long long>(offset), static_cast<unsigned long long>(length));
                }
                if (rc == 0 && got) *got = n;
                return rc;
            }
        } else {
            memcpy(dst, src, static_cast<size_t>(length));
        }
        f->position = offset + length;
        if (got) *got = length;
        return 0;
    }

    // Path 2: Scoped Serialization::FileIStream::Read (full save unserialization / serialized streams)
    if (t_inFileIStream > 0 && g_streamFast && g_pool && f &&
        f->handle != INVALID_HANDLE_VALUE && f->handle != nullptr &&
        (f->mode & 3u) == 1u && dst && length > 0 && length <= g_pool->MaxSmallRead()) {
        if (GetFileType(f->handle) == FILE_TYPE_DISK) {
            AcquireSRWLockExclusive(&g_poolLock);
            bool fromCache = false;
            const uint32_t rc = g_pool->Read(
                f, reinterpret_cast<uintptr_t>(f->handle), offset, length, dst, got, &fromCache,
                [f](uint64_t off, size_t blkSize, unsigned char* buf, uint64_t* n) {
                    return g_origReadFileAt(f, off, blkSize, buf, n);
                },
                [f](uint64_t off, uint64_t len, void* outDst, uint64_t* n) {
                    return g_origReadFileAt(f, off, len, outDst, n);
                });
            if (rc == 0 && fromCache) {
                f->position = offset + length;
            }
            ReleaseSRWLockExclusive(&g_poolLock);
            return rc;
        }
    }

    return g_origReadFileAt(f, offset, length, dst, got);
}

static void __fastcall Detour_StreamRead(void* stream, const void* req, void* a3, void* a4) {
    // Only engage read-ahead for genuine FileIStream instances matching the verified vtable.
    if (!g_streamFast || !stream || *static_cast<void* const*>(stream) != g_streamVtable) {
        g_origStreamRead(stream, req, a3, a4);
        return;
    }
    ++t_inFileIStream;
    __try {
        g_origStreamRead(stream, req, a3, a4);
    } __finally {
        --t_inFileIStream;
    }
}

static uint32_t SaveList_OnPreClose(void* rawFile, void* /*userCtx*/) {
    if (!rawFile || !g_streamFast || !g_pool) return 0;
    AcquireSRWLockExclusive(&g_poolLock);
    g_pool->Invalidate(rawFile);
    ReleaseSRWLockExclusive(&g_poolLock);
    return 0;
}

static void EndScope(Scope* s, Scope* previous) {
    t_scope = previous;
    if (s->size || s->diskReads) {
        LARGE_INTEGER p{};
        p.QuadPart = static_cast<LONGLONG>(s->file->position);
        SetFilePointerEx(s->file->handle, p, nullptr, FILE_BEGIN);
    }
    free(s->block);
}

static uint64_t __fastcall Detour_ReadHeader(void* stream, void* map) {
    if (!g_fast || !stream || *static_cast<void* const*>(stream) != g_streamVtable) {
        return g_origReadHeader(stream, map);
    }
    Scope s{};
    s.block = static_cast<unsigned char*>(malloc(kHeaderBlock));
    if (!s.block) return g_origReadHeader(stream, map);
    s.file = reinterpret_cast<GameFile*>(static_cast<char*>(stream) + 8);
    s.verify = g_verifyLeft > 0 && InterlockedDecrement(&g_verifyLeft) >= 0;
    Scope* const previous = t_scope;
    const int64_t t0 = Clock::Now();
    uint64_t ret = 0;
    t_scope = &s;
    __try {
        ret = g_origReadHeader(stream, map);
    } __finally {
        EndScope(&s, previous);
    }
    const Totals one = { 1, static_cast<int64_t>(s.reads), static_cast<int64_t>(s.diskReads), Clock::Now() - t0 };
    if (Totals* q = t_query) {
        q->headers += one.headers;
        q->reads += one.reads;
        q->diskReads += one.diskReads;
        q->ticks += one.ticks;
    } else {
        LogStats("single header", one, one.ticks);
    }
    return ret;
}

static void __fastcall Detour_ProcessQuery() {
    Totals t{};
    Totals* const previous = t_query;
    const int64_t t0 = Clock::Now();
    t_query = &t;
    __try {
        g_origProcessQuery();
    } __finally {
        t_query = previous;
    }
    if (t.headers) LogStats("list query", t, Clock::Now() - t0);
}

class SaveListModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "64 KiB save-header read-ahead + scoped 128 KiB FileIStream::Read LRU pool";
    }
    ModuleDomain Domain() const override { return ModuleDomain::Global; }
    int Priority() const override { return 20; }

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgEnable = cfg.GetBool(kMod, "Enable", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_cfgVerify = cfg.GetInt(kMod, "Verify", 0, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        if (g_cfgVerify < 0) g_cfgVerify = 0;
        g_cfgStreamReadAhead = cfg.GetBool(kMod, "StreamReadAhead", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        const int blkKiB = cfg.GetInt(kMod, "StreamReadAheadKiB", 128, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        size_t sz = static_cast<size_t>(blkKiB > 0 ? blkKiB : 128) * 1024;
        if (sz < 32 * 1024) sz = 32 * 1024;
        if (sz > 512 * 1024) sz = 512 * 1024;
        g_cfgStreamBlockSize = sz;
    }

    bool IsEnabled() const override { return g_cfgEnable; }

    bool VerifyTargets(const ModuleContext& ctx, std::string& failReason) override {
        tg_ = ctx.image.isDx12 ? &kTargetsDX12 : ctx.image.isDx11 ? &kTargetsDX11 : nullptr;
        if (!tg_) {
            failReason = "unknown executable";
            return false;
        }
        bool ok = VerifyRanges(ctx.image, tg_->r, kRangeCount, &failReason);
        const auto* slot = reinterpret_cast<const uintptr_t*>(ctx.image.Ptr(tg_->streamVtable + 0x30, 8));
        if (!slot || *slot != ctx.image.base + tg_->r[kR_StreamRead].rva) {
            failReason += (failReason.empty() ? "" : ", ") + std::string("FileIStream vtable+0x30");
            ok = false;
        }
        return ok;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        g_streamVtable = reinterpret_cast<const void*>(ctx.image.base + tg_->streamVtable);
        g_verifyLeft = g_cfgVerify;
        if (!g_pool) g_pool = new ReadAheadPool<8>();
        g_pool->Configure(g_cfgStreamBlockSize, 16 * 1024);

        std::string reason;
        const bool readOk = ctx.mux->InstallExclusive(
            ctx.image.MutPtr(tg_->r[kR_ReadFileAt].rva),
            reinterpret_cast<void*>(&Detour_ReadFileAt),
            reinterpret_cast<void**>(&g_origReadFileAt), kMod, &reason);
        if (!readOk) {
            detail = "yielded ReadFileAt (" + reason + ")";
            return ModuleStatus::Yielded;
        }
        const bool headerOk = ctx.mux->InstallExclusive(
            ctx.image.MutPtr(tg_->r[kR_ReadHeader].rva),
            reinterpret_cast<void*>(&Detour_ReadHeader),
            reinterpret_cast<void**>(&g_origReadHeader), kMod, &reason);
        if (!headerOk) {
            detail = "yielded ReadHeader (" + reason + ")";
            return ModuleStatus::Yielded;
        }
        const bool timed = ctx.mux->InstallExclusive(
            ctx.image.MutPtr(tg_->r[kR_ProcessQuery].rva),
            reinterpret_cast<void*>(&Detour_ProcessQuery),
            reinterpret_cast<void**>(&g_origProcessQuery), kMod, &reason);

        bool streamOk = false;
        if (g_cfgStreamReadAhead) {
            const bool closeOk = EnsureSharedCloseHook(ctx.mux, ctx.image.MutPtr(tg_->r[kR_Close].rva), &reason);
            const bool srOk = closeOk && ctx.mux->InstallExclusive(
                ctx.image.MutPtr(tg_->r[kR_StreamRead].rva),
                reinterpret_cast<void*>(&Detour_StreamRead),
                reinterpret_cast<void**>(&g_origStreamRead), kMod, &reason);
            if (srOk) {
                HookMux::CloseObserver obs{};
                obs.owner = kMod;
                obs.priority = 20;
                obs.preClose = &SaveList_OnPreClose;
                ctx.mux->AddCloseObserver(obs);
                InterlockedExchange(&g_streamFast, 1);
                streamOk = true;
            }
        }

        InterlockedExchange(&g_fast, 1);
        char buf[180];
        snprintf(buf, sizeof buf, "header=64KiB streamReadAhead=%s(%zuKiB) (%d ranges, Verify=%d%s)",
                 streamOk ? "on" : "off", g_cfgStreamBlockSize / 1024,
                 static_cast<int>(kRangeCount), g_cfgVerify, timed ? "" : ", no query timing");
        detail = buf;
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& ctx) override {
        InterlockedExchange(&g_fast, 0);
        InterlockedExchange(&g_streamFast, 0);
        if (ctx.mux) ctx.mux->RemoveCloseObservers(kMod);
        ReadPoolStats st{};
        if (g_pool) {
            AcquireSRWLockExclusive(&g_poolLock);
            st = g_pool->Stats();
            g_pool->FreeAll();
            ReleaseSRWLockExclusive(&g_poolLock);
        }
        if (g_log && st.appReads > 0) {
            g_log->ModuleSay(
                kMod,
                "FileIStream summary: %llu reads (%llu cache hits, %llu disk refills, %llu bypasses, %.2f MiB served, %llu closes)",
                static_cast<unsigned long long>(st.appReads),
                static_cast<unsigned long long>(st.cacheHits),
                static_cast<unsigned long long>(st.diskRefills),
                static_cast<unsigned long long>(st.directBypasses),
                static_cast<double>(st.bytesServed) / (1024.0 * 1024.0),
                static_cast<unsigned long long>(st.invalidations));
        }
    }

    void OnProcessExit() noexcept override {
        InterlockedExchange(&g_fast, 0);
        InterlockedExchange(&g_streamFast, 0);
    }

private:
    const ExeTargets* tg_ = nullptr;
};

REGISTER_GLOBAL_PERF_MODULE(SaveListModule);

}  // namespace
}  // namespace civ6perf::savelist
