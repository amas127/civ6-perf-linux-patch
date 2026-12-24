#include "modules/global/fast_io/FastIOBuffer.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

using namespace civ6perf::fastio;

int main() {
    std::vector<uint8_t> oracle;
    std::vector<uint8_t> buffered;

    auto applyTo = [](std::vector<uint8_t>& file, uint64_t offset, const void* data, size_t len) {
        const size_t end = static_cast<size_t>(offset + len);
        if (end > file.size()) file.resize(end, 0);
        memcpy(file.data() + offset, data, len);
    };

    WriteWindow win;
    assert(win.EnsureCapacity(4096));

    std::mt19937 rng(0xFA5710u);
    uint64_t cursor = 0;

    auto flushSink = [&](uint64_t offset, const void* data, size_t len, uint64_t* written) -> uint32_t {
        applyTo(buffered, offset, data, len);
        if (written) *written = len;
        return 0;
    };

    // 1. Mix tiny sequential writes (1..16 B), in-window backpatches, out-of-window seeks, and large writes (>= 4096 B).
    for (int i = 0; i < 50000; ++i) {
        const uint32_t kind = rng() % 100;
        uint64_t off = cursor;
        size_t len = 0;

        if (kind < 75) {
            // Tiny sequential append (save serializer pattern)
            len = (rng() % 16) + 1;
            cursor += len;
        } else if (kind < 88 && cursor > 16) {
            // In-window header/length backpatch
            const uint64_t back = (rng() % std::min<uint64_t>(cursor, 2048)) + 1;
            off = cursor - back;
            len = 4;
        } else if (kind < 95 && cursor > 0) {
            // Far seek backpatch (triggers window flush)
            off = rng() % cursor;
            len = (rng() % 32) + 1;
        } else {
            // Large write >= buffer capacity (triggers flush + direct write)
            len = 4096 + (rng() % 2048);
            cursor += len;
        }

        std::vector<uint8_t> payload(len);
        for (uint8_t& b : payload) b = static_cast<uint8_t>(rng() & 0xFF);

        applyTo(oracle, off, payload.data(), len);
        const uint32_t rc = win.Write(
            off, payload.data(), len,
            flushSink,
            [&]() -> uint32_t {
                applyTo(buffered, off, payload.data(), len);
                return 0;
            });
        assert(rc == 0);
    }

    assert(win.Flush(flushSink) == 0);
    assert(buffered == oracle);
    assert(win.Stats().appWrites == 50000);
    // Even under 25% hostile random seeks/backpatches/large writes, sequential writes coalesce > 2x.
    assert(win.Stats().diskWrites < 25000);
    assert(win.Stats().errors == 0);

    printf("PASS: test_fastio_buffer mixed (%llu appWrites -> %llu diskWrites, %.1fx coalesce, %zu bytes identical)\n",
           static_cast<unsigned long long>(win.Stats().appWrites),
           static_cast<unsigned long long>(win.Stats().diskWrites),
           static_cast<double>(win.Stats().appWrites) / static_cast<double>(win.Stats().diskWrites),
           oracle.size());

    // 2. Realistic autosave stream: 50,000 tiny 4-byte writes into a 256 KiB window -> >= 100x coalescing.
    WriteWindow seqWin;
    assert(seqWin.EnsureCapacity(256 * 1024));
    std::vector<uint8_t> seqOracle;
    std::vector<uint8_t> seqBuffered;
    auto seqSink = [&](uint64_t offset, const void* data, size_t len, uint64_t* written) -> uint32_t {
        applyTo(seqBuffered, offset, data, len);
        if (written) *written = len;
        return 0;
    };
    for (uint32_t i = 0; i < 50000; ++i) {
        applyTo(seqOracle, static_cast<uint64_t>(i) * 4, &i, 4);
        assert(seqWin.Write(static_cast<uint64_t>(i) * 4, &i, 4, seqSink, [&]() -> uint32_t { return 1; }) == 0);
    }
    assert(seqWin.Flush(seqSink) == 0);
    assert(seqBuffered == seqOracle);
    assert(seqWin.Stats().diskWrites == 1);  // 200,000 bytes fits in a single 256 KiB disk write!
    printf("PASS: test_fastio_buffer sequential (50000 writes -> %llu disk write, 200000 bytes identical)\n",
           static_cast<unsigned long long>(seqWin.Stats().diskWrites));
    return 0;
}
