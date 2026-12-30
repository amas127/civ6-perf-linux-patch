// Native differential, concurrency, and benchmark test suite for CityEvalCacheCore.h.

#include "modules/gamecore/city_eval_cache/CityEvalCacheCore.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

using namespace civ6perf::city_eval_cache;

static int g_failures = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
            ++g_failures;                                                          \
        }                                                                          \
    } while (0)

// 1. HypoVec classification must distinguish Empty, Sentinel, and Active accurately.
static void TestHypoClassification() {
    CHECK(ClassifyHypo(nullptr) == HypoKind::Empty, "nullptr must be Empty");
    CHECK(!IsSentinelHypo(nullptr), "nullptr is not Sentinel");

    HypoVec emptyVec{nullptr, 0, 0, 0};
    CHECK(ClassifyHypo(&emptyVec) == HypoKind::Empty, "size=0 must be Empty");

    HypoEntry sentinel{-9999, -9999, -1, -1, -1, -1};
    HypoVec sentVec{&sentinel, 1, 0, 1};
    CHECK(ClassifyHypo(&sentVec) == HypoKind::Sentinel, "exact sentinel must be Sentinel");
    CHECK(IsSentinelHypo(&sentVec), "IsSentinelHypo true on sentinel");

    // Any single altered field must be classified as Active (never cached).
    for (int f = 0; f < 6; ++f) {
        HypoEntry e = sentinel;
        if (f == 0) e.x = 12;
        if (f == 1) e.y = 7;
        if (f == 2) e.plotIdx = 55;
        if (f == 3) e.improvement = 3;
        if (f == 4) e.district = 2;
        if (f == 5) e.wonder = 9;
        HypoVec v{&e, 1, 0, 1};
        CHECK(ClassifyHypo(&v) == HypoKind::Active, "modified sentinel field must be Active");
        CHECK(!IsSentinelHypo(&v), "IsSentinelHypo false on active entry");
    }

    // Two entries (even if both look like sentinels) must be Active.
    HypoEntry pair[2] = {sentinel, sentinel};
    HypoVec pairVec{pair, 2, 0, 2};
    CHECK(ClassifyHypo(&pairVec) == HypoKind::Active, "size=2 must be Active");

    // Null data pointer with size=1 must safely classify as Active (never deref null).
    HypoVec badVec{nullptr, 1, 0, 1};
    CHECK(ClassifyHypo(&badVec) == HypoKind::Active, "null data with size=1 must be Active");
}

// 2. Generation invalidation, wraparound, key discrimination, and saturation eviction.
static void TestMemoTableSemantics() {
    static JobCache cache{};
    cache.gen = 0;
    cache.BeginJob();
    CHECK(cache.gen == 1, "first BeginJob sets gen=1");

    // Insert distinct keys differing by a single field.
    const CanHaveDistrictKey k1{0x1000, 0x2000, 0x3000, 5, 1, 0x7};
    const CanHaveDistrictKey k2{0x1000, 0x2000, 0x3000, 5, 1, 0xF};  // different needRemoveFeature
    const CanHaveDistrictKey k3{0x1000, 0x2050, 0x3000, 5, 1, 0x7};  // different plot

    cache.canHaveDistrict.Insert(cache.gen, k1, k1.Hash(), 1);
    cache.canHaveDistrict.Insert(cache.gen, k2, k2.Hash(), 0);
    cache.canHaveDistrict.Insert(cache.gen, k3, k3.Hash(), 1);

    uint8_t out = 99;
    CHECK(cache.canHaveDistrict.Find(cache.gen, k1, k1.Hash(), &out) && out == 1, "k1 hit");
    CHECK(cache.canHaveDistrict.Find(cache.gen, k2, k2.Hash(), &out) && out == 0, "k2 hit");
    CHECK(cache.canHaveDistrict.Find(cache.gen, k3, k3.Hash(), &out) && out == 1, "k3 hit");

    // Next job must immediately invalidate all entries in O(1).
    cache.BeginJob();
    CHECK(cache.gen == 2, "second BeginJob sets gen=2");
    CHECK(!cache.canHaveDistrict.Find(cache.gen, k1, k1.Hash(), &out), "k1 invalidated on new job");
    CHECK(!cache.canHaveDistrict.Find(cache.gen, k2, k2.Hash(), &out), "k2 invalidated on new job");

    // Test uint32_t generation wraparound (0xFFFFFFFF -> 0 -> ClearGenerations -> 1).
    cache.gen = 0xFFFFFFFFu;
    cache.improvCanBuild.Insert(1, ImprovCanBuildKey{7, 0, -1, 1}, ImprovCanBuildKey{7, 0, -1, 1}.Hash(), 1);
    cache.BeginJob();
    CHECK(cache.gen == 1, "wraparound resets gen to 1");
    CHECK(!cache.improvCanBuild.Find(cache.gen, ImprovCanBuildKey{7, 0, -1, 1},
                                     ImprovCanBuildKey{7, 0, -1, 1}.Hash(), &out),
          "wraparound clears old gen=1 entries");

    // Saturation test: insert 1000 keys into 256-slot table; must terminate O(1) and return accurate values.
    cache.BeginJob();
    for (int32_t i = 0; i < 1000; ++i) {
        ImprovCanBuildKey k{i, 3, -1, 1};
        cache.improvCanBuild.Insert(cache.gen, k, k.Hash(), static_cast<uint8_t>(i & 1));
    }
    int found = 0;
    for (int32_t i = 0; i < 1000; ++i) {
        ImprovCanBuildKey k{i, 3, -1, 1};
        uint8_t v = 99;
        if (cache.improvCanBuild.Find(cache.gen, k, k.Hash(), &v)) {
            CHECK(v == static_cast<uint8_t>(i & 1), "surviving key must hold exact value");
            ++found;
        }
    }
    CHECK(found > 0 && found <= 256, "bounded eviction keeps <= 256 valid entries");

    // High-cardinality Compact GetAdjYield test (5,994 unique entries in 16384-slot 12B/slot table -> 0 evictions).
    cache.BeginJob();
    for (int32_t p = 0; p < 37; ++p) {
        const int32_t px = 10 + (p % 7);
        const int32_t py = 20 + (p / 7);
        for (int32_t adj = 0; adj < 27; ++adj) {
            const uintptr_t adjPtr = 0x500000 + static_cast<uintptr_t>(adj) * 0x40;
            for (int32_t y = 0; y < 6; ++y) {
                uint32_t k32 = 0;
                CHECK(cache.TryMakeCompactAdjKey(0x1000, 1, adjPtr, y, px, py, 0, &k32), "compact adj key ok");
                cache.adjYield.Insert(cache.gen, k32, HashCompactAdjKey(k32), p * 1000 + adj * 10 + y);
            }
        }
    }
    int adjHits = 0;
    for (int32_t p = 0; p < 37; ++p) {
        const int32_t px = 10 + (p % 7);
        const int32_t py = 20 + (p / 7);
        for (int32_t adj = 0; adj < 27; ++adj) {
            const uintptr_t adjPtr = 0x500000 + static_cast<uintptr_t>(adj) * 0x40;
            for (int32_t y = 0; y < 6; ++y) {
                uint32_t k32 = 0;
                CHECK(cache.TryMakeCompactAdjKey(0x1000, 1, adjPtr, y, px, py, 0, &k32), "compact adj key lookup ok");
                int32_t got = -1;
                if (cache.adjYield.Find(cache.gen, k32, HashCompactAdjKey(k32), &got)) {
                    CHECK(got == p * 1000 + adj * 10 + y, "adjYield high-cardinality value match");
                    ++adjHits;
                }
            }
        }
    }
    CHECK(adjHits == 37 * 27 * 6, "all 5994 unique compact adjYield entries retained with 0 evictions");
    // Out-of-scope playerId or coord must fail cleanly to bypass.
    uint32_t badKey = 0;
    CHECK(!cache.TryMakeCompactAdjKey(0x1000, 2, 0x500000, 0, 10, 20, 0, &badKey), "mismatched playerId bypasses");
    CHECK(!cache.TryMakeCompactAdjKey(0x1000, 1, 0x500000, 0, 300, 20, 0, &badKey), "x>255 bypasses");

    // YieldBonus direct 8-slot cache test.
    cache.BeginJob();
    int32_t ybOut = 0;
    CHECK(!cache.yieldBonus.Find(0xABC0, 0, &ybOut), "yieldBonus miss before insert");
    for (int32_t y = 0; y < 6; ++y) {
        cache.yieldBonus.Insert(0xABC0, y, 256 * (y + 1));
    }
    for (int32_t y = 0; y < 6; ++y) {
        CHECK(cache.yieldBonus.Find(0xABC0, y, &ybOut) && ybOut == 256 * (y + 1), "yieldBonus hit");
    }
    CHECK(!cache.yieldBonus.Find(0xDEF0, 0, &ybOut), "different grandStrat misses cleanly");
    CHECK(!cache.yieldBonus.Find(0xABC0, 8, &ybOut), "yieldType>=8 misses cleanly");
}

// 3. Multi-threaded lock-free JobCachePool stress test (16 threads x 2000 jobs).
static void TestPoolConcurrency() {
    static JobCachePool<32> pool{};
    pool.inUseMask.store(0, std::memory_order_relaxed);

    static std::atomic<uint32_t> slotOwners[32];
    for (auto& o : slotOwners) o.store(0, std::memory_order_relaxed);

    std::atomic<uint64_t> collisions{0};
    std::atomic<uint64_t> exhausted{0};
    std::atomic<uint64_t> completed{0};

    constexpr int kThreads = 16;
    constexpr int kIters = 2000;
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 1; t <= kThreads; ++t) {
        threads.emplace_back([&, t]() {
            for (int iter = 0; iter < kIters; ++iter) {
                JobCache* c = pool.Acquire();
                if (!c) {
                    exhausted.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                const uint32_t idx = c->slotIndex;
                uint32_t prev = slotOwners[idx].exchange(static_cast<uint32_t>(t), std::memory_order_acq_rel);
                if (prev != 0) {
                    collisions.fetch_add(1, std::memory_order_relaxed);
                }

                // Write & verify thread-private entries inside this slot.
                const ScoreItemKey sk{
                    static_cast<uintptr_t>(t * 0x1000), 0x5000, 0x6000, iter & 31, 256, 5, 40
                };
                c->scoreItem.Insert(c->gen, sk, sk.Hash(), t * 10000 + iter);
                int32_t got = 0;
                if (!c->scoreItem.Find(c->gen, sk, sk.Hash(), &got) || got != t * 10000 + iter) {
                    collisions.fetch_add(1, std::memory_order_relaxed);
                }

                slotOwners[idx].store(0, std::memory_order_release);
                pool.Release(c);
                completed.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& th : threads) th.join();

    CHECK(collisions.load() == 0, "zero slot ownership collisions across 16 threads");
    CHECK(exhausted.load() == 0, "zero pool exhaustions with 16 threads in 32-slot pool");
    CHECK(completed.load() == static_cast<uint64_t>(kThreads * kIters), "all 32000 jobs completed");
    CHECK(pool.inUseMask.load() == 0, "all slots cleanly released");
}

// 4. Differential + microbenchmark modeling a realistic 37-plot late-game city evaluation.
static void TestCityEvalSimulation() {
    static JobCache cache{};
    cache.gen = 0;

    constexpr int kPlots = 37;
    constexpr int kDistricts = 24;
    constexpr int kImprovements = 55;
    constexpr int kYields = 6;
    constexpr int kCities = 50;

    // Synthetic pure "vanilla" queries that deterministically depend on all inputs.
    auto vanillaImprovCanBuild = [](int32_t imp, int32_t player, int32_t unit, uint8_t chk) -> uint8_t {
        uint64_t x = Mix64(static_cast<uint64_t>(imp * 31 + player * 7 + unit + chk));
        return static_cast<uint8_t>((x % 3) != 0 ? 1 : 0);
    };
    auto vanillaCanHaveDistrict = [](uintptr_t plot, int32_t dist, uint8_t flags) -> uint8_t {
        uint64_t x = Mix64(plot ^ (static_cast<uint64_t>(dist) << 12) ^ flags);
        return static_cast<uint8_t>((x & 1u) != 0 ? 1 : 0);
    };
    auto vanillaAdjYield = [](uintptr_t plot, uintptr_t adj, int32_t y) -> int32_t {
        uint64_t x = Mix64(plot ^ adj ^ static_cast<uint64_t>(y));
        return static_cast<int32_t>(x & 7u);
    };
    auto vanillaScoreItem = [](int32_t item, int32_t turns) -> int32_t {
        return static_cast<int32_t>(Mix64(static_cast<uint64_t>(item * 131 + turns)) & 0xFFFF);
    };

    uint64_t vanillaChecksum = 0;
    uint64_t cachedChecksum = 0;
    uint64_t totalCalls = 0;
    uint64_t cacheHits = 0;

    auto t0 = std::chrono::steady_clock::now();
    for (int city = 0; city < kCities; ++city) {
        const uintptr_t cityPtr = 0x200000 + static_cast<uintptr_t>(city) * 0x2000;
        for (int p = 0; p < kPlots; ++p) {
            const uintptr_t plotPtr = 0x100000 + static_cast<uintptr_t>(p) * 0x50;
            // Loop 1: Districts + ScoreDistrictHelper O(D^2) opportunity cost + unlocked items
            for (int d1 = 0; d1 < kDistricts; ++d1) {
                const uint8_t needRem = static_cast<uint8_t>(p % 3 == 0 ? 1 : 0);
                if (!vanillaCanHaveDistrict(plotPtr, d1, static_cast<uint8_t>(0x7 | (needRem << 3)))) continue;
                for (int d2 = 0; d2 < kDistricts; ++d2) {
                    if (d2 == d1) continue;
                    if (!vanillaCanHaveDistrict(plotPtr, d2, 0x7)) continue;
                    for (int y = 0; y < kYields; ++y) {
                        vanillaChecksum += static_cast<uint64_t>(
                            vanillaAdjYield(plotPtr, 0x500000 + static_cast<uintptr_t>(d2) * 0x40, y));
                    }
                }
                for (int u = 0; u < 3; ++u) {
                    vanillaChecksum += static_cast<uint64_t>(vanillaScoreItem(d1 * 4 + u, 10 + (d1 & 3)));
                }
            }
            // Loop 2: Improvements (plot-independent PlayerCanBuildImprovement)
            for (int imp = 0; imp < kImprovements; ++imp) {
                vanillaChecksum += vanillaImprovCanBuild(imp, 1, -1, 1);
            }
            (void)cityPtr;
        }
    }
    auto t1 = std::chrono::steady_clock::now();

    for (int city = 0; city < kCities; ++city) {
        cache.BeginJob();
        const uintptr_t cityPtr = 0x200000 + static_cast<uintptr_t>(city) * 0x2000;
        for (int p = 0; p < kPlots; ++p) {
            const uintptr_t plotPtr = 0x100000 + static_cast<uintptr_t>(p) * 0x50;
            for (int d1 = 0; d1 < kDistricts; ++d1) {
                const uint8_t needRem = static_cast<uint8_t>(p % 3 == 0 ? 1 : 0);
                const uint8_t f1 = static_cast<uint8_t>(0x7 | (needRem << 3));
                const CanHaveDistrictKey k1{0x10, plotPtr, cityPtr, d1, 1, f1};
                uint8_t ok1 = 0;
                ++totalCalls;
                if (cache.canHaveDistrict.Find(cache.gen, k1, k1.Hash(), &ok1)) {
                    ++cacheHits;
                } else {
                    ok1 = vanillaCanHaveDistrict(plotPtr, d1, f1);
                    cache.canHaveDistrict.Insert(cache.gen, k1, k1.Hash(), ok1);
                }
                if (!ok1) continue;

                for (int d2 = 0; d2 < kDistricts; ++d2) {
                    if (d2 == d1) continue;
                    const CanHaveDistrictKey k2{0x10, plotPtr, cityPtr, d2, 1, 0x7};
                    uint8_t ok2 = 0;
                    ++totalCalls;
                    if (cache.canHaveDistrict.Find(cache.gen, k2, k2.Hash(), &ok2)) {
                        ++cacheHits;
                    } else {
                        ok2 = vanillaCanHaveDistrict(plotPtr, d2, 0x7);
                        cache.canHaveDistrict.Insert(cache.gen, k2, k2.Hash(), ok2);
                    }
                    if (!ok2) continue;

                    const uintptr_t adjDef = 0x500000 + static_cast<uintptr_t>(d2) * 0x40;
                    const int32_t px = 10 + (p % 7);
                    const int32_t py = 20 + (p / 7);
                    for (int y = 0; y < kYields; ++y) {
                        uint32_t k32 = 0;
                        const bool okKey = cache.TryMakeCompactAdjKey(0x10, 1, adjDef, y, px, py, 0, &k32);
                        const uint64_t kh = HashCompactAdjKey(k32);
                        int32_t ay = 0;
                        ++totalCalls;
                        if (okKey && cache.adjYield.Find(cache.gen, k32, kh, &ay)) {
                            ++cacheHits;
                        } else {
                            ay = vanillaAdjYield(plotPtr, adjDef, y);
                            if (okKey) cache.adjYield.Insert(cache.gen, k32, kh, ay);
                        }
                        cachedChecksum += static_cast<uint64_t>(ay);
                    }
                }
                for (int u = 0; u < 3; ++u) {
                    const int32_t item = d1 * 4 + u;
                    const int32_t turns = 10 + (d1 & 3);
                    const ScoreItemKey sk{0x9000, cityPtr, 0xA000, item, 256, turns, 40};
                    int32_t sc = 0;
                    ++totalCalls;
                    if (cache.scoreItem.Find(cache.gen, sk, sk.Hash(), &sc)) {
                        ++cacheHits;
                    } else {
                        sc = vanillaScoreItem(item, turns);
                        cache.scoreItem.Insert(cache.gen, sk, sk.Hash(), sc);
                    }
                    cachedChecksum += static_cast<uint64_t>(sc);
                }
            }
            for (int imp = 0; imp < kImprovements; ++imp) {
                const ImprovCanBuildKey ik{imp, 1, -1, 1};
                uint8_t ok = 0;
                ++totalCalls;
                if (cache.improvCanBuild.Find(cache.gen, ik, ik.Hash(), &ok)) {
                    ++cacheHits;
                } else {
                    ok = vanillaImprovCanBuild(imp, 1, -1, 1);
                    cache.improvCanBuild.Insert(cache.gen, ik, ik.Hash(), ok);
                }
                cachedChecksum += ok;
            }
        }
    }
    auto t2 = std::chrono::steady_clock::now();

    CHECK(cachedChecksum == vanillaChecksum, "bit-identical checksum across 50 simulated 37-plot cities");
    const double hitRate = 100.0 * static_cast<double>(cacheHits) / static_cast<double>(totalCalls);
    CHECK(hitRate > 90.0, "expected >90% cache hit rate on 37-plot city evaluation workload");

    const double msVanilla = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double msCached = std::chrono::duration<double, std::milli>(t2 - t1).count();
    std::printf("CityEval simulation (50 cities x 37 plots): totalCalls=%llu cacheHits=%llu (%.2f%% hit rate, %.2f ms -> %.2f ms)\n",
                static_cast<unsigned long long>(totalCalls),
                static_cast<unsigned long long>(cacheHits),
                hitRate, msVanilla, msCached);
}

static void TestDistProdCostKeyDistinctness() {
    static JobCache cache{};
    cache.gen = 0;
    cache.BeginJob();

    const uintptr_t bq1 = 0x100000ULL;
    const uintptr_t bq2 = 0x100100ULL;

    const DistProdCostKey kBase{ bq1, 4, -1, -1 };
    const DistProdCostKey kDiffRes{ bq1, 4, -1, 12 };
    const DistProdCostKey kDiffFeat{ bq1, 4, 3, -1 };
    const DistProdCostKey kDiffBoth{ bq1, 4, 3, 12 };
    const DistProdCostKey kDiffDist{ bq1, 5, -1, -1 };
    const DistProdCostKey kDiffBq{ bq2, 4, -1, -1 };

    cache.distProdCost.Insert(cache.gen, kBase, kBase.Hash(), 54);
    cache.distProdCost.Insert(cache.gen, kDiffRes, kDiffRes.Hash(), 81);
    cache.distProdCost.Insert(cache.gen, kDiffFeat, kDiffFeat.Hash(), 65);
    cache.distProdCost.Insert(cache.gen, kDiffBoth, kDiffBoth.Hash(), 92);
    cache.distProdCost.Insert(cache.gen, kDiffDist, kDiffDist.Hash(), 120);
    cache.distProdCost.Insert(cache.gen, kDiffBq, kDiffBq.Hash(), 150);

    int32_t out = 0;
    CHECK(cache.distProdCost.Find(cache.gen, kBase, kBase.Hash(), &out) && out == 54, "kBase exact lookup");
    CHECK(cache.distProdCost.Find(cache.gen, kDiffRes, kDiffRes.Hash(), &out) && out == 81, "distinct resourceType must not collide");
    CHECK(cache.distProdCost.Find(cache.gen, kDiffFeat, kDiffFeat.Hash(), &out) && out == 65, "distinct featureType must not collide");
    CHECK(cache.distProdCost.Find(cache.gen, kDiffBoth, kDiffBoth.Hash(), &out) && out == 92, "distinct feature+resource must not collide");
    CHECK(cache.distProdCost.Find(cache.gen, kDiffDist, kDiffDist.Hash(), &out) && out == 120, "distinct districtType must not collide");
    CHECK(cache.distProdCost.Find(cache.gen, kDiffBq, kDiffBq.Hash(), &out) && out == 150, "distinct buildQueue must not collide");
    CHECK(!(kBase == kDiffRes), "operator== must distinguish resourceType");
    CHECK(!(kBase == kDiffFeat), "operator== must distinguish featureType");
}

int main() {
    TestHypoClassification();
    TestMemoTableSemantics();
    TestDistProdCostKeyDistinctness();
    TestPoolConcurrency();
    TestCityEvalSimulation();

    if (g_failures != 0) {
        std::fprintf(stderr, "FAILED: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("PASS: test_city_eval_cache (all assertions passed)\n");
    return 0;
}
