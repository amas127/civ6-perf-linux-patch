// Native unit tests for AllocatorFast routing & 2-phase install policy.

#include "modules/global/allocator_fast/AllocatorFastCore.h"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>

using namespace civ6perf::allocator_fast;

static void TestInstallOrderInvariants() {
    // All deallocation/resize/query hooks MUST precede allocation hooks (malloc/calloc/_aligned_malloc).
    size_t maxFreeLikeIdx = 0;
    size_t minAllocIdx = kTotalExportCount;
    size_t requiredCount = 0;
    bool hasAlignedMsize = false;

    for (size_t i = 0; i < kTotalExportCount; ++i) {
        const auto& spec = kExportInstallOrder[i];
        if (spec.required) ++requiredCount;
        if (std::strcmp(spec.name, "_aligned_msize") == 0) {
            hasAlignedMsize = true;
            assert(spec.required);
        }
        const bool isAlloc = (spec.slot == kSlotMalloc ||
                              spec.slot == kSlotCalloc ||
                              spec.slot == kSlotAlignedMalloc);
        if (isAlloc) {
            if (i < minAllocIdx) minAllocIdx = i;
        } else {
            if (i > maxFreeLikeIdx) maxFreeLikeIdx = i;
        }
    }

    assert(requiredCount == kRequiredExportCount);
    assert(hasAlignedMsize);
    assert(maxFreeLikeIdx < minAllocIdx);
}

static void TestRequiredBitmask() {
    uint32_t allReq = 0;
    for (const auto& spec : kExportInstallOrder) {
        if (spec.required) {
            allReq |= (1u << static_cast<size_t>(spec.slot));
        }
    }
    // All 9 required exports hooked -> valid even without optional _recalloc/_expand.
    assert(AllRequiredExportsHooked(allReq));

    // Missing ANY single required export (including _aligned_msize) -> must fail.
    for (const auto& spec : kExportInstallOrder) {
        if (spec.required) {
            const uint32_t missingOne = allReq & ~(1u << static_cast<size_t>(spec.slot));
            assert(!AllRequiredExportsHooked(missingOne));
        }
    }
}

static void TestPointerRouting() {
    int dummy = 0;
    assert(RouteExistingPtr(nullptr, false) == PtrRoute::NullNoOp);
    assert(RouteExistingPtr(nullptr, true) == PtrRoute::NullNoOp);
    assert(RouteExistingPtr(&dummy, true) == PtrRoute::Mimalloc);
    assert(RouteExistingPtr(&dummy, false) == PtrRoute::OriginalCrt);

    std::atomic<bool> active{false};
    assert(!ShouldAllocateFromMimalloc(active));
    active.store(true, std::memory_order_release);
    assert(ShouldAllocateFromMimalloc(active));
    // Shutdown / OnProcessExit clears allocActive, stopping new mimalloc allocations
    // while existing mimalloc pointers still route to mimalloc via RouteExistingPtr.
    active.store(false, std::memory_order_relaxed);
    assert(!ShouldAllocateFromMimalloc(active));
    assert(RouteExistingPtr(&dummy, true) == PtrRoute::Mimalloc);
}

int main() {
    TestInstallOrderInvariants();
    TestRequiredBitmask();
    TestPointerRouting();
    std::printf("test_allocator_fast: ALL PASS\n");
    return 0;
}
