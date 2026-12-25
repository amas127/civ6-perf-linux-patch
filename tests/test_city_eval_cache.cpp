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

    // High-cardinality GetAdjYield test (6,000 unique entries in 16384-slot table -> ~36.6% load, 0 evictions).
    cache.BeginJob();
    for (int32_t p = 0; p < 37; ++p) {
        for (int32_t adj = 0; adj < 27; ++adj) {
            for (int32_t y = 0; y < 6; ++y) {
                const GetAdjYieldKey ak{
                    0x1000,
                    0x500000 + static_cast<uintptr_t>(adj) * 0x40,
                    0x100000 + static_cast<uintptr_t>(p) * 0x50,
                    1, y, 0
                };
                cache.adjYield.Insert(cache.gen, ak, ak.Hash(), p * 1000 + adj * 10 + y);
            }
        }
    }
    int adjHits = 0;
    for (int32_t p = 0; p < 37; ++p) {
        for (int32_t adj = 0; adj < 27; ++adj) {
            for (int32_t y = 0; y < 6; ++y) {
                const GetAdjYieldKey ak{
                    0x1000,
                    0x500000 + static_cast<uintptr_t>(adj) * 0x40,
                    0x100000 + static_cast<uintptr_t>(p) * 0x50,
                    1, y, 0
                };
                int32_t got = -1;
                if (cache.adjYield.Find(cache.gen, ak, ak.Hash(), &got)) {
                    CHECK(got == p * 1000 + adj * 10 + y, "adjYield high-cardinality value match");
                    ++adjHits;
                }
            }
        }
    }
    CHECK(adjHits == 37 * 27 * 6, "all 5994 unique adjYield entries retained with 0 evictions");

    // 4 new pure query caches: CanBuildBuilding, ScoreBuilding, ScoreDistrictBase, CanBuildDistrict.
    cache.BeginJob();
    const CanBuildBuildingKey bb1{0x8000, 42, -1, 0x3};
    const CanBuildBuildingKey bb2{0x8000, 42, -1, 0x7};
    cache.canBuildBuilding.Insert(cache.gen, bb1, bb1.Hash(), 1);
    cache.canBuildBuilding.Insert(cache.gen, bb2, bb2.Hash(), 0);
    uint8_t bbOut = 99;
    CHECK(cache.canBuildBuilding.Find(cache.gen, bb1, bb1.Hash(), &bbOut) && bbOut == 1, "bb1 hit");
    CHECK(cache.canBuildBuilding.Find(cache.gen, bb2, bb2.Hash(), &bbOut) && bbOut == 0, "bb2 hit");

    const ScoreBuildingKey sb1{0x1000, 0x2000, 42, 256, 8, 40};
    const ScoreBuildingKey sb2{0x1000, 0x2000, 42, 256, 9, 40};
    cache.scoreBuilding.Insert(cache.gen, sb1, sb1.Hash(), 12345);
    cache.scoreBuilding.Insert(cache.gen, sb2, sb2.Hash(), 67890);
    int32_t sOut = 0;
    CHECK(cache.scoreBuilding.Find(cache.gen, sb1, sb1.Hash(), &sOut) && sOut == 12345, "sb1 hit");
    CHECK(cache.scoreBuilding.Find(cache.gen, sb2, sb2.Hash(), &sOut) && sOut == 67890, "sb2 hit");

    const ScoreDistrictBaseKey sdb1{0x1000, 0x2000, 7, 256, 6, 40, -9999, -9999};
    const ScoreDistrictBaseKey sdb2{0x1000, 0x2000, 7, 256, 6, 40, 12, 34};
    cache.scoreDistrictBase.Insert(cache.gen, sdb1, sdb1.Hash(), 555);
    cache.scoreDistrictBase.Insert(cache.gen, sdb2, sdb2.Hash(), 777);
    CHECK(cache.scoreDistrictBase.Find(cache.gen, sdb1, sdb1.Hash(), &sOut) && sOut == 555, "sdb1 hit");
    CHECK(cache.scoreDistrictBase.Find(cache.gen, sdb2, sdb2.Hash(), &sOut) && sOut == 777, "sdb2 hit");

    // CanBuildDistrict: must distinguish any single differing input byte in outResults[0..0x58)
    // and preserve all 0x58 output bytes bit-for-bit.
    uint8_t inA[kCanBuildDistrictOutBytes]{};
    uint8_t inB[kCanBuildDistrictOutBytes]{};
    for (size_t i = 0; i < kCanBuildDistrictOutBytes; ++i) {
        inA[i] = static_cast<uint8_t>((i * 7 + 3) & 0xFF);
        inB[i] = inA[i];
    }
    inB[0x24] ^= 0x01;  // 1-bit flip in input POD struct

    CanBuildDistrictKey cbd1{};
    cbd1.buildQueuePtr = 0x8000;
    cbd1.districtId = 5;
    cbd1.flags5 = 0x15;
    std::memcpy(cbd1.inBytes, inA, kCanBuildDistrictOutBytes);
    cbd1.inHash = HashBytes58(cbd1.inBytes);

    CanBuildDistrictKey cbd2 = cbd1;
    std::memcpy(cbd2.inBytes, inB, kCanBuildDistrictOutBytes);
    cbd2.inHash = HashBytes58(cbd2.inBytes);
    CHECK(cbd1.inHash != cbd2.inHash, "1-bit flip in CanBuildDistrict input changes HashBytes58");

    CanBuildDistrictVal val1{};
    val1.ret = 1;
    for (size_t i = 0; i < kCanBuildDistrictOutBytes; ++i) {
        val1.outBytes[i] = static_cast<uint8_t>((i * 13 + 0x5A) & 0xFF);
    }
    CanBuildDistrictVal val2{};
    val2.ret = 0;
    for (size_t i = 0; i < kCanBuildDistrictOutBytes; ++i) {
        val2.outBytes[i] = static_cast<uint8_t>((i * 17 + 0xA5) & 0xFF);
    }

    cache.canBuildDistrict.Insert(cache.gen, cbd1, cbd1.Hash(), val1);
    cache.canBuildDistrict.Insert(cache.gen, cbd2, cbd2.Hash(), val2);

    CanBuildDistrictVal gotVal{};
    CHECK(cache.canBuildDistrict.Find(cache.gen, cbd1, cbd1.Hash(), &gotVal) &&
          gotVal.ret == 1 &&
          std::memcmp(gotVal.outBytes, val1.outBytes, kCanBuildDistrictOutBytes) == 0,
          "cbd1 hit with bit-exact 0x58 output bytes");
    CHECK(cache.canBuildDistrict.Find(cache.gen, cbd2, cbd2.Hash(), &gotVal) &&
          gotVal.ret == 0 &&
          std::memcmp(gotVal.outBytes, val2.outBytes, kCanBuildDistrictOutBytes) == 0,
          "cbd2 hit with bit-exact 0x58 output bytes");

    cache.BeginJob();
    CHECK(!cache.canBuildBuilding.Find(cache.gen, bb1, bb1.Hash(), &bbOut), "bb1 invalidated");
    CHECK(!cache.scoreBuilding.Find(cache.gen, sb1, sb1.Hash(), &sOut), "sb1 invalidated");
    CHECK(!cache.scoreDistrictBase.Find(cache.gen, sdb1, sdb1.Hash(), &sOut), "sdb1 invalidated");
    CHECK(!cache.canBuildDistrict.Find(cache.gen, cbd1, cbd1.Hash(), &gotVal), "cbd1 invalidated");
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
    constexpr int kBuildings = 80;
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
    auto vanillaCanBuildBuilding = [](uintptr_t bq, int32_t bld) -> uint8_t {
        return static_cast<uint8_t>((Mix64(bq ^ static_cast<uint64_t>(bld * 19)) & 3u) != 0 ? 1 : 0);
    };
    auto vanillaScoreBuilding = [](uintptr_t city, int32_t bld, int32_t turns) -> int32_t {
        return static_cast<int32_t>(Mix64(city ^ static_cast<uint64_t>(bld * 73 + turns)) & 0x7FFF);
    };
    auto vanillaScoreDistBase = [](uintptr_t city, int32_t dist, int32_t turns) -> int32_t {
        return static_cast<int32_t>(Mix64(city ^ static_cast<uint64_t>(dist * 97 + turns)) & 0x7FFF);
    };
    auto vanillaCanBuildDistrict = [](uintptr_t bq, int32_t dist, uint8_t* out) -> uint8_t {
        uint64_t h = Mix64(bq ^ static_cast<uint64_t>(dist * 41));
        out[0x00] = static_cast<uint8_t>(h & 0xFF);
        out[0x14] = static_cast<uint8_t>((h >> 8) & 0xFF);
        out[0x55] = static_cast<uint8_t>((h >> 16) & 0xFF);
        return static_cast<uint8_t>((h & 1u) != 0 ? 1 : 0);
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
            // Loop 3: Plot-independent building/district checks & scores
            const uintptr_t bqPtr = cityPtr + 0x180;
            for (int b = 0; b < kBuildings; ++b) {
                if (vanillaCanBuildBuilding(bqPtr, b)) {
                    vanillaChecksum += static_cast<uint64_t>(vanillaScoreBuilding(cityPtr, b, 6 + (b & 7)));
                }
            }
            for (int d = 0; d < kDistricts; ++d) {
                uint8_t pod[kCanBuildDistrictOutBytes]{};
                uint8_t okD = vanillaCanBuildDistrict(bqPtr, d, pod);
                vanillaChecksum += okD + pod[0x00] + pod[0x14] + pod[0x55];
                if (okD) {
                    vanillaChecksum += static_cast<uint64_t>(vanillaScoreDistBase(cityPtr, d, 8 + (d & 3)));
                }
            }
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
                    for (int y = 0; y < kYields; ++y) {
                        const GetAdjYieldKey ak{0x10, adjDef, plotPtr, 1, y, 0};
                        int32_t ay = 0;
                        ++totalCalls;
                        if (cache.adjYield.Find(cache.gen, ak, ak.Hash(), &ay)) {
                            ++cacheHits;
                        } else {
                            ay = vanillaAdjYield(plotPtr, adjDef, y);
                            cache.adjYield.Insert(cache.gen, ak, ak.Hash(), ay);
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
            const uintptr_t bqPtr = cityPtr + 0x180;
            for (int b = 0; b < kBuildings; ++b) {
                const CanBuildBuildingKey bk{bqPtr, b, -1, 0x1};
                uint8_t okB = 0;
                ++totalCalls;
                if (cache.canBuildBuilding.Find(cache.gen, bk, bk.Hash(), &okB)) {
                    ++cacheHits;
                } else {
                    okB = vanillaCanBuildBuilding(bqPtr, b);
                    cache.canBuildBuilding.Insert(cache.gen, bk, bk.Hash(), okB);
                }
                if (okB) {
                    const ScoreBuildingKey sbk{0x9000, cityPtr, b, 256, 6 + (b & 7), 40};
                    int32_t scB = 0;
                    ++totalCalls;
                    if (cache.scoreBuilding.Find(cache.gen, sbk, sbk.Hash(), &scB)) {
                        ++cacheHits;
                    } else {
                        scB = vanillaScoreBuilding(cityPtr, b, 6 + (b & 7));
                        cache.scoreBuilding.Insert(cache.gen, sbk, sbk.Hash(), scB);
                    }
                    cachedChecksum += static_cast<uint64_t>(scB);
                }
            }
            for (int d = 0; d < kDistricts; ++d) {
                uint8_t pod[kCanBuildDistrictOutBytes]{};
                CanBuildDistrictKey dk{};
                dk.buildQueuePtr = bqPtr;
                dk.districtId = d;
                dk.flags5 = 0x05;
                std::memcpy(dk.inBytes, pod, kCanBuildDistrictOutBytes);
                dk.inHash = HashBytes58(dk.inBytes);
                CanBuildDistrictVal dv{};
                ++totalCalls;
                if (cache.canBuildDistrict.Find(cache.gen, dk, dk.Hash(), &dv)) {
                    ++cacheHits;
                    std::memcpy(pod, dv.outBytes, kCanBuildDistrictOutBytes);
                } else {
                    dv.ret = vanillaCanBuildDistrict(bqPtr, d, pod);
                    std::memcpy(dv.outBytes, pod, kCanBuildDistrictOutBytes);
                    cache.canBuildDistrict.Insert(cache.gen, dk, dk.Hash(), dv);
                }
                cachedChecksum += dv.ret + pod[0x00] + pod[0x14] + pod[0x55];
                if (dv.ret) {
                    const ScoreDistrictBaseKey sdk{0x9000, cityPtr, d, 256, 8 + (d & 3), 40, -9999, -9999};
                    int32_t scD = 0;
                    ++totalCalls;
                    if (cache.scoreDistrictBase.Find(cache.gen, sdk, sdk.Hash(), &scD)) {
                        ++cacheHits;
                    } else {
                        scD = vanillaScoreDistBase(cityPtr, d, 8 + (d & 3));
                        cache.scoreDistrictBase.Insert(cache.gen, sdk, sdk.Hash(), scD);
                    }
                    cachedChecksum += static_cast<uint64_t>(scD);
                }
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

int main() {
    TestHypoClassification();
    TestMemoTableSemantics();
    TestPoolConcurrency();
    TestCityEvalSimulation();

    if (g_failures != 0) {
        std::fprintf(stderr, "FAILED: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("PASS: test_city_eval_cache (all assertions passed)\n");
    return 0;
}
