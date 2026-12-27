// DefFindFastModule - Lock-free O(1) hash lookup for GameCore_XP2
// DefinitionCollectionWithTypeIndex<T>::Find (0x0678d0, 0x1af580, 0x2210a0).
//
// Strictly behavior-preserving (AffectsSavedGames=0):
//   - Only 3 COMDAT-folded Find() implementations exist in GameCore_XP2_FinalRelease.dll,
//     differing only in the definition struct's hash field offset (+0x24, +0x1c, +0x18).
//   - Replaces vanilla's double pointer-chasing binary search (std::equal_range =
//     lower_bound + upper_bound) on post-init immutable DefinitionCollections with an
//     O(1) open-addressed flat hash table, auto-rebuilt if collection storage changes.
//   - Zero hot-path LOCK INC, zero locks, zero heap allocations, zero static destructors.

#ifndef CIV6_PLUGIN_GAMECORE
#define CIV6_PLUGIN_GAMECORE
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "../GameCoreTargets.h"
#include "DefFindFastCore.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

namespace civ6perf::def_find_fast {

namespace {

using namespace civ6perf::gamecore;

static constexpr const char* kMod = "DefFindFast";

static constexpr uintptr_t kRvaHash24 = 0x0678eb;
static constexpr uintptr_t kRvaHash1C = 0x1af59b;
static constexpr uintptr_t kRvaHash18 = 0x2210bb;

static Logger* g_log = nullptr;
static bool g_cfgEnable = true;
static int g_cfgVerify = 0;

static std::atomic<bool> g_active{false};
static std::atomic<int64_t> g_verifyRemaining{0};
static std::atomic<uint64_t> g_verifyMismatches{0};

static void* g_patchAddr[3] = {nullptr, nullptr, nullptr};
static bool  g_patched[3]   = {false, false, false};

// Trivially destructible POD registry (zero atexit destructors).
static DefCollectionRegistry<512, 131072> g_registry{};

inline bool ConsumeVerifyBudget() noexcept {
    int64_t rem = g_verifyRemaining.load(std::memory_order_relaxed);
    if (__builtin_expect(rem <= 0, 1)) return false;
    while (rem > 0) {
        if (g_verifyRemaining.compare_exchange_weak(rem, rem - 1, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

// Tail-called ONLY from the slow hash-lookup branch (+0x1b) AFTER vanilla's native
// 5-instruction `key < idxCount` array-index fast path has already returned with ZERO overhead!
template <size_t HashOff>
static void* __fastcall FastFindHash(const DefCollectionRaw* self, uint32_t key) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed), 0)) {
        return FallbackLowerBound<HashOff>(self, key);
    }

    void* result = nullptr;
    if (__builtin_expect(g_registry.LookupHash<HashOff>(self, key, &result), 1)) {
        if (__builtin_expect(g_verifyRemaining.load(std::memory_order_relaxed) > 0, 0)) {
            if (ConsumeVerifyBudget()) {
                void* actual = FallbackLowerBound<HashOff>(self, key);
                if (actual != result) {
                    g_verifyMismatches.fetch_add(1, std::memory_order_relaxed);
                    return actual;
                }
            }
        }
        return result;
    }

    return FallbackLowerBound<HashOff>(self, key);
}

static bool PatchSlowBranch(ModuleContext& ctx, int idx, uintptr_t rva, void* targetFn) {
    // Patch the 18-byte hash-branch header (+0x1b) with a 12-byte tail-jump:
    //   movabs rax, targetFn  (48 B8 <8B>)
    //   jmp rax               (FF E0)
    //   6x nop                (90 .. 90)
    uint8_t stub[18];
    stub[0] = 0x48;
    stub[1] = 0xB8;
    const uint64_t fnAddr = reinterpret_cast<uint64_t>(targetFn);
    std::memcpy(&stub[2], &fnAddr, 8);
    stub[10] = 0xFF;
    stub[11] = 0xE0;
    std::memset(&stub[12], 0x90, 6);

    void* addr = ctx.image.MutPtr(rva);
    if (ctx.mux->ApplyPatch(addr, stub, sizeof(stub), kMod)) {
        g_patchAddr[idx] = addr;
        g_patched[idx] = true;
        return true;
    }
    return false;
}

class DefFindFastModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "Lock-free O(1) flat hash lookup for DefinitionCollectionWithTypeIndex::Find slow-path (0% index overhead)";
    }
    ModuleDomain Domain() const override { return ModuleDomain::GameCore; }
    int Priority() const override { return 25; }

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgEnable = cfg.GetBool(kMod, "Enable", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_cfgVerify = cfg.GetInt(kMod, "Verify", 0, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        if (g_cfgVerify < 0) g_cfgVerify = 0;
        g_verifyRemaining.store(g_cfgVerify, std::memory_order_relaxed);
    }

    bool IsEnabled() const override { return g_cfgEnable; }

    bool VerifyTargets(const ModuleContext& ctx, std::string& failReason) override {
        if (!ctx.image.isGameCoreXP2) {
            failReason = "not GameCore_XP2";
            return false;
        }
        std::string f;
        bool ok = true;
        ok &= VerifyPrologue(ctx.image, kP_DF_Find24, &f);
        ok &= VerifyPrologue(ctx.image, kP_DF_Find1C, &f);
        ok &= VerifyPrologue(ctx.image, kP_DF_Find18, &f);
        ok &= VerifySite(ctx.image, "DF_Off24Cmp", &f);
        ok &= VerifySite(ctx.image, "DF_Off1CCmp", &f);
        ok &= VerifySite(ctx.image, "DF_Off18Cmp", &f);
        ok &= VerifySite(ctx.image, "DF_Hash24", &f);
        ok &= VerifySite(ctx.image, "DF_Hash1C", &f);
        ok &= VerifySite(ctx.image, "DF_Hash18", &f);
        if (!ok) {
            failReason = "DefFindFast:" + f;
        }
        return ok;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        g_registry.ResetAll();
        g_verifyMismatches.store(0, std::memory_order_relaxed);
        g_active.store(true, std::memory_order_release);

        int patched = 0;
        if (PatchSlowBranch(ctx, 0, kRvaHash24, reinterpret_cast<void*>(&FastFindHash<0x24>))) ++patched;
        if (PatchSlowBranch(ctx, 1, kRvaHash1C, reinterpret_cast<void*>(&FastFindHash<0x1c>))) ++patched;
        if (PatchSlowBranch(ctx, 2, kRvaHash18, reinterpret_cast<void*>(&FastFindHash<0x18>))) ++patched;

        if (patched == 0) {
            g_active.store(false, std::memory_order_release);
            detail = "no slow-path patches applied";
            return ModuleStatus::Yielded;
        }

        char buf[96];
        snprintf(buf, sizeof buf, "active (%d/3 Find hash slow-paths patched, Verify=%d)", patched, g_cfgVerify);
        detail = buf;
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& ctx) override {
        g_active.store(false, std::memory_order_release);
        for (int i = 0; i < 3; ++i) {
            if (g_patched[i] && g_patchAddr[i]) {
                ctx.mux->RevertPatch(g_patchAddr[i]);
                g_patched[i] = false;
                g_patchAddr[i] = nullptr;
            }
        }
        if (!g_log) return;
        const uint32_t used = g_registry.arenaUsed.load(std::memory_order_relaxed);
        const uint64_t mm = g_verifyMismatches.load(std::memory_order_relaxed);
        if (used > 0 || mm > 0) {
            g_log->ModuleSay(kMod, "summary: arenaEntries=%u/%zu verifyMismatches=%llu",
                             used, static_cast<size_t>(131072),
                             static_cast<unsigned long long>(mm));
        }
    }

    void OnProcessExit() noexcept override {
        g_active.store(false, std::memory_order_relaxed);
    }
};

REGISTER_GAMECORE_PERF_MODULE(DefFindFastModule);

}  // namespace
}  // namespace civ6perf::def_find_fast
