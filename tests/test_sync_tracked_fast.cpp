// Native unit & differential tests for SyncTrackedFast (OwnerVersionTable, TrackedDirtyCache,
// RbTreeContains, ABA destruction safety, dirty-set clear safety, and BehaviorTree-like
// multi-object throughput).

#include "modules/gamecore/sync_tracked_fast/SyncTrackedCore.h"

#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <set>
#include <thread>
#include <vector>

using namespace civ6perf::sync_tracked;

namespace {

// Exact MSVC x64 std::set<uint64_t> node layout (0x28 bytes) for differential RB-tree testing.
struct MsvcRbNode {
    MsvcRbNode* left;    // +0x00
    MsvcRbNode* parent;  // +0x08 (head->parent == root)
    MsvcRbNode* right;   // +0x10
    uint8_t     color;   // +0x18
    uint8_t     isNil;   // +0x19
    uint8_t     pad[6];  // +0x1a
    uint64_t    key;     // +0x20
};
static_assert(offsetof(MsvcRbNode, isNil) == 0x19);
static_assert(offsetof(MsvcRbNode, key) == 0x20);
static_assert(sizeof(MsvcRbNode) == 0x28);

// Simple BST matching MSVC _Tree layout (sufficient to verify RbTreeContains & clear/insert).
struct FakeMsvcSet {
    MsvcRbNode head{};
    uint64_t size = 0;
    std::vector<MsvcRbNode*> allocs;

    FakeMsvcSet() { ResetHead(); }
    ~FakeMsvcSet() { Clear(); }

    void ResetHead() {
        head.left = &head;
        head.parent = &head;
        head.right = &head;
        head.color = 1;
        head.isNil = 1;
        head.key = 0;
        size = 0;
    }

    void Clear() {
        for (auto* n : allocs) delete n;
        allocs.clear();
        ResetHead();
    }

    bool Insert(uint64_t key) {
        MsvcRbNode* parent = &head;
        MsvcRbNode* cur = head.parent;
        bool goLeft = true;
        while (!cur->isNil) {
            parent = cur;
            if (key == cur->key) return false;
            if (key < cur->key) {
                cur = cur->left;
                goLeft = true;
            } else {
                cur = cur->right;
                goLeft = false;
            }
        }
        auto* n = new MsvcRbNode{};
        n->left = &head;
        n->parent = parent;
        n->right = &head;
        n->color = 0;
        n->isNil = 0;
        n->key = key;
        allocs.push_back(n);
        if (parent == &head) {
            head.parent = n;
        } else if (goLeft) {
            parent->left = n;
        } else {
            parent->right = n;
        }
        ++size;
        return true;
    }
};

static void TestRbTreeContains() {
    FakeMsvcSet s;
    assert(!RbTreeContains(&s.head, 0x1000));
    std::mt19937_64 rng(777);
    std::vector<uint64_t> inserted;
    for (int i = 0; i < 64; ++i) {
        uint64_t k = 0x10000000ull + (rng() & 0xFFFFF0ull);
        if (s.Insert(k)) inserted.push_back(k);
    }
    for (uint64_t k : inserted) {
        assert(RbTreeContains(&s.head, k));
        assert(!RbTreeContains(&s.head, k + 1));
    }
    s.Clear();
    for (uint64_t k : inserted) {
        assert(!RbTreeContains(&s.head, k));
    }
    std::printf("[PASS] TestRbTreeContains\n");
}

static void TestAbaDestructionAndClearSafety() {
    OwnerVersionTable versions;
    versions.Reset();
    TrackedDirtyCache cache;
    cache.Reset();

    constexpr uint64_t owner = 0x7ff000100000ull;
    constexpr uint64_t fieldA = owner + 0xa8;
    constexpr uint64_t fieldB = owner + 0xd0;
    constexpr uint64_t fieldC = owner + 0xf8;
    FakeMsvcSet dirty;

    // 1. Empty dirty set never hits.
    uint32_t v0 = versions.Version(owner);
    assert(!cache.Lookup(fieldA, owner, reinterpret_cast<uint64_t>(&dirty.head), dirty.size, v0));

    // 2. Insert A, B, C and verify 100% cache hits.
    dirty.Insert(fieldA);
    cache.Insert(fieldA, owner, reinterpret_cast<uint64_t>(&dirty.head), dirty.size, v0);
    dirty.Insert(fieldB);
    cache.Insert(fieldB, owner, reinterpret_cast<uint64_t>(&dirty.head), dirty.size, v0);
    dirty.Insert(fieldC);
    cache.Insert(fieldC, owner, reinterpret_cast<uint64_t>(&dirty.head), dirty.size, v0);

    assert(cache.Lookup(fieldA, owner, reinterpret_cast<uint64_t>(&dirty.head), dirty.size, v0));
    assert(cache.Lookup(fieldB, owner, reinterpret_cast<uint64_t>(&dirty.head), dirty.size, v0));
    assert(cache.Lookup(fieldC, owner, reinterpret_cast<uint64_t>(&dirty.head), dirty.size, v0));

    // 3. ABA test: destroy owner, reuse EXACT SAME owner, fieldA, AND head address!
    versions.OnOwnerDestroyed(owner);
    dirty.Clear();
    dirty.Insert(fieldB);  // New object at same address only has fieldB dirty, NOT fieldA!
    uint32_t v1 = versions.Version(owner);
    assert(v1 != v0);
    // Must NOT hit stale fieldA even though owner, fieldA, head are identical and dirty.size >= 1!
    assert(!cache.Lookup(fieldA, owner, reinterpret_cast<uint64_t>(&dirty.head), dirty.size, v1));
    assert(!cache.Lookup(fieldB, owner, reinterpret_cast<uint64_t>(&dirty.head), dirty.size, v1));

    // 4. Unannounced Clear() safety: even without OnOwnerDestroyed, size==0 must miss.
    cache.Insert(fieldB, owner, reinterpret_cast<uint64_t>(&dirty.head), dirty.size, v1);
    assert(cache.Lookup(fieldB, owner, reinterpret_cast<uint64_t>(&dirty.head), dirty.size, v1));
    dirty.Clear();
    assert(!cache.Lookup(fieldB, owner, reinterpret_cast<uint64_t>(&dirty.head), dirty.size, v1));

    // 5. Head pointer swap safety.
    FakeMsvcSet otherHead;
    otherHead.Insert(fieldB);
    dirty.Insert(fieldB);
    cache.Insert(fieldB, owner, reinterpret_cast<uint64_t>(&dirty.head), dirty.size, v1);
    assert(!cache.Lookup(fieldB, owner, reinterpret_cast<uint64_t>(&otherHead.head), otherHead.size, v1));

    // 6. Unrelated owner destruction in a different bucket does NOT invalidate owner.
    uint64_t otherOwner = owner + 0x1000;
    while (OwnerVersionTable::Bucket(otherOwner) == OwnerVersionTable::Bucket(owner)) {
        otherOwner += 0x100;
    }
    versions.OnOwnerDestroyed(otherOwner);
    assert(versions.Version(owner) == v1);
    assert(cache.Lookup(fieldB, owner, reinterpret_cast<uint64_t>(&dirty.head), dirty.size, v1));

    // 7. Regression test: dirtyFields_.clear() followed by inserting a DIFFERENT field
    //    (same owner, same head, curSize >= minSize) MUST NOT false-hit stale fieldA!
    dirty.Clear();
    dirty.Insert(fieldA);
    cache.Insert(fieldA, owner, reinterpret_cast<uint64_t>(&dirty.head), dirty.size, v1);
    assert(cache.Lookup(fieldA, owner, reinterpret_cast<uint64_t>(&dirty.head), dirty.size, v1));
    assert(RbTreeSingletonMatches(&dirty.head, fieldA));

    // 7a. Hooked clear() bumps owner version (sound for ANY size >= 1).
    versions.OnOwnerCleared(owner);
    dirty.Clear();
    dirty.Insert(fieldB);
    dirty.Insert(fieldC);
    const uint32_t v2 = versions.Version(owner);
    assert(v2 != v1);
    assert(!cache.Lookup(fieldA, owner, reinterpret_cast<uint64_t>(&dirty.head), dirty.size, v2));

    // 7b. Defense-in-depth for unannounced clear() + insert(otherField) at size == 1:
    //     RbTreeSingletonMatches rejects fieldA even if ownerVer was unchanged.
    dirty.Clear();
    dirty.Insert(fieldA);
    cache.Insert(fieldA, owner, reinterpret_cast<uint64_t>(&dirty.head), dirty.size, v2);
    dirty.Clear();
    dirty.Insert(fieldB);
    assert(!RbTreeSingletonMatches(&dirty.head, fieldA));
    assert(RbTreeSingletonMatches(&dirty.head, fieldB));

    // 7c. Stale-shrink eviction: if curSize < minSize is observed on Lookup, the stale entry
    //     is evicted so growing curSize back >= minSize later cannot resurrect a false hit.
    dirty.Clear();
    dirty.Insert(fieldA);
    dirty.Insert(fieldB);
    cache.Insert(fieldB, owner, reinterpret_cast<uint64_t>(&dirty.head), dirty.size /*2*/, v2);
    dirty.Clear();
    dirty.Insert(fieldC);  // curSize == 1 < minSize (2)
    assert(!cache.Lookup(fieldB, owner, reinterpret_cast<uint64_t>(&dirty.head), dirty.size, v2));
    dirty.Insert(fieldA);  // curSize == 2 >= minSize (2), but fieldB was evicted!
    assert(!cache.Lookup(fieldB, owner, reinterpret_cast<uint64_t>(&dirty.head), dirty.size, v2));

    std::printf("[PASS] TestAbaDestructionAndClearSafety\n");
}

static void TestDifferentialShadowAndThroughput() {
    OwnerVersionTable versions;
    versions.Reset();
    TrackedDirtyCache cache;
    cache.Reset();

    // Simulate 128 BehaviorTree instances, each with 3 hot TrackedFields (+0xa8, +0xd0, +0xf8)
    // and 16 auxiliary fields, edited repeatedly across 200 turns with periodic destroys/recreates.
    struct SimObj {
        uint64_t baseAddr;
        FakeMsvcSet dirty;
        std::set<uint64_t> oracle;
    };
    std::vector<SimObj*> objs(128);
    for (size_t i = 0; i < objs.size(); ++i) {
        objs[i] = new SimObj{};
        objs[i]->baseAddr = 0x20000000ull + i * 0x400ull;
    }

    std::mt19937 rng(2026);
    uint64_t hits = 0, misses = 0;
    const uint64_t offsets[6] = {0xa8, 0xd0, 0xf8, 0x128, 0x188, 0x378};

    auto t0 = std::chrono::steady_clock::now();
    for (int step = 0; step < 400000; ++step) {
        const size_t oi = rng() & 127u;
        SimObj* o = objs[oi];
        if ((step & 4095) == 4095) {
            // Destroy & recreate at the exact same address (ABA stress).
            versions.OnOwnerDestroyed(o->baseAddr);
            o->dirty.Clear();
            o->oracle.clear();
            versions.OnOwnerDestroyed(o->baseAddr);
            continue;
        }
        const uint64_t field = o->baseAddr + offsets[rng() % 6];
        const uint32_t ver = versions.Version(o->baseAddr);
        const uint64_t head = reinterpret_cast<uint64_t>(&o->dirty.head);
        if (cache.Lookup(field, o->baseAddr, head, o->dirty.size, ver)) {
            ++hits;
            // Differential oracle check: cache hit MUST truly exist in dirty set!
            assert(o->oracle.count(field) == 1);
            assert(RbTreeContains(&o->dirty.head, field));
        } else {
            ++misses;
            o->dirty.Insert(field);
            o->oracle.insert(field);
            cache.Insert(field, o->baseAddr, head, o->dirty.size, ver);
        }
    }
    auto t1 = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    for (auto* o : objs) delete o;

    const double hitPct = 100.0 * static_cast<double>(hits) / static_cast<double>(hits + misses);
    assert(hitPct > 98.0);
    std::printf("[PASS] TestDifferentialShadowAndThroughput (%llu hits / %llu misses = %.2f%% hit, 0 mismatches, %.1f ms)\n",
                static_cast<unsigned long long>(hits),
                static_cast<unsigned long long>(misses),
                hitPct, ms);
}

static void TestPoolMultithreaded() {
    DirtyCachePool<8> pool;
    pool.ResetAll();
    std::vector<std::thread> threads;
    std::atomic<int> claimed{0};
    for (int i = 0; i < 12; ++i) {
        threads.emplace_back([&]() {
            if (pool.ClaimThreadSlot() != nullptr) {
                claimed.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& th : threads) th.join();
    assert(claimed.load() == 8);
    assert(pool.ClaimedCount() == 8);
    std::printf("[PASS] TestPoolMultithreaded\n");
}

}  // namespace

int main() {
    TestRbTreeContains();
    TestAbaDestructionAndClearSafety();
    TestDifferentialShadowAndThroughput();
    TestPoolMultithreaded();
    std::printf("ALL SyncTrackedFast tests passed.\n");
    return 0;
}
