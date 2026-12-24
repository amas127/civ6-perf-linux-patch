#pragma once

// Portable write-behind buffer core for FastIO.
// Coalesces sequential appends and in-window backpatches, flushing cleanly on overflow,
// out-of-window seeks, large writes, or Close(). Compiles on both Linux and Win64.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace civ6perf::fastio {

struct WriteBufferStats {
    uint64_t appWrites = 0;
    uint64_t diskWrites = 0;
    uint64_t bytesWritten = 0;
    uint64_t errors = 0;
};

// Pure write-behind window over an opaque sink callback:
//   uint32_t sinkWrite(uint64_t offset, const void* data, size_t len, uint64_t* written)
// Returns 0 on success, non-zero on error.
class WriteWindow {
public:
    WriteWindow() = default;
    ~WriteWindow() { Free(); }

    WriteWindow(const WriteWindow&) = delete;
    WriteWindow& operator=(const WriteWindow&) = delete;

    bool EnsureCapacity(size_t cap) {
        if (buf_ && cap_ == cap) return true;
        free(buf_);
        buf_ = static_cast<unsigned char*>(malloc(cap));
        if (!buf_) {
            cap_ = 0;
            return false;
        }
        cap_ = cap;
        used_ = 0;
        baseOffset_ = 0;
        return true;
    }

    void Reset() {
        used_ = 0;
        baseOffset_ = 0;
        stats_ = WriteBufferStats{};
    }

    void Free() {
        free(buf_);
        buf_ = nullptr;
        cap_ = 0;
        used_ = 0;
        baseOffset_ = 0;
    }

    size_t Capacity() const { return cap_; }
    size_t Used() const { return used_; }
    uint64_t BaseOffset() const { return baseOffset_; }
    const WriteBufferStats& Stats() const { return stats_; }

    template <typename SinkFn>
    uint32_t Flush(SinkFn&& sink) {
        if (used_ == 0) return 0;
        uint64_t written = 0;
        const size_t expected = used_;
        const uint32_t rc = sink(baseOffset_, buf_, expected, &written);
        ++stats_.diskWrites;
        used_ = 0;
        if (rc != 0 || written != expected) {
            ++stats_.errors;
            return rc != 0 ? rc : 1u;
        }
        return 0;
    }

    // Write `len` bytes from `src` at `offset`.
    // Returns 0 on success (either buffered or written through).
    // Sets `*bypassed = true` if caller should forward a large write directly via directSink.
    template <typename FlushSinkFn, typename DirectSinkFn>
    uint32_t Write(uint64_t offset, const void* src, uint64_t len,
                   FlushSinkFn&& flushSink, DirectSinkFn&& directSink) {
        ++stats_.appWrites;
        stats_.bytesWritten += len;

        if (len >= cap_) {
            if (used_ > 0) {
                const uint32_t frc = Flush(flushSink);
                if (frc != 0) return frc;
            }
            ++stats_.diskWrites;
            return directSink();
        }

        bool fits = false;
        if (used_ == 0) {
            baseOffset_ = offset;
            fits = true;
        } else if (offset >= baseOffset_ && offset <= baseOffset_ + used_) {
            const uint64_t rel = offset - baseOffset_;
            if (rel + len <= cap_) fits = true;
        }

        if (!fits) {
            const uint32_t frc = Flush(flushSink);
            if (frc != 0) return frc;
            baseOffset_ = offset;
        }

        const size_t rel = static_cast<size_t>(offset - baseOffset_);
        memcpy(buf_ + rel, src, static_cast<size_t>(len));
        const size_t endInBuf = rel + static_cast<size_t>(len);
        if (endInBuf > used_) used_ = endInBuf;
        return 0;
    }

private:
    unsigned char* buf_ = nullptr;
    size_t cap_ = 0;
    uint64_t baseOffset_ = 0;
    size_t used_ = 0;
    WriteBufferStats stats_{};
};

}  // namespace civ6perf::fastio
