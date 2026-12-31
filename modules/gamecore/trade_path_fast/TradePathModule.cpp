// TradePathModule - Lock-free per-batch / per-search memoization for Trade::Pathfinder
// callbacks in GameCore_XP2_FinalRelease.dll.
//
// Strictly behavior-preserving (AffectsSavedGames=0):
//   - Trade::Manager::CacheRoutesForCity (0x387c60) spawns & synchronously joins parallel
//     Trade::PathfinderCachingJob::Execute workers to compute routes from one source city
//     to every destination city on an immutable map.
//   - Inside A*, Trade::Pathfinder calls 4 expensive per-plot/per-edge callbacks millions
//     of times per turn:
//       1) TradePF_GetTunnelCount   (0x3930b0): pure map tunnel lookup by (x, y)
//       2) TradePF_CanEnter         (0x393100): static passability + childNode[0x50..0x52]
//       3) TradePF_ComputeMovesLeft (0x3921c0): movesLeft/reset algebra (exact for all moves>=0)
//       4) TradePF_GetCost          (0x392d30): pure edge cost by (parent, child, bestRoute, reset)
//   - Leaves Trade::PathfinderCachingJob::Execute (0x385440) unhooked so Profiler measures
//     the before/after speedup directly.
//   - Zero heap allocations, zero threads, zero pthread_mutex, zero atexit destructors, zero .tls.

#ifndef CIV6_PLUGIN_GAMECORE
#define CIV6_PLUGIN_GAMECORE
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "../GameCoreTargets.h"
#include "TradePathCore.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

namespace civ6perf::trade_path_fast {

namespace {

using namespace civ6perf::gamecore;

typedef void(__fastcall* FnCacheRoutesForCity)(void* tradeMgr, void* cityKey, int32_t playerId);
typedef void(__fastcall* FnTradePFInitSearch)(void* tradeMgr, void* userData, void* pf);
typedef int32_t(__fastcall* FnTradePFCanEnter)(void* tradeMgr, void* parentNode, void* childNode,
                                               int32_t arg4, void* userData, void* pf);
typedef int32_t*(__fastcall* FnTradePFGetCost)(void* tradeMgr, int32_t* outCost,
                                               void* parentNode, void* childNode,
                                               int32_t flags, void* userData, void* pf);
typedef void(__fastcall* FnTradePFComputeMoves)(void* tradeMgr, void* parentNode, void* childNode,
                                                void* userData, void* pf);
typedef int32_t(__fastcall* FnTradePFGetTunnel)(void* tradeMgr, const void* node, void* pf);

static constexpr const char* kMod = "TradePathFast";

// Verified Trade::Pathfinder / PathfinderNode / Map offsets (GameCore_XP2_FinalRelease.dll):
static constexpr size_t kOffNodeMovesLeft = 0x28;
static constexpr size_t kOffNodeX         = 0x30;  // int16_t
static constexpr size_t kOffNodeY         = 0x32;  // int16_t
static constexpr size_t kOffNodeFlag50    = 0x50;
static constexpr size_t kOffNodeFlag51    = 0x51;
static constexpr size_t kOffNodeFlag52    = 0x52;

static constexpr size_t kOffPfStartX      = 0xd0;  // int32_t
static constexpr size_t kOffPfStartY      = 0xd4;  // int32_t
static constexpr size_t kOffPfDestX       = 0xd8;  // int32_t
static constexpr size_t kOffPfDestY       = 0xdc;  // int32_t
static constexpr size_t kOffPfPlayerId    = 0x180; // int32_t
static constexpr size_t kOffPfCanEmbark   = 0x1a1; // uint8_t
static constexpr size_t kOffPfCanOcean    = 0x1a2; // uint8_t
static constexpr size_t kOffPfIsMajor     = 0x1a3; // uint8_t
static constexpr size_t kOffPfBestRoute   = 0x1b4; // int32_t
static constexpr size_t kOffPfLastParent  = 0x1b8; // void*
static constexpr size_t kOffPfLastChild   = 0x1c0; // void*
static constexpr size_t kOffPfMovesOut    = 0x1c8; // int32_t
static constexpr size_t kOffPfDidReset    = 0x1cc; // uint8_t

static constexpr size_t kOffMapWidth      = civ6_xp2_abi::map::kWidth;  // int32_t (verified in PlotGetIndex 0x05f2d0)

static Logger* g_log = nullptr;
static bool g_cfgEnable = true;
static int g_cfgVerify = 0;

static std::atomic<bool> g_active{false};
static std::atomic<int32_t> g_batchDepth{0};
static std::atomic<uint32_t> g_batchGen{1};
static std::atomic<int64_t> g_verifyRemaining{0};

static FnCacheRoutesForCity  g_origCacheRoutes = nullptr;
static FnTradePFInitSearch   g_origInitSearch = nullptr;
static FnTradePFCanEnter     g_origCanEnter = nullptr;
static FnTradePFGetCost      g_origGetCost = nullptr;
static FnTradePFComputeMoves g_origComputeMoves = nullptr;
static FnTradePFGetTunnel    g_origGetTunnel = nullptr;

// Trivially destructible global pool & counters (zero atexit destructors).
static constexpr size_t kFlatPoolSlots = 16;
static TradePfCachePool<32> g_pool{};
static TradePfFlatTables    g_flatTables[kFlatPoolSlots]{};
static std::atomic<uint32_t> g_nextFlatSlot{0};
static TradePathStats g_stats{};

inline TradePfFlatTables* FlatForSlot(const TradePfCache* slot) noexcept {
    if (!slot || slot->flatIndex >= kFlatPoolSlots) return nullptr;
    return &g_flatTables[slot->flatIndex];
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

inline int16_t RdI16(const void* p, size_t off) noexcept {
    return *reinterpret_cast<const int16_t*>(static_cast<const uint8_t*>(p) + off);
}
inline int32_t RdI32(const void* p, size_t off) noexcept {
    return *reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(p) + off);
}

inline bool ReadMapDims(const void* tradeMgr, int32_t& outW, int32_t& outCount) noexcept {
    if (!tradeMgr) return false;
    const void* map = *reinterpret_cast<void* const*>(tradeMgr);
    if (!map) return false;
    outW = RdI32(map, kOffMapWidth);
    outCount = RdI32(map, kOffMapPlotCount);
    return outW > 0 && outCount > 0;
}
inline uint8_t RdU8(const void* p, size_t off) noexcept {
    return *(static_cast<const uint8_t*>(p) + off);
}
inline void* RdPtr(const void* p, size_t off) noexcept {
    return *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(p) + off);
}
inline void WrI32(void* p, size_t off, int32_t v) noexcept {
    *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(p) + off) = v;
}
inline void WrU8(void* p, size_t off, uint8_t v) noexcept {
    *(static_cast<uint8_t*>(p) + off) = v;
}
inline void WrPtr(void* p, size_t off, void* v) noexcept {
    *reinterpret_cast<void**>(static_cast<uint8_t*>(p) + off) = v;
}

inline uint32_t NextBatchGen() noexcept {
    uint32_t g = g_batchGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (g == 0) {
        g = g_batchGen.fetch_add(1, std::memory_order_acq_rel) + 1;
    }
    return g;
}

// Fast O(1) check whether parentPlot (px, py) has a non-zero CityAttributes handle.
// Verified in GameCoreTargets.h (PlotGetIndex, GetPlotUnchecked, GetCityAttributes).
inline bool PlotHasCityAttributes(const void* tradeMgr, int16_t x, int16_t y) noexcept {
    if (!tradeMgr || x < 0 || y < 0) return true;
    const void* map = *reinterpret_cast<void* const*>(tradeMgr);
    if (!map) return true;
    const int32_t width = RdI32(map, kOffMapWidth);
    const int32_t plotCount = RdI32(map, kOffMapPlotCount);
    if (width <= 0 || x >= width) return true;
    const int64_t idx = static_cast<int64_t>(y) * static_cast<int64_t>(width) + x;
    if (idx < 0 || idx >= plotCount) return true;
    const uint8_t* plots = *reinterpret_cast<const uint8_t* const*>(
        static_cast<const uint8_t*>(map) + kOffMapPlots);
    if (!plots) return true;
    const uint16_t handle = *reinterpret_cast<const uint16_t*>(
        plots + static_cast<size_t>(idx) * kPlotStride + kOffPlotAttrHandle);
    return handle != 0;
}

static void __fastcall Detour_CacheRoutesForCity(void* tradeMgr, void* cityKey, int32_t playerId) {
    if (!g_active.load(std::memory_order_acquire)) {
        g_origCacheRoutes(tradeMgr, cityKey, playerId);
        return;
    }

    const int32_t prevDepth = g_batchDepth.fetch_add(1, std::memory_order_acq_rel);
    if (prevDepth == 0) {
        NextBatchGen();
        g_stats.batches.fetch_add(1, std::memory_order_relaxed);
    }

    g_origCacheRoutes(tradeMgr, cityKey, playerId);

    const int32_t afterDepth = g_batchDepth.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (afterDepth == 0) {
        // Bump generation on exit as well so no subsequent standalone search can collide.
        NextBatchGen();
    }
}

static void __fastcall Detour_TradePFInitSearch(void* tradeMgr, void* userData, void* pf) {
    g_origInitSearch(tradeMgr, userData, pf);

    if (!g_active.load(std::memory_order_acquire) || !pf) {
        return;
    }

    TradePfCache* slot = g_pool.FindOrBind(reinterpret_cast<uintptr_t>(pf));
    if (!slot) {
        g_stats.poolFull.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (slot->flatIndex == 0xFFFFFFFFu) {
        const uint32_t fi = g_nextFlatSlot.fetch_add(1, std::memory_order_relaxed);
        slot->flatIndex = (fi < kFlatPoolSlots) ? fi : kFlatPoolSlots;
    }

    const bool inBatch = g_batchDepth.load(std::memory_order_acquire) > 0;
    const uint32_t bGen = inBatch ? g_batchGen.load(std::memory_order_acquire) : 0;
    const uint32_t prevGen = slot->slotGen;
    slot->BeginSearch(bGen, inBatch);
    if (inBatch && slot->slotGen != prevGen) {
        if (TradePfFlatTables* ft = FlatForSlot(slot)) {
            ft->BeginBatch();
        }
    }
    if (inBatch) {
        g_stats.searchesBatch.fetch_add(1, std::memory_order_relaxed);
    } else {
        g_stats.searchesStandalone.fetch_add(1, std::memory_order_relaxed);
    }
}

static int32_t __fastcall Detour_TradePFGetTunnel(void* tradeMgr, const void* node, void* pf) {
    if (__builtin_expect(g_batchDepth.load(std::memory_order_relaxed) == 0, 1)) {
        return g_origGetTunnel(tradeMgr, node, pf);
    }
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) || !node || !pf, 0)) {
        return g_origGetTunnel(tradeMgr, node, pf);
    }
    TradePfCache* slot = g_pool.Find(reinterpret_cast<uintptr_t>(pf));
    if (!slot || slot->slotGen == 0 || slot->inVerify) {
        return g_origGetTunnel(tradeMgr, node, pf);
    }

    const int16_t nx = RdI16(node, kOffNodeX);
    const int16_t ny = RdI16(node, kOffNodeY);
    TradePfFlatTables* ft = FlatForSlot(slot);
    int32_t mapW = 0, plotCount = 0;
    if (__builtin_expect(ft && ft->flatGen != 0 && ReadMapDims(tradeMgr, mapW, plotCount) &&
                         nx >= 0 && ny >= 0 && nx < mapW, 1)) {
        const uint32_t pIdx = static_cast<uint32_t>(static_cast<int32_t>(ny) * mapW + nx);
        if (__builtin_expect(pIdx < static_cast<uint32_t>(plotCount) && pIdx < kMaxFlatPlots, 1)) {
            FlatTunnelEntry& e = ft->tunnel[pIdx];
            if (e.gen == ft->flatGen) {
                ++slot->cntTunnel.hits;
                if (ConsumeVerifyBudget()) {
                    slot->inVerify = true;
                    const int32_t actual = g_origGetTunnel(tradeMgr, node, pf);
                    slot->inVerify = false;
                    if (actual != e.val) {
                        ++slot->cntTunnel.mismatches;
                        return actual;
                    }
                }
                return e.val;
            }
            ++slot->cntTunnel.misses;
            const int32_t res = g_origGetTunnel(tradeMgr, node, pf);
            e.val = res;
            e.gen = ft->flatGen;
            return res;
        }
    }

    const TunnelKey key{nx, ny};
    const uint64_t h = key.Hash();
    int32_t cached = 0;
    if (slot->tunnelCount.Find(slot->slotGen, key, h, &cached)) {
        ++slot->cntTunnel.hits;
        if (ConsumeVerifyBudget()) {
            slot->inVerify = true;
            const int32_t actual = g_origGetTunnel(tradeMgr, node, pf);
            slot->inVerify = false;
            if (actual != cached) {
                ++slot->cntTunnel.mismatches;
                return actual;
            }
        }
        return cached;
    }

    ++slot->cntTunnel.misses;
    const int32_t res = g_origGetTunnel(tradeMgr, node, pf);
    slot->tunnelCount.Insert(slot->slotGen, key, h, res);
    return res;
}

static void ComputeMovesWithSlot(TradePfCache* slot, void* tradeMgr, void* parentNode,
                                 void* childNode, void* userData, void* pf) {
    if (slot && !slot->inVerify) {
        slot->sawComputeMoves = true;
    }

    // Fast path matching vanilla 1-entry cache (0x3921dc..0x3921ec).
    if (RdPtr(pf, kOffPfLastParent) == parentNode && RdPtr(pf, kOffPfLastChild) == childNode) {
        return;
    }

    if (!slot || slot->slotGen == 0 || slot->inVerify || !tradeMgr || !parentNode || !childNode) {
        g_origComputeMoves(tradeMgr, parentNode, childNode, userData, pf);
        return;
    }

    const int32_t parentMoves = RdI32(parentNode, kOffNodeMovesLeft);
    const int16_t px = RdI16(parentNode, kOffNodeX);
    const int16_t py = RdI16(parentNode, kOffNodeY);
    const int16_t cx = RdI16(childNode, kOffNodeX);
    const int16_t cy = RdI16(childNode, kOffNodeY);
    if (parentMoves < 0 || px <= -9999 || py <= -9999 || cx <= -9999 || cy <= -9999) {
        ++slot->cntMovesLeft.bypass;
        g_origComputeMoves(tradeMgr, parentNode, childNode, userData, pf);
        return;
    }

    const int32_t playerId = RdI32(pf, kOffPfPlayerId);
    const uint8_t canOcean = RdU8(pf, kOffPfCanOcean) != 0 ? 1u : 0u;
    const bool hasAttr = PlotHasCityAttributes(tradeMgr, px, py);

    // Direct-indexed O(1) flat array fast path (~98% of edges inside CacheRoutesForCity!)
    TradePfFlatTables* ft = FlatForSlot(slot);
    if (__builtin_expect(!hasAttr && ft && ft->flatGen != 0, 1)) {
        const uint64_t meta = static_cast<uint64_t>(static_cast<uint32_t>(playerId)) |
                              (static_cast<uint64_t>(canOcean) << 32) | (1ULL << 63);
        if (ft->movesMeta == 0) ft->movesMeta = meta;
        int32_t mapW = 0, plotCount = 0;
        if (__builtin_expect(ft->movesMeta == meta && ReadMapDims(tradeMgr, mapW, plotCount), 1)) {
            const int32_t eIdx = FastEdgeIndex(px, py, cx, cy, mapW, plotCount);
            if (__builtin_expect(eIdx >= 0, 1)) {
                FlatMovesEntry& e = ft->moves[eIdx];
                if ((e.genAndKind >> 3) == ft->flatGen) {
                    const MovesEdgeVal mv{e.resetMovesOut, static_cast<MovesKind>(e.genAndKind & 7u)};
                    int32_t fastMoves = 0;
                    uint8_t fastReset = 0;
                    if (EvalMovesEdge(mv, parentMoves, &fastMoves, &fastReset)) {
                        ++slot->cntMovesLeft.hits;
                        if (ConsumeVerifyBudget()) {
                            slot->inVerify = true;
                            g_origComputeMoves(tradeMgr, parentNode, childNode, userData, pf);
                            slot->inVerify = false;
                            const int32_t actualMoves = RdI32(pf, kOffPfMovesOut);
                            const uint8_t actualReset = RdU8(pf, kOffPfDidReset);
                            if (actualMoves != fastMoves || (actualReset != 0) != (fastReset != 0)) {
                                ++slot->cntMovesLeft.mismatches;
                                return;
                            }
                        }
                        WrPtr(pf, kOffPfLastParent, parentNode);
                        WrPtr(pf, kOffPfLastChild, childNode);
                        WrI32(pf, kOffPfMovesOut, fastMoves);
                        WrU8(pf, kOffPfDidReset, fastReset);
                        return;
                    }
                }
                ++slot->cntMovesLeft.misses;
                g_origComputeMoves(tradeMgr, parentNode, childNode, userData, pf);
                const MovesEdgeVal nv = ClassifyMovesResult(
                    parentMoves, RdI32(pf, kOffPfMovesOut), RdU8(pf, kOffPfDidReset));
                e.resetMovesOut = nv.resetMovesOut;
                e.genAndKind = (ft->flatGen << 3) | static_cast<uint32_t>(nv.kind);
                return;
            }
        }
    }

    const MovesEdgeKey key{
        playerId,
        px, py, cx, cy,
        hasAttr ? static_cast<int16_t>(RdI32(pf, kOffPfStartX)) : static_cast<int16_t>(-1),
        hasAttr ? static_cast<int16_t>(RdI32(pf, kOffPfStartY)) : static_cast<int16_t>(-1),
        hasAttr ? static_cast<int16_t>(RdI32(pf, kOffPfDestX))  : static_cast<int16_t>(-1),
        hasAttr ? static_cast<int16_t>(RdI32(pf, kOffPfDestY))  : static_cast<int16_t>(-1),
        canOcean
    };
    const uint64_t h = key.Hash();

    MovesEdgeVal cached{};
    int32_t fastMoves = 0;
    uint8_t fastReset = 0;
    if (slot->movesLeft.Find(slot->slotGen, key, h, &cached) &&
        EvalMovesEdge(cached, parentMoves, &fastMoves, &fastReset)) {
        ++slot->cntMovesLeft.hits;
        if (ConsumeVerifyBudget()) {
            slot->inVerify = true;
            g_origComputeMoves(tradeMgr, parentNode, childNode, userData, pf);
            slot->inVerify = false;
            const int32_t actualMoves = RdI32(pf, kOffPfMovesOut);
            const uint8_t actualReset = RdU8(pf, kOffPfDidReset);
            if (actualMoves != fastMoves || (actualReset != 0) != (fastReset != 0)) {
                ++slot->cntMovesLeft.mismatches;
                return;
            }
        }
        WrPtr(pf, kOffPfLastParent, parentNode);
        WrPtr(pf, kOffPfLastChild, childNode);
        WrI32(pf, kOffPfMovesOut, fastMoves);
        WrU8(pf, kOffPfDidReset, fastReset);
        return;
    }

    ++slot->cntMovesLeft.misses;
    g_origComputeMoves(tradeMgr, parentNode, childNode, userData, pf);

    const int32_t outMoves = RdI32(pf, kOffPfMovesOut);
    const uint8_t didReset = RdU8(pf, kOffPfDidReset);
    slot->movesLeft.Insert(slot->slotGen, key, h,
                           ClassifyMovesResult(parentMoves, outMoves, didReset));
}

static void __fastcall Detour_TradePFComputeMoves(void* tradeMgr, void* parentNode,
                                                  void* childNode, void* userData, void* pf) {
    if (__builtin_expect(g_batchDepth.load(std::memory_order_relaxed) == 0, 1)) {
        g_origComputeMoves(tradeMgr, parentNode, childNode, userData, pf);
        return;
    }
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) || !pf, 0)) {
        g_origComputeMoves(tradeMgr, parentNode, childNode, userData, pf);
        return;
    }
    ComputeMovesWithSlot(g_pool.Find(reinterpret_cast<uintptr_t>(pf)),
                         tradeMgr, parentNode, childNode, userData, pf);
}

static int32_t __fastcall Detour_TradePFCanEnter(void* tradeMgr, void* parentNode,
                                                 void* childNode, int32_t arg4,
                                                 void* userData, void* pf) {
    if (__builtin_expect(g_batchDepth.load(std::memory_order_relaxed) == 0, 1)) {
        return g_origCanEnter(tradeMgr, parentNode, childNode, arg4, userData, pf);
    }
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) || !parentNode || !childNode || !pf, 0)) {
        return g_origCanEnter(tradeMgr, parentNode, childNode, arg4, userData, pf);
    }

    TradePfCache* slot = g_pool.Find(reinterpret_cast<uintptr_t>(pf));
    if (!slot || slot->slotGen == 0 || slot->inVerify) {
        return g_origCanEnter(tradeMgr, parentNode, childNode, arg4, userData, pf);
    }

    const int16_t px = RdI16(parentNode, kOffNodeX);
    const int16_t py = RdI16(parentNode, kOffNodeY);
    const int16_t cx = RdI16(childNode, kOffNodeX);
    const int16_t cy = RdI16(childNode, kOffNodeY);
    const int32_t destX = RdI32(pf, kOffPfDestX);
    const int32_t destY = RdI32(pf, kOffPfDestY);
    const uint8_t destMatch = (cx == destX || cy == destY) ? 1u : 0u;
    const uint8_t baseFlags = static_cast<uint8_t>(
        (RdU8(pf, kOffPfIsMajor) != 0 ? 2u : 0u) |
        (RdU8(pf, kOffPfCanEmbark) != 0 ? 4u : 0u));
    const int32_t playerId = RdI32(pf, kOffPfPlayerId);

    // Direct-indexed O(1) flat array fast path (~96% of edges inside CacheRoutesForCity!)
    TradePfFlatTables* ft = FlatForSlot(slot);
    if (__builtin_expect(destMatch == 0 && ft && ft->flatGen != 0, 1)) {
        const uint64_t meta = static_cast<uint64_t>(static_cast<uint32_t>(playerId)) |
                              (static_cast<uint64_t>(baseFlags) << 32) | (1ULL << 63);
        if (ft->canEnterMeta == 0) ft->canEnterMeta = meta;
        int32_t mapW = 0, plotCount = 0;
        if (__builtin_expect(ft->canEnterMeta == meta && ReadMapDims(tradeMgr, mapW, plotCount), 1)) {
            const int32_t eIdx = FastEdgeIndex(px, py, cx, cy, mapW, plotCount);
            if (__builtin_expect(eIdx >= 0, 1)) {
                FlatCanEnterEntry& e = ft->canEnter[eIdx];
                if (e.gen == ft->flatGen) {
                    ++slot->cntCanEnter.hits;
                    const CanEnterVal cached = e.val;
                    const uint8_t orig50 = RdU8(childNode, kOffNodeFlag50);
                    const uint8_t orig51 = RdU8(childNode, kOffNodeFlag51);
                    const uint8_t orig52 = RdU8(childNode, kOffNodeFlag52);
                    const uint8_t new50 = static_cast<uint8_t>((orig50 & ~kMaskChild50) | cached.b50);
                    const uint8_t new51 = static_cast<uint8_t>((orig51 & ~kMaskChild51) | cached.b51);
                    const uint8_t new52 = static_cast<uint8_t>((orig52 & ~kMaskChild52) | cached.b52);
                    WrU8(childNode, kOffNodeFlag50, new50);
                    WrU8(childNode, kOffNodeFlag51, new51);
                    WrU8(childNode, kOffNodeFlag52, new52);
                    int32_t fastRet = 0;
                    if (cached.staticPassable != 0) {
                        ComputeMovesWithSlot(slot, tradeMgr, parentNode, childNode, userData, pf);
                        fastRet = (RdI32(pf, kOffPfMovesOut) >= 0) ? 1 : 0;
                    }
                    if (ConsumeVerifyBudget()) {
                        void* savedLastP = RdPtr(pf, kOffPfLastParent);
                        void* savedLastC = RdPtr(pf, kOffPfLastChild);
                        int32_t savedMoves = RdI32(pf, kOffPfMovesOut);
                        uint8_t savedReset = RdU8(pf, kOffPfDidReset);
                        WrU8(childNode, kOffNodeFlag50, orig50);
                        WrU8(childNode, kOffNodeFlag51, orig51);
                        WrU8(childNode, kOffNodeFlag52, orig52);
                        WrPtr(pf, kOffPfLastParent, nullptr);
                        WrPtr(pf, kOffPfLastChild, nullptr);
                        slot->inVerify = true;
                        const int32_t actualRet = g_origCanEnter(tradeMgr, parentNode, childNode,
                                                                 arg4, userData, pf);
                        slot->inVerify = false;
                        const bool flagDiff =
                            ((RdU8(childNode, kOffNodeFlag50) & kMaskChild50) != (new50 & kMaskChild50)) ||
                            ((RdU8(childNode, kOffNodeFlag51) & kMaskChild51) != (new51 & kMaskChild51)) ||
                            ((RdU8(childNode, kOffNodeFlag52) & kMaskChild52) != (new52 & kMaskChild52));
                        if (actualRet != fastRet || flagDiff) {
                            ++slot->cntCanEnter.mismatches;
                            return actualRet;
                        }
                        if (cached.staticPassable == 0) {
                            WrPtr(pf, kOffPfLastParent, savedLastP);
                            WrPtr(pf, kOffPfLastChild, savedLastC);
                            WrI32(pf, kOffPfMovesOut, savedMoves);
                            WrU8(pf, kOffPfDidReset, savedReset);
                        }
                    }
                    return fastRet;
                }
                ++slot->cntCanEnter.misses;
                slot->sawComputeMoves = false;
                const int32_t res = g_origCanEnter(tradeMgr, parentNode, childNode, arg4, userData, pf);
                e.val = CanEnterVal{
                    static_cast<uint8_t>(RdU8(childNode, kOffNodeFlag50) & kMaskChild50),
                    static_cast<uint8_t>(RdU8(childNode, kOffNodeFlag51) & kMaskChild51),
                    static_cast<uint8_t>(RdU8(childNode, kOffNodeFlag52) & kMaskChild52),
                    static_cast<uint8_t>(slot->sawComputeMoves ? 1u : 0u)
                };
                e.gen = ft->flatGen;
                return res;
            }
        }
    }

    const uint8_t flags = static_cast<uint8_t>(destMatch | baseFlags);
    const CanEnterKey key{playerId, px, py, cx, cy, flags};
    const uint64_t h = key.Hash();

    CanEnterVal cached{};
    if (slot->canEnter.Find(slot->slotGen, key, h, &cached)) {
        ++slot->cntCanEnter.hits;

        const uint8_t orig50 = RdU8(childNode, kOffNodeFlag50);
        const uint8_t orig51 = RdU8(childNode, kOffNodeFlag51);
        const uint8_t orig52 = RdU8(childNode, kOffNodeFlag52);

        const uint8_t new50 = static_cast<uint8_t>((orig50 & ~kMaskChild50) | (cached.b50 & kMaskChild50));
        const uint8_t new51 = static_cast<uint8_t>((orig51 & ~kMaskChild51) | (cached.b51 & kMaskChild51));
        const uint8_t new52 = static_cast<uint8_t>((orig52 & ~kMaskChild52) | (cached.b52 & kMaskChild52));

        WrU8(childNode, kOffNodeFlag50, new50);
        WrU8(childNode, kOffNodeFlag51, new51);
        WrU8(childNode, kOffNodeFlag52, new52);

        int32_t fastRet = 0;
        if (cached.staticPassable != 0) {
            ComputeMovesWithSlot(slot, tradeMgr, parentNode, childNode, userData, pf);
            fastRet = (RdI32(pf, kOffPfMovesOut) >= 0) ? 1 : 0;
        }

        if (ConsumeVerifyBudget()) {
            void* savedLastP = RdPtr(pf, kOffPfLastParent);
            void* savedLastC = RdPtr(pf, kOffPfLastChild);
            int32_t savedMoves = RdI32(pf, kOffPfMovesOut);
            uint8_t savedReset = RdU8(pf, kOffPfDidReset);

            WrU8(childNode, kOffNodeFlag50, orig50);
            WrU8(childNode, kOffNodeFlag51, orig51);
            WrU8(childNode, kOffNodeFlag52, orig52);
            WrPtr(pf, kOffPfLastParent, nullptr);
            WrPtr(pf, kOffPfLastChild, nullptr);

            slot->inVerify = true;
            const int32_t actualRet = g_origCanEnter(tradeMgr, parentNode, childNode,
                                                     arg4, userData, pf);
            slot->inVerify = false;

            const bool flagDiff =
                ((RdU8(childNode, kOffNodeFlag50) & kMaskChild50) != (new50 & kMaskChild50)) ||
                ((RdU8(childNode, kOffNodeFlag51) & kMaskChild51) != (new51 & kMaskChild51)) ||
                ((RdU8(childNode, kOffNodeFlag52) & kMaskChild52) != (new52 & kMaskChild52));
            if (actualRet != fastRet || flagDiff) {
                ++slot->cntCanEnter.mismatches;
                return actualRet;
            }
            if (cached.staticPassable == 0) {
                WrPtr(pf, kOffPfLastParent, savedLastP);
                WrPtr(pf, kOffPfLastChild, savedLastC);
                WrI32(pf, kOffPfMovesOut, savedMoves);
                WrU8(pf, kOffPfDidReset, savedReset);
            }
        }
        return fastRet;
    }

    ++slot->cntCanEnter.misses;
    slot->sawComputeMoves = false;
    const int32_t res = g_origCanEnter(tradeMgr, parentNode, childNode, arg4, userData, pf);

    const CanEnterVal val{
        static_cast<uint8_t>(RdU8(childNode, kOffNodeFlag50) & kMaskChild50),
        static_cast<uint8_t>(RdU8(childNode, kOffNodeFlag51) & kMaskChild51),
        static_cast<uint8_t>(RdU8(childNode, kOffNodeFlag52) & kMaskChild52),
        static_cast<uint8_t>(slot->sawComputeMoves ? 1u : 0u)
    };
    slot->canEnter.Insert(slot->slotGen, key, h, val);
    return res;
}

static int32_t* __fastcall Detour_TradePFGetCost(void* tradeMgr, int32_t* outCost,
                                                 void* parentNode, void* childNode,
                                                 int32_t flags, void* userData, void* pf) {
    if (__builtin_expect(g_batchDepth.load(std::memory_order_relaxed) == 0, 1)) {
        return g_origGetCost(tradeMgr, outCost, parentNode, childNode, flags, userData, pf);
    }
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) || !outCost || !parentNode || !childNode || !pf, 0)) {
        return g_origGetCost(tradeMgr, outCost, parentNode, childNode, flags, userData, pf);
    }

    TradePfCache* slot = g_pool.Find(reinterpret_cast<uintptr_t>(pf));
    if (!slot || slot->slotGen == 0 || slot->inVerify) {
        return g_origGetCost(tradeMgr, outCost, parentNode, childNode, flags, userData, pf);
    }

    // Ensure pf->0x1b8..0x1cc reflects (parentNode, childNode) exactly as vanilla 0x392dac does.
    if (RdPtr(pf, kOffPfLastParent) != parentNode || RdPtr(pf, kOffPfLastChild) != childNode) {
        ComputeMovesWithSlot(slot, tradeMgr, parentNode, childNode, userData, pf);
    }

    const int16_t px = RdI16(parentNode, kOffNodeX);
    const int16_t py = RdI16(parentNode, kOffNodeY);
    const int16_t cx = RdI16(childNode, kOffNodeX);
    const int16_t cy = RdI16(childNode, kOffNodeY);
    const int32_t bestRoute = RdI32(pf, kOffPfBestRoute);
    const uint8_t didReset = RdU8(pf, kOffPfDidReset) != 0 ? 1u : 0u;

    // Direct-indexed O(1) flat array fast path (~98% of edges inside CacheRoutesForCity!)
    TradePfFlatTables* ft = FlatForSlot(slot);
    if (__builtin_expect(didReset == 0 && ft && ft->flatGen != 0, 1)) {
        const uint64_t meta = static_cast<uint64_t>(static_cast<uint32_t>(bestRoute)) | (1ULL << 63);
        if (ft->costMeta == 0) ft->costMeta = meta;
        int32_t mapW = 0, plotCount = 0;
        if (__builtin_expect(ft->costMeta == meta && ReadMapDims(tradeMgr, mapW, plotCount), 1)) {
            const int32_t eIdx = FastEdgeIndex(px, py, cx, cy, mapW, plotCount);
            if (__builtin_expect(eIdx >= 0, 1)) {
                FlatCostEntry& e = ft->cost[eIdx];
                if (e.gen == ft->flatGen) {
                    ++slot->cntGetCost.hits;
                    if (ConsumeVerifyBudget()) {
                        int32_t actualCost = 0;
                        slot->inVerify = true;
                        g_origGetCost(tradeMgr, &actualCost, parentNode, childNode, flags, userData, pf);
                        slot->inVerify = false;
                        if (actualCost != e.cost) {
                            ++slot->cntGetCost.mismatches;
                            *outCost = actualCost;
                            return outCost;
                        }
                    }
                    *outCost = e.cost;
                    return outCost;
                }
                ++slot->cntGetCost.misses;
                int32_t* ret = g_origGetCost(tradeMgr, outCost, parentNode, childNode, flags, userData, pf);
                e.cost = *outCost;
                e.gen = ft->flatGen;
                return ret;
            }
        }
    }

    const GetCostKey key{px, py, cx, cy, bestRoute, didReset};
    const uint64_t h = key.Hash();

    int32_t cached = 0;
    if (slot->getCost.Find(slot->slotGen, key, h, &cached)) {
        ++slot->cntGetCost.hits;
        if (ConsumeVerifyBudget()) {
            int32_t actualCost = 0;
            slot->inVerify = true;
            g_origGetCost(tradeMgr, &actualCost, parentNode, childNode, flags, userData, pf);
            slot->inVerify = false;
            if (actualCost != cached) {
                ++slot->cntGetCost.mismatches;
                *outCost = actualCost;
                return outCost;
            }
        }
        *outCost = cached;
        return outCost;
    }

    ++slot->cntGetCost.misses;
    int32_t* ret = g_origGetCost(tradeMgr, outCost, parentNode, childNode, flags, userData, pf);
    slot->getCost.Insert(slot->slotGen, key, h, *outCost);
    return ret;
}

class TradePathFastModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "Lock-free per-batch/per-search memoization for Trade::Pathfinder callbacks";
    }
    ModuleDomain Domain() const override { return ModuleDomain::GameCore; }
    int Priority() const override { return 36; }  // Runs before opt-in Profiler (Priority 95).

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
        ok &= VerifyPrologue(ctx.image, kP_TP_CacheRoutesForCity, &f);
        ok &= VerifyPrologue(ctx.image, kP_TP_InitSearch, &f);
        ok &= VerifyPrologue(ctx.image, kP_TP_CanEnter, &f);
        ok &= VerifyPrologue(ctx.image, kP_TP_GetCost, &f);
        ok &= VerifyPrologue(ctx.image, kP_TP_ComputeMovesLeft, &f);
        ok &= VerifyPrologue(ctx.image, kP_TP_GetTunnelCount, &f);
        // Also verify map/plot layout anchors used by PlotHasCityAttributes.
        ok &= VerifyPrologue(ctx.image, kP_PlotGetIndex, &f);
        ok &= VerifyPrologue(ctx.image, kP_GetPlotUnchecked, &f);
        ok &= VerifyPrologue(ctx.image, kP_GetCityAttributes, &f);
        if (!ok) {
            failReason = "TradePathFast:" + f;
        }
        return ok;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        g_pool.ResetAll();
        g_nextFlatSlot.store(0, std::memory_order_relaxed);
        for (size_t i = 0; i < 32; ++i) g_pool.slots[i].flatIndex = 0xFFFFFFFFu;
        g_batchDepth.store(0, std::memory_order_relaxed);
        g_batchGen.store(1, std::memory_order_relaxed);

        std::string reason;
        bool okScope = true;
        okScope &= ctx.mux->InstallExclusive(
            ctx.image.MutPtr(kPrologues[kP_TP_CacheRoutesForCity].rva),
            reinterpret_cast<void*>(&Detour_CacheRoutesForCity),
            reinterpret_cast<void**>(&g_origCacheRoutes), kMod, &reason);
        okScope &= ctx.mux->InstallExclusive(
            ctx.image.MutPtr(kPrologues[kP_TP_InitSearch].rva),
            reinterpret_cast<void*>(&Detour_TradePFInitSearch),
            reinterpret_cast<void**>(&g_origInitSearch), kMod, &reason);
        if (!okScope) {
            detail = "scope hook failed: " + reason;
            return ModuleStatus::Yielded;
        }

        // ComputeMovesLeft MUST be hooked for CanEnter static-passability detection and GetCost sync.
        if (!ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_TP_ComputeMovesLeft].rva),
                reinterpret_cast<void*>(&Detour_TradePFComputeMoves),
                reinterpret_cast<void**>(&g_origComputeMoves), kMod, &reason)) {
            detail = "ComputeMovesLeft hook failed: " + reason;
            return ModuleStatus::Yielded;
        }

        int hooked = 1;  // ComputeMovesLeft
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_TP_CanEnter].rva),
                reinterpret_cast<void*>(&Detour_TradePFCanEnter),
                reinterpret_cast<void**>(&g_origCanEnter), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_TP_GetCost].rva),
                reinterpret_cast<void*>(&Detour_TradePFGetCost),
                reinterpret_cast<void**>(&g_origGetCost), kMod, &reason)) {
            ++hooked;
        }
        if (ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_TP_GetTunnelCount].rva),
                reinterpret_cast<void*>(&Detour_TradePFGetTunnel),
                reinterpret_cast<void**>(&g_origGetTunnel), kMod, &reason)) {
            ++hooked;
        }

        g_active.store(true, std::memory_order_release);

        char buf[96];
        snprintf(buf, sizeof buf, "active (%d/4 trade PF caches, Verify=%d)", hooked, g_cfgVerify);
        detail = buf;
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        g_active.store(false, std::memory_order_release);
        for (size_t i = 0; i < 32; ++i) {
            g_stats.tunnelCount.Merge(g_pool.slots[i].cntTunnel);
            g_stats.canEnter.Merge(g_pool.slots[i].cntCanEnter);
            g_stats.movesLeft.Merge(g_pool.slots[i].cntMovesLeft);
            g_stats.getCost.Merge(g_pool.slots[i].cntGetCost);
        }
        g_pool.ResetAll();

        if (!g_log) return;
        const uint64_t sb = g_stats.searchesBatch.load(std::memory_order_relaxed);
        const uint64_t ss = g_stats.searchesStandalone.load(std::memory_order_relaxed);
        if (sb + ss == 0) return;

        auto logOne = [](const char* label, const CacheCounter& c) {
            const uint64_t h = c.hits.load(std::memory_order_relaxed);
            const uint64_t m = c.misses.load(std::memory_order_relaxed);
            const uint64_t b = c.bypass.load(std::memory_order_relaxed);
            const uint64_t mm = c.mismatches.load(std::memory_order_relaxed);
            const uint64_t tot = h + m;
            const double pct = tot > 0 ? (100.0 * static_cast<double>(h) / static_cast<double>(tot)) : 0.0;
            g_log->ModuleFileLine(kMod,
                "  %-18s hits=%llu misses=%llu (%.1f%% hit) bypass=%llu mismatch=%llu",
                label,
                static_cast<unsigned long long>(h),
                static_cast<unsigned long long>(m),
                pct,
                static_cast<unsigned long long>(b),
                static_cast<unsigned long long>(mm));
        };

        g_log->ModuleSay(kMod, "summary: batches=%llu batchSearches=%llu standaloneSearches=%llu poolFull=%llu",
            static_cast<unsigned long long>(g_stats.batches.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(sb),
            static_cast<unsigned long long>(ss),
            static_cast<unsigned long long>(g_stats.poolFull.load(std::memory_order_relaxed)));
        logOne("TunnelCount",      g_stats.tunnelCount);
        logOne("CanEnter",         g_stats.canEnter);
        logOne("ComputeMovesLeft", g_stats.movesLeft);
        logOne("GetCost",          g_stats.getCost);
    }

    void OnProcessExit() noexcept override {
        g_active.store(false, std::memory_order_relaxed);
    }
};

REGISTER_GAMECORE_PERF_MODULE(TradePathFastModule);

}  // namespace
}  // namespace civ6perf::trade_path_fast
