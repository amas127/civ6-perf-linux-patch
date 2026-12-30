// Native unit test suite for WorldCongressFixCore.h.

#include "modules/gamecore/world_congress_fix/WorldCongressFixCore.h"

#include <cstdio>
#include <cstring>

using namespace civ6perf::world_congress_fix;

static int g_failures = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
            ++g_failures;                                                          \
        }                                                                          \
    } while (0)

int main() {
    // 1. SanitizeResolutionVotes: valid votes untouched, invalid choice with votes > 0 cleared.
    alignas(16) uint8_t res[0x220]{};
    auto* choices = reinterpret_cast<int32_t*>(res + kOffResChoices);
    auto* votes = reinterpret_cast<int32_t*>(res + kOffResVotes);
    auto* winPlayer = reinterpret_cast<int32_t*>(res + kOffResWinPlayer);

    choices[0] = 1; votes[0] = 2;   // valid Option A
    choices[1] = 2; votes[1] = 3;   // valid Option B
    choices[2] = 0; votes[2] = 1;   // CORRUPT: votes > 0 but choice == 0
    choices[3] = 99; votes[3] = 4;  // CORRUPT: votes > 0 but choice == 99
    choices[4] = 0; votes[4] = 0;   // unset, 0 votes (normal)
    choices[5] = 1; votes[5] = -2;  // CORRUPT: negative votes

    uint32_t validVotes = 0;
    const uint32_t fixed = SanitizeResolutionVotes(res, &validVotes);
    CHECK(fixed == 3u, "must sanitize exactly 3 invalid/negative vote entries");
    CHECK(validVotes == 5u, "validVotes must equal 2 + 3");
    CHECK(choices[0] == 1 && votes[0] == 2, "valid Option A untouched");
    CHECK(choices[1] == 2 && votes[1] == 3, "valid Option B untouched");
    CHECK(choices[2] == 0 && votes[2] == 0, "corrupt entry 2 cleared");
    CHECK(choices[3] == 0 && votes[3] == 0, "corrupt entry 3 cleared");
    CHECK(choices[5] == 0 && votes[5] == 0, "negative vote entry 5 cleared");

    // 1b. ShouldAbortCalcWinningPlayer: null target OR (0 valid votes && 0 alive majors).
    int dummyTarget = 0;
    *reinterpret_cast<void**>(res + kOffResTargetPtr) = nullptr;
    *winPlayer = 7;
    CHECK(ShouldAbortCalcWinningPlayer(res, 5u, 4u), "null m_pTarget must abort");
    CHECK(*winPlayer == -1, "abort must set winningPlayer = -1");

    *reinterpret_cast<void**>(res + kOffResTargetPtr) = &dummyTarget;
    *winPlayer = 7;
    CHECK(ShouldAbortCalcWinningPlayer(res, 0u, 0u), "0 votes & 0 alive majors must abort");
    CHECK(*winPlayer == -1, "0-voter abort must set winningPlayer = -1");

    *winPlayer = 7;
    CHECK(!ShouldAbortCalcWinningPlayer(res, 0u, 2u), "0 votes with alive majors must allow vanilla default-voting");
    CHECK(!ShouldAbortCalcWinningPlayer(res, 5u, 0u), "non-zero votes with valid target must pass through");

    // 2. ShouldSkipApplyResolution.
    *winPlayer = 0;
    CHECK(!ShouldSkipApplyResolution(res), "valid winningPlayer=0 must NOT skip");
    *winPlayer = -1;
    CHECK(ShouldSkipApplyResolution(res), "winningPlayer=-1 must skip");
    *winPlayer = 64;
    CHECK(ShouldSkipApplyResolution(res), "out-of-range winningPlayer=64 must skip");

    // 3. GuardGovSetDefault.
    alignas(16) uint8_t govTarget[kOffGovTargets + kMaxPlayers * kGovTargetStride]{};
    auto* govChoices = reinterpret_cast<int32_t*>(govTarget + kOffGovChoices);
    int32_t dummyData[2] = { 5, 6 };

    // Player 0: empty vector (data=nullptr, count=0) -> guarded, choice set to -1.
    govChoices[0] = 42;
    CHECK(GuardGovSetDefault(govTarget, 0), "null data vector must be guarded");
    CHECK(govChoices[0] == -1, "guarded choice set to -1");

    // Player 1: non-null data but count=0 -> guarded.
    *reinterpret_cast<void**>(govTarget + kOffGovTargets + 1 * kGovTargetStride) = dummyData;
    *reinterpret_cast<uint32_t*>(govTarget + kOffGovTargets + 1 * kGovTargetStride + kOffVecSize) = 0;
    govChoices[1] = 7;
    CHECK(GuardGovSetDefault(govTarget, 1), "count=0 vector must be guarded");
    CHECK(govChoices[1] == -1, "guarded count=0 choice set to -1");

    // Player 2: valid vector (non-null data, count=2) -> pass through untouched!
    *reinterpret_cast<void**>(govTarget + kOffGovTargets + 2 * kGovTargetStride) = dummyData;
    *reinterpret_cast<uint32_t*>(govTarget + kOffGovTargets + 2 * kGovTargetStride + kOffVecSize) = 2;
    govChoices[2] = 9;
    CHECK(!GuardGovSetDefault(govTarget, 2), "valid target vector must pass through to vanilla");
    CHECK(govChoices[2] == 9, "pass-through leaves choice untouched");

    // 4. PrepareCalcWinningPlayer: comprehensive 0x3C5CAE & 0x3C736E crash-guard tests.
    auto setPossTargets = [&](uint8_t* tgt, size_t p, void* data, uint32_t count) {
        *reinterpret_cast<void**>(tgt + kOffGovTargets + p * kGovTargetStride) = data;
        *reinterpret_cast<uint32_t*>(tgt + kOffGovTargets + p * kGovTargetStride + kOffVecSize) = count;
    };

    // 4a. Healthy resolution: zero bytes mutated on valid voters, default-vote major, or dead/minor slots.
    {
        alignas(16) uint8_t r[0x220]{};
        alignas(16) uint8_t tgt[kOffGovTargets + kMaxPlayers * kGovTargetStride]{};
        auto* ch = reinterpret_cast<int32_t*>(r + kOffResChoices);
        auto* vt = reinterpret_cast<int32_t*>(r + kOffResVotes);
        auto* wp = reinterpret_cast<int32_t*>(r + kOffResWinPlayer);
        int32_t idx[kMaxPlayers];
        for (size_t i = 0; i < kMaxPlayers; ++i) idx[i] = -1;

        setPossTargets(tgt, 0, dummyData, 2);
        setPossTargets(tgt, 1, dummyData, 2);
        setPossTargets(tgt, 2, dummyData, 2);
        ch[0] = 1; vt[0] = 3; idx[0] = 0;
        ch[1] = 2; vt[1] = 2; idx[1] = 1;
        // Player 2 didn't vote (votes=0) and has possible targets; slots 3..63 are non-major/dead.
        *wp = 99;
        CalcWinPrepStats st{};
        const bool abort = PrepareCalcWinningPlayer(r, tgt, 4, idx, 0b111ULL, &st);
        CHECK(!abort, "healthy resolution must not abort");
        CHECK(st.sanitizedVotes == 0u && st.emptyTargetSuppressed == 0u, "healthy resolution must not sanitize or suppress");
        CHECK(st.validVoters == 2u && st.validVotes == 5u, "valid voter/vote counts match");
        CHECK(vt[2] == 0 && ch[2] == 0, "non-voting major with possible targets left untouched");
        CHECK(vt[10] == 0 && ch[10] == 0, "dead/minor slots left completely untouched");
        CHECK(*wp == 99, "healthy resolution leaves winningPlayer untouched");
    }

    // 4b. numTargets <= 0 aborts immediately (prevents 0x3C5CAE OOB even with alive majors).
    {
        alignas(16) uint8_t r[0x220]{};
        alignas(16) uint8_t tgt[kOffGovTargets + kMaxPlayers * kGovTargetStride]{};
        auto* wp = reinterpret_cast<int32_t*>(r + kOffResWinPlayer);
        int32_t idx[kMaxPlayers]{};
        setPossTargets(tgt, 0, dummyData, 2);
        *wp = 5;
        CHECK(PrepareCalcWinningPlayer(r, tgt, 0, idx, 0b1ULL), "numTargets == 0 must abort");
        CHECK(*wp == -1, "numTargets == 0 must set winningPlayer = -1");
        *wp = 5;
        CHECK(PrepareCalcWinningPlayer(r, nullptr, 4, idx, 0b1ULL), "null targetObj must abort");
        CHECK(*wp == -1, "null targetObj must set winningPlayer = -1");
    }

    // 4c. Partial empty m_aPossibleTargets[p] (e.g. WC_RES_WORLD_IDEOLOGY with Chiefdom player):
    //     Player 0 has valid targets; Player 1 is alive major with empty targets (0 votes);
    //     Player 2 voted with out-of-range tgtIdx=-1 and empty targets;
    //     Player 3 voted with out-of-range tgtIdx=99 and valid targets;
    //     Player 4 had negative votes and valid targets;
    //     Player 5 had negative votes and empty targets (alive major).
    {
        alignas(16) uint8_t r[0x220]{};
        alignas(16) uint8_t tgt[kOffGovTargets + kMaxPlayers * kGovTargetStride]{};
        auto* ch = reinterpret_cast<int32_t*>(r + kOffResChoices);
        auto* vt = reinterpret_cast<int32_t*>(r + kOffResVotes);
        int32_t idx[kMaxPlayers];
        for (size_t i = 0; i < kMaxPlayers; ++i) idx[i] = -1;

        setPossTargets(tgt, 0, dummyData, 2);
        setPossTargets(tgt, 3, dummyData, 2);
        setPossTargets(tgt, 4, dummyData, 2);

        ch[0] = 1; vt[0] = 1; idx[0] = 0;    // valid
        ch[1] = 0; vt[1] = 0; idx[1] = -1;   // alive major, empty targets, 0 votes -> (1, 0)
        ch[2] = 1; vt[2] = 2; idx[2] = -1;   // invalid tgtIdx, empty targets -> (1, 0)
        ch[3] = 2; vt[3] = 2; idx[3] = 99;   // invalid tgtIdx, valid targets -> (0, 0) default vote
        ch[4] = 1; vt[4] = -3; idx[4] = 0;   // negative votes, valid targets -> (0, 0)
        ch[5] = 2; vt[5] = -1; idx[5] = -1;  // negative votes, empty targets (alive major) -> (1, 0)

        CalcWinPrepStats st{};
        const uint64_t aliveMask = 0b111111ULL;
        const bool abort = PrepareCalcWinningPlayer(r, tgt, 4, idx, aliveMask, &st);
        CHECK(!abort, "partial valid targets must allow resolution to proceed safely");
        CHECK(ch[0] == 1 && vt[0] == 1, "valid voter 0 preserved");
        CHECK(vt[1] == 1 && ch[1] == 0, "empty-target alive major 1 suppressed with (1, 0)");
        CHECK(vt[2] == 1 && ch[2] == 0, "empty-target OOB voter 2 suppressed with (1, 0)");
        CHECK(vt[3] == 0 && ch[3] == 0, "has-target OOB voter 3 reset to (0, 0) for default vote");
        CHECK(vt[4] == 0 && ch[4] == 0, "has-target negative voter 4 reset to (0, 0)");
        CHECK(vt[5] == 1 && ch[5] == 0, "empty-target negative alive major 5 suppressed with (1, 0)");
        CHECK(vt[6] == 0 && ch[6] == 0, "non-major slot 6 untouched");
        CHECK(st.sanitizedVotes == 4u, "expected 4 sanitized entries (players 2,3,4,5)");
        CHECK(st.emptyTargetSuppressed == 3u, "expected 3 empty-target suppressions (players 1,2,5)");
    }

    // 4d. All alive majors have empty m_aPossibleTargets[p] and 0 valid votes -> must abort.
    {
        alignas(16) uint8_t r[0x220]{};
        alignas(16) uint8_t tgt[kOffGovTargets + kMaxPlayers * kGovTargetStride]{};
        auto* wp = reinterpret_cast<int32_t*>(r + kOffResWinPlayer);
        int32_t idx[kMaxPlayers];
        for (size_t i = 0; i < kMaxPlayers; ++i) idx[i] = -1;

        // Dead slot 10 has targets, but alive majors 0..1 do not -> still must abort!
        setPossTargets(tgt, 10, dummyData, 2);
        *wp = 3;
        const bool abort = PrepareCalcWinningPlayer(r, tgt, 4, idx, 0b11ULL);
        CHECK(abort, "all alive majors lacking targets with 0 valid votes must abort");
        CHECK(*wp == -1, "abort must set winningPlayer = -1");
    }

    // 4e. Zero alive majors and zero valid votes -> must abort (0x3C736E guard).
    {
        alignas(16) uint8_t r[0x220]{};
        alignas(16) uint8_t tgt[kOffGovTargets + kMaxPlayers * kGovTargetStride]{};
        auto* wp = reinterpret_cast<int32_t*>(r + kOffResWinPlayer);
        int32_t idx[kMaxPlayers];
        for (size_t i = 0; i < kMaxPlayers; ++i) idx[i] = -1;
        setPossTargets(tgt, 0, dummyData, 2);
        *wp = 2;
        CHECK(PrepareCalcWinningPlayer(r, tgt, 4, idx, 0ULL), "0 alive majors & 0 valid votes must abort");
        CHECK(*wp == -1, "0 alive majors abort must set winningPlayer = -1");
    }

    if (g_failures != 0) {
        std::fprintf(stderr, "FAILED: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("PASS: test_world_congress_fix (all assertions passed)\n");
    return 0;
}
