// GreatWorksModule - Skips AI::CultureAi_GreatWorks::Execute search for human players.
// Still runs CalculateGreatWorkValues(this) and sets done flag [this+0x30]=1 identically
// to vanilla's single exit path. AI players run untouched.
// Portions (SkipHumanGreatWorks and target contracts) derived from bingyang1132/civ6-performance (MIT).

#ifndef CIV6_PLUGIN_GAMECORE
#define CIV6_PLUGIN_GAMECORE
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "core/Telemetry.h"
#include "../GameCoreTargets.h"
#include "GreatWorksKnapsackCore.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

namespace civ6perf::gamecore {

namespace {

struct EastlVecInt {
    int32_t* begin;
    int32_t* end;
    int32_t* cap;
    uint8_t  alloc[8];
};
static_assert(sizeof(EastlVecInt) == 0x20, "EastlVecInt must be 32 bytes");

struct TypesVecHeader {
    uint8_t* data;
    uint32_t cap;
    uint32_t pad0c;
    uint32_t size;
    uint32_t pad14;
};

typedef void(__fastcall* FnExecute)(void* job, unsigned threadIndex);
typedef void(__fastcall* FnCalcValues)(void* job);
typedef bool(__fastcall* FnIsHuman)(const void* player);
typedef EastlVecInt*(__fastcall* FnKnapsackLambda)(void* lambdaCtx, EastlVecInt* outVec,
                                                   EastlVecInt* weightsVec, EastlVecInt* valuesVec,
                                                   uint32_t capacity);
typedef void(__fastcall* FnEastlVecResize)(EastlVecInt* vec, uint32_t count, const int32_t* fillVal);
typedef void(__fastcall* FnEastlDealloc)(void* allocPtr, void* memPtr, size_t bytes);

static constexpr const char* kMod = "GreatWorks";

static Logger* g_log = nullptr;
static FnExecute g_origExecute = nullptr;
static FnCalcValues g_calcValues = nullptr;
static FnIsHuman g_isHuman = nullptr;
static FnKnapsackLambda g_origKnapsack = nullptr;
static FnEastlVecResize g_eastlVecResize = nullptr;
static FnEastlDealloc g_eastlDealloc = nullptr;
static void* const volatile* g_ppCurrentGame = nullptr;

static bool g_cfgEnable = true;
static bool g_cfgFastKnapsack = true;
static int g_cfgVerify = 0;
static std::atomic<bool> g_active{false};
static std::atomic<uint64_t> g_externalSkipMask{0};

static std::atomic<int64_t> g_verifyRemaining{0};
static std::atomic<uint64_t> g_knapsackFast{0};
static std::atomic<uint64_t> g_knapsackFallback{0};
static std::atomic<uint64_t> g_knapsackMismatches{0};
static std::atomic<uint32_t> g_knapsackMaxN{0};
static std::atomic<uint32_t> g_knapsackMaxCap{0};

// Trivially destructible lock-free scratch pool for large GreatWorks knapsack instances
// (supports up to 65,536 combos with zero heap allocations and zero stack overflow).
struct KnapsackScratchSlot {
    std::atomic<uint32_t> inUse;
    civ6perf::great_works::KnapsackItem items[civ6perf::great_works::kMaxKnapsackItems];
    uint64_t taken[civ6perf::great_works::kMaxKnapsackItems];
};

static constexpr size_t kScratchSlots = 4;
static KnapsackScratchSlot g_scratchPool[kScratchSlots]{};

inline KnapsackScratchSlot* AcquireScratch() noexcept {
    for (size_t i = 0; i < kScratchSlots; ++i) {
        uint32_t expected = 0;
        if (g_scratchPool[i].inUse.compare_exchange_strong(
                expected, 1u, std::memory_order_acquire, std::memory_order_relaxed)) {
            return &g_scratchPool[i];
        }
    }
    return nullptr;
}

inline void ReleaseScratch(KnapsackScratchSlot* s) noexcept {
    if (s) s->inUse.store(0u, std::memory_order_release);
}

inline void RecordMax(std::atomic<uint32_t>& dst, uint32_t v) noexcept {
    uint32_t cur = dst.load(std::memory_order_relaxed);
    while (v > cur && !dst.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {}
}

static SRWLOCK g_statsLock = SRWLOCK_INIT;
static int g_turn = -1;
static bool g_hasRow = false;
static int64_t g_turnSkipped = 0;
static int64_t g_turnAiCalls = 0;
static int64_t g_turnAiTicks = 0;
static int64_t g_totalSkipped = 0;
static int64_t g_totalAiCalls = 0;

static void FlushTurnLocked() {
    if (!g_hasRow) return;
    if (g_log) {
        g_log->ModuleFileLine(kMod, "turn=%d skipped=%lld ai_calls=%lld ai_ms=%.1f",
                              g_turn, static_cast<long long>(g_turnSkipped),
                              static_cast<long long>(g_turnAiCalls), Clock::ToMs(g_turnAiTicks));
    }
    g_totalSkipped += g_turnSkipped;
    g_totalAiCalls += g_turnAiCalls;
    g_turnSkipped = 0;
    g_turnAiCalls = 0;
    g_turnAiTicks = 0;
    g_hasRow = false;
}

static void RecordEvent(int turn, int64_t skip, int64_t aiCall, int64_t aiTicks) {
    AcquireSRWLockExclusive(&g_statsLock);
    if (g_hasRow && turn != g_turn) FlushTurnLocked();
    g_turn = turn;
    g_hasRow = true;
    g_turnSkipped += skip;
    g_turnAiCalls += aiCall;
    g_turnAiTicks += aiTicks;
    ReleaseSRWLockExclusive(&g_statsLock);
}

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

inline void FreeEastlVecInt(EastlVecInt* v) noexcept {
    if (v && v->begin) {
        const size_t bytes =
            static_cast<size_t>(reinterpret_cast<uintptr_t>(v->cap) -
                                reinterpret_cast<uintptr_t>(v->begin)) & ~size_t{3};
        g_eastlDealloc(v->alloc, v->begin, bytes);
        v->begin = v->end = v->cap = nullptr;
    }
}

inline bool VecHasNeg1(const uint8_t* comboBase, size_t dataOff, size_t sizeOff) noexcept {
    const uint32_t sz = *reinterpret_cast<const uint32_t*>(comboBase + sizeOff);
    if (sz == 0) return false;
    const int32_t* p = *reinterpret_cast<const int32_t* const*>(comboBase + dataOff);
    if (!p) return false;
    for (uint32_t i = 0; i < sz; ++i) {
        if (p[i] == -1) return true;
    }
    return false;
}

static EastlVecInt* __fastcall Detour_KnapsackLambda(void* lambdaCtx, EastlVecInt* outVec,
                                                     EastlVecInt* weightsVec, EastlVecInt* valuesVec,
                                                     uint32_t capacity) {
    using namespace civ6perf::great_works;

    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) || !lambdaCtx || !outVec || !weightsVec || !valuesVec, 0)) {
        return g_origKnapsack(lambdaCtx, outVec, weightsVec, valuesVec, capacity);
    }

    auto* const combosVec = *reinterpret_cast<TypesVecHeader* const*>(lambdaCtx);
    if (__builtin_expect(!combosVec, 0)) {
        return g_origKnapsack(lambdaCtx, outVec, weightsVec, valuesVec, capacity);
    }

    const uint32_t n = combosVec->size;
    RecordMax(g_knapsackMaxN, n);
    RecordMax(g_knapsackMaxCap, capacity);
    if (__builtin_expect(n > kMaxKnapsackItems || capacity > kMaxKnapsackCap, 0)) {
        g_knapsackFallback.fetch_add(1, std::memory_order_relaxed);
        return g_origKnapsack(lambdaCtx, outVec, weightsVec, valuesVec, capacity);
    }

    KnapsackScratchSlot* scratch = AcquireScratch();
    if (__builtin_expect(!scratch, 0)) {
        g_knapsackFallback.fetch_add(1, std::memory_order_relaxed);
        return g_origKnapsack(lambdaCtx, outVec, weightsVec, valuesVec, capacity);
    }

    uint8_t* const comboData = combosVec->data;
    const int32_t* const vals = valuesVec->begin;

    // 1. Update combo.value (+0x9c) = valuesVec[i] << 8 identically to vanilla 0x180421680..0x1804216aa,
    //    and pack compact KnapsackItem records into lock-free POD scratch (zero heap allocations!).
    KnapsackItem* const items = scratch->items;
    for (uint32_t i = 0; i < n; ++i) {
        uint8_t* const c = comboData + static_cast<size_t>(i) * 0xa8;
        const int32_t scaledVal = static_cast<int32_t>(static_cast<uint32_t>(vals[i]) << 8);
        *reinterpret_cast<int32_t*>(c + 0x9c) = scaledVal;

        const uint32_t wt = *reinterpret_cast<const uint32_t*>(c + 0x18);
        const uint32_t v1Sz = *reinterpret_cast<const uint32_t*>(c + 0x30);
        const int32_t* const v1Ptr = *reinterpret_cast<const int32_t* const*>(c + 0x20);

        uint8_t flags = 0;
        if (wt > 0) flags |= kFlagNonEmpty;
        if (v1Sz > 0 && v1Ptr) flags |= kFlagHasV1;
        if (VecHasNeg1(c, 0x38, 0x48)) flags |= kFlagHasNeg1V2;
        if (VecHasNeg1(c, 0x50, 0x60)) flags |= kFlagHasNeg1V3;

        items[i] = KnapsackItem{
            *reinterpret_cast<const int32_t*>(c + 0x00),
            wt,
            scaledVal,
            (v1Sz > 0 && v1Ptr) ? v1Ptr[0] : 0,
            flags
        };
    }

    // 2. Solve exact bounded_knapsack DP (0 malloc/free!).
    int32_t pickedIds[kMaxKnapsackCap + 1];
    const uint32_t pickedCount = SolveGreatWorksKnapsackWithScratch(
        items, n, capacity, scratch->taken, pickedIds, kMaxKnapsackCap + 1);

    // 3. Allocate outVec using vanilla eastl::vector<int>::resize (0x02c750).
    outVec->begin = nullptr;
    outVec->end   = nullptr;
    outVec->cap   = nullptr;
    const uint32_t outLen = (weightsVec->begin && weightsVec->end >= weightsVec->begin)
        ? static_cast<uint32_t>(weightsVec->end - weightsVec->begin)
        : 0u;
    const int32_t zero = 0;
    g_eastlVecResize(outVec, outLen, &zero);
    if (pickedCount > 0 && outVec->begin) {
        WriteKnapsackSelection(items, n, pickedIds, pickedCount, outVec->begin, outLen);
    }

    ReleaseScratch(scratch);
    g_knapsackFast.fetch_add(1, std::memory_order_relaxed);

    // 4. Optional shadow verification (calls vanilla which also frees weightsVec & valuesVec).
    if (__builtin_expect(ConsumeVerifyBudget(), 0)) {
        EastlVecInt actualVec{};
        g_origKnapsack(lambdaCtx, &actualVec, weightsVec, valuesVec, capacity);
        const uint32_t actualLen = (actualVec.begin && actualVec.end >= actualVec.begin)
            ? static_cast<uint32_t>(actualVec.end - actualVec.begin)
            : 0u;
        bool match = (actualLen == outLen);
        if (match && outLen > 0) {
            match = (std::memcmp(actualVec.begin, outVec->begin, static_cast<size_t>(outLen) * 4) == 0);
        }
        if (!match) {
            g_knapsackMismatches.fetch_add(1, std::memory_order_relaxed);
            FreeEastlVecInt(outVec);
            *outVec = actualVec;
            return outVec;
        }
        FreeEastlVecInt(&actualVec);
        return outVec;
    }

    // 5. Destroy by-value weightsVec & valuesVec identically to 0x180421851..0x180421888.
    FreeEastlVecInt(weightsVec);
    FreeEastlVecInt(valuesVec);
    return outVec;
}

static void __fastcall Detour_Execute(void* job, unsigned threadIndex) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed), 0)) {
        g_origExecute(job, threadIndex);
        return;
    }
    char* self = static_cast<char*>(job);
    const void* player = *reinterpret_cast<void* const*>(self + kOffJobPlayer);
    const int turn = ReadCurrentTurn(g_ppCurrentGame);
    bool skip = false;
    if (player) {
        if (g_isHuman(player)) {
            skip = true;
        } else {
            const uint64_t extMask = g_externalSkipMask.load(std::memory_order_relaxed);
            if (__builtin_expect(extMask != 0u, 0)) {
                const int32_t pid = *reinterpret_cast<const int32_t*>(
                    static_cast<const uint8_t*>(player) + kOffPlayerId);
                skip = civ6perf::great_works::IsExternalSkipPlayer(pid, extMask);
            }
        }
    }
    if (skip) {
        g_calcValues(job);
        *reinterpret_cast<volatile uint8_t*>(self + kOffJobDone) = 1;
        RecordEvent(turn, 1, 0, 0);
        return;
    }
    const int64_t t0 = Clock::Now();
    g_origExecute(job, threadIndex);
    RecordEvent(turn, 0, 1, Clock::Now() - t0);
}

class GreatWorksModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "Skips unused CultureAi_GreatWorks for human players + zero-alloc exact AI knapsack DP";
    }
    ModuleDomain Domain() const override { return ModuleDomain::GameCore; }
    int Priority() const override { return 10; }

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgEnable = cfg.GetBool(kMod, "Enable", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_cfgFastKnapsack = cfg.GetBool(kMod, "FastKnapsack", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_cfgVerify = cfg.GetInt(kMod, "Verify", 0, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        if (g_cfgVerify < 0) g_cfgVerify = 0;
        g_verifyRemaining.store(g_cfgVerify, std::memory_order_relaxed);
    }

    bool IsEnabled() const override { return g_cfgEnable; }

    bool VerifyTargets(const ModuleContext& ctx, std::string& failReason) override {
        const ImageView& img = ctx.image;
        const bool humanOk = VerifyPrologue(img, kP_IsHuman, &failReason) &&
                             VerifyPrologue(img, kP_DoTurnActivate, &failReason) &&
                             VerifySite(img, "DtaLoadPlayer", &failReason) &&
                             VerifySite(img, "DtaCallIsHuman", &failReason) &&
                             VerifyRel(img, "DtaCallIsHuman", &failReason);
        const bool gwOk = humanOk &&
                          VerifyPrologue(img, kP_Execute, &failReason) &&
                          VerifyPrologue(img, kP_CalcValues, &failReason) &&
                          VerifySite(img, "ExecLoadPlayer", &failReason) &&
                          VerifySite(img, "ExecLoadThis", &failReason) &&
                          VerifySite(img, "ExecThisArg", &failReason) &&
                          VerifySite(img, "ExecCallCalc", &failReason) &&
                          VerifyRel(img, "ExecCallCalc", &failReason) &&
                          VerifySite(img, "ExecDoneFlag", &failReason);
        if (!gwOk) return false;
        if (g_cfgFastKnapsack) {
            if (!VerifyPrologue(img, kP_GW_KnapsackLambda, &failReason) ||
                !VerifyPrologue(img, kP_GW_EastlVecResize, &failReason) ||
                !VerifyPrologue(img, kP_GW_EastlDealloc, &failReason)) {
                return false;
            }
        }
        return true;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        g_origExecute = nullptr;
        g_origKnapsack = nullptr;
        g_isHuman = reinterpret_cast<FnIsHuman>(ctx.image.MutPtr(kPrologues[kP_IsHuman].rva));
        g_calcValues = reinterpret_cast<FnCalcValues>(ctx.image.MutPtr(kPrologues[kP_CalcValues].rva));
        g_eastlVecResize = reinterpret_cast<FnEastlVecResize>(ctx.image.MutPtr(kPrologues[kP_GW_EastlVecResize].rva));
        g_eastlDealloc = reinterpret_cast<FnEastlDealloc>(ctx.image.MutPtr(kPrologues[kP_GW_EastlDealloc].rva));
        g_ppCurrentGame = VerifyCurrentGamePtr(ctx.image);
        g_turn = -1;
        g_hasRow = false;
        g_turnSkipped = g_turnAiCalls = g_turnAiTicks = g_totalSkipped = g_totalAiCalls = 0;
        g_externalSkipMask.store(0u, std::memory_order_release);
        g_knapsackFast.store(0, std::memory_order_relaxed);
        g_knapsackFallback.store(0, std::memory_order_relaxed);
        g_knapsackMismatches.store(0, std::memory_order_relaxed);
        g_knapsackMaxN.store(0, std::memory_order_relaxed);
        g_knapsackMaxCap.store(0, std::memory_order_relaxed);
        for (size_t i = 0; i < kScratchSlots; ++i) {
            g_scratchPool[i].inUse.store(0u, std::memory_order_release);
        }

        std::string reason;
        if (!ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_Execute].rva),
                reinterpret_cast<void*>(&Detour_Execute),
                reinterpret_cast<void**>(&g_origExecute), kMod, &reason)) {
            const bool basePlugin = GetModuleHandleW(L"Civ6BasePlugin_GameCore.dll") != nullptr;
            detail = std::string("yielded Execute (") + reason +
                     (basePlugin ? "; Civ6BasePlugin_GameCore present)" : ")");
            return ModuleStatus::Yielded;
        }

        bool knapsackOk = false;
        if (g_cfgFastKnapsack) {
            knapsackOk = ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_GW_KnapsackLambda].rva),
                reinterpret_cast<void*>(&Detour_KnapsackLambda),
                reinterpret_cast<void**>(&g_origKnapsack), kMod, &reason);
        }

        g_active.store(true, std::memory_order_release);
        char buf[128];
        snprintf(buf, sizeof buf, "active (%s, FastKnapsack=%s, Verify=%d)",
                 g_ppCurrentGame ? "turn numbers verified" : "turn numbers unverified",
                 knapsackOk ? "on" : "off", g_cfgVerify);
        detail = buf;
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        g_active.store(false, std::memory_order_release);
        g_externalSkipMask.store(0u, std::memory_order_release);
        AcquireSRWLockExclusive(&g_statsLock);
        FlushTurnLocked();
        ReleaseSRWLockExclusive(&g_statsLock);
        if (g_log && (g_totalSkipped > 0 || g_totalAiCalls > 0)) {
            g_log->ModuleFileLine(kMod,
                "session summary: skipped=%lld ai_calls=%lld | knapsackFast=%llu fallback=%llu maxN=%u maxCap=%u mismatch=%llu",
                static_cast<long long>(g_totalSkipped),
                static_cast<long long>(g_totalAiCalls),
                static_cast<unsigned long long>(g_knapsackFast.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_knapsackFallback.load(std::memory_order_relaxed)),
                g_knapsackMaxN.load(std::memory_order_relaxed),
                g_knapsackMaxCap.load(std::memory_order_relaxed),
                static_cast<unsigned long long>(g_knapsackMismatches.load(std::memory_order_relaxed)));
        }
        g_origExecute = nullptr;
        g_origKnapsack = nullptr;
        g_calcValues = nullptr;
        g_isHuman = nullptr;
        g_eastlVecResize = nullptr;
        g_eastlDealloc = nullptr;
        g_ppCurrentGame = nullptr;
    }

    void OnProcessExit() noexcept override {
        g_active.store(false, std::memory_order_relaxed);
        g_externalSkipMask.store(0u, std::memory_order_relaxed);
    }

    void OnMessage(const char* topic, const void* data, size_t len, Logger& log) override {
        if (!topic || std::strcmp(topic, "civ6perf_set_external_players") != 0) return;
        if (!data || len != sizeof(uint64_t)) {
            log.ModuleSay(kMod, "ignoring civ6perf_set_external_players (expected %zu bytes, got %zu)",
                          sizeof(uint64_t), len);
            return;
        }
        uint64_t mask = 0u;
        std::memcpy(&mask, data, sizeof(mask));
        g_externalSkipMask.store(mask, std::memory_order_release);
        log.ModuleSay(kMod, "external skip player mask updated: 0x%016llx",
                      static_cast<unsigned long long>(mask));
    }
};

REGISTER_GAMECORE_PERF_MODULE(GreatWorksModule);

}  // namespace
}  // namespace civ6perf::gamecore
