// SyncTrackedModule - Lock-free O(1) dirty-field cache for GameCore_XP2 SyncObject
// TrackedField::Edit and TrackedField<T>::Set (6,198 call sites across BehaviorTree,
// AI::Control::Manager::DoTurnActivate / DoTurn, Homeland, Tactical, Diplomacy, Military,
// CityBuild, Units, and Cities).
//
// Strictly behavior-preserving (AffectsSavedGames=0):
//   - Leaves SyncObject::dirtyFields_ (std::set<TrackedField*> at owner + 0x38) 100%
//     identical to vanilla at every point in time.
//   - Only bypasses the redundant O(log N) heap-node RB-tree traversal when `(owner, field)`
//     is provably already present in `owner->dirtyFields_`.
//   - Invalidates `owner`'s version bucket in O(1) on SyncObject::~SyncObject (0x995830),
//     plus checks `owner->_Myhead` (+0x38) and `owner->_Mysize` (+0x40) >= minSize.
//   - Zero .tls section (uses Win32 explicit TlsAlloc/TlsFree + static 32-slot POD pool),
//     zero atexit destructors, zero background threads, zero locks.

#ifndef CIV6_PLUGIN_GAMECORE
#define CIV6_PLUGIN_GAMECORE
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "../GameCoreTargets.h"
#include "SyncTrackedCore.h"

#include <windows.h>
#include <atomic>
#include <cstdio>
#include <string>

namespace civ6perf::sync_tracked {

namespace {

using namespace civ6perf::gamecore;

typedef void*(__fastcall* FnTrackedEdit)(void* field);
typedef void(__fastcall* FnTrackedSetInt)(void* field, const uint32_t* valPtr);
typedef void(__fastcall* FnTrackedSetBool)(void* field, const uint8_t* valPtr);
typedef void(__fastcall* FnSyncObjectDtor)(void* owner);
typedef void(__fastcall* FnDirtySetClear)(void* setPtr);
typedef void*(__fastcall* FnDirtySetErase)(void* setPtr, void* retIter, void* first, void* last);

static constexpr const char* kMod = "SyncTrackedFast";
static constexpr size_t kOffFieldOwner  = 0x08;
static constexpr size_t kOffFieldValue  = 0x10;
static constexpr size_t kOffOwnerHead   = 0x38;
static constexpr size_t kOffOwnerSize   = 0x40;

static Logger* g_log = nullptr;
static bool g_cfgEnable = true;
static int g_cfgVerify = 0;

static DWORD g_tlsIndex = TLS_OUT_OF_INDEXES;
static bool  g_useFastTebTls = false;
static std::atomic<bool> g_active{false};
static std::atomic<int64_t> g_verifyRemaining{0};

static FnTrackedEdit    g_origTrackedEdit = nullptr;
static FnTrackedSetInt  g_origTrackedSetInt = nullptr;
static FnTrackedSetInt  g_origTrackedSetInt2 = nullptr;
static FnTrackedSetBool g_origTrackedSetBool = nullptr;
static FnSyncObjectDtor g_origSyncObjectDtor = nullptr;
static FnDirtySetClear  g_origDirtySetClear = nullptr;
static FnDirtySetErase  g_origDirtySetErase = nullptr;

// Trivially destructible globals (zero atexit destructors).
static OwnerVersionTable g_versions{};
static DirtyCachePool<32> g_pool{};
static SyncTrackedStats g_stats{};

static inline void* ReadWin64TebTlsSlot(DWORD idx) noexcept {
    void* val = nullptr;
    const uintptr_t off = 0x1480u + static_cast<uintptr_t>(idx) * 8u;
    __asm__ __volatile__("movq %%gs:(%1), %0" : "=r"(val) : "r"(off));
    return val;
}

static bool VerifyFastTebTls(DWORD idx) noexcept {
    if (idx >= 64) return false;
    void* saved = TlsGetValue(idx);
    void* sentinel = reinterpret_cast<void*>(static_cast<uintptr_t>(0x5A5A5A5A12345678ULL));
    TlsSetValue(idx, sentinel);
    const bool ok = (ReadWin64TebTlsSlot(idx) == sentinel);
    TlsSetValue(idx, saved);
    return ok;
}

inline TrackedDirtyCache* GetThreadCache() noexcept {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed), 0)) return nullptr;
    const DWORD idx = g_tlsIndex;
    if (__builtin_expect(idx == TLS_OUT_OF_INDEXES, 0)) return nullptr;
    auto* cache = static_cast<TrackedDirtyCache*>(
        g_useFastTebTls ? ReadWin64TebTlsSlot(idx) : TlsGetValue(idx));
    if (__builtin_expect(cache != nullptr, 1)) return cache;
    cache = g_pool.ClaimThreadSlot();
    if (!cache) {
        g_stats.poolExhausted.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    TlsSetValue(idx, cache);
    return cache;
}

inline bool ConsumeVerifyBudget() noexcept {
    int64_t rem = g_verifyRemaining.load(std::memory_order_relaxed);
    while (rem > 0) {
        if (g_verifyRemaining.compare_exchange_weak(rem, rem - 1, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

inline bool CheckHitAndOptionalVerify(TrackedDirtyCache* cache, void* field, void* owner,
                                      uint64_t& outHead, uint64_t& outSize, uint32_t& outVer) noexcept {
    const uint64_t ownerAddr = reinterpret_cast<uint64_t>(owner);
    const uint64_t fieldAddr = reinterpret_cast<uint64_t>(field);
    outVer = g_versions.Version(ownerAddr);
    const auto* ob = static_cast<const uint8_t*>(owner);
    outHead = *reinterpret_cast<const uint64_t*>(ob + kOffOwnerHead);
    outSize = *reinterpret_cast<const uint64_t*>(ob + kOffOwnerSize);

    if (!cache->Lookup(fieldAddr, ownerAddr, outHead, outSize, outVer)) {
        return false;
    }

    // O(1) exact defense-in-depth check when only 1 field is dirty: catches any unannounced
    // clear() + reinsert of a different field even if cleared outside our hooks.
    if (outSize == 1 &&
        __builtin_expect(!RbTreeSingletonMatches(reinterpret_cast<const void*>(outHead), fieldAddr), 0)) {
        cache->Evict(fieldAddr, ownerAddr);
        return false;
    }

    if (__builtin_expect(g_verifyRemaining.load(std::memory_order_relaxed) > 0, 0)) {
        if (ConsumeVerifyBudget()) {
            g_stats.verifyChecked.fetch_add(1, std::memory_order_relaxed);
            if (!RbTreeContains(reinterpret_cast<const void*>(outHead), fieldAddr)) {
                g_stats.verifyMismatches.fetch_add(1, std::memory_order_relaxed);
                cache->Evict(fieldAddr, ownerAddr);
                return false;  // Fall through to vanilla insert on mismatch.
            }
        }
    }
    return true;
}

inline void RecordAfterVanilla(TrackedDirtyCache* cache, void* field, void* owner, uint32_t prevVer) noexcept {
    const uint64_t ownerAddr = reinterpret_cast<uint64_t>(owner);
    const uint32_t curVer = g_versions.Version(ownerAddr);
    if (curVer != prevVer) return;
    const auto* ob = static_cast<const uint8_t*>(owner);
    const uint64_t head = *reinterpret_cast<const uint64_t*>(ob + kOffOwnerHead);
    const uint64_t size = *reinterpret_cast<const uint64_t*>(ob + kOffOwnerSize);
    cache->Insert(reinterpret_cast<uint64_t>(field), ownerAddr, head, size, curVer);
}

// ==================== Detours ====================

static void* __fastcall Detour_TrackedFieldEdit(void* field) {
    auto* fb = static_cast<uint8_t*>(field);
    void* owner = *reinterpret_cast<void* const*>(fb + kOffFieldOwner);
    if (__builtin_expect(!owner, 0)) {
        return fb + kOffFieldValue;
    }

    TrackedDirtyCache* cache = GetThreadCache();
    if (__builtin_expect(!cache, 0)) {
        return g_origTrackedEdit(field);
    }

    uint64_t head = 0, size = 0;
    uint32_t ver = 0;
    if (__builtin_expect(CheckHitAndOptionalVerify(cache, field, owner, head, size, ver), 1)) {
        ++cache->editHits;
        return fb + kOffFieldValue;
    }

    ++cache->editMisses;
    void* ret = g_origTrackedEdit(field);
    RecordAfterVanilla(cache, field, owner, ver);
    return ret;
}

static void __fastcall Detour_TrackedSetInt(void* field, const uint32_t* valPtr) {
    auto* fb = static_cast<uint8_t*>(field);
    void* owner = *reinterpret_cast<void* const*>(fb + kOffFieldOwner);
    if (__builtin_expect(!owner, 0)) {
        *reinterpret_cast<uint32_t*>(fb + kOffFieldValue) = *valPtr;
        return;
    }

    TrackedDirtyCache* cache = GetThreadCache();
    if (__builtin_expect(!cache, 0)) {
        g_origTrackedSetInt(field, valPtr);
        return;
    }

    uint64_t head = 0, size = 0;
    uint32_t ver = 0;
    if (__builtin_expect(CheckHitAndOptionalVerify(cache, field, owner, head, size, ver), 1)) {
        ++cache->setIntHits;
        *reinterpret_cast<uint32_t*>(fb + kOffFieldValue) = *valPtr;
        return;
    }

    ++cache->setIntMisses;
    g_origTrackedSetInt(field, valPtr);
    RecordAfterVanilla(cache, field, owner, ver);
}

static void __fastcall Detour_TrackedSetInt2(void* field, const uint32_t* valPtr) {
    auto* fb = static_cast<uint8_t*>(field);
    // Exact self-assignment guard verified at 0x2c9a74 (cmp rdi, rdx; je ret).
    if (__builtin_expect(reinterpret_cast<const uint8_t*>(valPtr) == fb + kOffFieldValue, 0)) {
        return;
    }
    void* owner = *reinterpret_cast<void* const*>(fb + kOffFieldOwner);
    if (__builtin_expect(!owner, 0)) {
        *reinterpret_cast<uint32_t*>(fb + kOffFieldValue) = *valPtr;
        return;
    }

    TrackedDirtyCache* cache = GetThreadCache();
    if (__builtin_expect(!cache, 0)) {
        g_origTrackedSetInt2(field, valPtr);
        return;
    }

    uint64_t head = 0, size = 0;
    uint32_t ver = 0;
    if (__builtin_expect(CheckHitAndOptionalVerify(cache, field, owner, head, size, ver), 1)) {
        ++cache->setInt2Hits;
        *reinterpret_cast<uint32_t*>(fb + kOffFieldValue) = *valPtr;
        return;
    }

    ++cache->setInt2Misses;
    g_origTrackedSetInt2(field, valPtr);
    RecordAfterVanilla(cache, field, owner, ver);
}

static void __fastcall Detour_TrackedSetBool(void* field, const uint8_t* valPtr) {
    auto* fb = static_cast<uint8_t*>(field);
    void* owner = *reinterpret_cast<void* const*>(fb + kOffFieldOwner);
    if (__builtin_expect(!owner, 0)) {
        fb[kOffFieldValue] = *valPtr;
        return;
    }

    TrackedDirtyCache* cache = GetThreadCache();
    if (__builtin_expect(!cache, 0)) {
        g_origTrackedSetBool(field, valPtr);
        return;
    }

    uint64_t head = 0, size = 0;
    uint32_t ver = 0;
    if (__builtin_expect(CheckHitAndOptionalVerify(cache, field, owner, head, size, ver), 1)) {
        ++cache->setBoolHits;
        fb[kOffFieldValue] = *valPtr;
        return;
    }

    ++cache->setBoolMisses;
    g_origTrackedSetBool(field, valPtr);
    RecordAfterVanilla(cache, field, owner, ver);
}

static void __fastcall Detour_SyncObjectDtor(void* owner) {
    const uint64_t addr = reinterpret_cast<uint64_t>(owner);
    g_versions.OnOwnerDestroyed(addr);
    g_origSyncObjectDtor(owner);
    g_versions.OnOwnerDestroyed(addr);
}

static void __fastcall Detour_DirtySetClear(void* setPtr) {
    const uint64_t ownerAddr = reinterpret_cast<uint64_t>(setPtr) - kOffOwnerHead;
    g_versions.OnOwnerCleared(ownerAddr);
    g_origDirtySetClear(setPtr);
    g_versions.OnOwnerCleared(ownerAddr);
}

static void* __fastcall Detour_DirtySetErase(void* setPtr, void* retIter, void* first, void* last) {
    const uint64_t ownerAddr = reinterpret_cast<uint64_t>(setPtr) - kOffOwnerHead;
    g_versions.OnOwnerCleared(ownerAddr);
    void* ret = g_origDirtySetErase(setPtr, retIter, first, last);
    g_versions.OnOwnerCleared(ownerAddr);
    return ret;
}

// ==================== Module Registration ====================

class SyncTrackedModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "Lock-free O(1) dirty-field cache for SyncObject TrackedField::Edit/Set (6,198 sites)";
    }
    ModuleDomain Domain() const override { return ModuleDomain::GameCore; }
    int Priority() const override { return 48; }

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
        if (!ctx.image.isGameCoreXP2) {
            failReason = "not GameCore_XP2";
            return false;
        }
        std::string failed;
        const PrologueId pids[] = {
            kP_ST_TrackedEdit,
            kP_ST_TrackedSetInt,
            kP_ST_TrackedSetInt2,
            kP_ST_TrackedSetBool,
            kP_ST_SyncObjectDtor,
            kP_ST_DirtySetClear,
            kP_ST_DirtySetErase,
        };
        for (PrologueId pid : pids) {
            VerifyPrologue(ctx.image, pid, &failed);
        }
        if (!failed.empty()) {
            failReason = "prologue mismatch: " + failed;
            return false;
        }
        return true;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        g_versions.Reset();
        g_pool.ResetAll();
        g_stats.Reset();
        g_verifyRemaining.store(g_cfgVerify, std::memory_order_relaxed);

        g_tlsIndex = TlsAlloc();
        if (g_tlsIndex == TLS_OUT_OF_INDEXES) {
            detail = "TlsAlloc failed";
            return ModuleStatus::HookFailed;
        }

        std::string reason;
        auto hook = [&](PrologueId pid, void* detour, void** orig) -> bool {
            if (!ctx.mux->InstallExclusive(ctx.image.MutPtr(kPrologues[pid].rva),
                                           detour, orig, kMod, &reason)) {
                detail = std::string(kPrologues[pid].id) + " hook failed: " + reason;
                return false;
            }
            return true;
        };

        if (!hook(kP_ST_SyncObjectDtor, reinterpret_cast<void*>(&Detour_SyncObjectDtor),
                  reinterpret_cast<void**>(&g_origSyncObjectDtor)) ||
            !hook(kP_ST_DirtySetClear, reinterpret_cast<void*>(&Detour_DirtySetClear),
                  reinterpret_cast<void**>(&g_origDirtySetClear)) ||
            !hook(kP_ST_DirtySetErase, reinterpret_cast<void*>(&Detour_DirtySetErase),
                  reinterpret_cast<void**>(&g_origDirtySetErase)) ||
            !hook(kP_ST_TrackedEdit, reinterpret_cast<void*>(&Detour_TrackedFieldEdit),
                  reinterpret_cast<void**>(&g_origTrackedEdit)) ||
            !hook(kP_ST_TrackedSetInt, reinterpret_cast<void*>(&Detour_TrackedSetInt),
                  reinterpret_cast<void**>(&g_origTrackedSetInt)) ||
            !hook(kP_ST_TrackedSetInt2, reinterpret_cast<void*>(&Detour_TrackedSetInt2),
                  reinterpret_cast<void**>(&g_origTrackedSetInt2)) ||
            !hook(kP_ST_TrackedSetBool, reinterpret_cast<void*>(&Detour_TrackedSetBool),
                  reinterpret_cast<void**>(&g_origTrackedSetBool))) {
            TlsFree(g_tlsIndex);
            g_tlsIndex = TLS_OUT_OF_INDEXES;
            return ModuleStatus::Yielded;
        }

        g_useFastTebTls = VerifyFastTebTls(g_tlsIndex);
        g_active.store(true, std::memory_order_release);

        char buf[128];
        snprintf(buf, sizeof buf, "active (4 TrackedField hooks + Dtor/Clear/Erase, Verify=%d)", g_cfgVerify);
        detail = buf;
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        g_active.store(false, std::memory_order_release);
        if (g_tlsIndex != TLS_OUT_OF_INDEXES) {
            TlsFree(g_tlsIndex);
            g_tlsIndex = TLS_OUT_OF_INDEXES;
        }
        if (!g_log) return;

        uint64_t eH = g_stats.editHits.load(std::memory_order_relaxed);
        uint64_t eM = g_stats.editMisses.load(std::memory_order_relaxed);
        uint64_t iH = g_stats.setIntHits.load(std::memory_order_relaxed);
        uint64_t iM = g_stats.setIntMisses.load(std::memory_order_relaxed);
        uint64_t i2H = g_stats.setInt2Hits.load(std::memory_order_relaxed);
        uint64_t i2M = g_stats.setInt2Misses.load(std::memory_order_relaxed);
        uint64_t bH = g_stats.setBoolHits.load(std::memory_order_relaxed);
        uint64_t bM = g_stats.setBoolMisses.load(std::memory_order_relaxed);
        const size_t nThreads = g_pool.ClaimedCount();
        for (size_t i = 0; i < nThreads; ++i) {
            const auto& sl = g_pool.Slot(i);
            eH += sl.editHits;     eM += sl.editMisses;
            iH += sl.setIntHits;   iM += sl.setIntMisses;
            i2H += sl.setInt2Hits; i2M += sl.setInt2Misses;
            bH += sl.setBoolHits;  bM += sl.setBoolMisses;
        }
        const uint64_t totH = eH + iH + i2H + bH;
        const uint64_t totM = eM + iM + i2M + bM;
        if (totH + totM > 0) {
            const double pct = 100.0 * static_cast<double>(totH) / static_cast<double>(totH + totM);
            g_log->ModuleFileLine(
                kMod,
                "summary: hits=%llu misses=%llu (%.1f%% hit, RB-walks avoided) | "
                "Edit=%llu/%llu SetInt=%llu/%llu SetInt2=%llu/%llu SetBool=%llu/%llu | "
                "nullOwner=%llu dtorInvals=%llu threads=%zu verify=%llu mismatch=%llu",
                static_cast<unsigned long long>(totH),
                static_cast<unsigned long long>(totM),
                pct,
                static_cast<unsigned long long>(eH), static_cast<unsigned long long>(eM),
                static_cast<unsigned long long>(iH), static_cast<unsigned long long>(iM),
                static_cast<unsigned long long>(i2H), static_cast<unsigned long long>(i2M),
                static_cast<unsigned long long>(bH), static_cast<unsigned long long>(bM),
                static_cast<unsigned long long>(g_stats.nullOwnerFast.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_stats.dtorInvals.load(std::memory_order_relaxed)),
                g_pool.ClaimedCount(),
                static_cast<unsigned long long>(g_stats.verifyChecked.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_stats.verifyMismatches.load(std::memory_order_relaxed)));
        }
    }

    void OnProcessExit() noexcept override {
        g_active.store(false, std::memory_order_release);
    }
};

REGISTER_GAMECORE_PERF_MODULE(SyncTrackedModule);

}  // namespace
}  // namespace civ6perf::sync_tracked
