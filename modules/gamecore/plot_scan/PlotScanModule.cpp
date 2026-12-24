// PlotScanModule - Eliminates full-map plot scans in CityHasResourceTypeImproved::OnPlotChanged
// and accelerates all 23 callers of Map::CityPlots::GetPurchasedPlots via stateless direct scan.

#ifndef CIV6_PLUGIN_GAMECORE
#define CIV6_PLUGIN_GAMECORE
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "core/Platform.h"
#include "core/Telemetry.h"
#include "../GameCoreTargets.h"

#include <cstdio>
#include <cstring>
#include <string>

namespace civ6perf::gamecore {

namespace {

struct GameVec {
    int32_t* begin;
    int32_t* end;
    int32_t* cap;
    void* alloc;
};

struct PlotKey {
    int16_t player;
    int16_t type;
    int32_t id;
};
static_assert(sizeof(GameVec) == 0x20 && sizeof(PlotKey) == 8, "PlotScan layouts");

typedef long long(__fastcall* FnGetPurchasedPlots)(void* cityPlots, const void* key, void* vec);
typedef int(__fastcall* FnGetIndex)(const void* plot);
typedef void*(__fastcall* FnGetPlot)(void* map, unsigned index);
typedef const char*(__fastcall* FnGetAttrs)(const void* plot);
typedef void(__fastcall* FnDoInsert)(void* vec, int32_t* pos, const int32_t* value);
typedef void(__fastcall* FnVecFree)(void* alloc, void* p, size_t bytes);

enum PlotCtr : size_t {
    kPlotCalls = 0,
    kPlotMatched,
    kPlotTicks,
    kPlotFallback,
    kPlotVerified,
    kPlotMismatch,
    kPlotCtrCount
};

static constexpr const char* kMod = "PlotScan";
static constexpr LONG kMaxMismatchLines = 20;

static Logger* g_log = nullptr;
static void* const volatile* g_ppCurrentGame = nullptr;

static bool g_cfgEnable = true;
static bool g_cfgFastPlotChanged = true;
static bool g_cfgFastGetPurchasedPlots = true;
static int64_t g_cfgVerifyPlotChanged = 0;

static FnGetPurchasedPlots g_gpp = nullptr;
static FnGetPurchasedPlots g_origGpp = nullptr;
static FnGetIndex g_getIndex = nullptr;
static FnDoInsert g_doInsert = nullptr;
static FnVecFree g_vecFree = nullptr;
static const void* g_expGetPlot = nullptr;
static const void* g_expGetAttrs = nullptr;
static const char* const volatile* g_ppAttrData = nullptr;
static const volatile uint32_t* g_pAttrCount = nullptr;

static uint8_t* g_plotSite = nullptr;
static uint8_t* g_plotStub = nullptr;
static bool g_plotPatched = false;
static bool g_gppHooked = false;

static volatile LONG64 g_plotVerifyLeft = 0;
static volatile LONG g_plotMismatchLogged = 0;

static StripedCounters<kPlotCtrCount, 16> g_stripes;
static volatile uint32_t g_batchGen = 0;
static thread_local PodPlotBatch<32> t_plotBatch{};
static SRWLOCK g_turnLock = SRWLOCK_INIT;
static volatile int g_lastTurn = INT_MIN;
static int g_rowTurn = -1;
static bool g_rowAny = false;
static int64_t g_totals[kPlotCtrCount] = {};
static int64_t g_qpc0 = 0;
static uint64_t g_tsc0 = 0;
static double g_tscHz = 0.0;

static double TscToMs(int64_t ticks) {
    if (ticks <= 0) return 0.0;
    if (g_tscHz <= 0.0) {
        const int64_t freq = Clock::Frequency();
        int64_t now = Clock::Now();
        while (now - g_qpc0 < freq / 100) {
            YieldProcessor();
            now = Clock::Now();
        }
        const uint64_t dt = Clock::Rdtsc() - g_tsc0;
        if (dt > 0 && now > g_qpc0) {
            g_tscHz = static_cast<double>(dt) * static_cast<double>(freq) / static_cast<double>(now - g_qpc0);
        }
    }
    return g_tscHz > 0.0 ? static_cast<double>(ticks) * 1000.0 / g_tscHz : 0.0;
}

static void FlushTurnLocked() {
    int64_t folded[kPlotCtrCount] = {};
    const bool anyCtr = g_stripes.Drain(folded);
    if (!g_rowAny && !anyCtr) return;
    for (size_t i = 0; i < kPlotCtrCount; ++i) g_totals[i] += folded[i];
    if (g_log && anyCtr) {
        g_log->ModuleFileLine(
            kMod,
            "turn=%d calls=%lld matched=%lld ms=%.2f fallback=%lld verified=%lld mismatch=%lld",
            g_rowTurn,
            static_cast<long long>(folded[kPlotCalls]),
            static_cast<long long>(folded[kPlotMatched]),
            TscToMs(folded[kPlotTicks]),
            static_cast<long long>(folded[kPlotFallback]),
            static_cast<long long>(folded[kPlotVerified]),
            static_cast<long long>(folded[kPlotMismatch]));
    }
    g_rowAny = false;
    g_lastTurn = INT_MIN;
}

static void TouchTurn(int turn) {
    if (turn == g_lastTurn) return;
    AcquireSRWLockExclusive(&g_turnLock);
    if (g_rowAny && turn != g_rowTurn) FlushTurnLocked();
    g_rowTurn = turn;
    g_rowAny = true;
    g_lastTurn = turn;
    ReleaseSRWLockExclusive(&g_turnLock);
}

static long long VecSize(const GameVec* v) {
    return (reinterpret_cast<const char*>(v->end) - reinterpret_cast<const char*>(v->begin)) >> 2;
}

static void PushLikeGetPurchasedPlots(GameVec* vec, int32_t index) {
    int32_t* e = vec->end;
    if (e < vec->cap) {
        vec->end = e + 1;
        if (e) *e = index;
        return;
    }
    const int32_t value = index;
    g_doInsert(vec, e, &value);
}

static void VerifyPlot(void* cityPlots, const PlotKey* key, int index, bool filteredHit, bool inRange) {
    GameVec full{};
    g_gpp(cityPlots, key, &full);
    int64_t hits = 0;
    bool descending = true;
    for (const int32_t* p = full.begin; p != full.end; ++p) {
        if (*p == index) ++hits;
        if (p != full.begin && static_cast<uint32_t>(p[-1]) <= static_cast<uint32_t>(*p)) descending = false;
    }
    const long long size = VecSize(&full);
    if (full.begin) {
        g_vecFree(&full.alloc, full.begin,
                  static_cast<size_t>(reinterpret_cast<char*>(full.cap) - reinterpret_cast<char*>(full.begin)) & ~size_t(3));
    }
    g_stripes.Add(kPlotVerified, 1);
    if ((hits > 0) == filteredHit && hits <= 1 && descending) return;
    g_stripes.Add(kPlotMismatch, 1);
    if (g_log && InterlockedIncrement(&g_plotMismatchLogged) <= kMaxMismatchLines) {
        g_log->ModuleSay(
            kMod,
            "VerifyPlotChanged MISMATCH: index=%d (inRange=%d) key={player=%d type=%d id=%d} filtered=%d "
            "vanilla={hits=%lld desc=%d size=%lld}",
            index, inRange ? 1 : 0, key->player, key->type, key->id,
            filteredHit ? 1 : 0, static_cast<long long>(hits), descending ? 1 : 0, size);
    }
}

static long long __fastcall Fast_GetPurchasedPlots(void* cityPlots, const void* keyp, void* vecp, const void* plot) {
    const uint64_t t0 = Clock::Rdtsc();
    GameVec* vec = static_cast<GameVec*>(vecp);
    const PlotKey* key = static_cast<const PlotKey*>(keyp);
    const int turn = ReadCurrentTurn(g_ppCurrentGame);
    TouchTurn(turn);

    char* map = *reinterpret_cast<char* const*>(static_cast<char*>(cityPlots) + kOffCityPlotsMap);
    void* const* mapVt = *reinterpret_cast<void* const* const*>(map);
    const void* getPlot = mapVt[kVtMapGetPlot / sizeof(void*)];
    long long result = 0;
    bool matchedHit = false;

    if (getPlot != g_expGetPlot) {
        result = g_gpp(cityPlots, keyp, vecp);
        g_stripes.Add(kPlotFallback, 1);
    } else {
        const uint32_t n = *reinterpret_cast<const uint32_t*>(map + kOffMapPlotCount);
        const int index = g_getIndex(plot);
        bool hit = false, fallback = false;
        const bool inRange = static_cast<uint32_t>(index) < n;
        if (inRange) {
            const void* q = reinterpret_cast<FnGetPlot>(const_cast<void*>(getPlot))(map, static_cast<unsigned>(index));
            void* const* plotVt = *reinterpret_cast<void* const* const*>(q);
            const void* getAttrs = plotVt[kVtPlotGetAttrs / sizeof(void*)];
            if (getAttrs != g_expGetAttrs) {
                fallback = true;
            } else {
                const char* a = reinterpret_cast<FnGetAttrs>(const_cast<void*>(getAttrs))(q);
                hit = static_cast<int16_t>(*reinterpret_cast<const int8_t*>(a + kOffAttrOwner)) == key->player &&
                      *reinterpret_cast<const int32_t*>(a + kOffAttrCityId) == key->id &&
                      key->type == kKeyTypeCity;
            }
        }
        if (fallback) {
            result = g_gpp(cityPlots, keyp, vecp);
            g_stripes.Add(kPlotFallback, 1);
        } else {
            if (hit) PushLikeGetPurchasedPlots(vec, index);
            result = VecSize(vec);
            if (g_plotVerifyLeft > 0 && InterlockedDecrement64(&g_plotVerifyLeft) >= 0) {
                VerifyPlot(cityPlots, key, index, hit, inRange);
            }
            matchedHit = hit;
        }
    }

    t_plotBatch.Record(g_batchGen, turn, matchedHit, static_cast<int64_t>(Clock::Rdtsc() - t0),
                       g_stripes, kPlotCalls, kPlotTicks, kPlotMatched);
    return result;
}

static long long __fastcall Detour_GetPurchasedPlots(void* cityPlots, const void* keyPtr, void* vecPtr) {
    if (!cityPlots || !keyPtr || !vecPtr) return g_origGpp(cityPlots, keyPtr, vecPtr);
    GameVec* vec = static_cast<GameVec*>(vecPtr);
    const char* map = *reinterpret_cast<const char* const*>(static_cast<const char*>(cityPlots) + kOffCityPlotsMap);
    if (!map) return g_origGpp(cityPlots, keyPtr, vecPtr);
    const uint32_t count = *reinterpret_cast<const uint32_t*>(map + kOffMapPlotCount);
    if (count == 0) return static_cast<long long>(vec->end - vec->begin);

    const PlotKey* key = static_cast<const PlotKey*>(keyPtr);
    if (key->type != kKeyTypeCity || key->player < -128 || key->player > 127) {
        return static_cast<long long>(vec->end - vec->begin);
    }

    void* const* mapVt = *reinterpret_cast<void* const* const*>(map);
    if (!mapVt || mapVt[kVtMapGetPlot / sizeof(void*)] != g_expGetPlot) {
        return g_origGpp(cityPlots, keyPtr, vecPtr);
    }
    const char* plots = *reinterpret_cast<const char* const*>(map + kOffMapPlots);
    if (!plots) return g_origGpp(cityPlots, keyPtr, vecPtr);
    void* const* plot0Vt = *reinterpret_cast<void* const* const*>(plots);
    if (!plot0Vt || plot0Vt[kVtPlotGetAttrs / sizeof(void*)] != g_expGetAttrs) {
        return g_origGpp(cityPlots, keyPtr, vecPtr);
    }

    const char* pool = g_ppAttrData ? *g_ppAttrData : nullptr;
    const uint32_t poolCount = g_pAttrCount ? *g_pAttrCount : 0;
    if (!pool || poolCount == 0) return g_origGpp(cityPlots, keyPtr, vecPtr);

    const int8_t wantOwner = static_cast<int8_t>(key->player);
    const int32_t wantCity = key->id;
    const char* defAttr = pool + kOffAttrPoolData;
    const bool defaultMatches =
        (static_cast<int8_t>(defAttr[kOffAttrOwner]) == wantOwner &&
         *reinterpret_cast<const int32_t*>(defAttr + kOffAttrCityId) == wantCity);

    auto pushIdx = [&](int32_t idx) {
        int32_t* end = vec->end;
        if (end < vec->cap) {
            vec->end = end + 1;
            if (end) *end = idx;
        } else {
            g_doInsert(vec, end, &idx);
        }
    };

    const char* p = plots + static_cast<size_t>(count) * kPlotStride;
    if (!defaultMatches) {
        for (uint32_t i = count; i-- > 0;) {
            p -= kPlotStride;
            if (i >= 4) __builtin_prefetch(p - 4 * kPlotStride, 0, 0);
            const uint16_t h = *reinterpret_cast<const uint16_t*>(p + kOffPlotAttrHandle);
            if (h != 0 && h < poolCount) {
                const char* e = pool + static_cast<size_t>(h) * kAttrPoolStride;
                if (e[0] == 0 &&
                    static_cast<int8_t>(e[kOffAttrPoolData + kOffAttrOwner]) == wantOwner &&
                    *reinterpret_cast<const int32_t*>(e + kOffAttrPoolData + kOffAttrCityId) == wantCity) {
                    pushIdx(static_cast<int32_t>(i));
                }
            }
        }
    } else {
        for (uint32_t i = count; i-- > 0;) {
            p -= kPlotStride;
            if (i >= 4) __builtin_prefetch(p - 4 * kPlotStride, 0, 0);
            const uint16_t h = *reinterpret_cast<const uint16_t*>(p + kOffPlotAttrHandle);
            const char* attr = defAttr;
            if (h < poolCount) {
                const char* e = pool + static_cast<size_t>(h) * kAttrPoolStride;
                if (e[0] == 0) attr = e + kOffAttrPoolData;
            }
            if (static_cast<int8_t>(attr[kOffAttrOwner]) == wantOwner &&
                *reinterpret_cast<const int32_t*>(attr + kOffAttrCityId) == wantCity) {
                pushIdx(static_cast<int32_t>(i));
            }
        }
    }
    return static_cast<long long>(vec->end - vec->begin);
}

static std::string InstallPlotCallSitePatch(ModuleContext& ctx) {
    uint8_t* site = static_cast<uint8_t*>(ctx.image.MutPtr(kRvaPlotCallSite, kPlotCallLen));
    if (!site) return "call site out of bounds";
    uint8_t* stub = AllocNearExecutable(site + kPlotCallLen, 4096);
    if (!stub) return "no free memory within +-2 GB for stub";
    if (!FitsRel32(site + kPlotCallLen, stub)) {
        VirtualFree(stub, 0, MEM_RELEASE);
        return "stub out of rel32 range";
    }
    memcpy(stub, kPlotStub, sizeof(kPlotStub));
    const uintptr_t fn = reinterpret_cast<uintptr_t>(&Fast_GetPurchasedPlots);
    memcpy(stub + kPlotStubImm, &fn, sizeof(fn));
    DWORD oldProt = 0;
    if (!VirtualProtect(stub, 4096, PAGE_EXECUTE_READ, &oldProt)) {
        VirtualFree(stub, 0, MEM_RELEASE);
        return "VirtualProtect(stub) failed";
    }
    FlushInstructionCache(GetCurrentProcess(), stub, sizeof(kPlotStub));

    uint8_t call[kPlotCallLen] = { 0xE8 };
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<intptr_t>(stub) - reinterpret_cast<intptr_t>(site + kPlotCallLen));
    memcpy(call + 1, &rel, sizeof(rel));

    std::string reason;
    if (!ctx.mux->ApplyPatch(site, call, sizeof(call), kMod, &reason)) {
        VirtualFree(stub, 0, MEM_RELEASE);
        return reason;
    }
    if (memcmp(site, call, sizeof(call)) != 0) {
        if (ctx.mux->RevertPatch(site)) VirtualFree(stub, 0, MEM_RELEASE);
        return "patched bytes read back differently";
    }
    g_plotSite = site;
    g_plotStub = stub;
    g_plotPatched = true;
    return {};
}

static void RemovePlotCallSitePatch(ModuleContext& ctx) {
    if (!g_plotPatched) return;
    g_plotPatched = false;
    const bool ok = ctx.mux && ctx.mux->RevertPatch(g_plotSite);
    const bool restored = ok && memcmp(g_plotSite, kSite_OpcCall, kPlotCallLen) == 0;
    if (restored) {
        VirtualFree(g_plotStub, 0, MEM_RELEASE);
        if (g_log) g_log->ModuleFileLine(kMod, "OnPlotChanged call site restored (Unpatch)");
    } else if (g_log) {
        g_log->ModuleSay(kMod, "Unpatch %s - stub left mapped", ok ? "restored other bytes" : "failed");
    }
    g_plotSite = nullptr;
    g_plotStub = nullptr;
}

class PlotScanModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "FastPlotChangedRequirement (O(1) single-plot check) + FastGetPurchasedPlots (direct array scan)";
    }
    ModuleDomain Domain() const override { return ModuleDomain::GameCore; }
    int Priority() const override { return 20; }

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgEnable = cfg.GetBool(kMod, "Enable", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_cfgFastPlotChanged = cfg.GetBool(kMod, "FastPlotChangedRequirement", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_cfgFastGetPurchasedPlots = cfg.GetBool(kMod, "FastGetPurchasedPlots", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_cfgVerifyPlotChanged = cfg.GetInt64(kMod, "VerifyPlotChanged", 0, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        if (g_cfgVerifyPlotChanged < 0) g_cfgVerifyPlotChanged = 0;
    }

    bool IsEnabled() const override {
        return g_cfgEnable && (g_cfgFastPlotChanged || g_cfgFastGetPurchasedPlots);
    }

    bool VerifyTargets(const ModuleContext& ctx, std::string& failReason) override {
        const ImageView& img = ctx.image;
        plotOk_ = false;
        gppOk_ = false;

        if (g_cfgFastPlotChanged) {
            std::string f;
            plotOk_ = VerifyPrologue(img, kP_OnPlotChanged, &f) &&
                      VerifyPrologue(img, kP_GetPurchasedPlots, &f) &&
                      VerifyPrologue(img, kP_PlotGetIndex, &f) &&
                      VerifyPrologue(img, kP_EditMap, &f) &&
                      VerifyPrologue(img, kP_GetPlotUnchecked, &f) &&
                      VerifyPrologue(img, kP_GetCityAttributes, &f) &&
                      VerifyPrologue(img, kP_CityAttrLookup, &f) &&
                      VerifyPrologue(img, kP_DoInsertValue, &f) &&
                      VerifyPrologue(img, kP_VecFree, &f) &&
                      VerifyPrologue(img, kP_SetState, &f) &&
                      VerifySite(img, "OpcBody", &f) && VerifySite(img, "OpcCall", &f) &&
                      VerifySite(img, "OpcTail", &f) && VerifySite(img, "GppBody", &f) &&
                      VerifyRel(img, "OpcCall", &f) && VerifyRel(img, "OpcGetIndex", &f) &&
                      VerifyRel(img, "OpcSetState", &f) && VerifyRel(img, "OpcFree", &f) &&
                      VerifyRel(img, "GppInsert", &f) && VerifyRel(img, "IndexEditMap", &f) &&
                      VerifyRel(img, "EditMapGame", &f) && VerifyRel(img, "AttrJmp", &f) &&
                      VerifyRel(img, "AttrCount", &f) && VerifyRel(img, "AttrData", &f);
            if (!plotOk_) failReason += (failReason.empty() ? "" : "; ") + ("PlotChanged:" + f);
        }

        if (g_cfgFastGetPurchasedPlots) {
            std::string f;
            gppOk_ = VerifyPrologue(img, kP_GetPurchasedPlots, &f) &&
                     VerifyPrologue(img, kP_GetPlotUnchecked, &f) &&
                     VerifyPrologue(img, kP_GetCityAttributes, &f) &&
                     VerifyPrologue(img, kP_CityAttrLookup, &f) &&
                     VerifyPrologue(img, kP_DoInsertValue, &f) &&
                     VerifySite(img, "GppBody", &f) && VerifyRel(img, "GppInsert", &f) &&
                     VerifyRel(img, "AttrJmp", &f) && VerifyRel(img, "AttrCount", &f) &&
                     VerifyRel(img, "AttrData", &f);
            if (!gppOk_) failReason += (failReason.empty() ? "" : "; ") + ("GetPurchasedPlots:" + f);
        }
        return plotOk_ || gppOk_;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        g_ppCurrentGame = VerifyCurrentGamePtr(ctx.image);
        g_stripes.Reset();
        ++g_batchGen;
        for (int64_t& t : g_totals) t = 0;
        g_lastTurn = INT_MIN;
        g_rowTurn = -1;
        g_rowAny = false;
        g_qpc0 = Clock::Now();
        g_tsc0 = Clock::Rdtsc();
        g_tscHz = 0.0;
        g_plotSite = nullptr;
        g_plotStub = nullptr;
        g_plotPatched = false;
        g_gppHooked = false;
        g_origGpp = nullptr;
        g_plotMismatchLogged = 0;

        g_doInsert = reinterpret_cast<FnDoInsert>(ctx.image.MutPtr(kPrologues[kP_DoInsertValue].rva));
        g_expGetPlot = ctx.image.Ptr(kPrologues[kP_GetPlotUnchecked].rva);
        g_expGetAttrs = ctx.image.Ptr(kPrologues[kP_GetCityAttributes].rva);

        std::string plotState = "off";
        if (plotOk_) {
            g_gpp = reinterpret_cast<FnGetPurchasedPlots>(ctx.image.MutPtr(kPrologues[kP_GetPurchasedPlots].rva));
            g_getIndex = reinterpret_cast<FnGetIndex>(ctx.image.MutPtr(kPrologues[kP_PlotGetIndex].rva));
            g_vecFree = reinterpret_cast<FnVecFree>(ctx.image.MutPtr(kPrologues[kP_VecFree].rva));
            g_plotVerifyLeft = g_cfgVerifyPlotChanged;

            const std::string err = InstallPlotCallSitePatch(ctx);
            if (err.empty()) {
                plotState = g_cfgVerifyPlotChanged ? ("on(verify=" + std::to_string(g_cfgVerifyPlotChanged) + ")") : "on";
            } else {
                plotState = "failed(" + err + ")";
            }
        }

        std::string gppState = "off";
        if (gppOk_) {
            g_ppAttrData = reinterpret_cast<const char* const volatile*>(ctx.image.Ptr(kRvaAttrData, sizeof(void*)));
            g_pAttrCount = reinterpret_cast<const volatile uint32_t*>(ctx.image.Ptr(kRvaAttrCount, sizeof(uint32_t)));
            std::string reason;
            if (ctx.mux->InstallExclusive(
                    ctx.image.MutPtr(kPrologues[kP_GetPurchasedPlots].rva),
                    reinterpret_cast<void*>(&Detour_GetPurchasedPlots),
                    reinterpret_cast<void**>(&g_origGpp), kMod, &reason)) {
                g_gppHooked = true;
                if (g_gpp) g_gpp = g_origGpp;  // keep VerifyPlotChanged / fallback calling untouched vanilla
                gppState = "on";
            } else {
                gppState = "yielded(" + reason + ")";
            }
        }

        detail = "PlotChanged=" + plotState + ", GetPurchasedPlots=" + gppState;
        return (g_plotPatched || g_gppHooked) ? ModuleStatus::Active : ModuleStatus::Yielded;
    }

    void Shutdown(ModuleContext& ctx) override {
        RemovePlotCallSitePatch(ctx);
        t_plotBatch.Flush(g_stripes, kPlotCalls, kPlotTicks, kPlotMatched);
        AcquireSRWLockExclusive(&g_turnLock);
        FlushTurnLocked();
        ReleaseSRWLockExclusive(&g_turnLock);
        if (g_log && g_cfgVerifyPlotChanged > 0 && g_totals[kPlotVerified] > 0) {
            g_log->ModuleSay(kMod, "VerifyPlotChanged summary: verified=%lld mismatch=%lld",
                             static_cast<long long>(g_totals[kPlotVerified]),
                             static_cast<long long>(g_totals[kPlotMismatch]));
        }
        g_gppHooked = false;
        g_origGpp = nullptr;
        g_gpp = nullptr;
    }

private:
    bool plotOk_ = false;
    bool gppOk_ = false;
};

REGISTER_GAMECORE_PERF_MODULE(PlotScanModule);

}  // namespace
}  // namespace civ6perf::gamecore
