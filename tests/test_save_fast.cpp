// Native unit & differential tests for SaveFast (ZlibWriteCoalescer + ZlibReadAheadBuffer).
// Verifies byte-exact Civ 6 chunked Z_SYNC_FLUSH zlib roundtrip, zero underlying over-read
// before trailing non-zlib sections, compression levels 1..6 compatibility, and multi-thread stress.

#include "modules/global/save_fast/FastDeflate.h"
#include "modules/global/save_fast/SaveFastBuffer.h"

#include <zlib.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <thread>
#include <vector>

using namespace civ6perf::savefast;

namespace {

constexpr uint32_t kChunkSize = 0x10000;

// Simulates Civ 6's exact ZlibOStream (64 KiB length-prefixed chunks + Z_SYNC_FLUSH)
// with an optional trailing sentinel payload written directly after the zlib stream.
struct FakeCiv6SaveFile {
    std::vector<uint8_t> bytes;
    size_t readPos = 0;

    void WriteRaw(const void* p, size_t n) {
        const auto* b = static_cast<const uint8_t*>(p);
        bytes.insert(bytes.end(), b, b + n);
    }

    bool ReadRaw(void* dst, size_t n) {
        if (readPos + n > bytes.size()) return false;
        std::memcpy(dst, bytes.data() + readPos, n);
        readPos += n;
        return true;
    }
};

struct FakeZlibOStream {
    FakeCiv6SaveFile* under = nullptr;
    z_stream zs{};
    bool initialized = false;
    uint8_t outBuf[kChunkSize]{};
    int level = Z_DEFAULT_COMPRESSION;

    uint32_t WriteSlice(const void* ptr, size_t len) {
        if (!initialized) {
            std::memset(&zs, 0, sizeof(zs));
            int rc = deflateInit(&zs, level);
            assert(rc == Z_OK);
            zs.next_out = outBuf;
            zs.avail_out = kChunkSize;
            initialized = true;
        }
        zs.next_in = reinterpret_cast<Bytef*>(const_cast<void*>(ptr));
        zs.avail_in = static_cast<uInt>(len);
        deflate(&zs, Z_NO_FLUSH);
        while (zs.avail_in > 0) {
            uint32_t sz = kChunkSize;
            under->WriteRaw(&sz, 4);
            under->WriteRaw(outBuf, kChunkSize);
            zs.next_out = outBuf;
            zs.avail_out = kChunkSize;
            deflate(&zs, Z_NO_FLUSH);
        }
        return 0;
    }

    void FlushAndClose() {
        if (!initialized) return;
        deflate(&zs, Z_SYNC_FLUSH);
        while (zs.avail_out == 0) {
            uint32_t sz = kChunkSize;
            under->WriteRaw(&sz, 4);
            under->WriteRaw(outBuf, kChunkSize);
            zs.next_out = outBuf;
            zs.avail_out = kChunkSize;
            deflate(&zs, Z_SYNC_FLUSH);
        }
        deflateEnd(&zs);
        uint32_t rem = kChunkSize - zs.avail_out;
        under->WriteRaw(&rem, 4);
        under->WriteRaw(outBuf, rem);
        initialized = false;
    }
};

struct FakeZlibIStream {
    FakeCiv6SaveFile* under = nullptr;
    z_stream zs{};
    bool initialized = false;
    uint8_t inBuf[kChunkSize]{};

    RefillStatus RefillOne(uint8_t* out, size_t maxOut, size_t* outProduced) {
        *outProduced = 0;
        if (!initialized) {
            std::memset(&zs, 0, sizeof(zs));
            if (inflateInit(&zs) != Z_OK) return RefillStatus::Error;
            initialized = true;
        }
        if (zs.avail_in == 0) {
            int32_t chunkLen = 0;
            if (!under->ReadRaw(&chunkLen, 4)) return RefillStatus::Error;
            if (chunkLen < 0 || chunkLen > static_cast<int32_t>(kChunkSize)) return RefillStatus::Error;
            if (!under->ReadRaw(inBuf, static_cast<size_t>(chunkLen))) return RefillStatus::Error;
            zs.next_in = inBuf;
            zs.avail_in = static_cast<uInt>(chunkLen);
        }
        const uInt cap = static_cast<uInt>(maxOut);
        zs.next_out = out;
        zs.avail_out = cap;
        const int rc = inflate(&zs, Z_SYNC_FLUSH);
        *outProduced = static_cast<size_t>(cap - zs.avail_out);
        if (rc == Z_OK) return RefillStatus::Ok;
        if (rc == Z_STREAM_END) {
            inflateEnd(&zs);
            initialized = false;
            return RefillStatus::StreamEnd;
        }
        return RefillStatus::Error;
    }

    ~FakeZlibIStream() {
        if (initialized) {
            inflateEnd(&zs);
            initialized = false;
        }
    }
};

static std::vector<uint8_t> MakeSyntheticSavePayload(size_t size, uint32_t seed) {
    std::vector<uint8_t> data(size);
    std::mt19937 rng(seed);
    // Mix zero-runs, repeated structs, and random bytes like a real GameCore save.
    size_t i = 0;
    while (i < size) {
        uint32_t r = rng();
        if ((r & 3u) == 0) {
            size_t run = std::min<size_t>(size - i, 16 + (r % 256));
            std::memset(data.data() + i, static_cast<int>((r >> 8) & 0xFF), run);
            i += run;
        } else {
            size_t run = std::min<size_t>(size - i, 4 + (r % 32));
            for (size_t k = 0; k < run; ++k) {
                data[i + k] = static_cast<uint8_t>(rng() & 0xFF);
            }
            i += run;
        }
    }
    return data;
}

static void TestWriteCoalescerBoundaries() {
    ZlibWriteCoalescer wc;
    assert(wc.EnsureCapacity(64));

    std::vector<uint8_t> captured;
    auto sink = [&](const void* p, size_t n) -> uint32_t {
        const auto* b = static_cast<const uint8_t*>(p);
        captured.insert(captured.end(), b, b + n);
        return 0;
    };

    // Mix 1-byte, 4-byte, exact-boundary, and >cap writes.
    std::vector<uint8_t> expected;
    std::mt19937 rng(12345);
    const size_t sizes[] = {0, 1, 3, 4, 4, 8, 17, 47, 64, 65, 130, 1, 63, 2, 200, 7};
    for (size_t sz : sizes) {
        std::vector<uint8_t> chunk(sz);
        for (size_t i = 0; i < sz; ++i) chunk[i] = static_cast<uint8_t>(rng() & 0xFF);
        expected.insert(expected.end(), chunk.begin(), chunk.end());
        assert(wc.Write(chunk.data(), chunk.size(), sink) == 0);
    }
    assert(wc.Flush(sink) == 0);
    assert(wc.Used() == 0);
    assert(captured == expected);
    assert(wc.Flushes() < wc.AppWrites());

    // Error propagation check.
    wc.Reset();
    uint8_t tmp[100]{};
    auto failSink = [](const void*, size_t) -> uint32_t { return 7; };
    assert(wc.Write(tmp, 100, failSink) == 7);
    std::printf("[PASS] TestWriteCoalescerBoundaries\n");
}

static void TestZeroOverReadAndLevels() {
    // Verify across compression levels 1, 2, 3, 6 and multiple write/read buffer sizes.
    const std::vector<uint8_t> payload = MakeSyntheticSavePayload(512 * 1024 + 3719, 98765);
    const uint8_t trailer[16] = {
        0x02, 0x00, 0x00, 0x00, 0x6b, 0x00, 0x00, 0x00,
        0x43, 0x00, 0x00, 0x00, 0xde, 0xad, 0xbe, 0xef
    };

    for (int level : {1, 2, 3, 6}) {
        FakeCiv6SaveFile file;
        FakeZlibOStream zos;
        zos.under = &file;
        zos.level = level;

        ZlibWriteCoalescer wc;
        assert(wc.EnsureCapacity(65536));

        // Feed payload in tiny random 1..16 byte writes just like GameCore::Serialize.
        std::mt19937 wrng(100 + static_cast<uint32_t>(level));
        size_t pos = 0;
        while (pos < payload.size()) {
            size_t step = 1 + (wrng() % 16);
            if (pos + step > payload.size()) step = payload.size() - pos;
            assert(wc.Write(payload.data() + pos, step, [&](const void* p, size_t n) {
                return zos.WriteSlice(p, n);
            }) == 0);
            pos += step;
        }
        assert(wc.Flush([&](const void* p, size_t n) {
            return zos.WriteSlice(p, n);
        }) == 0);
        zos.FlushAndClose();

        const size_t exactZlibEnd = file.bytes.size();
        // Append trailing non-zlib section immediately after the Z_SYNC_FLUSH chunk.
        file.WriteRaw(trailer, sizeof(trailer));

        // 1. Read back via ZlibReadAheadBuffer in tiny 1..13 byte reads + large reads.
        FakeZlibIStream zis;
        zis.under = &file;
        ZlibReadAheadBuffer rb;
        assert(rb.EnsureCapacity(65536));

        std::vector<uint8_t> decoded(payload.size());
        std::mt19937 rrng(200 + static_cast<uint32_t>(level));
        size_t dpos = 0;
        while (dpos < decoded.size()) {
            size_t step = (rrng() % 5000 == 0) ? (70000 + (rrng() % 4096)) : (1 + (rrng() % 13));
            if (dpos + step > decoded.size()) step = decoded.size() - dpos;
            size_t got = rb.Read(decoded.data() + dpos, step, [&](uint8_t* out, size_t cap, size_t* n) {
                return zis.RefillOne(out, cap, n);
            });
            assert(got == step);
            dpos += got;
        }
        assert(decoded == payload);

        // CRITICAL INVARIANT: underlying cursor MUST sit at exactZlibEnd (ZERO over-read!).
        assert(file.readPos == exactZlibEnd);

        // Verify the trailing non-zlib section reads cleanly right after ZlibIStream finishes.
        uint8_t gotTrailer[16]{};
        assert(file.ReadRaw(gotTrailer, sizeof(gotTrailer)));
        assert(std::memcmp(gotTrailer, trailer, sizeof(trailer)) == 0);
        assert(file.readPos == file.bytes.size());

        // Verify substantial call coalescing on both write and read sides.
        assert(wc.AppWrites() > 50000);
        assert(wc.Flushes() <= 16);
        assert(rb.AppReads() > 10000);
        assert(rb.Refills() <= 32);
    }
    std::printf("[PASS] TestZeroOverReadAndLevels (levels 1,2,3,6; 0 over-read verified)\n");
}

static void TestMultiThreadIndependentStreams() {
    constexpr int kThreads = 8;
    std::atomic<int> passed{0};
    std::vector<std::thread> threads;

    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([t, &passed]() {
            const auto payload = MakeSyntheticSavePayload(128 * 1024 + t * 1337, 5000 + t);
            FakeCiv6SaveFile file;
            FakeZlibOStream zos;
            zos.under = &file;
            zos.level = 1;

            ZlibWriteCoalescer wc;
            assert(wc.EnsureCapacity(32768));
            for (size_t i = 0; i < payload.size(); i += 4) {
                const size_t n = std::min<size_t>(4, payload.size() - i);
                assert(wc.Write(payload.data() + i, n, [&](const void* p, size_t len) {
                    return zos.WriteSlice(p, len);
                }) == 0);
            }
            assert(wc.Flush([&](const void* p, size_t len) {
                return zos.WriteSlice(p, len);
            }) == 0);
            zos.FlushAndClose();

            const size_t zEnd = file.bytes.size();
            uint32_t sentinel = 0xCAFEBABEu ^ static_cast<uint32_t>(t);
            file.WriteRaw(&sentinel, 4);

            FakeZlibIStream zis;
            zis.under = &file;
            ZlibReadAheadBuffer rb;
            assert(rb.EnsureCapacity(32768));

            std::vector<uint8_t> out(payload.size());
            for (size_t i = 0; i < out.size(); i += 4) {
                const size_t n = std::min<size_t>(4, out.size() - i);
                const size_t got = rb.Read(out.data() + i, n, [&](uint8_t* dst, size_t cap, size_t* prod) {
                    return zis.RefillOne(dst, cap, prod);
                });
                assert(got == n);
            }
            assert(out == payload);
            assert(file.readPos == zEnd);
            uint32_t readSentinel = 0;
            assert(file.ReadRaw(&readSentinel, 4));
            assert(readSentinel == sentinel);
            passed.fetch_add(1);
        });
    }
    for (auto& th : threads) th.join();
    assert(passed.load() == kThreads);
    std::printf("[PASS] TestMultiThreadIndependentStreams (%d threads)\n", kThreads);
}

static void TestFastPathSmallCopiesAndThroughput() {
    // 1. Exhaustively verify FastCopySmall + TryWriteFast/TryReadFast for every length 0..33.
    ZlibWriteCoalescer wc;
    assert(wc.EnsureCapacity(1024));
    std::vector<uint8_t> expected;
    uint8_t src[64];
    for (size_t i = 0; i < sizeof(src); ++i) src[i] = static_cast<uint8_t>(0xA5u ^ (i * 13u));

    for (size_t len = 0; len <= 33; ++len) {
        assert(wc.TryWriteFast(src + (len % 17), len));
        if (len > 0) {
            expected.insert(expected.end(), src + (len % 17), src + (len % 17) + len);
        }
    }
    // Verify boundary overflow cleanly returns false without corrupting buffer.
    uint8_t big[1024]{};
    assert(!wc.TryWriteFast(big, sizeof(big)));

    std::vector<uint8_t> flushed;
    assert(wc.Flush([&](const void* p, size_t n) -> uint32_t {
        const auto* b = static_cast<const uint8_t*>(p);
        flushed.insert(flushed.end(), b, b + n);
        return 0;
    }) == 0);
    assert(flushed == expected);

    // Read back with TryReadFast across all lengths 0..33.
    ZlibReadAheadBuffer rb;
    assert(rb.EnsureCapacity(1024));
    size_t feedPos = 0;
    auto refillOnce = [&](uint8_t* out, size_t cap, size_t* got) -> RefillStatus {
        const size_t rem = flushed.size() - feedPos;
        const size_t take = std::min(rem, cap);
        if (take > 0) {
            std::memcpy(out, flushed.data() + feedPos, take);
            feedPos += take;
        }
        *got = take;
        return (feedPos == flushed.size()) ? RefillStatus::StreamEnd : RefillStatus::Ok;
    };
    // Prime buffer with a 0-byte or 1-byte slow Read? Use 1-byte Read on first byte, then TryReadFast.
    // Better: test TryReadFast failure when empty, then fill via Read(1) and verify TryReadFast for rest.
    uint8_t dst[64]{};
    assert(!rb.TryReadFast(dst, 1));
    assert(rb.Read(dst, 1, refillOnce) == 1);
    assert(dst[0] == expected[0]);
    size_t pos = 1;
    for (size_t len = 0; len <= 33 && pos < expected.size(); ++len) {
        const size_t n = std::min(len, expected.size() - pos);
        std::memset(dst, 0xCC, sizeof(dst));
        assert(rb.TryReadFast(dst, n));
        if (n > 0) {
            assert(std::memcmp(dst, expected.data() + pos, n) == 0);
        }
        pos += n;
    }
    while (pos < expected.size()) {
        const size_t n = std::min<size_t>(4, expected.size() - pos);
        assert(rb.TryReadFast(dst, n));
        assert(std::memcmp(dst, expected.data() + pos, n) == 0);
        pos += n;
    }
    assert(!rb.TryReadFast(dst, 1));

    // 2. 10M x 4-byte write throughput check (mirrors a late-game 36 MiB autosave).
    ZlibWriteCoalescer bw;
    assert(bw.EnsureCapacity(65536));
    uint32_t word = 0x12345678u;
    uint64_t flushCount = 0;
    auto t0 = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < 10000000u; ++i) {
        if (!bw.TryWriteFast(&word, 4)) {
            bw.Write(&word, 4, [&](const void*, size_t) -> uint32_t {
                ++flushCount;
                return 0;
            });
        }
    }
    auto t1 = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    assert(bw.AppWrites() == 10000000u);
    assert(flushCount > 600 && flushCount < 620);
    std::printf("[PASS] TestFastPathSmallCopiesAndThroughput (10M x 4B writes in %.2f ms, %llu flushes)\n",
                ms, static_cast<unsigned long long>(flushCount));
}

static void TestFastDeflateEdgeCasesAndZeroOverRead() {
    FastDeflateStream fd;
    assert(fd.EnsureInitialized());

    auto roundTrip = [&](const std::vector<uint8_t>& input, const char* label) -> size_t {
        FakeCiv6SaveFile file;
        auto sink = [&](const uint8_t* chunk, uint32_t len) -> uint32_t {
            assert(len > 0 && len <= kChunkSize);
            file.WriteRaw(&len, 4);
            file.WriteRaw(chunk, len);
            return 0;
        };

        ZlibWriteCoalescer wc;
        assert(wc.EnsureCapacity(65536));
        size_t pos = 0;
        std::mt19937 rng(4242);
        while (pos < input.size()) {
            size_t step = 1 + (rng() % 31);
            if (pos + step > input.size()) step = input.size() - pos;
            assert(wc.Write(input.data() + pos, step, [&](const void* p, size_t n) {
                return fd.Write(static_cast<const uint8_t*>(p), n, sink);
            }) == 0);
            pos += step;
        }
        assert(wc.Flush([&](const void* p, size_t n) {
            return fd.Write(static_cast<const uint8_t*>(p), n, sink);
        }) == 0);
        assert(fd.FinishSyncFlush(sink) == 0);

        const size_t exactZlibEnd = file.bytes.size();
        const uint8_t trailer[12] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0xDE, 0xAD, 0xBE, 0xEF};
        file.WriteRaw(trailer, sizeof(trailer));

        if (!input.empty()) {
            FakeZlibIStream zis;
            zis.under = &file;
            ZlibReadAheadBuffer rb;
            assert(rb.EnsureCapacity(65536));

            std::vector<uint8_t> decoded(input.size());
            size_t dpos = 0;
            while (dpos < decoded.size()) {
                size_t step = 1 + (rng() % 19);
                if (dpos + step > decoded.size()) step = decoded.size() - dpos;
                size_t got = rb.Read(decoded.data() + dpos, step, [&](uint8_t* out, size_t cap, size_t* n) {
                    return zis.RefillOne(out, cap, n);
                });
                assert(got == step);
                dpos += got;
            }
            if (decoded != input) {
                std::fprintf(stderr, "FAIL: FastDeflate mismatch on %s (size=%zu)\n", label, input.size());
                assert(false);
            }
            assert(file.readPos == exactZlibEnd);
        } else {
            assert(exactZlibEnd == 0);
        }

        uint8_t gotTrailer[12]{};
        assert(file.ReadRaw(gotTrailer, sizeof(gotTrailer)));
        assert(std::memcmp(gotTrailer, trailer, sizeof(trailer)) == 0);
        assert(file.readPos == file.bytes.size());
        return exactZlibEnd;
    };

    // 1. Empty stream.
    roundTrip({}, "empty");

    // 2. Boundary sizes (1..32769 + 65536 + 131073).
    const size_t boundarySizes[] = {1, 2, 3, 4, 5, 15, 16, 17, 257, 258, 259, 4096, 32767, 32768, 32769, 65536, 131073};
    for (size_t sz : boundarySizes) {
        roundTrip(MakeSyntheticSavePayload(sz, static_cast<uint32_t>(sz * 7 + 1)), "boundary");
    }

    // 3. Long zero/byte runs (triggers 258-byte max-length matches + dist=1 RLE).
    std::vector<uint8_t> zeros(256 * 1024, 0);
    const size_t zerosComp = roundTrip(zeros, "all-zeros-256k");
    assert(zerosComp < 4096);  // 256 KiB of zeros must compress to < 4 KiB.

    // 4. Pure incompressible random data (must trigger stored-block fallback, bounded expansion).
    std::vector<uint8_t> rnd(128 * 1024);
    std::mt19937 rng(0xBADC0FFE);
    for (auto& b : rnd) b = static_cast<uint8_t>(rng() & 0xFF);
    const size_t rndComp = roundTrip(rnd, "incompressible-128k");
    assert(rndComp < rnd.size() + 512);

    // 5. Realistic structured GameCore-like save (1 MiB) with repeated 64-byte entity records.
    std::vector<uint8_t> structured(1024 * 1024, 0);
    for (size_t i = 0; i < structured.size(); i += 64) {
        uint32_t id = static_cast<uint32_t>(i / 64);
        std::memcpy(structured.data() + i, &id, 4);
        structured[i + 8] = static_cast<uint8_t>(id & 7);
        structured[i + 16] = 0xFF;
        structured[i + 32] = static_cast<uint8_t>((id >> 4) & 0x1F);
        structured[i + 48] = static_cast<uint8_t>((id * 3) & 0xFF);
    }
    const size_t structComp = roundTrip(structured, "structured-1m");
    assert(structComp < structured.size() / 4);

    // 6. Head-to-head 37 MiB benchmark: FastDeflate vs system zlib deflate(level=1).
    constexpr size_t kBenchSize = 37 * 1024 * 1024;
    std::vector<uint8_t> saveData(kBenchSize, 0);
    // Mix ~70% sparse/zero-heavy entity arrays + ~30% semi-random structured fields (realistic ~10:1 Civ6 save).
    std::mt19937 brng(1337);
    for (size_t off = 0; off < kBenchSize; off += 64) {
        const uint32_t r = brng();
        if ((r & 7u) < 5u) {
            uint32_t id = static_cast<uint32_t>(off >> 6);
            std::memcpy(saveData.data() + off, &id, 4);
            saveData[off + 4] = static_cast<uint8_t>(r & 3u);
            saveData[off + 12] = static_cast<uint8_t>((r >> 8) & 15u);
            saveData[off + 24] = 0xFF;
        } else {
            // Copy from a recent pattern or emit mixed ints.
            for (size_t k = 0; k < 64; k += 4) {
                uint32_t v = (brng() & 0xFFFFu);
                std::memcpy(saveData.data() + off + k, &v, 4);
            }
        }
    }

    // Benchmark zlib level 1.
    FakeCiv6SaveFile zFile;
    zFile.bytes.reserve(8 * 1024 * 1024);
    auto tz0 = std::chrono::steady_clock::now();
    {
        FakeZlibOStream zos;
        zos.under = &zFile;
        zos.level = 1;
        for (size_t off = 0; off < saveData.size(); off += 65536) {
            const size_t n = std::min<size_t>(65536, saveData.size() - off);
            zos.WriteSlice(saveData.data() + off, n);
        }
        zos.FlushAndClose();
    }
    auto tz1 = std::chrono::steady_clock::now();
    const double zlibMs = std::chrono::duration<double, std::milli>(tz1 - tz0).count();

    // Benchmark FastDeflate.
    FakeCiv6SaveFile fFile;
    fFile.bytes.reserve(8 * 1024 * 1024);
    auto tf0 = std::chrono::steady_clock::now();
    {
        auto sink = [&](const uint8_t* chunk, uint32_t len) -> uint32_t {
            fFile.WriteRaw(&len, 4);
            fFile.WriteRaw(chunk, len);
            return 0;
        };
        for (size_t off = 0; off < saveData.size(); off += 65536) {
            const size_t n = std::min<size_t>(65536, saveData.size() - off);
            assert(fd.Write(saveData.data() + off, n, sink) == 0);
        }
        assert(fd.FinishSyncFlush(sink) == 0);
    }
    auto tf1 = std::chrono::steady_clock::now();
    const double fastMs = std::chrono::duration<double, std::milli>(tf1 - tf0).count();

    // Verify full 37 MiB FastDeflate output inflates back byte-for-byte with real zlib!
    {
        FakeZlibIStream zis;
        zis.under = &fFile;
        ZlibReadAheadBuffer rb;
        assert(rb.EnsureCapacity(65536));
        std::vector<uint8_t> check(kBenchSize);
        size_t got = rb.Read(check.data(), check.size(), [&](uint8_t* out, size_t cap, size_t* n) {
            return zis.RefillOne(out, cap, n);
        });
        assert(got == kBenchSize);
        assert(check == saveData);
        assert(fFile.readPos == fFile.bytes.size());
    }

    std::printf("[PASS] TestFastDeflateEdgeCasesAndZeroOverRead\n");
    std::printf("       37 MiB bench: zlib(lvl=1) %.1f ms (%.2f MiB) vs FastDeflate %.1f ms (%.2f MiB) [%.2fx speedup, %.0f MiB/s]\n",
                zlibMs, zFile.bytes.size() / 1048576.0,
                fastMs, fFile.bytes.size() / 1048576.0,
                zlibMs / fastMs,
                (kBenchSize / 1048576.0) / (fastMs / 1000.0));
}

}  // namespace

int main() {
    TestWriteCoalescerBoundaries();
    TestZeroOverReadAndLevels();
    TestMultiThreadIndependentStreams();
    TestFastPathSmallCopiesAndThroughput();
    TestFastDeflateEdgeCasesAndZeroOverRead();
    std::printf("ALL SaveFast tests passed.\n");
    return 0;
}
