#pragma once

// Portable core data structures and pre-growth logic for RenderPoolFast
// (tested natively on Linux via ctest).

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace civ6perf::renderpool {

// Exact 32-byte CommandStream creation descriptor (verified in DX11 0x9611f0 & DX12 0x954f30).
struct CommandStreamDesc {
    uint32_t field00;                 // +0x00
    uint32_t field04;                 // +0x04
    uint32_t updateSubresourceMem;    // +0x08 (initial staging byte buffer size)
    uint32_t field0c;                 // +0x0c
    uint32_t field10;                 // +0x10
    uint32_t field14;                 // +0x14
    uint32_t field18;                 // +0x18
    uint32_t field1c;                 // +0x1c
};
static_assert(sizeof(CommandStreamDesc) == 0x20, "CommandStreamDesc size");

// Exact 40-byte UpdateSubresource invocation record (verified at DX12 0x955190 & 0x9575c1).
struct UpdateSubresourceInvocation {
    uint64_t field00;    // +0x00 (zero-initialized on allocation)
    uint64_t field08;    // +0x08 (zero-initialized on allocation)
    uint8_t* dataPtr;    // +0x10 (pointer into CommandStream::memBase, relocated on mem grow!)
    uint32_t rowPitch;   // +0x18
    uint32_t field1c;    // +0x1c
    uint16_t field20;    // +0x20
    uint16_t pad22;      // +0x22
    uint32_t pad24;      // +0x24
};
static_assert(sizeof(UpdateSubresourceInvocation) == 0x28, "UpdateSubresourceInvocation size");
static_assert(offsetof(UpdateSubresourceInvocation, dataPtr) == 0x10, "dataPtr offset");

// Partial exact layout of Firaxis Render CommandStream (offsets identical in DX11 & DX12).
struct CommandStreamFields {
    uint8_t  pad00[0x08];
    uint32_t memCap;      // +0x08: UpdateSubresource staging buffer capacity (bytes)
    uint32_t pad0c;       // +0x0c
    uint8_t* memBase;     // +0x10: UpdateSubresource staging buffer base pointer
    uint8_t  pad18[0x60]; // +0x18..+0x77
    uint8_t* memCur;      // +0x78: UpdateSubresource staging buffer bump cursor
    UpdateSubresourceInvocation* invArr; // +0x80: invocation array
    uint32_t invCount;    // +0x88: active invocation count
    uint32_t invCap;      // +0x8c: allocated invocation capacity
};
static_assert(offsetof(CommandStreamFields, memCap) == 0x08, "memCap offset");
static_assert(offsetof(CommandStreamFields, memBase) == 0x10, "memBase offset");
static_assert(offsetof(CommandStreamFields, memCur) == 0x78, "memCur offset");
static_assert(offsetof(CommandStreamFields, invArr) == 0x80, "invArr offset");
static_assert(offsetof(CommandStreamFields, invCount) == 0x88, "invCount offset");
static_assert(offsetof(CommandStreamFields, invCap) == 0x8c, "invCap offset");

// Exact layout of Firaxis DX12 unrolled-block transient list (verified in 0x9757c0 ChunkPush & 0x975670 DescPush).
struct TransientListBlock {
    TransientListBlock* next;   // +0x00
    TransientListBlock* prev;   // +0x08
    uint32_t            count;  // +0x10 (entries in this block)
    uint32_t            pad14;  // +0x14
    uint64_t            pad18;  // +0x18
};
static_assert(sizeof(TransientListBlock) == 0x20, "TransientListBlock size");
static_assert(offsetof(TransientListBlock, count) == 0x10, "TransientListBlock::count offset");

struct TransientListHeader {
    TransientListBlock* freeList;    // +0x00
    TransientListBlock* head;        // +0x08
    TransientListBlock* tail;        // +0x10
    uint32_t            totalCount;  // +0x18
    uint32_t            tailIdx;     // +0x1c (1..72 for chunks, 1..36 for descs)
};
static_assert(sizeof(TransientListHeader) == 0x20, "TransientListHeader size");
static_assert(offsetof(TransientListHeader, totalCount) == 0x18, "TransientListHeader::totalCount offset");
static_assert(offsetof(TransientListHeader, tailIdx) == 0x1c, "TransientListHeader::tailIdx offset");

// Rolls back the most recently pushed tail slot when still within the same block (tailIdx > 1)
// and preserving at least chunk #0 (totalCount > 1). Prevents leaving uninitialized/null entries
// or desyncing gChunksList vs gDescsList if a push or GPU map fails during pre-allocation.
inline bool TransientListRollbackOne(TransientListHeader* list) noexcept {
    if (!list || !list->tail || list->totalCount <= 1 || list->tailIdx <= 1) {
        return false;
    }
    --list->totalCount;
    --list->tailIdx;
    if (list->tail->count > 0) {
        --list->tail->count;
    }
    return true;
}

inline size_t AlignUp16(size_t n) {
    return (n + 15u) & ~size_t(15u);
}

// Computes target invocation capacity when current capacity is insufficient.
// Jumps straight to at least minInitialCap on first grow, then doubles cleanly.
inline uint32_t ComputeNextInvCap(uint32_t currentCap, uint32_t minInitialCap) {
    constexpr uint32_t kMaxInvCap = 1u << 20;  // 1M sanity cap
    uint64_t next = std::max<uint64_t>(32u, static_cast<uint64_t>(currentCap) * 2u);
    if (next < minInitialCap) next = minInitialCap;
    if (next > kMaxInvCap) next = kMaxInvCap;
    return static_cast<uint32_t>(next);
}

// Computes target staging buffer capacity when current capacity cannot satisfy `reqBytes`.
// Jumps straight to at least minInitialBytes, then grows by 2x (instead of vanilla 1.5x).
inline uint32_t ComputeNextMemCap(uint32_t currentCap, size_t neededBytes, uint32_t minInitialBytes) {
    constexpr uint64_t kMaxMemCap = 256ull * 1024ull * 1024ull;  // 256 MiB sanity cap
    uint64_t target = std::max<uint64_t>(
        AlignUp16(neededBytes),
        static_cast<uint64_t>(currentCap) * 2ull);
    if (target < minInitialBytes) target = minInitialBytes;
    target = AlignUp16(static_cast<size_t>(target));
    if (target > kMaxMemCap) target = std::max<uint64_t>(kMaxMemCap, AlignUp16(neededBytes));
    if (target > 0x7FFFFFF0ull) return 0;  // overflow guard for uint32 memCap
    return static_cast<uint32_t>(target);
}

// Reallocates CommandStream::invArr to `newCap` using the provided engine alloc/free pair.
// Preserves all `invCount` active entries and zero-initializes field00/field08 of all entries
// exactly matching vanilla DX12 0x9574c0 / DX11 0x961450.
template <typename AllocFn, typename FreeFn>
inline bool GrowInvocationArray(CommandStreamFields* cs, uint32_t newCap,
                                AllocFn&& allocFn, FreeFn&& freeFn) {
    if (!cs || newCap <= cs->invCap) return false;
    const size_t totalBytes = static_cast<size_t>(newCap) * sizeof(UpdateSubresourceInvocation);
    auto* newArr = static_cast<UpdateSubresourceInvocation*>(allocFn(totalBytes));
    if (!newArr) return false;

    for (uint32_t i = 0; i < newCap; ++i) {
        newArr[i].field00 = 0;
        newArr[i].field08 = 0;
    }

    if (cs->invArr && cs->invCount > 0) {
        std::memcpy(newArr, cs->invArr,
                    static_cast<size_t>(cs->invCount) * sizeof(UpdateSubresourceInvocation));
    }

    UpdateSubresourceInvocation* oldArr = cs->invArr;
    cs->invArr = newArr;
    cs->invCap = newCap;
    if (oldArr) {
        freeFn(oldArr);
    }
    return true;
}

// Reallocates CommandStream::memBase to `newCap` bytes using the provided engine alloc/free pair,
// copies used bytes `[memBase, memCur)`, and relocates every active invocation's `dataPtr` (+0x10)
// by `delta = newBase - oldBase`, matching vanilla DX12 0x955780..0x9557ea verbatim.
template <typename AllocFn, typename FreeFn>
inline bool GrowStagingMemory(CommandStreamFields* cs, uint32_t newCap,
                              AllocFn&& allocFn, FreeFn&& freeFn) {
    if (!cs || newCap == 0) return false;
    const size_t used = (cs->memBase && cs->memCur >= cs->memBase)
        ? static_cast<size_t>(cs->memCur - cs->memBase)
        : 0;
    if (newCap <= cs->memCap || newCap < used) return false;

    auto* newBase = static_cast<uint8_t*>(allocFn(newCap));
    if (!newBase) return false;

    uint8_t* oldBase = cs->memBase;
    if (oldBase && cs->memCap > 0 && used > 0) {
        std::memcpy(newBase, oldBase, used);
    }

    if (oldBase && cs->memCap > 0 && cs->invArr && cs->invCount > 0) {
        const uintptr_t oldLo = reinterpret_cast<uintptr_t>(oldBase);
        const uintptr_t oldHi = oldLo + static_cast<uintptr_t>(cs->memCap);
        const intptr_t delta = reinterpret_cast<intptr_t>(newBase) - reinterpret_cast<intptr_t>(oldBase);
        for (uint32_t i = 0; i < cs->invCount; ++i) {
            const uintptr_t p = reinterpret_cast<uintptr_t>(cs->invArr[i].dataPtr);
            if (p >= oldLo && p < oldHi) {
                cs->invArr[i].dataPtr = reinterpret_cast<uint8_t*>(
                    reinterpret_cast<intptr_t>(cs->invArr[i].dataPtr) + delta);
            }
        }
    }

    cs->memBase = newBase;
    cs->memCur = newBase + used;
    cs->memCap = newCap;
    if (oldBase) {
        freeFn(oldBase);
    }
    return true;
}

}  // namespace civ6perf::renderpool
