#pragma once

// Portable algorithmic core of SyncFix: FGameSyncManager eastl::hash_map layout,
// 24-byte open-addressed FlatKeyMap (zero-tombstone backward-shift deletion),
// side Index, and burst statistics. Compiles on both Linux (unit tests) and Win64.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#ifndef CIV6PERF_FASTCALL
#ifdef _WIN32
#define CIV6PERF_FASTCALL __fastcall
#else
#define CIV6PERF_FASTCALL
#endif
#endif

namespace civ6perf::syncfix {

struct Node {
    uint64_t key;
    void* value;     // FAutoArchive*
    Node* next;
};

struct RehashPair {  // eastl::pair<bool, uint32_t>
    uint8_t first;
    uint8_t pad[3];
    uint32_t second;
};

struct Table {
    void* unk0;          // +0x00
    Node** buckets;      // +0x08
    uint32_t nBuckets;   // +0x10
    uint32_t nElements;  // +0x14
    float maxLoad;       // +0x18 prime_rehash_policy
    float growth;        // +0x1c
    uint32_t nextResize; // +0x20
    uint32_t allocator;  // +0x24 eastl allocator
};

static_assert(sizeof(Node) == 0x18 && offsetof(Node, next) == 0x10, "Node layout");
static_assert(offsetof(Table, buckets) == 0x08 && offsetof(Table, nBuckets) == 0x10 &&
              offsetof(Table, nElements) == 0x14 && offsetof(Table, maxLoad) == 0x18 &&
              offsetof(Table, nextResize) == 0x20 && offsetof(Table, allocator) == 0x24,
              "Table layout");
static_assert(sizeof(RehashPair) == 8 && offsetof(RehashPair, second) == 4, "RehashPair layout");

constexpr size_t kOffTableInManager = 0x10;
constexpr size_t kOffArchiveId      = 0x58;
constexpr size_t kOffArchiveFlag    = 0x48;

typedef RehashPair*(CIV6PERF_FASTCALL* FnGetRehash)(void* policy, RehashPair* out, uint32_t nBuckets, uint32_t nElements, uint32_t nAdd);
typedef void*(CIV6PERF_FASTCALL* FnAlloc)(size_t size, const char* name, int flags, unsigned debugFlags, const char* file, int line);
typedef void(CIV6PERF_FASTCALL* FnRehash)(Table* t, uint32_t newBucketCount);
typedef void(CIV6PERF_FASTCALL* FnFree)(void* allocator, void* p, size_t n);

struct Helpers {
    FnGetRehash getRehash = nullptr;
    FnAlloc alloc = nullptr;
    FnRehash rehash = nullptr;
    FnFree free = nullptr;
};

struct KeyHash {
    static inline size_t Mix(uint64_t k) {
        k ^= k >> 33;
        k *= 0xff51afd7ed558ccdull;
        k ^= k >> 33;
        k *= 0xc4ceb9fe1a85ec53ull;
        k ^= k >> 33;
        return static_cast<size_t>(k);
    }
};

// Compact open-addressed linear-probing hash map with backward-shift deletion.
// Keys in FGameSyncManager are always non-zero (0 == empty sentinel).
// 24 bytes/slot, zero per-node heap allocations, zero tombstones.
class FlatKeyMap {
public:
    struct Entry {
        Node* node;
        Node* prev;
    };
    struct Slot {
        uint64_t key;
        Entry val;
    };
    static_assert(sizeof(Slot) == 24, "compact flat slot");

    size_t Size() const { return size_; }
    size_t Capacity() const { return slots_.size(); }

    void Clear() {
        slots_.clear();
        size_ = 0;
        mask_ = 0;
    }

    void Reserve(size_t count) {
        size_t cap = 64;
        const size_t need = (count * 10) / 7 + 16;
        while (cap < need) cap <<= 1;
        if (cap > slots_.size()) Rehash(cap);
    }

    Entry* Find(uint64_t key) {
        if (size_ == 0 || key == 0) return nullptr;
        size_t i = KeyHash::Mix(key) & mask_;
        for (;;) {
            Slot& s = slots_[i];
            if (s.key == key) return &s.val;
            if (s.key == 0) return nullptr;
            i = (i + 1) & mask_;
        }
    }

    const Entry* Find(uint64_t key) const {
        if (size_ == 0 || key == 0) return nullptr;
        size_t i = KeyHash::Mix(key) & mask_;
        for (;;) {
            const Slot& s = slots_[i];
            if (s.key == key) return &s.val;
            if (s.key == 0) return nullptr;
            i = (i + 1) & mask_;
        }
    }

    bool Emplace(uint64_t key, Entry val) {
        if (key == 0) return false;
        if (slots_.empty() || (size_ + 1) * 10 > slots_.size() * 7) {
            Rehash(slots_.empty() ? 1024 : slots_.size() << 1);
        }
        size_t i = KeyHash::Mix(key) & mask_;
        for (;;) {
            Slot& s = slots_[i];
            if (s.key == 0) {
                s.key = key;
                s.val = val;
                ++size_;
                return true;
            }
            if (s.key == key) return false;
            i = (i + 1) & mask_;
        }
    }

    bool Erase(uint64_t key) {
        if (size_ == 0 || key == 0) return false;
        size_t i = KeyHash::Mix(key) & mask_;
        for (;;) {
            if (slots_[i].key == 0) return false;
            if (slots_[i].key == key) break;
            i = (i + 1) & mask_;
        }
        --size_;
        size_t hole = i;
        size_t cur = (hole + 1) & mask_;
        while (slots_[cur].key != 0) {
            const size_t home = KeyHash::Mix(slots_[cur].key) & mask_;
            if (((cur - home) & mask_) >= ((cur - hole) & mask_)) {
                slots_[hole] = slots_[cur];
                hole = cur;
            }
            cur = (cur + 1) & mask_;
        }
        slots_[hole].key = 0;
        slots_[hole].val = { nullptr, nullptr };
        return true;
    }

private:
    void Rehash(size_t newCap) {
        std::vector<Slot> next(newCap, Slot{ 0, { nullptr, nullptr } });
        const size_t newMask = newCap - 1;
        for (const Slot& s : slots_) {
            if (s.key == 0) continue;
            size_t i = KeyHash::Mix(s.key) & newMask;
            while (next[i].key != 0) i = (i + 1) & newMask;
            next[i] = s;
        }
        slots_.swap(next);
        mask_ = newMask;
    }

    std::vector<Slot> slots_;
    size_t size_ = 0;
    size_t mask_ = 0;
};

enum class Op { Done, Slow, Inconsistent };

struct OpInfo {
    uint32_t chainBefore = 0;
    bool inserted = false;
    bool already = false;
    bool rehashed = false;
};

inline Node* VanillaFind(const Table* t, uint64_t key, Node** pred, uint32_t* position) {
    const uint32_t b = static_cast<uint32_t>(key) % t->nBuckets;
    Node* prev = nullptr;
    uint32_t pos = 0;
    for (Node* x = t->buckets[b]; x; prev = x, x = x->next, ++pos) {
        if (x->key == key) {
            if (pred) *pred = prev;
            if (position) *position = pos;
            return x;
        }
    }
    if (pred) *pred = nullptr;
    if (position) *position = pos;
    return nullptr;
}

class Index {
public:
    using Entry = FlatKeyMap::Entry;

    bool Valid() const { return valid_; }
    size_t Size() const { return map_.Size(); }

    void Invalidate() {
        valid_ = false;
        map_.Clear();
        chain_.clear();
        nonEmpty_ = 0;
        t_ = nullptr;
    }

    bool Matches(const Table* t) const {
        return valid_ && t == t_ && t->buckets == buckets_ && t->nBuckets == nBuckets_ &&
               t->nElements == nElements_ && map_.Size() == nElements_;
    }

    bool Rebuild(Table* t, std::string* why) {
        Invalidate();
        if (!t->buckets || t->nBuckets == 0) {
            if (why) *why = "no bucket array";
            return false;
        }
        map_.Reserve(static_cast<size_t>(t->nElements) + 1024);
        chain_.assign(t->nBuckets, 0u);
        nonEmpty_ = 0;
        uint64_t count = 0;
        char msg[160];
        for (uint32_t b = 0; b < t->nBuckets; ++b) {
            Node* prev = nullptr;
            uint32_t len = 0;
            for (Node* x = t->buckets[b]; x; prev = x, x = x->next) {
                if (++count > t->nElements) {
                    snprintf(msg, sizeof msg, "more nodes than nElements=%u (cycle?)", t->nElements);
                    if (why) *why = msg;
                    Invalidate();
                    return false;
                }
                if (static_cast<uint32_t>(x->key) % t->nBuckets != b) {
                    snprintf(msg, sizeof msg, "key 0x%016llx found in bucket %u, expected %u",
                             static_cast<unsigned long long>(x->key), b,
                             static_cast<uint32_t>(x->key) % t->nBuckets);
                    if (why) *why = msg;
                    Invalidate();
                    return false;
                }
                if (!map_.Emplace(x->key, Entry{x, prev})) {
                    snprintf(msg, sizeof msg, "duplicate key 0x%016llx", static_cast<unsigned long long>(x->key));
                    if (why) *why = msg;
                    Invalidate();
                    return false;
                }
                ++len;
            }
            if (len) {
                chain_[b] = len;
                ++nonEmpty_;
            }
        }
        if (count != t->nElements) {
            snprintf(msg, sizeof msg, "%llu nodes but nElements=%u",
                     static_cast<unsigned long long>(count), t->nElements);
            if (why) *why = msg;
            Invalidate();
            return false;
        }
        valid_ = true;
        Snap(t);
        ++rebuilds_;
        return true;
    }

    bool Audit(const Table* t, std::string* why) const {
        char msg[200];
        if (!Matches(t)) {
            snprintf(msg, sizeof msg, "fingerprint differs (buckets %p/%p n %u/%u count %u/%u index %zu)",
                     static_cast<void*>(t->buckets), static_cast<void*>(buckets_),
                     t->nBuckets, nBuckets_, t->nElements, nElements_, map_.Size());
            if (why) *why = msg;
            return false;
        }
        uint64_t count = 0;
        for (uint32_t b = 0; b < t->nBuckets; ++b) {
            Node* prev = nullptr;
            uint32_t len = 0;
            for (Node* x = t->buckets[b]; x; prev = x, x = x->next) {
                if (++count > t->nElements) {
                    if (why) *why = "more nodes than nElements";
                    return false;
                }
                const Entry* e = map_.Find(x->key);
                if (!e || e->node != x || e->prev != prev) {
                    snprintf(msg, sizeof msg, "key 0x%016llx: index %s", static_cast<unsigned long long>(x->key),
                             !e ? "missing" : (e->node != x ? "other node" : "other predecessor"));
                    if (why) *why = msg;
                    return false;
                }
                ++len;
            }
            const uint32_t expectedLen = b < chain_.size() ? chain_[b] : 0u;
            if (expectedLen != len) {
                snprintf(msg, sizeof msg, "bucket %u: chain length %u, index %u", b, len, expectedLen);
                if (why) *why = msg;
                return false;
            }
        }
        if (count != t->nElements) {
            if (why) *why = "node count differs from nElements";
            return false;
        }
        return true;
    }

    Op Register(Table* t, uint64_t key, void* archive, const Helpers& h, bool* ret, OpInfo* info) {
        Entry* existing = map_.Find(key);
        const uint32_t k32 = static_cast<uint32_t>(key);
        uint32_t b = k32 % t->nBuckets;
        info->chainBefore = ChainLen(b);
        if (existing) {
            Node* x = existing->node;
            if (x->key != key) return Op::Inconsistent;
            if (x->value != archive) return Op::Slow;
            info->already = true;
            *ret = true;
            return Op::Done;
        }
        Node* head = t->buckets[b];
        if (head) {
            const Entry* hi = map_.Find(head->key);
            if (!hi || hi->node != head || hi->prev != nullptr) return Op::Inconsistent;
        } else if (info->chainBefore != 0) {
            return Op::Inconsistent;
        }

        RehashPair rp{};
        h.getRehash(&t->maxLoad, &rp, t->nBuckets, t->nElements, 1);
        Node* nn = static_cast<Node*>(h.alloc(0x18, nullptr, 0, 0, nullptr, 0));
        if (nn) {
            nn->key = key;
            nn->value = nullptr;
        }
        *reinterpret_cast<Node* volatile*>(&nn->next) = nullptr;
        if (rp.first) {
            b = k32 % rp.second;
            h.rehash(t, rp.second);
            info->rehashed = true;
        }
        nn->next = t->buckets[b];
        t->buckets[b] = nn;
        ++t->nElements;
        nn->value = archive;
        info->inserted = true;
        *ret = true;

        if (info->rehashed) {
            std::string why;
            if (!Rebuild(t, &why)) lastError_ = "rebuild after rehash: " + why;
        } else {
            Node* old = nn->next;
            map_.Emplace(key, Entry{nn, nullptr});
            if (old) {
                if (Entry* oe = map_.Find(old->key)) oe->prev = nn;
            }
            if (chain_[b]++ == 0) ++nonEmpty_;
            Snap(t);
        }
        return Op::Done;
    }

    Op Unregister(Table* t, uint64_t key, void* archive, const Helpers& h, OpInfo* info) {
        Entry* found = map_.Find(key);
        const uint32_t b = static_cast<uint32_t>(key) % t->nBuckets;
        info->chainBefore = ChainLen(b);
        if (!found) return Op::Slow;
        Node* x = found->node;
        if (x->key != key) return Op::Inconsistent;
        if (x->value != archive) return Op::Slow;
        Node* p = found->prev;
        if (p ? p->next != x : t->buckets[b] != x) return Op::Inconsistent;
        Node* nx = x->next;
        Entry* ne = nullptr;
        if (nx) {
            ne = map_.Find(nx->key);
            if (!ne || ne->node != nx || ne->prev != x) return Op::Inconsistent;
        }
        if (!p) t->buckets[b] = nx;
        else p->next = nx;
        h.free(&t->allocator, x, 0x18);
        --t->nElements;

        if (ne) ne->prev = p;
        map_.Erase(key);
        if (chain_[b] > 0 && --chain_[b] == 0) --nonEmpty_;
        Snap(t);
        return Op::Done;
    }

    uint32_t ChainLen(uint32_t b) const {
        return b < chain_.size() ? chain_[b] : 0u;
    }

    void ChainStats(uint32_t* longest, uint32_t* longestBucket, size_t* nonEmpty) const {
        uint32_t m = 0, mb = 0;
        for (uint32_t b = 0; b < static_cast<uint32_t>(chain_.size()); ++b) {
            const uint32_t len = chain_[b];
            if (len > m) {
                m = len;
                mb = b;
            }
        }
        *longest = m;
        *longestBucket = mb;
        *nonEmpty = nonEmpty_;
    }

    int64_t Rebuilds() const { return rebuilds_; }
    const std::string& LastError() const { return lastError_; }
    void ClearLastError() { lastError_.clear(); }
    const Entry* Find(uint64_t key) const { return map_.Find(key); }

private:
    void Snap(const Table* t) {
        t_ = t;
        buckets_ = t->buckets;
        nBuckets_ = t->nBuckets;
        nElements_ = t->nElements;
    }

    bool valid_ = false;
    const Table* t_ = nullptr;
    Node** buckets_ = nullptr;
    uint32_t nBuckets_ = 0;
    uint32_t nElements_ = 0;
    FlatKeyMap map_;
    std::vector<uint32_t> chain_;
    size_t nonEmpty_ = 0;
    int64_t rebuilds_ = 0;
    std::string lastError_;
};

struct Burst {
    int64_t regCalls = 0, regInserted = 0, regAlready = 0, regOriginal = 0;
    int64_t unregCalls = 0, unregErased = 0, unregOriginal = 0;
    int64_t rehashes = 0, rebuilds = 0, verified = 0, mismatches = 0;
    int64_t insChainSum = 0;
    int64_t delChainSum = 0;
    int64_t delPosSum = 0;
    int64_t delPosCount = 0;
    int64_t ticks = 0;
    int64_t firstQpc = 0, lastQpc = 0;
    uint32_t maxChainSeen = 0;

    bool Any() const { return regCalls != 0 || unregCalls != 0; }
};

}  // namespace civ6perf::syncfix
