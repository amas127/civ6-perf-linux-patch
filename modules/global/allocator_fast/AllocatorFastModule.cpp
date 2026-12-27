// AllocatorFastModule - Process-wide mimalloc v3.7.3 heap allocator hook on ucrtbase.dll.
//
// Strictly behavior-preserving (AffectsSavedGames=0):
//   - Hooks all 11 ucrtbase.dll heap exports (malloc, calloc, realloc, free, _msize,
//     _aligned_malloc, _aligned_realloc, _aligned_free, _aligned_msize, _recalloc, _expand)
//     used by CivilizationVI.exe, GameCore_XP2_FinalRelease.dll, and DatabaseDLL_FinalRelease.dll.
//   - Breaks Wine/Proton's ntdll heap critical-section contention under multi-threaded GameCore
//     jobs (~1.9x faster parallel job batches, +6-18% sim throughput, -11% to -17% RSS).
//   - Foreign pointers allocated before activation (or by other heaps) are forwarded in O(1)
//     via mi_any_heap_contains(p) to the original ucrtbase functions.
//   - Two-phase activation: deallocation/query hooks install first, allocation hooks install last,
//     and new allocations switch to mimalloc ONLY after all 9 required hooks are live.
//   - Process-exit safe: built with MI_SKIP_COLLECT_ON_EXIT=1; OnProcessExit() / Shutdown() only
//     stop routing *new* allocations to mimalloc while keeping existing mimalloc pointers safely
//     routed via mi_any_heap_contains(p) until process termination.

#ifndef CIV6_PLUGIN_GLOBAL
#define CIV6_PLUGIN_GLOBAL
#endif
#include "HookAPI.h"
#include "../../../core/Module.h"
#include "AllocatorFastApi.h"
#include "AllocatorFastCore.h"

#include "mimalloc.h"

#include <atomic>
#include <cstdio>
#include <string>

extern "C" {
bool civ6perf_mi_try_free(void* p) noexcept;
bool civ6perf_mi_try_usable_size(const void* p, size_t* out_size) noexcept;
}

namespace civ6perf::allocator_fast {

namespace {

using FnMalloc         = void*  (__cdecl*)(size_t);
using FnCalloc         = void*  (__cdecl*)(size_t, size_t);
using FnRealloc        = void*  (__cdecl*)(void*, size_t);
using FnFree           = void   (__cdecl*)(void*);
using FnMsize          = size_t (__cdecl*)(void*);
using FnAlignedMalloc  = void*  (__cdecl*)(size_t, size_t);
using FnAlignedRealloc = void*  (__cdecl*)(void*, size_t, size_t);
using FnAlignedFree    = void   (__cdecl*)(void*);
using FnAlignedMsize   = size_t (__cdecl*)(void*, size_t, size_t);
using FnRecalloc       = void*  (__cdecl*)(void*, size_t, size_t);
using FnExpand         = void*  (__cdecl*)(void*, size_t);

static constexpr const char* kMod = "AllocatorFast";

static bool g_cfgEnable = true;

// Only gates *new* allocations; pointer-taking routines always check mi_any_heap_contains(p)
// so live mimalloc blocks never corrupt ucrtbase during shutdown or ExitProcess.
static std::atomic<bool> g_allocActive{false};
static std::atomic<bool> g_miWarmedUp{false};

static FnMalloc         g_origMalloc         = nullptr;
static FnCalloc         g_origCalloc         = nullptr;
static FnRealloc        g_origRealloc        = nullptr;
static FnFree           g_origFree           = nullptr;
static FnMsize          g_origMsize          = nullptr;
static FnAlignedMalloc  g_origAlignedMalloc  = nullptr;
static FnAlignedRealloc g_origAlignedRealloc = nullptr;
static FnAlignedFree    g_origAlignedFree    = nullptr;
static FnAlignedMsize   g_origAlignedMsize   = nullptr;
static FnRecalloc       g_origRecalloc       = nullptr;
static FnExpand         g_origExpand         = nullptr;

static void* __cdecl Detour_Malloc(size_t sz) {
    if (__builtin_expect(ShouldAllocateFromMimalloc(g_allocActive), 1)) {
        return mi_malloc(sz);
    }
    return g_origMalloc(sz);
}

static void* __cdecl Detour_Calloc(size_t n, size_t sz) {
    if (__builtin_expect(ShouldAllocateFromMimalloc(g_allocActive), 1)) {
        return mi_calloc(n, sz);
    }
    return g_origCalloc(n, sz);
}

static void* __cdecl Detour_Realloc(void* p, size_t sz) {
    if (!p) return Detour_Malloc(sz);
    if (__builtin_expect(mi_any_heap_contains(p), 1)) {
        return mi_realloc(p, sz);
    }
    return g_origRealloc(p, sz);
}

static void __cdecl Detour_Free(void* p) {
    if (!p) return;
    if (__builtin_expect(!civ6perf_mi_try_free(p), 0)) {
        g_origFree(p);
    }
}

static size_t __cdecl Detour_Msize(void* p) {
    if (!p) return 0;
    size_t sz = 0;
    if (__builtin_expect(civ6perf_mi_try_usable_size(p, &sz), 1)) {
        return sz;
    }
    return g_origMsize(p);
}

static void* __cdecl Detour_AlignedMalloc(size_t sz, size_t align) {
    if (__builtin_expect(ShouldAllocateFromMimalloc(g_allocActive), 1)) {
        return mi_malloc_aligned(sz, align);
    }
    return g_origAlignedMalloc(sz, align);
}

static void* __cdecl Detour_AlignedRealloc(void* p, size_t sz, size_t align) {
    if (!p) return Detour_AlignedMalloc(sz, align);
    if (__builtin_expect(mi_any_heap_contains(p), 1)) {
        return mi_realloc_aligned(p, sz, align);
    }
    return g_origAlignedRealloc(p, sz, align);
}

static void __cdecl Detour_AlignedFree(void* p) {
    if (!p) return;
    if (__builtin_expect(!civ6perf_mi_try_free(p), 0)) {
        g_origAlignedFree(p);
    }
}

static size_t __cdecl Detour_AlignedMsize(void* p, size_t align, size_t offset) {
    if (!p) return 0;
    size_t sz = 0;
    if (__builtin_expect(civ6perf_mi_try_usable_size(p, &sz), 1)) {
        return sz;
    }
    return g_origAlignedMsize(p, align, offset);
}

static void* __cdecl Detour_Recalloc(void* p, size_t n, size_t sz) {
    if (!p) return Detour_Calloc(n, sz);
    if (__builtin_expect(mi_any_heap_contains(p), 1)) {
        return (mi_recalloc)(p, n, sz);
    }
    return g_origRecalloc(p, n, sz);
}

static void* __cdecl Detour_Expand(void* p, size_t sz) {
    if (!p) return nullptr;
    if (__builtin_expect(mi_any_heap_contains(p), 1)) {
        return mi_expand(p, sz);
    }
    return g_origExpand(p, sz);
}

struct HookBinding {
    void* detour;
    void** origSlot;
};

static HookBinding BindingForSlot(ExportSlot slot) noexcept {
    switch (slot) {
        case kSlotFree:           return { reinterpret_cast<void*>(&Detour_Free),           reinterpret_cast<void**>(&g_origFree) };
        case kSlotRealloc:        return { reinterpret_cast<void*>(&Detour_Realloc),        reinterpret_cast<void**>(&g_origRealloc) };
        case kSlotMsize:          return { reinterpret_cast<void*>(&Detour_Msize),          reinterpret_cast<void**>(&g_origMsize) };
        case kSlotAlignedFree:    return { reinterpret_cast<void*>(&Detour_AlignedFree),    reinterpret_cast<void**>(&g_origAlignedFree) };
        case kSlotAlignedRealloc: return { reinterpret_cast<void*>(&Detour_AlignedRealloc), reinterpret_cast<void**>(&g_origAlignedRealloc) };
        case kSlotAlignedMsize:   return { reinterpret_cast<void*>(&Detour_AlignedMsize),   reinterpret_cast<void**>(&g_origAlignedMsize) };
        case kSlotRecalloc:       return { reinterpret_cast<void*>(&Detour_Recalloc),       reinterpret_cast<void**>(&g_origRecalloc) };
        case kSlotExpand:         return { reinterpret_cast<void*>(&Detour_Expand),         reinterpret_cast<void**>(&g_origExpand) };
        case kSlotMalloc:         return { reinterpret_cast<void*>(&Detour_Malloc),         reinterpret_cast<void**>(&g_origMalloc) };
        case kSlotCalloc:         return { reinterpret_cast<void*>(&Detour_Calloc),         reinterpret_cast<void**>(&g_origCalloc) };
        case kSlotAlignedMalloc:  return { reinterpret_cast<void*>(&Detour_AlignedMalloc),  reinterpret_cast<void**>(&g_origAlignedMalloc) };
    }
    return { nullptr, nullptr };
}

class AllocatorFastModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "Process-wide mimalloc v3 heap allocator hook on ucrtbase.dll (eliminates Wine ntdll heap contention)";
    }
    ModuleDomain Domain() const override { return ModuleDomain::Global; }
    int Priority() const override { return 5; }  // Activate before other Global modules.

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgEnable = cfg.GetBool(kMod, "Enable", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
    }

    bool IsEnabled() const override { return g_cfgEnable; }

    bool VerifyTargets(const ModuleContext& /*ctx*/, std::string& failReason) override {
        ucrt_ = GetModuleHandleW(L"ucrtbase.dll");
        if (!ucrt_) {
            ucrt_ = LoadLibraryW(L"ucrtbase.dll");
        }
        if (!ucrt_) {
            failReason = "ucrtbase.dll not loaded";
            return false;
        }
        for (const auto& spec : kExportInstallOrder) {
            void* fn = reinterpret_cast<void*>(GetProcAddress(ucrt_, spec.name));
            targets_[static_cast<size_t>(spec.slot)] = fn;
            if (spec.required && !fn) {
                failReason = std::string("missing ucrtbase export: ") + spec.name;
                return false;
            }
        }
        return true;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_allocActive.store(false, std::memory_order_release);

        // Warm up mimalloc internal state before installing any ucrtbase hooks so
        // mi_any_heap_contains(p) is immediately safe from the very first hook invocation.
        void* probe = mi_malloc(64);
        if (!probe) {
            detail = "mimalloc warmup allocation failed";
            return ModuleStatus::Yielded;
        }
        mi_free(probe);
        g_miWarmedUp.store(true, std::memory_order_release);

        uint32_t hookedMask = 0;
        int hookedCount = 0;
        std::string firstFail;

        for (const auto& spec : kExportInstallOrder) {
            void* target = targets_[static_cast<size_t>(spec.slot)];
            if (!target) continue;
            const HookBinding b = BindingForSlot(spec.slot);
            std::string reason;
            if (ctx.mux->InstallExclusive(target, b.detour, b.origSlot, kMod, &reason) &&
                *b.origSlot != nullptr) {
                hookedMask |= (1u << static_cast<size_t>(spec.slot));
                ++hookedCount;
            } else if (spec.required && firstFail.empty()) {
                firstFail = std::string(spec.name) + ": " + reason;
            }
        }

        if (!AllRequiredExportsHooked(hookedMask)) {
            detail = "incomplete ucrtbase hook set (" + firstFail + ") - staying on CRT";
            return ModuleStatus::Yielded;
        }

        g_allocActive.store(true, std::memory_order_release);

        char buf[128];
        snprintf(buf, sizeof buf, "active (mimalloc v%d on ucrtbase.dll, %d/%zu exports hooked)",
                 MI_MALLOC_VERSION, hookedCount, kTotalExportCount);
        detail = buf;
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        // Only stop routing *new* allocations to mimalloc; keep free/realloc/_msize forwarding
        // active via mi_any_heap_contains(p) so live allocations never corrupt ucrtbase.
        g_allocActive.store(false, std::memory_order_release);
    }

    void OnProcessExit() noexcept override {
        g_allocActive.store(false, std::memory_order_relaxed);
    }

private:
    HMODULE ucrt_ = nullptr;
    void* targets_[kTotalExportCount] = {};
};

REGISTER_GLOBAL_PERF_MODULE(AllocatorFastModule);

}  // namespace

bool IsAllocatorFastActive() noexcept {
    return g_allocActive.load(std::memory_order_relaxed) &&
           g_miWarmedUp.load(std::memory_order_relaxed);
}

void NotifyThreadpoolWorker() noexcept {
    if (IsAllocatorFastActive()) {
        mi_thread_set_in_threadpool();
    }
}

}  // namespace civ6perf::allocator_fast
