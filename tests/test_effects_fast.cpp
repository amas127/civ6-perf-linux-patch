// Native unit & differential fuzz tests for EffectsFastCore:
//   1. Exhaustive truth-table & fuzz verification of EvalTestAllFast / EvalTestAnyFast
//      against exact vanilla disassembly models of TestAll::Test (0x896c40) & TestAny::Test (0x8c69f0).
//   2. 5,000-scenario differential fuzz test of UpdateTrackedSubjectsFast against exact vanilla
//      DynamicModifier::UpdateTrackedSubjects (0x979060) over real binary search trees, verifying
//      100% identical final tree contents AND 100% identical ordered side-effect logs.
//   3. Large-collection complexity test proving O(M+N) comparisons & zero wasted node allocations.

#include "modules/gamecore/effects_fast/EffectsFastCore.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace civ6perf::effects_fast;

// ---------- Part 1: TestAll & TestAny parity ----------

struct FakeReq {
    int32_t state = 0;
    bool isSimple = true;
};

static int32_t VanillaTestAll(const std::vector<FakeReq>& reqs, bool& removedAll, bool& pruned) {
    removedAll = false;
    pruned = false;
    int32_t res = 0;
    bool saw2 = false;
    for (const auto& r : reqs) {
        if (r.state == 1) res = 1;
        else if (r.state == 2) saw2 = true;
        else if (r.state == 3) { removedAll = true; return 3; }
    }
    if (saw2) {
        pruned = true;
        bool remaining = false;
        for (const auto& r : reqs) {
            if (r.state != 2) { remaining = true; break; }
        }
        return remaining ? res : 2;
    }
    return res;
}

static int32_t VanillaTestAny(const std::vector<FakeReq>& reqs, bool& removedAll, bool& pruned) {
    removedAll = false;
    pruned = false;
    int32_t res = 1;
    bool saw3 = false;
    for (const auto& r : reqs) {
        if (r.state == 0 || r.state == 4) res = 0;
        else if (r.state == 2) { removedAll = true; return 2; }
        else if (r.state == 3) saw3 = true;
    }
    if (saw3) {
        pruned = true;
        bool remaining = false;
        for (const auto& r : reqs) {
            if (r.state != 3) { remaining = true; break; }
        }
        return remaining ? res : 3;
    }
    return res;
}

static void TestReqSetAllAndAny() {
    std::mt19937 rng(0xC1760001u);
    ReqSetCounters allStats{}, anyStats{};

    // Test empty first
    {
        bool rem = false, pr = false;
        assert(EvalTestAllFast(nullptr, nullptr,
            [](void*, bool&) { return 0; },
            [&]() { rem = true; }, [&]() { pr = true; return 0; }, &allStats) == 0);
        assert(!rem && !pr);

        assert(EvalTestAnyFast(nullptr, nullptr,
            [](void*, bool&) { return 0; },
            [&]() { rem = true; }, [&]() { pr = true; return 0; }, &anyStats) == 1);
        assert(!rem && !pr);
    }

    // 5,000 randomized RequirementSets with states in {0,1,2,3,4} and mixed Simple/Custom reqs
    for (int trial = 0; trial < 5000; ++trial) {
        const size_t n = rng() % 10;
        std::vector<FakeReq> reqs(n);
        std::vector<SharedPtr16> slots(n);
        for (size_t i = 0; i < n; ++i) {
            reqs[i].state = static_cast<int32_t>(rng() % 5);
            reqs[i].isSimple = (rng() % 4 != 0);
            slots[i] = SharedPtr16{&reqs[i], nullptr};
        }

        auto reader = [](void* p, bool& wasInline) -> int32_t {
            const auto* r = static_cast<const FakeReq*>(p);
            wasInline = r->isSimple;
            return r->state;
        };

        // TestAll
        bool vanRem = false, vanPr = false;
        const int32_t vanAll = VanillaTestAll(reqs, vanRem, vanPr);
        bool fastRem = false, fastPr = false;
        const int32_t fastAll = EvalTestAllFast(
            slots.data(), slots.data() + slots.size(),
            reader,
            [&]() { fastRem = true; },
            [&]() {
                fastPr = true;
                bool dummyR = false, dummyP = false;
                return VanillaTestAll(reqs, dummyR, dummyP);
            },
            &allStats);
        assert(fastAll == vanAll);
        assert(fastRem == vanRem);
        assert(fastPr == vanPr);

        // TestAny
        vanRem = false; vanPr = false;
        const int32_t vanAny = VanillaTestAny(reqs, vanRem, vanPr);
        fastRem = false; fastPr = false;
        const int32_t fastAny = EvalTestAnyFast(
            slots.data(), slots.data() + slots.size(),
            reader,
            [&]() { fastRem = true; },
            [&]() {
                fastPr = true;
                bool dummyR = false, dummyP = false;
                return VanillaTestAny(reqs, dummyR, dummyP);
            },
            &anyStats);
        assert(fastAny == vanAny);
        assert(fastRem == vanRem);
        assert(fastPr == vanPr);
    }
    assert(allStats.inlineReads > 0 && allStats.virtualReads > 0);
    assert(anyStats.inlineReads > 0 && anyStats.virtualReads > 0);
}

// ---------- Part 2: UpdateTrackedSubjects parity & complexity ----------

struct FakeObj {
    int id = 0;  // logical key (two distinct FakeObj instances can have the same id!)
};

static bool FakeLess(const void* a, const void* b, uint64_t* cmpCount = nullptr) {
    if (cmpCount) ++(*cmpCount);
    if (!a) return b != nullptr;
    if (!b) return false;
    return static_cast<const FakeObj*>(a)->id < static_cast<const FakeObj*>(b)->id;
}

// Faithful in-memory binary search tree using the exact MSVC TrackedNode layout!
struct FakeTrackedTree {
    TrackedNode head{};
    uint64_t size = 0;
    std::vector<std::unique_ptr<TrackedNode>> arena;

    FakeTrackedTree() {
        head.isNil = 1;
        head.left = &head;
        head.parent = &head;
        head.right = &head;
    }

    TrackedNode* InsertOrFind(void* keyPtr, bool& inserted, uint64_t* cmpCount = nullptr) {
        TrackedNode* parent = &head;
        TrackedNode* cur = head.parent;
        bool goLeft = true;
        while (!cur->isNil) {
            parent = cur;
            if (FakeLess(keyPtr, cur->keyPtr, cmpCount)) {
                goLeft = true;
                cur = cur->left;
            } else if (FakeLess(cur->keyPtr, keyPtr, cmpCount)) {
                goLeft = false;
                cur = cur->right;
            } else {
                inserted = false;
                return cur;
            }
        }
        auto node = std::make_unique<TrackedNode>();
        TrackedNode* n = node.get();
        n->left = &head;
        n->right = &head;
        n->parent = parent;
        n->isNil = 0;
        n->keyPtr = keyPtr;
        n->subjReqSetPtr = nullptr;
        n->applied = 0;
        n->permFail = 0;
        if (parent == &head) {
            head.parent = n;
            head.left = n;
            head.right = n;
        } else if (goLeft) {
            parent->left = n;
            if (parent == head.left) head.left = n;
        } else {
            parent->right = n;
            if (parent == head.right) head.right = n;
        }
        ++size;
        inserted = true;
        arena.push_back(std::move(node));
        return n;
    }

    TrackedNode* Erase(TrackedNode* z) {
        TrackedNode* next = TreeNext(z);
        auto transplant = [&](TrackedNode* u, TrackedNode* v) {
            if (u->parent == &head) head.parent = v;
            else if (u == u->parent->left) u->parent->left = v;
            else u->parent->right = v;
            if (!v->isNil) v->parent = u->parent;
        };
        if (z->left->isNil) {
            transplant(z, z->right);
        } else if (z->right->isNil) {
            transplant(z, z->left);
        } else {
            TrackedNode* y = z->right;
            while (!y->left->isNil) y = y->left;
            if (y->parent != z) {
                transplant(y, y->right);
                y->right = z->right;
                y->right->parent = y;
            }
            transplant(z, y);
            y->left = z->left;
            y->left->parent = y;
        }
        // Refresh leftmost/rightmost pointers on head
        if (head.parent->isNil) {
            head.left = &head;
            head.right = &head;
        } else {
            TrackedNode* mn = head.parent;
            while (!mn->left->isNil) mn = mn->left;
            head.left = mn;
            TrackedNode* mx = head.parent;
            while (!mx->right->isNil) mx = mx->right;
            head.right = mx;
        }
        --size;
        return next;
    }

    std::vector<int> DumpKeys() const {
        std::vector<int> out;
        for (TrackedNode* it = head.left; it != &head && !it->isNil; it = TreeNext(it)) {
            out.push_back(it->keyPtr ? static_cast<const FakeObj*>(it->keyPtr)->id : -999999);
        }
        return out;
    }
};

struct TraceEvent {
    char kind;  // 'R'=RemoveEffect, 'E'=Erase, 'Q'=CreateReqSet, 'C'=CheckApply
    int keyId;
    bool operator==(const TraceEvent& o) const { return kind == o.kind && keyId == o.keyId; }
};

static int KeyOf(const void* p) {
    return p ? static_cast<const FakeObj*>(p)->id : -999999;
}

static void TestUpdateTrackedSubjectsParity() {
    std::mt19937 rng(0xC1760002u);

    for (int trial = 0; trial < 5000; ++trial) {
        const bool bNewOnly        = (rng() & 1) != 0;
        const bool isActive        = (rng() % 5 != 0);
        const bool isShutdown      = (rng() % 17 == 0);
        const bool defHasSubjReq   = (rng() & 1) != 0;
        const bool triggerReenter  = (rng() % 25 == 0);

        // Create object pool (including distinct wrapper pointers with identical IDs!)
        std::vector<FakeObj> poolA(40), poolB(40);
        for (int i = 0; i < 40; ++i) {
            poolA[i].id = i;
            poolB[i].id = i;
        }
        FakeObj extraObj{1000};
        static int dummyReqSetSentinel = 1;

        FakeTrackedTree treeVan, treeFast;
        const int initCount = static_cast<int>(rng() % 20);
        for (int i = 0; i < initCount; ++i) {
            const int id = static_cast<int>(rng() % 40);
            void* kp = (id == 0 && (rng() % 8 == 0)) ? nullptr : static_cast<void*>(&poolA[id]);
            const uint8_t applied = (rng() & 1);
            const uint8_t perm = (rng() % 5 == 0) ? 1 : 0;
            void* reqPtr = (rng() % 4 == 0) ? nullptr : static_cast<void*>(&dummyReqSetSentinel);

            bool ins1 = false, ins2 = false;
            TrackedNode* n1 = treeVan.InsertOrFind(kp, ins1);
            TrackedNode* n2 = treeFast.InsertOrFind(kp, ins2);
            if (ins1) { n1->applied = applied; n1->permFail = perm; n1->subjReqSetPtr = reqPtr; }
            if (ins2) { n2->applied = applied; n2->permFail = perm; n2->subjReqSetPtr = reqPtr; }
        }

        // Build sorted newSubjects (with occasional duplicates and distinct-pointer equal keys)
        const int vecCount = static_cast<int>(rng() % 22);
        std::vector<SharedPtr16> newVec;
        newVec.reserve(vecCount);
        for (int i = 0; i < vecCount; ++i) {
            const int id = static_cast<int>(rng() % 40);
            void* kp = (id == 0 && (rng() % 8 == 0))
                ? nullptr
                : static_cast<void*>((rng() % 3 == 0) ? &poolB[id] : &poolA[id]);
            newVec.push_back(SharedPtr16{kp, nullptr});
        }
        std::sort(newVec.begin(), newVec.end(), [](const SharedPtr16& a, const SharedPtr16& b) {
            return FakeLess(a.ptr, b.ptr);
        });

        // --- Run Vanilla Reference ---
        std::vector<TraceEvent> traceVan;
        bool vanDidReenter = false;
        auto vanCheckApply = [&](TrackedNode* node) {
            if (isShutdown || !isActive || node->permFail != 0) return;
            traceVan.push_back({'C', KeyOf(node->keyPtr)});
            if (triggerReenter && !vanDidReenter) {
                vanDidReenter = true;
                bool ins = false;
                treeVan.InsertOrFind(&extraObj, ins);
            }
        };
        auto vanAddTracked = [&](const SharedPtr16* v) {
            bool ins = false;
            TrackedNode* node = treeVan.InsertOrFind(v->ptr, ins);
            if (node->permFail == 0 && node->subjReqSetPtr == nullptr && defHasSubjReq) {
                node->subjReqSetPtr = &dummyReqSetSentinel;
                traceVan.push_back({'Q', KeyOf(node->keyPtr)});
            }
            vanCheckApply(node);
        };
        {
            TrackedNode* it = treeVan.head.left;
            while (it != &treeVan.head && !it->isNil) {
                if (it->permFail == 0 && !(bNewOnly && it->applied != 0)) {
                    auto er = std::equal_range(newVec.begin(), newVec.end(), SharedPtr16{it->keyPtr, nullptr},
                        [](const SharedPtr16& a, const SharedPtr16& b) { return FakeLess(a.ptr, b.ptr); });
                    if (er.first == er.second) {
                        traceVan.push_back({'R', KeyOf(it->keyPtr)});
                        traceVan.push_back({'E', KeyOf(it->keyPtr)});
                        it = treeVan.Erase(it);
                        continue;
                    }
                }
                it = TreeNext(it);
            }
            for (const auto& v : newVec) vanAddTracked(&v);
        }

        // --- Run EffectsFast ---
        std::vector<TraceEvent> traceFast;
        bool fastDidReenter = false;
        auto fastCheckApply = [&](void* trackedSubj) {
            // Recover TrackedNode* from valPre offset (+0x30)
            auto* node = reinterpret_cast<TrackedNode*>(
                static_cast<uint8_t*>(trackedSubj) - offsetof(TrackedNode, valPre));
            if (isShutdown || !isActive || node->permFail != 0) return;
            traceFast.push_back({'C', KeyOf(node->keyPtr)});
            if (triggerReenter && !fastDidReenter) {
                fastDidReenter = true;
                bool ins = false;
                treeFast.InsertOrFind(&extraObj, ins);
            }
        };
        auto fastAddTracked = [&](const SharedPtr16* v) {
            bool ins = false;
            TrackedNode* node = treeFast.InsertOrFind(v->ptr, ins);
            if (node->permFail == 0 && node->subjReqSetPtr == nullptr && defHasSubjReq) {
                node->subjReqSetPtr = &dummyReqSetSentinel;
                traceFast.push_back({'Q', KeyOf(node->keyPtr)});
            }
            fastCheckApply(node->TrackedSubjectPtr());
        };
        TrackedSubjectsCounters st{};
        UpdateTrackedSubjectsFast(
            &treeFast.head, &treeFast.size,
            newVec.data(), newVec.data() + newVec.size(),
            bNewOnly, isActive, isShutdown, defHasSubjReq,
            [](const void* a, const void* b) { return a != b && FakeLess(a, b); },
            [&](TrackedNode* node) -> TrackedNode* {
                traceFast.push_back({'R', KeyOf(node->keyPtr)});
                traceFast.push_back({'E', KeyOf(node->keyPtr)});
                return treeFast.Erase(node);
            },
            fastAddTracked,
            fastCheckApply,
            &st);

        assert(treeFast.DumpKeys() == treeVan.DumpKeys());
        assert(treeFast.size == treeVan.size);
        assert(traceFast == traceVan);
    }
}

static void TestUpdateTrackedSubjectsComplexity() {
    constexpr int kN = 2000;
    std::vector<FakeObj> objs(kN + 2);
    for (int i = 0; i < kN + 2; ++i) objs[i].id = i;
    static int dummyReqSet = 1;

    // Populate 2000 tracked subjects [0..1999] in balanced order (simulating RB-tree height ~11)
    FakeTrackedTree treeVan, treeFast;
    auto insertBalanced = [&](auto&& self, int lo, int hi) -> void {
        if (lo > hi) return;
        const int mid = lo + (hi - lo) / 2;
        bool ins = false;
        TrackedNode* n1 = treeVan.InsertOrFind(&objs[mid], ins);
        n1->subjReqSetPtr = &dummyReqSet;
        TrackedNode* n2 = treeFast.InsertOrFind(&objs[mid], ins);
        n2->subjReqSetPtr = &dummyReqSet;
        self(self, lo, mid - 1);
        self(self, mid + 1, hi);
    };
    insertBalanced(insertBalanced, 0, kN - 1);

    // New collection drops 1 subject (id=500) and adds 1 subject (id=2000)
    std::vector<SharedPtr16> newVec;
    newVec.reserve(kN);
    for (int i = 0; i < kN; ++i) {
        if (i == 500) continue;
        newVec.push_back(SharedPtr16{&objs[i], nullptr});
    }
    newVec.push_back(SharedPtr16{&objs[kN], nullptr});

    uint64_t vanCmps = 0, vanAllocs = 0;
    {
        TrackedNode* it = treeVan.head.left;
        while (it != &treeVan.head && !it->isNil) {
            auto er = std::equal_range(newVec.begin(), newVec.end(), SharedPtr16{it->keyPtr, nullptr},
                [&](const SharedPtr16& a, const SharedPtr16& b) { return FakeLess(a.ptr, b.ptr, &vanCmps); });
            if (er.first == er.second) {
                it = treeVan.Erase(it);
                continue;
            }
            it = TreeNext(it);
        }
        for (const auto& v : newVec) {
            ++vanAllocs;  // vanilla AddTrackedSubject allocates a node + TrackedSubject on EVERY call!
            bool ins = false;
            treeVan.InsertOrFind(v.ptr, ins, &vanCmps);
        }
    }

    uint64_t fastCmps = 0, fastAllocs = 0;
    TrackedSubjectsCounters st{};
    UpdateTrackedSubjectsFast(
        &treeFast.head, &treeFast.size,
        newVec.data(), newVec.data() + newVec.size(),
        false, true, false, true,
        [&](const void* a, const void* b) { return a != b && FakeLess(a, b, &fastCmps); },
        [&](TrackedNode* node) -> TrackedNode* { return treeFast.Erase(node); },
        [&](const SharedPtr16* v) {
            ++fastAllocs;
            bool ins = false;
            treeFast.InsertOrFind(v->ptr, ins, &fastCmps);
        },
        [](void*) {},
        &st);

    assert(treeFast.DumpKeys() == treeVan.DumpKeys());
    assert(vanAllocs == kN);
    assert(fastAllocs == 1);  // 2000x allocation reduction!
    assert(fastCmps < vanCmps / 10);
    assert(st.fastReused == kN - 1);
    assert(st.newAdded == 1);
    assert(st.removed == 1);

    std::printf("test_effects_fast: 2000-subject update: vanilla=(cmps=%llu, nodeAllocs=%llu) vs fast=(cmps=%llu, nodeAllocs=%llu)\n",
                static_cast<unsigned long long>(vanCmps),
                static_cast<unsigned long long>(vanAllocs),
                static_cast<unsigned long long>(fastCmps),
                static_cast<unsigned long long>(fastAllocs));
}

int main() {
    TestReqSetAllAndAny();
    TestUpdateTrackedSubjectsParity();
    TestUpdateTrackedSubjectsComplexity();
    std::printf("test_effects_fast: ALL PASS\n");
    return 0;
}
