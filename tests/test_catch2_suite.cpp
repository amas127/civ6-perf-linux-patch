// Catch2 v3 test & microbenchmark suite for civ6-perf-linux-patch.
// Run unit tests:   ./civ6perf_catch2_tests "~[bench]"
// Run benchmarks:   ./civ6perf_catch2_tests "[bench]"

#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/catch_test_macros.hpp>

#include "core/TargetVerify.h"
#include "modules/gamecore/GameCoreTargets.h"
#include "modules/gamecore/city_eval_cache/CityEvalCacheCore.h"
#include "modules/gamecore/core_lookup_fast/CoreLookupCore.h"
#include "modules/gamecore/great_works/GreatWorksKnapsackCore.h"
#include "modules/gamecore/improvement_table_fast/ImprovementTableCore.h"
#include "modules/gamecore/plot_scan/CityPlotIndex.h"
#include "modules/gamecore/profiler/ProfilerTargets.h"
#include "modules/gamecore/world_congress_fix/WorldCongressFixCore.h"

#include <array>
#include <cstddef>
#include <cstring>
#include <limits>
#include <set>
#include <string>
#include <string_view>
#include <vector>

TEST_CASE("ProfilerTargets probe labels match GameCore.symdb.json", "[profiler]") {
    using namespace civ6perf::profiler;
    REQUIRE(kProbeCount == 44u);

    auto findByRva = [](uint32_t rva) -> const ProbeDef* {
        for (size_t i = 0; i < kProbeCount; ++i) {
            if (kProbes[i].rva == rva) return &kProbes[i];
        }
        return nullptr;
    };

    struct ExpectedLabel {
        uint32_t rva;
        const char* name;
    };
    constexpr ExpectedLabel kExpected[] = {
        {0x42dc20u, "AI::Diplomatic::DoTurnActivate"},
        {0x4ec7b0u, "AI::Religious::DoTurnActivate"},
        {0x4ec160u, "AI::Religious::DoTurn"},
        {0x51ca00u, "AI::Planning::Manager::DoTurnActivate"},
        {0x4f8200u, "AI::Research::DoTurnActivate"},
        {0x5443a0u, "AI::BehaviorTree::Update"},
        {0x413b50u, "AI::CultureAi::DoTurnActivate"},
        {0x45cb70u, "AI::Espionage::DoTurnActivate"},
        {0x457100u, "AI::Economic::DoTurnActivate"},
        {0x4a7ac0u, "AI::Governors::DoTurnActivate"},
        {0x400b60u, "Message::OffTurnProcessing::Dispatch"},
        {0x44d3a0u, "AI::DiplomaticState::UpdateState"},
        {0x42b1c0u, "AI::Diplomatic::AnalyzeDiplomaticPartners"},
        {0x42ace0u, "AI::Diplomatic::AdjustAllianceCosts"},
    };

    for (const auto& e : kExpected) {
        const ProbeDef* p = findByRva(e.rva);
        REQUIRE(p != nullptr);
        CHECK(std::string_view(p->name) == std::string_view(e.name));
    }
}

TEST_CASE("CityEvalCache DistProdCostKey distinguishes all 4 GetDistrictProductionCost args", "[city_eval_cache]") {
    using namespace civ6perf::city_eval_cache;
    static JobCache cache{};
    cache.gen = 0;
    cache.BeginJob();

    const uintptr_t bq = 0x200000ULL;
    const DistProdCostKey kNoFeatNoRes{bq, 3, -1, -1};
    const DistProdCostKey kWithRes{bq, 3, -1, 7};
    const DistProdCostKey kWithFeat{bq, 3, 2, -1};
    const DistProdCostKey kWithBoth{bq, 3, 2, 7};

    cache.distProdCost.Insert(cache.gen, kNoFeatNoRes, kNoFeatNoRes.Hash(), 54);
    cache.distProdCost.Insert(cache.gen, kWithRes, kWithRes.Hash(), 72);
    cache.distProdCost.Insert(cache.gen, kWithFeat, kWithFeat.Hash(), 63);
    cache.distProdCost.Insert(cache.gen, kWithBoth, kWithBoth.Hash(), 81);

    int32_t val = 0;
    REQUIRE(cache.distProdCost.Find(cache.gen, kNoFeatNoRes, kNoFeatNoRes.Hash(), &val));
    CHECK(val == 54);
    REQUIRE(cache.distProdCost.Find(cache.gen, kWithRes, kWithRes.Hash(), &val));
    CHECK(val == 72);
    REQUIRE(cache.distProdCost.Find(cache.gen, kWithFeat, kWithFeat.Hash(), &val));
    CHECK(val == 63);
    REQUIRE(cache.distProdCost.Find(cache.gen, kWithBoth, kWithBoth.Hash(), &val));
    CHECK(val == 81);
}

TEST_CASE("WorldCongressFix PrepareCalcWinningPlayer guards 0x3C5CAE without mutating healthy resolutions", "[world_congress_fix]") {
    using namespace civ6perf::world_congress_fix;

    alignas(16) uint8_t res[0x220]{};
    alignas(16) uint8_t tgt[kOffGovTargets + kMaxPlayers * kGovTargetStride]{};
    int32_t dummyData[2] = {10, 20};
    int32_t idx[kMaxPlayers];
    for (size_t i = 0; i < kMaxPlayers; ++i) idx[i] = -1;

    auto setPoss = [&](size_t p, void* data, uint32_t cnt) {
        *reinterpret_cast<void**>(tgt + kOffGovTargets + p * kGovTargetStride) = data;
        *reinterpret_cast<uint32_t*>(tgt + kOffGovTargets + p * kGovTargetStride + kOffVecSize) = cnt;
    };

    auto* choices = reinterpret_cast<int32_t*>(res + kOffResChoices);
    auto* votes = reinterpret_cast<int32_t*>(res + kOffResVotes);
    auto* winPlayer = reinterpret_cast<int32_t*>(res + kOffResWinPlayer);

    SECTION("Healthy resolution leaves all slots untouched") {
        setPoss(0, dummyData, 2);
        setPoss(1, dummyData, 2);
        choices[0] = 1;
        votes[0] = 2;
        idx[0] = 0;
        *winPlayer = 42;

        CalcWinPrepStats st{};
        REQUIRE_FALSE(PrepareCalcWinningPlayer(res, tgt, 4, idx, 0b11ULL, &st));
        CHECK(st.sanitizedVotes == 0u);
        CHECK(st.emptyTargetSuppressed == 0u);
        CHECK(votes[1] == 0);
        CHECK(votes[15] == 0);
        CHECK(*winPlayer == 42);
    }

    SECTION("Empty m_aPossibleTargets on alive major is suppressed before 0x3C5CAE") {
        setPoss(0, dummyData, 2);
        choices[0] = 1;
        votes[0] = 1;
        idx[0] = 0;

        CalcWinPrepStats st{};
        REQUIRE_FALSE(PrepareCalcWinningPlayer(res, tgt, 4, idx, 0b11ULL, &st));
        CHECK(st.emptyTargetSuppressed == 1u);
        CHECK(votes[1] == 1);
        CHECK(choices[1] == 0);
    }

    SECTION("Zero target count aborts with winningPlayer = -1") {
        setPoss(0, dummyData, 2);
        *winPlayer = 3;
        REQUIRE(PrepareCalcWinningPlayer(res, tgt, 0, idx, 0b1ULL));
        CHECK(*winPlayer == -1);
    }
}

TEST_CASE("GameCoreTargets includes verified CoastalLowland siblings and HasCivic sites", "[targets]") {
    using namespace civ6perf::gamecore;

    constexpr size_t kNumPrologues = sizeof(kPrologues) / sizeof(kPrologues[0]);
    constexpr size_t kNumSites = sizeof(kSites) / sizeof(kSites[0]);
    constexpr size_t kNumRels = sizeof(kRels) / sizeof(kRels[0]);
    CHECK(kNumPrologues == 125u);
    CHECK(kNumSites == 39u);
    CHECK(kNumRels == 52u);
    CHECK(kNumPrologues + kNumSites + kNumRels == 216u);
    CHECK(kPrologues[kP_ST_DirtySetClear].rva == 0x180e70u);
    CHECK(kPrologues[kP_ST_DirtySetErase].rva == 0x98bf40u);

    CHECK(kPrologues[kP_CL_GetCoastalLowLand].rva == 0x738e70u);
    CHECK(kPrologues[kP_CL_GetCoastalLowLand].len == 33u);
    CHECK(kPrologues[kP_CL_GetCoastalLowlandType].rva == 0x738ea0u);
    CHECK(kPrologues[kP_CL_GetCoastalLowlandType].len == 37u);
    CHECK(kPrologues[kP_CL_IsFlooded].rva == 0x7392e0u);
    CHECK(kPrologues[kP_CL_IsProtected].rva == 0x7393d0u);
    CHECK(kPrologues[kP_CL_IsProtected].len == 38u);
    CHECK(kPrologues[kP_CL_IsSubmerged].rva == 0x739400u);
    CHECK(kPrologues[kP_CL_IsSubmerged].len == 38u);
    CHECK(kPrologues[kP_IT_HasCivic].rva == 0x281950u);

    bool foundCountSite = false;
    bool foundArrSite = false;
    for (const SiteDef& s : kSites) {
        if (std::string_view(s.id) == "CL_HasCivicCount") {
            foundCountSite = (s.rva == 0x28195fu && s.len == 13u);
        } else if (std::string_view(s.id) == "CL_HasCivicArr") {
            foundArrSite = (s.rva == 0x281986u && s.len == 10u);
        }
    }
    CHECK(foundCountSite);
    CHECK(foundArrSite);
}

TEST_CASE("CoastalLowlandIndex shares one O(1) index across all 5 CoastalLowlandDataModel getters", "[core_lookup_fast]") {
    using namespace civ6perf::core_lookup_fast;

    struct CoastalLowlandEntry {
        int32_t type;
        int32_t plotIdx;
        uint8_t mid[0x12];
        uint8_t flooded;
        uint8_t submerged;
        uint8_t protectedFlag;
        uint8_t pad[3];
    };
    static_assert(sizeof(CoastalLowlandEntry) == 0x20);
    static_assert(offsetof(CoastalLowlandEntry, type) == 0x00);
    static_assert(offsetof(CoastalLowlandEntry, plotIdx) == 0x04);
    static_assert(offsetof(CoastalLowlandEntry, flooded) == 0x1a);
    static_assert(offsetof(CoastalLowlandEntry, submerged) == 0x1b);
    static_assert(offsetof(CoastalLowlandEntry, protectedFlag) == 0x1c);

    static CoastalLowlandIndex<32768> idx{};
    idx.Reset();

    std::vector<CoastalLowlandEntry> lowlands(400);
    std::memset(lowlands.data(), 0, lowlands.size() * sizeof(CoastalLowlandEntry));
    for (size_t i = 0; i < lowlands.size(); ++i) {
        lowlands[i].type = static_cast<int32_t>(i % 3);
        lowlands[i].plotIdx = static_cast<int32_t>(i * 17 + 11);
        lowlands[i].flooded = static_cast<uint8_t>((i % 3) == 0);
        lowlands[i].submerged = static_cast<uint8_t>((i % 5) == 0);
        lowlands[i].protectedFlag = static_cast<uint8_t>((i % 2) == 0);
    }
    // Duplicate plotIdx appended at end: vanilla first-match-wins must be preserved.
    CoastalLowlandEntry dup{};
    dup.type = 99;
    dup.plotIdx = lowlands[7].plotIdx;
    dup.flooded = 1;
    dup.submerged = 1;
    dup.protectedFlag = 1;
    lowlands.push_back(dup);

    const uint8_t* begin = reinterpret_cast<const uint8_t*>(lowlands.data());
    const uint8_t* end = reinterpret_cast<const uint8_t*>(lowlands.data() + lowlands.size());
    const void* self = reinterpret_cast<const void*>(0x200000);

    SECTION("All 5 accessors match vanilla linear scan across present, absent, and duplicate plots") {
        for (int32_t p = 0; p < 7000; p += 3) {
            const CoastalLowlandEntry* van = nullptr;
            for (const auto& e : lowlands) {
                if (e.plotIdx == p) {
                    van = &e;
                    break;
                }
            }
            const uint8_t* gotEntry = nullptr;
            int32_t gotType = -99;
            uint8_t gotFlood = 99, gotSubm = 99, gotProt = 99;
            REQUIRE(idx.LookupEntry(self, begin, end, p, &gotEntry));
            REQUIRE(idx.LookupType(self, begin, end, p, &gotType));
            REQUIRE(idx.Lookup(self, begin, end, p, &gotFlood));
            REQUIRE(idx.LookupSubmerged(self, begin, end, p, &gotSubm));
            REQUIRE(idx.LookupProtected(self, begin, end, p, &gotProt));

            CHECK(gotEntry == reinterpret_cast<const uint8_t*>(van));
            CHECK(gotType == (van ? van->type : -1));
            CHECK(gotFlood == (van ? van->flooded : 0u));
            CHECK(gotSubm == (van ? van->submerged : 0u));
            CHECK(gotProt == (van ? van->protectedFlag : 0u));
        }
    }

    SECTION("Live in-place field mutations reflect immediately without index rebuild") {
        int32_t t = -1;
        uint8_t f = 0, s = 0, pr = 0;
        REQUIRE(idx.LookupType(self, begin, end, lowlands[10].plotIdx, &t));
        lowlands[10].type = 2;
        lowlands[10].flooded = 1;
        lowlands[10].submerged = 1;
        lowlands[10].protectedFlag = 1;
        REQUIRE(idx.LookupType(self, begin, end, lowlands[10].plotIdx, &t));
        REQUIRE(idx.Lookup(self, begin, end, lowlands[10].plotIdx, &f));
        REQUIRE(idx.LookupSubmerged(self, begin, end, lowlands[10].plotIdx, &s));
        REQUIRE(idx.LookupProtected(self, begin, end, lowlands[10].plotIdx, &pr));
        CHECK(t == 2);
        CHECK(f == 1);
        CHECK(s == 1);
        CHECK(pr == 1);
    }

    SECTION("Overflow entry triggers clean fallback without stale reads") {
        std::vector<CoastalLowlandEntry> bad = lowlands;
        bad[0].plotIdx = 50000;  // >= MaxPlots
        const uint8_t* bb = reinterpret_cast<const uint8_t*>(bad.data());
        const uint8_t* be = reinterpret_cast<const uint8_t*>(bad.data() + bad.size());
        const uint8_t* entry = nullptr;
        int32_t type = -1;
        uint8_t b = 0;
        CHECK_FALSE(idx.LookupEntry(self, bb, be, bad[1].plotIdx, &entry));
        CHECK_FALSE(idx.LookupType(self, bb, be, bad[1].plotIdx, &type));
        CHECK_FALSE(idx.LookupProtected(self, bb, be, bad[1].plotIdx, &b));
        CHECK_FALSE(idx.LookupSubmerged(self, bb, be, bad[1].plotIdx, &b));
    }
}

TEST_CASE("PlayerBoolFlagFastFalse matches HasTech (+0x138/+0x148) and HasCivic (+0x358/+0x368) contracts", "[core_lookup_fast]") {
    using namespace civ6perf::core_lookup_fast;

    alignas(16) uint8_t playerTechs[0x160]{};
    alignas(16) uint8_t playerCulture[0x380]{};
    uint8_t techFlags[80]{};
    uint8_t civicFlags[60]{};
    techFlags[3] = 1;
    techFlags[79] = 1;
    civicFlags[0] = 1;
    civicFlags[27] = 1;

    *reinterpret_cast<const uint8_t**>(playerTechs + 0x138) = techFlags;
    *reinterpret_cast<uint32_t*>(playerTechs + 0x148) = 80u;

    *reinterpret_cast<const uint8_t**>(playerCulture + 0x358) = civicFlags;
    *reinterpret_cast<uint32_t*>(playerCulture + 0x368) = 60u;

    SECTION("HasTech fast-false short-circuit") {
        CHECK(CheckPlayerBoolFastFalse(playerTechs, -1, 0x138, 0x148) == FastBoolResult::KnownFalse);
        CHECK(CheckPlayerBoolFastFalse(playerTechs, 80, 0x138, 0x148) == FastBoolResult::KnownFalse);
        CHECK(CheckPlayerBoolFastFalse(playerTechs, 0, 0x138, 0x148) == FastBoolResult::KnownFalse);
        CHECK(CheckPlayerBoolFastFalse(playerTechs, 3, 0x138, 0x148) == FastBoolResult::CallVanilla);
        CHECK(CheckPlayerBoolFastFalse(playerTechs, 79, 0x138, 0x148) == FastBoolResult::CallVanilla);
    }

    SECTION("HasCivic fast-false short-circuit with Types::GetIndex_8 direct-index guard") {
        CHECK(CheckPlayerBoolFastFalse(nullptr, 1, 0x358, 0x368, 0x800u) == FastBoolResult::CallVanilla);
        CHECK(CheckPlayerBoolFastFalse(playerCulture, -1, 0x358, 0x368, 0x800u) == FastBoolResult::KnownFalse);
        CHECK(CheckPlayerBoolFastFalse(playerCulture, -42, 0x358, 0x368, 0x800u) == FastBoolResult::KnownFalse);
        CHECK(CheckPlayerBoolFastFalse(playerCulture, 60, 0x358, 0x368, 0x800u) == FastBoolResult::KnownFalse);
        CHECK(CheckPlayerBoolFastFalse(playerCulture, 1, 0x358, 0x368, 0x800u) == FastBoolResult::KnownFalse);
        CHECK(CheckPlayerBoolFastFalse(playerCulture, 0, 0x358, 0x368, 0x800u) == FastBoolResult::CallVanilla);
        CHECK(CheckPlayerBoolFastFalse(playerCulture, 27, 0x358, 0x368, 0x800u) == FastBoolResult::CallVanilla);

        // If count exceeds Types::GetIndex_8 direct-index bound (0x800), defer to vanilla.
        *reinterpret_cast<uint32_t*>(playerCulture + 0x368) = 0x801u;
        CHECK(CheckPlayerBoolFastFalse(playerCulture, 1, 0x358, 0x368, 0x800u) == FastBoolResult::CallVanilla);

        // Null array pointer must defer to vanilla.
        *reinterpret_cast<uint32_t*>(playerCulture + 0x368) = 60u;
        *reinterpret_cast<const uint8_t**>(playerCulture + 0x358) = nullptr;
        CHECK(CheckPlayerBoolFastFalse(playerCulture, 1, 0x358, 0x368, 0x800u) == FastBoolResult::CallVanilla);
    }
}

namespace {

uint32_t ReferenceCrc32RawBitByBit(const char* str) noexcept {
    if (!str) return 0u;
    uint32_t h = 0xFFFFFFFFu;
    for (const char* p = str; *p; ++p) {
        h ^= static_cast<uint8_t>(*p);
        for (int i = 0; i < 8; ++i) {
            h = (h & 1u) ? ((h >> 1) ^ 0xEDB88320u) : (h >> 1);
        }
    }
    return h;
}

}  // namespace

TEST_CASE("CivCrc32Raw Slicing-by-8 is bit-exact with GameCore::Utilities::MakeHash across all lengths", "[improvement_table_fast]") {
    using namespace civ6perf::improvement_table_fast;

    // Known Civ6 MakeHash vectors (verified against GameCore_XP2 & SQLite Types.Hash).
    CHECK(CivCrc32Raw(nullptr) == 0u);
    CHECK(CivCrc32Raw("") == 0xFFFFFFFFu);
    CHECK(CivCrc32Raw("123456789") == 0x340BC6D9u);
    CHECK(CivCrc32Raw("Hello") == 0x082E767Du);
    CHECK(CivCrc32Raw("GREATWORKOBJECT_ARTIFACT") == 0xC90F3F41u);
    CHECK(CivCrc32Raw("GREATWORKOBJECT_HERO") == 0x579BEF89u);
    CHECK(CivCrc32Raw("PARAM_INSERT_MODE") == 0xAC2FDC09u);
    CHECK(CivCrc32Raw("VALUE_APPEND") == 0x1609071Au);

    // Constexpr compile-time evaluation must match runtime Slicing-by-8 bit-for-bit.
    constexpr uint32_t kCtArtifact = CivCrc32Raw("GREATWORKOBJECT_ARTIFACT");
    std::string rtArtifact = "GREATWORKOBJECT_ARTIFACT";
    CHECK(kCtArtifact == CivCrc32Raw(rtArtifact.c_str()));

    // Differential test over lengths 0..64 (covering every 8-byte/4-byte/1-byte tail boundary).
    std::string s;
    for (size_t len = 0; len <= 64; ++len) {
        CHECK(CivCrc32Raw(s.c_str()) == ReferenceCrc32RawBitByBit(s.c_str()));
        // Include high-bit non-ASCII bytes to ensure unsigned char handling.
        const unsigned char ch = static_cast<unsigned char>((len * 37u + 0x41u) | 1u);
        s.push_back(static_cast<char>(ch));
    }
}

TEST_CASE("CityPlotIndex reclaims emptied city buckets as tombstones without unbounded growth", "[plot_scan]") {
    using namespace civ6perf::gamecore;

    constexpr uint32_t kPlots = 1024;
    std::vector<char> plots(static_cast<size_t>(kPlots) * 0x50, 0);
    std::vector<char> pool(static_cast<size_t>(kPlots + 16) * 0x28, 0);
    uint32_t poolCount = 1;
    pool[0] = 0;
    pool[0x08 + 0x1c] = static_cast<char>(-1);
    int32_t neg1 = -1;
    std::memcpy(&pool[0x08 + 0x0c], &neg1, sizeof(neg1));

    auto setOwner = [&](uint32_t idx, int8_t owner, int32_t cityId, CityPlotIndex* mark) {
        char* p = &plots[static_cast<size_t>(idx) * 0x50];
        uint16_t h = 0;
        std::memcpy(&h, p + 0x4e, sizeof(h));
        if (h == 0) {
            h = static_cast<uint16_t>(poolCount++);
            std::memcpy(p + 0x4e, &h, sizeof(h));
            pool[static_cast<size_t>(h) * 0x28] = 0;
        }
        if (mark) mark->MarkPlotDirtyPtr(p);
        char* e = &pool[static_cast<size_t>(h) * 0x28];
        e[0x08 + 0x1c] = static_cast<char>(owner);
        std::memcpy(e + 0x08 + 0x0c, &cityId, sizeof(cityId));
    };
    auto clearPlot = [&](uint32_t idx, CityPlotIndex* mark) {
        char* p = &plots[static_cast<size_t>(idx) * 0x50];
        uint16_t h = 0;
        std::memcpy(&h, p + 0x4e, sizeof(h));
        if (h != 0 && h < poolCount) pool[static_cast<size_t>(h) * 0x28] = 1;
        uint16_t zero = 0;
        std::memcpy(p + 0x4e, &zero, sizeof(zero));
        if (mark) mark->MarkPlotDirtyPtr(p);
    };

    const char* fakeMap = reinterpret_cast<const char*>(0x99990000ULL);
    CityPlotIndex index{};
    REQUIRE(index.Rebuild(fakeMap, plots.data(), kPlots, pool.data(), poolCount));
    const uint32_t initialCap = index.bucketCap;

    // Repeatedly found and raze 300 distinct cities (> initialCap=256):
    // tombstone reclamation + EnsureBucketCap compaction must keep bucketCap == initialCap and bucketLive == 0.
    for (int32_t cid = 1; cid <= 300; ++cid) {
        const uint32_t p = static_cast<uint32_t>(cid % kPlots);
        setOwner(p, 1, cid * 65536, &index);
        REQUIRE(index.ReconcileDirty(fakeMap, plots.data(), kPlots, pool.data(), poolCount));
        const int32_t* got = nullptr;
        uint32_t len = 0;
        REQUIRE(index.Lookup(1, cid * 65536, &got, &len));
        REQUIRE(len == 1u);
        REQUIRE(got[0] == static_cast<int32_t>(p));

        clearPlot(p, &index);
        REQUIRE(index.ReconcileDirty(fakeMap, plots.data(), kPlots, pool.data(), poolCount));
        REQUIRE(index.Lookup(1, cid * 65536, &got, &len));
        REQUIRE(len == 0u);
    }

    CHECK(index.bucketLive == 0u);
    CHECK(index.bucketCap == initialCap);
    index.FreeAllMemory();
}

TEST_CASE("GreatWorks IsExternalSkipPlayer bounds-checks playerId across [0..63]", "[great_works][coexistence]") {
    using namespace civ6perf::great_works;

    // Empty mask: never skips.
    CHECK_FALSE(IsExternalSkipPlayer(0, 0ULL));
    CHECK_FALSE(IsExternalSkipPlayer(63, 0ULL));
    CHECK_FALSE(IsExternalSkipPlayer(-1, 0ULL));

    // Bit 0 and bit 63 boundary tests.
    CHECK(IsExternalSkipPlayer(0, 1ULL << 0));
    CHECK_FALSE(IsExternalSkipPlayer(1, 1ULL << 0));
    CHECK(IsExternalSkipPlayer(63, 1ULL << 63));
    CHECK_FALSE(IsExternalSkipPlayer(62, 1ULL << 63));

    // Full mask: all valid [0..63] true, all negative / out-of-range false.
    constexpr uint64_t kFullMask = ~uint64_t{0};
    for (int32_t pid = 0; pid < 64; ++pid) {
        CHECK(IsExternalSkipPlayer(pid, kFullMask));
    }
    CHECK_FALSE(IsExternalSkipPlayer(-1, kFullMask));
    CHECK_FALSE(IsExternalSkipPlayer(std::numeric_limits<int32_t>::min(), kFullMask));
    CHECK_FALSE(IsExternalSkipPlayer(64, kFullMask));
    CHECK_FALSE(IsExternalSkipPlayer(65, kFullMask));
    CHECK_FALSE(IsExternalSkipPlayer(std::numeric_limits<int32_t>::max(), kFullMask));

    // Verify kOffPlayerId matches kP_IsHuman's `mov edx, [rcx+0xd8]` displacement.
    CHECK(civ6perf::gamecore::kOffPlayerId == 0xd8u);
    const auto& isHumanPro = civ6perf::gamecore::kPrologues[civ6perf::gamecore::kP_IsHuman];
    REQUIRE(isHumanPro.len >= 10u);
    CHECK(isHumanPro.bytes[4] == 0x8Bu);
    CHECK(isHumanPro.bytes[5] == 0x91u);
    uint32_t disp = 0u;
    std::memcpy(&disp, isHumanPro.bytes + 6, sizeof(disp));
    CHECK(disp == civ6perf::gamecore::kOffPlayerId);
}

TEST_CASE("ProfilerTargets kProbeFlagAiControl marks exactly the 12 civ6-rules overlapping probes", "[profiler][coexistence]") {
    using namespace civ6perf::profiler;

    REQUIRE(kProbeCount == 44u);
    const std::set<uint32_t> kExpectedOverlap = {
        0x4012d0u, 0x401030u, 0x3e20e0u, 0x413b50u,
        0x42dc20u, 0x457100u, 0x45cb70u, 0x4a7ac0u,
        0x4b1530u, 0x4cd7c0u, 0x4ec7b0u, 0x4f8200u,
    };
    REQUIRE(kExpectedOverlap.size() == 12u);

    std::set<uint32_t> flagged;
    size_t remainingWhenYielded = 0u;
    for (size_t i = 0; i < kProbeCount; ++i) {
        const bool isAiCtrl = (kProbes[i].flags & kProbeFlagAiControl) != 0u;
        if (isAiCtrl) {
            flagged.insert(kProbes[i].rva);
            CHECK(ShouldSkipProbeForYield(kProbes[i].flags, true));
            CHECK_FALSE(ShouldSkipProbeForYield(kProbes[i].flags, false));
        } else {
            CHECK_FALSE(ShouldSkipProbeForYield(kProbes[i].flags, true));
            ++remainingWhenYielded;
        }
    }

    CHECK(flagged == kExpectedOverlap);
    CHECK(remainingWhenYielded == 32u);
}

TEST_CASE("ClassifyPrologue accepts MinHook 0xE9 jump on kP_IsHuman (0x2f9830)", "[targets][coexistence]") {
    using namespace civ6perf;
    using namespace civ6perf::gamecore;

    const PrologueDef& pro = kPrologues[kP_IsHuman];
    REQUIRE(pro.rva == 0x2f9830u);
    REQUIRE(pro.len == 13u);

    // Clean prologue -> Match.
    std::vector<uint8_t> buf(pro.bytes, pro.bytes + pro.len);
    CHECK(ClassifyPrologue(buf.data(), pro.bytes, pro.len) == EntryState::Match);
    CHECK(PrologueUsable(buf.data(), pro.bytes, pro.len));

    // Direct 5-byte MinHook E9 jmp prefix -> HookedByOther (usable).
    buf[0] = 0xE9u;
    buf[1] = 0x12u;
    buf[2] = 0x34u;
    buf[3] = 0x56u;
    buf[4] = 0x78u;
    CHECK(ClassifyPrologue(buf.data(), pro.bytes, pro.len) == EntryState::HookedByOther);
    CHECK(PrologueUsable(buf.data(), pro.bytes, pro.len));

    // Realistic MinHook split-instruction NOP padding (bytes 5..9 = 0x90, leaving 48 8B 0D at 10..12).
    for (size_t i = 5; i < 10; ++i) buf[i] = 0x90u;
    CHECK(ClassifyPrologue(buf.data(), pro.bytes, pro.len) == EntryState::HookedByOther);
    CHECK(PrologueUsable(buf.data(), pro.bytes, pro.len));

    // Corrupt tail -> Mismatch (not usable).
    buf[12] ^= 0xFFu;
    CHECK(ClassifyPrologue(buf.data(), pro.bytes, pro.len) == EntryState::Mismatch);
    CHECK_FALSE(PrologueUsable(buf.data(), pro.bytes, pro.len));
}

TEST_CASE("DefFindFast slow-path patches (+0x1b) do not overlap entry prologues (incl. kDefLookupByHash 0x2210a0)", "[def_find_fast][coexistence]") {
    using namespace civ6perf::gamecore;

    auto findSite = [](const char* id) -> const SiteDef* {
        for (const SiteDef& s : kSites) {
            if (std::string_view(s.id) == id) return &s;
        }
        return nullptr;
    };

    const struct {
        PrologueId proId;
        const char* siteId;
        uintptr_t expectedProRva;
        uintptr_t expectedPatchRva;
    } kCases[] = {
        {kP_DF_Find18, "DF_Hash18", 0x2210a0u, 0x2210bbu},
        {kP_DF_Find1C, "DF_Hash1C", 0x1af580u, 0x1af59bu},
        {kP_DF_Find24, "DF_Hash24", 0x0678d0u, 0x0678ebu},
    };

    for (const auto& c : kCases) {
        const PrologueDef& pro = kPrologues[c.proId];
        const SiteDef* site = findSite(c.siteId);
        REQUIRE(site != nullptr);
        CHECK(pro.rva == c.expectedProRva);
        CHECK(site->rva == c.expectedPatchRva);
        CHECK(site->rva - pro.rva == 0x1bu);
        CHECK(pro.rva + pro.len <= site->rva);
    }
}

TEST_CASE("All non-WC / non-Profiler GameCore optimization hooks are strictly disjoint from civ6-rules 36 hook RVAs", "[targets][coexistence]") {
    using namespace civ6perf::gamecore;

    // Canonical 36 GameCore detours installed by civ6-rules RulesSession::Attach.
    const std::set<uintptr_t> kCiv6RulesHooks = {
        0x400590u, 0x4012d0u, 0x401030u, 0x402d00u, 0x5077b0u, 0x3e7a50u,
        0x418840u, 0x418290u, 0x4fa2d0u, 0x4199f0u, 0x412820u, 0x4a7ac0u,
        0x4b0ef0u, 0x4ec7b0u, 0x4eda60u, 0x4ede10u, 0x45cb70u, 0x42dc20u,
        0x42d3e0u, 0x42d570u, 0x20a740u, 0x20e050u, 0x457100u, 0x413b50u,
        0x4b1530u, 0x4cd7c0u, 0x4f8200u, 0x3e20e0u, 0x3c5810u, 0x3bb380u,
        0x3d02e0u, 0x808d00u, 0x2f9830u, 0x6652c0u, 0x434a50u, 0x434eb0u,
    };
    REQUIRE(kCiv6RulesHooks.size() == 36u);

    // Every hooked PrologueId across all 12 non-WC / non-Profiler GameCore optimization modules:
    // GreatWorks, PlotScan, BuildingYields, EffectsFast, PathfinderFast, ImprovementTableFast,
    // RulesTableFast, CityEvalCache, SyncTrackedFast, TradePathFast, CoreLookupFast (+ DefFindFast patches below).
    const PrologueId kOptHookPrologues[] = {
        // GreatWorks
        kP_Execute, kP_GW_KnapsackLambda,
        // PlotScan
        kP_GetPurchasedPlots, kP_Plot_EditCityAttrs, kP_Plot_ClearCityAttrs,
        kP_CityPlots_ClearPool, kP_CityPlots_InitPool,
        // BuildingYields
        kP_FindUpdateChange, kP_FindUpdateChangeCityStates,
        // EffectsFast
        kP_TestAll_Test, kP_TestAny_Test, kP_UpdateTrackedSubjects,
        // PathfinderFast
        kP_PF_GeneratePath, kP_PF_CreateChildren, kP_PF_AddToOpen, kP_PF_PopBestOpen,
        kP_PF_UpdateOpen, kP_PF_FreeNodes, kP_ZOC_IsSlowed0, kP_ZOC_IsSlowed1, kP_PF_CrossingPortal,
        // ImprovementTableFast
        kP_IT_ValidFeature,
        // RulesTableFast
        kP_RT_GetAmenitiesEnt, kP_RT_IsBonusValid, kP_RT_UnitCombatNext,
        kP_RT_CalcUnitMaint, kP_RT_GetNumUnitsType,
        // CityEvalCache
        kP_CE_CityEvalJobExec, kP_CE_RegionEvalExec, kP_CE_GrandStratOffTurn,
        kP_CE_ImprovCanBuild, kP_CE_CanHaveDistrict, kP_CE_GetAdjYield,
        kP_CE_ScoreItem, kP_CE_ScoreImprovYield, kP_CE_ScoreWonder,
        kP_CE_CityGetYield, kP_CE_PlotGetYield, kP_RT_HasDistrict, kP_CE_GetNumDistType,
        kP_CE_YieldBonus, kP_CE_GetDistProdCost, kP_CE_GetHousing,
        kP_CI_IterateNeighbors, kP_CI_IterateNeighbors2,
        // SyncTrackedFast
        kP_ST_SyncObjectDtor, kP_ST_TrackedEdit, kP_ST_TrackedSetInt,
        kP_ST_TrackedSetInt2, kP_ST_TrackedSetBool,
        // TradePathFast
        kP_TP_CacheRoutesForCity, kP_TP_InitSearch, kP_TP_CanEnter,
        kP_TP_GetCost, kP_TP_ComputeMovesLeft, kP_TP_GetTunnelCount,
        // CoreLookupFast
        kP_CL_IsFlooded, kP_CL_GetCoastalLowLand, kP_CL_GetCoastalLowlandType,
        kP_CL_IsProtected, kP_CL_IsSubmerged, kP_CL_GetTechNode,
        kP_IT_HasTech, kP_IT_HasCivic,
        kP_CL_CfgGetCivLevel, kP_CL_CfgGetCivType, kP_CL_CfgGetLeaderType,
    };

    for (PrologueId pid : kOptHookPrologues) {
        const uintptr_t rva = kPrologues[pid].rva;
        CHECK(kCiv6RulesHooks.count(rva) == 0u);
    }

    // Inline code-patch RVAs (PlotScan, DefFindFast, ImprovementTableFast) must also be disjoint.
    const uintptr_t kOptPatchRvas[] = {
        kRvaPlotCallSite,  // PlotScan: 0x9684a9
        0x0678ebu,         // DefFindFast: DF_Hash24
        0x1af59bu,         // DefFindFast: DF_Hash1C
        0x2210bbu,         // DefFindFast: DF_Hash18
        0x25b748u,         // ImprovementTableFast: IT_ValidTerrainLoop
    };
    for (uintptr_t rva : kOptPatchRvas) {
        CHECK(kCiv6RulesHooks.count(rva) == 0u);
    }
}

TEST_CASE("Hot-path microbenchmarks", "[bench][!benchmark]") {
    using namespace civ6perf::city_eval_cache;
    using namespace civ6perf::core_lookup_fast;
    using namespace civ6perf::improvement_table_fast;

    static JobCache cache{};
    cache.gen = 0;
    cache.BeginJob();

    const DistProdCostKey k{0x12345670ULL, 4, -1, 12};
    cache.distProdCost.Insert(cache.gen, k, k.Hash(), 90);

    BENCHMARK("DistProdCostKey hash + MemoTable hit") {
        int32_t out = 0;
        cache.distProdCost.Find(cache.gen, k, k.Hash(), &out);
        return out;
    };

    // CoastalLowlandDataModel: 400 lowlands linear scan vs shared O(1) CoastalLowlandIndex
    struct BenchLowland {
        int32_t type;
        int32_t plotIdx;
        uint8_t mid[0x12];
        uint8_t flooded;
        uint8_t submerged;
        uint8_t protectedFlag;
        uint8_t pad[3];
    };
    std::vector<BenchLowland> lowlands(400);
    std::memset(lowlands.data(), 0, lowlands.size() * sizeof(BenchLowland));
    for (size_t i = 0; i < lowlands.size(); ++i) {
        lowlands[i].type = static_cast<int32_t>(i % 3);
        lowlands[i].plotIdx = static_cast<int32_t>(i * 17 + 11);
        lowlands[i].protectedFlag = static_cast<uint8_t>(i & 1u);
    }
    static CoastalLowlandIndex<32768> clIdx{};
    clIdx.Reset();
    const uint8_t* clBegin = reinterpret_cast<const uint8_t*>(lowlands.data());
    const uint8_t* clEnd = reinterpret_cast<const uint8_t*>(lowlands.data() + lowlands.size());
    const void* clSelf = reinterpret_cast<const void*>(0x300000);
    uint8_t warm = 0;
    clIdx.LookupProtected(clSelf, clBegin, clEnd, 11, &warm);

    BENCHMARK("CoastalLowland vanilla O(N) linear scan (400 lowlands, miss)") {
        const int32_t queryPlot = 6995;
        uint8_t res = 0;
        for (const auto& e : lowlands) {
            if (e.plotIdx == queryPlot) {
                res = e.protectedFlag;
                break;
            }
        }
        return res;
    };

    BENCHMARK("CoastalLowlandIndex O(1) LookupProtected (400 lowlands, miss)") {
        uint8_t res = 0;
        clIdx.LookupProtected(clSelf, clBegin, clEnd, 6995, &res);
        return res;
    };

    BENCHMARK("CoastalLowlandIndex O(1) LookupType (400 lowlands, hit)") {
        int32_t type = -1;
        clIdx.LookupType(clSelf, clBegin, clEnd, 3411, &type);
        return type;
    };

    // Player::Culture::HasCivic fast-false short-circuit
    alignas(16) uint8_t fakeCulture[0x380]{};
    uint8_t civicFlags[64]{};
    civicFlags[0] = 1;
    *reinterpret_cast<const uint8_t**>(fakeCulture + 0x358) = civicFlags;
    *reinterpret_cast<uint32_t*>(fakeCulture + 0x368) = 64u;

    BENCHMARK("Player::Culture::HasCivic fast-false short-circuit") {
        return static_cast<uint8_t>(
            CheckPlayerBoolFastFalse(fakeCulture, 25, 0x358, 0x368, 0x800u));
    };

    // CRC-32 MakeHash: bit-by-bit vs Slicing-by-8 on typical Civ6 type names
    static const std::array<const char*, 8> kCivStrings = {
        "IMPROVEMENT_MOUNTAIN_TUNNEL",
        "IMPROVEMENT_SEASTEAD",
        "TERRAIN_GRASS_HILLS",
        "FEATURE_FOREST",
        "CIVIC_POLITICAL_PHILOSOPHY",
        "TECH_APPRENTICESHIP",
        "RESOURCE_NITER",
        "GREATWORKOBJECT_ARTIFACT",
    };

    BENCHMARK("CRC-32 bit-by-bit reference (8 Civ6 type strings)") {
        uint32_t acc = 0;
        for (const char* s : kCivStrings) {
            acc ^= ReferenceCrc32RawBitByBit(s);
        }
        return acc;
    };

    BENCHMARK("CivCrc32Raw Slicing-by-8 (8 Civ6 type strings)") {
        uint32_t acc = 0;
        for (const char* s : kCivStrings) {
            acc ^= CivCrc32Raw(s);
        }
        return acc;
    };
}
