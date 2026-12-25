#include "modules/gamecore/rules_table_fast/RulesTableCore.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace civ6perf::rules_table_fast;

// Reference vanilla UnitCombatAnalyzer::GetNext loop
static bool RefFindNext(const int32_t* arr, int32_t arrLen, int32_t fallback,
                        int32_t totalUnits, int32_t* ioCursor,
                        int32_t* outIdx, int32_t* outVal) {
    ++(*ioCursor);
    while (*ioCursor < totalUnits) {
        const int32_t idx = *ioCursor;
        const int32_t v = (idx >= 0 && idx < arrLen) ? arr[idx] : fallback;
        if (v != 0) {
            *outIdx = idx;
            *outVal = v;
            return true;
        }
        ++(*ioCursor);
    }
    return false;
}

int main() {
    // 1. ExcludedAdjSet lookup, deduplication, and reload invalidation
    {
        static ExcludedAdjSet<1024> set{};
        set.Reset();
        const char* ids[] = {
            "Russia_Tundra_Faith",
            "Mali_Desert_Food",
            "Russia_Tundra_Faith",  // duplicate
            "Vietnam_Woods_Science",
            nullptr
        };
        const int dummyA = 0, dummyB = 0;
        assert(set.Build(&dummyA, &dummyB, ids, 5));
        set.state.store(2, std::memory_order_release);
        assert(set.IsReadyFor(&dummyA, &dummyB));
        assert(set.count == 3);

        // Separate string buffer to verify strcmp fallback (not just pointer identity)
        char buf[64];
        std::strcpy(buf, "Mali_Desert_Food");
        assert(set.Contains(buf));
        assert(set.Contains("Russia_Tundra_Faith"));
        assert(set.Contains("Vietnam_Woods_Science"));
        assert(!set.Contains("Mountains_Science"));
        assert(!set.Contains(""));
        assert(!set.Contains(nullptr));

        // Reload with new backing range invalidates IsReadyFor
        const int dummyC = 0;
        assert(!set.IsReadyFor(&dummyA, &dummyC));
        const char* ids2[] = { "Only_One_Excluded" };
        assert(set.Build(&dummyA, &dummyC, ids2, 1));
        assert(set.count == 1);
        assert(set.Contains("Only_One_Excluded"));
        assert(!set.Contains("Mali_Desert_Food"));
    }

    // 2. Exhaustive differential test for FindNextNonZeroUnit vs reference vanilla loop
    {
        std::vector<int32_t> sparse(180, 0);
        sparse[0] = 2;
        sparse[17] = 5;
        sparse[179] = 1;

        for (int32_t total : {0, 1, 10, 180, 220}) {
            for (int32_t fallback : {0, 3}) {
                for (int32_t startCur : {-3, -1, 0, 16, 17, 178, 179, 250}) {
                    int32_t c1 = startCur, c2 = startCur;
                    for (int step = 0; step < 300; ++step) {
                        int32_t i1 = -99, v1 = -99, i2 = -99, v2 = -99;
                        bool r1 = FindNextNonZeroUnit(sparse.data(), static_cast<int32_t>(sparse.size()),
                                                      fallback, total, &c1, &i1, &v1);
                        bool r2 = RefFindNext(sparse.data(), static_cast<int32_t>(sparse.size()),
                                              fallback, total, &c2, &i2, &v2);
                        assert(r1 == r2);
                        assert(c1 == c2);
                        if (r1) {
                            assert(i1 == i2 && v1 == v2);
                        } else {
                            break;
                        }
                    }
                }
            }
        }
    }

    printf("test_rules_table_fast: PASS\n");
    return 0;
}
