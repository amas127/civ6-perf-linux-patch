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
    int32_t type;
    int32_t plotIdx;
    uint8_t mid[0x12];
    uint8_t isFlooded;
    uint8_t isSubmerged;
    uint8_t isProtected;
    uint8_t tail[3];
};
static_assert(sizeof(FakeCoastalEntry) == 0x20, "FakeCoastalEntry stride must be 0x20");
static_assert(offsetof(FakeCoastalEntry, type) == 0x00, "type offset");
static_assert(offsetof(FakeCoastalEntry, plotIdx) == 0x04, "plotIdx offset");
static_assert(offsetof(FakeCoastalEntry, isFlooded) == 0x1a, "isFlooded offset");
static_assert(offsetof(FakeCoastalEntry, isSubmerged) == 0x1b, "isSubmerged offset");
static_assert(offsetof(FakeCoastalEntry, isProtected) == 0x1c, "isProtected offset");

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
        vec[i].type = static_cast<int32_t>(i % 3);
        vec[i].plotIdx = static_cast<int32_t>(i * 19 + 7);
        vec[i].isFlooded = static_cast<uint8_t>((i % 5 == 0) ? 1 : 0);
        vec[i].isSubmerged = static_cast<uint8_t>((i % 7 == 0) ? 1 : 0);
        vec[i].isProtected = static_cast<uint8_t>((i % 4 == 0) ? 1 : 0);
    }
    // Append a duplicate plotIdx with different flags -> first entry must win!
    FakeCoastalEntry dup{};
    dup.type = 99;
    dup.plotIdx = vec[3].plotIdx;
    dup.isFlooded = 1;
    dup.isSubmerged = 1;
    dup.isProtected = 1;
    vec.push_back(dup);

    const uint8_t* begin = reinterpret_cast<const uint8_t*>(vec.data());
    const uint8_t* end = reinterpret_cast<const uint8_t*>(vec.data() + vec.size());
    const void* self = reinterpret_cast<const void*>(0x12340000);

    // Empty range returns nullptr / -1 / 0 immediately.
    uint8_t out = 99;
    int32_t outType = 99;
    const uint8_t* outEntry = reinterpret_cast<const uint8_t*>(0x1);
    CHECK(idx.LookupEntry(self, begin, begin, 7, &outEntry) && outEntry == nullptr, "empty vector -> nullptr");
    CHECK(idx.LookupType(self, begin, begin, 7, &outType) && outType == -1, "empty vector -> -1");
    CHECK(idx.Lookup(self, begin, begin, 7, &out) && out == 0, "empty vector -> 0 flooded");
    CHECK(idx.LookupSubmerged(self, begin, begin, 7, &out) && out == 0, "empty vector -> 0 submerged");
    CHECK(idx.LookupProtected(self, begin, begin, 7, &out) && out == 0, "empty vector -> 0 protected");

    // Exhaustive differential check against vanilla linear scan over 6,000 plots.
    for (int32_t p = 0; p < 6000; ++p) {
        const FakeCoastalEntry* vanEntry = nullptr;
        for (const auto& e : vec) {
            if (e.plotIdx == p) {
                vanEntry = &e;
                break;
            }
        }
        const uint8_t* fastEntry = nullptr;
        int32_t fastType = 99;
        uint8_t fastFlood = 99, fastSubm = 99, fastProt = 99;
        CHECK(idx.LookupEntry(self, begin, end, p, &fastEntry), "LookupEntry must succeed");
        CHECK(idx.LookupType(self, begin, end, p, &fastType), "LookupType must succeed");
        CHECK(idx.Lookup(self, begin, end, p, &fastFlood), "Lookup must succeed");
        CHECK(idx.LookupSubmerged(self, begin, end, p, &fastSubm), "LookupSubmerged must succeed");
        CHECK(idx.LookupProtected(self, begin, end, p, &fastProt), "LookupProtected must succeed");
        CHECK(fastEntry == reinterpret_cast<const uint8_t*>(vanEntry), "GetCoastalLowLand must match vanilla");
        CHECK(fastType == (vanEntry ? vanEntry->type : -1), "GetCoastalLowlandType must match vanilla");
        CHECK(fastFlood == (vanEntry ? vanEntry->isFlooded : 0), "IsFlooded must match vanilla");
        CHECK(fastSubm == (vanEntry ? vanEntry->isSubmerged : 0), "IsSubmerged must match vanilla");
        CHECK(fastProt == (vanEntry ? vanEntry->isProtected : 0), "IsProtected must match vanilla");
    }

    // Mutate all live fields in-place (sea-level rise + Flood Barrier) -> must reflect immediately without rebuild!
    vec[1].type = 2;
    vec[1].isFlooded = 1;
    vec[1].isSubmerged = 1;
    vec[1].isProtected = 1;
    uint8_t live = 0;
    int32_t liveType = -1;
    CHECK(idx.LookupType(self, begin, end, vec[1].plotIdx, &liveType) && liveType == 2,
          "in-place type mutation must be visible immediately");
    CHECK(idx.Lookup(self, begin, end, vec[1].plotIdx, &live) && live == 1,
          "in-place isFlooded mutation must be visible immediately");
    CHECK(idx.LookupSubmerged(self, begin, end, vec[1].plotIdx, &live) && live == 1,
          "in-place isSubmerged mutation must be visible immediately");
    CHECK(idx.LookupProtected(self, begin, end, vec[1].plotIdx, &live) && live == 1,
          "in-place isProtected mutation must be visible immediately");

    // Out-of-range plotIdx must cleanly request fallback across all 5 accessors.
    CHECK(!idx.LookupEntry(self, begin, end, -1, &outEntry), "negative plotIdx falls back");
    CHECK(!idx.LookupType(self, begin, end, 40000, &outType), "plotIdx >= MaxPlots falls back");
    CHECK(!idx.Lookup(self, begin, end, -1, &live), "negative plotIdx falls back");
    CHECK(!idx.LookupSubmerged(self, begin, end, 40000, &live), "plotIdx >= MaxPlots falls back");
    CHECK(!idx.LookupProtected(self, begin, end, -5, &live), "negative plotIdx falls back");
}

static void TestPlayerBoolFastFalse() {
    alignas(16) uint8_t fakeCulture[0x380]{};
    uint8_t flags[64]{};
    flags[5] = 1;
    flags[42] = 1;

    constexpr size_t kArrOff = 0x358;
    constexpr size_t kCntOff = 0x368;
    constexpr uint32_t kMaxDirect = 0x800u;

    *reinterpret_cast<const uint8_t**>(fakeCulture + kArrOff) = flags;
    *reinterpret_cast<uint32_t*>(fakeCulture + kCntOff) = 64u;

    CHECK(CheckPlayerBoolFastFalse(nullptr, 0, kArrOff, kCntOff, kMaxDirect) == FastBoolResult::CallVanilla,
          "null self -> CallVanilla");
    CHECK(CheckPlayerBoolFastFalse(fakeCulture, -1, kArrOff, kCntOff, kMaxDirect) == FastBoolResult::KnownFalse,
          "id == -1 -> KnownFalse");
    CHECK(CheckPlayerBoolFastFalse(fakeCulture, -5, kArrOff, kCntOff, kMaxDirect) == FastBoolResult::KnownFalse,
          "negative id -> KnownFalse (unsigned jae)");
    CHECK(CheckPlayerBoolFastFalse(fakeCulture, 64, kArrOff, kCntOff, kMaxDirect) == FastBoolResult::KnownFalse,
          "id == count -> KnownFalse");
    CHECK(CheckPlayerBoolFastFalse(fakeCulture, 0, kArrOff, kCntOff, kMaxDirect) == FastBoolResult::KnownFalse,
          "unresearched civic -> KnownFalse");
    CHECK(CheckPlayerBoolFastFalse(fakeCulture, 5, kArrOff, kCntOff, kMaxDirect) == FastBoolResult::CallVanilla,
          "researched civic -> CallVanilla");
    CHECK(CheckPlayerBoolFastFalse(fakeCulture, 42, kArrOff, kCntOff, kMaxDirect) == FastBoolResult::CallVanilla,
          "researched civic 42 -> CallVanilla");

    // Null array pointer must fall back to vanilla.
    *reinterpret_cast<const uint8_t**>(fakeCulture + kArrOff) = nullptr;
    CHECK(CheckPlayerBoolFastFalse(fakeCulture, 0, kArrOff, kCntOff, kMaxDirect) == FastBoolResult::CallVanilla,
          "null arr -> CallVanilla");

    // Count > kMaxDirect (0x800) must fall back to vanilla so hash-index path isn't bypassed.
    *reinterpret_cast<const uint8_t**>(fakeCulture + kArrOff) = flags;
    *reinterpret_cast<uint32_t*>(fakeCulture + kCntOff) = 0x801u;
    CHECK(CheckPlayerBoolFastFalse(fakeCulture, 0, kArrOff, kCntOff, kMaxDirect) == FastBoolResult::CallVanilla,
          "count > maxDirectCount -> CallVanilla");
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
    TestPlayerBoolFastFalse();
    TestTechNodeIndex();
    TestPlayerConfigTurnCache();

    if (g_failures != 0) {
        std::fprintf(stderr, "FAILED: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("PASS: test_core_lookup_fast (all assertions passed)\n");
    return 0;
}
