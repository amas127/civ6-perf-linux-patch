#include "modules/gamecore/def_find_fast/DefFindFastCore.h"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>
#include <vector>

using namespace civ6perf::def_find_fast;

struct FakeDef18 {
    uint8_t pad[0x18];
    uint32_t hash;
    int32_t id;
};
static_assert(offsetof(FakeDef18, hash) == 0x18, "hash offset mismatch");

struct FakeDef1C {
    uint8_t pad[0x1c];
    uint32_t hash;
    int32_t id;
};
static_assert(offsetof(FakeDef1C, hash) == 0x1c, "hash offset mismatch");

struct FakeDef24 {
    uint8_t pad[0x24];
    uint32_t hash;
    int32_t id;
};
static_assert(offsetof(FakeDef24, hash) == 0x24, "hash offset mismatch");

int main() {
    static DefCollectionRegistry<512, 131072> reg{};
    reg.ResetAll();

    // 1. Standard collection (HashOff = 0x18) with 128 items + duplicate hash test
    std::vector<FakeDef18> defs(128);
    std::vector<void*> ptrs(128);
    for (int i = 0; i < 128; ++i) {
        defs[i].hash = 0x80000000u + static_cast<uint32_t>(i * 97);
        defs[i].id = i;
        ptrs[i] = &defs[i];
    }
    // Inject duplicate hash at index 50 matching index 20 -> index 20 MUST win (lower_bound parity)
    defs[50].hash = defs[20].hash;

    DefCollectionRaw coll{};
    coll.idxBegin = ptrs.data();
    coll.idxEnd = ptrs.data() + ptrs.size();
    coll.hashBegin = ptrs.data();
    coll.hashEnd = ptrs.data() + ptrs.size();

    for (int i = 0; i < 128; ++i) {
        void* out = nullptr;
        assert(reg.LookupHash<0x18>(&coll, defs[i].hash, &out));
        if (i == 50) {
            assert(out == &defs[20]);
        } else {
            assert(out == &defs[i]);
        }
    }

    // Verified misses
    for (uint32_t k = 0x70000000u; k < 0x70000100u; ++k) {
        void* out = reinterpret_cast<void*>(0x1);
        assert(reg.LookupHash<0x18>(&coll, k, &out));
        assert(out == nullptr);
    }

    // 2. Tiny collection (<= 8 items) fast scan path (HashOff = 0x1c)
    std::vector<FakeDef1C> tiny(5);
    std::vector<void*> tinyPtrs(5);
    for (int i = 0; i < 5; ++i) {
        tiny[i].hash = 0xDEAD0000u + static_cast<uint32_t>(i);
        tiny[i].id = i;
        tinyPtrs[i] = &tiny[i];
    }
    DefCollectionRaw tinyColl{};
    tinyColl.hashBegin = tinyPtrs.data();
    tinyColl.hashEnd = tinyPtrs.data() + tinyPtrs.size();
    for (int i = 0; i < 5; ++i) {
        void* out = nullptr;
        assert(reg.LookupHash<0x1c>(&tinyColl, tiny[i].hash, &out));
        assert(out == &tiny[i]);
    }
    {
        void* out = reinterpret_cast<void*>(0x1);
        assert(reg.LookupHash<0x1c>(&tinyColl, 0xCAFEBABEu, &out));
        assert(out == nullptr);
    }

    // 3. Reload invalidation (changing hashBegin/hashEnd rebuilds automatically)
    std::vector<FakeDef18> defs2(64);
    std::vector<void*> ptrs2(64);
    for (int i = 0; i < 64; ++i) {
        defs2[i].hash = 0xA0000000u + static_cast<uint32_t>(i * 13);
        defs2[i].id = i;
        ptrs2[i] = &defs2[i];
    }
    coll.hashBegin = ptrs2.data();
    coll.hashEnd = ptrs2.data() + ptrs2.size();
    {
        void* out = reinterpret_cast<void*>(0x1);
        assert(reg.LookupHash<0x18>(&coll, defs[0].hash, &out));
        assert(out == nullptr);  // Old entry gone!
        assert(reg.LookupHash<0x18>(&coll, defs2[17].hash, &out));
        assert(out == &defs2[17]);
    }

    // 4. Multi-threaded concurrent build & read stress (HashOff = 0x24)
    std::vector<FakeDef24> mtDefs(256);
    std::vector<void*> mtPtrs(256);
    for (int i = 0; i < 256; ++i) {
        mtDefs[i].hash = 0xC0000000u + static_cast<uint32_t>(i * 31);
        mtDefs[i].id = i;
        mtPtrs[i] = &mtDefs[i];
    }
    DefCollectionRaw mtColl{};
    mtColl.hashBegin = mtPtrs.data();
    mtColl.hashEnd = mtPtrs.data() + mtPtrs.size();

    std::atomic<bool> start{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t]() {
            while (!start.load(std::memory_order_acquire)) {}
            for (int iter = 0; iter < 5000; ++iter) {
                const int idx = (iter + t * 17) & 255;
                void* out = nullptr;
                if (reg.LookupHash<0x24>(&mtColl, mtDefs[idx].hash, &out)) {
                    assert(out == &mtDefs[idx]);
                }
            }
        });
    }
    start.store(true, std::memory_order_release);
    for (auto& th : threads) th.join();

    printf("test_def_find_fast: PASS\n");
    return 0;
}
