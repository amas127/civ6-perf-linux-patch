#pragma once

// ImprovementTableCore.h - Pre-indexed O(1) lookup tables for
// Improvement_ValidTerrains and Improvement_ValidFeatures in GameCore_XP2.
//
// Strictly behavior-preserving (AffectsSavedGames=0):
//   - Vanilla CanHaveImprovement (0x25b748..0x25baa0) and ValidFeature (0x25dbf0..0x25deec)
//     linearly scan all ~250 DB rows on EVERY plot/improvement query, recomputing
//     MakeHash(const char*) + linearly scanning Terrain/Feature/Improvement/Civic/Tech
//     definition vectors per row (~14% of total CPU time!).
//   - This header builds compact, order-preserving flat rule tables keyed by
//     (improvementId, terrainOrFeatureId) once per DB load (auto-invalidated whenever
//     the source definition vector pointers change).
//   - Zero heap allocations, zero locks on lookup, zero static destructors.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace civ6perf::improvement_table_fast {

namespace detail {

// Compile-time generated Slicing-by-8 IEEE 802.3 CRC-32 tables (polynomial 0xEDB88320).
// Stored in .rdata with zero runtime initialization and zero static destructors.
inline constexpr std::array<std::array<uint32_t, 256>, 8> BuildCrc32SlicingTables() noexcept {
    std::array<std::array<uint32_t, 256>, 8> t{};
    for (uint32_t i = 0u; i < 256u; ++i) {
        uint32_t c = i;
        for (int b = 0; b < 8; ++b) {
            c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
        }
        t[0][i] = c;
    }
    for (size_t k = 1u; k < 8u; ++k) {
        for (uint32_t i = 0u; i < 256u; ++i) {
            const uint32_t prev = t[k - 1u][i];
            t[k][i] = (prev >> 8) ^ t[0][prev & 0xFFu];
        }
    }
    return t;
}

inline constexpr auto kCrc32Table = BuildCrc32SlicingTables();

constexpr bool IsConstEval() noexcept {
#if defined(__cpp_lib_is_constant_evaluated)
    return std::is_constant_evaluated();
#elif defined(__has_builtin)
#  if __has_builtin(__builtin_is_constant_evaluated)
    return __builtin_is_constant_evaluated();
#  else
    return true;
#  endif
#elif defined(__GNUC__) && (__GNUC__ >= 9)
    return __builtin_is_constant_evaluated();
#else
    return true;
#endif
}

inline uint32_t CivCrc32RawRuntimeBytes(const uint8_t* p, size_t len) noexcept {
    uint32_t h = 0xFFFFFFFFu;
    const auto& t = kCrc32Table;
#if (defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)) || \
    defined(_WIN32) || defined(__x86_64__) || defined(_M_X64)
    while (len >= 8u) {
        uint32_t lo = 0u;
        uint32_t hi = 0u;
        std::memcpy(&lo, p, 4u);
        std::memcpy(&hi, p + 4u, 4u);
        h ^= lo;
        h = t[7][h & 0xFFu] ^
            t[6][(h >> 8) & 0xFFu] ^
            t[5][(h >> 16) & 0xFFu] ^
            t[4][(h >> 24) & 0xFFu] ^
            t[3][hi & 0xFFu] ^
            t[2][(hi >> 8) & 0xFFu] ^
            t[1][(hi >> 16) & 0xFFu] ^
            t[0][(hi >> 24) & 0xFFu];
        p += 8u;
        len -= 8u;
    }
    if (len >= 4u) {
        uint32_t lo = 0u;
        std::memcpy(&lo, p, 4u);
        h ^= lo;
        h = t[3][h & 0xFFu] ^
            t[2][(h >> 8) & 0xFFu] ^
            t[1][(h >> 16) & 0xFFu] ^
            t[0][(h >> 24) & 0xFFu];
        p += 4u;
        len -= 4u;
    }
#endif
    while (len > 0u) {
        h = (h >> 8) ^ t[0][(h ^ static_cast<uint32_t>(*p++)) & 0xFFu];
        --len;
    }
    return h;
}

}  // namespace detail

// Bit-exact match with GameCore::Utilities::MakeHash (raw CRC32, init 0xFFFFFFFF, no final XOR).
// Evaluates at compile time for constexpr inputs and uses Slicing-by-8 at runtime.
constexpr uint32_t CivCrc32Raw(const char* str) noexcept {
    if (!str) return 0u;
    if (detail::IsConstEval()) {
        uint32_t h = 0xFFFFFFFFu;
        for (size_t i = 0u; str[i] != '\0'; ++i) {
            const uint32_t b = static_cast<uint32_t>(static_cast<unsigned char>(str[i]));
            h = (h >> 8) ^ detail::kCrc32Table[0][(h ^ b) & 0xFFu];
        }
        return h;
    }
    const size_t len = std::strlen(str);
    return detail::CivCrc32RawRuntimeBytes(reinterpret_cast<const uint8_t*>(str), len);
}

static_assert(CivCrc32Raw("") == 0xFFFFFFFFu, "CivCrc32Raw empty vector mismatch");
static_assert(CivCrc32Raw("123456789") == 0x340BC6D9u, "CivCrc32Raw 123456789 vector mismatch");
static_assert(CivCrc32Raw("Hello") == 0x082E767Du, "CivCrc32Raw Hello vector mismatch");
static_assert(CivCrc32Raw(nullptr) == 0u, "CivCrc32Raw nullptr mismatch");

// Compact resolved rule for one Improvement_ValidTerrains or Improvement_ValidFeatures row.
// Preserves exact vanilla early-return-false semantics on missing prereq definitions or
// unresearched prereq civics/techs.
struct ValidRule {
    int32_t impId;
    int32_t targetId;        // terrainId or featureId
    int32_t prereqCivicId;   // >=0 if resolved, -1 if no civic string, -2 if unresolved/broken
    int32_t prereqTechId;    // >=0 if resolved, -1 if no tech string, -2 if unresolved/broken
    uint8_t hasCivicObj;     // row->prereqCivicObj (+0x50) != nullptr
    uint8_t hasTechObj;      // row->prereqTechObj  (+0x58) != nullptr
    uint8_t hasCivicStr;     // row->hasCivicStr (+0x28) != 0 && row->civicStr (+0x30) != nullptr
    uint8_t hasTechStr;      // row->hasTechStr  (+0x38) != 0 && row->techStr  (+0x40) != nullptr
};

// Result of evaluating a single rule's prerequisites (matches vanilla branches 1:1).
enum class RuleEval : uint8_t {
    Continue = 0,     // Rule did not satisfy; continue to next matching row
    Match = 1,        // Rule satisfied (caller should accept / run ValidAdjacentResource)
    AbortFalse = 2,   // Vanilla jumps immediately to return false!
};

template <typename FnHasCivic, typename FnHasTech>
inline RuleEval EvalRulePrereqs(const ValidRule& r, int32_t playerId, bool playerValid,
                                FnHasCivic&& hasCivic, FnHasTech&& hasTech) noexcept {
    bool civicOk = (r.hasCivicObj == 0);
    bool techOk  = (r.hasTechObj == 0);

    // Fast path: no prerequisites on this row (0x25b840 / 0x25dd5d)
    if (civicOk && techOk) {
        return RuleEval::Match;
    }

    // Vanilla checks playerId == -1 (0x25b894 / 0x25dd6b) -> continue loop!
    if (playerId == -1 || !playerValid) {
        return RuleEval::Continue;
    }

    // Civic check (0x25b8b4..0x25b94c / 0x25dd80..0x25de0d)
    if (r.hasCivicStr) {
        if (r.prereqCivicId < 0 || !r.hasCivicObj) {
            return RuleEval::AbortFalse;
        }
        if (!hasCivic(r.prereqCivicId)) {
            return RuleEval::AbortFalse;
        }
        civicOk = true;
    }

    if (civicOk && techOk) {
        return RuleEval::Match;
    }

    // Tech check (0x25b9a4..0x25ba3c / 0x25de18..0x25de97)
    if (r.hasTechStr) {
        if (r.prereqTechId < 0 || !r.hasTechObj) {
            return RuleEval::AbortFalse;
        }
        if (!hasTech(r.prereqTechId)) {
            return RuleEval::AbortFalse;
        }
        techOk = true;
    }

    return (civicOk && techOk) ? RuleEval::Match : RuleEval::Continue;
}

// Open-addressed hash index mapping (impId, targetId) -> contiguous slice of ValidRule
// in original database order.
template <size_t BucketCap = 4096, size_t MaxRules = 4096>
struct IndexedRuleTable {
    static_assert((BucketCap & (BucketCap - 1)) == 0, "BucketCap must be power of 2");
    static constexpr uint32_t kMask = static_cast<uint32_t>(BucketCap - 1);

    struct Bucket {
        int32_t impId;
        int32_t targetId;
        uint16_t start;
        uint16_t count;
        uint8_t used;
    };

    std::atomic<uint8_t> state;  // 0 = Empty, 1 = Building, 2 = Ready, 3 = Fallback (overflow)
    const void* srcBegin;
    const void* srcEnd;
    uint32_t ruleCount;
    Bucket buckets[BucketCap];
    ValidRule rules[MaxRules];

    static inline uint32_t HashPair(int32_t impId, int32_t targetId) noexcept {
        uint64_t k = (static_cast<uint64_t>(static_cast<uint32_t>(impId)) << 32) |
                     static_cast<uint32_t>(targetId);
        k ^= k >> 33;
        k *= 0xFF51AFD7ED558CCDULL;
        k ^= k >> 33;
        return static_cast<uint32_t>(k);
    }

    void Reset() noexcept {
        state.store(0, std::memory_order_relaxed);
        srcBegin = nullptr;
        srcEnd = nullptr;
        ruleCount = 0;
    }

    inline bool IsReadyFor(const void* b, const void* e) const noexcept {
        return state.load(std::memory_order_acquire) == 2 &&
               srcBegin == b && srcEnd == e;
    }

    inline bool IsFallbackFor(const void* b, const void* e) const noexcept {
        return state.load(std::memory_order_acquire) == 3 &&
               srcBegin == b && srcEnd == e;
    }

    inline void MarkFallback(const void* b, const void* e) noexcept {
        ruleCount = 0;
        srcBegin = b;
        srcEnd = e;
        state.store(3, std::memory_order_release);
    }

    inline const Bucket* Find(int32_t impId, int32_t targetId) const noexcept {
        uint32_t idx = HashPair(impId, targetId) & kMask;
        for (uint32_t p = 0; p < 32; ++p) {
            const Bucket& b = buckets[(idx + p) & kMask];
            if (!b.used) return nullptr;
            if (b.impId == impId && b.targetId == targetId) return &b;
        }
        return nullptr;
    }

    // Populates table from a flat array of ValidRule (preserving original order per pair).
    bool BuildFromRules(const void* b, const void* e,
                        const ValidRule* rawRules, size_t n) noexcept {
        if (n > MaxRules) return false;
        for (size_t i = 0; i < BucketCap; ++i) {
            buckets[i].used = 0;
            buckets[i].count = 0;
            buckets[i].start = 0;
        }

        // Pass 1: count rules per unique (impId, targetId)
        for (size_t i = 0; i < n; ++i) {
            const int32_t imp = rawRules[i].impId;
            const int32_t tgt = rawRules[i].targetId;
            uint32_t idx = HashPair(imp, tgt) & kMask;
            bool placed = false;
            for (uint32_t p = 0; p < 32; ++p) {
                Bucket& bk = buckets[(idx + p) & kMask];
                if (!bk.used) {
                    bk.used = 1;
                    bk.impId = imp;
                    bk.targetId = tgt;
                    bk.count = 1;
                    placed = true;
                    break;
                }
                if (bk.impId == imp && bk.targetId == tgt) {
                    ++bk.count;
                    placed = true;
                    break;
                }
            }
            if (!placed) return false;
        }

        // Pass 2: assign contiguous start offsets
        uint16_t cursor = 0;
        for (size_t i = 0; i < BucketCap; ++i) {
            if (buckets[i].used) {
                buckets[i].start = cursor;
                cursor = static_cast<uint16_t>(cursor + buckets[i].count);
                buckets[i].count = 0;  // reused as write cursor in Pass 3
            }
        }

        // Pass 3: scatter rules preserving exact original order within each pair
        for (size_t i = 0; i < n; ++i) {
            const int32_t imp = rawRules[i].impId;
            const int32_t tgt = rawRules[i].targetId;
            uint32_t idx = HashPair(imp, tgt) & kMask;
            for (uint32_t p = 0; p < 32; ++p) {
                Bucket& bk = buckets[(idx + p) & kMask];
                if (bk.used && bk.impId == imp && bk.targetId == tgt) {
                    rules[bk.start + bk.count] = rawRules[i];
                    ++bk.count;
                    break;
                }
            }
        }

        ruleCount = static_cast<uint32_t>(n);
        srcBegin = b;
        srcEnd = e;
        return true;
    }
};

}  // namespace civ6perf::improvement_table_fast
