// RenderPoolFast - Eliminates mid-frame DX12 & DX11 renderer pool reallocations and
// synchronous Renderer.log disk flushes on the render submission thread.
//
// Root causes verified in live Renderer.log and disassembly of CivilizationVI_DX12.exe & CivilizationVI.exe:
// 1. DX12 Global Transient Upload Pool (0x975ee0 init, 0x975ab0 alloc):
//    Starts with only 1 x 2 MiB chunk (triple-buffered). When gameplay frames exceed 2 MiB,
//    0x975ab0 acquires a global spinlock, logs "Growing transient pool. Pool size needs tuning"
//    to Renderer.log, and allocates a new DX12 upload heap (vkAllocateMemory+vkMapMemory under
//    vkd3d-proton) mid-frame. Pre-allocating N chunks (default 6 = 12 MiB/frame) in 0x975ee0
//    using the engine's own push/create helpers eliminates mid-frame GPU upload heap stalls.
// 2. DX12 & DX11 CommandStream UpdateSubresource Pools (0x954f30/0x955600/0x957380 DX12;
//    0x9611f0/0x9618c0/0x963640 DX11):
//    UpdateSubresource invocation arrays start at 0 or 128 entries and staging buffers grow by
//    1.5x, logging "Growing UpdateSubresource invocations" / "Growing UpdateSubresource memory
//    space on command stream" synchronously to Renderer.log on every cascade step.
//    Pre-sizing on ctor and single-jump pre-growing before vanilla's overflow branch eliminates
//    both realloc cascades and synchronous render-thread log flushes.
//
// Exit safety: ZERO atexit destructors, ZERO background threads, ZERO pthread_mutex.

#ifndef CIV6_PLUGIN_GLOBAL
#define CIV6_PLUGIN_GLOBAL
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "core/Telemetry.h"
#include "RenderPoolCore.h"
#include "RenderPoolTargets.h"

#include <algorithm>
#include <cstdio>
#include <string>

namespace civ6perf::renderpool {

namespace {

typedef void*(__fastcall* FnCmdStreamCtor)(CommandStreamFields* self, const CommandStreamDesc* desc,
                                           uint32_t r8d, void* r9);
typedef uint8_t*(__fastcall* FnUpdateSubMem)(CommandStreamFields* self, uint32_t bytes);
typedef int(__fastcall* FnUpdateSubInv)(CommandStreamFields* self, const void* desc, uint8_t flag);
typedef void*(__fastcall* FnEngineAlloc)(size_t bytes);
typedef void(__fastcall* FnEngineFree)(void* ptr);
typedef void(__fastcall* FnTransientPoolInit)();
typedef void*(__fastcall* FnTransientListPush)(void* list, void* alloc);
typedef uint8_t*(__fastcall* FnTransientGpuCreate)(void* chunk, void* desc, uint32_t chunkSize, uint32_t flag);

static constexpr const char* kMod = "RenderPoolFast";
static constexpr uint32_t kTransientChunkBytes = 0x200000;  // 2 MiB per frame-slice (triple-buffered = 6 MiB)

static Logger* g_log = nullptr;
static bool g_isDx12 = false;
static bool g_isWine = false;

static FnCmdStreamCtor g_origCmdStreamCtor = nullptr;
static FnUpdateSubMem g_origUpdateSubMem = nullptr;
static FnUpdateSubInv g_origUpdateSubInv = nullptr;
static FnEngineAlloc g_fnEngineAlloc = nullptr;
static FnEngineFree g_fnEngineFree = nullptr;

// DX12-only transient pool targets.
static FnTransientPoolInit g_origTransientInit = nullptr;
static FnTransientListPush g_fnChunkPush = nullptr;
static FnTransientListPush g_fnDescPush = nullptr;
static FnTransientGpuCreate g_fnGpuCreate = nullptr;
static void* g_dx12PoolAlloc = nullptr;
static void* g_dx12ChunksList = nullptr;
static void* g_dx12DescsList = nullptr;

// Config.
static bool g_cfgEnable = true;
static int g_cfgTransientChunks = 6;       // 6 x 2 MiB = 12 MiB/frame (36 MiB triple-buffered)
static uint32_t g_cfgMinSubMemBytes = 2048u * 1024u;  // 2 MiB staging buffer
static uint32_t g_cfgMinSubInv = 1024u;    // 1024 invocations (40 KiB)
static volatile LONG g_active = 0;

// Telemetry.
static volatile LONG g_transientPreallocated = 0;
static volatile LONG g_cmdStreamsPresized = 0;
static volatile LONG g_invPreGrows = 0;
static volatile LONG g_memPreGrows = 0;

static void* __fastcall Detour_CmdStreamCtor(CommandStreamFields* self, const CommandStreamDesc* desc,
                                             uint32_t r8d, void* r9) {
    if (!InterlockedCompareExchange(&g_active, 0, 0) || !desc) {
        return g_origCmdStreamCtor(self, desc, r8d, r9);
    }

    CommandStreamDesc copy = *desc;
    const CommandStreamDesc* useDesc = desc;
    bool bumpedMem = false;
    if (g_cfgMinSubMemBytes > 0 && copy.updateSubresourceMem > 0 &&
        copy.updateSubresourceMem < g_cfgMinSubMemBytes) {
        copy.updateSubresourceMem = g_cfgMinSubMemBytes;
        useDesc = &copy;
        bumpedMem = true;
    }

    void* ret = g_origCmdStreamCtor(self, useDesc, r8d, r9);

    bool bumpedInv = false;
    if (ret && self && g_cfgMinSubInv > 0 && self->invCap > 0 && self->invCap < g_cfgMinSubInv) {
        bumpedInv = GrowInvocationArray(self, g_cfgMinSubInv, g_fnEngineAlloc, g_fnEngineFree);
    }

    if (bumpedMem || bumpedInv) {
        InterlockedIncrement(&g_cmdStreamsPresized);
    }
    return ret;
}

static uint8_t* __fastcall Detour_UpdateSubresourceMem(CommandStreamFields* self, uint32_t bytes) {
    if (!InterlockedCompareExchange(&g_active, 0, 0) || !self || g_cfgMinSubMemBytes == 0) {
        return g_origUpdateSubMem(self, bytes);
    }

    const size_t aligned = AlignUp16(bytes);
    const bool fits = (self->memBase != nullptr) &&
                      (self->memCur >= self->memBase) &&
                      (static_cast<size_t>(self->memCur - self->memBase) + aligned <= self->memCap);
    if (!fits) {
        const size_t used = (self->memBase && self->memCur >= self->memBase)
            ? static_cast<size_t>(self->memCur - self->memBase)
            : 0;
        const uint32_t nextCap = ComputeNextMemCap(self->memCap, used + aligned, g_cfgMinSubMemBytes);
        if (nextCap > self->memCap &&
            GrowStagingMemory(self, nextCap, g_fnEngineAlloc, g_fnEngineFree)) {
            const LONG n = InterlockedIncrement(&g_memPreGrows);
            if (g_log && n <= 16) {
                g_log->ModuleFileLine(kMod, "pre-grew UpdateSubresource staging mem to %u KiB (#%ld)",
                                      nextCap / 1024u, n);
            }
        }
    }
    return g_origUpdateSubMem(self, bytes);
}

static int __fastcall Detour_UpdateSubresourceInv(CommandStreamFields* self, const void* desc, uint8_t flag) {
    if (!InterlockedCompareExchange(&g_active, 0, 0) || !self || g_cfgMinSubInv == 0) {
        return g_origUpdateSubInv(self, desc, flag);
    }

    if (self->invCount >= self->invCap) {
        const uint32_t nextCap = ComputeNextInvCap(self->invCap, g_cfgMinSubInv);
        if (nextCap > self->invCap &&
            GrowInvocationArray(self, nextCap, g_fnEngineAlloc, g_fnEngineFree)) {
            const LONG n = InterlockedIncrement(&g_invPreGrows);
            if (g_log && n <= 16) {
                g_log->ModuleFileLine(kMod, "pre-grew UpdateSubresource invocations to %u (#%ld)",
                                      nextCap, n);
            }
        }
    }
    return g_origUpdateSubInv(self, desc, flag);
}

static void __fastcall Detour_TransientPoolInit() {
    g_origTransientInit();
    if (!InterlockedCompareExchange(&g_active, 0, 0) || g_cfgTransientChunks <= 1) {
        return;
    }

    // DX12 transient pool pre-allocation targets vkd3d-proton's vkAllocateMemory+vkMapMemory
    // stalls under Linux/Proton. On native Windows with AMD's DX12 UMD (amdxc64.dll, e.g.
    // Ryzen iGPU / hybrid UMA adapters), upfront 36 MiB upload-heap pre-allocation can crash
    // inside amdxc64.dll — keep vanilla's chunk #0 while preserving CommandStream pre-sizing.
    if (!g_isWine && GetModuleHandleW(L"amdxc64.dll") != nullptr) {
        InterlockedExchange(&g_transientPreallocated, 1);
        if (g_log) {
            g_log->ModuleFileLine(
                kMod, "native Windows amdxc64.dll detected: skipping DX12 transient pool pre-allocation (keeping vanilla 1 chunk)");
        }
        return;
    }

    auto* chunksList = static_cast<TransientListHeader*>(g_dx12ChunksList);
    auto* descsList = static_cast<TransientListHeader*>(g_dx12DescsList);
    if (!chunksList || !descsList || chunksList->totalCount != 1 || descsList->totalCount != 1) {
        if (g_log) {
            g_log->ModuleFileLine(
                kMod, "skipping DX12 transient pool pre-allocation (unexpected list counts: chunks=%u descs=%u)",
                chunksList ? chunksList->totalCount : 0u,
                descsList ? descsList->totalCount : 0u);
        }
        return;
    }

    int added = 0;
    for (int i = 1; i < g_cfgTransientChunks; ++i) {
        void* chunk = g_fnChunkPush(g_dx12ChunksList, g_dx12PoolAlloc);
        if (!chunk) break;
        void* desc = g_fnDescPush(g_dx12DescsList, g_dx12PoolAlloc);
        if (!desc) {
            TransientListRollbackOne(chunksList);
            break;
        }
        uint8_t* ptr = g_fnGpuCreate(chunk, desc, kTransientChunkBytes, 0);
        if (!ptr) {
            TransientListRollbackOne(chunksList);
            TransientListRollbackOne(descsList);
            if (g_log) {
                g_log->ModuleFileLine(
                    kMod, "DX12 transient chunk #%d GPU map returned null; rolled back and stopping at %d chunks",
                    i, 1 + added);
            }
            break;
        }
        *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(chunk) + 0x28) = ptr;
        *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(chunk) + 0x30) = ptr;
        ++added;
    }
    InterlockedExchange(&g_transientPreallocated, 1 + added);
    if (g_log) {
        g_log->ModuleFileLine(
            kMod, "DX12 transient upload pool pre-sized: %d chunks (%d MiB/frame, %d MiB triple-buffered)",
            1 + added, (1 + added) * 2, (1 + added) * 6);
    }
}

class RenderPoolModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "Pre-sizes DX12 transient upload pool & DX11/DX12 UpdateSubresource pools to cut mid-frame stutters";
    }
    ModuleDomain Domain() const override { return ModuleDomain::Global; }
    int Priority() const override { return 55; }

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgEnable = cfg.GetBool(kMod, "Enable", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }

        g_cfgTransientChunks = cfg.GetInt(kMod, "TransientPoolChunks", 6, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_cfgTransientChunks = std::max(1, std::min(32, g_cfgTransientChunks));

        int memKiB = cfg.GetInt(kMod, "UpdateSubresourceMemKiB", 2048, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        memKiB = std::max(0, std::min(65536, memKiB));
        g_cfgMinSubMemBytes = static_cast<uint32_t>(memKiB) * 1024u;

        int invCap = cfg.GetInt(kMod, "UpdateSubresourceInvocations", 1024, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        invCap = std::max(0, std::min(16384, invCap));
        g_cfgMinSubInv = static_cast<uint32_t>(invCap);
    }

    bool IsEnabled() const override { return g_cfgEnable; }

    bool VerifyTargets(const ModuleContext& ctx, std::string& failReason) override {
        g_isDx12 = ctx.image.isDx12;
        if (ctx.image.isDx12) {
            return VerifyRanges(ctx.image, kTargetsDX12.r, kDx12RangeCount, &failReason);
        }
        if (ctx.image.isDx11) {
            return VerifyRanges(ctx.image, kTargetsDX11.r, kCommonRangeCount, &failReason);
        }
        failReason = "unknown executable";
        return false;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        g_isWine = ctx.isWine;
        const RangeRef* r = g_isDx12 ? kTargetsDX12.r : kTargetsDX11.r;

        g_fnEngineAlloc = reinterpret_cast<FnEngineAlloc>(ctx.image.MutPtr(r[kR_EngineAlloc].rva));
        g_fnEngineFree = reinterpret_cast<FnEngineFree>(ctx.image.MutPtr(r[kR_EngineFree].rva));

        std::string reason;
        auto hook = [&](uint32_t rva, const char* name, void* detour, void** orig) -> bool {
            if (!ctx.mux->InstallExclusive(ctx.image.MutPtr(rva), detour, orig, kMod, &reason)) {
                detail = std::string(name) + " hook failed: " + reason;
                return false;
            }
            return true;
        };

        if (!hook(r[kR_CmdStreamCtor].rva, "CmdStream_Ctor",
                  reinterpret_cast<void*>(&Detour_CmdStreamCtor),
                  reinterpret_cast<void**>(&g_origCmdStreamCtor)) ||
            !hook(r[kR_UpdateSubresourceMem].rva, "UpdateSubresourceMem",
                  reinterpret_cast<void*>(&Detour_UpdateSubresourceMem),
                  reinterpret_cast<void**>(&g_origUpdateSubMem)) ||
            !hook(r[kR_UpdateSubresourceInv].rva, "UpdateSubresourceInv",
                  reinterpret_cast<void*>(&Detour_UpdateSubresourceInv),
                  reinterpret_cast<void**>(&g_origUpdateSubInv))) {
            return ModuleStatus::Yielded;
        }

        if (g_isDx12) {
            g_fnChunkPush = reinterpret_cast<FnTransientListPush>(
                ctx.image.MutPtr(kTargetsDX12.r[kR_TransientChunkPush].rva));
            g_fnDescPush = reinterpret_cast<FnTransientListPush>(
                ctx.image.MutPtr(kTargetsDX12.r[kR_TransientDescPush].rva));
            g_fnGpuCreate = reinterpret_cast<FnTransientGpuCreate>(
                ctx.image.MutPtr(kTargetsDX12.r[kR_TransientGpuCreate].rva));
            g_dx12PoolAlloc = ctx.image.MutPtr(kTargetsDX12.gPoolAllocRva);
            g_dx12ChunksList = ctx.image.MutPtr(kTargetsDX12.gChunksListRva);
            g_dx12DescsList = ctx.image.MutPtr(kTargetsDX12.gDescsListRva);

            if (!hook(kTargetsDX12.r[kR_TransientPoolInit].rva, "TransientPool_Init",
                      reinterpret_cast<void*>(&Detour_TransientPoolInit),
                      reinterpret_cast<void**>(&g_origTransientInit))) {
                return ModuleStatus::Yielded;
            }
        }

        InterlockedExchange(&g_active, 1);

        char buf[160];
        if (g_isDx12) {
            snprintf(buf, sizeof buf, "dx12 transient=%dx2MiB subMem=%uKiB subInv=%u (%d ranges)",
                     g_cfgTransientChunks, g_cfgMinSubMemBytes / 1024u, g_cfgMinSubInv, kDx12RangeCount);
        } else {
            snprintf(buf, sizeof buf, "dx11 subMem=%uKiB subInv=%u (%d ranges)",
                     g_cfgMinSubMemBytes / 1024u, g_cfgMinSubInv, kCommonRangeCount);
        }
        detail = buf;
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        InterlockedExchange(&g_active, 0);
        if (g_log && (g_transientPreallocated > 0 || g_cmdStreamsPresized > 0 ||
                      g_invPreGrows > 0 || g_memPreGrows > 0)) {
            g_log->ModuleSay(
                kMod, "summary: transientChunks=%ld cmdStreamsPresized=%ld invPreGrows=%ld memPreGrows=%ld",
                g_transientPreallocated, g_cmdStreamsPresized, g_invPreGrows, g_memPreGrows);
        }
    }

    void OnProcessExit() noexcept override {
        InterlockedExchange(&g_active, 0);
    }
};

REGISTER_GLOBAL_PERF_MODULE(RenderPoolModule);

}  // namespace
}  // namespace civ6perf::renderpool
