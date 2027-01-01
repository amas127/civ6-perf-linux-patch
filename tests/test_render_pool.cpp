// Native unit tests for RenderPoolFast (CommandStream pre-growth & invocation pointer fixup).

#include "modules/global/render_pool/RenderPoolCore.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace civ6perf::renderpool;

namespace {

struct TrackedHeap {
    int allocs = 0;
    int frees = 0;

    void* Alloc(size_t n) {
        ++allocs;
        void* p = nullptr;
        int rc = posix_memalign(&p, 16, n ? n : 16);
        assert(rc == 0 && p != nullptr);
        std::memset(p, 0xCC, n);  // Poison memory to verify zero-init of invocation headers.
        return p;
    }
    void Free(void* p) {
        if (p) {
            ++frees;
            std::free(p);
        }
    }
};

static void TestSizingPolicies() {
    assert(AlignUp16(0) == 0);
    assert(AlignUp16(1) == 16);
    assert(AlignUp16(16) == 16);
    assert(AlignUp16(17) == 32);

    // First grow from 0 or 128 jumps straight to minInitialCap (1024).
    assert(ComputeNextInvCap(0, 1024) == 1024);
    assert(ComputeNextInvCap(128, 1024) == 1024);
    assert(ComputeNextInvCap(1024, 1024) == 2048);

    // Staging mem jumps to at least 2 MiB, then doubles or satisfies larger requests.
    const uint32_t k2MiB = 2u * 1024u * 1024u;
    assert(ComputeNextMemCap(0, 64, k2MiB) == k2MiB);
    assert(ComputeNextMemCap(65536, 100000, k2MiB) == k2MiB);
    assert(ComputeNextMemCap(k2MiB, k2MiB + 32, k2MiB) == 2u * k2MiB);
    assert(ComputeNextMemCap(k2MiB, 5u * k2MiB + 5, k2MiB) == AlignUp16(5u * k2MiB + 5));
    std::printf("[PASS] TestSizingPolicies\n");
}

static void TestGrowInvocationArrayPreservesEntries() {
    TrackedHeap heap;
    auto alloc = [&](size_t n) { return heap.Alloc(n); };
    auto dealloc = [&](void* p) { heap.Free(p); };

    CommandStreamFields cs{};
    // Grow from empty (0 -> 1024).
    assert(GrowInvocationArray(&cs, 1024, alloc, dealloc));
    assert(cs.invCap == 1024);
    assert(cs.invArr != nullptr);
    for (uint32_t i = 0; i < 1024; ++i) {
        assert(cs.invArr[i].field00 == 0);
        assert(cs.invArr[i].field08 == 0);
    }

    // Populate 15 entries and grow again (1024 -> 2048).
    cs.invCount = 15;
    for (uint32_t i = 0; i < 15; ++i) {
        cs.invArr[i].field00 = 0x1000ull + i;
        cs.invArr[i].field08 = 0x2000ull + i;
        cs.invArr[i].dataPtr = reinterpret_cast<uint8_t*>(0x400000ull + i * 64);
        cs.invArr[i].rowPitch = 256 + i;
    }

    assert(GrowInvocationArray(&cs, 2048, alloc, dealloc));
    assert(cs.invCap == 2048);
    assert(heap.allocs == 2 && heap.frees == 1);
    for (uint32_t i = 0; i < 15; ++i) {
        assert(cs.invArr[i].field00 == 0x1000ull + i);
        assert(cs.invArr[i].field08 == 0x2000ull + i);
        assert(cs.invArr[i].dataPtr == reinterpret_cast<uint8_t*>(0x400000ull + i * 64));
        assert(cs.invArr[i].rowPitch == 256 + i);
    }
    for (uint32_t i = 15; i < 2048; ++i) {
        assert(cs.invArr[i].field00 == 0);
        assert(cs.invArr[i].field08 == 0);
    }

    dealloc(cs.invArr);
    assert(heap.allocs == heap.frees);
    std::printf("[PASS] TestGrowInvocationArrayPreservesEntries\n");
}

static void TestGrowStagingMemoryRelocatesPointers() {
    TrackedHeap heap;
    auto alloc = [&](size_t n) { return heap.Alloc(n); };
    auto dealloc = [&](void* p) { heap.Free(p); };

    CommandStreamFields cs{};
    assert(GrowInvocationArray(&cs, 64, alloc, dealloc));
    assert(GrowStagingMemory(&cs, 1024, alloc, dealloc));
    assert(cs.memCap == 1024 && cs.memBase != nullptr && cs.memCur == cs.memBase);

    // Record 8 staging allocations with distinct byte patterns.
    std::vector<std::vector<uint8_t>> expected(8);
    for (uint32_t i = 0; i < 8; ++i) {
        size_t sz = 32 + i * 16;
        uint8_t* p = cs.memCur;
        cs.memCur += AlignUp16(sz);
        expected[i].resize(sz);
        for (size_t k = 0; k < sz; ++k) {
            expected[i][k] = static_cast<uint8_t>((i * 37 + k) & 0xFF);
        }
        std::memcpy(p, expected[i].data(), sz);
        cs.invArr[i].dataPtr = p;
        cs.invArr[i].rowPitch = static_cast<uint32_t>(sz);
        cs.invCount = i + 1;
    }
    const size_t usedBefore = static_cast<size_t>(cs.memCur - cs.memBase);

    // Grow 1024 -> 65536 and verify every relocated invocation pointer points to identical bytes!
    assert(GrowStagingMemory(&cs, 65536, alloc, dealloc));
    assert(cs.memCap == 65536);
    assert(static_cast<size_t>(cs.memCur - cs.memBase) == usedBefore);
    for (uint32_t i = 0; i < 8; ++i) {
        uint8_t* p = cs.invArr[i].dataPtr;
        assert(p >= cs.memBase && p + expected[i].size() <= cs.memCur);
        assert(std::memcmp(p, expected[i].data(), expected[i].size()) == 0);
    }

    dealloc(cs.memBase);
    dealloc(cs.invArr);
    assert(heap.allocs == heap.frees);
    std::printf("[PASS] TestGrowStagingMemoryRelocatesPointers\n");
}

static void TestGrowStagingMemoryBoundsSafety() {
    TrackedHeap heap;
    auto alloc = [&](size_t n) { return heap.Alloc(n); };
    auto dealloc = [&](void* p) { heap.Free(p); };

    uint8_t externalBuf[64]{};
    CommandStreamFields cs{};
    assert(GrowInvocationArray(&cs, 16, alloc, dealloc));

    // Case 1: oldBase == nullptr with pre-existing invCount > 0 (e.g. external/null dataPtr).
    // Growing staging memory for the first time MUST NOT shift pointers by newBase - nullptr!
    cs.invCount = 2;
    cs.invArr[0].dataPtr = nullptr;
    cs.invArr[1].dataPtr = externalBuf + 16;
    assert(GrowStagingMemory(&cs, 1024, alloc, dealloc));
    assert(cs.invArr[0].dataPtr == nullptr);
    assert(cs.invArr[1].dataPtr == externalBuf + 16);

    // Case 2: Mixed in-buffer, nullptr, and external dataPtr on subsequent grow.
    uint8_t* staged = cs.memCur;
    std::memset(staged, 0x5A, 32);
    cs.memCur += 32;
    cs.invArr[2].dataPtr = staged;
    cs.invCount = 3;

    assert(GrowStagingMemory(&cs, 4096, alloc, dealloc));
    assert(cs.invArr[0].dataPtr == nullptr);
    assert(cs.invArr[1].dataPtr == externalBuf + 16);
    assert(cs.invArr[2].dataPtr == cs.memBase);
    for (size_t k = 0; k < 32; ++k) {
        assert(cs.invArr[2].dataPtr[k] == 0x5A);
    }

    dealloc(cs.memBase);
    dealloc(cs.invArr);
    assert(heap.allocs == heap.frees);
    std::printf("[PASS] TestGrowStagingMemoryBoundsSafety\n");
}

static void TestTransientListRollback() {
    TransientListBlock block{};
    block.count = 1;
    TransientListHeader list{};
    list.head = &block;
    list.tail = &block;
    list.totalCount = 1;
    list.tailIdx = 1;

    // Must never roll back chunk #0 (totalCount <= 1 or tailIdx <= 1).
    assert(!TransientListRollbackOne(nullptr));
    assert(!TransientListRollbackOne(&list));
    assert(list.totalCount == 1 && list.tailIdx == 1 && block.count == 1);

    // Simulate pushing chunk #1 then rolling it back on GPU create/map failure.
    list.totalCount = 2;
    list.tailIdx = 2;
    block.count = 2;
    assert(TransientListRollbackOne(&list));
    assert(list.totalCount == 1 && list.tailIdx == 1 && block.count == 1);
    assert(!TransientListRollbackOne(&list));
    std::printf("[PASS] TestTransientListRollback\n");
}

}  // namespace

int main() {
    TestSizingPolicies();
    TestGrowInvocationArrayPreservesEntries();
    TestGrowStagingMemoryRelocatesPointers();
    TestGrowStagingMemoryBoundsSafety();
    TestTransientListRollback();
    std::printf("ALL RenderPoolFast tests passed.\n");
    return 0;
}
