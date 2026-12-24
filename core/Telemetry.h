#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <intrin.h>
#else
#include <chrono>
#include <thread>
#endif

namespace civ6perf {

// High-resolution monotonic clock helpers (QPC on Windows, steady_clock on POSIX).
struct Clock {
    static int64_t Frequency() {
#ifdef _WIN32
        static const int64_t freq = []() {
            LARGE_INTEGER f{};
            QueryPerformanceFrequency(&f);
            return f.QuadPart > 0 ? static_cast<int64_t>(f.QuadPart) : 1;
        }();
        return freq;
#else
        return 1000000000ll;
#endif
    }

    static int64_t Now() {
#ifdef _WIN32
        LARGE_INTEGER q{};
        QueryPerformanceCounter(&q);
        return static_cast<int64_t>(q.QuadPart);
#else
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
#endif
    }

    static double ToMs(int64_t ticks) {
        return 1000.0 * static_cast<double>(ticks) / static_cast<double>(Frequency());
    }

    static double ToNs(int64_t ticks) {
        return 1e9 * static_cast<double>(ticks) / static_cast<double>(Frequency());
    }

    static uint64_t Rdtsc() {
#if defined(_WIN32)
        return static_cast<uint64_t>(__rdtsc());
#elif defined(__x86_64__) || defined(__i386__)
        uint32_t lo = 0, hi = 0;
        __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
        return (static_cast<uint64_t>(hi) << 32) | lo;
#else
        return static_cast<uint64_t>(Now());
#endif
    }
};

// Cache-line-padded lock-free striped counters for hot multi-threaded paths.
// Uses TEB thread-ID fast read (__readgsqword(0x48)) on Win64 to avoid syscall/API overhead.
template <size_t NumCounters, size_t NumStripes = 16>
class StripedCounters {
public:
    static_assert((NumStripes & (NumStripes - 1)) == 0, "NumStripes must be power of 2");
    static_assert(NumCounters > 0 && NumCounters <= 16, "NumCounters must be in [1, 16]");

    void Reset() {
        for (auto& s : stripes_) {
            for (size_t i = 0; i < NumCounters; ++i) {
                s.v[i].store(0, std::memory_order_relaxed);
            }
        }
    }

    static inline size_t CurrentStripe() {
#if defined(_WIN64)
        return static_cast<size_t>((__readgsqword(0x48) >> 2) & (NumStripes - 1));
#else
        static thread_local size_t s_id = []() {
            static std::atomic<size_t> next{0};
            return next.fetch_add(1, std::memory_order_relaxed);
        }();
        return s_id & (NumStripes - 1);
#endif
    }

    inline void Add(size_t idx, int64_t delta) {
        stripes_[CurrentStripe()].v[idx].fetch_add(delta, std::memory_order_relaxed);
    }

    inline void AddBatch3(size_t i0, int64_t d0, size_t i1, int64_t d1, size_t i2, int64_t d2) {
        Stripe& s = stripes_[CurrentStripe()];
        s.v[i0].fetch_add(d0, std::memory_order_relaxed);
        s.v[i1].fetch_add(d1, std::memory_order_relaxed);
        if (d2 != 0) s.v[i2].fetch_add(d2, std::memory_order_relaxed);
    }

    int64_t Peek(size_t idx) const {
        int64_t sum = 0;
        for (const auto& s : stripes_) {
            sum += s.v[idx].load(std::memory_order_relaxed);
        }
        return sum;
    }

    bool Drain(int64_t out[NumCounters]) {
        bool any = false;
        for (size_t i = 0; i < NumCounters; ++i) out[i] = 0;
        for (auto& s : stripes_) {
            for (size_t i = 0; i < NumCounters; ++i) {
                const int64_t v = s.v[i].exchange(0, std::memory_order_relaxed);
                out[i] += v;
                if (v != 0) any = true;
            }
        }
        return any;
    }

private:
    struct alignas(128) Stripe {
        std::atomic<int64_t> v[NumCounters];
    };
    Stripe stripes_[NumStripes]{};
};

// Trivial-destructible (POD) thread-local batcher that coalesces hot-path increments
// before flushing into StripedCounters every `BatchSize` calls or on turn change.
// Zero TLS destructors -> safe across DLL unload/reload with long-lived TBB workers.
template <size_t BatchSize = 32>
struct PodPlotBatch {
    static_assert((BatchSize & (BatchSize - 1)) == 0 && BatchSize >= 2, "BatchSize must be power of 2");
    uint32_t generation;
    int32_t turn;
    int64_t calls;
    int64_t matched;
    int64_t ticks;

    template <size_t NumCounters, size_t NumStripes>
    inline void Record(uint32_t curGen, int32_t curTurn, bool isMatched, int64_t dtTicks,
                       StripedCounters<NumCounters, NumStripes>& dst,
                       size_t idxCalls, size_t idxTicks, size_t idxMatched) {
        if (generation != curGen) {
            generation = curGen;
            turn = curTurn;
            calls = 0;
            matched = 0;
            ticks = 0;
        } else if (turn != curTurn && calls > 0) {
            Flush(dst, idxCalls, idxTicks, idxMatched);
            turn = curTurn;
        }
        ++calls;
        ticks += dtTicks;
        if (isMatched) ++matched;
        if ((calls & static_cast<int64_t>(BatchSize - 1)) == 0) {
            Flush(dst, idxCalls, idxTicks, idxMatched);
        }
    }

    template <size_t NumCounters, size_t NumStripes>
    inline void Flush(StripedCounters<NumCounters, NumStripes>& dst,
                      size_t idxCalls, size_t idxTicks, size_t idxMatched) {
        if (calls == 0) return;
        dst.AddBatch3(idxCalls, calls, idxTicks, ticks, idxMatched, matched);
        calls = 0;
        matched = 0;
        ticks = 0;
    }
};

}  // namespace civ6perf
