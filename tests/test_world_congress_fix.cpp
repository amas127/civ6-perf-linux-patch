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

    const uint32_t fixed = SanitizeResolutionVotes(res);
    CHECK(fixed == 2u, "must sanitize exactly 2 invalid vote entries");
    CHECK(choices[0] == 1 && votes[0] == 2, "valid Option A untouched");
    CHECK(choices[1] == 2 && votes[1] == 3, "valid Option B untouched");
    CHECK(choices[2] == 0 && votes[2] == 0, "corrupt entry 2 cleared");
    CHECK(choices[3] == 0 && votes[3] == 0, "corrupt entry 3 cleared");

    // 2. ShouldSkipApplyResolution.
    *winPlayer = 0;
    CHECK(!ShouldSkipApplyResolution(res), "valid winningPlayer=0 must NOT skip");
    *winPlayer = -1;
    CHECK(ShouldSkipApplyResolution(res), "winningPlayer=-1 must skip");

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

    if (g_failures != 0) {
        std::fprintf(stderr, "FAILED: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("PASS: test_world_congress_fix (all assertions passed)\n");
    return 0;
}
