#include "modules/global/string_intern/ShardedInternCache.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace civ6perf::string_intern;

static int g_failures = 0;

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
            ++g_failures;                                                      \
        }                                                                      \
    } while (0)

struct StdRwLockPolicy {
    using Lock = std::shared_mutex;
    static void LockShared(Lock& l) { l.lock_shared(); }
    static void UnlockShared(Lock& l) { l.unlock_shared(); }
    static void LockExclusive(Lock& l) { l.lock(); }
    static void UnlockExclusive(Lock& l) { l.unlock(); }
};

// Matches Firaxis GlobalStringTable Entry layout (+0x10 = null-terminated text).
struct FakeEntry {
    uint32_t id;
    uint32_t pad;
    FakeEntry* next;
    char text[1];
};

static FakeEntry* AllocEntry(uint32_t id, const char* s, size_t len) {
    auto* e = static_cast<FakeEntry*>(std::malloc(0x10 + len + 1));
    e->id = id;
    e->pad = 0;
    e->next = nullptr;
    if (len > 0) std::memcpy(e->text, s, len);
    e->text[len] = '\0';
    return e;
}

static void TestBasicLookupInsertAndGrow() {
    ShardedInternCache<StdRwLockPolicy, 0x10> cache;
    std::vector<FakeEntry*> pool;

    // Empty string edge case
    {
        FakeEntry* e0 = AllocEntry(0, "", 0);
        pool.push_back(e0);
        const uint64_t h0 = HashStringBytes("", 0);
        CHECK(cache.Lookup("", 0, h0) == nullptr, "empty string miss before insert");
        cache.Insert("", 0, h0, e0);
        CHECK(cache.Lookup("", 0, h0) == e0, "empty string hit after insert");
    }

    // Insert 20,000 strings (triggers multiple shard resizes beyond 256 cap)
    for (uint32_t i = 1; i <= 20000; ++i) {
        std::string s = "BLP::Texture::Leader_" + std::to_string(i) + "_Diffuse_BC7";
        FakeEntry* e = AllocEntry(i, s.data(), s.size());
        pool.push_back(e);
        const uint64_t h = HashStringBytes(s.data(), s.size());
        CHECK(cache.Lookup(s.data(), s.size(), h) == nullptr, "unique string must miss first");
        cache.Insert(s.data(), s.size(), h, e);
    }

    // Verify all 20,000 strings hit and return the exact same pointer, and prefix strings miss.
    for (uint32_t i = 1; i <= 20000; ++i) {
        std::string s = "BLP::Texture::Leader_" + std::to_string(i) + "_Diffuse_BC7";
        const uint64_t h = HashStringBytes(s.data(), s.size());
        const void* got = cache.Lookup(s.data(), s.size(), h);
        CHECK(got == pool[i], "lookup must return exact Entry*");

        // Substring prefix must not false-match
        const uint64_t hp = HashStringBytes(s.data(), s.size() - 1);
        CHECK(cache.Lookup(s.data(), s.size() - 1, hp) == nullptr, "prefix must not match");
    }

    const auto sum = cache.GetSummary();
    CHECK(sum.uniqueEntries == 20001, "expected 20001 unique entries");
    CHECK(sum.totalCapacity > 20001, "capacity must exceed entries");

    cache.Destroy();
    for (FakeEntry* e : pool) std::free(e);
}

static void TestMultithreadedStress() {
    ShardedInternCache<StdRwLockPolicy, 0x10> cache;

    // Ground-truth synchronized oracle simulating Firaxis's original spinlock + tree.
    std::mutex oracleMu;
    std::unordered_map<std::string, FakeEntry*> oracle;
    uint32_t nextId = 1;

    auto oracleIntern = [&](const std::string& s) -> FakeEntry* {
        std::lock_guard<std::mutex> lk(oracleMu);
        auto it = oracle.find(s);
        if (it != oracle.end()) return it->second;
        FakeEntry* e = AllocEntry(nextId++, s.data(), s.size());
        oracle.emplace(s, e);
        return e;
    };

    // 4,000 distinct strings accessed concurrently by 8 threads (each doing 20,000 lookups).
    std::vector<std::string> vocab;
    vocab.reserve(4000);
    for (int i = 0; i < 4000; ++i) {
        vocab.push_back("ArtDef::Unit::Asset_" + std::to_string(i));
    }

    std::atomic<int> errors{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t]() {
            uint32_t rng = 0x12345678u ^ static_cast<uint32_t>(t * 2654435761u);
            for (int iter = 0; iter < 20000; ++iter) {
                rng ^= rng << 13;
                rng ^= rng >> 17;
                rng ^= rng << 5;
                const std::string& s = vocab[rng % vocab.size()];
                const uint64_t h = HashStringBytes(s.data(), s.size());
                const void* p = cache.Lookup(s.data(), s.size(), h);
                if (!p) {
                    FakeEntry* e = oracleIntern(s);
                    cache.Insert(s.data(), s.size(), h, e);
                    p = e;
                }
                // Verify text matches identically.
                const char* txt = reinterpret_cast<const char*>(p) + 0x10;
                if (std::memcmp(txt, s.data(), s.size()) != 0 || txt[s.size()] != '\0') {
                    errors.fetch_add(1);
                }
            }
        });
    }
    for (auto& th : threads) th.join();

    CHECK(errors.load() == 0, "zero data mismatches under 8-thread concurrent load");
    // Final verification: every cached pointer matches oracle pointer identically.
    for (const auto& [s, expected] : oracle) {
        const uint64_t h = HashStringBytes(s.data(), s.size());
        CHECK(cache.Lookup(s.data(), s.size(), h) == expected, "cached Entry* must match oracle Entry*");
    }

    cache.Destroy();
    for (auto& [_, e] : oracle) std::free(e);
}

int main() {
    TestBasicLookupInsertAndGrow();
    TestMultithreadedStress();

    if (g_failures == 0) {
        std::printf("PASS: test_string_intern (single-thread + 8-thread stress tests passed)\n");
        return 0;
    }
    std::fprintf(stderr, "FAILED: %d check(s)\n", g_failures);
    return 1;
}
