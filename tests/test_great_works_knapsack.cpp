#include "modules/gamecore/great_works/GreatWorksKnapsackCore.h"

#include <cassert>
#include <cstdio>
#include <random>
#include <vector>

using namespace civ6perf::great_works;

// Reference DP storing full explicit vectors (mirrors vanilla 0x18041ed20 + 0x180420780 + 0x180422400).
struct RefCombo {
    int32_t id = -1;
    std::vector<int32_t> v0;
    std::vector<int32_t> v1;
    std::vector<int32_t> v2;
    std::vector<int32_t> v3;
    int32_t value = 0;
};

static bool RefContainsNeg1(const std::vector<int32_t>& v) {
    for (int32_t x : v) {
        if (x == -1) return true;
    }
    return false;
}

static bool RefCompatible(const RefCombo& a, const RefCombo& b) {
    if (a.v0.empty() || b.v0.empty()) return true;
    if (!RefContainsNeg1(a.v2) && !RefContainsNeg1(b.v2)) return true;
    if (!RefContainsNeg1(a.v3) && !RefContainsNeg1(b.v3)) return true;
    return a.v1[0] == b.v1[0];
}

static RefCombo RefAdd(const RefCombo& a, const RefCombo& b) {
    RefCombo r = a;
    if (!RefCompatible(a, b)) {
        return r;  // value stays a.value
    }
    r.id = -1;
    r.v0.insert(r.v0.end(), b.v0.begin(), b.v0.end());
    r.v1.insert(r.v1.end(), b.v1.begin(), b.v1.end());
    r.v2.insert(r.v2.end(), b.v2.begin(), b.v2.end());
    r.v3.insert(r.v3.end(), b.v3.begin(), b.v3.end());
    r.value = static_cast<int32_t>(static_cast<uint32_t>(r.value) + static_cast<uint32_t>(b.value));
    return r;
}

static std::vector<int32_t> RefSolve(const std::vector<RefCombo>& combos, uint32_t cap) {
    const size_t n = combos.size();
    std::vector<int32_t> sel(n, 0);
    if (n == 0 || cap == 0) return sel;

    struct Cell {
        RefCombo combo;
        int pickedItem = -1;
        int prevW = -1;
    };
    std::vector<std::vector<Cell>> dp(n + 1, std::vector<Cell>(cap + 1));

    for (size_t i = 0; i < n; ++i) {
        const uint32_t wt = static_cast<uint32_t>(combos[i].v0.size());
        for (uint32_t w = 0; w <= cap; ++w) {
            if (w >= wt) {
                RefCombo cand = RefAdd(dp[i][w - wt].combo, combos[i]);
                if (cand.value > dp[i][w].combo.value) {
                    dp[i + 1][w].combo = cand;
                    dp[i + 1][w].pickedItem = static_cast<int>(i);
                    dp[i + 1][w].prevW = static_cast<int>(w - wt);
                    continue;
                }
            }
            dp[i + 1][w].combo = dp[i][w].combo;
            dp[i + 1][w].pickedItem = -1;
            dp[i + 1][w].prevW = static_cast<int>(w);
        }
    }

    std::vector<int32_t> pickedIds;
    int curW = static_cast<int>(cap);
    for (int i = static_cast<int>(n); i > 0; --i) {
        const Cell& c = dp[i][curW];
        if (c.pickedItem >= 0) {
            pickedIds.push_back(combos[c.pickedItem].id);
        }
        curW = c.prevW;
    }

    for (size_t k = 0; k < pickedIds.size(); ++k) {
        for (size_t idx = 0; idx < n; ++idx) {
            if (combos[idx].id == pickedIds[k]) {
                sel[idx] = static_cast<int32_t>(k + 1);
                break;
            }
        }
    }
    return sel;
}

static KnapsackItem ToItem(const RefCombo& c) {
    KnapsackItem it{};
    it.id = c.id;
    it.weight = static_cast<uint32_t>(c.v0.size());
    it.value = c.value;
    it.firstV1 = c.v1.empty() ? 0 : c.v1[0];
    uint8_t f = 0;
    if (!c.v0.empty()) f |= kFlagNonEmpty;
    if (RefContainsNeg1(c.v2)) f |= kFlagHasNeg1V2;
    if (RefContainsNeg1(c.v3)) f |= kFlagHasNeg1V3;
    if (!c.v1.empty()) f |= kFlagHasV1;
    it.flags = f;
    return it;
}

static void TestEdgeCases() {
    // Empty / zero capacity
    int32_t picked[8] = {};
    KnapsackItem dummy{1, 1, 100, 2, kFlagNonEmpty | kFlagHasV1};
    assert(SolveGreatWorksKnapsack(&dummy, 0, 3, picked, 8) == 0);
    assert(SolveGreatWorksKnapsack(&dummy, 1, 0, picked, 8) == 0);

    // Duplicate IDs write to first matching slot (exact vanilla 0x1804217c0 behavior)
    KnapsackItem dupItems[3] = {
        {10, 1, 100, 1, kFlagNonEmpty | kFlagHasV1},
        {10, 1, 200, 1, kFlagNonEmpty | kFlagHasV1},
        {20, 2, 150, 1, kFlagNonEmpty | kFlagHasV1},
    };
    const uint32_t cnt = SolveGreatWorksKnapsack(dupItems, 3, 2, picked, 8);
    assert(cnt == 2);
    int32_t sel[3] = {};
    WriteKnapsackSelection(dupItems, 3, picked, cnt, sel, 3);
    assert(sel[0] == 2 && sel[1] == 0 && sel[2] == 0);
}

static void TestRandomizedEquivalence() {
    std::mt19937 rng(0xC0FFEE42u);
    for (int trial = 0; trial < 500; ++trial) {
        const uint32_t n = 1 + (rng() % 40);
        const uint32_t cap = rng() % 9;  // 0..8 slots

        std::vector<RefCombo> combos(n);
        std::vector<KnapsackItem> items(n);
        for (uint32_t i = 0; i < n; ++i) {
            RefCombo& c = combos[i];
            c.id = static_cast<int32_t>((rng() % 10 == 0 && i > 0) ? combos[i - 1].id : (1000 + i));
            const uint32_t wt = 1 + (rng() % 3);
            const int32_t objType = static_cast<int32_t>(rng() % 3);
            for (uint32_t j = 0; j < wt; ++j) {
                c.v0.push_back(static_cast<int32_t>(i * 10 + j));
                c.v1.push_back(objType);
                c.v2.push_back((rng() % 3 == 0) ? -1 : static_cast<int32_t>(rng() % 5));
                c.v3.push_back((rng() % 3 == 0) ? -1 : static_cast<int32_t>(rng() % 5));
            }
            // Include negative, zero, and positive values (shifted by 8 as in vanilla).
            c.value = static_cast<int32_t>(static_cast<int32_t>(rng() % 41) - 10) * 256;
            items[i] = ToItem(c);
        }

        const std::vector<int32_t> expected = RefSolve(combos, cap);

        int32_t picked[64] = {};
        const uint32_t pickedCnt = SolveGreatWorksKnapsack(items.data(), n, cap, picked, 64);
        std::vector<int32_t> actual(n, 0);
        WriteKnapsackSelection(items.data(), n, picked, pickedCnt, actual.data(), n);

        assert(actual == expected);
    }
}

int main() {
    TestEdgeCases();
    TestRandomizedEquivalence();
    std::printf("test_great_works_knapsack: ALL PASSED (500 randomized equivalence trials)\n");
    return 0;
}
