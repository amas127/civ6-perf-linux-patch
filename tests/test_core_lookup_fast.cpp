// Native differential & concurrency unit test suite for CoreLookupCore.h.

#include "modules/gamecore/core_lookup_fast/CoreLookupCore.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

using namespace civ6perf::core_lookup_fast;

static int g_failures = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
            ++g_failures;                                                          \
        }                                                                          \
    } while (0)

struct FakeCoastalEntry {
    int32_t pad0;
    int32_t plotIdx;
    uint8_t mid[0x12];
    uint8_t isFlooded;
    uint8_t tail[5];
};
static_assert(sizeof(FakeCoastalEntry) == 0x20, "FakeCoastalEntry stride must be 0x20");
static_assert(offsetof(FakeCoastalEntry, plotIdx) == 0x04, "plotIdx offset");
static_assert(offsetof(FakeCoastalEntry, isFlooded) == 0x1a, "isFlooded offset");

struct FakeTechNode {
    int32_t id;
    uint8_t enabled;
    uint8_t pad[0x2b];
};
static_assert(sizeof(FakeTechNode) == 0x30, "FakeTechNode stride must be 0x30");

static void TestCoastalLowlandIndex() {
    static CoastalLowlandIndex<32768> idx{};
    idx.Reset();

    std::vector<FakeCoastalEntry> vec(300);
    std::memset(vec.data(), 0, vec.size() * sizeof(FakeCoastalEntry));
    for (size_t i = 0; i < vec.size(); ++i) {
        vec[i].plotIdx = static_cast<int32_t>(i * 19 + 7);
        vec[i].isFlooded = static_cast<uint8_t>((i % 5 == 0) ? 1 : 0);
    }

    const uint8_t* begin = reinterpret_cast<const uint8_t*>(vec.data());
    const uint8_t* end = reinterpret_cast<const uint8_t*>(vec.data() + vec.size());
    const void* self = reinterpret_cast<const void*>(0x12340000);

    // Empty range returns 0 immediately.
    uint8_t out = 99;
    CHECK(idx.Lookup(self, begin, begin, 7, &out) && out == 0, "empty vector -> 0");

    // Exhaustive differential check against vanilla linear scan over 6,000 plots.
    for (int32_t p = 0; p < 6000; ++p) {
        uint8_t van = 0;
        for (const auto& e : vec) {
            if (e.plotIdx == p) {
                van = e.isFlooded;
                break;
            }
        }
        uint8_t fast = 99;
        CHECK(idx.Lookup(self, begin, end, p, &fast), "Lookup must succeed");
        CHECK(fast == van, "IsFlooded must match vanilla exactly");
    }

    // Mutate live isFlooded byte in-place (sea-level rise!) -> must reflect immediately without rebuild!
    vec[1].isFlooded = 1;
    uint8_t live = 0;
    CHECK(idx.Lookup(self, begin, end, vec[1].plotIdx, &live) && live == 1,
          "in-place isFlooded mutation must be visible immediately");

    // Out-of-range plotIdx must cleanly request fallback.
    CHECK(!idx.Lookup(self, begin, end, -1, &live), "negative plotIdx falls back");
    CHECK(!idx.Lookup(self, begin, end, 40000, &live), "plotIdx >= MaxPlots falls back");
}

static void TestTechNodeIndex() {
    static TechNodeIndex<4, 1024> idx{};
    idx.Reset();

    // Non-identity shuffled table (like Civics or modded tech trees).
    std::vector<FakeTechNode> civics(80);
    std::memset(civics.data(), 0, civics.size() * sizeof(FakeTechNode));
    for (size_t i = 0; i < civics.size(); ++i) {
        civics[i].id = static_cast<int32_t>((i * 7 + 13) % 120);
        // Ensure unique IDs by offsetting.
        civics[i].id = static_cast<int32_t>(i * 3 + 5);
        civics[i].enabled = static_cast<uint8_t>((i & 1) ? 1 : 0);
    }

    const uint8_t* begin = reinterpret_cast<const uint8_t*>(civics.data());
    const uint8_t* end = reinterpret_cast<const uint8_t*>(civics.data() + civics.size());
    const void* self = reinterpret_cast<const void*>(0xABCD0000);

    for (int32_t id = -1; id < 260; ++id) {
        const uint8_t* van = nullptr;
        if (id != -1) {
            for (size_t i = 0; i < civics.size(); ++i) {
                if (civics[i].id == id) {
                    van = begin + i * sizeof(FakeTechNode);
                    break;
                }
            }
        }
        const uint8_t* fast = nullptr;
        CHECK(idx.Lookup(self, begin, end, id, &fast), "TechNode Lookup must succeed");
        CHECK(fast == van, "TechNode* pointer must match vanilla exactly");
    }

    // Reallocation (new vector address) must trigger automatic rebuild.
    std::vector<FakeTechNode> civics2 = civics;
    civics2.push_back(FakeTechNode{500, 1, {}});
    const uint8_t* b2 = reinterpret_cast<const uint8_t*>(civics2.data());
    const uint8_t* e2 = reinterpret_cast<const uint8_t*>(civics2.data() + civics2.size());
    const uint8_t* got = nullptr;
    CHECK(idx.Lookup(self, b2, e2, 500, &got) && got == b2 + (civics2.size() - 1) * sizeof(FakeTechNode),
          "reallocated table must auto-rebuild and find new node");
}

static void TestPlayerConfigTurnCache() {
    static PlayerConfigTurnCache<256> cache{};
    cache.Reset();

    constexpr uintptr_t kGame = 0x700000;
    constexpr uintptr_t kVm = 0x800000;

    for (int32_t p = 0; p < 64; ++p) {
        const uintptr_t cp = 0x500000 + static_cast<uintptr_t>(p) * 0x40;
        int32_t v = 0;
        CHECK(!cache.Find(cp, kVm + p * 8, kGame, 1, &v), "miss before store");
        cache.Store(cp, kVm + p * 8, kGame, 1, 1000 + p);
    }
    for (int32_t p = 0; p < 64; ++p) {
        const uintptr_t cp = 0x500000 + static_cast<uintptr_t>(p) * 0x40;
        int32_t v = 0;
        if (cache.Find(cp, kVm + p * 8, kGame, 1, &v)) {
            CHECK(v == 1000 + p, "stored value must match");
        }
        // Turn bump must invalidate.
        CHECK(!cache.Find(cp, kVm + p * 8, kGame, 2, &v), "turn change invalidates");
        // Game pointer change must invalidate.
        CHECK(!cache.Find(cp, kVm + p * 8, kGame + 0x100, 1, &v), "game change invalidates");
    }

    // 8-thread concurrent seqlock read/write stress test.
    std::atomic<uint64_t> bad{0};
    std::vector<std::thread> ths;
    for (int t = 0; t < 8; ++t) {
        ths.emplace_back([&, t]() {
            for (int iter = 0; iter < 5000; ++iter) {
                const int p = (iter + t) & 63;
                const uintptr_t cp = 0x500000 + static_cast<uintptr_t>(p) * 0x40;
                const int32_t turn = 10 + (iter >> 8);
                const int32_t expect = p * 17 + turn;
                if ((iter & 7) == 0) {
                    cache.Store(cp, kVm, kGame, turn, expect);
                } else {
                    int32_t v = 0;
                    if (cache.Find(cp, kVm, kGame, turn, &v) && v != expect) {
                        bad.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        });
    }
    for (auto& th : ths) th.join();
    CHECK(bad.load() == 0, "zero torn reads across 8 concurrent threads");
}

int main() {
    TestCoastalLowlandIndex();
    TestTechNodeIndex();
    TestPlayerConfigTurnCache();

    if (g_failures != 0) {
        std::fprintf(stderr, "FAILED: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("PASS: test_core_lookup_fast (all assertions passed)\n");
    return 0;
}
