#pragma once

// Portable core for PathfinderFast (GameCore_XP2 Pathfinder::Instance).
//
// Two strictly behavior-preserving algorithmic fixes verified against
// GameCore_XP2_FinalRelease.dll (0x057970..0x0593a2):
//
//   1. O(dirty) node-flag reset in GeneratePath (replaces O(W * H) full-map sweep
//      at 0x05817c..0x0581ce):
//      Vanilla sweeps every tile in m_ppNodes[0..W-1][0..H-1] (e.g. 6,996 x 88 B =
//      615 KiB of cache lines) on every non-reused GeneratePath call solely to clear
//      bit 0 of node->flags (+0x50), which m_pValidFunc caches on tested neighbors
//      (including impassable tiles that never enter open/closed lists). We track each
//      clean->flagged transition in CreateChildren/GeneratePath and clear only those
//      dirty nodes on the next reset.
//
//   2. O(log N) ChunkedOpenSet (replaces O(N) sorted doubly-linked list in AddToOpen
//      @ 0x057970, PopBestOpen @ 0x058450, UpdateOpen @ 0x0590b0):
//      Maintains sorted 64-entry L1-cache-friendly blocks with a flat minF/maxF
//      directory and preserves 100% bit-identical tie-breaking to vanilla (including
//      vanilla's float-distance forward-LIFO / backward-FIFO scan choice and
//      UpdateOpen's f-only repositioning).
//
// Zero static destructors, zero OS threads, zero mutexes on hot path.

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace civ6perf::pathfinder_fast {

// Exact binary layout of Pathfinder::Node (sizeof == 0x58).
struct PFNode {
    PFNode* parent;          // +0x00
    PFNode* next;            // +0x08
    PFNode* prev;            // +0x10
    int32_t f;               // +0x18
    int32_t g;               // +0x1c
    int32_t data1;           // +0x20
    int32_t h;               // +0x24
    int32_t data2;           // +0x28
    int32_t data3;           // +0x2c
    int16_t x;               // +0x30
    int16_t y;               // +0x32
    int16_t listState;       // +0x34 (-1=none, 0=open, 1=closed)
    uint16_t pad36;          // +0x36
    uint8_t childrenBuf[16]; // +0x38 (inline storage or heap ptr)
    uint16_t childrenCap;    // +0x48
    uint16_t numChildren;    // +0x4a
    uint32_t pad4c;          // +0x4c
    uint8_t flags;           // +0x50 (bit 0 = cached validity bit cleared on reset)
    uint8_t userFlags[7];    // +0x51..+0x57
};

static_assert(sizeof(PFNode) == 0x58, "PFNode must be 0x58 bytes");
static_assert(offsetof(PFNode, next) == 0x08, "PFNode::next");
static_assert(offsetof(PFNode, prev) == 0x10, "PFNode::prev");
static_assert(offsetof(PFNode, f) == 0x18, "PFNode::f");
static_assert(offsetof(PFNode, g) == 0x1c, "PFNode::g");
static_assert(offsetof(PFNode, h) == 0x24, "PFNode::h");
static_assert(offsetof(PFNode, x) == 0x30, "PFNode::x");
static_assert(offsetof(PFNode, y) == 0x32, "PFNode::y");
static_assert(offsetof(PFNode, listState) == 0x34, "PFNode::listState");
static_assert(offsetof(PFNode, numChildren) == 0x4a, "PFNode::numChildren");
static_assert(offsetof(PFNode, flags) == 0x50, "PFNode::flags");

struct PFDelegate {
    void* ctx;
    void* fn;
    bool IsSet() const noexcept { return ctx != nullptr || fn != nullptr; }
};

// Exact binary layout of Pathfinder::Instance up to m_ppNodes (+0x128).
struct PFInstance {
    void* vtable;               // +0x00
    uint64_t pad08;             // +0x08
    PFDelegate destReached;     // +0x10
    PFDelegate destValid;       // +0x20
    PFDelegate heuristic;       // +0x30
    PFDelegate cost;            // +0x40
    PFDelegate valid;           // +0x50
    PFDelegate nodeUpdate;      // +0x60
    PFDelegate openClose;       // +0x70
    PFDelegate numJumpNodes;    // +0x80
    PFDelegate getJumpNode;     // +0x90
    PFDelegate preSearch;       // +0xa0
    PFDelegate postSearch;      // +0xb0
    void* userData;             // +0xc0
    int32_t width;              // +0xc8
    int32_t height;             // +0xcc
    int32_t startX;             // +0xd0
    int32_t startY;             // +0xd4
    int32_t destX;              // +0xd8
    int32_t destY;              // +0xdc
    int32_t info;               // +0xe0
    uint8_t wrapX;              // +0xe4
    uint8_t wrapY;              // +0xe5
    uint8_t forceReset;         // +0xe6
    uint8_t padE7;              // +0xe7
    uint8_t padE8;              // +0xe8
    uint8_t abortFlag;          // +0xe9
    uint8_t padEA[6];           // +0xea
    PFNode* openHead;           // +0xf0
    PFNode* openTail;           // +0xf8
    PFNode* closedHead;         // +0x100
    PFNode* bestNode;           // +0x108
    PFNode** propStackData;     // +0x110
    uint32_t propStackCap;      // +0x118
    uint32_t pad11c;            // +0x11c
    uint32_t propStackCount;    // +0x120
    uint32_t pad124;            // +0x124
    PFNode** nodes;             // +0x128 (cols[x][y])
};

static_assert(offsetof(PFInstance, destReached) == 0x10, "destReached");
static_assert(offsetof(PFInstance, destValid) == 0x20, "destValid");
static_assert(offsetof(PFInstance, heuristic) == 0x30, "heuristic");
static_assert(offsetof(PFInstance, valid) == 0x50, "valid");
static_assert(offsetof(PFInstance, nodeUpdate) == 0x60, "nodeUpdate");
static_assert(offsetof(PFInstance, openClose) == 0x70, "openClose");
static_assert(offsetof(PFInstance, numJumpNodes) == 0x80, "numJumpNodes");
static_assert(offsetof(PFInstance, getJumpNode) == 0x90, "getJumpNode");
static_assert(offsetof(PFInstance, preSearch) == 0xa0, "preSearch");
static_assert(offsetof(PFInstance, postSearch) == 0xb0, "postSearch");
static_assert(offsetof(PFInstance, userData) == 0xc0, "userData");
static_assert(offsetof(PFInstance, width) == 0xc8, "width");
static_assert(offsetof(PFInstance, height) == 0xcc, "height");
static_assert(offsetof(PFInstance, startX) == 0xd0, "startX");
static_assert(offsetof(PFInstance, destX) == 0xd8, "destX");
static_assert(offsetof(PFInstance, info) == 0xe0, "info");
static_assert(offsetof(PFInstance, wrapX) == 0xe4, "wrapX");
static_assert(offsetof(PFInstance, wrapY) == 0xe5, "wrapY");
static_assert(offsetof(PFInstance, forceReset) == 0xe6, "forceReset");
static_assert(offsetof(PFInstance, abortFlag) == 0xe9, "abortFlag");
static_assert(offsetof(PFInstance, openHead) == 0xf0, "openHead");
static_assert(offsetof(PFInstance, openTail) == 0xf8, "openTail");
static_assert(offsetof(PFInstance, closedHead) == 0x100, "closedHead");
static_assert(offsetof(PFInstance, bestNode) == 0x108, "bestNode");
static_assert(offsetof(PFInstance, propStackCount) == 0x120, "propStackCount");
static_assert(offsetof(PFInstance, nodes) == 0x128, "nodes");

static constexpr int32_t kHexDx[6] = { 0, 1, 1, 0, -1, -1 };
static constexpr int32_t kHexDy[6] = { 1, 0, -1, -1, 0, 1 };

// Exact saturating int32 addition matching GameCore_XP2 (0x05827f..0x0582b5).
inline int32_t SatAdd32(int32_t a, int32_t b) noexcept {
    const int64_t s = static_cast<int64_t>(a) + static_cast<int64_t>(b);
    if (s > 0x7fffffffLL) return 0x7fffffff;
    if (s < -0x80000000LL) return static_cast<int32_t>(0x80000000u);
    return static_cast<int32_t>(s);
}

// Exact vanilla node reset matching 0x0580fb..0x05811c and 0x0581fb..0x058221.
inline void ResetNodeFields(PFNode* n) noexcept {
    n->parent = nullptr;
    n->next = nullptr;
    n->prev = nullptr;
    n->f = 0;
    n->g = 0;
    n->data1 = 0;
    n->h = 0;
    n->data2 = 0;
    n->data3 = 0;
    n->listState = -1;
    n->numChildren = 0;
    n->flags &= static_cast<uint8_t>(~1u);
}

// Exact vanilla float-distance helper from AddToOpen (0x057a27..0x057a93).
inline float VanillaAbsDiffF(int32_t diff) noexcept {
    const float frac = static_cast<float>(static_cast<uint8_t>(diff)) * 0.00390625f;
    const float whole = static_cast<float>(diff >> 8);
    return static_cast<float>(std::fabs(static_cast<double>(whole + frac)));
}

inline bool NodeLessFG(int32_t af, int32_t ag, const PFNode* b) noexcept {
    return af < b->f || (af == b->f && ag < b->g);
}

inline bool NodeGreaterFG(int32_t af, int32_t ag, const PFNode* b) noexcept {
    return af > b->f || (af == b->f && ag > b->g);
}

// -----------------------------------------------------------------------------
// ChunkedOpenSet: O(log N) sorted block list with 100% vanilla tie-breaking.
//
// Invariant:
//   - Concatenation of blocks[0..numBlocks-1] (each [head..tail)) holds the exact
//     same sequence of PFNode* as vanilla's sorted doubly-linked list.
//   - Within each block, f[head..tail) is monotonically non-decreasing, and
//     maxF[i] <= minF[i+1] across blocks.
//   - Every node currently in block b has node->prev == reinterpret_cast<PFNode*>(b)
//     and b->dirIdx == i, enabling O(1) block lookup in Update(node).
// -----------------------------------------------------------------------------
class ChunkedOpenSet {
public:
    static constexpr uint32_t kBlockCap = 64;
    static constexpr uint32_t kSplitHalf = kBlockCap / 2;

    struct OpenBlock {
        uint32_t head = 0;
        uint32_t tail = 0;
        uint32_t dirIdx = 0;
        uint32_t pad = 0;
        OpenBlock* freeNext = nullptr;
        int32_t f[kBlockCap];
        PFNode* nodes[kBlockCap];

        uint32_t Len() const noexcept { return tail - head; }
        PFNode* Front() const noexcept { return nodes[head]; }
        PFNode* Back() const noexcept { return nodes[tail - 1]; }
    };

    bool Empty() const noexcept { return numBlocks_ == 0; }
    uint32_t Size() const noexcept { return totalCount_; }

    PFNode* HeadNode() const noexcept {
        return numBlocks_ ? blocks_[0]->Front() : nullptr;
    }

    PFNode* TailNode() const noexcept {
        return numBlocks_ ? blocks_[numBlocks_ - 1]->Back() : nullptr;
    }

    // Fast O(1) start-node insertion into an empty set.
    void PushSingle(PFNode* node) noexcept {
        OpenBlock* b = AllocBlock();
        if (!b) return;
        b->head = 0;
        b->tail = 1;
        b->dirIdx = 0;
        b->f[0] = node->f;
        b->nodes[0] = node;
        node->prev = reinterpret_cast<PFNode*>(b);
        node->next = nullptr;
        if (!EnsureDirCap(1)) return;
        blocks_[0] = b;
        minF_[0] = node->f;
        maxF_[0] = node->f;
        numBlocks_ = 1;
        totalCount_ = 1;
    }

    // Exact vanilla AddToOpen semantics (0x057970).
    // Returns false only on OOM. Sets *outRefNode and *outAction to match vanilla's
    // m_pOpenCloseFunc arguments (action=1 for head/empty, action=0 otherwise).
    bool Add(PFNode* node, PFNode** outRefNode, int32_t* outAction) noexcept {
        node->listState = 0;
        const int32_t nf = node->f;
        const int32_t ng = node->g;

        if (numBlocks_ == 0) {
            PushSingle(node);
            if (outRefNode) *outRefNode = nullptr;
            if (outAction) *outAction = 1;
            return numBlocks_ == 1;
        }

        PFNode* headN = blocks_[0]->Front();
        if (NodeLessFG(nf, ng, headN)) {
            if (!InsertAt(0, blocks_[0]->head, node)) return false;
            if (outRefNode) *outRefNode = headN;
            if (outAction) *outAction = 1;
            return true;
        }

        const uint32_t lastBi = numBlocks_ - 1;
        PFNode* tailN = blocks_[lastBi]->Back();
        if (NodeGreaterFG(nf, ng, tailN)) {
            if (!InsertAt(lastBi, blocks_[lastBi]->tail, node)) return false;
            if (outRefNode) *outRefNode = tailN;
            if (outAction) *outAction = 0;
            return true;
        }

        const bool scanFromHead = (VanillaAbsDiffF(nf - headN->f) <= VanillaAbsDiffF(nf - tailN->f));
        if (scanFromHead) {
            // Find first block bi with maxF[bi] >= nf.
            uint32_t lo = 0, hi = numBlocks_ - 1;
            while (lo < hi) {
                const uint32_t mid = lo + ((hi - lo) >> 1);
                if (maxF_[mid] < nf) lo = mid + 1;
                else hi = mid;
            }
            uint32_t bi = lo;
            OpenBlock* b = blocks_[bi];
            // Find first index in b with f[idx] >= nf.
            uint32_t il = b->head, ir = b->tail;
            while (il < ir) {
                const uint32_t mid = il + ((ir - il) >> 1);
                if (b->f[mid] < nf) il = mid + 1;
                else ir = mid;
            }
            uint32_t idx = il;
            // Advance while cur.f == nf && cur.g < ng (matches 0x057b40..0x057b5d).
            for (;;) {
                if (idx >= b->tail) {
                    if (bi + 1 >= numBlocks_) break;
                    ++bi;
                    b = blocks_[bi];
                    idx = b->head;
                }
                if (b->f[idx] != nf || b->nodes[idx]->g >= ng) break;
                ++idx;
            }

            // Determine refNode & action BEFORE mutating.
            const bool atGlobalHead = (bi == 0 && idx == blocks_[0]->head);
            PFNode* ref = nullptr;
            int32_t act = 0;
            if (atGlobalHead) {
                ref = headN;
                act = 1;
            } else {
                ref = PrevNodeBefore(bi, idx);
                act = 0;
            }
            if (!InsertAt(bi, idx, node)) return false;
            if (outRefNode) *outRefNode = ref;
            if (outAction) *outAction = act;
            return true;
        } else {
            // Backward scan from tail (matches 0x057aa1..0x057abe):
            // Walk backward while node < cur (nf < cur.f || (nf == cur.f && ng < cur.g)).
            // Stop at first cur <= node and insert AFTER cur.
            uint32_t lo = 0, hi = numBlocks_;
            while (lo < hi) {
                const uint32_t mid = lo + ((hi - lo) >> 1);
                if (minF_[mid] <= nf) lo = mid + 1;
                else hi = mid;
            }
            // All blocks [0..lo-1] have minF <= nf; block lo (if < numBlocks_) has minF > nf.
            if (lo == 0) {
                // Every element has f > nf -> insert at global head.
                if (!InsertAt(0, blocks_[0]->head, node)) return false;
                if (outRefNode) *outRefNode = headN;
                if (outAction) *outAction = 1;
                return true;
            }
            uint32_t bi = lo - 1;
            OpenBlock* b = blocks_[bi];
            // Upper bound inside b: first index with f > nf.
            uint32_t il = b->head, ir = b->tail;
            while (il < ir) {
                const uint32_t mid = il + ((ir - il) >> 1);
                if (b->f[mid] <= nf) il = mid + 1;
                else ir = mid;
            }
            // Element right before `il` is the last element with f <= nf.
            // Walk backward across elements with f == nf && g > ng.
            uint32_t idx = il;  // insertion point (insert BEFORE idx, i.e. AFTER idx-1).
            for (;;) {
                if (idx == b->head) {
                    if (bi == 0) break;
                    --bi;
                    b = blocks_[bi];
                    idx = b->tail;
                }
                const uint32_t prevPos = idx - 1;
                if (b->f[prevPos] < nf || b->nodes[prevPos]->g <= ng) break;
                --idx;
            }

            const bool atGlobalHead = (bi == 0 && idx == blocks_[0]->head);
            PFNode* ref = nullptr;
            int32_t act = 0;
            if (atGlobalHead) {
                ref = headN;
                act = 1;
            } else {
                ref = PrevNodeBefore(bi, idx);
                act = 0;
            }
            if (!InsertAt(bi, idx, node)) return false;
            if (outRefNode) *outRefNode = ref;
            if (outAction) *outAction = act;
            return true;
        }
    }

    // O(1) pop of head node (matches PopBestOpen 0x058450 list pop).
    PFNode* PopFront() noexcept {
        if (numBlocks_ == 0) return nullptr;
        OpenBlock* b = blocks_[0];
        PFNode* node = b->nodes[b->head];
        ++b->head;
        --totalCount_;
        if (b->head == b->tail) {
            RemoveEmptyBlock(0);
        } else {
            minF_[0] = b->f[b->head];
        }
        node->next = nullptr;
        node->prev = nullptr;
        return node;
    }

    // Exact vanilla UpdateOpen semantics (0x0590b0):
    // Checks node->f < prev->f; if so, moves node to immediately after the last
    // preceding node with cur->f <= node->f (f-only comparison).
    void Update(PFNode* node) noexcept {
        if (numBlocks_ == 0 || !node) return;

        // O(1) locate block via node->prev tag.
        OpenBlock* b = reinterpret_cast<OpenBlock*>(node->prev);
        uint32_t bi = 0;
        uint32_t pos = 0;
        bool found = false;

        if (b && b->dirIdx < numBlocks_ && blocks_[b->dirIdx] == b) {
            bi = b->dirIdx;
            for (uint32_t i = b->head; i < b->tail; ++i) {
                if (b->nodes[i] == node) {
                    pos = i;
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            // Defensive fallback scan (should never trigger).
            for (uint32_t k = 0; k < numBlocks_ && !found; ++k) {
                OpenBlock* bk = blocks_[k];
                for (uint32_t i = bk->head; i < bk->tail; ++i) {
                    if (bk->nodes[i] == node) {
                        b = bk;
                        bi = k;
                        pos = i;
                        found = true;
                        break;
                    }
                }
            }
            if (!found) return;
        }

        const int32_t nf = node->f;
        PFNode* prevN = PrevNodeBefore(bi, pos);
        if (!prevN || nf >= prevN->f) {
            // Stays in place; sync cached f value and block bounds.
            b->f[pos] = nf;
            if (pos == b->head) minF_[bi] = nf;
            if (pos + 1 == b->tail) maxF_[bi] = nf;
            return;
        }

        // Unlink node from block bi.
        if (pos == b->head) {
            ++b->head;
        } else {
            const uint32_t tailAfter = b->tail - 1;
            if (pos < tailAfter) {
                const uint32_t moveCnt = tailAfter - pos;
                std::memmove(b->f + pos, b->f + pos + 1, moveCnt * sizeof(int32_t));
                std::memmove(b->nodes + pos, b->nodes + pos + 1, moveCnt * sizeof(PFNode*));
            }
            b->tail = tailAfter;
        }
        --totalCount_;

        uint32_t searchEndBi = bi + 1;  // exclusive upper bound of blocks that may hold cur <= nf
        if (b->head == b->tail) {
            RemoveEmptyBlock(bi);
            searchEndBi = bi;  // blocks [0..bi-1]
        } else {
            minF_[bi] = b->f[b->head];
            maxF_[bi] = b->f[b->tail - 1];
        }

        if (searchEndBi == 0) {
            InsertAt(0, numBlocks_ ? blocks_[0]->head : 0, node);
            return;
        }

        // Binary search minF[0..searchEndBi) for first block with minF > nf.
        uint32_t lo = 0, hi = searchEndBi;
        while (lo < hi) {
            const uint32_t mid = lo + ((hi - lo) >> 1);
            if (minF_[mid] <= nf) lo = mid + 1;
            else hi = mid;
        }

        if (lo == 0) {
            // Insert at front of global list.
            InsertAt(0, blocks_[0]->head, node);
            return;
        }

        const uint32_t ti = lo - 1;
        OpenBlock* tb = blocks_[ti];
        // Upper bound inside tb: first index with f > nf.
        uint32_t il = tb->head, ir = tb->tail;
        while (il < ir) {
            const uint32_t mid = il + ((ir - il) >> 1);
            if (tb->f[mid] <= nf) il = mid + 1;
            else ir = mid;
        }
        InsertAt(ti, il, node);
    }

    // Resets every node currently in the open set (matches 0x0580f0..0x05812a) and clears set.
    void ResetAllNodesAndClear() noexcept {
        for (uint32_t bi = 0; bi < numBlocks_; ++bi) {
            OpenBlock* b = blocks_[bi];
            for (uint32_t i = b->head; i < b->tail; ++i) {
                ResetNodeFields(b->nodes[i]);
            }
            RecycleBlock(b);
        }
        numBlocks_ = 0;
        totalCount_ = 0;
    }

    // Clears set without dereferencing nodes (safe during FreeNodes).
    void ClearWithoutTouchingNodes() noexcept {
        for (uint32_t bi = 0; bi < numBlocks_; ++bi) {
            RecycleBlock(blocks_[bi]);
        }
        numBlocks_ = 0;
        totalCount_ = 0;
    }

    void FreeAllMemory() noexcept {
        ClearWithoutTouchingNodes();
        while (freeHead_) {
            OpenBlock* n = freeHead_->freeNext;
            std::free(freeHead_);
            freeHead_ = n;
        }
        std::free(blocks_);
        std::free(minF_);
        std::free(maxF_);
        blocks_ = nullptr;
        minF_ = nullptr;
        maxF_ = nullptr;
        dirCap_ = 0;
    }

private:
    PFNode* PrevNodeBefore(uint32_t bi, uint32_t idx) const noexcept {
        OpenBlock* b = blocks_[bi];
        if (idx > b->head) return b->nodes[idx - 1];
        if (bi > 0) return blocks_[bi - 1]->Back();
        return nullptr;
    }

    OpenBlock* AllocBlock() noexcept {
        if (freeHead_) {
            OpenBlock* b = freeHead_;
            freeHead_ = b->freeNext;
            b->freeNext = nullptr;
            b->head = 0;
            b->tail = 0;
            b->dirIdx = 0;
            return b;
        }
        auto* b = static_cast<OpenBlock*>(std::malloc(sizeof(OpenBlock)));
        if (b) {
            b->head = 0;
            b->tail = 0;
            b->dirIdx = 0;
            b->freeNext = nullptr;
        }
        return b;
    }

    void RecycleBlock(OpenBlock* b) noexcept {
        b->head = 0;
        b->tail = 0;
        b->freeNext = freeHead_;
        freeHead_ = b;
    }

    bool EnsureDirCap(uint32_t need) noexcept {
        if (need <= dirCap_) return true;
        uint32_t nextCap = dirCap_ ? (dirCap_ * 2) : 32;
        while (nextCap < need) nextCap *= 2;
        auto** nb = static_cast<OpenBlock**>(std::malloc(nextCap * sizeof(OpenBlock*)));
        auto* nmin = static_cast<int32_t*>(std::malloc(nextCap * sizeof(int32_t)));
        auto* nmax = static_cast<int32_t*>(std::malloc(nextCap * sizeof(int32_t)));
        if (!nb || !nmin || !nmax) {
            std::free(nb);
            std::free(nmin);
            std::free(nmax);
            return false;
        }
        if (numBlocks_ > 0) {
            std::memcpy(nb, blocks_, numBlocks_ * sizeof(OpenBlock*));
            std::memcpy(nmin, minF_, numBlocks_ * sizeof(int32_t));
            std::memcpy(nmax, maxF_, numBlocks_ * sizeof(int32_t));
        }
        std::free(blocks_);
        std::free(minF_);
        std::free(maxF_);
        blocks_ = nb;
        minF_ = nmin;
        maxF_ = nmax;
        dirCap_ = nextCap;
        return true;
    }

    void RemoveEmptyBlock(uint32_t bi) noexcept {
        OpenBlock* dead = blocks_[bi];
        const uint32_t rem = numBlocks_ - bi - 1;
        if (rem > 0) {
            std::memmove(blocks_ + bi, blocks_ + bi + 1, rem * sizeof(OpenBlock*));
            std::memmove(minF_ + bi, minF_ + bi + 1, rem * sizeof(int32_t));
            std::memmove(maxF_ + bi, maxF_ + bi + 1, rem * sizeof(int32_t));
            for (uint32_t i = bi; i < numBlocks_ - 1; ++i) {
                blocks_[i]->dirIdx = i;
            }
        }
        --numBlocks_;
        RecycleBlock(dead);
    }

    // Insert `node` into block `bi` before slot index `idx` (b->head <= idx <= b->tail).
    bool InsertAt(uint32_t bi, uint32_t idx, PFNode* node) noexcept {
        if (numBlocks_ == 0) {
            PushSingle(node);
            return numBlocks_ == 1;
        }

        OpenBlock* b = blocks_[bi];

        // If block is full (Len() == kBlockCap), split into two half-blocks first.
        if (b->Len() == kBlockCap) {
            if (!EnsureDirCap(numBlocks_ + 1)) return false;
            OpenBlock* right = AllocBlock();
            if (!right) return false;

            const uint32_t splitPos = b->head + kSplitHalf;
            const uint32_t rightLen = b->tail - splitPos;
            std::memcpy(right->f, b->f + splitPos, rightLen * sizeof(int32_t));
            std::memcpy(right->nodes, b->nodes + splitPos, rightLen * sizeof(PFNode*));
            right->head = 0;
            right->tail = rightLen;
            for (uint32_t i = 0; i < rightLen; ++i) {
                right->nodes[i]->prev = reinterpret_cast<PFNode*>(right);
            }
            b->tail = splitPos;

            // Insert `right` at bi + 1 in directory.
            const uint32_t moveDir = numBlocks_ - (bi + 1);
            if (moveDir > 0) {
                std::memmove(blocks_ + bi + 2, blocks_ + bi + 1, moveDir * sizeof(OpenBlock*));
                std::memmove(minF_ + bi + 2, minF_ + bi + 1, moveDir * sizeof(int32_t));
                std::memmove(maxF_ + bi + 2, maxF_ + bi + 1, moveDir * sizeof(int32_t));
            }
            ++numBlocks_;
            blocks_[bi + 1] = right;
            for (uint32_t i = bi + 1; i < numBlocks_; ++i) {
                blocks_[i]->dirIdx = i;
            }
            minF_[bi] = b->f[b->head];
            maxF_[bi] = b->f[b->tail - 1];
            minF_[bi + 1] = right->f[0];
            maxF_[bi + 1] = right->f[rightLen - 1];

            if (idx > splitPos) {
                idx -= splitPos;
                ++bi;
                b = right;
            }
        }

        // Fast prepend into free headroom if inserting at head and head > 0.
        if (idx == b->head && b->head > 0) {
            --b->head;
            b->f[b->head] = node->f;
            b->nodes[b->head] = node;
            node->prev = reinterpret_cast<PFNode*>(b);
            node->next = nullptr;
            minF_[bi] = node->f;
            ++totalCount_;
            return true;
        }

        // If tail == kBlockCap, compact left to make room at tail (guaranteed head > 0 since Len() < kBlockCap).
        if (b->tail == kBlockCap) {
            const uint32_t len = b->Len();
            const uint32_t oldHead = b->head;
            std::memmove(b->f, b->f + oldHead, len * sizeof(int32_t));
            std::memmove(b->nodes, b->nodes + oldHead, len * sizeof(PFNode*));
            b->head = 0;
            b->tail = len;
            idx -= oldHead;
        }

        const uint32_t shiftCnt = b->tail - idx;
        if (shiftCnt > 0) {
            std::memmove(b->f + idx + 1, b->f + idx, shiftCnt * sizeof(int32_t));
            std::memmove(b->nodes + idx + 1, b->nodes + idx, shiftCnt * sizeof(PFNode*));
        }
        b->f[idx] = node->f;
        b->nodes[idx] = node;
        ++b->tail;
        node->prev = reinterpret_cast<PFNode*>(b);
        node->next = nullptr;
        minF_[bi] = b->f[b->head];
        maxF_[bi] = b->f[b->tail - 1];
        ++totalCount_;
        return true;
    }

    OpenBlock** blocks_ = nullptr;
    int32_t* minF_ = nullptr;
    int32_t* maxF_ = nullptr;
    uint32_t numBlocks_ = 0;
    uint32_t dirCap_ = 0;
    uint32_t totalCount_ = 0;
    OpenBlock* freeHead_ = nullptr;
};

// -----------------------------------------------------------------------------
// DirtyFlagTracker: tracks primary-grid nodes whose `flags & 1` transitioned 0->1.
// -----------------------------------------------------------------------------
struct DirtyFlagTracker {
    PFNode** nodes = nullptr;
    uint32_t count = 0;
    uint32_t cap = 0;
    bool tracked = false;

    void Push(PFNode* node) noexcept {
        if (count == cap) {
            const uint32_t nextCap = cap ? (cap * 2) : 256;
            auto** nb = static_cast<PFNode**>(std::malloc(nextCap * sizeof(PFNode*)));
            if (!nb) {
                // OOM fallback: force full sweep on next reset so correctness is preserved.
                tracked = false;
                return;
            }
            if (count > 0) {
                std::memcpy(nb, nodes, count * sizeof(PFNode*));
            }
            std::free(nodes);
            nodes = nb;
            cap = nextCap;
        }
        nodes[count++] = node;
    }

    uint32_t ClearAllFlags() noexcept {
        const uint32_t n = count;
        PFNode** p = nodes;
        for (uint32_t i = 0; i < n; ++i) {
            p[i]->flags &= static_cast<uint8_t>(~1u);
        }
        count = 0;
        return n;
    }

    void FreeAllMemory() noexcept {
        std::free(nodes);
        nodes = nullptr;
        count = 0;
        cap = 0;
        tracked = false;
    }
};

struct InstanceState {
    ChunkedOpenSet openSet;
    DirtyFlagTracker dirty;

    void ResetOnFreeNodes() noexcept {
        openSet.ClearWithoutTouchingNodes();
        dirty.count = 0;
        dirty.tracked = false;
    }
};

// -----------------------------------------------------------------------------
// Lock-free open-addressed registry mapping PFInstance* -> InstanceState*.
// Trivially destructible (zero atexit destructors, zero OS locks on hot path).
// -----------------------------------------------------------------------------
template <size_t Capacity = 1024>
struct InstanceRegistry {
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be power of 2");

    struct Slot {
        std::atomic<uintptr_t> key{0};   // 0=empty, 1=claiming, else PFInstance*
        std::atomic<InstanceState*> val{nullptr};
    };

    Slot slots[Capacity];

    static size_t HashPtr(uintptr_t k) noexcept {
        uint64_t x = static_cast<uint64_t>(k) >> 4;
        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdULL;
        x ^= x >> 33;
        return static_cast<size_t>(x) & (Capacity - 1);
    }

    InstanceState* Find(const void* pf) noexcept {
        const uintptr_t k = reinterpret_cast<uintptr_t>(pf);
        if (k <= 1) return nullptr;
        size_t idx = HashPtr(k);
        for (size_t probe = 0; probe < Capacity; ++probe) {
            const uintptr_t cur = slots[idx].key.load(std::memory_order_acquire);
            if (cur == k) {
                return slots[idx].val.load(std::memory_order_acquire);
            }
            if (cur == 0) return nullptr;
            idx = (idx + 1) & (Capacity - 1);
        }
        return nullptr;
    }

    InstanceState* GetOrCreate(const void* pf) noexcept {
        const uintptr_t k = reinterpret_cast<uintptr_t>(pf);
        if (k <= 1) return nullptr;
        size_t idx = HashPtr(k);
        for (size_t probe = 0; probe < Capacity; ++probe) {
            uintptr_t cur = slots[idx].key.load(std::memory_order_acquire);
            if (cur == k) {
                return slots[idx].val.load(std::memory_order_acquire);
            }
            if (cur == 0) {
                uintptr_t expected = 0;
                if (slots[idx].key.compare_exchange_strong(
                        expected, 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    auto* st = static_cast<InstanceState*>(std::calloc(1, sizeof(InstanceState)));
                    if (!st) {
                        slots[idx].key.store(0, std::memory_order_release);
                        return nullptr;
                    }
                    slots[idx].val.store(st, std::memory_order_release);
                    slots[idx].key.store(k, std::memory_order_release);
                    return st;
                }
                // Lost race; re-check this same slot.
                cur = expected;
                if (cur == k) return slots[idx].val.load(std::memory_order_acquire);
            }
            while (cur == 1) {
                cur = slots[idx].key.load(std::memory_order_acquire);
            }
            if (cur == k) return slots[idx].val.load(std::memory_order_acquire);
            idx = (idx + 1) & (Capacity - 1);
        }
        return nullptr;
    }
};

// Hex neighbor coordinate step matching CreateChildren (0x057d5f..0x057e4e).
inline int32_t HexFloorDiv2(int32_t v) noexcept {
    return (v >= 0) ? (v >> 1) : ((v - 1) / 2);
}

inline int32_t WrapCoord(int32_t v, int32_t dim) noexcept {
    if (v < 0) {
        if (v + dim > 0) return v + dim;
        return dim + (v % dim);
    }
    if (v >= dim) {
        if (v - dim < dim) return v - dim;
        return v % dim;
    }
    return v;
}

}  // namespace civ6perf::pathfinder_fast
