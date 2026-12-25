// Native differential, stress, and benchmark tests for PathfinderFastCore.

#include "modules/gamecore/pathfinder_fast/PathfinderFastCore.h"
#include "modules/gamecore/pathfinder_fast/ZocCacheCore.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <thread>
#include <vector>

using namespace civ6perf::pathfinder_fast;

namespace {

// -----------------------------------------------------------------------------
// Exact line-by-line transliteration of vanilla Pathfinder::Instance open list
// (AddToOpen @ 0x057970, PopBestOpen @ 0x058450, UpdateOpen @ 0x0590b0).
// -----------------------------------------------------------------------------
struct VanillaOpenList {
    PFNode* head = nullptr;
    PFNode* tail = nullptr;

    void PushSingle(PFNode* n) {
        n->next = nullptr;
        n->prev = nullptr;
        head = n;
        tail = n;
    }

    void Add(PFNode* n, PFNode** outRef, int32_t* outAct) {
        n->listState = 0;
        if (!head) {
            head = n;
            tail = n;
            n->next = nullptr;
            n->prev = nullptr;
            if (outRef) *outRef = nullptr;
            if (outAct) *outAct = 1;
            return;
        }
        const int32_t nf = n->f;
        const int32_t ng = n->g;
        if (nf < head->f || (nf == head->f && ng < head->g)) {
            n->next = head;
            n->prev = nullptr;
            head->prev = n;
            head = n;
            if (outRef) *outRef = n->next;
            if (outAct) *outAct = 1;
            return;
        }
        if (nf > tail->f || (nf == tail->f && ng > tail->g)) {
            n->prev = tail;
            n->next = nullptr;
            tail->next = n;
            tail = n;
            if (outRef) *outRef = n->prev;
            if (outAct) *outAct = 0;
            return;
        }
        const float dHead = VanillaAbsDiffF(nf - head->f);
        const float dTail = VanillaAbsDiffF(nf - tail->f);
        if (dHead <= dTail) {
            // Forward scan from head (0x057b40..0x057bd7).
            PFNode* prev = nullptr;
            PFNode* cur = head;
            while (cur) {
                if (nf > cur->f || (nf == cur->f && ng > cur->g)) {
                    prev = cur;
                    cur = cur->next;
                } else {
                    break;
                }
            }
            if (!cur) {
                prev->next = n;
                n->prev = prev;
                n->next = nullptr;
                tail = n;
                if (outRef) *outRef = n->prev;
                if (outAct) *outAct = 0;
            } else if (!prev) {
                n->next = head;
                head->prev = n;
                n->prev = nullptr;
                head = n;
                if (outRef) *outRef = n->next;
                if (outAct) *outAct = 1;
            } else {
                prev->next = n;
                n->prev = prev;
                n->next = cur;
                cur->prev = n;
                if (!cur->next) tail = cur;
                if (outRef) *outRef = n->prev;
                if (outAct) *outAct = 0;
            }
        } else {
            // Backward scan from tail (0x057aa1..0x057b35).
            PFNode* next = nullptr;
            PFNode* cur = tail;
            while (cur) {
                if (nf < cur->f || (nf == cur->f && ng < cur->g)) {
                    next = cur;
                    cur = cur->prev;
                } else {
                    break;
                }
            }
            if (!cur) {
                next->prev = n;
                n->next = next;
                n->prev = nullptr;
                head = n;
                if (outRef) *outRef = n->next;
                if (outAct) *outAct = 1;
            } else if (!next) {
                n->prev = tail;
                tail->next = n;
                n->next = nullptr;
                tail = n;
                if (outRef) *outRef = n->prev;
                if (outAct) *outAct = 0;
            } else {
                next->prev = n;
                n->next = next;
                n->prev = cur;
                cur->next = n;
                if (outRef) *outRef = n->prev;
                if (outAct) *outAct = 0;
            }
        }
    }

    PFNode* PopFront() {
        PFNode* r = head;
        if (!r) return nullptr;
        head = r->next;
        if (head) head->prev = nullptr;
        else tail = nullptr;
        r->next = nullptr;
        r->prev = nullptr;
        return r;
    }

    void Update(PFNode* n) {
        PFNode* p = n->prev;
        if (!p || n->f >= p->f) return;
        p->next = n->next;
        if (n->next) n->next->prev = p;
        else tail = p;

        PFNode* cur = p;
        while (cur && n->f < cur->f) {
            cur = cur->prev;
        }
        if (!cur) {
            n->next = head;
            n->prev = nullptr;
            if (head) head->prev = n;
            head = n;
        } else {
            n->next = cur->next;
            n->prev = cur;
            if (cur->next) cur->next->prev = n;
            cur->next = n;
        }
    }

    void ResetAllAndClear() {
        while (PFNode* cur = head) {
            PFNode* nxt = cur->next;
            ResetNodeFields(cur);
            head = nxt;
        }
        tail = nullptr;
    }
};

static void TestChunkedOpenSetDifferential() {
    constexpr int kNumNodes = 1500;
    std::vector<PFNode> vanNodes(kNumNodes);
    std::vector<PFNode> fastNodes(kNumNodes);
    std::vector<bool> inOpen(kNumNodes, false);

    auto resetPools = [&]() {
        for (int i = 0; i < kNumNodes; ++i) {
            std::memset(&vanNodes[i], 0, sizeof(PFNode));
            std::memset(&fastNodes[i], 0, sizeof(PFNode));
            vanNodes[i].x = static_cast<int16_t>(i);
            fastNodes[i].x = static_cast<int16_t>(i);
            vanNodes[i].listState = -1;
            fastNodes[i].listState = -1;
            inOpen[i] = false;
        }
    };

    std::mt19937 rng(0xC176A57Au);
    ChunkedOpenSet fastSet;
    VanillaOpenList vanSet;

    // 10 rounds x 6,000 randomized operations (heavy ties, splits, merges, decreases, pops).
    for (int round = 0; round < 10; ++round) {
        resetPools();
        fastSet.ResetAllNodesAndClear();
        vanSet.ResetAllAndClear();

        std::vector<int> openIds;
        openIds.reserve(kNumNodes);

        const int fSpread = (round % 3 == 0) ? 8 : ((round % 3 == 1) ? 80 : 10000);
        const int gSpread = (round % 2 == 0) ? 4 : 50;

        for (int op = 0; op < 6000; ++op) {
            const int choice = static_cast<int>(rng() % 100);
            if (openIds.empty() || (choice < 48 && static_cast<int>(openIds.size()) < kNumNodes)) {
                // Find a free node id
                int id = static_cast<int>(rng() % kNumNodes);
                while (inOpen[id]) id = (id + 1) % kNumNodes;
                const int32_t fVal = (static_cast<int32_t>(rng() % fSpread) - fSpread / 4) * 256 +
                                     static_cast<int32_t>(rng() % 4) * 64;
                const int32_t gVal = static_cast<int32_t>(rng() % gSpread) * 256;
                vanNodes[id].f = fVal;
                vanNodes[id].g = gVal;
                fastNodes[id].f = fVal;
                fastNodes[id].g = gVal;

                PFNode* vRef = nullptr;
                PFNode* fRef = nullptr;
                int32_t vAct = -1, fAct = -1;
                vanSet.Add(&vanNodes[id], &vRef, &vAct);
                const bool ok = fastSet.Add(&fastNodes[id], &fRef, &fAct);
                assert(ok);
                assert(vAct == fAct);
                if (vRef == nullptr) {
                    assert(fRef == nullptr);
                } else {
                    assert(fRef != nullptr);
                    assert(vRef->x == fRef->x);
                }
                inOpen[id] = true;
                openIds.push_back(id);
            } else if (choice < 78) {
                // Decrease f/g on a random open node and call UpdateOpen.
                const int id = openIds[rng() % openIds.size()];
                const int32_t delta = static_cast<int32_t>(rng() % (fSpread / 2 + 2)) * 256;
                vanNodes[id].g -= delta;
                vanNodes[id].f -= delta;
                fastNodes[id].g -= delta;
                fastNodes[id].f -= delta;
                vanSet.Update(&vanNodes[id]);
                fastSet.Update(&fastNodes[id]);
            } else {
                // PopFront and verify exact node identity.
                PFNode* vn = vanSet.PopFront();
                PFNode* fn = fastSet.PopFront();
                assert((vn == nullptr) == (fn == nullptr));
                if (vn) {
                    assert(vn->x == fn->x);
                    assert(vn->f == fn->f);
                    assert(vn->g == fn->g);
                    const int id = vn->x;
                    inOpen[id] = false;
                    // Remove id from openIds
                    for (size_t k = 0; k < openIds.size(); ++k) {
                        if (openIds[k] == id) {
                            openIds[k] = openIds.back();
                            openIds.pop_back();
                            break;
                        }
                    }
                }
            }

            // Always verify Head and Tail match.
            assert((vanSet.head == nullptr) == (fastSet.HeadNode() == nullptr));
            if (vanSet.head) {
                assert(vanSet.head->x == fastSet.HeadNode()->x);
                assert(vanSet.tail->x == fastSet.TailNode()->x);
            }
            assert(fastSet.Size() == openIds.size());
        }

        // Drain all remaining nodes and verify exact complete order!
        while (PFNode* vn = vanSet.PopFront()) {
            PFNode* fn = fastSet.PopFront();
            assert(fn != nullptr);
            assert(vn->x == fn->x);
            assert(vn->f == fn->f);
            assert(vn->g == fn->g);
        }
        assert(fastSet.Empty());
    }
    fastSet.FreeAllMemory();
    std::printf("[PASS] TestChunkedOpenSetDifferential (60,000 ops across 10 tie-heavy rounds)\n");
}

// -----------------------------------------------------------------------------
// Full Hex-Grid A* Harness (Vanilla vs PathfinderFast) with:
//   - m_pValidFunc caching bit 0 on passable AND impassable tiles
//   - Re-entrant m_pOpenCloseFunc pushing secondary turn-boundary nodes
//   - Non-monotonic road/terrain costs triggering UpdateOpen & closed re-expansion
//   - Jump nodes (airports/tunnels), wrapX/wrapY, and bReuse chains
// -----------------------------------------------------------------------------
struct HexMap {
    int32_t w = 0;
    int32_t h = 0;
    bool wrapX = true;
    bool wrapY = false;
    std::vector<uint8_t> passable;  // 0 = impassable mountain/ice, 1 = passable
    std::vector<int32_t> moveCost;  // 256..1024
    int32_t jumpFromX = -1, jumpFromY = -1, jumpToX = -1, jumpToY = -1;

    static HexMap Generate(int32_t W, int32_t H, bool wx, bool wy, uint32_t seed) {
        HexMap m;
        m.w = W;
        m.h = H;
        m.wrapX = wx;
        m.wrapY = wy;
        m.passable.resize(static_cast<size_t>(W * H));
        m.moveCost.resize(static_cast<size_t>(W * H));
        std::mt19937 rng(seed);
        for (int i = 0; i < W * H; ++i) {
            m.passable[i] = (rng() % 100 < 76) ? 1 : 0;  // 24% impassable obstacles
            const int r = static_cast<int>(rng() % 5);
            m.moveCost[i] = (r == 0) ? 128 : (r == 1 ? 256 : (r == 2 ? 512 : 768));
        }
        m.jumpFromX = W / 4;
        m.jumpFromY = H / 4;
        m.jumpToX = (3 * W) / 4;
        m.jumpToY = (3 * H) / 4;
        m.passable[m.jumpFromY * W + m.jumpFromX] = 1;
        m.passable[m.jumpToY * W + m.jumpToX] = 1;
        return m;
    }
};

struct Harness {
    const HexMap* map = nullptr;
    bool useFast = false;
    PFInstance pf{};
    std::vector<PFNode> primaryStorage;
    std::vector<PFNode*> primaryCols;
    std::vector<PFNode> secondaryStorage;
    std::vector<PFNode*> secondaryCols;
    VanillaOpenList vanOpen;
    InstanceState fastState{};
    std::vector<uint64_t> poppedTrace;
    bool useSecondaryCallback = true;

    void Init(const HexMap& m, bool fast, bool withSecondary) {
        map = &m;
        useFast = fast;
        useSecondaryCallback = withSecondary;
        std::memset(&pf, 0, sizeof(pf));
        pf.width = m.w;
        pf.height = m.h;
        pf.wrapX = m.wrapX ? 1 : 0;
        pf.wrapY = m.wrapY ? 1 : 0;
        pf.startX = -1;
        pf.startY = -1;

        primaryStorage.assign(static_cast<size_t>(m.w * m.h), PFNode{});
        primaryCols.resize(static_cast<size_t>(m.w));
        secondaryStorage.assign(static_cast<size_t>(m.w * m.h), PFNode{});
        secondaryCols.resize(static_cast<size_t>(m.w));
        for (int32_t x = 0; x < m.w; ++x) {
            primaryCols[x] = &primaryStorage[static_cast<size_t>(x * m.h)];
            secondaryCols[x] = &secondaryStorage[static_cast<size_t>(x * m.h)];
            for (int32_t y = 0; y < m.h; ++y) {
                PFNode& n = primaryCols[x][y];
                n.x = static_cast<int16_t>(x);
                n.y = static_cast<int16_t>(y);
                n.listState = -1;
                PFNode& s = secondaryCols[x][y];
                s.x = static_cast<int16_t>(x);
                s.y = static_cast<int16_t>(y);
                s.listState = -1;
            }
        }
        pf.nodes = primaryCols.data();
        vanOpen.head = nullptr;
        vanOpen.tail = nullptr;
        fastState.ResetOnFreeNodes();
    }

    void Destroy() {
        fastState.openSet.FreeAllMemory();
        fastState.dirty.FreeAllMemory();
    }

    int32_t Heuristic(int32_t sx, int32_t sy, int32_t dx, int32_t dy) const {
        int32_t adx = std::abs(dx - sx);
        if (map->wrapX && adx > map->w / 2) adx = map->w - adx;
        int32_t ady = std::abs(dy - sy);
        return (adx + ady) / 2;
    }

    // Mimics 0x1801aa100 + 0x1801aa5c0: caches bit 0 (evaluated) and bit 1 (passable) in node->flags!
    int32_t ValidFunc(PFNode* child) const {
        if ((child->flags & 1u) == 0) {
            const uint8_t ok = map->passable[static_cast<size_t>(child->y * map->w + child->x)];
            child->flags = static_cast<uint8_t>((child->flags & ~3u) | 1u | (ok ? 2u : 0u));
        }
        return (child->flags & 2u) ? 1 : 0;
    }

    void OnOpenClose(PFNode* node, int32_t action) {
        if (!useSecondaryCallback) return;
        if (action <= 1 && node->data2 > 0) {
            // Re-entrantly push secondary turn-boundary node (mirrors 0x1801a9e70).
            PFNode* sec = &secondaryCols[node->x][node->y];
            sec->data2 = 0;
            sec->data3 = node->data3;
            sec->h = node->h;
            sec->g = SatAdd32(node->g, node->data2 * 100);
            sec->f = node->f;
            sec->data1 = node->data1;
            sec->x = node->x;
            sec->y = node->y;
            sec->parent = node->parent;
            sec->listState = 0;
            sec->flags = node->flags;
            AddToOpen(sec);
        }
    }

    void AddToOpen(PFNode* n) {
        PFNode* ref = nullptr;
        int32_t act = 0;
        if (useFast) {
            const bool ok = fastState.openSet.Add(n, &ref, &act);
            assert(ok);
            pf.openHead = fastState.openSet.HeadNode();
            pf.openTail = fastState.openSet.TailNode();
        } else {
            vanOpen.Add(n, &ref, &act);
            pf.openHead = vanOpen.head;
            pf.openTail = vanOpen.tail;
        }
        OnOpenClose(n, act);
    }

    void UpdateOpen(PFNode* n) {
        if (useFast) {
            fastState.openSet.Update(n);
            pf.openHead = fastState.openSet.HeadNode();
            pf.openTail = fastState.openSet.TailNode();
        } else {
            vanOpen.Update(n);
            pf.openHead = vanOpen.head;
            pf.openTail = vanOpen.tail;
        }
    }

    PFNode* PopBestOpen() {
        PFNode* best = nullptr;
        if (useFast) {
            best = fastState.openSet.PopFront();
            pf.openHead = fastState.openSet.HeadNode();
            pf.openTail = fastState.openSet.TailNode();
        } else {
            best = vanOpen.PopFront();
            pf.openHead = vanOpen.head;
            pf.openTail = vanOpen.tail;
        }
        if (!best) return nullptr;
        OnOpenClose(best, 2);
        best->listState = 1;
        best->next = pf.closedHead;
        if (pf.closedHead) pf.closedHead->prev = best;
        pf.closedHead = best;
        OnOpenClose(best, 3);
        return best;
    }

    void LinkChild(PFNode* parent, PFNode* child) {
        const int32_t edgeCost = map->moveCost[static_cast<size_t>(child->y * map->w + child->x)];
        const int32_t newG = SatAdd32(parent->g, edgeCost);
        if (child->listState == 0) {
            if (newG < child->g) {
                child->parent = parent;
                child->g = newG;
                child->f = SatAdd32(newG, static_cast<int32_t>(static_cast<uint32_t>(child->h) << 8));
                UpdateOpen(child);
            }
        } else if (child->listState == 1) {
            if (newG < child->g) {
                child->parent = parent;
                child->g = newG;
                child->f = SatAdd32(newG, static_cast<int32_t>(static_cast<uint32_t>(child->h) << 8));
            }
        } else {
            child->parent = parent;
            child->g = newG;
            child->h = Heuristic(child->x, child->y, pf.destX, pf.destY);
            child->f = SatAdd32(newG, static_cast<int32_t>(static_cast<uint32_t>(child->h) << 8));
            // Give some nodes remaining moves > 0 to exercise re-entrant secondary-node callback.
            child->data2 = ((child->x + child->y) % 5 == 0) ? 2 : 0;
            AddToOpen(child);
        }
    }

    void CreateChildren(PFNode* parent) {
        const int32_t w = pf.width;
        const int32_t h = pf.height;
        const int32_t py = parent->y;
        const int32_t baseX = parent->x - HexFloorDiv2(py);
        for (int dir = 0; dir < 6; ++dir) {
            int32_t ny = py + kHexDy[dir];
            if (pf.wrapY) ny = WrapCoord(ny, h);
            int32_t nx = baseX + kHexDx[dir] + HexFloorDiv2(ny);
            if (pf.wrapX) nx = WrapCoord(nx, w);
            if (nx >= 0 && nx < w && ny >= 0 && ny < h) {
                PFNode* child = &pf.nodes[nx][ny];
                const bool wasClean = (child->flags & 1u) == 0;
                const int32_t ok = ValidFunc(child);
                if (useFast && fastState.dirty.tracked && wasClean && (child->flags & 1u) != 0) {
                    fastState.dirty.Push(child);
                }
                if (static_cast<int32_t>(static_cast<uint32_t>(ok) << 8) > 0) {
                    LinkChild(parent, child);
                }
            }
        }
        // Jump node check (airport/tunnel).
        if (parent->x == map->jumpFromX && parent->y == map->jumpFromY) {
            PFNode* child = &pf.nodes[map->jumpToX][map->jumpToY];
            const bool wasClean = (child->flags & 1u) == 0;
            const int32_t ok = ValidFunc(child);
            if (useFast && fastState.dirty.tracked && wasClean && (child->flags & 1u) != 0) {
                fastState.dirty.Push(child);
            }
            if (static_cast<int32_t>(static_cast<uint32_t>(ok) << 8) > 0) {
                LinkChild(parent, child);
            }
        }
    }

    bool GeneratePath(int32_t sx, int32_t sy, int32_t dx, int32_t dy, int32_t info, bool bReuse, bool recordTrace) {
        if (recordTrace) poppedTrace.clear();
        const bool reuse = (pf.forceReset == 0 && pf.startX == sx && pf.startY == sy && pf.info == info && bReuse);
        pf.destX = dx;
        pf.destY = dy;
        pf.startX = sx;
        pf.startY = sy;
        pf.info = info;

        if (sx < 0 || sx >= pf.width || sy < 0 || sy >= pf.height) return false;

        if (!reuse) {
            if (useFast) {
                fastState.openSet.ResetAllNodesAndClear();
                pf.openHead = nullptr;
                pf.openTail = nullptr;
            } else {
                vanOpen.ResetAllAndClear();
                pf.openHead = nullptr;
                pf.openTail = nullptr;
            }
            while (PFNode* cur = pf.closedHead) {
                PFNode* nxt = cur->next;
                ResetNodeFields(cur);
                pf.closedHead = nxt;
            }
            if (useFast && fastState.dirty.tracked) {
                fastState.dirty.ClearAllFlags();
                if (recordTrace) {
                    // Verify O(dirty) clear left ZERO leaked bit-0 flags anywhere in the entire W*H grid!
                    AssertAllGridFlagsBit0Clean();
                }
            } else {
                for (int32_t x = 0; x < pf.width; ++x) {
                    for (int32_t y = 0; y < pf.height; ++y) {
                        pf.nodes[x][y].flags &= static_cast<uint8_t>(~1u);
                    }
                }
                if (useFast) {
                    fastState.dirty.count = 0;
                    fastState.dirty.tracked = true;
                }
            }
            pf.bestNode = nullptr;
            pf.forceReset = 0;
            pf.abortFlag = 0;

            PFNode* start = &pf.nodes[sx][sy];
            ResetNodeFields(start);
            start->h = Heuristic(sx, sy, dx, dy);
            start->f = SatAdd32(0, static_cast<int32_t>(static_cast<uint32_t>(start->h) << 8));
            if (useFast) {
                fastState.openSet.PushSingle(start);
            } else {
                vanOpen.PushSingle(start);
            }
            pf.openHead = start;
            pf.openTail = start;
            OnOpenClose(start, 1);

            const bool wasClean = (start->flags & 1u) == 0;
            ValidFunc(start);
            if (useFast && fastState.dirty.tracked && wasClean && (start->flags & 1u) != 0) {
                fastState.dirty.Push(start);
            }
        }

        if (dx >= 0 && dx < pf.width && dy >= 0 && dy < pf.height) {
            PFNode* dst = &pf.nodes[dx][dy];
            if (dst->listState == 1) {
                pf.bestNode = dst;
                return true;
            }
        }

        for (;;) {
            PFNode* best = PopBestOpen();
            pf.bestNode = best;
            if (!best) return false;
            if (recordTrace) {
                const bool isSec = (best >= secondaryStorage.data() &&
                                    best < secondaryStorage.data() + secondaryStorage.size());
                const uint64_t tag = (static_cast<uint64_t>(static_cast<uint16_t>(best->x)) << 48) |
                                     (static_cast<uint64_t>(static_cast<uint16_t>(best->y)) << 32) |
                                     (static_cast<uint64_t>(static_cast<uint32_t>(best->f)) << 1) |
                                     (isSec ? 1ULL : 0ULL);
                poppedTrace.push_back(tag);
            }
            CreateChildren(best);
            if (best->x == dx && best->y == dy) return true;
        }
    }

    void AssertAllGridFlagsBit0Clean() const {
        for (int32_t x = 0; x < pf.width; ++x) {
            for (int32_t y = 0; y < pf.height; ++y) {
                assert((pf.nodes[x][y].flags & 1u) == 0);
            }
        }
    }
};

static void TestEndToEndHexAStarDifferential() {
    struct Config { int32_t w, h; bool wx, wy; bool sec; uint32_t seed; int queries; };
    const Config cfgs[] = {
        { 44, 26, true,  false, true,  101, 400 },
        { 84, 54, true,  false, true,  202, 500 },
        { 60, 38, true,  true,  false, 303, 300 },
        { 50, 34, false, false, true,  404, 300 },
    };

    int totalQueries = 0;
    int foundCount = 0;
    int reusedCount = 0;

    for (const auto& c : cfgs) {
        HexMap map = HexMap::Generate(c.w, c.h, c.wx, c.wy, c.seed);
        Harness van, fast;
        van.Init(map, false, c.sec);
        fast.Init(map, true, c.sec);

        std::mt19937 rng(c.seed ^ 0x55AA55AAu);
        int32_t prevSx = 0, prevSy = 0;
        for (int q = 0; q < c.queries; ++q) {
            const bool doReuse = (q > 0 && (q % 5 == 0));
            const int32_t sx = doReuse ? prevSx : static_cast<int32_t>(rng() % c.w);
            const int32_t sy = doReuse ? prevSy : static_cast<int32_t>(rng() % c.h);
            const int32_t dx = static_cast<int32_t>(rng() % c.w);
            const int32_t dy = static_cast<int32_t>(rng() % c.h);
            prevSx = sx;
            prevSy = sy;
            if (doReuse) ++reusedCount;

            // Periodically test FreeNodes re-init recovery.
            if (q == c.queries / 2) {
                van.Init(map, false, c.sec);
                fast.Init(map, true, c.sec);
            }

            const bool vOk = van.GeneratePath(sx, sy, dx, dy, 0, doReuse, true);
            const bool fOk = fast.GeneratePath(sx, sy, dx, dy, 0, doReuse, true);
            assert(vOk == fOk);
            assert(van.poppedTrace == fast.poppedTrace);
            if (vOk) {
                ++foundCount;
                // Verify entire reconstructed parent chain matches tile-for-tile!
                PFNode* vp = van.pf.bestNode;
                PFNode* fp = fast.pf.bestNode;
                int steps = 0;
                while (vp || fp) {
                    assert(vp && fp);
                    assert(vp->x == fp->x && vp->y == fp->y);
                    assert(vp->g == fp->g && vp->f == fp->f);
                    vp = vp->parent;
                    fp = fp->parent;
                    assert(++steps < c.w * c.h + 16);
                }
            }
            ++totalQueries;
        }

        // Trigger one final non-reused reset (which asserts the entire W*H grid has zero leaked bit 0).
        fast.GeneratePath(0, 0, 0, 0, 1, false, true);

        van.Destroy();
        fast.Destroy();
    }

    std::printf("[PASS] TestEndToEndHexAStarDifferential (%d searches, %d found, %d reused: 100%% bit-identical)\n",
                totalQueries, foundCount, reusedCount);
}

static void TestRegistryConcurrency() {
    static InstanceRegistry<256> reg{};
    constexpr int kInstances = 16;
    constexpr int kThreads = 8;
    PFInstance instances[kInstances]{};
    std::atomic<int> failures{0};

    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            for (int iter = 0; iter < 5000; ++iter) {
                PFInstance* p = &instances[(iter + t) % kInstances];
                InstanceState* s1 = reg.GetOrCreate(p);
                InstanceState* s2 = reg.Find(p);
                if (!s1 || s1 != s2) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& th : threads) th.join();
    assert(failures.load() == 0);

    for (int i = 0; i < kInstances; ++i) {
        InstanceState* st = reg.Find(&instances[i]);
        assert(st != nullptr);
        std::free(st);
    }
    std::printf("[PASS] TestRegistryConcurrency (8 threads x 5000 lock-free lookups)\n");
}

static void BenchmarkHugeMap() {
    // Civ 6 Huge map dimensions: 106 x 66 = 6,996 tiles (615 KiB node grid).
    HexMap map = HexMap::Generate(106, 66, true, false, 777);
    Harness van, fast;
    van.Init(map, false, true);
    fast.Init(map, true, true);

    std::mt19937 rng(888);
    struct Query { int32_t sx, sy, dx, dy; };
    std::vector<Query> shortQ;
    shortQ.reserve(2000);
    while (shortQ.size() < 2000) {
        int32_t sx = static_cast<int32_t>(rng() % 106);
        int32_t sy = static_cast<int32_t>(rng() % 66);
        int32_t dx = (sx + static_cast<int32_t>(rng() % 9) - 4 + 106) % 106;
        int32_t dy = std::max(0, std::min(65, sy + static_cast<int32_t>(rng() % 9) - 4));
        if (map.passable[static_cast<size_t>(sy * 106 + sx)] &&
            map.passable[static_cast<size_t>(dy * 106 + dx)]) {
            shortQ.push_back({sx, sy, dx, dy});
        }
    }

    std::vector<Query> longQ;
    longQ.reserve(100);
    while (longQ.size() < 100) {
        int32_t sx = static_cast<int32_t>(rng() % 106);
        int32_t sy = static_cast<int32_t>(rng() % 66);
        int32_t dx = (sx + 40 + static_cast<int32_t>(rng() % 25)) % 106;
        int32_t dy = static_cast<int32_t>(rng() % 66);
        if (map.passable[static_cast<size_t>(sy * 106 + sx)] &&
            map.passable[static_cast<size_t>(dy * 106 + dx)]) {
            longQ.push_back({sx, sy, dx, dy});
        }
    }

    auto bench = [](Harness& h, const std::vector<Query>& qs) -> std::pair<double, int> {
        int found = 0;
        auto t0 = std::chrono::steady_clock::now();
        for (const auto& q : qs) {
            if (h.GeneratePath(q.sx, q.sy, q.dx, q.dy, 0, false, false)) ++found;
        }
        auto t1 = std::chrono::steady_clock::now();
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        return {ms, found};
    };

    auto [vanShortMs, vanShortFound] = bench(van, shortQ);
    auto [fastShortMs, fastShortFound] = bench(fast, shortQ);
    assert(vanShortFound == fastShortFound);

    auto [vanLongMs, vanLongFound] = bench(van, longQ);
    auto [fastLongMs, fastLongFound] = bench(fast, longQ);
    assert(vanLongFound == fastLongFound);

    // Pure open-set microbenchmark (wide frontier: 2,000 open nodes, 4,000 ops).
    std::vector<PFNode> poolV(2000), poolF(2000);
    for (int i = 0; i < 2000; ++i) {
        poolV[i].f = static_cast<int32_t>((rng() % 4000) * 256);
        poolV[i].g = static_cast<int32_t>((rng() % 4000) * 256);
        poolF[i].f = poolV[i].f;
        poolF[i].g = poolV[i].g;
    }
    VanillaOpenList vl;
    ChunkedOpenSet fl;
    auto t0 = std::chrono::steady_clock::now();
    for (int r = 0; r < 10; ++r) {
        for (int i = 0; i < 2000; ++i) vl.Add(&poolV[i], nullptr, nullptr);
        while (vl.PopFront()) {}
    }
    auto t1 = std::chrono::steady_clock::now();
    for (int r = 0; r < 10; ++r) {
        for (int i = 0; i < 2000; ++i) fl.Add(&poolF[i], nullptr, nullptr);
        while (fl.PopFront()) {}
    }
    auto t2 = std::chrono::steady_clock::now();
    const double vanOpenMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double fastOpenMs = std::chrono::duration<double, std::milli>(t2 - t1).count();
    fl.FreeAllMemory();

    std::printf("[BENCH] Huge 106x66 Short (2000 local searches): vanilla=%.2f ms, fast=%.2f ms (%.2fx)\n",
                vanShortMs, fastShortMs, vanShortMs / std::max(fastShortMs, 0.001));
    std::printf("[BENCH] Huge 106x66 Long  (100 continent searches): vanilla=%.2f ms, fast=%.2f ms (%.2fx)\n",
                vanLongMs, fastLongMs, vanLongMs / std::max(fastLongMs, 0.001));
    std::printf("[BENCH] Wide OpenSet (10x 2000-node push+pop): vanilla=%.2f ms, fast=%.2f ms (%.2fx)\n",
                vanOpenMs, fastOpenMs, vanOpenMs / std::max(fastOpenMs, 0.001));

    van.Destroy();
    fast.Destroy();
}

static void TestZocCache() {
    static ZocCachePool<4> pool{};
    pool.ResetAll();

    ZocSearchCache* c = pool.Acquire(60, 38);
    assert(c != nullptr);
    const ZocMetaKey m1{0, 1, 2, 0};
    const ZocMetaKey m2{1, 1, 2, 0};

    c->EnsureMeta(m1);
    const int32_t idx = c->PlotIndex(12, 7);
    assert(idx == 7 * 60 + 12);
    assert(c->LookupIndex(idx) == ZocState::Unknown);
    c->StoreIndex(idx, ZocState::NoZoc);
    assert(c->LookupIndex(idx) == ZocState::NoZoc);

    // Changing meta invalidates all cached entries in O(1).
    c->EnsureMeta(m2);
    assert(c->LookupIndex(idx) == ZocState::Unknown);
    c->StoreIndex(idx, ZocState::HasZoc);
    assert(c->LookupIndex(idx) == ZocState::HasZoc);

    // Out-of-bounds coordinates return -1.
    assert(c->PlotIndex(-1, 0) == -1);
    assert(c->PlotIndex(60, 0) == -1);
    assert(c->PlotIndex(0, 38) == -1);

    pool.Release(c);

    // Re-acquiring bumps gen and invalidates prior entries.
    ZocSearchCache* c2 = pool.Acquire(60, 38);
    assert(c2 == c);
    assert(c2->LookupIndex(idx) == ZocState::Unknown);
    pool.Release(c2);

    // Non-wrapped hex adjacency check matches exact 6 axial neighbors for both even and odd rows.
    for (int ay = 2; ay <= 5; ++ay) {
        for (int ax = 2; ax <= 5; ++ax) {
            int adjCount = 0;
            for (int by = 0; by <= 7; ++by) {
                for (int bx = 0; bx <= 7; ++bx) {
                    const bool fast = AreNonWrappedHexAdjacent(ax, ay, bx, by);
                    bool exact = false;
                    const int baseX = ax - HexFloorDiv2(ay);
                    for (int d = 0; d < 6; ++d) {
                        const int ny = ay + kHexDy[d];
                        const int nx = baseX + kHexDx[d] + HexFloorDiv2(ny);
                        if (nx == bx && ny == by) exact = true;
                    }
                    assert(fast == exact);
                    if (fast) ++adjCount;
                }
            }
            assert(adjCount == 6);
        }
    }
    assert(!AreNonWrappedHexAdjacent(0, 0, 59, 0));  // wrap-around falls back to vanilla
    assert(!AreNonWrappedHexAdjacent(-1, 0, 0, 0));
}

}  // namespace

int main() {
    TestChunkedOpenSetDifferential();
    TestEndToEndHexAStarDifferential();
    TestRegistryConcurrency();
    TestZocCache();
    BenchmarkHugeMap();
    return 0;
}
