// FastIOModule - 256 KiB write-behind buffer strictly scoped to Serialization::FileOStream writes.
// Uses HookMux's shared Platform::File::Close observer chain so future I/O modules can observe
// file close events on the same hooked site without cross-DLL exports or conflicts.

#ifndef CIV6_PLUGIN_GLOBAL
#define CIV6_PLUGIN_GLOBAL
#endif
#include "HookAPI.h"
#include "../../../core/Module.h"
#include "../../../core/Telemetry.h"
#include "FastIOBuffer.h"
#include "FastIOTargets.h"

#include <cstdio>
#include <string>

namespace civ6perf::fastio {

namespace {

struct GameFile {
    HANDLE handle;       // +0x00
    uint32_t mode;       // +0x08 (1=READ, 2=WRITE, 3=READ|WRITE; FileOStream::Open sets 6)
    uint32_t share;      // +0x0c
    uint64_t position;   // +0x10
    uint64_t fileSize;   // +0x18
    uint8_t  extra[0x10];// +0x20
};
static_assert(sizeof(GameFile) == 0x30, "Platform::File layout");

struct DataSlice {
    const void* ptr;     // +0x00
    uint64_t len;        // +0x08
};

typedef uint32_t(__fastcall* FnClose)(GameFile* f);
typedef uint32_t(__fastcall* FnWriteFileAtRaw)(GameFile* f, uint64_t offset, uint64_t length, const void* src, uint64_t* written);
typedef uint32_t(__fastcall* FnWriteFileAtSlice)(GameFile* f, uint64_t offset, const DataSlice* slice);
typedef uint32_t(__fastcall* FnOStreamWriteSlice)(void* stream, const DataSlice* slice);
typedef uint32_t(__fastcall* FnOStreamWriteRaw)(void* stream, const void* src, uint64_t len);

static constexpr const char* kMod = "FastIO";
static constexpr size_t kDefaultBufSize = 256 * 1024;
static constexpr size_t kMinBufSize = 16 * 1024;
static constexpr size_t kMaxBufSize = 1024 * 1024;
static constexpr size_t kMaxSlots = 16;

struct WriteSlot {
    GameFile* file = nullptr;
    HANDLE handle = INVALID_HANDLE_VALUE;
    WriteWindow win;
    int64_t openQpc = 0;
    bool inUse = false;
};

static Logger* g_log = nullptr;
static HookMux* g_mux = nullptr;

static FnClose g_origClose = nullptr;
static FnWriteFileAtRaw g_origWriteRaw = nullptr;
static FnWriteFileAtSlice g_origWriteSlice = nullptr;
static FnOStreamWriteSlice g_origOStreamSlice = nullptr;
static FnOStreamWriteRaw g_origOStreamRaw = nullptr;

static thread_local int t_inOStream = 0;

static bool g_cfgEnable = true;
static size_t g_bufSize = kDefaultBufSize;
static volatile LONG g_fast = 0;
static volatile LONG g_logLines = 0;

static SRWLOCK g_slotLock = SRWLOCK_INIT;
static WriteSlot g_slots[kMaxSlots];
static volatile LONG g_activeSlots = 0;

static volatile LONG64 g_totalFiles = 0;
static volatile LONG64 g_totalAppWrites = 0;
static volatile LONG64 g_totalDiskWrites = 0;
static volatile LONG64 g_totalBytes = 0;
static volatile LONG64 g_totalErrors = 0;

static WriteSlot* FindSlotLocked(GameFile* f) {
    for (size_t i = 0; i < kMaxSlots; ++i) {
        if (g_slots[i].inUse && g_slots[i].file == f) return &g_slots[i];
    }
    return nullptr;
}

static uint32_t FlushSlotLocked(WriteSlot* s, GameFile* f) {
    if (!s || s->win.Used() == 0) return 0;
    const uint64_t savedPos = f->position;
    const uint32_t rc = s->win.Flush([f](uint64_t off, const void* data, size_t len, uint64_t* written) {
        return g_origWriteRaw(f, off, len, data, written);
    });
    if (rc != 0) {
        InterlockedIncrement64(&g_totalErrors);
        return 1;
    }
    f->position = savedPos;
    return 0;
}

static void ReleaseSlotLocked(WriteSlot* s) {
    s->file = nullptr;
    s->handle = INVALID_HANDLE_VALUE;
    s->win.Reset();
    s->openQpc = 0;
    if (s->inUse) {
        s->inUse = false;
        InterlockedDecrement(&g_activeSlots);
    }
}

static WriteSlot* AcquireSlotLocked(GameFile* f) {
    for (size_t i = 0; i < kMaxSlots; ++i) {
        if (!g_slots[i].inUse) {
            WriteSlot& s = g_slots[i];
            if (!s.win.EnsureCapacity(g_bufSize)) return nullptr;
            s.win.Reset();
            s.file = f;
            s.handle = f->handle;
            s.openQpc = Clock::Now();
            s.inUse = true;
            InterlockedIncrement(&g_activeSlots);
            return &s;
        }
    }
    return nullptr;
}

static uint32_t BufferedWrite(GameFile* f, uint64_t offset, uint64_t length, const void* src, uint64_t* outWritten,
                              bool allowCreateSlot, const DataSlice* origSlice) {
    auto callOrig = [&]() -> uint32_t {
        return origSlice ? g_origWriteSlice(f, offset, origSlice)
                         : g_origWriteRaw(f, offset, length, src, outWritten);
    };

    if (!allowCreateSlot && g_activeSlots == 0) return callOrig();

    if (!g_fast || !f || f->handle == INVALID_HANDLE_VALUE || f->handle == nullptr ||
        (f->mode & 3u) != 2u || !src || length == 0 || length > 0x7FFFFFFFull) {
        return callOrig();
    }

    AcquireSRWLockExclusive(&g_slotLock);
    WriteSlot* s = FindSlotLocked(f);

    if (s && s->handle != f->handle) {
        ReleaseSlotLocked(s);
        s = nullptr;
    }

    if (!s) {
        if (!allowCreateSlot || GetFileType(f->handle) != FILE_TYPE_DISK) {
            ReleaseSRWLockExclusive(&g_slotLock);
            return callOrig();
        }
        s = AcquireSlotLocked(f);
        if (!s) {
            ReleaseSRWLockExclusive(&g_slotLock);
            return callOrig();
        }
    }

    if (length >= s->win.Capacity()) {
        if (s->win.Used() > 0) {
            const uint32_t frc = FlushSlotLocked(s, f);
            if (frc != 0) {
                ReleaseSRWLockExclusive(&g_slotLock);
                return frc;
            }
        }
        // Large write bypasses buffer cleanly after flushing pending bytes.
        const uint32_t rc = s->win.Write(
            offset, src, length,
            [f](uint64_t off, const void* data, size_t len, uint64_t* written) {
                return g_origWriteRaw(f, off, len, data, written);
            },
            [&]() -> uint32_t {
                ReleaseSRWLockExclusive(&g_slotLock);
                return callOrig();
            });
        return rc;
    }

    const uint64_t savedPos = f->position;
    const uint32_t rc = s->win.Write(
        offset, src, length,
        [f, savedPos](uint64_t off, const void* data, size_t len, uint64_t* written) {
            const uint32_t r = g_origWriteRaw(f, off, len, data, written);
            if (r == 0) f->position = savedPos;
            return r;
        },
        callOrig);
    if (rc != 0) {
        InterlockedIncrement64(&g_totalErrors);
        ReleaseSRWLockExclusive(&g_slotLock);
        return rc;
    }

    const uint64_t endPos = offset + length;
    f->position = endPos;
    if (endPos > f->fileSize) f->fileSize = endPos;
    if (outWritten) *outWritten = length;

    ReleaseSRWLockExclusive(&g_slotLock);
    return 0;
}

static uint32_t __fastcall Detour_OStreamWriteSlice(void* stream, const DataSlice* slice) {
    uint32_t rc = 0;
    ++t_inOStream;
    __try {
        rc = g_origOStreamSlice(stream, slice);
    } __finally {
        --t_inOStream;
    }
    return rc;
}

static uint32_t __fastcall Detour_OStreamWriteRaw(void* stream, const void* src, uint64_t len) {
    uint32_t rc = 0;
    ++t_inOStream;
    __try {
        rc = g_origOStreamRaw(stream, src, len);
    } __finally {
        --t_inOStream;
    }
    return rc;
}

static uint32_t __fastcall Detour_WriteFileAtRaw(GameFile* f, uint64_t offset, uint64_t length, const void* src, uint64_t* written) {
    return BufferedWrite(f, offset, length, src, written, t_inOStream > 0, nullptr);
}

static uint32_t __fastcall Detour_WriteFileAtSlice(GameFile* f, uint64_t offset, const DataSlice* slice) {
    if (!slice || !g_fast || !f || (f->mode & 3u) != 2u) return g_origWriteSlice(f, offset, slice);
    return BufferedWrite(f, offset, slice->len, slice->ptr, nullptr, t_inOStream > 0, slice);
}

// Shared multiplexer detour for Platform::File::Close.
static uint32_t __fastcall Detour_SharedClose(GameFile* f) {
    const uint32_t preErr = g_mux ? g_mux->DispatchPreClose(f) : 0;
    const uint32_t closeRc = g_origClose(f);
    if (g_mux) g_mux->DispatchPostClose(f, closeRc, preErr);
    return preErr ? preErr : closeRc;
}

// FastIO's PreClose observer registered into HookMux.
static uint32_t FastIO_OnPreClose(void* rawFile, void* /*userCtx*/) {
    auto* f = static_cast<GameFile*>(rawFile);
    if (!f || g_activeSlots == 0) return 0;

    uint32_t flushErr = 0;
    WriteBufferStats st{};
    int64_t elapsedTicks = 0;
    bool hadSlot = false;

    AcquireSRWLockExclusive(&g_slotLock);
    WriteSlot* s = FindSlotLocked(f);
    if (s) {
        hadSlot = true;
        if (s->handle == f->handle && s->win.Used() > 0) {
            flushErr = FlushSlotLocked(s, f);
        }
        st = s->win.Stats();
        elapsedTicks = Clock::Now() - s->openQpc;
        ReleaseSlotLocked(s);
    }
    ReleaseSRWLockExclusive(&g_slotLock);

    if (hadSlot && st.appWrites > 0) {
        InterlockedIncrement64(&g_totalFiles);
        InterlockedAdd64(&g_totalAppWrites, static_cast<LONG64>(st.appWrites));
        InterlockedAdd64(&g_totalDiskWrites, static_cast<LONG64>(st.diskWrites));
        InterlockedAdd64(&g_totalBytes, static_cast<LONG64>(st.bytesWritten));

        if (g_log && (st.appWrites >= 64 || st.bytesWritten >= 65536) && InterlockedIncrement(&g_logLines) <= 500) {
            g_log->ModuleFileLine(
                kMod,
                "write burst: %llu writes -> %llu disk writes (%.1fx coalesce), %.1f KiB in %.2f ms%s",
                static_cast<unsigned long long>(st.appWrites),
                static_cast<unsigned long long>(st.diskWrites),
                st.diskWrites ? static_cast<double>(st.appWrites) / static_cast<double>(st.diskWrites) : 0.0,
                static_cast<double>(st.bytesWritten) / 1024.0,
                Clock::ToMs(elapsedTicks),
                flushErr ? " [FLUSH ERROR]" : "");
        }
    }
    return flushErr;
}

static void FlushAndFreeAllSlots() {
    AcquireSRWLockExclusive(&g_slotLock);
    for (size_t i = 0; i < kMaxSlots; ++i) {
        WriteSlot& s = g_slots[i];
        if (s.inUse && s.file && s.file->handle == s.handle && s.win.Used() > 0 && g_origWriteRaw) {
            FlushSlotLocked(&s, s.file);
        }
        ReleaseSlotLocked(&s);
        s.win.Free();
    }
    ReleaseSRWLockExclusive(&g_slotLock);
}

class FastIOModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "256 KiB write-behind buffer scoped to FileOStream save writes";
    }
    ModuleDomain Domain() const override { return ModuleDomain::Global; }
    int Priority() const override { return 40; }

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgEnable = cfg.GetBool(kMod, "Enable", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        const int bufKiB = cfg.GetInt(kMod, "BufferKiB", 256, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        size_t clamped = static_cast<size_t>(bufKiB > 0 ? bufKiB : 256) * 1024;
        if (clamped < kMinBufSize) clamped = kMinBufSize;
        if (clamped > kMaxBufSize) clamped = kMaxBufSize;
        g_bufSize = clamped;
    }

    bool IsEnabled() const override { return g_cfgEnable; }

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
        g_mux = ctx.mux;

        std::string reason;
        if (!ctx.mux->EnsureSharedHook(
                ctx.image.MutPtr(tg_->r[kR_Close].rva),
                reinterpret_cast<void*>(&Detour_SharedClose),
                reinterpret_cast<void**>(&g_origClose), "Platform::File::Close", &reason)) {
            detail = "yielded Close (" + reason + ")";
            return ModuleStatus::Yielded;
        }

        auto hookExcl = [&](RangeId id, void* detour, void** orig, const char* label) -> bool {
            if (!ctx.mux->InstallExclusive(ctx.image.MutPtr(tg_->r[id].rva), detour, orig, kMod, &reason)) {
                detail = std::string("yielded ") + label + " (" + reason + ")";
                return false;
            }
            return true;
        };

        if (!hookExcl(kR_WriteFileAtRaw, reinterpret_cast<void*>(&Detour_WriteFileAtRaw), reinterpret_cast<void**>(&g_origWriteRaw), "WriteFileAt_raw"))
            return ModuleStatus::Yielded;
        if (!hookExcl(kR_WriteFileAtSlice, reinterpret_cast<void*>(&Detour_WriteFileAtSlice), reinterpret_cast<void**>(&g_origWriteSlice), "WriteFileAt_slice"))
            return ModuleStatus::Yielded;
        if (!hookExcl(kR_OStreamWriteSlice, reinterpret_cast<void*>(&Detour_OStreamWriteSlice), reinterpret_cast<void**>(&g_origOStreamSlice), "FileOStream_Write_slice"))
            return ModuleStatus::Yielded;
        if (!hookExcl(kR_OStreamWriteRaw, reinterpret_cast<void*>(&Detour_OStreamWriteRaw), reinterpret_cast<void**>(&g_origOStreamRaw), "FileOStream_Write_raw"))
            return ModuleStatus::Yielded;

        HookMux::CloseObserver obs{};
        obs.owner = kMod;
        obs.priority = 10;
        obs.preClose = &FastIO_OnPreClose;
        ctx.mux->AddCloseObserver(obs);

        InterlockedExchange(&g_fast, 1);
        char buf[128];
        snprintf(buf, sizeof buf, "FileOStream write-behind active (BufferKiB=%zu, %d ranges)",
                 g_bufSize / 1024, static_cast<int>(kRangeCount));
        detail = buf;
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& ctx) override {
        InterlockedExchange(&g_fast, 0);
        if (ctx.mux) ctx.mux->RemoveCloseObservers(kMod);
        FlushAndFreeAllSlots();
        if (g_log && g_totalFiles > 0) {
            g_log->ModuleSay(kMod, "summary: %lld files, %lld writes -> %lld disk writes, %.2f MiB, %lld errors",
                             static_cast<long long>(g_totalFiles),
                             static_cast<long long>(g_totalAppWrites),
                             static_cast<long long>(g_totalDiskWrites),
                             static_cast<double>(g_totalBytes) / (1024.0 * 1024.0),
                             static_cast<long long>(g_totalErrors));
        }
    }

private:
    const ExeTargets* tg_ = nullptr;
};

REGISTER_GLOBAL_PERF_MODULE(FastIOModule);

}  // namespace
}  // namespace civ6perf::fastio
