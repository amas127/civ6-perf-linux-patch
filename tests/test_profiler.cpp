// Native unit tests for GameCore opt-in ProfilerAggregator & group filter.

#include "modules/gamecore/profiler/ProfilerStats.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <thread>
#include <vector>

using namespace civ6perf::profiler;

static void TestGroupMatcher() {
    assert(MatchesGroup("all", "turn"));
    assert(MatchesGroup("ALL", "aijob"));
    assert(MatchesGroup("*", "lua"));
    assert(MatchesGroup("turn, ai , effects", "ai"));
    assert(MatchesGroup("turn, ai , effects", "AI"));
    assert(MatchesGroup("turn, ai , effects", "effects"));
    assert(!MatchesGroup("turn, ai , effects", "aijob"));
    assert(!MatchesGroup("turn, ai , effects", "path"));
    assert(!MatchesGroup("", "turn"));
    assert(!MatchesGroup(nullptr, "turn"));
    assert(!MatchesGroup("ai", nullptr));
}

static void TestRankingAndTurnReset() {
    ProfilerAggregator<8> agg;
    agg.ResetAll();

    agg.Record(0, 100);
    agg.Record(0, 200);
    agg.Record(2, 500);
    agg.Record(5, 50);
    agg.Record(5, 700);  // total 750, max 700

    HotspotEntry top[8];
    const size_t n1 = agg.SnapshotTurnTop(8, 0.001, top, 2);
    assert(n1 == 2);
    assert(top[0].index == 5 && top[0].calls == 2 && top[0].ticks == 750);
    assert(top[1].index == 2 && top[1].calls == 1 && top[1].ticks == 500);

    // Turn counters were reset; a second turn snapshot with no new work returns 0.
    const size_t nEmpty = agg.SnapshotTurnTop(8, 0.001, top, 8);
    assert(nEmpty == 0);

    // Record Turn 2 activity on probe 0 only.
    agg.Record(0, 900);
    const size_t n2 = agg.SnapshotTurnTop(8, 0.001, top, 8);
    assert(n2 == 1);
    assert(top[0].index == 0 && top[0].calls == 1 && top[0].ticks == 900);

    // Cumulative totals must retain both turns and maxTicks.
    const size_t nTot = agg.SnapshotTotalTop(8, 0.001, top, 8);
    assert(nTot == 3);
    assert(top[0].index == 0 && top[0].calls == 3 && top[0].ticks == 1200 && top[0].maxTicks == 900);
    assert(top[1].index == 5 && top[1].calls == 2 && top[1].ticks == 750 && top[1].maxTicks == 700);
    assert(top[2].index == 2 && top[2].calls == 1 && top[2].ticks == 500 && top[2].maxTicks == 500);
    assert(std::fabs(top[0].ms - 1.2) < 1e-9);
}

static void TestMultithreadedRecording() {
    ProfilerAggregator<4> agg;
    agg.ResetAll();

    constexpr int kThreads = 4;
    constexpr int kIters = 10000;
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            for (int i = 1; i <= kIters; ++i) {
                agg.Record(static_cast<size_t>(t & 1), static_cast<uint64_t>(i));
            }
        });
    }
    for (auto& th : threads) th.join();

    HotspotEntry top[4];
    const size_t n = agg.SnapshotTotalTop(4, 1.0, top, 4);
    assert(n == 2);
    const uint64_t expectedPerProbe = 2ull * static_cast<uint64_t>(kIters) * (kIters + 1) / 2;
    assert(top[0].calls == 2 * kIters);
    assert(top[0].ticks == expectedPerProbe);
    assert(top[0].maxTicks == kIters);
    assert(top[1].calls == 2 * kIters);
    assert(top[1].ticks == expectedPerProbe);
}

int main() {
    TestGroupMatcher();
    TestRankingAndTurnReset();
    TestMultithreadedRecording();
    std::printf("test_profiler: ALL PASS\n");
    return 0;
}
