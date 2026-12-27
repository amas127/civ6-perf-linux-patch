#include "modules/gamecore/improvement_table_fast/ImprovementTableCore.h"

#include <cassert>
#include <cstdio>
#include <vector>

using namespace civ6perf::improvement_table_fast;

int main() {
    // 1. CRC32 vector checks
    assert(CivCrc32Raw("") == 0xFFFFFFFFu);
    assert(CivCrc32Raw("123456789") == 0x340BC6D9u);
    assert(CivCrc32Raw("Hello") == 0x082E767Du);

    // 2. Build IndexedRuleTable with multiple rules per (impId, targetId) preserving order
    static IndexedRuleTable<4096, 4096> tbl{};
    tbl.Reset();

    std::vector<ValidRule> rules;
    // Pair (5, 2): rule 0 requires civic 10; rule 1 requires nothing (unreachable if player lacks civic 10!)
    rules.push_back(ValidRule{5, 2, 10, -1, 1, 0, 1, 0});
    rules.push_back(ValidRule{5, 2, -1, -1, 0, 0, 0, 0});
    // Pair (7, 3): no prereqs
    rules.push_back(ValidRule{7, 3, -1, -1, 0, 0, 0, 0});
    // Pair (8, 4): requires civic 3 AND tech 9
    rules.push_back(ValidRule{8, 4, 3, 9, 1, 1, 1, 1});

    const int dummyBegin = 0;
    const int dummyEnd = 0;
    assert(tbl.BuildFromRules(&dummyBegin, &dummyEnd, rules.data(), rules.size()));
    tbl.state.store(2, std::memory_order_release);
    assert(tbl.IsReadyFor(&dummyBegin, &dummyEnd));
    assert(!tbl.IsReadyFor(&dummyBegin, &dummyBegin));

    // Order preservation & vanilla early-abort-false parity
    const auto* bk52 = tbl.Find(5, 2);
    assert(bk52 != nullptr && bk52->count == 2);
    assert(tbl.rules[bk52->start].prereqCivicId == 10);
    assert(tbl.rules[bk52->start + 1].prereqCivicId == -1);

    // Player without civic 10 -> Rule 0 aborts false immediately!
    assert(EvalRulePrereqs(tbl.rules[bk52->start], 0, true,
                           [](int32_t) { return false; },
                           [](int32_t) { return false; }) == RuleEval::AbortFalse);

    // Player == -1 -> Rule 0 continues (does NOT abort), Rule 1 matches!
    assert(EvalRulePrereqs(tbl.rules[bk52->start], -1, false,
                           [](int32_t) { return false; },
                           [](int32_t) { return false; }) == RuleEval::Continue);
    assert(EvalRulePrereqs(tbl.rules[bk52->start + 1], -1, false,
                           [](int32_t) { return false; },
                           [](int32_t) { return false; }) == RuleEval::Match);

    // Both civic and tech required
    const auto* bk84 = tbl.Find(8, 4);
    assert(bk84 != nullptr && bk84->count == 1);
    assert(EvalRulePrereqs(tbl.rules[bk84->start], 1, true,
                           [](int32_t c) { return c == 3; },
                           [](int32_t t) { return t == 9; }) == RuleEval::Match);
    assert(EvalRulePrereqs(tbl.rules[bk84->start], 1, true,
                           [](int32_t c) { return c == 3; },
                           [](int32_t) { return false; }) == RuleEval::AbortFalse);

    // Missing pair
    assert(tbl.Find(99, 99) == nullptr);

    // 3. Overflow / mega-mod fallback state transitions & recovery on DB reload
    {
        IndexedRuleTable<32, 4> smallTbl{};
        smallTbl.Reset();
        std::vector<ValidRule> tooMany(5, ValidRule{1, 1, -1, -1, 0, 0, 0, 0});
        const int db1Begin = 0, db1End = 0;
        const int db2Begin = 0, db2End = 0;
        assert(!smallTbl.BuildFromRules(&db1Begin, &db1End, tooMany.data(), tooMany.size()));
        smallTbl.MarkFallback(&db1Begin, &db1End);
        assert(!smallTbl.IsReadyFor(&db1Begin, &db1End));
        assert(smallTbl.IsFallbackFor(&db1Begin, &db1End));
        assert(!smallTbl.IsFallbackFor(&db2Begin, &db2End));

        // Reload with smaller DB recovers cleanly
        std::vector<ValidRule> okRules = {ValidRule{2, 3, -1, -1, 0, 0, 0, 0}};
        assert(smallTbl.BuildFromRules(&db2Begin, &db2End, okRules.data(), okRules.size()));
        smallTbl.state.store(2, std::memory_order_release);
        assert(smallTbl.IsReadyFor(&db2Begin, &db2End));
        assert(!smallTbl.IsFallbackFor(&db2Begin, &db2End));
        assert(smallTbl.Find(2, 3) != nullptr);
    }

    printf("test_improvement_table_fast: PASS\n");
    return 0;
}
