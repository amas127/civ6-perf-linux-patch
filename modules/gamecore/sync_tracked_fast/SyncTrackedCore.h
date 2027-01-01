#pragma once

// Portable core for SyncTrackedFast (tested natively on Linux via ctest).
//
// Accelerates GameCore_XP2's SyncObject dirty-field tracking (TrackedField::Edit at 0x72a960
// and TrackedField<T>::Set at 0x64a700 / 0x2c9a60 / 0x5102a0 — 6,198 call sites across
// BehaviorTree, DoTurnActivate, DoTurn, Homeland, Tactical, Diplomacy, Military, Units, Cities).
//
// Vanilla behavior:
//   Every TrackedField<T> holds `SyncObject* owner` at +0x08 and `T value` at +0x10.
//   Every mutation/Edit walks `owner->dirtyFields_` (an MSVC std::set<void*> RB-tree at
//   owner + 0x38, _Mysize at owner + 0x40) from root to leaf just to insert `field` if not
//   already present. Inside AI::BehaviorTree::Instance::Run + NextNode, the exact same 3
//   fields (+0xa8, +0xd0, +0xf8) trigger 7-8 redundant RB-tree traversals per node.
//
// Optimization (100% behavior-preserving, AffectsSavedGames=0):
//   - Lock-free 4-way set-associative per-thread side-cache (2048 sets x 4 ways = 8192 entries;
//     each 128-byte set fits in two CPU cache lines).
//   - Guarded by a 1024-bucket atomic owner version table bumped on SyncObject::~SyncObject
//     (0x995830), std::set<TrackedField*>::clear (0x180e70), and ::erase (0x98bf40), PLUS
//     exact owner->_Myhead (+0x38) match, owner->_Mysize (+0x40) >= minSize check with
//     stale-shrink eviction, and O(1) root-key verification when _Mysize == 1.
//   - Zero global heap allocations, zero locks, zero atexit destructors.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace civ6perf::sync_tracked {

inline uint64_t Mix64(uint64_t x) noexcept {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

// Per-bucket monotonic owner-destruction version table (1024 x 8B = 8 KiB, L1-resident).
// Destroying a SyncObject only invalidates its own bucket (1/1024 of the cache).
class OwnerVersionTable {
public:
    static constexpr size_t kBuckets = 1024;
    static constexpr size_t kMask = kBuckets - 1;

    void Reset() noexcept {
        for (size_t i = 0; i < kBuckets; ++i) {
            versions_[i].store(1, std::memory_order_relaxed);
        }
    }

    static inline size_t Bucket(uint64_t owner) noexcept {
        return static_cast<size_t>(((owner >> 4) * 0x9E3779B97F4A7C15ull) >> 54) & kMask;
    }

    inline uint32_t Version(uint64_t owner) const noexcept {
        return static_cast<uint32_t>(versions_[Bucket(owner)].load(std::memory_order_acquire));
    }

    inline void OnOwnerDestroyed(uint64_t owner) noexcept {
        versions_[Bucket(owner)].fetch_add(1, std::memory_order_release);
    }

    inline void OnOwnerCleared(uint64_t owner) noexcept {
        versions_[Bucket(owner)].fetch_add(1, std::memory_order_release);
    }

private:
    std::atomic<uint64_t> versions_[kBuckets]{};
};

// MSVC x64 std::set<void*> RB-tree membership check (exact layout verified in 0x72a960):
//   node+0x00: left, node+0x08: parent (head+0x08 == root), node+0x10: right,
//   node+0x19: isNil (0 = real node, non-zero = sentinel), node+0x20: uint64_t key.
inline bool RbTreeContains(const void* headPtr, uint64_t key) noexcept {
    if (!headPtr) return false;
    const auto* head = static_cast<const uint8_t*>(headPtr);
    const auto* node = *reinterpret_cast<const uint8_t* const*>(head + 0x08);
    uint32_t guard = 0;
    while (node && node[0x19] == 0 && guard < 128) {
        const uint64_t k = *reinterpret_cast<const uint64_t*>(node + 0x20);
        if (key == k) return true;
        node = (key < k)
            ? *reinterpret_cast<const uint8_t* const*>(node + 0x00)
            : *reinterpret_cast<const uint8_t* const*>(node + 0x10);
        ++guard;
    }
    return false;
}

// O(1) exact check for singleton RB-tree (curSize == 1): head->parent is the unique node.
inline bool RbTreeSingletonMatches(const void* headPtr, uint64_t key) noexcept {
    if (!headPtr) return false;
    const auto* head = static_cast<const uint8_t*>(headPtr);
    const auto* root = *reinterpret_cast<const uint8_t* const*>(head + 0x08);
    if (!root || root[0x19] != 0) return false;
    return *reinterpret_cast<const uint64_t*>(root + 0x20) == key;
}

// Lock-free 4-way set-associative per-thread dirty-field cache (8192 entries, 256 KiB,
// trivially destructible). Eliminates birthday-paradox 3-way thrashing across thousands
// of strided GameCore SyncObjects (BehaviorTrees, Units, Cities, Players).
class TrackedDirtyCache {
public:
    static constexpr size_t kSets = 2048;
    static constexpr size_t kWays = 4;
    static constexpr size_t kSetMask = kSets - 1;

    struct Entry {
        uint64_t field;     // TrackedField* (0 = empty)
        uint64_t owner;     // SyncObject*
        uint64_t head;      // owner->_Myhead (+0x38)
        uint32_t ownerVer;  // OwnerVersionTable::Version(owner) at insert time
        uint32_t minSize;   // owner->_Mysize (+0x40) at insert time (clamped to [1, UINT32_MAX])
    };
    static_assert(sizeof(Entry) == 32, "Entry must be 32 bytes");

    struct alignas(64) Set {
        Entry way[kWays];
    };
    static_assert(sizeof(Set) == 128, "4-way Set must be 2 cache lines (128 bytes)");

    void Reset() noexcept {
        std::memset(sets_, 0, sizeof(sets_));
        editHits = editMisses = 0;
        setIntHits = setIntMisses = 0;
        setInt2Hits = setInt2Misses = 0;
        setBoolHits = setBoolMisses = 0;
    }

    uint64_t editHits{0};
    uint64_t editMisses{0};
    uint64_t setIntHits{0};
    uint64_t setIntMisses{0};
    uint64_t setInt2Hits{0};
    uint64_t setInt2Misses{0};
    uint64_t setBoolHits{0};
    uint64_t setBoolMisses{0};

    static inline size_t SetIndex(uint64_t field) noexcept {
        return static_cast<size_t>(((field >> 3) * 0x9E3779B97F4A7C15ULL) >> 53) & kSetMask;
    }

    inline bool Lookup(uint64_t field, uint64_t owner, uint64_t head,
                       uint64_t curSize, uint32_t ownerVer) noexcept {
        if (__builtin_expect(curSize == 0 || head == 0, 0)) return false;
        Set& s = sets_[SetIndex(field)];
        for (size_t w = 0; w < kWays; ++w) {
            const Entry& e = s.way[w];
            if (e.field == field && e.owner == owner && e.head == head &&
                e.ownerVer == ownerVer) {
                if (__builtin_expect(curSize < e.minSize, 0)) {
                    // Set shrunk below size at insert time: entry is stale; evict it so it
                    // cannot falsely match later if curSize grows back >= minSize.
                    s.way[w].field = 0;
                    return false;
                }
                if (w > 0) {
                    // Promote to MRU way 0 so hot fields hit on the first check.
                    Entry hit = s.way[w];
                    for (size_t k = w; k > 0; --k) s.way[k] = s.way[k - 1];
                    s.way[0] = hit;
                }
                return true;
            }
        }
        return false;
    }

    inline void Evict(uint64_t field, uint64_t owner) noexcept {
        if (field == 0) return;
        Set& s = sets_[SetIndex(field)];
        for (size_t w = 0; w < kWays; ++w) {
            if (s.way[w].field == field && s.way[w].owner == owner) {
                s.way[w].field = 0;
            }
        }
    }

    inline void Insert(uint64_t field, uint64_t owner, uint64_t head,
                       uint64_t curSize, uint32_t ownerVer) noexcept {
        if (field == 0 || owner == 0 || head == 0 || curSize == 0) return;
        const uint32_t minSz = (curSize > 0xFFFFFFFFull)
            ? 0xFFFFFFFFu
            : static_cast<uint32_t>(curSize);
        Set& s = sets_[SetIndex(field)];
        const Entry ne{field, owner, head, ownerVer, minSz};
        // Update in-place if already present or take first empty slot.
        size_t pos = kWays - 1;
        for (size_t w = 0; w < kWays; ++w) {
            if (s.way[w].field == field || s.way[w].field == 0) {
                pos = w;
                break;
            }
        }
        for (size_t k = pos; k > 0; --k) s.way[k] = s.way[k - 1];
        s.way[0] = ne;
    }

private:
    Set sets_[kSets]{};
};

// Static lock-free pool of per-thread TrackedDirtyCache instances (zero heap, zero atexit).
template <size_t MaxThreads = 32>
class DirtyCachePool {
public:
    void ResetAll() noexcept {
        count_.store(0, std::memory_order_relaxed);
    }

    TrackedDirtyCache* ClaimThreadSlot() noexcept {
        const size_t idx = count_.fetch_add(1, std::memory_order_acq_rel);
        if (idx >= MaxThreads) {
            return nullptr;
        }
        caches_[idx].Reset();
        return &caches_[idx];
    }

    size_t ClaimedCount() const noexcept {
        const size_t c = count_.load(std::memory_order_relaxed);
        return (c < MaxThreads) ? c : MaxThreads;
    }

    const TrackedDirtyCache& Slot(size_t i) const noexcept { return caches_[i]; }

private:
    std::atomic<size_t> count_{0};
    TrackedDirtyCache caches_[MaxThreads]{};
};

struct SyncTrackedStats {
    std::atomic<uint64_t> editHits{0};
    std::atomic<uint64_t> editMisses{0};
    std::atomic<uint64_t> setIntHits{0};
    std::atomic<uint64_t> setIntMisses{0};
    std::atomic<uint64_t> setInt2Hits{0};
    std::atomic<uint64_t> setInt2Misses{0};
    std::atomic<uint64_t> setBoolHits{0};
    std::atomic<uint64_t> setBoolMisses{0};
    std::atomic<uint64_t> nullOwnerFast{0};
    std::atomic<uint64_t> dtorInvals{0};
    std::atomic<uint64_t> poolExhausted{0};
    std::atomic<uint64_t> verifyChecked{0};
    std::atomic<uint64_t> verifyMismatches{0};

    void Reset() noexcept {
        editHits.store(0, std::memory_order_relaxed);
        editMisses.store(0, std::memory_order_relaxed);
        setIntHits.store(0, std::memory_order_relaxed);
        setIntMisses.store(0, std::memory_order_relaxed);
        setInt2Hits.store(0, std::memory_order_relaxed);
        setInt2Misses.store(0, std::memory_order_relaxed);
        setBoolHits.store(0, std::memory_order_relaxed);
        setBoolMisses.store(0, std::memory_order_relaxed);
        nullOwnerFast.store(0, std::memory_order_relaxed);
        dtorInvals.store(0, std::memory_order_relaxed);
        poolExhausted.store(0, std::memory_order_relaxed);
        verifyChecked.store(0, std::memory_order_relaxed);
        verifyMismatches.store(0, std::memory_order_relaxed);
    }
};

}  // namespace civ6perf::sync_tracked
