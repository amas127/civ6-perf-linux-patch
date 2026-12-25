// Native differential, algebraic, concurrency, and simulation tests for TradePathCore.h.

#include "modules/gamecore/trade_path_fast/TradePathCore.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

using namespace civ6perf::trade_path_fast;

static int g_failures = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
            ++g_failures;                                                          \
        }                                                                          \
    } while (0)

// Exact reference model of vanilla TradePF_ComputeMovesLeft (0x3921c0) for parentMoves >= 0.
static void ReferenceComputeMoves(int32_t parentMoves, bool isWaterCross, bool canOcean,
                                  bool childIsLand, int32_t resetRange,
                                  int32_t* outMoves, uint8_t* outDidReset) {
    int32_t ebx = parentMoves;
    uint8_t reset = 0;
    if (isWaterCross) {
        if (ebx > 0x100) ebx = 0x100;
    } else if (!canOcean && childIsLand) {
        if (ebx > 0x100) ebx = 0x100;
    }
    if (resetRange > 0) {
        ebx = resetRange << 8;
        reset = 1;
    }
    ebx -= 0x100;
    *outMoves = ebx;
    *outDidReset = reset;
}

// 1. Exhaustively verify MovesEdgeVal algebraic classification & upgrade across all regimes.
static void TestMovesAlgebraExhaustive() {
    const int32_t moveLevels[] = {0, 0x80, 0x100, 0x200, 0x300, 0x1500, 0x3000};
    const int32_t resetRanges[] = {0, 3, 15, 30};

    for (int wc = 0; wc <= 1; ++wc) {
        for (int co = 0; co <= 1; ++co) {
            for (int cl = 0; cl <= 1; ++cl) {
                for (int32_t rr : resetRanges) {
                    // Test starting from EVERY possible first observation (including low <= 0x100).
                    for (int32_t firstMoves : moveLevels) {
                        int32_t refM = 0;
                        uint8_t refR = 0;
                        ReferenceComputeMoves(firstMoves, wc != 0, co != 0, cl != 0, rr, &refM, &refR);
                        MovesEdgeVal entry = ClassifyMovesResult(firstMoves, refM, refR);

                        // Query EVERY other parentMoves level against this cached entry.
                        for (int32_t qMoves : moveLevels) {
                            int32_t wantM = 0;
                            uint8_t wantR = 0;
                            ReferenceComputeMoves(qMoves, wc != 0, co != 0, cl != 0, rr, &wantM, &wantR);

                            int32_t gotM = 0;
                            uint8_t gotR = 0;
                            if (EvalMovesEdge(entry, qMoves, &gotM, &gotR)) {
                                CHECK(gotM == wantM && gotR == wantR,
                                      "EvalMovesEdge must match vanilla bit-for-bit");
                            } else {
                                // Must ONLY happen when entry is NoResetLow and qMoves > 0x100.
                                CHECK(entry.kind == MovesKind::NoResetLow && qMoves > 0x100,
                                      "miss only allowed on NoResetLow upgrade");
                                entry = ClassifyMovesResult(qMoves, wantM, wantR);
                                CHECK(entry.kind == MovesKind::Clamp256 || entry.kind == MovesKind::Unclamped,
                                      "upgraded entry must resolve Clamp256 vs Unclamped");
                                CHECK(EvalMovesEdge(entry, qMoves, &gotM, &gotR) &&
                                      gotM == wantM && gotR == wantR,
                                      "upgraded entry evaluates bit-identically");
                            }
                        }
                    }
                }
            }
        }
    }
}

// 2. Generation scoping: batch reuse vs standalone isolation + wraparound.
static void TestBatchAndStandaloneScoping() {
    static TradePfCache slot{};
    slot.slotGen = 0;
    slot.lastBatchGen = 0;

    // Start batch #10, search #1
    slot.BeginSearch(10, true);
    const uint32_t g1 = slot.slotGen;
    const TunnelKey tk{12, 34};
    slot.tunnelCount.Insert(slot.slotGen, tk, tk.Hash(), 2);

    // Search #2 in SAME batch #10 -> must KEEP generation & hit!
    slot.BeginSearch(10, true);
    CHECK(slot.slotGen == g1, "same batch keeps slotGen");
    int32_t tc = -1;
    CHECK(slot.tunnelCount.Find(slot.slotGen, tk, tk.Hash(), &tc) && tc == 2,
          "batch reuse hits across city-to-city searches");

    // Batch #11 -> must bump generation & invalidate!
    slot.BeginSearch(11, true);
    CHECK(slot.slotGen != g1, "new batch bumps slotGen");
    CHECK(!slot.tunnelCount.Find(slot.slotGen, tk, tk.Hash(), &tc),
          "new batch invalidates previous batch");

    // Standalone search #1 -> inserts entry
    slot.BeginSearch(0, false);
    const uint32_t gs1 = slot.slotGen;
    slot.tunnelCount.Insert(slot.slotGen, tk, tk.Hash(), 5);
    CHECK(slot.tunnelCount.Find(slot.slotGen, tk, tk.Hash(), &tc) && tc == 5,
          "within-search hit works for standalone");

    // Standalone search #2 -> MUST bump generation & invalidate immediately!
    slot.BeginSearch(0, false);
    CHECK(slot.slotGen != gs1, "standalone search always gets fresh generation");
    CHECK(!slot.tunnelCount.Find(slot.slotGen, tk, tk.Hash(), &tc),
          "standalone search never reads stale entries");

    // Generation wraparound (0xFFFFFFFF -> 0 -> ClearGenerations -> 1)
    slot.tunnelCount.Insert(1, tk, tk.Hash(), 9);
    slot.slotGen = 0xFFFFFFFFu;
    slot.BeginSearch(0, false);
    CHECK(slot.slotGen == 1, "wraparound resets slotGen to 1");
    CHECK(!slot.tunnelCount.Find(slot.slotGen, tk, tk.Hash(), &tc),
          "wraparound clears old gen=1 slots");
}

// 3. Key discrimination for CanEnter (including Firaxis cx==destX || cy==destY quirk) and GetCost.
static void TestKeyDiscrimination() {
    static TradePfCache slot{};
    slot.BeginSearch(1, true);

    const CanEnterKey k1{0, 10, 20, 11, 20, 0x6};  // destMatch=0
    const CanEnterKey k2{0, 10, 20, 11, 20, 0x7};  // destMatch=1
    const CanEnterKey k3{1, 10, 20, 11, 20, 0x6};  // different player
    slot.canEnter.Insert(slot.slotGen, k1, k1.Hash(), CanEnterVal{0x02, 0x01, 0x01, 0});
    slot.canEnter.Insert(slot.slotGen, k2, k2.Hash(), CanEnterVal{0x02, 0x01, 0x00, 1});
    slot.canEnter.Insert(slot.slotGen, k3, k3.Hash(), CanEnterVal{0x12, 0x05, 0x00, 0});

    CanEnterVal out{};
    CHECK(slot.canEnter.Find(slot.slotGen, k1, k1.Hash(), &out) && out.b52 == 1 && out.staticPassable == 0, "k1 hit");
    CHECK(slot.canEnter.Find(slot.slotGen, k2, k2.Hash(), &out) && out.b52 == 0 && out.staticPassable == 1, "k2 hit");
    CHECK(slot.canEnter.Find(slot.slotGen, k3, k3.Hash(), &out) && out.b50 == 0x12 && out.b51 == 0x05, "k3 hit");

    const GetCostKey c1{10, 20, 11, 20, 2, 0};
    const GetCostKey c2{10, 20, 11, 20, 2, 1};  // didReset differs
    const GetCostKey c3{10, 20, 11, 20, 3, 0};  // bestRouteType differs
    slot.getCost.Insert(slot.slotGen, c1, c1.Hash(), 0x6400);
    slot.getCost.Insert(slot.slotGen, c2, c2.Hash(), 0x277400);
    slot.getCost.Insert(slot.slotGen, c3, c3.Hash(), 0x6E00);

    int32_t cost = 0;
    CHECK(slot.getCost.Find(slot.slotGen, c1, c1.Hash(), &cost) && cost == 0x6400, "c1 hit");
    CHECK(slot.getCost.Find(slot.slotGen, c2, c2.Hash(), &cost) && cost == 0x277400, "c2 hit");
    CHECK(slot.getCost.Find(slot.slotGen, c3, c3.Hash(), &cost) && cost == 0x6E00, "c3 hit");
}

// 4. Multi-threaded TradePfCachePool<24> binding + multi-destination batch simulation.
static void TestPoolConcurrencyAndBatchSim() {
    static TradePfCachePool<24> pool{};
    pool.ResetAll();

    std::atomic<uint64_t> errors{0};
    std::atomic<uint64_t> totalHits{0};
    std::atomic<uint64_t> totalQueries{0};

    constexpr int kWorkers = 12;
    std::vector<std::thread> threads;
    for (int t = 0; t < kWorkers; ++t) {
        threads.emplace_back([&, t]() {
            const uintptr_t fakePf = 0x10000000ULL + static_cast<uintptr_t>(t) * 0x400ULL;
            TradePfCache* slot = pool.FindOrBind(fakePf);
            if (!slot || pool.Find(fakePf) != slot) {
                errors.fetch_add(1, std::memory_order_relaxed);
                return;
            }

            // Simulate 25 destination searches in one CacheRoutesForCity batch over a 40x25 corridor.
            for (int dest = 0; dest < 25; ++dest) {
                slot->BeginSearch(42, true);
                for (int y = 0; y < 15; ++y) {
                    for (int x = 0; x < 20; ++x) {
                        const int16_t px = static_cast<int16_t>(x);
                        const int16_t py = static_cast<int16_t>(y);
                        const int16_t cx = static_cast<int16_t>(x + 1);
                        const int16_t cy = static_cast<int16_t>(y);

                        const GetCostKey ck{px, py, cx, cy, 2, 0};
                        const int32_t wantCost = 0x6400 + ((x * 7 + y * 13) & 3) * 0x1000;
                        int32_t gotCost = 0;
                        totalQueries.fetch_add(1, std::memory_order_relaxed);
                        if (slot->getCost.Find(slot->slotGen, ck, ck.Hash(), &gotCost)) {
                            totalHits.fetch_add(1, std::memory_order_relaxed);
                            if (gotCost != wantCost) {
                                errors.fetch_add(1, std::memory_order_relaxed);
                            }
                        } else {
                            slot->getCost.Insert(slot->slotGen, ck, ck.Hash(), wantCost);
                        }
                    }
                }
            }
        });
    }
    for (auto& th : threads) th.join();

    const double hitPct = 100.0 * static_cast<double>(totalHits.load()) /
                          static_cast<double>(totalQueries.load());
    CHECK(errors.load() == 0, "zero thread errors or mismatches across 12 workers");
    CHECK(hitPct > 95.0, "expected >95% hit rate across 25-destination trade batch");
    std::printf("TradePath batch sim (12 workers x 25 dests): hits=%llu/%llu (%.2f%% hit rate)\n",
                static_cast<unsigned long long>(totalHits.load()),
                static_cast<unsigned long long>(totalQueries.load()),
                hitPct);
}

// 5. Verify direct-indexed flat edge indexing (including X-seam wraparound & tunnel rejection).
static void TestFlatEdgeIndexAndTables() {
    const int32_t W = 60, H = 38, N = W * H;
    // All 8 adjacent offsets map to distinct indices in [pIdx*8 .. pIdx*8+7].
    uint8_t seen[8]{};
    const int32_t pIdx = 10 * W + 15;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            const int32_t idx = FastEdgeIndex(15, 10, static_cast<int16_t>(15 + dx),
                                              static_cast<int16_t>(10 + dy), W, N);
            if (dx == 0 && dy == 0) {
                CHECK(idx == -1, "self-edge rejected");
            } else {
                CHECK(idx >= pIdx * 8 && idx < pIdx * 8 + 8, "adjacent edge in parent range");
                const int slot = idx - pIdx * 8;
                CHECK(seen[slot] == 0, "distinct slot per direction");
                seen[slot] = 1;
            }
        }
    }
    // X-wraparound: (0, 5) -> (59, 5) has dx=-1; (59, 5) -> (0, 5) has dx=+1.
    CHECK(FastEdgeIndex(0, 5, 59, 5, W, N) >= 0, "left wraparound accepted");
    CHECK(FastEdgeIndex(59, 5, 0, 5, W, N) >= 0, "right wraparound accepted");
    CHECK(FastEdgeIndex(0, 5, 59, 5, W, N) != FastEdgeIndex(0, 5, 1, 5, W, N), "wraparound distinct from +1");
    // Mountain tunnel teleport (|dx| > 1) rejected -> falls back to MemoTable.
    CHECK(FastEdgeIndex(10, 10, 14, 10, W, N) == -1, "tunnel jump rejected");
    CHECK(FastEdgeIndex(10, 10, 10, 13, W, N) == -1, "vertical jump rejected");
}

int main() {
    TestMovesAlgebraExhaustive();
    TestBatchAndStandaloneScoping();
    TestKeyDiscrimination();
    TestPoolConcurrencyAndBatchSim();
    TestFlatEdgeIndexAndTables();

    if (g_failures != 0) {
        std::fprintf(stderr, "FAILED: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("PASS: test_trade_path_fast (all assertions passed)\n");
    return 0;
}
