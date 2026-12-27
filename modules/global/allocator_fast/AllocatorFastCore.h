#pragma once

// Portable allocator-hook routing & 2-phase activation state machine for AllocatorFast.
// Separated from Win32/MinHook/mimalloc so foreign-pointer forwarding, shutdown safety,
// and partial-install abort invariants can be unit-tested natively on Linux.

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace civ6perf::allocator_fast {

// Required ucrtbase.dll exports (must all succeed before flipping allocations to mimalloc).
// Note: DatabaseDLL_FinalRelease.dll imports `_aligned_msize`; omitting it crashes immediately.
inline constexpr size_t kRequiredExportCount = 9;
inline constexpr size_t kOptionalExportCount = 2;
inline constexpr size_t kTotalExportCount    = kRequiredExportCount + kOptionalExportCount;

// Ordered so ALL deallocation/resize/query hooks install BEFORE allocation hooks,
// guaranteeing that even if the hook engine allocates via ucrtbase during installation,
// allocations remain on CRT until every single required hook is live.
enum ExportSlot : size_t {
    kSlotFree = 0,
    kSlotRealloc,
    kSlotMsize,
    kSlotAlignedFree,
    kSlotAlignedRealloc,
    kSlotAlignedMsize,
    kSlotRecalloc,       // optional
    kSlotExpand,         // optional
    kSlotMalloc,
    kSlotCalloc,
    kSlotAlignedMalloc,
};

struct ExportSpec {
    ExportSlot slot;
    const char* name;
    bool required;
};

inline constexpr ExportSpec kExportInstallOrder[kTotalExportCount] = {
    // Phase 1: deallocation / query / resize hooks
    { kSlotFree,           "free",             true  },
    { kSlotRealloc,        "realloc",          true  },
    { kSlotMsize,          "_msize",           true  },
    { kSlotAlignedFree,    "_aligned_free",    true  },
    { kSlotAlignedRealloc, "_aligned_realloc", true  },
    { kSlotAlignedMsize,   "_aligned_msize",   true  },
    { kSlotRecalloc,       "_recalloc",        false },
    { kSlotExpand,         "_expand",          false },
    // Phase 2: allocation hooks (installed last, activated only after all required hooks succeed)
    { kSlotMalloc,         "malloc",           true  },
    { kSlotCalloc,         "calloc",           true  },
    { kSlotAlignedMalloc,  "_aligned_malloc",  true  },
};

enum class PtrRoute : uint8_t {
    NullNoOp = 0,
    Mimalloc = 1,
    OriginalCrt = 2,
};

// Decides where a pointer-taking CRT call (free/realloc/_msize/_aligned_*/_recalloc/_expand)
// must be routed. Notice this is intentionally NOT gated by `allocActive`: once mimalloc
// has handed out a pointer, that pointer MUST always route back to mimalloc even after
// Shutdown() / OnProcessExit() disables new mimalloc allocations.
inline PtrRoute RouteExistingPtr(const void* ptr, bool ownedByMimalloc) noexcept {
    if (!ptr) return PtrRoute::NullNoOp;
    return ownedByMimalloc ? PtrRoute::Mimalloc : PtrRoute::OriginalCrt;
}

// Decides where a fresh allocation (malloc/calloc/_aligned_malloc, or realloc(nullptr, ...))
// should be routed.
inline bool ShouldAllocateFromMimalloc(const std::atomic<bool>& allocActive) noexcept {
    return allocActive.load(std::memory_order_relaxed);
}

// Verifies that all required export slots are installed (bitmask check).
inline bool AllRequiredExportsHooked(uint32_t hookedMask) noexcept {
    for (const auto& spec : kExportInstallOrder) {
        if (spec.required && ((hookedMask & (1u << static_cast<size_t>(spec.slot))) == 0u)) {
            return false;
        }
    }
    return true;
}

}  // namespace civ6perf::allocator_fast
