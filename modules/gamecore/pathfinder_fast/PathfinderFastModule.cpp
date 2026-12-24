// PathfinderFastModule - O(dirty) node-flag reset + O(log N) ChunkedOpenSet
// for Pathfinder::Instance in GameCore_XP2_FinalRelease.dll.
//
// Strictly behavior-preserving (AffectsSavedGames=0):
//   - Eliminates the O(W * H) full-map flag sweep (615 KiB cache thrash on Huge maps)
//     executed on every non-reused GeneratePath call (0x05817c..0x0581ce).
//   - Replaces the O(N) sorted doubly-linked open list (AddToOpen @ 0x057970,
//     PopBestOpen @ 0x058450, UpdateOpen @ 0x0590b0) with an L1-cache-friendly
//     O(log N) ChunkedOpenSet preserving 100% bit-identical tie-breaking order.
//   - Lock-free hot path (atomic open-addressed instance registry), zero background
//     threads, zero static destructors.

#ifndef CIV6_PLUGIN_GAMECORE
#define CIV6_PLUGIN_GAMECORE
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "../GameCoreTargets.h"
#include "PathfinderFastCore.h"

#include <atomic>
#include <cstdio>
#include <string>

namespace civ6perf::pathfinder_fast {

namespace {

using namespace civ6perf::gamecore;

typedef bool(__fastcall* FnGeneratePath)(PFInstance* self, int32_t startX, int32_t startY,
                                         int32_t destX, int32_t destY, int32_t info, bool bReuse);
typedef void(__fastcall* FnCreateChildren)(PFInstance* self, PFNode* parent);
typedef void(__fastcall* FnAddToOpen)(PFInstance* self, PFNode* node);
typedef PFNode*(__fastcall* FnPopBestOpen)(PFInstance* self);
typedef void(__fastcall* FnUpdateOpen)(PFInstance* self, PFNode* node);
typedef void(__fastcall* FnFreeNodes)(PFInstance* self);
typedef int32_t(__fastcall* FnStep)(PFInstance* self);
typedef void(__fastcall* FnLinkChild)(PFInstance* self, PFNode* parent, PFNode* child);

typedef void(__fastcall* FnPrePostSearch)(void* ctx, void* userData, PFInstance* pf);
typedef int32_t(__fastcall* FnDestValid)(void* ctx, int32_t destX, int32_t destY, void* userData, PFInstance* pf);
typedef int32_t(__fastcall* FnHeuristic)(void* ctx, int32_t sx, int32_t sy, int32_t dx, int32_t dy, int32_t* pInfo);
typedef int32_t(__fastcall* FnValidFunc)(void* ctx, PFNode* parent, PFNode* child, int32_t zero, void* userData, PFInstance* pf);
typedef int32_t(__fastcall* FnNodeUpdateFunc)(void* ctx, PFNode* parent, PFNode* child, int32_t action, void* userData, PFInstance* pf);
typedef int32_t(__fastcall* FnOpenCloseFunc)(void* ctx, PFNode* refNode, PFNode* node, int32_t action, void* userData, PFInstance* pf);
typedef int32_t(__fastcall* FnNumJumpNodes)(void* ctx, PFNode* parent, PFInstance* pf);
typedef int32_t(__fastcall* FnGetJumpNode)(void* ctx, PFNode* parent, int32_t idx, int32_t* outX, int32_t* outY, PFInstance* pf);

static constexpr const char* kMod = "PathfinderFast";

static Logger* g_log = nullptr;
static bool g_cfgEnable = true;
static bool g_cfgFastReset = true;
static bool g_cfgFastOpenSet = true;

static FnGeneratePath   g_origGeneratePath = nullptr;
static FnCreateChildren g_origCreateChildren = nullptr;
static FnAddToOpen      g_origAddToOpen = nullptr;
static FnPopBestOpen    g_origPopBestOpen = nullptr;
static FnUpdateOpen     g_origUpdateOpen = nullptr;
static FnFreeNodes      g_origFreeNodes = nullptr;
static FnStep           g_fnStep = nullptr;
static FnLinkChild      g_fnLinkChild = nullptr;

// Trivially destructible global registry & counters (zero atexit destructors).
static InstanceRegistry<1024> g_registry{};

struct PodPfStats {
    std::atomic<uint64_t> searches{0};
    std::atomic<uint64_t> reusedSearches{0};
    std::atomic<uint64_t> fastResets{0};
    std::atomic<uint64_t> fullSweeps{0};
    std::atomic<uint64_t> dirtyNodesCleared{0};
    std::atomic<uint64_t> tilesSkippedByDirty{0};
    std::atomic<uint64_t> openAdds{0};
    std::atomic<uint64_t> openPops{0};
    std::atomic<uint64_t> openUpdates{0};
    std::atomic<uint64_t> registryMisses{0};
};

static PodPfStats g_stats{};

inline void CallPostSearch(PFInstance* pf) {
    if (pf->postSearch.IsSet()) {
        reinterpret_cast<FnPrePostSearch>(pf->postSearch.fn)(pf->postSearch.ctx, pf->userData, pf);
    }
}

inline void CallOpenClose(PFInstance* pf, PFNode* refNode, PFNode* node, int32_t action) {
    if (pf->openClose.IsSet()) {
        reinterpret_cast<FnOpenCloseFunc>(pf->openClose.fn)(
            pf->openClose.ctx, refNode, node, action, pf->userData, pf);
    }
}

inline void FullSweepClearBit0(PFInstance* pf) noexcept {
    if (!pf->nodes) return;
    const int32_t w = pf->width;
    const int32_t h = pf->height;
    for (int32_t x = 0; x < w; ++x) {
        PFNode* col = pf->nodes[x];
        for (int32_t y = 0; y < h; ++y) {
            col[y].flags &= static_cast<uint8_t>(~1u);
        }
    }
}

static void __fastcall Detour_FreeNodes(PFInstance* self) {
    if (self) {
        if (InstanceState* st = g_registry.Find(self)) {
            st->ResetOnFreeNodes();
        }
    }
    g_origFreeNodes(self);
}

static void __fastcall Detour_AddToOpen(PFInstance* self, PFNode* node) {
    if (!g_cfgFastOpenSet || !self || !node) {
        g_origAddToOpen(self, node);
        return;
    }
    InstanceState* st = g_registry.GetOrCreate(self);
    if (!st) {
        g_stats.registryMisses.fetch_add(1, std::memory_order_relaxed);
        g_origAddToOpen(self, node);
        return;
    }

    PFNode* refNode = nullptr;
    int32_t action = 0;
    if (!st->openSet.Add(node, &refNode, &action)) {
        // Should never happen unless process is out of memory.
        g_origAddToOpen(self, node);
        return;
    }
    self->openHead = st->openSet.HeadNode();
    self->openTail = st->openSet.TailNode();
    g_stats.openAdds.fetch_add(1, std::memory_order_relaxed);

    // Invoke m_pOpenCloseFunc AFTER openSet is consistent (it may re-enter AddToOpen
    // for secondary turn-boundary nodes, e.g. 0x1801a9e70).
    CallOpenClose(self, refNode, node, action);
}

static PFNode* __fastcall Detour_PopBestOpen(PFInstance* self) {
    if (!g_cfgFastOpenSet || !self) {
        return g_origPopBestOpen(self);
    }
    InstanceState* st = g_registry.Find(self);
    if (!st) {
        return g_origPopBestOpen(self);
    }

    PFNode* best = st->openSet.PopFront();
    if (!best) {
        self->openHead = nullptr;
        self->openTail = nullptr;
        return nullptr;
    }
    self->openHead = st->openSet.HeadNode();
    self->openTail = st->openSet.TailNode();
    g_stats.openPops.fetch_add(1, std::memory_order_relaxed);

    // Exact vanilla PopBestOpen sequence (0x05849b..0x05852f):
    CallOpenClose(self, nullptr, best, 2);

    best->listState = 1;
    PFNode* oldClosed = self->closedHead;
    best->next = oldClosed;
    if (oldClosed) {
        oldClosed->prev = best;
    }
    self->closedHead = best;

    CallOpenClose(self, nullptr, best, 3);
    return best;
}

static void __fastcall Detour_UpdateOpen(PFInstance* self, PFNode* node) {
    if (!g_cfgFastOpenSet || !self || !node) {
        g_origUpdateOpen(self, node);
        return;
    }
    InstanceState* st = g_registry.Find(self);
    if (!st) {
        g_origUpdateOpen(self, node);
        return;
    }

    st->openSet.Update(node);
    self->openHead = st->openSet.HeadNode();
    self->openTail = st->openSet.TailNode();
    g_stats.openUpdates.fetch_add(1, std::memory_order_relaxed);
}

static void __fastcall Detour_CreateChildren(PFInstance* self, PFNode* parent) {
    if (!g_cfgFastReset || !self || !parent) {
        g_origCreateChildren(self, parent);
        return;
    }
    InstanceState* st = g_registry.Find(self);
    if (!st || !st->dirty.tracked) {
        g_origCreateChildren(self, parent);
        return;
    }

    const int32_t w = self->width;
    const int32_t h = self->height;
    const int32_t py = static_cast<int32_t>(parent->y);
    const int32_t baseX = static_cast<int32_t>(parent->x) - HexFloorDiv2(py);
    const bool hasValid = self->valid.IsSet();
    auto validFn = reinterpret_cast<FnValidFunc>(self->valid.fn);
    PFNode** cols = self->nodes;

    for (int dir = 0; dir < 6; ++dir) {
        int32_t ny = py + kHexDy[dir];
        if (self->wrapY) {
            ny = WrapCoord(ny, h);
        }
        int32_t nx = baseX + kHexDx[dir] + HexFloorDiv2(ny);
        if (self->wrapX) {
            nx = WrapCoord(nx, w);
        }
        if (nx >= 0 && nx < w && ny >= 0 && ny < h) {
            PFNode* child = &cols[nx][ny];
            int32_t ok = 1;
            if (hasValid) {
                const bool wasClean = (child->flags & 1u) == 0;
                ok = validFn(self->valid.ctx, parent, child, 0, self->userData, self);
                if (wasClean && (child->flags & 1u) != 0) {
                    st->dirty.Push(child);
                }
            }
            if (static_cast<int32_t>(static_cast<uint32_t>(ok) << 8) > 0) {
                g_fnLinkChild(self, parent, child);
            }
        }
        if (self->abortFlag != 0) break;
    }

    // Jump nodes (airports, mountain tunnels, canals) — exact match to 0x057ed4..0x057fe7.
    if (self->numJumpNodes.IsSet() && self->getJumpNode.IsSet() && self->abortFlag == 0) {
        auto numFn = reinterpret_cast<FnNumJumpNodes>(self->numJumpNodes.fn);
        auto getFn = reinterpret_cast<FnGetJumpNode>(self->getJumpNode.fn);
        const int32_t count = numFn(self->numJumpNodes.ctx, parent, self);
        for (int32_t i = 0; i < count; ++i) {
            int32_t jx = 0, jy = 0;
            getFn(self->getJumpNode.ctx, parent, i, &jx, &jy, self);
            if (jx >= 0 && jx < w && jy >= 0 && jy < h) {
                PFNode* child = &cols[jx][jy];
                int32_t ok = 1;
                if (hasValid) {
                    const bool wasClean = (child->flags & 1u) == 0;
                    ok = validFn(self->valid.ctx, parent, child, 0, self->userData, self);
                    if (wasClean && (child->flags & 1u) != 0) {
                        st->dirty.Push(child);
                    }
                }
                if (static_cast<int32_t>(static_cast<uint32_t>(ok) << 8) > 0) {
                    g_fnLinkChild(self, parent, child);
                }
            }
            if (self->abortFlag != 0) break;
        }
    }
}

static bool __fastcall Detour_GeneratePath(PFInstance* self, int32_t startX, int32_t startY,
                                           int32_t destX, int32_t destY, int32_t info, bool bReuse) {
    if (!self) return false;
    InstanceState* st = g_registry.GetOrCreate(self);
    if (!st) {
        g_stats.registryMisses.fetch_add(1, std::memory_order_relaxed);
        return g_origGeneratePath(self, startX, startY, destX, destY, info, bReuse);
    }

    g_stats.searches.fetch_add(1, std::memory_order_relaxed);

    // Exact vanilla reuse eligibility check (0x058018..0x058056).
    const bool reuse = (self->forceReset == 0 &&
                        self->startX == startX &&
                        self->startY == startY &&
                        self->info == info &&
                        bReuse);

    self->destY = destY;
    self->destX = destX;
    self->startX = startX;
    self->startY = startY;
    self->info = info;

    if (self->preSearch.IsSet()) {
        reinterpret_cast<FnPrePostSearch>(self->preSearch.fn)(self->preSearch.ctx, self->userData, self);
    }

    if (startX < 0 || startX >= self->width || startY < 0 || startY >= self->height) {
        CallPostSearch(self);
        return false;
    }

    if (reuse) {
        g_stats.reusedSearches.fetch_add(1, std::memory_order_relaxed);
    } else {
        // 1. Reset open list.
        if (g_cfgFastOpenSet) {
            st->openSet.ResetAllNodesAndClear();
            self->openHead = nullptr;
            self->openTail = nullptr;
        } else {
            while (PFNode* cur = self->openHead) {
                PFNode* nxt = cur->next;
                ResetNodeFields(cur);
                self->openHead = nxt;
            }
        }

        // 2. Reset closed list.
        while (PFNode* cur = self->closedHead) {
            PFNode* nxt = cur->next;
            ResetNodeFields(cur);
            self->closedHead = nxt;
        }

        // 3. Clear bit 0 of node->flags across grid (O(dirty) vs O(W*H)).
        if (g_cfgFastReset && st->dirty.tracked) {
            const uint32_t cleared = st->dirty.ClearAllFlags();
            g_stats.fastResets.fetch_add(1, std::memory_order_relaxed);
            g_stats.dirtyNodesCleared.fetch_add(cleared, std::memory_order_relaxed);
            const uint64_t mapTiles = static_cast<uint64_t>(self->width) * static_cast<uint64_t>(self->height);
            if (mapTiles > cleared) {
                g_stats.tilesSkippedByDirty.fetch_add(mapTiles - cleared, std::memory_order_relaxed);
            }
        } else {
            FullSweepClearBit0(self);
            st->dirty.count = 0;
            if (g_cfgFastReset) {
                st->dirty.tracked = true;
            }
            g_stats.fullSweeps.fetch_add(1, std::memory_order_relaxed);
        }

        self->bestNode = nullptr;
        self->propStackCount = 0;
        self->forceReset = 0;
        self->abortFlag = 0;

        // 4. Initialize start node (exact match to 0x0581f3..0x05834a).
        PFNode* startNode = &self->nodes[startX][startY];
        ResetNodeFields(startNode);

        if (self->heuristic.IsSet()) {
            int32_t hParam = -256;  // 0xffffff00 (exact constant at 0x05826b)
            const int32_t hVal = reinterpret_cast<FnHeuristic>(self->heuristic.fn)(
                self->heuristic.ctx, self->startX, self->startY, self->destX, self->destY, &hParam);
            startNode->h = hVal;
            const int32_t hScaled = static_cast<int32_t>(static_cast<uint32_t>(hVal) << 8);
            startNode->f = SatAdd32(startNode->g, hScaled);
        } else {
            startNode->h = 0;
            startNode->f = 0;
        }

        if (g_cfgFastOpenSet) {
            st->openSet.PushSingle(startNode);
            self->openHead = startNode;
            self->openTail = startNode;
        } else {
            self->openHead = startNode;
            self->openTail = startNode;
        }

        CallOpenClose(self, nullptr, startNode, 1);

        if (self->valid.IsSet()) {
            const bool wasClean = (startNode->flags & 1u) == 0;
            reinterpret_cast<FnValidFunc>(self->valid.fn)(
                self->valid.ctx, nullptr, startNode, 0, self->userData, self);
            if (g_cfgFastReset && st->dirty.tracked && wasClean && (startNode->flags & 1u) != 0) {
                st->dirty.Push(startNode);
            }
        }

        if (self->nodeUpdate.IsSet()) {
            reinterpret_cast<FnNodeUpdateFunc>(self->nodeUpdate.fn)(
                self->nodeUpdate.ctx, nullptr, startNode, 0, self->userData, self);
        }
    }

    // 5. Destination validity check (0x05834a..0x05837c).
    if (self->destValid.IsSet()) {
        const int32_t ok = reinterpret_cast<FnDestValid>(self->destValid.fn)(
            self->destValid.ctx, destX, destY, self->userData, self);
        if (ok == 0) {
            CallPostSearch(self);
            return false;
        }
    }

    // 6. Fast hit if destination node is already closed from a reused search (0x05837c..0x0583f0).
    if (self->destX >= 0 && self->destX < self->width &&
        self->destY >= 0 && self->destY < self->height) {
        PFNode* destNode = &self->nodes[self->destX][self->destY];
        if (destNode->listState == 1) {
            self->bestNode = destNode;
            CallPostSearch(self);
            return true;
        }
    }

    // 7. Main A* Step loop (0x0583f2..0x058403).
    int32_t stepRc = 0;
    do {
        stepRc = g_fnStep(self);
    } while (stepRc == 0);

    CallPostSearch(self);
    return stepRc != -1;
}

class PathfinderFastModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "O(dirty) Pathfinder flag reset + O(log N) ChunkedOpenSet with exact tie-breaking";
    }
    ModuleDomain Domain() const override { return ModuleDomain::GameCore; }
    int Priority() const override { return 30; }  // Runs before opt-in Profiler (Priority 95).

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgEnable = cfg.GetBool(kMod, "Enable", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_cfgFastReset = cfg.GetBool(kMod, "FastReset", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_cfgFastOpenSet = cfg.GetBool(kMod, "FastOpenSet", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
    }

    bool IsEnabled() const override {
        return g_cfgEnable && (g_cfgFastReset || g_cfgFastOpenSet);
    }

    bool VerifyTargets(const ModuleContext& ctx, std::string& failReason) override {
        if (!ctx.image.isGameCoreXP2) {
            failReason = "not GameCore_XP2";
            return false;
        }
        std::string f;
        bool ok = true;
        ok &= VerifyPrologue(ctx.image, kP_PF_GeneratePath, &f);
        ok &= VerifyPrologue(ctx.image, kP_PF_CreateChildren, &f);
        ok &= VerifyPrologue(ctx.image, kP_PF_AddToOpen, &f);
        ok &= VerifyPrologue(ctx.image, kP_PF_PopBestOpen, &f);
        ok &= VerifyPrologue(ctx.image, kP_PF_UpdateOpen, &f);
        ok &= VerifyPrologue(ctx.image, kP_PF_FreeNodes, &f);
        ok &= VerifyPrologue(ctx.image, kP_PF_Step, &f);
        ok &= VerifyPrologue(ctx.image, kP_PF_LinkChild, &f);
        ok &= VerifySite(ctx.image, "PF_ResetSweep", &f);
        ok &= VerifySite(ctx.image, "PF_HexTables", &f);
        ok &= VerifySite(ctx.image, "PF_HexDxData", &f);
        ok &= VerifySite(ctx.image, "PF_HexDyData", &f);
        ok &= VerifyRel(ctx.image, "PF_GenCallStep", &f);
        ok &= VerifyRel(ctx.image, "PF_StepCallPop", &f);
        ok &= VerifyRel(ctx.image, "PF_StepCallChildren", &f);
        ok &= VerifyRel(ctx.image, "PF_ChildCallLink1", &f);
        ok &= VerifyRel(ctx.image, "PF_ChildCallLink2", &f);
        ok &= VerifyRel(ctx.image, "PF_LinkCallAdd", &f);
        ok &= VerifyRel(ctx.image, "PF_LinkCallUpdate", &f);
        ok &= VerifyRel(ctx.image, "PF_UpdParCallUpdate", &f);
        if (!ok) {
            failReason = "Pathfinder:" + f;
        }
        return ok;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        g_fnStep      = reinterpret_cast<FnStep>(ctx.image.MutPtr(kPrologues[kP_PF_Step].rva));
        g_fnLinkChild = reinterpret_cast<FnLinkChild>(ctx.image.MutPtr(kPrologues[kP_PF_LinkChild].rva));

        std::string reason;
        bool okGen  = ctx.mux->InstallExclusive(
            ctx.image.MutPtr(kPrologues[kP_PF_GeneratePath].rva),
            reinterpret_cast<void*>(&Detour_GeneratePath),
            reinterpret_cast<void**>(&g_origGeneratePath), kMod, &reason);
        bool okFree = ctx.mux->InstallExclusive(
            ctx.image.MutPtr(kPrologues[kP_PF_FreeNodes].rva),
            reinterpret_cast<void*>(&Detour_FreeNodes),
            reinterpret_cast<void**>(&g_origFreeNodes), kMod, &reason);

        bool okChildren = true;
        if (g_cfgFastReset) {
            okChildren = ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_PF_CreateChildren].rva),
                reinterpret_cast<void*>(&Detour_CreateChildren),
                reinterpret_cast<void**>(&g_origCreateChildren), kMod, &reason);
        }

        bool okOpen = true;
        if (g_cfgFastOpenSet) {
            okOpen &= ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_PF_AddToOpen].rva),
                reinterpret_cast<void*>(&Detour_AddToOpen),
                reinterpret_cast<void**>(&g_origAddToOpen), kMod, &reason);
            okOpen &= ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_PF_PopBestOpen].rva),
                reinterpret_cast<void*>(&Detour_PopBestOpen),
                reinterpret_cast<void**>(&g_origPopBestOpen), kMod, &reason);
            okOpen &= ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_PF_UpdateOpen].rva),
                reinterpret_cast<void*>(&Detour_UpdateOpen),
                reinterpret_cast<void**>(&g_origUpdateOpen), kMod, &reason);
        }

        if (!okGen || !okFree || !okChildren || !okOpen) {
            // If any required hook failed, fail safe by disabling sub-features cleanly.
            if (!okChildren) g_cfgFastReset = false;
            if (!okOpen) g_cfgFastOpenSet = false;
            if (!okGen || !okFree) {
                detail = "hook install failed: " + reason;
                return ModuleStatus::Yielded;
            }
        }

        char buf[128];
        snprintf(buf, sizeof buf, "FastReset=%s FastOpenSet=%s",
                 g_cfgFastReset ? "on" : "off",
                 g_cfgFastOpenSet ? "on" : "off");
        detail = buf;
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        if (!g_log) return;
        const uint64_t s = g_stats.searches.load(std::memory_order_relaxed);
        if (s == 0) return;
        g_log->ModuleSay(
            kMod,
            "summary: searches=%llu (reused=%llu) fastResets=%llu fullSweeps=%llu "
            "dirtyCleared=%llu tilesSkipped=%llu | openAdd=%llu pop=%llu upd=%llu",
            static_cast<unsigned long long>(s),
            static_cast<unsigned long long>(g_stats.reusedSearches.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_stats.fastResets.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_stats.fullSweeps.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_stats.dirtyNodesCleared.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_stats.tilesSkippedByDirty.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_stats.openAdds.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_stats.openPops.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_stats.openUpdates.load(std::memory_order_relaxed)));
    }
};

REGISTER_GAMECORE_PERF_MODULE(PathfinderFastModule);

}  // namespace
}  // namespace civ6perf::pathfinder_fast
