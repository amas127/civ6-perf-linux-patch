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
//        - Aborts safely (winningPlayer = -1) when m_pTarget (+0x208) is null or
//          GetChosenTargetIndices (vt[43], +0x158) reports numTargets <= 0.
//        - Sanitizes corrupted (votes[p] < 0, votes[p] > 0 && choice[p] not in {1, 2}, or
//          out-of-range chosen target index tgtIdx[p] < 0 || tgtIdx[p] >= numTargets) entries:
//          when m_aPossibleTargets[p] is non-empty, resets to (0, 0) so vanilla assigns a valid
//          default Option A vote; when m_aPossibleTargets[p] is empty, sets (votes=1, choice=0)
//          so vanilla skips both default assignment (+0x3c5874) and tallying (+0x3c593a),
//          preventing an OOB write to targetVotes[-1] at +0x3c5cae.
//        - Guards alive major players with votes[p] == 0 and empty m_aPossibleTargets[p] by
//          setting (votes=1, choice=0), preventing vanilla's default-vote loop from assigning
//          tgtIdx[p] = -1 and corrupting targetVotes[-1] at +0x3c5cae (without touching dead
//          or minor slots on healthy resolutions).
//        - Aborts safely (winningPlayer = -1) when validVoters == 0 and no alive major player
//          has any possible target (which guarantees null deref at +0x3c736e).
//   3. Congress::Manager::ApplyResolution (0x3bb380):
//        Skips applying a resolution when winningPlayer (+0x204) is out of range (< 0 or >= 64).
//
// Zero behavior change on any non-crashing resolution; AffectsSavedGames=0.

#include "civ6_xp2_abi/GameCoreXP2Abi.h"
#include <cstddef>
#include <cstdint>

namespace civ6perf::world_congress_fix {

static constexpr size_t kMaxPlayers               = civ6_xp2_abi::congress::kMaxPlayers;
static constexpr size_t kOffResChoices            = civ6_xp2_abi::congress::kResChoices;
static constexpr size_t kOffResVotes              = civ6_xp2_abi::congress::kResVotes;
static constexpr size_t kOffResWinPlayer          = civ6_xp2_abi::congress::kResWinPlayer;
static constexpr size_t kOffResTargetPtr          = civ6_xp2_abi::congress::kResTargetPtr;
static constexpr size_t kOffGovChoices            = civ6_xp2_abi::congress::kTargetChosenArr;
static constexpr size_t kOffGovTargets            = civ6_xp2_abi::congress::kTargetPossBase;
static constexpr size_t kGovTargetStride          = civ6_xp2_abi::congress::kTargetPossStride;
static constexpr size_t kOffVecSize               = offsetof(civ6_xp2_abi::TypesVecHeader, size);
static constexpr size_t kResTargetVtblGetChosen   = civ6_xp2_abi::congress::kVtblGetChosenSlot;
static constexpr size_t kOffPmAliveBegin          = civ6_xp2_abi::congress::kPmAliveBegin;
static constexpr size_t kOffPmAliveEnd            = civ6_xp2_abi::congress::kPmAliveEnd;

// Returns true iff m_aPossibleTargets[playerId] is non-null and non-empty.
inline bool HasPossibleTargets(const void* targetObj, size_t playerId) noexcept {
    if (!targetObj || playerId >= kMaxPlayers) return false;
    const auto* base = static_cast<const uint8_t*>(targetObj);
    const size_t vecOff = kOffGovTargets + playerId * kGovTargetStride;
    const void* dataPtr = *reinterpret_cast<const void* const*>(base + vecOff);
    const uint32_t count = *reinterpret_cast<const uint32_t*>(base + vecOff + kOffVecSize);
    return dataPtr != nullptr && count > 0u;
}

struct CalcWinPrepStats {
    uint32_t sanitizedVotes = 0;
    uint32_t emptyTargetSuppressed = 0;
    uint32_t validVoters = 0;
    uint32_t validVotes = 0;
};

// Full pre-pass for Congress::Resolution::CalculateWinningPlayer (0x3c5810).
// Guards null m_pTarget, numTargets <= 0, negative/corrupt votes, out-of-range chosen
// targets (tgtIdx[p] < 0 || tgtIdx[p] >= numTargets), alive majors with empty
// m_aPossibleTargets[p] (preventing OOB write to targetVotes[-1] at +0x3c5cae), and
// zero-voter resolutions (preventing null deref at +0x3c736e).
// Returns true iff caller MUST abort CalculateWinningPlayer and return -1 (having
// already written res->winningPlayer = -1).
inline bool PrepareCalcWinningPlayer(void* res,
                                     const void* targetObj,
                                     int32_t numTargets,
                                     const int32_t* tgtIdx,
                                     uint64_t aliveMajorMask,
                                     CalcWinPrepStats* outStats = nullptr) noexcept {
    CalcWinPrepStats st{};
    if (!res) {
        if (outStats) *outStats = st;
        return true;
    }
    auto* base = static_cast<uint8_t*>(res);
    if (!targetObj || numTargets <= 0) {
        *reinterpret_cast<int32_t*>(base + kOffResWinPlayer) = -1;
        if (outStats) *outStats = st;
        return true;
    }

    auto* choices = reinterpret_cast<int32_t*>(base + kOffResChoices);
    auto* votes = reinterpret_cast<int32_t*>(base + kOffResVotes);
    bool anyAliveMajorHasPoss = false;

    for (size_t p = 0; p < kMaxPlayers; ++p) {
        const bool hasPoss = HasPossibleTargets(targetObj, p);
        const bool isAliveMajor = ((aliveMajorMask >> p) & 1ULL) != 0ULL;
        if (hasPoss && isAliveMajor) {
            anyAliveMajorHasPoss = true;
        }

        if (votes[p] > 0) {
            const bool validChoice = (choices[p] == 1 || choices[p] == 2);
            const bool validTarget = (tgtIdx == nullptr) || (tgtIdx[p] >= 0 && tgtIdx[p] < numTargets);
            if (validChoice && validTarget) {
                ++st.validVoters;
                st.validVotes += static_cast<uint32_t>(votes[p]);
            } else if (hasPoss) {
                votes[p] = 0;
                choices[p] = 0;
                ++st.sanitizedVotes;
            } else {
                // Skip both default-vote assignment (+0x3c5874) and tallying (+0x3c593a)
                // so CalculateWinningPlayer never writes targetVotes[-1] at +0x3c5cae.
                votes[p] = 1;
                choices[p] = 0;
                ++st.sanitizedVotes;
                ++st.emptyTargetSuppressed;
            }
        } else if (votes[p] < 0) {
            ++st.sanitizedVotes;
            if (hasPoss || !isAliveMajor) {
                votes[p] = 0;
                choices[p] = 0;
            } else {
                votes[p] = 1;
                choices[p] = 0;
                ++st.emptyTargetSuppressed;
            }
        } else if (!hasPoss && isAliveMajor) {
            // Alive major with 0 votes and empty m_aPossibleTargets[p]: prevent +0x3c5874
            // from assigning a default vote with targetChoice = -1 -> OOB at +0x3c5cae.
            votes[p] = 1;
            choices[p] = 0;
            ++st.emptyTargetSuppressed;
        }
    }

    if (outStats) *outStats = st;
    if (st.validVoters == 0u && !anyAliveMajorHasPoss) {
        *reinterpret_cast<int32_t*>(base + kOffResWinPlayer) = -1;
        return true;
    }
    return false;
}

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
