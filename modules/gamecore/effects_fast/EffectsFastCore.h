#pragma once

// Portable core algorithms for EffectsFast (GameCore_XP2):
//   1. Devirtualized RequirementSet evaluation (TestAll::Test & TestAny::Test)
//   2. O(M+N) two-pointer merge + zero-allocation existing-subject reuse for
//      DynamicModifier::UpdateTrackedSubjects.
//
// Zero Windows dependencies so every edge case is fuzz-tested natively via ctest.

#include <cstddef>
#include <cstdint>

namespace civ6perf::effects_fast {

// Matches std::shared_ptr<T> layout on MSVC x64 (16 bytes).
struct SharedPtr16 {
    void* ptr;
    void* ctrl;
};

// Matches MSVC x64 std::map<shared_ptr<IObject>, TrackedSubject> _Tree_node layout
// verified against GameCore_XP2_FinalRelease.dll (0x979060, 0x943d10, 0x949860):
//   +0x00 left, +0x08 parent, +0x10 right, +0x18 color, +0x19 isNil
//   +0x20 key (shared_ptr<IObject>: ptr at +0x20, ctrl at +0x28)
//   +0x30 TrackedSubject (value):
//         +0x20 from value (+0x50 from node): m_SubjectReqSet.ptr
//         +0x40 from value (+0x70 from node): m_bApplied
//         +0x41 from value (+0x71 from node): m_bPermanent / m_bPermFail
struct TrackedNode {
    TrackedNode* left;
    TrackedNode* parent;
    TrackedNode* right;
    uint8_t color;
    uint8_t isNil;
    uint8_t pad[6];
    void* keyPtr;           // +0x20
    void* keyCtrl;          // +0x28
    uint8_t valPre[0x20];   // +0x30..+0x4F (TrackedSubject +0x00..+0x1F)
    void* subjReqSetPtr;    // +0x50 (TrackedSubject +0x20)
    void* subjReqSetCtrl;   // +0x58 (TrackedSubject +0x28)
    uint8_t valMid[0x10];   // +0x60..+0x6F (TrackedSubject +0x30..+0x3F)
    uint8_t applied;        // +0x70 (TrackedSubject +0x40)
    uint8_t permFail;       // +0x71 (TrackedSubject +0x41)
    uint8_t valTail[6];     // +0x72..+0x77

    void* TrackedSubjectPtr() { return static_cast<void*>(valPre); }
};

static_assert(offsetof(TrackedNode, isNil) == 0x19, "MSVC _Tree_node isNil offset");
static_assert(offsetof(TrackedNode, keyPtr) == 0x20, "MSVC _Tree_node keyPtr offset");
static_assert(offsetof(TrackedNode, valPre) == 0x30, "TrackedSubject value offset");
static_assert(offsetof(TrackedNode, subjReqSetPtr) == 0x50, "TrackedSubject reqSet offset");
static_assert(offsetof(TrackedNode, applied) == 0x70, "TrackedSubject applied offset");
static_assert(offsetof(TrackedNode, permFail) == 0x71, "TrackedSubject permFail offset");

// Standard MSVC _Tree in-order successor (identical to 0x18097910c..0x18097915b).
inline TrackedNode* TreeNext(TrackedNode* p) {
    if (p->isNil) return p;
    if (!p->right->isNil) {
        p = p->right;
        while (!p->left->isNil) p = p->left;
        return p;
    }
    TrackedNode* parent = p->parent;
    while (!parent->isNil && p == parent->right) {
        p = parent;
        parent = parent->parent;
    }
    return parent;
}

struct ReqSetCounters {
    uint64_t calls = 0;
    uint64_t inlineReads = 0;
    uint64_t virtualReads = 0;
    uint64_t shortCircuitAlways = 0;
    uint64_t pruneFallbacks = 0;
};

// Exact behavior-preserving fast path for GameEffects::RequirementSets::TestAll::Test (0x896c40).
template <typename ReadStateFn, typename RemoveAllFn, typename FallbackPruneFn>
inline int32_t EvalTestAllFast(
    const SharedPtr16* begin,
    const SharedPtr16* end,
    ReadStateFn&& readState,
    RemoveAllFn&& onRemoveAll,
    FallbackPruneFn&& onFallbackPrune,
    ReqSetCounters* stats = nullptr) {
    if (stats) ++stats->calls;
    if (begin == end) return 0;

    int32_t result = 0;
    bool hasAlwaysMet = false;
    for (const SharedPtr16* it = begin; it != end; ++it) {
        bool wasInline = false;
        const int32_t st = readState(it->ptr, wasInline);
        if (stats) {
            if (wasInline) ++stats->inlineReads;
            else ++stats->virtualReads;
        }
        if (st == 1) {
            result = 1;
        } else if (st == 2) {
            hasAlwaysMet = true;
        } else if (st == 3) {
            if (stats) ++stats->shortCircuitAlways;
            onRemoveAll();
            return 3;
        }
    }
    if (hasAlwaysMet) {
        if (stats) ++stats->pruneFallbacks;
        return onFallbackPrune();
    }
    return result;
}

// Exact behavior-preserving fast path for GameEffects::RequirementSets::TestAny::Test (0x8c69f0).
template <typename ReadStateFn, typename RemoveAllFn, typename FallbackPruneFn>
inline int32_t EvalTestAnyFast(
    const SharedPtr16* begin,
    const SharedPtr16* end,
    ReadStateFn&& readState,
    RemoveAllFn&& onRemoveAll,
    FallbackPruneFn&& onFallbackPrune,
    ReqSetCounters* stats = nullptr) {
    if (stats) ++stats->calls;
    if (begin == end) return 1;

    int32_t result = 1;
    bool hasAlwaysUnmet = false;
    for (const SharedPtr16* it = begin; it != end; ++it) {
        bool wasInline = false;
        const int32_t st = readState(it->ptr, wasInline);
        if (stats) {
            if (wasInline) ++stats->inlineReads;
            else ++stats->virtualReads;
        }
        if ((static_cast<uint32_t>(st) & 0xFFFFFFFBu) == 0u) {
            result = 0;
        } else if (st == 2) {
            if (stats) ++stats->shortCircuitAlways;
            onRemoveAll();
            return 2;
        } else if (st == 3) {
            hasAlwaysUnmet = true;
        }
    }
    if (hasAlwaysUnmet) {
        if (stats) ++stats->pruneFallbacks;
        return onFallbackPrune();
    }
    return result;
}

struct TrackedSubjectsCounters {
    uint64_t calls = 0;
    uint64_t removed = 0;
    uint64_t newAdded = 0;
    uint64_t fastReused = 0;
    uint64_t skippedInactiveOrPerm = 0;
    uint64_t reqSetFallbacks = 0;
    uint64_t reentrantFallbacks = 0;
};

// Exact behavior-preserving O(M+N) two-pointer implementation of
// DynamicModifier::UpdateTrackedSubjects (0x979060).
//
// Preserves the exact two-phase side-effect order of vanilla:
//   Phase 1: RemoveEffect + map.erase for tracked subjects absent from sorted newSubjects
//   Phase 2: AddTrackedSubject (for genuinely new subjects) or direct CheckApplyEffects
//            (for already-tracked subjects, eliminating malloc/TrackedSubject ctor/free/refcount churn).
template <typename LessObjFn, typename RemoveAndEraseFn, typename AddTrackedFn, typename CheckApplyFn>
inline void UpdateTrackedSubjectsFast(
    TrackedNode* head,
    const uint64_t* mapSizePtr,
    const SharedPtr16* vecBegin,
    const SharedPtr16* vecEnd,
    bool bNewOnly,
    bool isActive,
    bool isShutdown,
    bool defHasSubjReqSet,
    LessObjFn&& lessObj,
    RemoveAndEraseFn&& removeAndErase,
    AddTrackedFn&& addTracked,
    CheckApplyFn&& checkApply,
    TrackedSubjectsCounters* stats = nullptr) {
    if (stats) ++stats->calls;

    // Phase 1: Linear merge against sorted newSubjects (replaces M * equal_range binary searches).
    {
        TrackedNode* it = head->left;
        const SharedPtr16* v = vecBegin;
        while (it != head && !it->isNil) {
            if (it->permFail == 0 && !(bNewOnly && it->applied != 0)) {
                while (v < vecEnd && lessObj(v->ptr, it->keyPtr)) {
                    ++v;
                }
                const bool found = (v < vecEnd) && (v->ptr == it->keyPtr || !lessObj(it->keyPtr, v->ptr));
                if (!found) {
                    if (stats) ++stats->removed;
                    it = removeAndErase(it);
                    continue;
                }
                // Map keys are strictly unique, so next map key is strictly > *v.
                // Advancing v here lands directly on the next matching pointer in the common
                // no-duplicate case (zero virtual LessThan calls across unchanged subjects).
                ++v;
            }
            it = TreeNext(it);
        }
    }

    // Phase 2: Linear merge to reuse existing TrackedSubject nodes without AddTrackedSubject's
    // unconditional heap allocation + TrackedSubject construction + atomic refcount churn.
    {
        TrackedNode* it = head->left;
        bool reentrant = false;
        for (const SharedPtr16* v = vecBegin; v < vecEnd; ++v) {
            if (reentrant) {
                if (stats) ++stats->reentrantFallbacks;
                addTracked(v);
                continue;
            }
            while (it != head && !it->isNil && lessObj(it->keyPtr, v->ptr)) {
                it = TreeNext(it);
            }
            const bool exists = (it != head && !it->isNil) &&
                                (it->keyPtr == v->ptr || !lessObj(v->ptr, it->keyPtr));
            if (!exists) {
                if (stats) ++stats->newAdded;
                const uint64_t beforeSize = *mapSizePtr;
                addTracked(v);
                if (*mapSizePtr != beforeSize + 1) {
                    reentrant = true;
                }
                continue;
            }

            // Already tracked: check AddTrackedSubject's exact SubjectReqSet creation condition.
            const bool needsReqSet = (it->permFail == 0) &&
                                     (it->subjReqSetPtr == nullptr) &&
                                     defHasSubjReqSet;
            if (needsReqSet) {
                if (stats) ++stats->reqSetFallbacks;
                const uint64_t beforeSize = *mapSizePtr;
                addTracked(v);
                if (*mapSizePtr != beforeSize) {
                    reentrant = true;
                }
                continue;
            }

            // Skip redundant CheckApplyEffects when proven immediate-return-false (0x949872..0x949896).
            if (stats) ++stats->fastReused;
            if (isShutdown || !isActive || it->permFail != 0) {
                if (stats) ++stats->skippedInactiveOrPerm;
                continue;
            }

            const uint64_t beforeSize = *mapSizePtr;
            checkApply(it->TrackedSubjectPtr());
            if (*mapSizePtr != beforeSize) {
                reentrant = true;
            }
        }
    }
}

}  // namespace civ6perf::effects_fast
