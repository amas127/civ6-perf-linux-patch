#pragma once

// Portable lock-free profiler statistics, category filter, and Top-N hotspot ranking.
// Zero Windows dependencies so it is exhaustively unit-tested natively via ctest.

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace civ6perf::profiler {

inline constexpr uint32_t kProbeFlagNone      = 0;
inline constexpr uint32_t kProbeFlagTurnEnd   = 1u << 0;
inline constexpr uint32_t kProbeFlagPathSig   = 1u << 1;
inline constexpr uint32_t kProbeFlagAiControl = 1u << 2;

inline constexpr bool ShouldSkipProbeForYield(uint32_t flags, bool yieldAiControl) noexcept {
    return yieldAiControl && ((flags & kProbeFlagAiControl) != 0u);
}

// Case-insensitive CSV group matcher (supports "*", "all", whitespace around commas).
inline bool MatchesGroup(const char* csv, const char* group) {
    if (!csv || !group || *group == '\0') return false;
    const size_t glen = std::strlen(group);
    const char* p = csv;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t' || *p == ',') ++p;
        if (*p == '\0') break;
        const char* start = p;
        while (*p != '\0' && *p != ',') ++p;
        const char* end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) --end;
        const size_t tokLen = static_cast<size_t>(end - start);
        if (tokLen == 1 && start[0] == '*') return true;
        if (tokLen == 3 &&
            std::tolower(static_cast<unsigned char>(start[0])) == 'a' &&
            std::tolower(static_cast<unsigned char>(start[1])) == 'l' &&
            std::tolower(static_cast<unsigned char>(start[2])) == 'l') {
            return true;
        }
        if (tokLen == glen) {
            bool eq = true;
            for (size_t i = 0; i < glen; ++i) {
                if (std::tolower(static_cast<unsigned char>(start[i])) !=
                    std::tolower(static_cast<unsigned char>(group[i]))) {
                    eq = false;
                    break;
                }
            }
            if (eq) return true;
        }
    }
    return false;
}

struct ProbeCounter {
    std::atomic<uint64_t> totalCalls{0};
    std::atomic<uint64_t> totalTicks{0};
    std::atomic<uint64_t> maxTicks{0};
    std::atomic<uint64_t> turnCalls{0};
    std::atomic<uint64_t> turnTicks{0};

    void Record(uint64_t ticks) {
        totalCalls.fetch_add(1, std::memory_order_relaxed);
        totalTicks.fetch_add(ticks, std::memory_order_relaxed);
        turnCalls.fetch_add(1, std::memory_order_relaxed);
        turnTicks.fetch_add(ticks, std::memory_order_relaxed);
        uint64_t prev = maxTicks.load(std::memory_order_relaxed);
        while (ticks > prev &&
               !maxTicks.compare_exchange_weak(prev, ticks, std::memory_order_relaxed)) {
        }
    }

    void Reset() {
        totalCalls.store(0, std::memory_order_relaxed);
        totalTicks.store(0, std::memory_order_relaxed);
        maxTicks.store(0, std::memory_order_relaxed);
        turnCalls.store(0, std::memory_order_relaxed);
        turnTicks.store(0, std::memory_order_relaxed);
    }
};

struct HotspotEntry {
    size_t index = 0;
    uint64_t calls = 0;
    uint64_t ticks = 0;
    uint64_t maxTicks = 0;
    double ms = 0.0;
    double maxMs = 0.0;
};

template <size_t MaxProbes>
class ProfilerAggregator {
public:
    void ResetAll() {
        for (auto& c : counters_) c.Reset();
    }

    void Record(size_t idx, uint64_t ticks) {
        if (idx < MaxProbes) counters_[idx].Record(ticks);
    }

    // Atomically snapshots & resets per-turn counters and returns up to `maxOut` entries
    // sorted descending by ticks (only entries with calls > 0).
    size_t SnapshotTurnTop(size_t activeCount, double ticksToMs, HotspotEntry* out, size_t maxOut) {
        const size_t n = std::min(activeCount, MaxProbes);
        std::array<HotspotEntry, MaxProbes> buf{};
        size_t found = 0;
        for (size_t i = 0; i < n; ++i) {
            const uint64_t calls = counters_[i].turnCalls.exchange(0, std::memory_order_relaxed);
            const uint64_t ticks = counters_[i].turnTicks.exchange(0, std::memory_order_relaxed);
            if (calls == 0) continue;
            buf[found++] = HotspotEntry{i, calls, ticks, 0, static_cast<double>(ticks) * ticksToMs, 0.0};
        }
        return SortAndCopy(buf.data(), found, out, maxOut);
    }

    // Snapshots cumulative counters without resetting and returns up to `maxOut` entries
    // sorted descending by total ticks.
    size_t SnapshotTotalTop(size_t activeCount, double ticksToMs, HotspotEntry* out, size_t maxOut) const {
        const size_t n = std::min(activeCount, MaxProbes);
        std::array<HotspotEntry, MaxProbes> buf{};
        size_t found = 0;
        for (size_t i = 0; i < n; ++i) {
            const uint64_t calls = counters_[i].totalCalls.load(std::memory_order_relaxed);
            if (calls == 0) continue;
            const uint64_t ticks = counters_[i].totalTicks.load(std::memory_order_relaxed);
            const uint64_t mx = counters_[i].maxTicks.load(std::memory_order_relaxed);
            buf[found++] = HotspotEntry{
                i, calls, ticks, mx,
                static_cast<double>(ticks) * ticksToMs,
                static_cast<double>(mx) * ticksToMs,
            };
        }
        return SortAndCopy(buf.data(), found, out, maxOut);
    }

private:
    static size_t SortAndCopy(HotspotEntry* buf, size_t found, HotspotEntry* out, size_t maxOut) {
        auto better = [](const HotspotEntry& a, const HotspotEntry& b) {
            if (a.ticks != b.ticks) return a.ticks > b.ticks;
            if (a.calls != b.calls) return a.calls > b.calls;
            return a.index < b.index;
        };
        for (size_t i = 1; i < found; ++i) {
            const HotspotEntry key = buf[i];
            size_t j = i;
            while (j > 0 && better(key, buf[j - 1])) {
                buf[j] = buf[j - 1];
                --j;
            }
            buf[j] = key;
        }
        const size_t k = std::min(found, maxOut);
        for (size_t i = 0; i < k; ++i) out[i] = buf[i];
        return k;
    }

    std::array<ProbeCounter, MaxProbes> counters_{};
};

}  // namespace civ6perf::profiler
