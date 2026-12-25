// SaveFastModule - Accelerates .Civ6Save serialization (autosave hitch) and unserialization.
//
// Root causes verified by disassembly of CivilizationVI.exe & CivilizationVI_DX12.exe:
// 1. ZlibOStream::WriteRaw/WriteSlice calls deflate(&zstream, Z_NO_FLUSH) on EVERY tiny
//    1-8 byte field write from GameCore::Serialize (~5-9M calls for a 34 MiB late-game
//    save) AND initializes zlib 1.2.7 at Z_DEFAULT_COMPRESSION (level 6, deflate_slow).
// 2. ZlibIStream::ReadRaw/ReadSlice constructs a temporary MemoryBuffer, calls EnsureCap,
//    and invokes inflate(&zstream, Z_SYNC_FLUSH) on EVERY tiny 1-8 byte field read during
//    UNSERIALIZE.
//
// Solution (100% vanilla .Civ6Save format compatible, AffectsSavedGames=0):
// - Coalesces ZlibOStream writes in a 64 KiB staging buffer (TLS lock-free fast path)
//   before calling Civ 6's own ZlibOStream::WriteSlice.
// - Tunes ZlibOStream's deflateInit_ level (default 1 = Z_BEST_SPEED, configurable -1..9)
//   strictly scoped via TLS to ZlibOStream writes, preserving Civ 6's own Z_SYNC_FLUSH
//   and 64 KiB length-prefixed chunk framing.
// - Buffers ZlibIStream decompressed reads in a 64 KiB read-ahead buffer with strict
//   zero-over-read guarantee (never reads a new compressed chunk from the underlying
//   FileIStream unless both the decompressed buffer and zstream.avail_in are empty and
//   the caller still requests > 0 bytes).
// - Times DoGameStateSaveRequest to log end-to-end save duration and compression stats.
//
// Exit safety: ZERO atexit destructors, ZERO background threads, ZERO pthread_mutex.

#ifndef CIV6_PLUGIN_GLOBAL
#define CIV6_PLUGIN_GLOBAL
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "core/Telemetry.h"
#include "FastDeflate.h"
#include "SaveFastBuffer.h"
#include "SaveFastTargets.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

namespace civ6perf::savefast {

namespace {

// Exact Win64 zlib 1.2.7 z_stream layout (0x58 bytes, verified from EXE disassembly).
struct ZStreamWin64 {
    const uint8_t* next_in;   // +0x00
    uint32_t       avail_in;  // +0x08
    uint32_t       total_in;  // +0x0c
    uint8_t*       next_out;  // +0x10
    uint32_t       avail_out; // +0x18
    uint32_t       total_out; // +0x1c
    const char*    msg;       // +0x20
    void*          state;     // +0x28
    void*          zalloc;    // +0x30
    void*          zfree;     // +0x38
    void*          opaque;    // +0x40
    int32_t        data_type; // +0x48
    uint32_t       adler;     // +0x4c
    uint32_t       reserved;  // +0x50
    uint32_t       pad54;     // +0x54
};
static_assert(sizeof(ZStreamWin64) == 0x58, "Win64 z_stream size mismatch");

// Exact layout of Firaxis ZlibOStream / ZlibIStream (0x10070 bytes).
struct ZlibStreamObj {
    const void* const* vtable;      // +0x00
    void*              underlying;  // +0x08
    uint8_t            flag10;      // +0x10
    uint8_t            initialized; // +0x11
    uint8_t            pad12[6];    // +0x12
    ZStreamWin64       zstream;     // +0x18 .. +0x6f
    uint8_t            chunkBuf[0x10000]; // +0x70 .. +0x1006f
};
static_assert(offsetof(ZlibStreamObj, zstream) == 0x18, "zstream offset");
static_assert(offsetof(ZlibStreamObj, chunkBuf) == 0x70, "chunkBuf offset");
static_assert(sizeof(ZlibStreamObj) == 0x10070, "ZlibStreamObj size");

struct MemoryBuffer {
    uint8_t* ptr;       // +0x00
    uint64_t size;      // +0x08
    uint64_t capacity;  // +0x10
    void*    allocator; // +0x18
};
static_assert(sizeof(MemoryBuffer) == 0x20, "MemoryBuffer size");

struct ReadRequest {
    int64_t  offset; // +0x00
    uint64_t size;   // +0x08
    uint64_t align;  // +0x10
    uint64_t pad18;  // +0x18
    uint64_t pad20;  // +0x20
};
static_assert(sizeof(ReadRequest) == 0x28, "ReadRequest size");

// Function pointer types matching Win64 x86-64 ABI.
typedef ZlibStreamObj*(__fastcall* FnZlibCtor)(ZlibStreamObj* self, void* underlying, uint8_t flag);
typedef uint32_t(__fastcall* FnZlibOFlush)(ZlibStreamObj* self);
typedef uint32_t(__fastcall* FnZlibOWriteSlice)(ZlibStreamObj* self, const MemoryBuffer* slice);
typedef uint32_t(__fastcall* FnZlibOWriteRaw)(ZlibStreamObj* self, const void* ptr, uint64_t len);
typedef void(__fastcall* FnZlibIDtor)(ZlibStreamObj* self);
typedef ZlibStreamObj*(__fastcall* FnZlibIDelDtor)(ZlibStreamObj* self, uint32_t flags);
typedef void(__fastcall* FnZlibIReadSlice)(ZlibStreamObj* self, const ReadRequest* req, MemoryBuffer* outBuf);
typedef void(__fastcall* FnZlibIReadRaw)(ZlibStreamObj* self, const ReadRequest* req, void* dst, uint64_t dstCap);
typedef int(__fastcall* FnDeflateInit)(ZStreamWin64* strm, int level, const char* ver, int sz);
typedef int(__fastcall* FnInflateInit)(ZStreamWin64* strm, const char* ver, int sz);
typedef int(__fastcall* FnInflate)(ZStreamWin64* strm, int flush);
typedef int(__fastcall* FnInflateEnd)(ZStreamWin64* strm);
typedef uint8_t(__fastcall* FnMemBufEnsureCap)(MemoryBuffer* buf, uint64_t cap, uint64_t align);
typedef void(__fastcall* FnDoGameStateSaveRequest)();
typedef void(__fastcall* FnUnderlyingReadRaw)(void* self, const ReadRequest* req, void* dst, uint64_t dstCap);
typedef void(__fastcall* FnUnderlyingWait)(void* self);
typedef uint32_t(__fastcall* FnUnderlyingWriteRaw)(void* self, const void* ptr, uint64_t len);

static constexpr const char* kMod = "SaveFast";
static constexpr char kZlibVersion127[] = "1.2.7";
static constexpr size_t kMaxSlots = 16;
static constexpr size_t kMinBufKiB = 16;
static constexpr size_t kMaxBufKiB = 512;
static constexpr size_t kMaxSingleSlice = 0x10000000;  // 256 MiB safety chunk cap for uint32 avail_in

struct OStreamSlot {
    ZlibStreamObj* stream = nullptr;
    DWORD ownerTid = 0;
    uint32_t gen = 0;
    bool inUse = false;
    bool usedFastDeflate = false;
    ZlibWriteCoalescer buf;
    FastDeflateStream fastDeflate;
    int64_t startQpc = 0;
    int64_t deflateTicks = 0;
};

struct IStreamSlot {
    ZlibStreamObj* stream = nullptr;
    DWORD ownerTid = 0;
    uint32_t gen = 0;
    bool inUse = false;
    ZlibReadAheadBuffer buf;
    int64_t startQpc = 0;
    int64_t inflateTicks = 0;
};

static Logger* g_log = nullptr;
static const void* g_zlibIStreamVtable = nullptr;

// Original trampolines / direct target function pointers.
static FnZlibCtor g_origOCtor = nullptr;
static FnZlibOFlush g_origOFlush = nullptr;
static FnZlibOWriteSlice g_origOWriteSlice = nullptr;
static FnZlibOWriteRaw g_origOWriteRaw = nullptr;
static FnZlibCtor g_origICtor = nullptr;
static FnZlibIDtor g_origIDtor = nullptr;
static FnZlibIDelDtor g_origIDelDtor = nullptr;
static FnZlibIReadSlice g_origIReadSlice = nullptr;
static FnZlibIReadRaw g_origIReadRaw = nullptr;
static FnDeflateInit g_origDeflateInit = nullptr;
static FnInflateInit g_fnInflateInit = nullptr;
static FnInflate g_fnInflate = nullptr;
static FnInflateEnd g_fnInflateEnd = nullptr;
static FnMemBufEnsureCap g_fnMemBufEnsureCap = nullptr;
static FnDoGameStateSaveRequest g_origDoSave = nullptr;

// Config.
static bool g_cfgEnable = true;
static int g_cfgCompLevel = 1;  // -1 = vanilla (6), 0..9 = explicit zlib level
static bool g_cfgFastDeflate = true;  // SIMD/64-bit RFC 1950/1951 compressor when WriteBuffer=1 & CompressionLevel=1
static bool g_cfgWriteBuffer = true;
static size_t g_cfgWriteBufBytes = 64 * 1024;
static bool g_cfgReadAhead = true;
static size_t g_cfgReadBufBytes = 64 * 1024;
static std::atomic<bool> g_active{false};

static inline bool UseFastDeflate() noexcept {
    return g_cfgFastDeflate && g_cfgWriteBuffer && g_cfgCompLevel == 1;
}

// Immortal heap-allocated slot tables (zero atexit destructors).
static SRWLOCK g_oLock = SRWLOCK_INIT;
static OStreamSlot* g_oSlots = nullptr;
static volatile LONG g_oGen = 1;

static SRWLOCK g_iLock = SRWLOCK_INIT;
static IStreamSlot* g_iSlots = nullptr;
static volatile LONG g_iGen = 1;

// Single contiguous POD thread-local fast-path struct (one gs:[0x58] lookup, zero __cxa_thread_atexit).
struct SaveFastTls {
    ZlibStreamObj* lastOStream;
    OStreamSlot*   lastOSlot;
    uint32_t       lastOGen;
    int32_t        inOFlush;
    ZlibStreamObj* lastIStream;
    IStreamSlot*   lastISlot;
    uint32_t       lastIGen;
    int32_t        overrideDeflateLevel;  // -2 = do not override (0 = uninitialized -> treated as -2 via flag)
    uint8_t        hasOverrideLevel;
};
static thread_local SaveFastTls t_fast{};

// Per-DoGameStateSaveRequest telemetry accumulators (TLS, main thread).
static thread_local int t_inSaveReq = 0;
static thread_local uint64_t t_saveAppWrites = 0;
static thread_local uint64_t t_saveFlushes = 0;
static thread_local uint64_t t_saveUncompBytes = 0;
static thread_local uint64_t t_saveCompBytes = 0;
static thread_local int64_t t_saveDeflateTicks = 0;

// Session telemetry totals.
static volatile LONG64 g_totalSaves = 0;
static volatile LONG64 g_totalSaveTicks = 0;
static volatile LONG64 g_totalOWrites = 0;
static volatile LONG64 g_totalOFlushes = 0;
static volatile LONG64 g_totalOBytes = 0;
static volatile LONG64 g_totalIReads = 0;
static volatile LONG64 g_totalIRefills = 0;
static volatile LONG64 g_totalIBytes = 0;

// ==================== ZlibOStream helpers ====================

static OStreamSlot* FindOSlotLocked(ZlibStreamObj* s) {
    if (!g_oSlots) return nullptr;
    for (size_t i = 0; i < kMaxSlots; ++i) {
        if (g_oSlots[i].inUse && g_oSlots[i].stream == s) return &g_oSlots[i];
    }
    return nullptr;
}

static OStreamSlot* AcquireOSlot(ZlibStreamObj* s) {
    if (!g_oSlots) return nullptr;
    const DWORD tid = GetCurrentThreadId();
    AcquireSRWLockExclusive(&g_oLock);
    OStreamSlot* slot = FindOSlotLocked(s);
    if (slot) {
        if (slot->ownerTid != tid) {
            slot->ownerTid = 0;  // Shared across threads
        }
        ReleaseSRWLockExclusive(&g_oLock);
        return slot;
    }
    for (size_t i = 0; i < kMaxSlots; ++i) {
        if (!g_oSlots[i].inUse) {
            OStreamSlot& sl = g_oSlots[i];
            if (!sl.buf.EnsureCapacity(g_cfgWriteBufBytes)) {
                ReleaseSRWLockExclusive(&g_oLock);
                return nullptr;
            }
            if (UseFastDeflate()) {
                (void)sl.fastDeflate.EnsureInitialized();
            }
            sl.buf.Reset();
            sl.fastDeflate.Reset();
            sl.usedFastDeflate = false;
            sl.stream = s;
            sl.ownerTid = tid;
            sl.gen = static_cast<uint32_t>(InterlockedIncrement(&g_oGen));
            sl.startQpc = Clock::Now();
            sl.deflateTicks = 0;
            sl.inUse = true;
            ReleaseSRWLockExclusive(&g_oLock);
            t_fast.lastOStream = s;
            t_fast.lastOSlot = &sl;
            t_fast.lastOGen = sl.gen;
            return &sl;
        }
    }
    ReleaseSRWLockExclusive(&g_oLock);
    return nullptr;
}

static void DiscardOSlot(ZlibStreamObj* s) {
    if (t_fast.lastOStream == s) {
        t_fast.lastOStream = nullptr;
        t_fast.lastOSlot = nullptr;
        t_fast.lastOGen = 0;
    }
    if (!g_oSlots) return;
    AcquireSRWLockExclusive(&g_oLock);
    if (OStreamSlot* sl = FindOSlotLocked(s)) {
        sl->stream = nullptr;
        sl->ownerTid = 0;
        sl->gen = static_cast<uint32_t>(InterlockedIncrement(&g_oGen));
        sl->buf.Reset();
        sl->fastDeflate.Reset();
        sl->usedFastDeflate = false;
        sl->inUse = false;
    }
    ReleaseSRWLockExclusive(&g_oLock);
}

[[gnu::noinline]]
static uint32_t ForwardToVanillaWriteSlice(ZlibStreamObj* s, const void* ptr, size_t len, int64_t* ticksOut) {
    const uint8_t* p = static_cast<const uint8_t*>(ptr);
    const int64_t t0 = Clock::Now();
    const int32_t prevFlush = t_fast.inOFlush;
    const int32_t prevLevel = t_fast.overrideDeflateLevel;
    const uint8_t prevHas = t_fast.hasOverrideLevel;
    t_fast.inOFlush = 1;
    t_fast.overrideDeflateLevel = g_cfgCompLevel;
    t_fast.hasOverrideLevel = 1;

    uint32_t rc = 0;
    while (len > 0) {
        const size_t chunk = (len > kMaxSingleSlice) ? kMaxSingleSlice : len;
        MemoryBuffer mb{};
        mb.ptr = const_cast<uint8_t*>(p);
        mb.size = 0;
        mb.capacity = chunk;
        mb.allocator = nullptr;
        rc = g_origOWriteSlice(s, &mb);
        if (rc != 0) break;
        p += chunk;
        len -= chunk;
    }

    t_fast.overrideDeflateLevel = prevLevel;
    t_fast.hasOverrideLevel = prevHas;
    t_fast.inOFlush = prevFlush;
    const int64_t dt = Clock::Now() - t0;
    if (ticksOut) *ticksOut += dt;
    return rc;
}

[[gnu::noinline]]
static uint32_t WriteChunkToUnderlying(void* under, const uint8_t* chunk, uint32_t chunkLen) {
    if (!under) return 1;
    void* const* uvt = *reinterpret_cast<void* const* const*>(under);
    auto fnWriteRaw = reinterpret_cast<FnUnderlyingWriteRaw>(uvt[5]);  // +0x28
    uint32_t sz = chunkLen;
    uint32_t rc = fnWriteRaw(under, &sz, 4);
    if (rc != 0) return rc;
    return fnWriteRaw(under, chunk, chunkLen);
}

[[gnu::noinline]]
static uint32_t FlushBlockToCompressor(ZlibStreamObj* s, OStreamSlot* sl, const void* data, size_t n) {
    if (UseFastDeflate() && s->initialized == 0 && s->underlying != nullptr &&
        sl->fastDeflate.EnsureInitialized()) {
        sl->usedFastDeflate = true;
        const int64_t t0 = Clock::Now();
        void* const under = s->underlying;
        const uint32_t rc = sl->fastDeflate.Write(
            static_cast<const uint8_t*>(data), n,
            [under](const uint8_t* chunk, uint32_t chunkLen) -> uint32_t {
                return WriteChunkToUnderlying(under, chunk, chunkLen);
            });
        sl->deflateTicks += (Clock::Now() - t0);
        return rc;
    }
    return ForwardToVanillaWriteSlice(s, data, n, &sl->deflateTicks);
}

[[gnu::noinline]]
static uint32_t BufferedWriteSlow(ZlibStreamObj* s, const void* ptr, size_t len) {
    if (!ptr || len == 0) return 0;

    // Buffer full on already-cached single-thread slot?
    OStreamSlot* sl = t_fast.lastOSlot;
    if (t_fast.lastOStream == s && sl != nullptr && sl->gen == t_fast.lastOGen && sl->ownerTid != 0) {
        return sl->buf.Write(ptr, len, [s, sl](const void* data, size_t n) {
            return FlushBlockToCompressor(s, sl, data, n);
        });
    }

    sl = AcquireOSlot(s);
    if (!sl) {
        // Pool exhausted: safe direct pass-through (still applies compression level).
        int64_t dt = 0;
        const uint32_t rc = ForwardToVanillaWriteSlice(s, ptr, len, &dt);
        if (t_inSaveReq) {
            t_saveAppWrites++;
            t_saveFlushes++;
            t_saveUncompBytes += len;
            t_saveDeflateTicks += dt;
        }
        return rc;
    }

    if (sl->ownerTid == GetCurrentThreadId()) {
        t_fast.lastOStream = s;
        t_fast.lastOSlot = sl;
        t_fast.lastOGen = sl->gen;
        return sl->buf.Write(ptr, len, [s, sl](const void* data, size_t n) {
            return FlushBlockToCompressor(s, sl, data, n);
        });
    }

    // Rare cross-thread fallback.
    AcquireSRWLockExclusive(&g_oLock);
    const uint32_t rc = sl->buf.Write(ptr, len, [s, sl](const void* data, size_t n) {
        return FlushBlockToCompressor(s, sl, data, n);
    });
    ReleaseSRWLockExclusive(&g_oLock);
    return rc;
}

// ==================== ZlibOStream detours ====================

static ZlibStreamObj* __fastcall Detour_ZlibOCtor(ZlibStreamObj* self, void* underlying, uint8_t flag) {
    if (g_active.load(std::memory_order_relaxed)) {
        DiscardOSlot(self);
    }
    return g_origOCtor(self, underlying, flag);
}

[[gnu::noinline]]
static uint32_t WriteRawUnbufferedSlow(ZlibStreamObj* self, const void* ptr, uint64_t len) {
    int64_t dt = 0;
    const uint32_t rc = ForwardToVanillaWriteSlice(self, ptr, static_cast<size_t>(len), &dt);
    if (t_inSaveReq) {
        t_saveAppWrites++;
        t_saveFlushes++;
        t_saveUncompBytes += len;
        t_saveDeflateTicks += dt;
    }
    return rc;
}

static uint32_t __fastcall Detour_ZlibOWriteRaw(ZlibStreamObj* self, const void* ptr, uint64_t len) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed), 0)) {
        return g_origOWriteRaw(self, ptr, len);
    }
    SaveFastTls& tls = t_fast;
    if (__builtin_expect(tls.inOFlush != 0, 0)) {
        return g_origOWriteRaw(self, ptr, len);
    }
    if (__builtin_expect(!g_cfgWriteBuffer, 0)) {
        return WriteRawUnbufferedSlow(self, ptr, len);
    }
    // Zero-push leaf fast path (99.994% of ~10M GameCore::Serialize writes per autosave).
    OStreamSlot* sl = tls.lastOSlot;
    if (__builtin_expect(tls.lastOStream == self && sl != nullptr &&
                         sl->gen == tls.lastOGen && sl->ownerTid != 0, 1)) {
        if (__builtin_expect(sl->buf.TryWriteFast(ptr, static_cast<size_t>(len)), 1)) {
            return 0;
        }
    }
    return BufferedWriteSlow(self, ptr, static_cast<size_t>(len));
}

[[gnu::noinline]]
static uint32_t WriteSliceUnbufferedSlow(ZlibStreamObj* self, const MemoryBuffer* slice, uint32_t len32) {
    const int32_t prevLevel = t_fast.overrideDeflateLevel;
    const uint8_t prevHas = t_fast.hasOverrideLevel;
    t_fast.overrideDeflateLevel = g_cfgCompLevel;
    t_fast.hasOverrideLevel = 1;
    const int64_t t0 = Clock::Now();
    const uint32_t rc = g_origOWriteSlice(self, slice);
    const int64_t dt = Clock::Now() - t0;
    t_fast.overrideDeflateLevel = prevLevel;
    t_fast.hasOverrideLevel = prevHas;
    if (t_inSaveReq) {
        t_saveAppWrites++;
        t_saveFlushes++;
        t_saveUncompBytes += len32;
        t_saveDeflateTicks += dt;
    }
    return rc;
}

static uint32_t __fastcall Detour_ZlibOWriteSlice(ZlibStreamObj* self, const MemoryBuffer* slice) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) || !slice, 0)) {
        return g_origOWriteSlice(self, slice);
    }
    SaveFastTls& tls = t_fast;
    if (__builtin_expect(tls.inOFlush != 0, 0)) {
        return g_origOWriteSlice(self, slice);
    }
    const uint32_t len32 = static_cast<uint32_t>(slice->capacity);
    if (__builtin_expect(!g_cfgWriteBuffer, 0)) {
        return WriteSliceUnbufferedSlow(self, slice, len32);
    }
    OStreamSlot* sl = tls.lastOSlot;
    if (__builtin_expect(tls.lastOStream == self && sl != nullptr &&
                         sl->gen == tls.lastOGen && sl->ownerTid != 0, 1)) {
        if (__builtin_expect(sl->buf.TryWriteFast(slice->ptr, len32), 1)) {
            return 0;
        }
    }
    return BufferedWriteSlow(self, slice->ptr, len32);
}

static uint32_t __fastcall Detour_ZlibOFlush(ZlibStreamObj* self) {
    if (!g_active.load(std::memory_order_relaxed)) {
        return g_origOFlush(self);
    }

    OStreamSlot* sl = nullptr;
    if (t_fast.lastOStream == self && t_fast.lastOSlot != nullptr && t_fast.lastOSlot->gen == t_fast.lastOGen) {
        sl = t_fast.lastOSlot;
        t_fast.lastOStream = nullptr;
        t_fast.lastOSlot = nullptr;
        t_fast.lastOGen = 0;
    } else if (g_oSlots) {
        AcquireSRWLockExclusive(&g_oLock);
        sl = FindOSlotLocked(self);
        ReleaseSRWLockExclusive(&g_oLock);
    }

    uint32_t drainRc = 0;
    uint64_t appWrites = 0;
    uint64_t flushes = 0;
    uint64_t uncompBytes = 0;
    uint32_t compBytes = 0;
    int64_t deflateTicks = 0;
    bool finishedFast = false;

    if (sl) {
        drainRc = sl->buf.Flush([self, sl](const void* data, size_t n) {
            return FlushBlockToCompressor(self, sl, data, n);
        });
        if (sl->usedFastDeflate) {
            finishedFast = true;
            if (drainRc == 0) {
                const int64_t t0 = Clock::Now();
                void* const under = self->underlying;
                drainRc = sl->fastDeflate.FinishSyncFlush(
                    [under](const uint8_t* chunk, uint32_t chunkLen) -> uint32_t {
                        return WriteChunkToUnderlying(under, chunk, chunkLen);
                    });
                sl->deflateTicks += (Clock::Now() - t0);
            }
            compBytes = static_cast<uint32_t>(sl->fastDeflate.TotalOut());
            self->zstream.total_out = compBytes;
            self->initialized = 0;
        }
        appWrites = sl->buf.AppWrites();
        flushes = sl->buf.Flushes();
        uncompBytes = sl->buf.TotalBytes();
        deflateTicks = sl->deflateTicks;
        DiscardOSlot(self);
    }

    uint32_t flushRc = 0;
    if (!finishedFast) {
        const int64_t t0 = Clock::Now();
        flushRc = g_origOFlush(self);
        deflateTicks += (Clock::Now() - t0);
        compBytes = self->zstream.total_out;
    }

    if (appWrites > 0) {
        InterlockedAdd64(&g_totalOWrites, static_cast<LONG64>(appWrites));
        InterlockedAdd64(&g_totalOFlushes, static_cast<LONG64>(flushes));
        InterlockedAdd64(&g_totalOBytes, static_cast<LONG64>(uncompBytes));
    }
    if (t_inSaveReq) {
        t_saveAppWrites += appWrites;
        t_saveFlushes += flushes;
        t_saveUncompBytes += uncompBytes;
        t_saveCompBytes += compBytes;
        t_saveDeflateTicks += deflateTicks;
    }

    return (drainRc != 0) ? drainRc : flushRc;
}

static int __fastcall Detour_DeflateInit127(ZStreamWin64* strm, int level, const char* ver, int sz) {
    if (g_active.load(std::memory_order_relaxed) &&
        t_fast.hasOverrideLevel &&
        t_fast.overrideDeflateLevel >= 0 && t_fast.overrideDeflateLevel <= 9 &&
        level == -1) {
        level = t_fast.overrideDeflateLevel;
    }
    return g_origDeflateInit(strm, level, ver, sz);
}

// ==================== ZlibIStream helpers ====================

static IStreamSlot* FindISlotLocked(ZlibStreamObj* s) {
    if (!g_iSlots) return nullptr;
    for (size_t i = 0; i < kMaxSlots; ++i) {
        if (g_iSlots[i].inUse && g_iSlots[i].stream == s) return &g_iSlots[i];
    }
    return nullptr;
}

static IStreamSlot* AcquireISlot(ZlibStreamObj* s) {
    if (!g_iSlots) return nullptr;
    const DWORD tid = GetCurrentThreadId();
    AcquireSRWLockExclusive(&g_iLock);
    IStreamSlot* slot = FindISlotLocked(s);
    if (slot) {
        if (slot->ownerTid != tid) {
            slot->ownerTid = 0;
        }
        ReleaseSRWLockExclusive(&g_iLock);
        return slot;
    }
    for (size_t i = 0; i < kMaxSlots; ++i) {
        if (!g_iSlots[i].inUse) {
            IStreamSlot& sl = g_iSlots[i];
            if (!sl.buf.EnsureCapacity(g_cfgReadBufBytes)) {
                ReleaseSRWLockExclusive(&g_iLock);
                return nullptr;
            }
            sl.buf.Reset();
            sl.stream = s;
            sl.ownerTid = tid;
            sl.gen = static_cast<uint32_t>(InterlockedIncrement(&g_iGen));
            sl.startQpc = Clock::Now();
            sl.inflateTicks = 0;
            sl.inUse = true;
            ReleaseSRWLockExclusive(&g_iLock);
            t_fast.lastIStream = s;
            t_fast.lastISlot = &sl;
            t_fast.lastIGen = sl.gen;
            return &sl;
        }
    }
    ReleaseSRWLockExclusive(&g_iLock);
    return nullptr;
}

static void ReleaseISlot(ZlibStreamObj* s, bool logLarge) {
    if (t_fast.lastIStream == s) {
        t_fast.lastIStream = nullptr;
        t_fast.lastISlot = nullptr;
        t_fast.lastIGen = 0;
    }
    if (!g_iSlots) return;

    uint64_t appReads = 0;
    uint64_t refills = 0;
    uint64_t totalBytes = 0;
    int64_t inflateTicks = 0;
    bool hadSlot = false;

    AcquireSRWLockExclusive(&g_iLock);
    if (IStreamSlot* sl = FindISlotLocked(s)) {
        appReads = sl->buf.AppReads();
        refills = sl->buf.Refills();
        totalBytes = sl->buf.TotalBytes();
        inflateTicks = sl->inflateTicks;
        hadSlot = true;

        sl->stream = nullptr;
        sl->ownerTid = 0;
        sl->gen = static_cast<uint32_t>(InterlockedIncrement(&g_iGen));
        sl->buf.Reset();
        sl->inUse = false;
    }
    ReleaseSRWLockExclusive(&g_iLock);

    if (hadSlot && appReads > 0) {
        InterlockedAdd64(&g_totalIReads, static_cast<LONG64>(appReads));
        InterlockedAdd64(&g_totalIRefills, static_cast<LONG64>(refills));
        InterlockedAdd64(&g_totalIBytes, static_cast<LONG64>(totalBytes));
        if (logLarge && g_log && totalBytes >= (1u << 20)) {
            g_log->ModuleFileLine(
                kMod, "load stream: %.2f MiB in %.1f ms (%llu reads -> %llu inflates)",
                static_cast<double>(totalBytes) / 1048576.0,
                Clock::ToMs(inflateTicks),
                static_cast<unsigned long long>(appReads),
                static_cast<unsigned long long>(refills));
        }
    }
}

// Pulls at most ONE compressed chunk from underlying if avail_in == 0, then calls inflate once.
[[gnu::noinline]]
static RefillStatus ZlibIStreamRefillOne(ZlibStreamObj* s, uint8_t* out, size_t maxOut,
                                         size_t* outProduced, int64_t* ticksOut) {
    *outProduced = 0;
    const int64_t t0 = Clock::Now();

    if (s->initialized == 0) {
        s->zstream.next_in = nullptr;
        s->zstream.avail_in = 0;
        s->zstream.next_out = nullptr;
        s->zstream.avail_out = 0;
        s->zstream.zalloc = nullptr;
        s->zstream.zfree = nullptr;
        s->zstream.opaque = nullptr;
        if (g_fnInflateInit(&s->zstream, kZlibVersion127, static_cast<int>(sizeof(ZStreamWin64))) != 0) {
            if (ticksOut) *ticksOut += (Clock::Now() - t0);
            return RefillStatus::Error;
        }
        s->initialized = 1;
    }

    if (s->zstream.avail_in == 0) {
        void* under = s->underlying;
        if (!under) {
            if (ticksOut) *ticksOut += (Clock::Now() - t0);
            return RefillStatus::Error;
        }
        void* const* uvt = *reinterpret_cast<void* const* const*>(under);
        auto fnReadRaw = reinterpret_cast<FnUnderlyingReadRaw>(uvt[6]);  // +0x30
        auto fnWait = reinterpret_cast<FnUnderlyingWait>(uvt[8]);        // +0x40

        int32_t chunkLen = 0;
        ReadRequest r4{};
        r4.offset = -1;
        r4.size = 4;
        r4.align = 16;
        fnReadRaw(under, &r4, &chunkLen, 4);
        fnWait(under);

        if (chunkLen < 0 || chunkLen > 0x10000) {
            if (ticksOut) *ticksOut += (Clock::Now() - t0);
            return RefillStatus::Error;
        }

        ReadRequest rn{};
        rn.offset = -1;
        rn.size = static_cast<uint64_t>(chunkLen);
        rn.align = 16;
        fnReadRaw(under, &rn, s->chunkBuf, static_cast<uint64_t>(chunkLen));
        fnWait(under);

        s->zstream.next_in = s->chunkBuf;
        s->zstream.avail_in = static_cast<uint32_t>(chunkLen);
    }

    const uint32_t outCap = (maxOut > kMaxSingleSlice)
        ? static_cast<uint32_t>(kMaxSingleSlice)
        : static_cast<uint32_t>(maxOut);
    s->zstream.next_out = out;
    s->zstream.avail_out = outCap;

    const int rc = g_fnInflate(&s->zstream, 2 /* Z_SYNC_FLUSH */);
    const size_t produced = static_cast<size_t>(outCap - s->zstream.avail_out);
    *outProduced = produced;

    if (ticksOut) *ticksOut += (Clock::Now() - t0);

    if (rc == 0 /* Z_OK */) {
        return RefillStatus::Ok;
    }
    if (rc == 1 /* Z_STREAM_END */) {
        s->initialized = 0;
        g_fnInflateEnd(&s->zstream);
        return RefillStatus::StreamEnd;
    }
    return RefillStatus::Error;
}

[[gnu::noinline]]
static size_t BufferedReadSlow(ZlibStreamObj* s, uint8_t* dst, size_t want) {
    IStreamSlot* sl = t_fast.lastISlot;
    if (t_fast.lastIStream == s && sl != nullptr && sl->gen == t_fast.lastIGen && sl->ownerTid != 0) {
        return sl->buf.Read(dst, want, [s, sl](uint8_t* out, size_t cap, size_t* got) {
            return ZlibIStreamRefillOne(s, out, cap, got, &sl->inflateTicks);
        });
    }

    sl = AcquireISlot(s);
    if (!sl) {
        // Pool full: run direct unbuffered loop using ZlibIStreamRefillOne.
        size_t total = 0;
        while (want > 0) {
            size_t got = 0;
            const RefillStatus st = ZlibIStreamRefillOne(s, dst, want, &got, nullptr);
            if (st == RefillStatus::Error) return 0;
            dst += got;
            want -= got;
            total += got;
            if (st == RefillStatus::StreamEnd || got == 0) break;
        }
        return total;
    }

    if (sl->ownerTid == GetCurrentThreadId()) {
        t_fast.lastIStream = s;
        t_fast.lastISlot = sl;
        t_fast.lastIGen = sl->gen;
        return sl->buf.Read(dst, want, [s, sl](uint8_t* out, size_t cap, size_t* got) {
            return ZlibIStreamRefillOne(s, out, cap, got, &sl->inflateTicks);
        });
    }

    AcquireSRWLockExclusive(&g_iLock);
    const size_t got = sl->buf.Read(dst, want, [s, sl](uint8_t* out, size_t cap, size_t* n) {
        return ZlibIStreamRefillOne(s, out, cap, n, &sl->inflateTicks);
    });
    ReleaseSRWLockExclusive(&g_iLock);
    return got;
}

// ==================== ZlibIStream detours ====================

static ZlibStreamObj* __fastcall Detour_ZlibICtor(ZlibStreamObj* self, void* underlying, uint8_t flag) {
    if (g_active.load(std::memory_order_relaxed)) {
        ReleaseISlot(self, false);
    }
    return g_origICtor(self, underlying, flag);
}

static void __fastcall Detour_ZlibIDtor(ZlibStreamObj* self) {
    if (g_active.load(std::memory_order_relaxed)) {
        ReleaseISlot(self, true);
    }
    g_origIDtor(self);
}

static ZlibStreamObj* __fastcall Detour_ZlibIDelDtor(ZlibStreamObj* self, uint32_t flags) {
    if (g_active.load(std::memory_order_relaxed)) {
        ReleaseISlot(self, true);
    }
    return g_origIDelDtor(self, flags);
}

[[gnu::noinline]]
static void ReadSliceSlow(ZlibStreamObj* self, const ReadRequest* req, MemoryBuffer* outBuf, size_t want) {
    if (!outBuf->ptr || outBuf->capacity < want) {
        if (!g_fnMemBufEnsureCap(outBuf, want, req->align)) {
            return;
        }
    }
    outBuf->size = BufferedReadSlow(self, outBuf->ptr, want);
}

static void __fastcall Detour_ZlibIReadSlice(ZlibStreamObj* self, const ReadRequest* req, MemoryBuffer* outBuf) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) || !g_cfgReadAhead || !req || !outBuf, 0)) {
        g_origIReadSlice(self, req, outBuf);
        return;
    }
    const size_t want = static_cast<size_t>(req->size);
    if (__builtin_expect(outBuf->ptr != nullptr && outBuf->capacity >= want, 1)) {
        SaveFastTls& tls = t_fast;
        IStreamSlot* sl = tls.lastISlot;
        if (__builtin_expect(tls.lastIStream == self && sl != nullptr &&
                             sl->gen == tls.lastIGen && sl->ownerTid != 0, 1)) {
            if (__builtin_expect(sl->buf.TryReadFast(outBuf->ptr, want), 1)) {
                outBuf->size = want;
                return;
            }
        }
    }
    ReadSliceSlow(self, req, outBuf, want);
}

static void __fastcall Detour_ZlibIReadRaw(ZlibStreamObj* self, const ReadRequest* req,
                                           void* dst, uint64_t dstCap) {
    // IStream::ReadRaw is shared across 3 IStream vtables; filter to ZlibIStream via vtable pointer.
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) || !g_cfgReadAhead ||
                         !self || static_cast<const void*>(self->vtable) != g_zlibIStreamVtable ||
                         !req || !dst || req->size > dstCap, 0)) {
        g_origIReadRaw(self, req, dst, dstCap);
        return;
    }
    const size_t want = static_cast<size_t>(req->size);
    SaveFastTls& tls = t_fast;
    IStreamSlot* sl = tls.lastISlot;
    if (__builtin_expect(tls.lastIStream == self && sl != nullptr &&
                         sl->gen == tls.lastIGen && sl->ownerTid != 0, 1)) {
        if (__builtin_expect(sl->buf.TryReadFast(static_cast<uint8_t*>(dst), want), 1)) {
            return;
        }
    }
    (void)BufferedReadSlow(self, static_cast<uint8_t*>(dst), want);
}

// ==================== DoGameStateSaveRequest timing wrapper ====================

static void __fastcall Detour_DoGameStateSaveRequest() {
    if (!g_active.load(std::memory_order_relaxed)) {
        g_origDoSave();
        return;
    }
    const int prevIn = t_inSaveReq;
    if (prevIn == 0) {
        t_saveAppWrites = 0;
        t_saveFlushes = 0;
        t_saveUncompBytes = 0;
        t_saveCompBytes = 0;
        t_saveDeflateTicks = 0;
    }
    t_inSaveReq = prevIn + 1;

    const int64_t t0 = Clock::Now();
    g_origDoSave();
    const int64_t elapsed = Clock::Now() - t0;

    t_inSaveReq = prevIn;
    if (prevIn == 0) {
        const LONG64 n = InterlockedIncrement64(&g_totalSaves);
        InterlockedAdd64(&g_totalSaveTicks, elapsed);
        if (g_log) {
            g_log->ModuleFileLine(
                kMod,
                "save #%lld: total=%.1f ms (deflate=%.1f ms, %llu writes -> %llu flushes, %.2f MiB -> %.2f MiB, %s)",
                static_cast<long long>(n),
                Clock::ToMs(elapsed),
                Clock::ToMs(t_saveDeflateTicks),
                static_cast<unsigned long long>(t_saveAppWrites),
                static_cast<unsigned long long>(t_saveFlushes),
                static_cast<double>(t_saveUncompBytes) / 1048576.0,
                static_cast<double>(t_saveCompBytes) / 1048576.0,
                UseFastDeflate() ? "fastDeflate" : "zlib");
        }
    }
}

// ==================== Module registration ====================

class SaveFastModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "ZlibOStream write coalescing + fast deflate level + ZlibIStream zero-over-read buffer";
    }
    ModuleDomain Domain() const override { return ModuleDomain::Global; }
    int Priority() const override { return 45; }

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgEnable = cfg.GetBool(kMod, "Enable", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }

        g_cfgCompLevel = cfg.GetInt(kMod, "CompressionLevel", 1, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        if (g_cfgCompLevel < -1 || g_cfgCompLevel > 9) {
            log.ModuleSay(kMod, "CompressionLevel=%d out of range [-1..9], clamping to 1", g_cfgCompLevel);
            g_cfgCompLevel = 1;
        }

        g_cfgFastDeflate = cfg.GetBool(kMod, "FastDeflate", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }

        g_cfgWriteBuffer = cfg.GetBool(kMod, "WriteBuffer", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }

        int wKiB = cfg.GetInt(kMod, "WriteBufferKiB", 64, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        wKiB = std::max(static_cast<int>(kMinBufKiB), std::min(static_cast<int>(kMaxBufKiB), wKiB));
        g_cfgWriteBufBytes = static_cast<size_t>(wKiB) * 1024;

        g_cfgReadAhead = cfg.GetBool(kMod, "ReadAhead", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }

        int rKiB = cfg.GetInt(kMod, "ReadAheadKiB", 64, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        rKiB = std::max(static_cast<int>(kMinBufKiB), std::min(static_cast<int>(kMaxBufKiB), rKiB));
        g_cfgReadBufBytes = static_cast<size_t>(rKiB) * 1024;
    }

    bool IsEnabled() const override { return g_cfgEnable; }

    bool VerifyTargets(const ModuleContext& ctx, std::string& failReason) override {
        tg_ = ctx.image.isDx12 ? &kTargetsDX12 : ctx.image.isDx11 ? &kTargetsDX11 : nullptr;
        if (!tg_) {
            failReason = "unknown executable";
            return false;
        }
        if (!VerifyRanges(ctx.image, tg_->r, kRangeCount, &failReason)) {
            return false;
        }
        // Cross-check ZlibIStream vtable pointers against verified ReadSlice / ReadRaw / DelDtor RVAs.
        const void* const* vt = reinterpret_cast<const void* const*>(
            ctx.image.Ptr(tg_->zlibIStreamVtableRva, 8 * sizeof(void*)));
        if (!vt ||
            vt[0] != ctx.image.Ptr(tg_->r[kR_ZlibIStreamDelDtor].rva, 1) ||
            vt[5] != ctx.image.Ptr(tg_->r[kR_ZlibIStreamReadSlice].rva, 1) ||
            vt[6] != ctx.image.Ptr(tg_->r[kR_ZlibIStreamReadRaw].rva, 1)) {
            failReason = "ZlibIStream vtable mismatch";
            return false;
        }
        return true;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        g_zlibIStreamVtable = ctx.image.Ptr(tg_->zlibIStreamVtableRva, 8 * sizeof(void*));
        g_fnInflateInit = reinterpret_cast<FnInflateInit>(ctx.image.MutPtr(tg_->r[kR_InflateInit127].rva));
        g_fnInflate = reinterpret_cast<FnInflate>(ctx.image.MutPtr(tg_->r[kR_Inflate127].rva));
        g_fnInflateEnd = reinterpret_cast<FnInflateEnd>(ctx.image.MutPtr(tg_->r[kR_InflateEnd127].rva));
        g_fnMemBufEnsureCap = reinterpret_cast<FnMemBufEnsureCap>(ctx.image.MutPtr(tg_->r[kR_MemBufEnsureCap].rva));

        if (!g_oSlots) g_oSlots = new OStreamSlot[kMaxSlots]();
        if (!g_iSlots) g_iSlots = new IStreamSlot[kMaxSlots]();

        std::string reason;
        auto hook = [&](RangeId id, void* detour, void** orig) -> bool {
            if (!ctx.mux->InstallExclusive(ctx.image.MutPtr(tg_->r[id].rva), detour, orig, kMod, &reason)) {
                detail = std::string(tg_->r[id].name) + " hook failed: " + reason;
                return false;
            }
            return true;
        };

        if (!hook(kR_ZlibOStreamCtor, reinterpret_cast<void*>(&Detour_ZlibOCtor), reinterpret_cast<void**>(&g_origOCtor)) ||
            !hook(kR_ZlibOStreamFlush, reinterpret_cast<void*>(&Detour_ZlibOFlush), reinterpret_cast<void**>(&g_origOFlush)) ||
            !hook(kR_ZlibOStreamWriteSlice, reinterpret_cast<void*>(&Detour_ZlibOWriteSlice), reinterpret_cast<void**>(&g_origOWriteSlice)) ||
            !hook(kR_ZlibOStreamWriteRaw, reinterpret_cast<void*>(&Detour_ZlibOWriteRaw), reinterpret_cast<void**>(&g_origOWriteRaw)) ||
            !hook(kR_DeflateInit127, reinterpret_cast<void*>(&Detour_DeflateInit127), reinterpret_cast<void**>(&g_origDeflateInit)) ||
            !hook(kR_ZlibIStreamCtor, reinterpret_cast<void*>(&Detour_ZlibICtor), reinterpret_cast<void**>(&g_origICtor)) ||
            !hook(kR_ZlibIStreamDtor, reinterpret_cast<void*>(&Detour_ZlibIDtor), reinterpret_cast<void**>(&g_origIDtor)) ||
            !hook(kR_ZlibIStreamDelDtor, reinterpret_cast<void*>(&Detour_ZlibIDelDtor), reinterpret_cast<void**>(&g_origIDelDtor)) ||
            !hook(kR_ZlibIStreamReadSlice, reinterpret_cast<void*>(&Detour_ZlibIReadSlice), reinterpret_cast<void**>(&g_origIReadSlice)) ||
            !hook(kR_ZlibIStreamReadRaw, reinterpret_cast<void*>(&Detour_ZlibIReadRaw), reinterpret_cast<void**>(&g_origIReadRaw)) ||
            !hook(kR_DoGameStateSaveRequest, reinterpret_cast<void*>(&Detour_DoGameStateSaveRequest), reinterpret_cast<void**>(&g_origDoSave))) {
            return ModuleStatus::Yielded;
        }

        g_active.store(true, std::memory_order_release);

        char buf[160];
        snprintf(buf, sizeof buf, "fastDeflate=%s lvl=%d writeBuf=%s(%zuKiB) readAhead=%s(%zuKiB) (%d ranges)",
                 UseFastDeflate() ? "on" : "off",
                 g_cfgCompLevel,
                 g_cfgWriteBuffer ? "on" : "off", g_cfgWriteBufBytes / 1024,
                 g_cfgReadAhead ? "on" : "off", g_cfgReadBufBytes / 1024,
                 kRangeCount);
        detail = buf;
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        g_active.store(false, std::memory_order_release);
        if (g_log && (g_totalSaves > 0 || g_totalOWrites > 0 || g_totalIReads > 0)) {
            g_log->ModuleSay(
                kMod,
                "summary: saves=%lld(%.1fms) write=%lld->%lld(%.2fMiB) read=%lld->%lld(%.2fMiB)",
                static_cast<long long>(g_totalSaves),
                Clock::ToMs(g_totalSaveTicks),
                static_cast<long long>(g_totalOWrites),
                static_cast<long long>(g_totalOFlushes),
                static_cast<double>(g_totalOBytes) / 1048576.0,
                static_cast<long long>(g_totalIReads),
                static_cast<long long>(g_totalIRefills),
                static_cast<double>(g_totalIBytes) / 1048576.0);
        }
    }

    void OnProcessExit() noexcept override {
        g_active.store(false, std::memory_order_release);
    }

private:
    const ExeTargets* tg_ = nullptr;
};

REGISTER_GLOBAL_PERF_MODULE(SaveFastModule);

}  // namespace
}  // namespace civ6perf::savefast
