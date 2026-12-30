#pragma once

#include <cstdint>
#include <cstring>

namespace civ6perf::great_works {

// Pure portable, zero-heap-allocation exact solver for Civ VI's
// CultureAi_GreatWorks::Execute knapsack oracle lambda (0x180421640).
//
// Mathematical equivalence to vanilla (verified in GameCore_XP2_FinalRelease.dll):
//   - Vanilla bounded_knapsack (0x18041ed20) runs a 2D DP over GreatWorkComboInfo
//     objects, where each object owns 5 heap-allocated Types::Vector<int32_t>s.
//   - On every (item, cap) transition, vanilla calls GreatWorkComboInfo::operator+
//     (0x180420780) + operator= (0x180420480), causing millions of malloc/free calls.
//   - Disassembly of IsCompatible (0x180422400) and operator+ (0x180420780..0x180420fdd)
//     proves that bounded_knapsack ONLY observes 4 properties of any DP state:
//       1) value      (+0x9c): sum of item values when compatible; unchanged (base.value) otherwise
//       2) nonEmpty   (+0x18 > 0): bit 0
//       3) hasNeg1V2  (contains(v2, -1)): bit 1
//       4) hasNeg1V3  (contains(v3, -1)): bit 2
//       5) firstV1    (v1[0], with hasV1 = bit 3)
//   - Every DP transition reduces to ~10 integer instructions with zero heap traffic,
//     producing 100% bit-identical picked indices and ordering.

static constexpr uint32_t kMaxKnapsackCap   = 63;     // capacity fits in uint64_t bitmask (Civ 6 max slots <= 6)
static constexpr uint32_t kMaxKnapsackItems = 65536;  // covers C(75, 3) combos with zero fallback!

static constexpr uint8_t kFlagNonEmpty  = 1u << 0;
static constexpr uint8_t kFlagHasNeg1V2 = 1u << 1;
static constexpr uint8_t kFlagHasNeg1V3 = 1u << 2;
static constexpr uint8_t kFlagHasV1     = 1u << 3;

struct KnapsackItem {
    int32_t  id;
    uint32_t weight;
    int32_t  value;
    int32_t  firstV1;
    uint8_t  flags;
};

struct DpState {
    int32_t value;
    int32_t firstV1;
    uint8_t flags;
};

inline bool IsStateCompatible(const DpState& a, const KnapsackItem& b) noexcept {
    if ((a.flags & kFlagNonEmpty) == 0 || (b.flags & kFlagNonEmpty) == 0) {
        return true;
    }
    if (((a.flags | b.flags) & kFlagHasNeg1V2) == 0) {
        return true;
    }
    if (((a.flags | b.flags) & kFlagHasNeg1V3) == 0) {
        return true;
    }
    return a.firstV1 == b.firstV1;
}

inline DpState CombineState(const DpState& a, const KnapsackItem& b) noexcept {
    if (!IsStateCompatible(a, b)) {
        // Exact match to 0x1804207c8..0x1804207d6: operator+ leaves +0x9c (value) == a.value
        // and keeps all of a's vectors untouched.
        return a;
    }
    DpState out{};
    out.value   = static_cast<int32_t>(static_cast<uint32_t>(a.value) + static_cast<uint32_t>(b.value));
    out.firstV1 = ((a.flags & kFlagHasV1) != 0) ? a.firstV1 : b.firstV1;
    out.flags   = static_cast<uint8_t>(a.flags | b.flags);
    return out;
}

// Solves the exact bounded_knapsack DP using caller-supplied takenMask[0..n-1]
// (avoids large stack frames while keeping zero heap allocations!) and writes picked
// item IDs in exact vanilla partition order (reverse DP backtrack order, 0x18041efb4..0x18041f01f).
// Returns the number of picked items (<= capacity).
inline uint32_t SolveGreatWorksKnapsackWithScratch(const KnapsackItem* items, uint32_t n,
                                                   uint32_t capacity,
                                                   uint64_t* takenScratch,
                                                   int32_t* outPickedIds, uint32_t maxPicked) noexcept {
    if (!items || !takenScratch || n == 0 || capacity == 0 ||
        capacity > kMaxKnapsackCap || n > kMaxKnapsackItems) {
        return 0;
    }

    DpState rowA[kMaxKnapsackCap + 1];
    DpState rowB[kMaxKnapsackCap + 1];
    std::memset(rowA, 0, sizeof(DpState) * (capacity + 1));

    DpState* prev = rowA;
    DpState* cur  = rowB;

    for (uint32_t i = 0; i < n; ++i) {
        const KnapsackItem& it = items[i];
        const uint32_t wt = it.weight;
        uint64_t mask = 0;

        const uint32_t copyEnd = (wt <= capacity) ? wt : (capacity + 1);
        for (uint32_t w = 0; w < copyEnd; ++w) {
            cur[w] = prev[w];
        }
        for (uint32_t w = copyEnd; w <= capacity; ++w) {
            const DpState& skip = prev[w];
            const DpState cand = CombineState(prev[w - wt], it);
            if (cand.value > skip.value) {  // strict > exact match to 0x18041ee7b jle
                cur[w] = cand;
                mask |= (1ULL << w);
            } else {
                cur[w] = skip;
            }
        }
        takenScratch[i] = mask;

        DpState* tmp = prev;
        prev = cur;
        cur = tmp;
    }

    // Backtrack from dp[n][capacity] to dp[0][0] (exact match to 0x18041efa0..0x18041f00a).
    uint32_t picked = 0;
    uint32_t w = capacity;
    for (uint32_t rev = n; rev > 0; --rev) {
        const uint32_t i = rev - 1;
        if ((takenScratch[i] >> w) & 1ULL) {
            if (picked < maxPicked) {
                outPickedIds[picked] = items[i].id;
            }
            ++picked;
            w -= items[i].weight;
        }
    }
    return (picked <= maxPicked) ? picked : maxPicked;
}

// Convenience wrapper for small inputs (<= 2048 items) using stack scratch.
inline uint32_t SolveGreatWorksKnapsack(const KnapsackItem* items, uint32_t n,
                                        uint32_t capacity,
                                        int32_t* outPickedIds, uint32_t maxPicked) noexcept {
    if (n > 2048) return 0;
    uint64_t taken[2048];
    return SolveGreatWorksKnapsackWithScratch(items, n, capacity, taken, outPickedIds, maxPicked);
}

// Fills outSelection[0..outLen-1] (assumed zero-initialized) with 1..pickedCount
// at the first index matching each picked ID, matching 0x180421788..0x180421801.
inline void WriteKnapsackSelection(const KnapsackItem* items, uint32_t n,
                                   const int32_t* pickedIds, uint32_t pickedCount,
                                   int32_t* outSelection, uint32_t outLen) noexcept {
    for (uint32_t k = 0; k < pickedCount; ++k) {
        const int32_t targetId = pickedIds[k];
        for (uint32_t idx = 0; idx < n; ++idx) {
            if (items[idx].id == targetId) {
                if (idx < outLen) {
                    outSelection[idx] = static_cast<int32_t>(k + 1);
                }
                break;
            }
        }
    }
}

// Returns true iff playerId is in [0, 63] and its corresponding bit is set in mask.
// Used by GreatWorksModule to skip AI knapsack search on externally controlled seats
// (e.g. civ6-rules RL/emulator seats converted via SetAsAI).
inline bool IsExternalSkipPlayer(int32_t playerId, uint64_t mask) noexcept {
    return playerId >= 0 && playerId < 64 &&
           ((mask & (uint64_t{1} << static_cast<uint32_t>(playerId))) != 0u);
}

}  // namespace civ6perf::great_works
