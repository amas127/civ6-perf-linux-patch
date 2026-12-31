#pragma once

// Portable O(city_plots) inverted index for Map::CityPlots::GetPurchasedPlots.
//
// Replaces O(W * H) full-map plot scans (~6,996 plots = 560 KiB) across all 24
// callers of GetPurchasedPlots (including GameEffects multi-city loops, AI city
// evaluation, yield updates, and resource scans) with an O(1) lookup + O(city_plots)
// descending-order copy (~15-36 plot indices).
//
// Mutation completeness (verified on GameCore_XP2_FinalRelease.dll):
//   Every write to CityAttributes::owner (+0x1c) / cityId (+0x0c) or plot->attrHandle
//   (+0x4e) passes through:
//     - Plot::EditCityAttributes  (0x05ee60) -> MarkPlotDirtyPtr(plot)
//     - Plot::ClearCityAttributes (0x05eca0) -> MarkPlotDirtyPtr(plot)
//     - Map::CityPlots::ClearPool (0x04bea0) -> Invalidate()
//     - Map::CityPlots::InitPool  (0x04c390) -> Invalidate()
//
// Because callers mutate CityAttributes fields AFTER EditCityAttributes returns,
// MarkPlotDirtyPtr only records the plot index; the actual (owner, cityId) diff is
// reconciled lazily on the next GetPurchasedPlots query.
//
// Zero static destructors (trivially destructible), zero OS threads.

#include "civ6_xp2_abi/GameCoreXP2Abi.h"
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace civ6perf::gamecore {

struct CityPlotIndexConfig {
    size_t plotStride        = civ6_xp2_abi::plot::kStride;
    size_t offPlotAttrHandle = civ6_xp2_abi::plot::kAttrHandle;
    size_t attrPoolStride    = civ6_xp2_abi::city_attr::kPoolStride;
    size_t offAttrPoolData   = civ6_xp2_abi::city_attr::kPoolDataOff;
    size_t offAttrCityId     = civ6_xp2_abi::city_attr::kCityId;
    size_t offAttrOwner      = civ6_xp2_abi::city_attr::kOwner;
};

struct CityPlotIndex {
    struct Bucket {
        uint8_t state = 0;  // 0=empty, 1=live, 2=tombstone
        int8_t owner = -1;
        uint16_t pad = 0;
        int32_t cityId = -1;
        int32_t* plots = nullptr;  // strict descending order (matches vanilla GetPurchasedPlots)
        uint32_t count = 0;
        uint32_t cap = 0;
    };

    const char* mapPtr = nullptr;
    const char* plotsPtr = nullptr;
    uint32_t plotCount = 0;
    bool built = false;

    int8_t defOwner = -1;
    int32_t defCity = -1;

    int8_t* plotOwner = nullptr;
    int32_t* plotCity = nullptr;
    uint8_t* dirtyMark = nullptr;
    uint32_t* dirtyList = nullptr;
    uint32_t dirtyCount = 0;

    Bucket* buckets = nullptr;
    uint32_t bucketCap = 0;   // power of 2
    uint32_t bucketUsed = 0;  // live + tombstones
    uint32_t bucketLive = 0;

    static uint32_t HashCity(int8_t owner, int32_t cityId) noexcept {
        uint64_t k = (static_cast<uint64_t>(static_cast<uint8_t>(owner)) << 32) |
                     static_cast<uint32_t>(cityId);
        k ^= k >> 33;
        k *= 0xff51afd7ed558ccdULL;
        k ^= k >> 33;
        return static_cast<uint32_t>(k);
    }

    bool MatchesMap(const char* map, const char* plots, uint32_t count,
                    int8_t curDefOwner, int32_t curDefCity) const noexcept {
        return built && mapPtr == map && plotsPtr == plots && plotCount == count &&
               defOwner == curDefOwner && defCity == curDefCity;
    }

    bool IsCleanFor(const char* map, const char* plots, uint32_t count,
                    int8_t curDefOwner, int32_t curDefCity) const noexcept {
        return dirtyCount == 0 && MatchesMap(map, plots, count, curDefOwner, curDefCity);
    }

    void Invalidate() noexcept {
        built = false;
        dirtyCount = 0;
    }

    // Called under exclusive lock (or single-threaded) when Plot::EditCityAttributes or
    // Plot::ClearCityAttributes runs.
    void MarkPlotDirtyPtr(const void* plotPtr, size_t plotStride = civ6_xp2_abi::plot::kStride) noexcept {
        if (!built || !plotPtr || !plotsPtr || plotCount == 0) return;
        const auto p = reinterpret_cast<uintptr_t>(plotPtr);
        const auto base = reinterpret_cast<uintptr_t>(plotsPtr);
        if (p < base) {
            built = false;
            return;
        }
        const uintptr_t diff = p - base;
        const uintptr_t idx = diff / plotStride;
        if (idx >= plotCount || (diff % plotStride) != 0) {
            built = false;
            return;
        }
        const uint32_t u = static_cast<uint32_t>(idx);
        if (!dirtyMark[u]) {
            dirtyMark[u] = 1;
            dirtyList[dirtyCount++] = u;
        }
    }

    // Full O(plotCount) build (descending order guarantees every bucket is already sorted).
    bool Rebuild(const char* map, const char* plots, uint32_t count,
                 const char* pool, uint32_t poolCount,
                 const CityPlotIndexConfig& cfg = {}) noexcept {
        built = false;
        dirtyCount = 0;
        if (!map || !plots || !pool || poolCount == 0 || count == 0) return false;

        if (!EnsurePlotArrays(count)) return false;
        ClearBuckets();
        if (!EnsureBucketCap(256)) return false;

        const char* defAttr = pool + cfg.offAttrPoolData;
        defOwner = static_cast<int8_t>(defAttr[cfg.offAttrOwner]);
        defCity = *reinterpret_cast<const int32_t*>(defAttr + cfg.offAttrCityId);

        std::memset(dirtyMark, 0, count);

        // Scan descending: plots pushed into each bucket are automatically strictly descending!
        const char* p = plots + static_cast<size_t>(count) * cfg.plotStride;
        for (uint32_t i = count; i-- > 0;) {
            p -= cfg.plotStride;
            int8_t own = defOwner;
            int32_t cid = defCity;
            const uint16_t h = *reinterpret_cast<const uint16_t*>(p + cfg.offPlotAttrHandle);
            if (h != 0 && h < poolCount) {
                const char* e = pool + static_cast<size_t>(h) * cfg.attrPoolStride;
                if (e[0] == 0) {
                    own = static_cast<int8_t>(e[cfg.offAttrPoolData + cfg.offAttrOwner]);
                    cid = *reinterpret_cast<const int32_t*>(e + cfg.offAttrPoolData + cfg.offAttrCityId);
                }
            }
            plotOwner[i] = own;
            plotCity[i] = cid;
            if (own != defOwner || cid != defCity) {
                Bucket* b = FindOrInsertBucket(own, cid);
                if (!b || !BucketAppend(b, static_cast<int32_t>(i))) {
                    built = false;
                    return false;
                }
            }
        }

        mapPtr = map;
        plotsPtr = plots;
        plotCount = count;
        built = true;
        return true;
    }

    // Lazily reconciles only plots touched since the last query.
    // Returns false if a full Rebuild is required.
    bool ReconcileDirty(const char* map, const char* plots, uint32_t count,
                        const char* pool, uint32_t poolCount,
                        uint32_t* outReconciled = nullptr,
                        uint32_t* outMoved = nullptr,
                        const CityPlotIndexConfig& cfg = {}) noexcept {
        if (!pool || poolCount == 0) return false;
        const char* defAttr = pool + cfg.offAttrPoolData;
        const int8_t curDefOwner = static_cast<int8_t>(defAttr[cfg.offAttrOwner]);
        const int32_t curDefCity = *reinterpret_cast<const int32_t*>(defAttr + cfg.offAttrCityId);
        if (!MatchesMap(map, plots, count, curDefOwner, curDefCity)) {
            return Rebuild(map, plots, count, pool, poolCount, cfg);
        }

        const uint32_t n = dirtyCount;
        uint32_t moved = 0;
        for (uint32_t k = 0; k < n; ++k) {
            const uint32_t idx = dirtyList[k];
            dirtyMark[idx] = 0;
            const char* p = plots + static_cast<size_t>(idx) * cfg.plotStride;
            int8_t newOwn = defOwner;
            int32_t newCid = defCity;
            const uint16_t h = *reinterpret_cast<const uint16_t*>(p + cfg.offPlotAttrHandle);
            if (h != 0 && h < poolCount) {
                const char* e = pool + static_cast<size_t>(h) * cfg.attrPoolStride;
                if (e[0] == 0) {
                    newOwn = static_cast<int8_t>(e[cfg.offAttrPoolData + cfg.offAttrOwner]);
                    newCid = *reinterpret_cast<const int32_t*>(e + cfg.offAttrPoolData + cfg.offAttrCityId);
                }
            }

            const int8_t oldOwn = plotOwner[idx];
            const int32_t oldCid = plotCity[idx];
            if (oldOwn == newOwn && oldCid == newCid) {
                continue;
            }

            if (oldOwn != defOwner || oldCid != defCity) {
                if (Bucket* ob = FindBucket(oldOwn, oldCid)) {
                    BucketRemoveDesc(ob, static_cast<int32_t>(idx));
                    if (ob->count == 0) {
                        std::free(ob->plots);
                        ob->plots = nullptr;
                        ob->cap = 0;
                        ob->state = 2;  // tombstone: reused by FindOrInsertBucket & compacted by EnsureBucketCap
                        if (bucketLive > 0) --bucketLive;
                    }
                }
            }
            if (newOwn != defOwner || newCid != defCity) {
                Bucket* nb = FindOrInsertBucket(newOwn, newCid);
                if (!nb || !BucketInsertDesc(nb, static_cast<int32_t>(idx))) {
                    built = false;
                    dirtyCount = 0;
                    return false;
                }
            }
            plotOwner[idx] = newOwn;
            plotCity[idx] = newCid;
            ++moved;
        }
        dirtyCount = 0;
        if (outReconciled) *outReconciled = n;
        if (outMoved) *outMoved = moved;
        return true;
    }

    // O(1) lookup of descending plot indices for (owner, cityId).
    // Valid whenever (owner, cityId) != (defOwner, defCity).
    bool Lookup(int8_t owner, int32_t cityId, const int32_t** outPlots, uint32_t* outCount) const noexcept {
        const Bucket* b = FindBucket(owner, cityId);
        if (!b || b->count == 0) {
            *outPlots = nullptr;
            *outCount = 0;
            return true;
        }
        *outPlots = b->plots;
        *outCount = b->count;
        return true;
    }

    void FreeAllMemory() noexcept {
        ClearBuckets();
        std::free(buckets);
        buckets = nullptr;
        bucketCap = 0;
        std::free(plotOwner);
        std::free(plotCity);
        std::free(dirtyMark);
        std::free(dirtyList);
        plotOwner = nullptr;
        plotCity = nullptr;
        dirtyMark = nullptr;
        dirtyList = nullptr;
        plotCount = 0;
        dirtyCount = 0;
        built = false;
        mapPtr = nullptr;
        plotsPtr = nullptr;
    }

private:
    bool EnsurePlotArrays(uint32_t count) noexcept {
        if (count <= plotCount && plotOwner && plotCity && dirtyMark && dirtyList) {
            return true;
        }
        std::free(plotOwner);
        std::free(plotCity);
        std::free(dirtyMark);
        std::free(dirtyList);
        plotOwner = static_cast<int8_t*>(std::malloc(count * sizeof(int8_t)));
        plotCity  = static_cast<int32_t*>(std::malloc(count * sizeof(int32_t)));
        dirtyMark = static_cast<uint8_t*>(std::malloc(count * sizeof(uint8_t)));
        dirtyList = static_cast<uint32_t*>(std::malloc(count * sizeof(uint32_t)));
        if (!plotOwner || !plotCity || !dirtyMark || !dirtyList) {
            std::free(plotOwner);
            std::free(plotCity);
            std::free(dirtyMark);
            std::free(dirtyList);
            plotOwner = nullptr;
            plotCity = nullptr;
            dirtyMark = nullptr;
            dirtyList = nullptr;
            plotCount = 0;
            return false;
        }
        plotCount = count;
        return true;
    }

    void ClearBuckets() noexcept {
        if (buckets) {
            for (uint32_t i = 0; i < bucketCap; ++i) {
                if (buckets[i].plots) {
                    std::free(buckets[i].plots);
                    buckets[i].plots = nullptr;
                }
                buckets[i].state = 0;
                buckets[i].count = 0;
                buckets[i].cap = 0;
            }
        }
        bucketUsed = 0;
        bucketLive = 0;
    }

    bool EnsureBucketCap(uint32_t minCap) noexcept {
        if (bucketCap >= minCap && (bucketUsed + 1) * 10 < bucketCap * 7) {
            return true;
        }
        uint32_t nextCap = bucketCap ? bucketCap : 256;
        while (nextCap < minCap || (bucketLive + 1) * 10 >= nextCap * 7) {
            nextCap *= 2;
        }
        auto* nb = static_cast<Bucket*>(std::calloc(nextCap, sizeof(Bucket)));
        if (!nb) return false;
        const uint32_t mask = nextCap - 1;
        uint32_t live = 0;
        if (buckets) {
            for (uint32_t i = 0; i < bucketCap; ++i) {
                Bucket& old = buckets[i];
                if (old.state != 1) continue;
                if (old.count == 0) {
                    std::free(old.plots);
                    continue;
                }
                uint32_t slot = HashCity(old.owner, old.cityId) & mask;
                while (nb[slot].state == 1) slot = (slot + 1) & mask;
                nb[slot] = old;
                ++live;
            }
            std::free(buckets);
        }
        buckets = nb;
        bucketCap = nextCap;
        bucketUsed = live;
        bucketLive = live;
        return true;
    }

    Bucket* FindBucket(int8_t owner, int32_t cityId) const noexcept {
        if (!buckets || bucketCap == 0) return nullptr;
        const uint32_t mask = bucketCap - 1;
        uint32_t slot = HashCity(owner, cityId) & mask;
        for (uint32_t probe = 0; probe < bucketCap; ++probe) {
            Bucket& b = buckets[slot];
            if (b.state == 0) return nullptr;
            if (b.state == 1 && b.owner == owner && b.cityId == cityId) return &b;
            slot = (slot + 1) & mask;
        }
        return nullptr;
    }

    Bucket* FindOrInsertBucket(int8_t owner, int32_t cityId) noexcept {
        if (!EnsureBucketCap(bucketCap ? bucketCap : 256)) return nullptr;
        const uint32_t mask = bucketCap - 1;
        uint32_t slot = HashCity(owner, cityId) & mask;
        uint32_t firstTomb = UINT32_MAX;
        for (uint32_t probe = 0; probe < bucketCap; ++probe) {
            Bucket& b = buckets[slot];
            if (b.state == 0) {
                uint32_t dst = (firstTomb != UINT32_MAX) ? firstTomb : slot;
                if (firstTomb == UINT32_MAX) ++bucketUsed;
                ++bucketLive;
                Bucket& nb = buckets[dst];
                nb.state = 1;
                nb.owner = owner;
                nb.cityId = cityId;
                nb.plots = nullptr;
                nb.count = 0;
                nb.cap = 0;
                return &nb;
            }
            if (b.state == 1 && b.owner == owner && b.cityId == cityId) return &b;
            if (b.state == 2 && firstTomb == UINT32_MAX) firstTomb = slot;
            slot = (slot + 1) & mask;
        }
        return nullptr;
    }

    static bool BucketEnsureCap(Bucket* b, uint32_t need) noexcept {
        if (need <= b->cap) return true;
        uint32_t nextCap = b->cap ? (b->cap * 2) : 16;
        while (nextCap < need) nextCap *= 2;
        auto* np = static_cast<int32_t*>(std::malloc(nextCap * sizeof(int32_t)));
        if (!np) return false;
        if (b->count > 0) {
            std::memcpy(np, b->plots, b->count * sizeof(int32_t));
        }
        std::free(b->plots);
        b->plots = np;
        b->cap = nextCap;
        return true;
    }

    static bool BucketAppend(Bucket* b, int32_t plotIdx) noexcept {
        if (!BucketEnsureCap(b, b->count + 1)) return false;
        b->plots[b->count++] = plotIdx;
        return true;
    }

    // Insert `plotIdx` maintaining strict descending order (duplicate-safe).
    static bool BucketInsertDesc(Bucket* b, int32_t plotIdx) noexcept {
        uint32_t lo = 0, hi = b->count;
        while (lo < hi) {
            const uint32_t mid = lo + ((hi - lo) >> 1);
            if (b->plots[mid] > plotIdx) lo = mid + 1;
            else hi = mid;
        }
        if (lo < b->count && b->plots[lo] == plotIdx) return true;
        if (!BucketEnsureCap(b, b->count + 1)) return false;
        if (lo < b->count) {
            std::memmove(b->plots + lo + 1, b->plots + lo, (b->count - lo) * sizeof(int32_t));
        }
        b->plots[lo] = plotIdx;
        ++b->count;
        return true;
    }

    static void BucketRemoveDesc(Bucket* b, int32_t plotIdx) noexcept {
        uint32_t lo = 0, hi = b->count;
        while (lo < hi) {
            const uint32_t mid = lo + ((hi - lo) >> 1);
            if (b->plots[mid] > plotIdx) lo = mid + 1;
            else hi = mid;
        }
        if (lo < b->count && b->plots[lo] == plotIdx) {
            const uint32_t rem = b->count - lo - 1;
            if (rem > 0) {
                std::memmove(b->plots + lo, b->plots + lo + 1, rem * sizeof(int32_t));
            }
            --b->count;
        }
    }
};

}  // namespace civ6perf::gamecore
