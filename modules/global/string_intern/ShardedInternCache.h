#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace civ6perf::string_intern {

// Fast 64-bit hash with strong avalanche across both upper (shard) and middle (slot) bits.
inline uint64_t HashStringBytes(const char* s, size_t len) {
    uint64_t h = 0xcbf29ce484222325ull ^ static_cast<uint64_t>(len);
    const auto* p = reinterpret_cast<const uint8_t*>(s);
    size_t i = 0;
    while (i + 8 <= len) {
        uint64_t w = 0;
        std::memcpy(&w, p + i, 8);
        h ^= w;
        h *= 0x100000001b3ull;
        i += 8;
    }
    while (i < len) {
        h ^= p[i++];
        h *= 0x100000001b3ull;
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ull;
    h ^= h >> 33;
    return h;
}

// 64-way sharded open-addressed flat cache for Firaxis's immortal GlobalStringTable.
//
// Each shard lives on its own 64-byte cache line with an independent RW lock, eliminating
// cross-core exclusive spinlock contention across 16+ JobManager/TBB worker threads while
// replacing 15-hop red-black tree pointer chasing with O(1) 16-byte flat slot probing.
//
// LockPolicy must provide:
//   struct Lock; (default-constructible)
//   static void LockShared(Lock&);
//   static void UnlockShared(Lock&);
//   static void LockExclusive(Lock&);
//   static void UnlockExclusive(Lock&);
template <typename LockPolicy, size_t kTextOffset = 0x10>
class ShardedInternCache {
public:
    static constexpr size_t kNumShards = 64;
    static constexpr size_t kInitialShardCap = 256;
    static constexpr size_t kMaxCacheableLen = (1u << 20) - 1u;  // 1 MiB - 1 (20-bit packed length)

    struct Slot {
        uint64_t hashLen;     // top 44 bits: hash64[63:20], bottom 20 bits: len
        const void* entry;    // nullptr => empty slot
    };
    static_assert(sizeof(Slot) == 16, "Slot must be 16 bytes (4 per 64B cache line)");

    struct alignas(64) Shard {
        typename LockPolicy::Lock lock{};
        Slot* slots = nullptr;
        size_t cap = 0;       // power of 2
        size_t count = 0;
        uint64_t hits = 0;
        uint64_t misses = 0;
    };

    ShardedInternCache() = default;
    ShardedInternCache(const ShardedInternCache&) = delete;
    ShardedInternCache& operator=(const ShardedInternCache&) = delete;

    // Deliberately non-freeing when used as an immortal process-lifetime singleton;
    // explicit Destroy() is provided for unit tests.
    void Destroy() {
        for (size_t i = 0; i < kNumShards; ++i) {
            LockPolicy::LockExclusive(shards_[i].lock);
            std::free(shards_[i].slots);
            shards_[i].slots = nullptr;
            shards_[i].cap = 0;
            shards_[i].count = 0;
            LockPolicy::UnlockExclusive(shards_[i].lock);
        }
    }

    static uint64_t PackHashLen(uint64_t h, size_t len) {
        return (h & ~0xFFFFFull) | (static_cast<uint64_t>(len) & 0xFFFFFull);
    }

    static bool EntryMatches(const void* entry, const char* s, size_t len) {
        const char* txt = reinterpret_cast<const char*>(entry) + kTextOffset;
        return (len == 0 || std::memcmp(txt, s, len) == 0) && txt[len] == '\0';
    }

    // Fast shared-lock lookup. Returns nullptr on miss.
    const void* Lookup(const char* s, size_t len, uint64_t h) {
        if (len > kMaxCacheableLen) return nullptr;
        const uint64_t hl = PackHashLen(h, len);
        Shard& sh = shards_[(h >> 58) & (kNumShards - 1)];

        LockPolicy::LockShared(sh.lock);
        const void* found = nullptr;
        if (sh.slots && sh.cap > 0) {
            const size_t mask = sh.cap - 1;
            size_t idx = static_cast<size_t>((h >> 20) & mask);
            for (;;) {
                const Slot& sl = sh.slots[idx];
                if (!sl.entry) break;
                if (sl.hashLen == hl && EntryMatches(sl.entry, s, len)) {
                    found = sl.entry;
                    break;
                }
                idx = (idx + 1) & mask;
            }
        }
        LockPolicy::UnlockShared(sh.lock);
        return found;
    }

    // Exclusive-lock insert after fallback miss returned an immortal Entry*.
    void Insert(const char* s, size_t len, uint64_t h, const void* entry) {
        if (!entry || len > kMaxCacheableLen) return;
        const uint64_t hl = PackHashLen(h, len);
        Shard& sh = shards_[(h >> 58) & (kNumShards - 1)];

        LockPolicy::LockExclusive(sh.lock);
        if (!sh.slots) {
            sh.slots = static_cast<Slot*>(std::calloc(kInitialShardCap, sizeof(Slot)));
            if (!sh.slots) {
                LockPolicy::UnlockExclusive(sh.lock);
                return;
            }
            sh.cap = kInitialShardCap;
            sh.count = 0;
        } else if ((sh.count + 1) * 10 >= sh.cap * 6) {
            GrowLocked(sh);
        }

        if (sh.slots && sh.cap > 0) {
            const size_t mask = sh.cap - 1;
            size_t idx = static_cast<size_t>((h >> 20) & mask);
            for (;;) {
                Slot& sl = sh.slots[idx];
                if (!sl.entry) {
                    sl.hashLen = hl;
                    sl.entry = entry;
                    ++sh.count;
                    break;
                }
                if (sl.hashLen == hl && EntryMatches(sl.entry, s, len)) {
                    // Already inserted concurrently by another thread.
                    break;
                }
                idx = (idx + 1) & mask;
            }
        }
        ++sh.misses;
        LockPolicy::UnlockExclusive(sh.lock);
    }

    struct Summary {
        uint64_t uniqueEntries = 0;
        uint64_t totalCapacity = 0;
        uint64_t misses = 0;
    };

    Summary GetSummary() {
        Summary sum{};
        for (size_t i = 0; i < kNumShards; ++i) {
            LockPolicy::LockShared(shards_[i].lock);
            sum.uniqueEntries += shards_[i].count;
            sum.totalCapacity += shards_[i].cap;
            sum.misses += shards_[i].misses;
            LockPolicy::UnlockShared(shards_[i].lock);
        }
        return sum;
    }

private:
    static void GrowLocked(Shard& sh) {
        const size_t newCap = sh.cap * 2;
        if (newCap < sh.cap) return;
        Slot* ns = static_cast<Slot*>(std::calloc(newCap, sizeof(Slot)));
        if (!ns) return;
        const size_t mask = newCap - 1;
        for (size_t i = 0; i < sh.cap; ++i) {
            const Slot& old = sh.slots[i];
            if (!old.entry) continue;
            size_t idx = static_cast<size_t>((old.hashLen >> 20) & mask);
            while (ns[idx].entry) {
                idx = (idx + 1) & mask;
            }
            ns[idx] = old;
        }
        std::free(sh.slots);
        sh.slots = ns;
        sh.cap = newCap;
    }

    Shard shards_[kNumShards]{};
};

}  // namespace civ6perf::string_intern
