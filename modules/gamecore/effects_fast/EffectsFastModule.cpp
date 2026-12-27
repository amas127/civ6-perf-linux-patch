// EffectsFastModule - GameEffects hot-path optimizations for GameCore_XP2:
//
//   1. FastReqSetTest (TestAll::Test @ 0x896c40 & TestAny::Test @ 0x8c69f0):
//      Devirtualizes IRequirement::GetState() (vt[+0x38]) across all 330 SimpleRequirement
//      subclasses by reading [req+0x68] directly when vt[7] == SimpleRequirement::GetState
//      (0x074300), falling back to virtual dispatch for any other implementation and to
//      vanilla TestAll/TestAny on the rare ALWAYS_MET/ALWAYS_UNMET pruning path.
//
//   2. FastTrackedSubjects (DynamicModifier::UpdateTrackedSubjects @ 0x979060):
//      Replaces O(M log N) std::equal_range binary searches + unconditional per-subject
//      malloc/TrackedSubject-ctor/refcount-churn/free in AddTrackedSubject with an O(M+N)
//      two-pointer merge preserving the exact two-phase side-effect order and guarding
//      against re-entrant map mutation.

#ifndef CIV6_PLUGIN_GAMECORE
#define CIV6_PLUGIN_GAMECORE
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "core/Telemetry.h"
#include "../GameCoreTargets.h"
#include "EffectsFastCore.h"

#include <atomic>
#include <cstdio>
#include <string>

namespace civ6perf::effects_fast {

namespace {

using namespace civ6perf::gamecore;

typedef int32_t(__fastcall* FnReqSetTest)(void* self);
typedef int32_t(__fastcall* FnGetState)(void* req);
typedef void(__fastcall* FnRemoveAllReqs)(void* self);

typedef void(__fastcall* FnUpdateTrackedSubjects)(void* self, const void* newSubjectsVec);
typedef bool(__fastcall* FnDefIsNewOnly)(void* def);
typedef const void*(__fastcall* FnDefGetSubjReqSetDef)(void* def);
typedef bool(__fastcall* FnObjLessThan)(const void* a, const void* b);
typedef void(__fastcall* FnRemoveEffect)(void* self, void* trackedSubject);
typedef TrackedNode**(__fastcall* FnTrackedMapErase)(void* mapPtr, TrackedNode** outIt, TrackedNode* node);
typedef void(__fastcall* FnAddTrackedSubject)(void* self, const SharedPtr16* subj);
typedef bool(__fastcall* FnCheckApplyEffects)(void* self, void* trackedSubject);

static constexpr const char* kMod = "EffectsFast";

static Logger* g_log = nullptr;
static bool g_cfgEnable = true;
static bool g_cfgFastReqSetTest = true;
static bool g_cfgFastTrackedSubjects = true;
static int g_cfgVerifyReqSet = 0;

static FnReqSetTest g_origTestAll = nullptr;
static FnReqSetTest g_origTestAny = nullptr;
static void* g_simpleReqGetState = nullptr;
static FnRemoveAllReqs g_fnRemoveAllReqs = nullptr;

static FnUpdateTrackedSubjects g_origUpdateTrackedSubjects = nullptr;
static FnRemoveEffect g_fnRemoveEffect = nullptr;
static FnTrackedMapErase g_fnTrackedMapErase = nullptr;
static FnAddTrackedSubject g_fnAddTrackedSubject = nullptr;
static FnCheckApplyEffects g_fnCheckApplyEffects = nullptr;

static std::atomic<bool> g_active{false};
static std::atomic<bool> g_reqSetMismatch{false};
static std::atomic<int> g_verifyLeft{0};

// Trivially destructible per-thread batch (zero TLS destructors -> safe across GameCore unload).
struct PodEffectsCounters {
    std::atomic<uint64_t> testAllCalls{0};
    std::atomic<uint64_t> testAnyCalls{0};
    std::atomic<uint64_t> inlineReads{0};
    std::atomic<uint64_t> virtualReads{0};
    std::atomic<uint64_t> pruneFallbacks{0};
    std::atomic<uint64_t> utsCalls{0};
    std::atomic<uint64_t> utsRemoved{0};
    std::atomic<uint64_t> utsNewAdded{0};
    std::atomic<uint64_t> utsFastReused{0};
    std::atomic<uint64_t> utsSkippedInactive{0};
    std::atomic<uint64_t> utsReqSetFallbacks{0};
    std::atomic<uint64_t> utsReentrantFallbacks{0};
};

static PodEffectsCounters g_stats{};

inline int32_t ReadRequirementStateFast(void* req, bool& wasInline) {
    void* const* vt = *reinterpret_cast<void* const* const*>(req);
    void* fn = vt[kVtReqGetState / sizeof(void*)];
    if (fn == g_simpleReqGetState) {
        wasInline = true;
        return *reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(req) + kOffSimpleReqState);
    }
    wasInline = false;
    return reinterpret_cast<FnGetState>(fn)(req);
}

static int32_t __fastcall Detour_TestAll(void* self) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) ||
                         g_reqSetMismatch.load(std::memory_order_relaxed), 0)) {
        return g_origTestAll(self);
    }
    const auto* base = static_cast<const uint8_t*>(self);
    const auto* begin = *reinterpret_cast<const SharedPtr16* const*>(base + kOffReqSetVecBegin);
    const auto* end   = *reinterpret_cast<const SharedPtr16* const*>(base + kOffReqSetVecEnd);

    // Optional runtime cross-check on the first VerifyReqSet calls (only when no mutation occurs).
    if (g_verifyLeft.load(std::memory_order_relaxed) > 0) {
        const int left = g_verifyLeft.fetch_sub(1, std::memory_order_relaxed);
        if (left > 0) {
            bool mutated = false;
            const int32_t fast = EvalTestAllFast(
                begin, end, ReadRequirementStateFast,
                [&]() { mutated = true; },
                [&]() -> int32_t { mutated = true; return 0; },
                nullptr);
            if (!mutated) {
                const int32_t van = g_origTestAll(self);
                if (fast != van) {
                    if (!g_reqSetMismatch.exchange(true) && g_log) {
                        g_log->ModuleSay(kMod, "VerifyReqSet MISMATCH in TestAll: fast=%d vanilla=%d - disabling", fast, van);
                    }
                }
                return van;
            }
        }
    }

    ReqSetCounters local{};
    const int32_t res = EvalTestAllFast(
        begin, end, ReadRequirementStateFast,
        [&]() { g_fnRemoveAllReqs(self); },
        [&]() { return g_origTestAll(self); },
        &local);

#if CIV6PERF_DEV_BUILD
    g_stats.testAllCalls.fetch_add(1, std::memory_order_relaxed);
    g_stats.inlineReads.fetch_add(local.inlineReads, std::memory_order_relaxed);
    g_stats.virtualReads.fetch_add(local.virtualReads, std::memory_order_relaxed);
    if (local.pruneFallbacks) g_stats.pruneFallbacks.fetch_add(local.pruneFallbacks, std::memory_order_relaxed);
#endif
    return res;
}

static int32_t __fastcall Detour_TestAny(void* self) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) ||
                         g_reqSetMismatch.load(std::memory_order_relaxed), 0)) {
        return g_origTestAny(self);
    }
    const auto* base = static_cast<const uint8_t*>(self);
    const auto* begin = *reinterpret_cast<const SharedPtr16* const*>(base + kOffReqSetVecBegin);
    const auto* end   = *reinterpret_cast<const SharedPtr16* const*>(base + kOffReqSetVecEnd);

    if (g_verifyLeft.load(std::memory_order_relaxed) > 0) {
        const int left = g_verifyLeft.fetch_sub(1, std::memory_order_relaxed);
        if (left > 0) {
            bool mutated = false;
            const int32_t fast = EvalTestAnyFast(
                begin, end, ReadRequirementStateFast,
                [&]() { mutated = true; },
                [&]() -> int32_t { mutated = true; return 0; },
                nullptr);
            if (!mutated) {
                const int32_t van = g_origTestAny(self);
                if (fast != van) {
                    if (!g_reqSetMismatch.exchange(true) && g_log) {
                        g_log->ModuleSay(kMod, "VerifyReqSet MISMATCH in TestAny: fast=%d vanilla=%d - disabling", fast, van);
                    }
                }
                return van;
            }
        }
    }

    ReqSetCounters local{};
    const int32_t res = EvalTestAnyFast(
        begin, end, ReadRequirementStateFast,
        [&]() { g_fnRemoveAllReqs(self); },
        [&]() { return g_origTestAny(self); },
        &local);

#if CIV6PERF_DEV_BUILD
    g_stats.testAnyCalls.fetch_add(1, std::memory_order_relaxed);
    g_stats.inlineReads.fetch_add(local.inlineReads, std::memory_order_relaxed);
    g_stats.virtualReads.fetch_add(local.virtualReads, std::memory_order_relaxed);
    if (local.pruneFallbacks) g_stats.pruneFallbacks.fetch_add(local.pruneFallbacks, std::memory_order_relaxed);
#endif
    return res;
}

inline bool LiveLessObj(const void* a, const void* b) {
    if (a == b) return false;
    if (!a) return b != nullptr;
    if (!b) return false;
    void* const* vt = *reinterpret_cast<void* const* const*>(a);
    return reinterpret_cast<FnObjLessThan>(vt[kVtObjLessThan / sizeof(void*)])(a, b);
}

static void __fastcall Detour_UpdateTrackedSubjects(void* self, const void* newSubjectsVec) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed), 0)) {
        g_origUpdateTrackedSubjects(self, newSubjectsVec);
        return;
    }
    auto* base = static_cast<uint8_t*>(self);
    void* def = *reinterpret_cast<void**>(base + kOffDynModDef);
    void* const* defVt = *reinterpret_cast<void* const* const*>(def);
    const bool bNewOnly = reinterpret_cast<FnDefIsNewOnly>(defVt[kVtDefIsNewOnly / sizeof(void*)])(def);

    const void* subjReqDef = reinterpret_cast<FnDefGetSubjReqSetDef>(
        defVt[kVtDefGetSubjReqSetDef / sizeof(void*)])(def);
    const bool defHasSubjReqSet =
        subjReqDef && (*reinterpret_cast<const uint64_t*>(static_cast<const uint8_t*>(subjReqDef) + 0x10) != 0);

    const bool isActive   = (base[kOffDynModActive] != 0);
    const bool isShutdown = (base[kOffDynModShutdown] != 0);

    void* mapPtr = base + kOffDynModTrackedMap;
    TrackedNode* head = *reinterpret_cast<TrackedNode**>(mapPtr);
    const auto* mapSizePtr = reinterpret_cast<const uint64_t*>(base + kOffDynModTrackedMap + 0x08);

    const auto* vecWords = static_cast<const SharedPtr16* const*>(newSubjectsVec);
    const SharedPtr16* vecBegin = vecWords[0];
    const SharedPtr16* vecEnd   = vecWords[1];

    TrackedSubjectsCounters local{};
    UpdateTrackedSubjectsFast(
        head, mapSizePtr, vecBegin, vecEnd,
        bNewOnly, isActive, isShutdown, defHasSubjReqSet,
        LiveLessObj,
        [&](TrackedNode* node) -> TrackedNode* {
            g_fnRemoveEffect(self, node->TrackedSubjectPtr());
            TrackedNode* nextNode = nullptr;
            g_fnTrackedMapErase(mapPtr, &nextNode, node);
            return nextNode;
        },
        [&](const SharedPtr16* subj) {
            g_fnAddTrackedSubject(self, subj);
        },
        [&](void* trackedSubj) {
            g_fnCheckApplyEffects(self, trackedSubj);
        },
        &local);

    g_stats.utsCalls.fetch_add(1, std::memory_order_relaxed);
    if (local.removed) g_stats.utsRemoved.fetch_add(local.removed, std::memory_order_relaxed);
    if (local.newAdded) g_stats.utsNewAdded.fetch_add(local.newAdded, std::memory_order_relaxed);
    if (local.fastReused) g_stats.utsFastReused.fetch_add(local.fastReused, std::memory_order_relaxed);
    if (local.skippedInactiveOrPerm) g_stats.utsSkippedInactive.fetch_add(local.skippedInactiveOrPerm, std::memory_order_relaxed);
    if (local.reqSetFallbacks) g_stats.utsReqSetFallbacks.fetch_add(local.reqSetFallbacks, std::memory_order_relaxed);
    if (local.reentrantFallbacks) g_stats.utsReentrantFallbacks.fetch_add(local.reentrantFallbacks, std::memory_order_relaxed);
}

class EffectsFastModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "Devirtualized RequirementSet::Test + O(M+N) zero-alloc DynamicModifier::UpdateTrackedSubjects";
    }
    ModuleDomain Domain() const override { return ModuleDomain::GameCore; }
    int Priority() const override { return 35; }  // Runs before opt-in Profiler (Priority 95).

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgEnable = cfg.GetBool(kMod, "Enable", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_cfgFastReqSetTest = cfg.GetBool(kMod, "FastReqSetTest", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_cfgFastTrackedSubjects = cfg.GetBool(kMod, "FastTrackedSubjects", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_cfgVerifyReqSet = cfg.GetInt(kMod, "VerifyReqSet", 0, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        if (g_cfgVerifyReqSet < 0) g_cfgVerifyReqSet = 0;
    }

    bool IsEnabled() const override {
        return g_cfgEnable && (g_cfgFastReqSetTest || g_cfgFastTrackedSubjects);
    }

    bool VerifyTargets(const ModuleContext& ctx, std::string& failReason) override {
        if (!ctx.image.isGameCoreXP2) {
            failReason = "not GameCore_XP2";
            return false;
        }
        reqSetOk_ = false;
        trackedOk_ = false;

        if (g_cfgFastReqSetTest) {
            std::string f;
            bool ok = true;
            ok &= VerifyPrologue(ctx.image, kP_TestAll_Test, &f);
            ok &= VerifyPrologue(ctx.image, kP_TestAny_Test, &f);
            ok &= VerifyPrologue(ctx.image, kP_SimpleReq_GetState, &f);
            ok &= VerifyPrologue(ctx.image, kP_ReqSet_RemoveAllReqs, &f);
            ok &= VerifySite(ctx.image, "TestAll_VecLoad", &f);
            ok &= VerifySite(ctx.image, "TestAny_VecLoad", &f);
            ok &= VerifyRel(ctx.image, "TestAll_RemoveAll", &f);
            ok &= VerifyRel(ctx.image, "TestAny_RemoveAll", &f);
            reqSetOk_ = ok;
            if (!ok) failReason += (failReason.empty() ? "" : ", ") + ("ReqSet:" + f);
        }

        if (g_cfgFastTrackedSubjects) {
            std::string f;
            bool ok = true;
            ok &= VerifyPrologue(ctx.image, kP_UpdateTrackedSubjects, &f);
            ok &= VerifyPrologue(ctx.image, kP_AddTrackedSubject, &f);
            ok &= VerifyPrologue(ctx.image, kP_CheckApplyEffects, &f);
            ok &= VerifyPrologue(ctx.image, kP_RemoveEffect_Tracked, &f);
            ok &= VerifyPrologue(ctx.image, kP_TrackedMap_Erase, &f);
            ok &= VerifySite(ctx.image, "UTS_MapHead", &f);
            ok &= VerifySite(ctx.image, "UTS_PermFlag", &f);
            ok &= VerifySite(ctx.image, "ATS_ReqSetCheck", &f);
            ok &= VerifyRel(ctx.image, "UTS_EqualRange", &f);
            ok &= VerifyRel(ctx.image, "UTS_RemoveEffect", &f);
            ok &= VerifyRel(ctx.image, "UTS_MapErase", &f);
            ok &= VerifyRel(ctx.image, "UTS_AddTracked", &f);
            ok &= VerifyRel(ctx.image, "ATS_MapInsert", &f);
            ok &= VerifyRel(ctx.image, "ATS_CheckApply", &f);
            trackedOk_ = ok;
            if (!ok) failReason += (failReason.empty() ? "" : ", ") + ("TrackedSubjects:" + f);
        }

        return reqSetOk_ || trackedOk_;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        g_reqSetMismatch.store(false, std::memory_order_relaxed);
        g_verifyLeft.store(g_cfgVerifyReqSet, std::memory_order_relaxed);

        bool reqAllHooked = false;
        bool reqAnyHooked = false;
        bool utsHooked = false;
        std::string reason;

        if (reqSetOk_) {
            g_simpleReqGetState = ctx.image.MutPtr(kPrologues[kP_SimpleReq_GetState].rva);
            g_fnRemoveAllReqs   = reinterpret_cast<FnRemoveAllReqs>(ctx.image.MutPtr(kPrologues[kP_ReqSet_RemoveAllReqs].rva));
            reqAllHooked = ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_TestAll_Test].rva),
                reinterpret_cast<void*>(&Detour_TestAll),
                reinterpret_cast<void**>(&g_origTestAll), kMod, &reason);
            reqAnyHooked = ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_TestAny_Test].rva),
                reinterpret_cast<void*>(&Detour_TestAny),
                reinterpret_cast<void**>(&g_origTestAny), kMod, &reason);
        }

        if (trackedOk_) {
            g_fnRemoveEffect      = reinterpret_cast<FnRemoveEffect>(ctx.image.MutPtr(kPrologues[kP_RemoveEffect_Tracked].rva));
            g_fnTrackedMapErase   = reinterpret_cast<FnTrackedMapErase>(ctx.image.MutPtr(kPrologues[kP_TrackedMap_Erase].rva));
            g_fnAddTrackedSubject = reinterpret_cast<FnAddTrackedSubject>(ctx.image.MutPtr(kPrologues[kP_AddTrackedSubject].rva));
            g_fnCheckApplyEffects = reinterpret_cast<FnCheckApplyEffects>(ctx.image.MutPtr(kPrologues[kP_CheckApplyEffects].rva));
            utsHooked = ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_UpdateTrackedSubjects].rva),
                reinterpret_cast<void*>(&Detour_UpdateTrackedSubjects),
                reinterpret_cast<void**>(&g_origUpdateTrackedSubjects), kMod, &reason);
        }

        char buf[160];
        snprintf(buf, sizeof buf, "ReqSetTest=%s(All=%d,Any=%d,Verify=%d) TrackedSubjects=%s",
                 (reqAllHooked || reqAnyHooked) ? "on" : "off",
                 reqAllHooked ? 1 : 0, reqAnyHooked ? 1 : 0, g_cfgVerifyReqSet,
                 utsHooked ? "on" : "off");
        detail = buf;

        if (!reqAllHooked && !reqAnyHooked && !utsHooked) {
            return ModuleStatus::Yielded;
        }
        g_active.store(true, std::memory_order_release);
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        g_active.store(false, std::memory_order_release);
        if (!g_log) return;
        const uint64_t rAll = g_stats.testAllCalls.load(std::memory_order_relaxed);
        const uint64_t rAny = g_stats.testAnyCalls.load(std::memory_order_relaxed);
        const uint64_t inl  = g_stats.inlineReads.load(std::memory_order_relaxed);
        const uint64_t vrt  = g_stats.virtualReads.load(std::memory_order_relaxed);
        const uint64_t uts  = g_stats.utsCalls.load(std::memory_order_relaxed);
        if (rAll + rAny + uts == 0) return;

        const double inlPct = (inl + vrt > 0) ? (100.0 * static_cast<double>(inl) / static_cast<double>(inl + vrt)) : 0.0;
        g_log->ModuleSay(
            kMod,
            "summary: TestAll=%llu TestAny=%llu (inline=%.1f%%, virt=%llu, prune=%llu) | "
            "UpdateTracked=%llu (fastReused=%llu, skipInactive=%llu, new=%llu, removed=%llu, reqSetFb=%llu, reentrantFb=%llu)",
            static_cast<unsigned long long>(rAll),
            static_cast<unsigned long long>(rAny),
            inlPct,
            static_cast<unsigned long long>(vrt),
            static_cast<unsigned long long>(g_stats.pruneFallbacks.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(uts),
            static_cast<unsigned long long>(g_stats.utsFastReused.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_stats.utsSkippedInactive.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_stats.utsNewAdded.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_stats.utsRemoved.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_stats.utsReqSetFallbacks.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_stats.utsReentrantFallbacks.load(std::memory_order_relaxed)));
    }

    void OnProcessExit() noexcept override {
        g_active.store(false, std::memory_order_relaxed);
    }

private:
    bool reqSetOk_ = false;
    bool trackedOk_ = false;
};

REGISTER_GAMECORE_PERF_MODULE(EffectsFastModule);

}  // namespace
}  // namespace civ6perf::effects_fast
