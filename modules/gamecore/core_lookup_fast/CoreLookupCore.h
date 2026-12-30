#pragma once

// CoreLookupCore.h - Portable, lock-free, zero-allocation O(1) lookup structures for
// CoreLookupFast (GameCore_XP2_FinalRelease.dll):
//   1. CoastalLowlandIndex: O(1) plotIdx -> CoastalLowland* entry index shared across all 5
//      CoastalLowlandDataModel getters: GetCoastalLowLand (0x738e70), GetCoastalLowlandType
//      (0x738ea0), IsFlooded (0x7392e0), IsProtected (0x7393d0), IsSubmerged (0x739400),
//      replacing O(N) linear scans while always reading live entry fields (+0x00/+0x1a/+0x1b/+0x1c).
//   2. TechNodeIndex: O(1) tech/civic id -> vector entry index for Game::Techs::GetTechNode
//      (0x1c8b00), eliminating the O(N) fallback linear scan when begin[id].id != id (e.g. Civics).
//   3. PlayerBoolFlagFastFalse: O(1) fast-false short-circuit helper for Player::Techs::HasTech
//      (0x333ea0) and Player::Culture::HasCivic (0x281950).
//   4. PlayerConfigTurnCache: O(1) per-turn flat cache for immutable player configuration IDs
//      (CivLevelTypeID, CivTypeID, LeaderTypeID), eliminating repeated TypedVariantMap::FindVariant.
//
// Strictly behavior-preserving (AffectsSavedGames=0):
//   - Zero heap allocations, zero background threads, zero static destructors.
//   - Auto-rebuilds whenever underlying Firaxis vector storage pointers or turn/game change.

#include "civ6_xp2_abi/GameCoreXP2Abi.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace civ6perf::core_lookup_fast {

static constexpr uint16_t kInvalidIdx16 = 0xFFFFu;

// O(1) plotIdx -> CoastalLowland entry index (entry stride = 0x20, m_eType at +0x00,
// m_iPlotIndex at +0x04, m_bFlooded at +0x1a, m_bSubmerged at +0x1b, m_bProtected at +0x1c).
// Always reads live fields from Firaxis's vector so sea-level rise / Flood Barriers /
// submergence are reflected immediately with zero staleness and zero extra memory.
template <size_t MaxPlots = 32768>
struct CoastalLowlandIndex {
    static constexpr size_t kEntryStride  = civ6_xp2_abi::lowland::kStride;
    static constexpr size_t kOffType      = civ6_xp2_abi::lowland::kType;
    static constexpr size_t kOffPlotIdx   = civ6_xp2_abi::lowland::kPlotIdx;
    static constexpr size_t kOffFlooded   = civ6_xp2_abi::lowland::kFlooded;
    static constexpr size_t kOffSubmerged = civ6_xp2_abi::lowland::kSubmerged;
    static constexpr size_t kOffProtected = civ6_xp2_abi::lowland::kProtected;

    std::atomic<uint32_t> state;  // 0=empty, 1=building, 2=ready
    const void* srcSelf;
    const uint8_t* srcBegin;
    const uint8_t* srcEnd;
    bool overflow;
    uint16_t plotToEntry[MaxPlots];

    bool IsReadyFor(const void* self, const uint8_t* begin, const uint8_t* end) const noexcept {
        return state.load(std::memory_order_acquire) == 2u &&
               srcSelf == self && srcBegin == begin && srcEnd == end;
    }

    bool EnsureBuilt(const void* self, const uint8_t* begin, const uint8_t* end) noexcept {
        if (__builtin_expect(IsReadyFor(self, begin, end), 1)) {
            return !overflow;
        }
        for (;;) {
            uint32_t cur = state.load(std::memory_order_acquire);
            if (cur == 2u && srcSelf == self && srcBegin == begin && srcEnd == end) {
                return !overflow;
            }
            if (cur == 1u) {
#if defined(__x86_64__) || defined(_M_X64)
                __builtin_ia32_pause();
#endif
                continue;
            }
            if (state.compare_exchange_strong(cur, 1u,
                                              std::memory_order_acq_rel,
                                              std::memory_order_relaxed)) {
                break;
            }
        }

        std::memset(plotToEntry, 0xFF, sizeof(plotToEntry));
        bool ok = true;
        if (begin && end > begin) {
            const size_t bytes = static_cast<size_t>(end - begin);
            const size_t count = bytes / kEntryStride;
            if (count >= static_cast<size_t>(kInvalidIdx16)) {
                ok = false;
            } else {
                for (size_t i = 0; i < count; ++i) {
                    const int32_t plotIdx = *reinterpret_cast<const int32_t*>(
                        begin + i * kEntryStride + kOffPlotIdx);
                    if (plotIdx >= 0 && static_cast<size_t>(plotIdx) < MaxPlots) {
                        // First match wins, matching vanilla linear scan order.
                        if (plotToEntry[plotIdx] == kInvalidIdx16) {
                            plotToEntry[plotIdx] = static_cast<uint16_t>(i);
                        }
                    } else {
                        ok = false;
                    }
                }
            }
        }

        srcSelf = self;
        srcBegin = begin;
        srcEnd = end;
        overflow = !ok;
        state.store(2u, std::memory_order_release);
        return ok;
    }

    // Returns true if answered in O(1) (with *outEntry possibly nullptr if not a lowland);
    // returns false if caller must fall back to vanilla (out-of-range plotIdx or overflow).
    bool LookupEntry(const void* self, const uint8_t* begin, const uint8_t* end,
                     int32_t plotIdx, const uint8_t** outEntry) noexcept {
        if (!begin || begin >= end) {
            *outEntry = nullptr;
            return true;
        }
        if (plotIdx < 0 || static_cast<size_t>(plotIdx) >= MaxPlots) {
            return false;
        }
        if (!EnsureBuilt(self, begin, end)) {
            return false;
        }
        const uint16_t idx = plotToEntry[plotIdx];
        *outEntry = (idx == kInvalidIdx16) ? nullptr : (begin + static_cast<size_t>(idx) * kEntryStride);
        return true;
    }

    // Returns true if answered in O(1); false if caller must fall back to vanilla.
    bool Lookup(const void* self, const uint8_t* begin, const uint8_t* end,
                int32_t plotIdx, uint8_t* outFlooded) noexcept {
        const uint8_t* entry = nullptr;
        if (!LookupEntry(self, begin, end, plotIdx, &entry)) {
            return false;
        }
        *outFlooded = entry ? *(entry + kOffFlooded) : 0u;
        return true;
    }

    bool LookupType(const void* self, const uint8_t* begin, const uint8_t* end,
                    int32_t plotIdx, int32_t* outType) noexcept {
        const uint8_t* entry = nullptr;
        if (!LookupEntry(self, begin, end, plotIdx, &entry)) {
            return false;
        }
        *outType = entry ? *reinterpret_cast<const int32_t*>(entry + kOffType) : -1;
        return true;
    }

    bool LookupSubmerged(const void* self, const uint8_t* begin, const uint8_t* end,
                         int32_t plotIdx, uint8_t* outSubmerged) noexcept {
        const uint8_t* entry = nullptr;
        if (!LookupEntry(self, begin, end, plotIdx, &entry)) {
            return false;
        }
        *outSubmerged = entry ? *(entry + kOffSubmerged) : 0u;
        return true;
    }

    bool LookupProtected(const void* self, const uint8_t* begin, const uint8_t* end,
                         int32_t plotIdx, uint8_t* outProtected) noexcept {
        const uint8_t* entry = nullptr;
        if (!LookupEntry(self, begin, end, plotIdx, &entry)) {
            return false;
        }
        *outProtected = entry ? *(entry + kOffProtected) : 0u;
        return true;
    }

    void Reset() noexcept {
        state.store(0u, std::memory_order_release);
        srcSelf = nullptr;
        srcBegin = nullptr;
        srcEnd = nullptr;
        overflow = false;
    }
};

// O(1) id -> TechNode* index for Game::Techs::GetTechNode (0x1c8b00), supporting up to
// MaxTables distinct instances (Game::Techs, Game::Civics, etc.).
// Entry stride = 0x30 (48 bytes), int32_t id at +0x00.
template <size_t MaxTables = 4, size_t MaxId = 1024>
struct TechNodeIndex {
    static constexpr size_t kNodeStride = 0x30;

    struct TableSlot {
        std::atomic<uint32_t> state;  // 0=empty, 1=building, 2=ready
        const void* self;
        const uint8_t* begin;
        const uint8_t* end;
        bool overflow;
        uint16_t idToEntry[MaxId];
    };

    TableSlot slots[MaxTables];

    // Fast path for identity-indexed nodes + O(1) indexed lookup for non-identity tables.
    // Returns true if answered (with *outNode possibly nullptr), false to fall back to vanilla.
    bool Lookup(const void* self, const uint8_t* begin, const uint8_t* end,
                int32_t id, const uint8_t** outNode) noexcept {
        if (id == -1 || !begin || begin >= end) {
            *outNode = nullptr;
            return true;
        }
        const size_t count = static_cast<size_t>(end - begin) / kNodeStride;
        // Mirror vanilla's O(1) identity fast path first (zero overhead on contiguous Tech tables).
        if (id >= 0 && static_cast<size_t>(id) < count) {
            const uint8_t* cand = begin + static_cast<size_t>(id) * kNodeStride;
            if (*reinterpret_cast<const int32_t*>(cand) == id) {
                *outNode = cand;
                return true;
            }
        }
        if (id < 0 || static_cast<size_t>(id) >= MaxId || count >= static_cast<size_t>(kInvalidIdx16)) {
            return false;
        }

        // Find or claim a slot for `self`.
        TableSlot* slot = nullptr;
        for (size_t i = 0; i < MaxTables; ++i) {
            const uint32_t st = slots[i].state.load(std::memory_order_acquire);
            if (st == 2u && slots[i].self == self) {
                slot = &slots[i];
                break;
            }
        }
        if (!slot) {
            for (size_t i = 0; i < MaxTables; ++i) {
                uint32_t expected = 0u;
                if (slots[i].state.compare_exchange_strong(expected, 1u,
                                                           std::memory_order_acq_rel,
                                                           std::memory_order_relaxed)) {
                    slot = &slots[i];
                    BuildLocked(slot, self, begin, end, count);
                    break;
                }
            }
            if (!slot) {
                // Concurrent claim may have populated another slot for `self`.
                for (size_t i = 0; i < MaxTables; ++i) {
                    if (slots[i].state.load(std::memory_order_acquire) == 2u && slots[i].self == self) {
                        slot = &slots[i];
                        break;
                    }
                }
                if (!slot) return false;
            }
        }

        if (__builtin_expect(slot->begin != begin || slot->end != end, 0)) {
            uint32_t cur = 2u;
            if (slot->state.compare_exchange_strong(cur, 1u,
                                                    std::memory_order_acq_rel,
                                                    std::memory_order_relaxed)) {
                BuildLocked(slot, self, begin, end, count);
            } else {
                return false;  // Rebuilding on another thread; let caller fall back cleanly.
            }
        }

        if (slot->state.load(std::memory_order_acquire) != 2u ||
            slot->begin != begin || slot->end != end || slot->overflow) {
            return false;
        }

        const uint16_t idx = slot->idToEntry[id];
        *outNode = (idx == kInvalidIdx16) ? nullptr : (begin + static_cast<size_t>(idx) * kNodeStride);
        return true;
    }

    void Reset() noexcept {
        for (size_t i = 0; i < MaxTables; ++i) {
            slots[i].state.store(0u, std::memory_order_release);
            slots[i].self = nullptr;
            slots[i].begin = nullptr;
            slots[i].end = nullptr;
            slots[i].overflow = false;
        }
    }

private:
    static void BuildLocked(TableSlot* slot, const void* self,
                            const uint8_t* begin, const uint8_t* end, size_t count) noexcept {
        std::memset(slot->idToEntry, 0xFF, sizeof(slot->idToEntry));
        bool ok = true;
        for (size_t i = 0; i < count; ++i) {
            const int32_t nodeId = *reinterpret_cast<const int32_t*>(begin + i * kNodeStride);
            if (nodeId >= 0 && static_cast<size_t>(nodeId) < MaxId) {
                if (slot->idToEntry[nodeId] == kInvalidIdx16) {
                    slot->idToEntry[nodeId] = static_cast<uint16_t>(i);
                }
            } else {
                ok = false;
            }
        }
        slot->self = self;
        slot->begin = begin;
        slot->end = end;
        slot->overflow = !ok;
        slot->state.store(2u, std::memory_order_release);
    }
};

// Lock-free per-turn direct-mapped cache for Configuration::Player::Instance scalar IDs.
// Keyed on (cfgPlayerPtr, variantMapPtr, gamePtr, turn) with Seqlock-style atomic tag
// so concurrent AI worker threads never read torn entries and turn/game changes auto-invalidate.
template <size_t Slots = 256>
struct PlayerConfigTurnCache {
    static_assert((Slots & (Slots - 1)) == 0, "Slots must be power of 2");
    static constexpr size_t kMask = Slots - 1;

    struct alignas(32) Entry {
        std::atomic<uint64_t> seq;  // even = stable, odd = writing
        uintptr_t cfgPlayer;
        uintptr_t variantMap;
        uintptr_t gamePtr;
        int32_t turn;
        int32_t val;
    };

    Entry entries[Slots];

    static size_t Bucket(uintptr_t cfgPlayer) noexcept {
        return static_cast<size_t>(((cfgPlayer >> 4) * 0x9E3779B97F4A7C15ULL) >> 56) & kMask;
    }

    bool Find(uintptr_t cfgPlayer, uintptr_t variantMap, uintptr_t gamePtr, int32_t turn,
              int32_t* outVal) const noexcept {
        const Entry& e = entries[Bucket(cfgPlayer)];
        const uint64_t s1 = e.seq.load(std::memory_order_acquire);
        if ((s1 & 1u) != 0 || s1 == 0) return false;
        const uintptr_t cp = e.cfgPlayer;
        const uintptr_t vm = e.variantMap;
        const uintptr_t gp = e.gamePtr;
        const int32_t tn = e.turn;
        const int32_t v = e.val;
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint64_t s2 = e.seq.load(std::memory_order_relaxed);
        if (s1 != s2) return false;
        if (cp == cfgPlayer && vm == variantMap && gp == gamePtr && tn == turn) {
            *outVal = v;
            return true;
        }
        return false;
    }

    void Store(uintptr_t cfgPlayer, uintptr_t variantMap, uintptr_t gamePtr, int32_t turn,
               int32_t val) noexcept {
        Entry& e = entries[Bucket(cfgPlayer)];
        uint64_t s = e.seq.load(std::memory_order_relaxed);
        if ((s & 1u) != 0) return;  // Another thread writing; skip safely.
        if (!e.seq.compare_exchange_strong(s, s + 1u,
                                           std::memory_order_acq_rel,
                                           std::memory_order_relaxed)) {
            return;
        }
        e.cfgPlayer = cfgPlayer;
        e.variantMap = variantMap;
        e.gamePtr = gamePtr;
        e.turn = turn;
        e.val = val;
        e.seq.store(s + 2u, std::memory_order_release);
    }

    void Reset() noexcept {
        for (size_t i = 0; i < Slots; ++i) {
            entries[i].seq.store(0u, std::memory_order_release);
        }
    }
};

// Fast-false short-circuit verdict for Player::Techs::HasTech (0x333ea0) and
// Player::Culture::HasCivic (0x281950).
enum class FastBoolResult : uint8_t {
    KnownFalse = 0,
    CallVanilla = 1,
};

// Evaluates the O(1) fast-false short-circuit against a Firaxis FAutoVar<CivVector<bool>>
// (data pointer at `arrOff`, uint32_t count at `countOff`).
// If `maxDirectCount != 0` and `count > maxDirectCount`, falls back to vanilla (used for
// HasCivic so Types::GetIndex_8 is guaranteed to remain in its direct-index regime <= 0x7ff).
inline FastBoolResult CheckPlayerBoolFastFalse(const void* self, int32_t id,
                                               size_t arrOff, size_t countOff,
                                               uint32_t maxDirectCount = 0u) noexcept {
    if (!self) return FastBoolResult::CallVanilla;
    if (id == -1) return FastBoolResult::KnownFalse;
    const auto* sb = static_cast<const uint8_t*>(self);
    const uint32_t count = *reinterpret_cast<const uint32_t*>(sb + countOff);
    if (static_cast<uint32_t>(id) >= count) return FastBoolResult::KnownFalse;
    if (maxDirectCount != 0u && count > maxDirectCount) return FastBoolResult::CallVanilla;
    const uint8_t* arr = *reinterpret_cast<const uint8_t* const*>(sb + arrOff);
    if (__builtin_expect(arr != nullptr && arr[id] == 0u, 1)) {
        return FastBoolResult::KnownFalse;
    }
    return FastBoolResult::CallVanilla;
}

}  // namespace civ6perf::core_lookup_fast
