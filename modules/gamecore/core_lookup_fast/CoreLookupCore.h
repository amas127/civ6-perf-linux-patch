#pragma once

// CoreLookupCore.h - Portable, lock-free, zero-allocation O(1) lookup structures for
// CoreLookupFast (GameCore_XP2_FinalRelease.dll):
//   1. CoastalLowlandIndex: O(1) plotIdx -> vector entry index for CoastalLowlandDataModel::IsFlooded
//      (0x7392e0), replacing O(N) linear scan while always reading the live isFlooded byte (+0x1a).
//   2. TechNodeIndex: O(1) tech/civic id -> vector entry index for Game::Techs::GetTechNode
//      (0x1c8b00), eliminating the O(N) fallback linear scan when begin[id].id != id (e.g. Civics).
//   3. PlayerConfigTurnCache: O(1) per-turn flat cache for immutable player configuration IDs
//      (CivLevelTypeID, CivTypeID, LeaderTypeID), eliminating repeated TypedVariantMap::FindVariant.
//
// Strictly behavior-preserving (AffectsSavedGames=0):
//   - Zero heap allocations, zero background threads, zero static destructors.
//   - Auto-rebuilds whenever underlying Firaxis vector storage pointers or turn/game change.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace civ6perf::core_lookup_fast {

static constexpr uint16_t kInvalidIdx16 = 0xFFFFu;

// O(1) plotIdx -> CoastalLowland entry index (entry stride = 0x20, plotIdx at +0x04, isFlooded at +0x1a).
// Always reads the live `isFlooded` byte from Firaxis's vector so sea-level rise / Flood Barriers
// are reflected immediately with zero staleness.
template <size_t MaxPlots = 32768>
struct CoastalLowlandIndex {
    static constexpr size_t kEntryStride = 0x20;
    static constexpr size_t kOffPlotIdx  = 0x04;
    static constexpr size_t kOffFlooded  = 0x1a;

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

    // Returns true if answered in O(1); false if caller must fall back to vanilla.
    bool Lookup(const void* self, const uint8_t* begin, const uint8_t* end,
                int32_t plotIdx, uint8_t* outFlooded) noexcept {
        if (!begin || begin >= end) {
            *outFlooded = 0;
            return true;
        }
        if (plotIdx < 0 || static_cast<size_t>(plotIdx) >= MaxPlots) {
            return false;
        }
        if (!EnsureBuilt(self, begin, end)) {
            return false;
        }
        const uint16_t idx = plotToEntry[plotIdx];
        if (idx == kInvalidIdx16) {
            *outFlooded = 0;
            return true;
        }
        *outFlooded = *(begin + static_cast<size_t>(idx) * kEntryStride + kOffFlooded);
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

}  // namespace civ6perf::core_lookup_fast
