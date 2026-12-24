#pragma once

// Portable LRU read-ahead block pool for read-only FileIStream handles.
// Used during full .Civ6Save unserialization and serialized stream reads (strictly scoped
// to FileIStream::Read; invalidated immediately via HookMux on Platform::File::Close).
// Compiles natively on Linux (unit tests) and Win64.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace civ6perf::savelist {

struct ReadPoolStats {
    uint64_t appReads = 0;
    uint64_t cacheHits = 0;
    uint64_t diskRefills = 0;
    uint64_t directBypasses = 0;
    uint64_t evictions = 0;
    uint64_t invalidations = 0;
    uint64_t staleHandleDrops = 0;
    uint64_t bytesServed = 0;
};

template <size_t MaxSlots = 8>
class ReadAheadPool {
public:
    ReadAheadPool() = default;
    ~ReadAheadPool() { FreeAll(); }

    ReadAheadPool(const ReadAheadPool&) = delete;
    ReadAheadPool& operator=(const ReadAheadPool&) = delete;

    void Configure(size_t blockSize, size_t maxSmallRead = 16 * 1024) {
        if (blockSize < 16 * 1024) blockSize = 16 * 1024;
        if (blockSize > 512 * 1024) blockSize = 512 * 1024;
        if (maxSmallRead > blockSize / 2) maxSmallRead = blockSize / 2;
        blockSize_ = blockSize;
        maxSmallRead_ = maxSmallRead;
    }

    size_t BlockSize() const { return blockSize_; }
    size_t MaxSmallRead() const { return maxSmallRead_; }
    const ReadPoolStats& Stats() const { return stats_; }

    // Serve a read of `length` bytes at `offset` for `(fileKey, handleKey)` into `dst`.
    // - fetchBlock(offset, blockSize, buf, &got) -> returns 0 on success
    // - directRead(offset, length, dst, &got)    -> returns 0 on success (fallback/bypass)
    // Sets `*servedFromCache = true` when answered from cache (so caller updates GameFile::position).
    template <typename FetchBlockFn, typename DirectReadFn>
    uint32_t Read(const void* fileKey, uintptr_t handleKey, uint64_t offset, uint64_t length,
                  void* dst, uint64_t* outGot, bool* servedFromCache,
                  FetchBlockFn&& fetchBlock, DirectReadFn&& directRead) {
        *servedFromCache = false;
        ++stats_.appReads;

        if (!fileKey || !dst || length == 0 || length > maxSmallRead_) {
            ++stats_.directBypasses;
            return directRead(offset, length, dst, outGot);
        }

        Slot* s = FindOrAcquire(fileKey, handleKey);
        if (!s || !s->buf) {
            ++stats_.directBypasses;
            return directRead(offset, length, dst, outGot);
        }
        s->lastUse = ++clock_;

        // Fast hit: requested range lies completely within the cached block window.
        if (s->valid && offset >= s->start && (offset - s->start) + length <= s->size) {
            memcpy(dst, s->buf + (offset - s->start), static_cast<size_t>(length));
            if (outGot) *outGot = length;
            ++stats_.cacheHits;
            stats_.bytesServed += length;
            *servedFromCache = true;
            return 0;
        }

        // Known EOF short-circuit: previous refill returned a short block (< blockSize_),
        // so reading past s->start + s->size hits EOF — forward directly without redundant refill.
        if (s->valid && s->size < blockSize_ && offset >= s->start && offset <= s->start + s->size) {
            ++stats_.directBypasses;
            return directRead(offset, length, dst, outGot);
        }

        // Cache miss: refill one contiguous block starting at `offset`.
        uint64_t got = 0;
        ++stats_.diskRefills;
        s->valid = false;
        s->start = offset;
        s->size = 0;
        const uint32_t rc = fetchBlock(offset, blockSize_, s->buf, &got);
        if (rc == 0 && got > 0 && got <= blockSize_) {
            s->size = static_cast<size_t>(got);
            s->valid = true;
        }

        // If full request fits in the newly refilled block, serve it directly.
        if (s->valid && length <= s->size) {
            memcpy(dst, s->buf, static_cast<size_t>(length));
            if (outGot) *outGot = length;
            stats_.bytesServed += length;
            *servedFromCache = true;
            return 0;
        }

        // Partial EOF or I/O error: delegate to exact vanilla directRead for 100% identical semantics.
        ++stats_.directBypasses;
        return directRead(offset, length, dst, outGot);
    }

    // Invalidate cached window for `fileKey` (invoked on Platform::File::Close).
    bool Invalidate(const void* fileKey) {
        if (!fileKey) return false;
        for (size_t i = 0; i < MaxSlots; ++i) {
            if (slots_[i].inUse && slots_[i].fileKey == fileKey) {
                slots_[i].inUse = false;
                slots_[i].valid = false;
                slots_[i].fileKey = nullptr;
                slots_[i].handleKey = 0;
                slots_[i].size = 0;
                ++stats_.invalidations;
                return true;
            }
        }
        return false;
    }

    void FreeAll() {
        for (size_t i = 0; i < MaxSlots; ++i) {
            free(slots_[i].buf);
            slots_[i] = Slot{};
        }
    }

    size_t ActiveSlots() const {
        size_t n = 0;
        for (size_t i = 0; i < MaxSlots; ++i) {
            if (slots_[i].inUse) ++n;
        }
        return n;
    }

private:
    struct Slot {
        const void* fileKey = nullptr;
        uintptr_t handleKey = 0;
        unsigned char* buf = nullptr;
        size_t cap = 0;
        uint64_t start = 0;
        size_t size = 0;
        uint64_t lastUse = 0;
        bool inUse = false;
        bool valid = false;
    };

    Slot* FindOrAcquire(const void* fileKey, uintptr_t handleKey) {
        // 1. Existing slot for this fileKey
        for (size_t i = 0; i < MaxSlots; ++i) {
            if (slots_[i].inUse && slots_[i].fileKey == fileKey) {
                if (slots_[i].handleKey != handleKey) {
                    // GameFile memory reused for a different OS handle without Close!
                    slots_[i].handleKey = handleKey;
                    slots_[i].valid = false;
                    slots_[i].size = 0;
                    ++stats_.staleHandleDrops;
                }
                if (EnsureBuf(slots_[i])) return &slots_[i];
                return nullptr;
            }
        }

        // 2. Free slot
        Slot* victim = nullptr;
        for (size_t i = 0; i < MaxSlots; ++i) {
            if (!slots_[i].inUse) {
                victim = &slots_[i];
                break;
            }
        }

        // 3. LRU eviction if pool is full
        if (!victim) {
            victim = &slots_[0];
            for (size_t i = 1; i < MaxSlots; ++i) {
                if (slots_[i].lastUse < victim->lastUse) victim = &slots_[i];
            }
            ++stats_.evictions;
        }

        if (!EnsureBuf(*victim)) return nullptr;
        victim->fileKey = fileKey;
        victim->handleKey = handleKey;
        victim->start = 0;
        victim->size = 0;
        victim->inUse = true;
        victim->valid = false;
        return victim;
    }

    bool EnsureBuf(Slot& s) {
        if (s.buf && s.cap == blockSize_) return true;
        free(s.buf);
        s.buf = static_cast<unsigned char*>(malloc(blockSize_));
        if (!s.buf) {
            s.cap = 0;
            return false;
        }
        s.cap = blockSize_;
        s.valid = false;
        s.size = 0;
        return true;
    }

    size_t blockSize_ = 128 * 1024;
    size_t maxSmallRead_ = 16 * 1024;
    uint64_t clock_ = 0;
    Slot slots_[MaxSlots]{};
    ReadPoolStats stats_{};
};

}  // namespace civ6perf::savelist
