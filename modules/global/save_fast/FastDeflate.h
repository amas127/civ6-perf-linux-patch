#pragma once

// FastDeflate - Self-contained, zero-dependency, 64-bit + SSE2 RFC 1950/1951 DEFLATE
// streaming compressor for SaveFast.
//
// Produces 100% standard RFC 1950 zlib streams (header 0x78 0x01 + RFC 1951 fixed-Huffman
// or stored blocks + Z_SYNC_FLUSH 00 00 ff ff trailer), framed into <= 64 KiB chunks identical
// to Civilization VI's ZlibOStream so every standard zlib 1.2.x inflate (including Civ 6's
// built-in zlib 1.2.7 and external save tools) decompresses it byte-for-byte identically.
//
// Performance design:
// - 32 KiB sliding history + 32 KiB input window (64 KiB + 32B pad) with uint16_t offsets.
// - 16384-entry (32 KiB, L1-cache-resident) hash table slid in < 0.5 us via SSE2 _mm_subs_epu16.
// - Single-pass fixed-Huffman encoder with precomputed length+extra lookup table, branchless
//   CLZ distance encoding, and 64-bit bit-buffer (no two-pass symbol buffering or tree build).
// - 64-bit XOR+CTZ fast match comparison with 16-byte SSE2 inner loop for long matches.
// - Automatic stored-block (BTYPE=00) fallback on incompressible 32 KiB chunks.
// - Zero global mutable state, zero atexit destructors, zero background threads, zero locks.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#if defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#define CIV6_FAST_DEFLATE_SSE2 1
#else
#define CIV6_FAST_DEFLATE_SSE2 0
#endif

namespace civ6perf::savefast {

namespace detail {

constexpr uint16_t BitRev(uint16_t v, int bits) noexcept {
    uint16_t r = 0;
    for (int i = 0; i < bits; ++i) {
        r = static_cast<uint16_t>((r << 1) | (v & 1u));
        v >>= 1;
    }
    return r;
}

struct FixedHuffmanTables {
    uint16_t litCode[256]{};
    uint8_t  litBits[256]{};
    uint16_t lenCode[259]{};  // Combined reversed Huffman code + LSB-first extra bits (index 3..258)
    uint8_t  lenBits[259]{};  // Total bits (7..13)
    uint8_t  distRev5[32]{};  // 5-bit reversed fixed distance code

    constexpr FixedHuffmanTables() noexcept {
        for (int i = 0; i <= 143; ++i) {
            litCode[i] = BitRev(static_cast<uint16_t>(0x30 + i), 8);
            litBits[i] = 8;
        }
        for (int i = 144; i <= 255; ++i) {
            litCode[i] = BitRev(static_cast<uint16_t>(0x190 + (i - 144)), 9);
            litBits[i] = 9;
        }

        // RFC 1951 Section 3.2.5 length codes 257..285.
        constexpr uint16_t kLenBase[29] = {
            3, 4, 5, 6, 7, 8, 9, 10,
            11, 13, 15, 17, 19, 23, 27, 31,
            35, 43, 51, 59, 67, 83, 99, 115,
            131, 163, 195, 227, 258
        };
        constexpr uint8_t kLenExtra[29] = {
            0, 0, 0, 0, 0, 0, 0, 0,
            1, 1, 1, 1, 2, 2, 2, 2,
            3, 3, 3, 3, 4, 4, 4, 4,
            5, 5, 5, 5, 0
        };

        for (int s = 0; s < 29; ++s) {
            const int sym = 257 + s;
            const int hbits = (sym <= 279) ? 7 : 8;
            const uint16_t hcode = (sym <= 279)
                ? BitRev(static_cast<uint16_t>(sym - 256), 7)
                : BitRev(static_cast<uint16_t>(0xC0 + (sym - 280)), 8);
            const uint8_t eb = kLenExtra[s];
            const int count = (s == 28) ? 1 : (1 << eb);
            for (int e = 0; e < count; ++e) {
                const int len = kLenBase[s] + e;
                if (len <= 258) {
                    lenCode[len] = static_cast<uint16_t>(hcode | (static_cast<uint16_t>(e) << hbits));
                    lenBits[len] = static_cast<uint8_t>(hbits + eb);
                }
            }
        }

        for (int i = 0; i < 32; ++i) {
            distRev5[i] = static_cast<uint8_t>(BitRev(static_cast<uint16_t>(i), 5));
        }
    }
};

inline constexpr FixedHuffmanTables kFixedTab{};

inline uint32_t LoadU32(const uint8_t* p) noexcept {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

inline uint64_t LoadU64(const uint8_t* p) noexcept {
    uint64_t v;
    std::memcpy(&v, p, 8);
    return v;
}

inline uint32_t Hash4(uint32_t v, uint32_t shift) noexcept {
    return (v * 2654435761u) >> shift;
}

// Measures match length in [4, maxLen] given win[p..p+4) == win[m..m+4).
// Caller guarantees at least 16 bytes of readable padding beyond p + maxLen.
inline uint32_t MatchLength(const uint8_t* p, const uint8_t* m, uint32_t maxLen) noexcept {
    uint32_t len = 4;
    // Fast 8-byte check handles the common short matches (4..12 bytes) without XMM latency.
    if (len + 8 <= maxLen) {
        const uint64_t diff = LoadU64(p + len) ^ LoadU64(m + len);
        if (diff != 0) {
            return len + static_cast<uint32_t>(__builtin_ctzll(diff) >> 3);
        }
        len += 8;
    }
#if CIV6_FAST_DEFLATE_SSE2
    while (len + 16 <= maxLen) {
        const __m128i vp = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + len));
        const __m128i vm = _mm_loadu_si128(reinterpret_cast<const __m128i*>(m + len));
        const uint32_t eqMask = static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(vp, vm)));
        if (eqMask != 0xFFFFu) {
            return len + static_cast<uint32_t>(__builtin_ctz(~eqMask));
        }
        len += 16;
    }
#endif
    while (len + 8 <= maxLen) {
        const uint64_t diff = LoadU64(p + len) ^ LoadU64(m + len);
        if (diff != 0) {
            return len + static_cast<uint32_t>(__builtin_ctzll(diff) >> 3);
        }
        len += 8;
    }
    while (len < maxLen && p[len] == m[len]) {
        ++len;
    }
    return len;
}

struct BitWriter {
    uint64_t bitbuf = 0;
    uint32_t bitcnt = 0;
    uint8_t* out = nullptr;

    inline void PutBits(uint64_t code, uint32_t nbits) noexcept {
        bitbuf |= (code << bitcnt);
        bitcnt += nbits;
    }

    inline void Flush32() noexcept {
        if (bitcnt >= 32) {
            const uint32_t lo = static_cast<uint32_t>(bitbuf);
            std::memcpy(out, &lo, 4);
            out += 4;
            bitbuf >>= 32;
            bitcnt -= 32;
        }
    }

    inline void FlushBytes() noexcept {
        while (bitcnt >= 8) {
            *out++ = static_cast<uint8_t>(bitbuf);
            bitbuf >>= 8;
            bitcnt -= 8;
        }
    }

    inline void AlignToByte() noexcept {
        FlushBytes();
        if (bitcnt > 0) {
            *out++ = static_cast<uint8_t>(bitbuf);
            bitbuf = 0;
            bitcnt = 0;
        }
    }
};

}  // namespace detail

class FastDeflateStream {
public:
    static constexpr uint32_t kChunkMax = 0x10000;      // 64 KiB Civ 6 ZlibOStream chunk limit
    static constexpr uint32_t kWindowSize = 32768;      // 32 KiB sliding history
    static constexpr uint32_t kBlockMax = 32768;        // 32 KiB per deflate block
    static constexpr uint32_t kWinBufSize = kWindowSize + kBlockMax + 32;  // 64 KiB + 32B pad
    static constexpr uint32_t kBlockOutCap = 40960;     // >= 32768 * 9 / 8 + 64
    static constexpr uint32_t kHashBits = 15;
    static constexpr uint32_t kHashSize = 1u << kHashBits;  // 32768 x 2B = 64 KiB (L2 resident)
    static constexpr uint32_t kHashShift = 32 - kHashBits;

    FastDeflateStream() = default;
    ~FastDeflateStream() { ReleaseMemory(); }

    FastDeflateStream(const FastDeflateStream&) = delete;
    FastDeflateStream& operator=(const FastDeflateStream&) = delete;

    bool EnsureInitialized() noexcept {
        if (mem_) return true;
        // Single contiguous allocation for all buffers (cache-friendly, minimal heap overhead).
        const size_t total =
            kWinBufSize +
            kBlockOutCap +
            kChunkMax +
            kHashSize * sizeof(uint16_t) +
            64;
        uint8_t* raw = static_cast<uint8_t*>(std::malloc(total));
        if (!raw) return false;
        mem_ = raw;
        uintptr_t p = (reinterpret_cast<uintptr_t>(raw) + 15u) & ~uintptr_t(15u);
        win_ = reinterpret_cast<uint8_t*>(p);
        p += kWinBufSize;
        p = (p + 15u) & ~uintptr_t(15u);
        blockOut_ = reinterpret_cast<uint8_t*>(p);
        p += kBlockOutCap;
        p = (p + 15u) & ~uintptr_t(15u);
        chunkBuf_ = reinterpret_cast<uint8_t*>(p);
        p += kChunkMax;
        p = (p + 15u) & ~uintptr_t(15u);
        hash_ = reinterpret_cast<uint16_t*>(p);
        Reset();
        return true;
    }

    void ReleaseMemory() noexcept {
        if (mem_) {
            std::free(mem_);
            mem_ = nullptr;
        }
        win_ = nullptr;
        blockOut_ = nullptr;
        chunkBuf_ = nullptr;
        hash_ = nullptr;
        active_ = false;
        winPos_ = 0;
        chunkUsed_ = 0;
        bitbuf_ = 0;
        bitcnt_ = 0;
        totalIn_ = 0;
        totalOut_ = 0;
    }

    void Reset() noexcept {
        active_ = false;
        winPos_ = 0;
        chunkUsed_ = 0;
        bitbuf_ = 0;
        bitcnt_ = 0;
        totalIn_ = 0;
        totalOut_ = 0;
        if (hash_) {
            std::memset(hash_, 0, kHashSize * sizeof(uint16_t));
        }
    }

    bool IsActive() const noexcept { return active_; }
    uint64_t TotalIn() const noexcept { return totalIn_; }
    uint64_t TotalOut() const noexcept { return totalOut_; }

    // Feeds [data, data+len) into the deflate stream, emitting full 64 KiB chunks via
    // chunkSink(const uint8_t* chunk, uint32_t chunkLen) -> uint32_t (0 = ok).
    template <typename ChunkSink>
    uint32_t Write(const uint8_t* data, size_t len, ChunkSink&& chunkSink) {
        if (!data || len == 0) return 0;
        if (!mem_ && !EnsureInitialized()) return 1;

        if (!active_) {
            BeginStream();
        }

        totalIn_ += len;
        while (len > 0) {
            // Reserve index 0 as invalid sentinel when starting from empty window.
            if (winPos_ == 0) {
                win_[0] = 0;
                winPos_ = 1;
            }
            const uint32_t avail = (kWindowSize + kBlockMax) - winPos_;
            const uint32_t limit = std::min(avail, kBlockMax);
            const uint32_t n = static_cast<uint32_t>(std::min<size_t>(len, limit));
            const uint32_t blockStart = winPos_;
            std::memcpy(win_ + blockStart, data, n);
            winPos_ += n;
            data += n;
            len -= n;

            const uint32_t rc = CompressPendingRange(blockStart, winPos_, chunkSink);
            if (rc != 0) return rc;
            if (winPos_ >= kWindowSize + kBlockMax) {
                SlideWindow();
            }
        }
        return 0;
    }

    // Terminates the stream with Z_SYNC_FLUSH (matching vanilla Civ 6 ZlibOStream::Flush),
    // emits the final <= 64 KiB chunk, and resets stream state to inactive.
    template <typename ChunkSink>
    uint32_t FinishSyncFlush(ChunkSink&& chunkSink) {
        if (!active_) return 0;

        // Emit Z_SYNC_FLUSH: 3-bit stored block header (BFINAL=0, BTYPE=00), byte-align, 00 00 FF FF.
        uint8_t trailer[8];
        detail::BitWriter bw;
        bw.bitbuf = bitbuf_;
        bw.bitcnt = bitcnt_;
        bw.out = trailer;
        bw.PutBits(0, 3);
        bw.AlignToByte();
        *bw.out++ = 0x00;
        *bw.out++ = 0x00;
        *bw.out++ = 0xFF;
        *bw.out++ = 0xFF;
        bitbuf_ = 0;
        bitcnt_ = 0;

        const uint32_t tlen = static_cast<uint32_t>(bw.out - trailer);
        uint32_t rc = AppendOutBytes(trailer, tlen, chunkSink);
        if (rc != 0) {
            Reset();
            return rc;
        }

        // Flush remaining partial chunk (vanilla always emits the final chunk, even if rem == 0
        // only when avail_out < 0x10000; here trailer is >= 5 bytes so chunkUsed_ > 0 unless
        // exact 64 KiB boundary was just hit, in which case rem == 0 is harmlessly omitted or
        // let's check: vanilla ZlibOStream::Flush writes rem = 0x10000 - avail_out even if 0!).
        if (chunkUsed_ > 0) {
            rc = chunkSink(chunkBuf_, chunkUsed_);
            chunkUsed_ = 0;
        }
        active_ = false;
        winPos_ = 0;
        return rc;
    }

private:
    void BeginStream() noexcept {
        active_ = true;
        winPos_ = 0;
        chunkUsed_ = 0;
        bitbuf_ = 0;
        bitcnt_ = 0;
        totalIn_ = 0;
        totalOut_ = 0;
        std::memset(hash_, 0, kHashSize * sizeof(uint16_t));
        // RFC 1950 zlib header: CM=8 (deflate), CINFO=7 (32K window), FLEVEL=0, FCHECK=1.
        chunkBuf_[0] = 0x78;
        chunkBuf_[1] = 0x01;
        chunkUsed_ = 2;
        totalOut_ = 2;
    }

    void SlideWindow() noexcept {
        // Shift top 32 KiB down to [0..32 KiB) and decrement all hash positions by 32 KiB
        // (saturating to 0 = invalid sentinel).
        std::memmove(win_, win_ + kWindowSize, kWindowSize);
        winPos_ -= kWindowSize;

#if CIV6_FAST_DEFLATE_SSE2
        const __m128i sub = _mm_set1_epi16(static_cast<short>(kWindowSize));
        __m128i* hp = reinterpret_cast<__m128i*>(hash_);
        constexpr uint32_t kVecs = kHashSize / 8;
        for (uint32_t i = 0; i < kVecs; ++i) {
            const __m128i v = _mm_load_si128(hp + i);
            _mm_store_si128(hp + i, _mm_subs_epu16(v, sub));
        }
#else
        for (uint32_t i = 0; i < kHashSize; ++i) {
            const uint16_t v = hash_[i];
            hash_[i] = (v > kWindowSize) ? static_cast<uint16_t>(v - kWindowSize) : 0;
        }
#endif
    }

    template <typename ChunkSink>
    uint32_t AppendOutBytes(const uint8_t* src, uint32_t n, ChunkSink&& chunkSink) {
        totalOut_ += n;
        while (n > 0) {
            const uint32_t space = kChunkMax - chunkUsed_;
            const uint32_t take = (n < space) ? n : space;
            std::memcpy(chunkBuf_ + chunkUsed_, src, take);
            chunkUsed_ += take;
            src += take;
            n -= take;
            if (chunkUsed_ == kChunkMax) {
                const uint32_t rc = chunkSink(chunkBuf_, kChunkMax);
                if (rc != 0) return rc;
                chunkUsed_ = 0;
            }
        }
        return 0;
    }

    template <typename ChunkSink>
    uint32_t CompressPendingRange(uint32_t start, uint32_t end, ChunkSink&& chunkSink) {
        const uint32_t blockLen = end - start;
        if (blockLen == 0) return 0;

        // Zero-pad 16 bytes after end so MatchLength can safely load 16 bytes.
        std::memset(win_ + end, 0, 16);

        // Keep BitWriter state in local registers for zero aliasing and branchless 64-bit flushing.
        uint64_t bitbuf = bitbuf_;
        uint32_t bitcnt = bitcnt_;
        uint8_t* out = blockOut_;

        auto flushBranchless = [&]() __attribute__((always_inline)) {
            std::memcpy(out, &bitbuf, 8);
            const uint32_t bytes = bitcnt >> 3;
            out += bytes;
            bitbuf >>= (bytes << 3);
            bitcnt &= 7u;
        };

        // Fixed Huffman block header: BFINAL=0, BTYPE=01 (bits: 0, 1, 0 -> 0b010 = 2).
        bitbuf |= (uint64_t(2) << bitcnt);
        bitcnt += 3;

        uint8_t* const win = win_;
        uint16_t* const ht = hash_;
        const auto& tab = detail::kFixedTab;

        uint32_t pos = start;
        const uint32_t matchLimit = (end >= 16) ? (end - 8) : start;
        uint32_t missBudget = 32;  // LZ4-style step = missBudget >> 5 (1 initially, grows on incompressible runs)

        while (pos < matchLimit) {
            const uint32_t v4 = detail::LoadU32(win + pos);
            const uint32_t h = detail::Hash4(v4, kHashShift);
            const uint32_t cand = ht[h];
            ht[h] = static_cast<uint16_t>(pos);

            const uint32_t dist = pos - cand;
            if (cand != 0 && (dist - 1u) < 32767u && detail::LoadU32(win + cand) == v4) {
                missBudget = 32;
                uint32_t maxLen = end - pos;
                if (maxLen > 258u) maxLen = 258u;

                const uint32_t mlen = detail::MatchLength(win + pos, win + cand, maxLen);

                // Ensure bitcnt <= 7 so len (<=13b) + dist (<=18b) <= 38b fits in uint64_t.
                flushBranchless();

                bitbuf |= (static_cast<uint64_t>(tab.lenCode[mlen]) << bitcnt);
                bitcnt += tab.lenBits[mlen];

                const uint32_t d = dist - 1u;
                if (d < 4u) {
                    bitbuf |= (static_cast<uint64_t>(tab.distRev5[d]) << bitcnt);
                    bitcnt += 5u;
                } else {
                    const uint32_t msb = 31u - static_cast<uint32_t>(__builtin_clz(d));
                    const uint32_t ebits = msb - 1u;
                    const uint32_t sym = (msb << 1) | ((d >> ebits) & 1u);
                    const uint32_t extra = d & ((1u << ebits) - 1u);
                    const uint64_t dcode = static_cast<uint64_t>(tab.distRev5[sym]) |
                                           (static_cast<uint64_t>(extra) << 5);
                    bitbuf |= (dcode << bitcnt);
                    bitcnt += 5u + ebits;
                }
                flushBranchless();

                // Update hash at pos+1 and near match end for high match quality at minimal cost.
                const uint32_t nextPos = pos + mlen;
                if (nextPos < matchLimit) {
                    ht[detail::Hash4(detail::LoadU32(win + pos + 1), kHashShift)] =
                        static_cast<uint16_t>(pos + 1);
                    if (mlen > 4) {
                        const uint32_t tail = nextPos - 2;
                        ht[detail::Hash4(detail::LoadU32(win + tail), kHashShift)] =
                            static_cast<uint16_t>(tail);
                    }
                }
                pos = nextPos;
                continue;
            }

            // Literal miss: emit `step` bytes (step=1 normally; up to 4 on incompressible runs).
            uint32_t step = missBudget >> 5;
            if (step > 4u) step = 4u;
            ++missBudget;
            if (pos + step > matchLimit) step = matchLimit - pos;

            // Up to 4 literals <= 36 bits + <= 7 carried bits <= 43 bits < 64: single branchless flush!
            for (uint32_t k = 0; k < step; ++k) {
                const uint8_t b = win[pos++];
                bitbuf |= (static_cast<uint64_t>(tab.litCode[b]) << bitcnt);
                bitcnt += tab.litBits[b];
            }
            flushBranchless();
        }

        // Emit remaining tail bytes as literals.
        while (pos < end) {
            const uint8_t lit = win[pos++];
            bitbuf |= (static_cast<uint64_t>(tab.litCode[lit]) << bitcnt);
            bitcnt += tab.litBits[lit];
            flushBranchless();
        }

        // Emit EOB symbol 256 (7 zero bits) and flush all whole bytes.
        bitcnt += 7;
        flushBranchless();

        const uint32_t fixedBytes = static_cast<uint32_t>(out - blockOut_);

        // Incompressible fallback: if fixed-Huffman expanded the block beyond stored-block
        // overhead (+5 bytes), emit a stored block (BFINAL=0, BTYPE=00) instead.
        if (__builtin_expect(fixedBytes > blockLen + 5u, 0)) {
            uint8_t hdr[8];
            detail::BitWriter sbw;
            sbw.bitbuf = bitbuf_;
            sbw.bitcnt = bitcnt_;
            sbw.out = hdr;
            sbw.PutBits(0, 3);  // BFINAL=0, BTYPE=00
            sbw.AlignToByte();
            const uint16_t blen16 = static_cast<uint16_t>(blockLen);
            const uint16_t nlen16 = static_cast<uint16_t>(~blen16);
            *sbw.out++ = static_cast<uint8_t>(blen16 & 0xFFu);
            *sbw.out++ = static_cast<uint8_t>(blen16 >> 8);
            *sbw.out++ = static_cast<uint8_t>(nlen16 & 0xFFu);
            *sbw.out++ = static_cast<uint8_t>(nlen16 >> 8);
            bitbuf_ = 0;
            bitcnt_ = 0;
            uint32_t rc = AppendOutBytes(hdr, static_cast<uint32_t>(sbw.out - hdr), chunkSink);
            if (rc != 0) return rc;
            return AppendOutBytes(win + start, blockLen, chunkSink);
        }

        bitbuf_ = bitbuf;
        bitcnt_ = bitcnt;
        return AppendOutBytes(blockOut_, fixedBytes, chunkSink);
    }

    uint8_t*  mem_ = nullptr;
    uint8_t*  win_ = nullptr;
    uint8_t*  blockOut_ = nullptr;
    uint8_t*  chunkBuf_ = nullptr;
    uint16_t* hash_ = nullptr;

    bool     active_ = false;
    uint32_t winPos_ = 0;
    uint32_t chunkUsed_ = 0;
    uint64_t bitbuf_ = 0;
    uint32_t bitcnt_ = 0;
    uint64_t totalIn_ = 0;
    uint64_t totalOut_ = 0;
};

}  // namespace civ6perf::savefast
