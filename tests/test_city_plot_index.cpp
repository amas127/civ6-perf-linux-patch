// Native differential, stress, and benchmark tests for CityPlotIndex (PlotScan).

#include "modules/gamecore/plot_scan/CityPlotIndex.h"

#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

using namespace civ6perf::gamecore;

namespace {

struct FakeMap {
    static constexpr size_t kPlotStride = 0x50;
    static constexpr size_t kAttrStride = 0x28;
    static constexpr size_t kOffHandle = 0x4e;
    static constexpr size_t kOffData = 0x08;
    static constexpr size_t kOffCityId = 0x0c;
    static constexpr size_t kOffOwner = 0x1c;

    uint32_t plotCount = 0;
    std::vector<char> plots;
    std::vector<char> pool;
    uint32_t poolCount = 0;

    void Init(uint32_t nPlots) {
        plotCount = nPlots;
        plots.assign(static_cast<size_t>(nPlots) * kPlotStride, 0);
        pool.assign(static_cast<size_t>(nPlots + 16) * kAttrStride, 0);
        // Slot 0 = default unowned attributes (owner=-1, cityId=-1, live=0)
        poolCount = 1;
        pool[0] = 0;
        pool[kOffData + kOffOwner] = static_cast<char>(-1);
        int32_t neg1 = -1;
        std::memcpy(&pool[kOffData + kOffCityId], &neg1, sizeof(neg1));
    }

    char* PlotPtr(uint32_t idx) { return &plots[static_cast<size_t>(idx) * kPlotStride]; }

    // Mimics Plot::EditCityAttributes + caller writing owner/cityId AFTER return.
    void SetOwner(uint32_t idx, int8_t owner, int32_t cityId, CityPlotIndex* idxToMark) {
        char* p = PlotPtr(idx);
        uint16_t h = 0;
        std::memcpy(&h, p + kOffHandle, sizeof(h));
        if (h == 0) {
            h = static_cast<uint16_t>(poolCount++);
            std::memcpy(p + kOffHandle, &h, sizeof(h));
            char* e = &pool[static_cast<size_t>(h) * kAttrStride];
            e[0] = 0;
        }
        // Hook fires BEFORE caller mutates owner/cityId!
        if (idxToMark) idxToMark->MarkPlotDirtyPtr(p);
        char* e = &pool[static_cast<size_t>(h) * kAttrStride];
        e[kOffData + kOffOwner] = static_cast<char>(owner);
        std::memcpy(e + kOffData + kOffCityId, &cityId, sizeof(cityId));
    }

    // Mimics Plot::ClearCityAttributes (frees handle, sets attrHandle=0).
    void ClearPlot(uint32_t idx, CityPlotIndex* idxToMark) {
        char* p = PlotPtr(idx);
        uint16_t h = 0;
        std::memcpy(&h, p + kOffHandle, sizeof(h));
        if (h != 0 && h < poolCount) {
            pool[static_cast<size_t>(h) * kAttrStride] = 1;  // mark freed
        }
        uint16_t zero = 0;
        std::memcpy(p + kOffHandle, &zero, sizeof(zero));
        if (idxToMark) idxToMark->MarkPlotDirtyPtr(p);
    }

    // Exact vanilla GetPurchasedPlots scan (descending order).
    std::vector<int32_t> VanillaScan(int8_t wantOwner, int32_t wantCity) const {
        std::vector<int32_t> out;
        for (uint32_t i = plotCount; i-- > 0;) {
            const char* p = &plots[static_cast<size_t>(i) * kPlotStride];
            uint16_t h = 0;
            std::memcpy(&h, p + kOffHandle, sizeof(h));
            const char* attr = &pool[kOffData];
            if (h != 0 && h < poolCount) {
                const char* e = &pool[static_cast<size_t>(h) * kAttrStride];
                if (e[0] == 0) attr = e + kOffData;
            }
            const int8_t own = static_cast<int8_t>(attr[kOffOwner]);
            int32_t cid = -1;
            std::memcpy(&cid, attr + kOffCityId, sizeof(cid));
            if (own == wantOwner && cid == wantCity) {
                out.push_back(static_cast<int32_t>(i));
            }
        }
        return out;
    }
};

static void TestDifferentialFuzz() {
    constexpr uint32_t kPlots = 2500;
    FakeMap fm;
    fm.Init(kPlots);
    CityPlotIndex index{};
    const char* fakeMapObj = reinterpret_cast<const char*>(0x12340000ULL);

    std::mt19937 rng(0xC171075u);

    // Seed initial 60 cities across 12 players (~1200 owned tiles).
    for (uint32_t i = 0; i < 1200; ++i) {
        const uint32_t p = rng() % kPlots;
        const int8_t own = static_cast<int8_t>(rng() % 12);
        const int32_t cid = static_cast<int32_t>((rng() % 5) * 65536 + own);
        fm.SetOwner(p, own, cid, nullptr);
    }

    assert(index.Rebuild(fakeMapObj, fm.plots.data(), fm.plotCount, fm.pool.data(), fm.poolCount));

    // 4,000 mixed mutations + queries (border growth, tile swaps, city capture, razing, no-op edits, pool resets).
    uint64_t totalVerified = 0;
    for (int step = 0; step < 4000; ++step) {
        const int action = static_cast<int>(rng() % 100);
        if (action < 25) {
            // Buy / grow / capture tile (mutates owner/cityId AFTER MarkPlotDirtyPtr)
            const uint32_t p = rng() % kPlots;
            const int8_t own = static_cast<int8_t>(rng() % 12);
            const int32_t cid = static_cast<int32_t>((rng() % 5) * 65536 + own);
            fm.SetOwner(p, own, cid, &index);
        } else if (action < 32) {
            // Raze / clear tile attributes
            const uint32_t p = rng() % kPlots;
            fm.ClearPlot(p, &index);
        } else if (action < 40) {
            // No-op EditCityAttributes (caller touched worked/district flag, NOT owner/cityId)
            const uint32_t p = rng() % kPlots;
            index.MarkPlotDirtyPtr(fm.PlotPtr(p));
        } else if (action == 41) {
            // Simulate map unload / reload (ClearPool / InitPool)
            index.Invalidate();
        } else {
            // Query random city (including non-existent cities & edge owner=0, cityId=0)
            const int8_t own = (step % 17 == 0) ? 0 : static_cast<int8_t>(rng() % 14);
            const int32_t cid = (step % 17 == 0) ? 0 : static_cast<int32_t>((rng() % 6) * 65536 + own);

            if (!index.IsCleanFor(fakeMapObj, fm.plots.data(), fm.plotCount, -1, -1)) {
                assert(index.ReconcileDirty(fakeMapObj, fm.plots.data(), fm.plotCount, fm.pool.data(), fm.poolCount));
            }
            const int32_t* gotPtr = nullptr;
            uint32_t gotLen = 0;
            assert(index.Lookup(own, cid, &gotPtr, &gotLen));

            auto want = fm.VanillaScan(own, cid);
            assert(gotLen == want.size());
            for (uint32_t i = 0; i < gotLen; ++i) {
                assert(gotPtr[i] == want[i]);
                if (i > 0) assert(gotPtr[i - 1] > gotPtr[i]);  // strictly descending
            }
            ++totalVerified;
        }
    }

    index.FreeAllMemory();
    std::printf("[PASS] TestDifferentialFuzz (%llu queries verified bit-identical to vanilla)\n",
                static_cast<unsigned long long>(totalVerified));
}

static void BenchmarkHugeMap() {
    // Civ 6 Huge map: 106 x 66 = 6,996 plots, 120 cities x ~20 plots each.
    constexpr uint32_t kPlots = 106 * 66;
    FakeMap fm;
    fm.Init(kPlots);
    CityPlotIndex index{};
    const char* fakeMapObj = reinterpret_cast<const char*>(0x56780000ULL);

    std::mt19937 rng(42);
    for (uint32_t c = 0; c < 120; ++c) {
        const int8_t own = static_cast<int8_t>(c % 12);
        const int32_t cid = static_cast<int32_t>(c * 65536 + 1);
        for (int t = 0; t < 20; ++t) {
            fm.SetOwner(rng() % kPlots, own, cid, nullptr);
        }
    }
    assert(index.Rebuild(fakeMapObj, fm.plots.data(), fm.plotCount, fm.pool.data(), fm.poolCount));

    constexpr int kQueries = 5000;
    uint64_t sinkVan = 0, sinkFast = 0;

    auto t0 = std::chrono::steady_clock::now();
    for (int q = 0; q < kQueries; ++q) {
        const uint32_t c = static_cast<uint32_t>(q % 120);
        auto v = fm.VanillaScan(static_cast<int8_t>(c % 12), static_cast<int32_t>(c * 65536 + 1));
        sinkVan += v.size();
    }
    auto t1 = std::chrono::steady_clock::now();
    for (int q = 0; q < kQueries; ++q) {
        const uint32_t c = static_cast<uint32_t>(q % 120);
        const int32_t* ptr = nullptr;
        uint32_t len = 0;
        index.Lookup(static_cast<int8_t>(c % 12), static_cast<int32_t>(c * 65536 + 1), &ptr, &len);
        sinkFast += len;
    }
    auto t2 = std::chrono::steady_clock::now();
    assert(sinkVan == sinkFast);

    const double vanMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double fastMs = std::chrono::duration<double, std::milli>(t2 - t1).count();
    std::printf("[BENCH] Huge 106x66 GetPurchasedPlots (5,000 queries): directScan=%.2f ms, indexed=%.4f ms (%.1fx)\n",
                vanMs, fastMs, vanMs / std::max(fastMs, 0.0001));
    index.FreeAllMemory();
}

}  // namespace

int main() {
    TestDifferentialFuzz();
    BenchmarkHugeMap();
    return 0;
}
