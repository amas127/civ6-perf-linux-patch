#include "modules/global/sync_fix/SyncFixCore.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <unordered_map>
#include <vector>

using namespace civ6perf::syncfix;

namespace {

static const uint32_t kPrimes[] = {
    17, 37, 79, 163, 331, 673, 1361, 2729, 5471, 10949, 21911, 43853, 87719, 175447
};

static int g_liveNodes = 0;

static RehashPair* CIV6PERF_FASTCALL FakeGetRehash(void* /*policy*/, RehashPair* out,
                                                   uint32_t nBuckets, uint32_t nElements, uint32_t nAdd) {
    if (nElements + nAdd > nBuckets) {
        for (uint32_t p : kPrimes) {
            if (p > nBuckets) {
                out->first = 1;
                out->second = p;
                return out;
            }
        }
    }
    out->first = 0;
    out->second = 0;
    return out;
}

static void* CIV6PERF_FASTCALL FakeAlloc(size_t size, const char*, int, unsigned, const char*, int) {
    ++g_liveNodes;
    return malloc(size);
}

static void CIV6PERF_FASTCALL FakeFree(void*, void* p, size_t) {
    --g_liveNodes;
    free(p);
}

static void CIV6PERF_FASTCALL FakeRehash(Table* t, uint32_t newCount) {
    Node** next = static_cast<Node**>(calloc(newCount + 1, sizeof(Node*)));
    next[newCount] = reinterpret_cast<Node*>(static_cast<uintptr_t>(-1));
    for (uint32_t b = 0; b < t->nBuckets; ++b) {
        Node* x = t->buckets[b];
        while (x) {
            Node* nx = x->next;
            const uint32_t nb = static_cast<uint32_t>(x->key) % newCount;
            x->next = next[nb];
            next[nb] = x;
            x = nx;
        }
    }
    free(t->buckets);
    t->buckets = next;
    t->nBuckets = newCount;
}

static void FreeTable(Table* t) {
    for (uint32_t b = 0; b < t->nBuckets; ++b) {
        Node* x = t->buckets[b];
        while (x) {
            Node* nx = x->next;
            FakeFree(nullptr, x, sizeof(Node));
            x = nx;
        }
    }
    free(t->buckets);
    t->buckets = nullptr;
    t->nBuckets = 0;
    t->nElements = 0;
}

}  // namespace

int main() {
    Table t{};
    t.nBuckets = 17;
    t.buckets = static_cast<Node**>(calloc(t.nBuckets + 1, sizeof(Node*)));
    t.buckets[t.nBuckets] = reinterpret_cast<Node*>(static_cast<uintptr_t>(-1));

    Helpers h{ &FakeGetRehash, &FakeAlloc, &FakeRehash, &FakeFree };
    Index idx;
    std::string why;
    assert(idx.Rebuild(&t, &why) == true);

    std::unordered_map<uint64_t, void*> oracle;
    std::vector<uint64_t> activeKeys;
    std::mt19937_64 rng(0xC176BEEFull);

    // Mix normal keys + heavy single-bucket modifier keys (same low 32 bits = 0x0045FFFF)
    const int kOps = 120000;
    for (int step = 0; step < kOps; ++step) {
        const uint32_t action = static_cast<uint32_t>(rng() % 100);
        if (action < 58 || activeKeys.empty()) {
            const bool modifierKey = (rng() % 4) != 0;
            const uint64_t hi = (rng() % 25000) + 1;
            const uint64_t lo = modifierKey ? 0x0045FFFFull : ((rng() % 500) + 1);
            const uint64_t key = (hi << 32) | lo;
            void* val = reinterpret_cast<void*>(static_cast<uintptr_t>(key | 1ull));

            bool ret = false;
            OpInfo info{};
            const Op op = idx.Register(&t, key, val, h, &ret, &info);
            const auto it = oracle.find(key);
            if (it == oracle.end()) {
                assert(op == Op::Done && ret == true && info.inserted == true);
                oracle.emplace(key, val);
                activeKeys.push_back(key);
            } else {
                assert(op == Op::Done && ret == true && info.already == true);
            }
        } else if (action < 92) {
            const size_t pick = static_cast<size_t>(rng() % activeKeys.size());
            const uint64_t key = activeKeys[pick];
            activeKeys[pick] = activeKeys.back();
            activeKeys.pop_back();
            void* val = oracle[key];

            OpInfo info{};
            const Op op = idx.Unregister(&t, key, val, h, &info);
            assert(op == Op::Done);
            oracle.erase(key);
        } else if (action < 96) {
            // Collision check: different archive for existing key -> Op::Slow
            const uint64_t key = activeKeys[static_cast<size_t>(rng() % activeKeys.size())];
            void* bogus = reinterpret_cast<void*>(0xDEADBEEFull);
            bool ret = false;
            OpInfo info{};
            assert(idx.Register(&t, key, bogus, h, &ret, &info) == Op::Slow);
            assert(idx.Unregister(&t, key, bogus, h, &info) == Op::Slow);
        } else {
            // Full table-vs-index audit
            assert(idx.Audit(&t, &why) == true);
            assert(t.nElements == oracle.size());
        }
    }

    assert(idx.Audit(&t, &why) == true);
    assert(t.nElements == oracle.size());

    // Drain every remaining entry and verify zero leaks
    for (uint64_t key : activeKeys) {
        OpInfo info{};
        assert(idx.Unregister(&t, key, oracle[key], h, &info) == Op::Done);
    }
    assert(t.nElements == 0);
    assert(idx.Size() == 0);
    assert(idx.Audit(&t, &why) == true);

    FreeTable(&t);
    assert(g_liveNodes == 0);
    printf("PASS: test_syncfix_core (%d ops, 0 mismatches, 0 leaks)\n", kOps);
    return 0;
}
