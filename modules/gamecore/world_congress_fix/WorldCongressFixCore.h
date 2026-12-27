#pragma once

// WorldCongressFixCore.h - Portable null/empty-vector crash guards for Gathering Storm's
// World Congress resolution processing (GameCore_XP2_FinalRelease.dll):
//   1. Resolution*Target::SetPlayerChoiceToDefault (0x3d02e0, COMDAT-folded across all 16
//      Resolution*Target subclasses: Building/District/Feature/Government/Governor/
//      GreatPersonClass/GreatWorkObject/MinorCivBonus/Player/Policy/Project/Religion/
//      Resource/UnitOperation/UnitPromotion/Yield):
//        Vanilla unconditionally dereferences m_aPossibleTargets[playerId].data[0] (0x3d02ef),
//        causing a CTD when a player has 0 valid targets (e.g. WC_RES_WORLD_IDEOLOGY while
//        still in Chiefdom, WC_RES_WORLD_RELIGION with 0 religions, or custom mods).
//        Guarding empty/null vectors sets choice[playerId] = -1 safely.
//   2. Congress::Resolution::CalculateWinningPlayer (0x3c5810):
//        - Sanitizes corrupted (votes[p] < 0, or votes[p] > 0 && choice[p] not in {1, 2})
//          entries so vanilla's default-vote handler assigns a valid Option A vote instead
//          of dereferencing empty votersA/votersB vectors at +0x3c736e.
//        - Aborts safely (winningPlayer = -1) when m_pTarget (+0x208) is null OR when both
//          validVotes == 0 and aliveMajorCount == 0 (which guarantees null deref at +0x3c736e).
//   3. Congress::Manager::ApplyResolution (0x3bb380):
//        Skips applying a resolution when winningPlayer (+0x204) is out of range (< 0 or >= 64).
//
// Zero behavior change on any non-crashing resolution; AffectsSavedGames=0.

#include <cstddef>
#include <cstdint>

namespace civ6perf::world_congress_fix {

static constexpr size_t kMaxPlayers       = 64;
static constexpr size_t kOffResChoices    = 0x04;   // int32_t[64]
static constexpr size_t kOffResVotes      = 0x104;  // int32_t[64]
static constexpr size_t kOffResWinPlayer  = 0x204;  // int32_t
static constexpr size_t kOffResTargetPtr  = 0x208;  // ResolutionTarget*
static constexpr size_t kOffGovChoices    = 0x0c;   // int32_t[64]
static constexpr size_t kOffGovTargets    = 0x110;  // Types::Vector<int32_t>[64] (stride 24B)
static constexpr size_t kGovTargetStride  = 24;
static constexpr size_t kOffVecSize       = 16;     // uint32_t size inside 24B Types::Vector
static constexpr size_t kOffPmAliveBegin  = 0xfa0;  // Player::Manager alive major IDs begin
static constexpr size_t kOffPmAliveEnd    = 0xfa8;  // Player::Manager alive major IDs end

// Clears any invalid vote entry (votes[p] < 0, or votes[p] > 0 with choice not in {1, 2})
// so vanilla's default-vote loop does not skip them and dereference null voter arrays.
// Returns the number of sanitized entries and optionally outputs total valid vote count.
inline uint32_t SanitizeResolutionVotes(void* res, uint32_t* outValidVotes = nullptr) noexcept {
    if (outValidVotes) *outValidVotes = 0;
    if (!res) return 0;
    auto* base = static_cast<uint8_t*>(res);
    auto* choices = reinterpret_cast<int32_t*>(base + kOffResChoices);
    auto* votes = reinterpret_cast<int32_t*>(base + kOffResVotes);
    uint32_t fixed = 0;
    uint32_t valid = 0;
    for (size_t p = 0; p < kMaxPlayers; ++p) {
        if (votes[p] < 0 || (votes[p] > 0 && choices[p] != 1 && choices[p] != 2)) {
            votes[p] = 0;
            choices[p] = 0;
            ++fixed;
        } else if (votes[p] > 0) {
            valid += static_cast<uint32_t>(votes[p]);
        }
    }
    if (outValidVotes) *outValidVotes = valid;
    return fixed;
}

// Returns true if CalculateWinningPlayer is guaranteed to crash with a null dereference:
//   - m_pTarget (+0x208) is nullptr (dereferenced unconditionally at +0x3c589b / +0x3c73c8), or
//   - zero valid votes AND zero alive major players (leaves both votersA and votersB empty,
//     causing an unconditional null dereference at +0x3c736e).
// If true, sets res->winningPlayer (+0x204) = -1 so ApplyResolution skips cleanly.
inline bool ShouldAbortCalcWinningPlayer(void* res, uint32_t validVotes, size_t aliveMajorCount) noexcept {
    if (!res) return true;
    auto* base = static_cast<uint8_t*>(res);
    const void* targetPtr = *reinterpret_cast<const void* const*>(base + kOffResTargetPtr);
    if (!targetPtr || (validVotes == 0u && aliveMajorCount == 0u)) {
        *reinterpret_cast<int32_t*>(base + kOffResWinPlayer) = -1;
        return true;
    }
    return false;
}

// Returns true if ApplyResolution should be skipped because no valid winning player exists.
inline bool ShouldSkipApplyResolution(const void* res) noexcept {
    if (!res) return false;
    const auto* base = static_cast<const uint8_t*>(res);
    const int32_t winPlayer = *reinterpret_cast<const int32_t*>(base + kOffResWinPlayer);
    return winPlayer < 0 || static_cast<size_t>(winPlayer) >= kMaxPlayers;
}

// Checks whether ResolutionGovernmentTarget::SetPlayerChoiceToDefault would dereference
// a null/empty m_aPossibleTargets[playerId] vector. If empty, writes -1 to choice[playerId]
// and returns true (caller must skip vanilla).
inline bool GuardGovSetDefault(void* targetObj, int32_t playerId) noexcept {
    if (!targetObj || playerId < 0 || static_cast<size_t>(playerId) >= kMaxPlayers) {
        return false;
    }
    auto* base = static_cast<uint8_t*>(targetObj);
    const size_t vecOff = kOffGovTargets + static_cast<size_t>(playerId) * kGovTargetStride;
    const void* dataPtr = *reinterpret_cast<const void* const*>(base + vecOff);
    const uint32_t count = *reinterpret_cast<const uint32_t*>(base + vecOff + kOffVecSize);
    if (!dataPtr || count == 0u) {
        *reinterpret_cast<int32_t*>(base + kOffGovChoices + static_cast<size_t>(playerId) * 4u) = -1;
        return true;
    }
    return false;
}

}  // namespace civ6perf::world_congress_fix
