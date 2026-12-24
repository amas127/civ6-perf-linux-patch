#pragma once

// Portable core buffering primitives for SaveFast (tested natively on Linux via ctest).
//
// 1. ZlibWriteCoalescer:
//    Batches millions of tiny (1-8 byte) ZlibOStream::Write calls into large contiguous
//    blocks (default 64 KiB) before handing them to deflate(), cutting per-field
//    MemoryBuffer/virtual/deflate overhead while preserving exact byte order.
//
// 2. ZlibReadAheadBuffer:
//    Decompresses already-fetched compressed chunks into a 64 KiB read-ahead buffer.
//    CRITICAL INVARIANT (Zero-Over-Read):
//    Never requests a new compressed chunk from the underlying stream unless BOTH the
//    decompressed read-ahead buffer is completely empty AND the caller still demands
//    > 0 uncompressed bytes. This guarantees the underlying FileIStream cursor ends at
//    the exact same byte offset as vanilla even for Z_SYNC_FLUSH-terminated streams
//    followed by trailing non-zlib sections in .Civ6Save files.

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace civ6perf::savefast {

// Inline small-copy helper tailored for GameCore::Serialize's 1/2/4/8-byte field writes/reads
// (average ~3.64 bytes/call across ~10M calls/save). Avoids out-of-line CRT memcpy calls.
inline void FastCopySmall(uint8_t* __restrict dst, const uint8_t* __restrict src, size_t len) noexcept {
    if (__builtin_expect(len == 4, 1)) {
        std::memcpy(dst, src, 4);
        return;
    }
    if (len == 1) {
        dst[0] = src[0];
        return;
    }
    if (len == 2) {
        std::memcpy(dst, src, 2);
        return;
    }
    if (len == 8) {
        std::memcpy(dst, src, 8);
        return;
    }
    if (len <= 16) {
        // Overlapping two-word copy for 9..16, or 4-byte + tail for 3/5/6/7.
        if (len >= 8) {
            std::memcpy(dst, src, 8);
            std::memcpy(dst + len - 8, src + len - 8, 8);
        } else if (len >= 4) {
            std::memcpy(dst, src, 4);
            std::memcpy(dst + len - 4, src + len - 4, 4);
        } else if (len == 3) {
            std::memcpy(dst, src, 2);
            dst[2] = src[2];
        }
        return;
    }
    std::memcpy(dst, src, len);
}

class ZlibWriteCoalescer {
public:
    ZlibWriteCoalescer() = default;
    ~ZlibWriteCoalescer() { ReleaseMemory(); }

    ZlibWriteCoalescer(const ZlibWriteCoalescer&) = delete;
    ZlibWriteCoalescer& operator=(const ZlibWriteCoalescer&) = delete;

    bool EnsureCapacity(size_t cap) {
        if (cap == 0) return false;
        if (buf_ && cap_ >= cap) return true;
        uint8_t* p = static_cast<uint8_t*>(std::malloc(cap));
        if (!p) return false;
        if (buf_) {
            if (used_ > 0) std::memcpy(p, buf_, used_);
            std::free(buf_);
        }
        buf_ = p;
        cap_ = cap;
        return true;
    }

    void ReleaseMemory() {
        if (buf_) {
            std::free(buf_);
            buf_ = nullptr;
        }
        cap_ = 0;
        used_ = 0;
        ResetStats();
    }

    void Reset() {
        used_ = 0;
        ResetStats();
    }

    void ResetStats() {
        appWrites_ = 0;
        flushes_ = 0;
        totalBytes_ = 0;
    }

    size_t Used() const { return used_; }
    size_t Capacity() const { return cap_; }
    uint64_t AppWrites() const { return appWrites_; }
    uint64_t Flushes() const { return flushes_; }
    uint64_t TotalBytes() const { return totalBytes_; }

    // Zero-flush leaf fast path: succeeds if [src, src+len) fits in the current staging buffer.
    // Returns false when a flush or large pass-through is required.
    inline bool TryWriteFast(const void* src, size_t len) noexcept {
        if (__builtin_expect(!src || len == 0, 0)) return true;
        const size_t u = used_;
        if (__builtin_expect(len > cap_ - u, 0)) return false;
        FastCopySmall(buf_ + u, static_cast<const uint8_t*>(src), len);
        used_ = u + len;
        ++appWrites_;
        totalBytes_ += len;
        return true;
    }

    // Appends [src, src+len). Calls flushFn(const void* data, size_t n) -> uint32_t (0 = ok)
    // whenever the staging buffer fills or on direct pass-through for large writes.
    template <typename FlushFn>
    uint32_t Write(const void* src, size_t len, FlushFn&& flushFn) {
        if (!src || len == 0) return 0;
        ++appWrites_;
        totalBytes_ += len;

        const uint8_t* p = static_cast<const uint8_t*>(src);

        // Fast path: fits directly in buffer.
        if (used_ + len <= cap_) {
            FastCopySmall(buf_ + used_, p, len);
            used_ += len;
            return 0;
        }

        // Fill the remaining tail of the buffer and flush one full cap_ block if we have
        // partial data buffered and the incoming write is smaller than cap_.
        if (used_ > 0 && len < cap_) {
            const size_t space = cap_ - used_;
            std::memcpy(buf_ + used_, p, space);
            used_ = 0;
            ++flushes_;
            const uint32_t rc = flushFn(buf_, cap_);
            if (rc != 0) return rc;
            p += space;
            len -= space;
            if (len > 0) {
                std::memcpy(buf_, p, len);
                used_ = len;
            }
            return 0;
        }

        // Large write (len >= cap_): flush any buffered prefix first, then forward directly.
        if (used_ > 0) {
            const size_t n = used_;
            used_ = 0;
            ++flushes_;
            const uint32_t rc = flushFn(buf_, n);
            if (rc != 0) return rc;
        }

        ++flushes_;
        return flushFn(p, len);
    }

    template <typename FlushFn>
    uint32_t Flush(FlushFn&& flushFn) {
        if (used_ == 0) return 0;
        const size_t n = used_;
        used_ = 0;
        ++flushes_;
        return flushFn(buf_, n);
    }

private:
    uint8_t* buf_ = nullptr;
    size_t cap_ = 0;
    size_t used_ = 0;
    uint64_t appWrites_ = 0;
    uint64_t flushes_ = 0;
    uint64_t totalBytes_ = 0;
};

// Return codes for the refill callback provided to ZlibReadAheadBuffer::Read.
enum class RefillStatus : int {
    Ok = 0,          // Produced > 0 bytes (stream remains open)
    StreamEnd = 1,   // Z_STREAM_END reached (produced >= 0 final bytes)
    Error = -1       // Read or inflate error (caller receives 0 bytes, matching vanilla)
};

class ZlibReadAheadBuffer {
public:
    ZlibReadAheadBuffer() = default;
    ~ZlibReadAheadBuffer() { ReleaseMemory(); }

    ZlibReadAheadBuffer(const ZlibReadAheadBuffer&) = delete;
    ZlibReadAheadBuffer& operator=(const ZlibReadAheadBuffer&) = delete;

    bool EnsureCapacity(size_t cap) {
        if (cap == 0) return false;
        if (buf_ && cap_ >= cap) return true;
        uint8_t* p = static_cast<uint8_t*>(std::malloc(cap));
        if (!p) return false;
        if (buf_) {
            const size_t avail = len_ - pos_;
            if (avail > 0) std::memcpy(p, buf_ + pos_, avail);
            std::free(buf_);
            pos_ = 0;
            len_ = avail;
        }
        buf_ = p;
        cap_ = cap;
        return true;
    }

    void ReleaseMemory() {
        if (buf_) {
            std::free(buf_);
            buf_ = nullptr;
        }
        cap_ = 0;
        Reset();
    }

    void Reset() {
        pos_ = 0;
        len_ = 0;
        eof_ = false;
        appReads_ = 0;
        refills_ = 0;
        totalBytes_ = 0;
    }

    size_t Available() const { return len_ - pos_; }
    bool IsEof() const { return eof_; }
    uint64_t AppReads() const { return appReads_; }
    uint64_t Refills() const { return refills_; }
    uint64_t TotalBytes() const { return totalBytes_; }

    // Zero-refill leaf fast path: succeeds if `want` bytes are already buffered.
    inline bool TryReadFast(uint8_t* dst, size_t want) noexcept {
        if (__builtin_expect(want == 0, 0)) {
            ++appReads_;
            return true;
        }
        const size_t p = pos_;
        if (__builtin_expect(want > len_ - p, 0)) return false;
        FastCopySmall(dst, buf_ + p, want);
        pos_ = p + want;
        ++appReads_;
        totalBytes_ += want;
        return true;
    }

    // Reads up to `want` uncompressed bytes into `dst`.
    // refillFn(uint8_t* out, size_t maxOut, size_t* outProduced) -> RefillStatus:
    //   Called ONLY when the internal buffer is empty and remaining > 0 and !eof_.
    //   Must pull at most ONE new compressed chunk if avail_in == 0, then inflate once
    //   into [out, out+maxOut). Returns Ok / StreamEnd / Error.
    // Returns total bytes written to `dst` (or 0 on RefillStatus::Error, matching vanilla).
    template <typename RefillFn>
    size_t Read(uint8_t* dst, size_t want, RefillFn&& refillFn) {
        ++appReads_;
        if (want == 0) return 0;

        size_t totalGot = 0;

        // Fast path: serve completely from already-decompressed buffer.
        const size_t avail = len_ - pos_;
        if (avail >= want) {
            FastCopySmall(dst, buf_ + pos_, want);
            pos_ += want;
            totalBytes_ += want;
            return want;
        }

        if (avail > 0) {
            std::memcpy(dst, buf_ + pos_, avail);
            pos_ = len_;
            dst += avail;
            want -= avail;
            totalGot += avail;
        }

        while (want > 0) {
            if (eof_) break;

            // Direct inflate into caller destination for large requests (>= cap_).
            if (want >= cap_) {
                size_t got = 0;
                ++refills_;
                const RefillStatus st = refillFn(dst, want, &got);
                if (st == RefillStatus::Error) {
                    return 0;
                }
                dst += got;
                want -= got;
                totalGot += got;
                if (st == RefillStatus::StreamEnd) {
                    eof_ = true;
                    break;
                }
                if (got == 0) {
                    // Safety guard against stalling on a corrupt empty chunk.
                    return 0;
                }
                continue;
            }

            // Refill our staging buffer with ONE inflate step.
            size_t got = 0;
            ++refills_;
            const RefillStatus st = refillFn(buf_, cap_, &got);
            if (st == RefillStatus::Error) {
                pos_ = len_ = 0;
                return 0;
            }
            pos_ = 0;
            len_ = got;
            if (st == RefillStatus::StreamEnd) {
                eof_ = true;
            }
            if (got == 0) {
                if (eof_) break;
                return 0;
            }

            const size_t take = (want < got) ? want : got;
            std::memcpy(dst, buf_, take);
            pos_ = take;
            dst += take;
            want -= take;
            totalGot += take;
        }

        totalBytes_ += totalGot;
        return totalGot;
    }

private:
    uint8_t* buf_ = nullptr;
    size_t cap_ = 0;
    size_t pos_ = 0;
    size_t len_ = 0;
    bool eof_ = false;
    uint64_t appReads_ = 0;
    uint64_t refills_ = 0;
    uint64_t totalBytes_ = 0;
};

}  // namespace civ6perf::savefast
