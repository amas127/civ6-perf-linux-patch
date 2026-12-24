#include "modules/global/save_list/ReadAheadPool.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

using namespace civ6perf::savelist;

struct FakeDiskFile {
    std::vector<uint8_t> data;
    uintptr_t handle = 0;
};

static uint32_t DirectReadFrom(const FakeDiskFile& f, uint64_t offset, uint64_t len, void* dst, uint64_t* got) {
    if (offset >= f.data.size()) {
        if (got) *got = 0;
        return 0;
    }
    const size_t avail = f.data.size() - static_cast<size_t>(offset);
    const size_t n = std::min<size_t>(avail, static_cast<size_t>(len));
    memcpy(dst, f.data.data() + offset, n);
    if (got) *got = n;
    return 0;
}

int main() {
    std::mt19937 rng(0x5A7E1157u);

    // 1. Sequential tiny reads over a 2 MiB synthetic .Civ6Save (exact save unserialize pattern)
    {
        FakeDiskFile save;
        save.handle = 0x1001;
        save.data.resize(2 * 1024 * 1024);
        for (uint8_t& b : save.data) b = static_cast<uint8_t>(rng() & 0xFF);

        ReadAheadPool<8> pool;
        pool.Configure(128 * 1024, 16 * 1024);

        uint64_t pos = 0;
        std::vector<uint8_t> out;
        out.reserve(save.data.size());
        uint8_t tmp[64];
        while (pos < save.data.size()) {
            const uint64_t chunk = (rng() % 16) + 1;
            uint64_t got = 0;
            bool cached = false;
            const uint32_t rc = pool.Read(
                &save, save.handle, pos, chunk, tmp, &got, &cached,
                [&](uint64_t off, size_t blk, unsigned char* buf, uint64_t* n) {
                    return DirectReadFrom(save, off, blk, buf, n);
                },
                [&](uint64_t off, uint64_t len, void* d, uint64_t* n) {
                    return DirectReadFrom(save, off, len, d, n);
                });
            assert(rc == 0);
            assert(got > 0);
            out.insert(out.end(), tmp, tmp + got);
            pos += got;
        }
        assert(out == save.data);
        // 2 MiB / 128 KiB = 16-18 disk refills (slight overlap at chunk boundaries) vs ~246k app reads!
        assert(pool.Stats().diskRefills <= 18);
        assert(pool.Stats().appReads > 200000);
        printf("PASS: sequential 2 MiB save (%llu reads -> %llu disk refills, %.0fx reduction)\n",
               static_cast<unsigned long long>(pool.Stats().appReads),
               static_cast<unsigned long long>(pool.Stats().diskRefills),
               static_cast<double>(pool.Stats().appReads) / static_cast<double>(pool.Stats().diskRefills));
    }

    // 2. Random seeks, EOF boundary, large bypass, multi-file LRU eviction (12 files > 8 slots)
    {
        std::vector<FakeDiskFile> files(12);
        for (size_t i = 0; i < files.size(); ++i) {
            files[i].handle = 0x2000 + i;
            files[i].data.resize(100 * 1024 + i * 1337);
            for (uint8_t& b : files[i].data) b = static_cast<uint8_t>(rng() & 0xFF);
        }

        ReadAheadPool<8> pool;
        pool.Configure(32 * 1024, 4 * 1024);

        std::vector<uint8_t> gotBuf(8192);
        std::vector<uint8_t> expBuf(8192);
        for (int iter = 0; iter < 30000; ++iter) {
            const FakeDiskFile& f = files[rng() % files.size()];
            uint64_t off = rng() % (f.data.size() + 64);
            uint64_t len = (rng() % 20 == 0) ? (4096 + (rng() % 2048)) : ((rng() % 256) + 1);

            uint64_t expGot = 0, actGot = 0;
            bool cached = false;
            assert(DirectReadFrom(f, off, len, expBuf.data(), &expGot) == 0);
            const uint32_t rc = pool.Read(
                &f, f.handle, off, len, gotBuf.data(), &actGot, &cached,
                [&](uint64_t o, size_t blk, unsigned char* buf, uint64_t* n) {
                    return DirectReadFrom(f, o, blk, buf, n);
                },
                [&](uint64_t o, uint64_t l, void* d, uint64_t* n) {
                    return DirectReadFrom(f, o, l, d, n);
                });
            assert(rc == 0);
            assert(actGot == expGot);
            assert(memcmp(gotBuf.data(), expBuf.data(), static_cast<size_t>(expGot)) == 0);
        }
        assert(pool.Stats().evictions > 0);
        assert(pool.Stats().directBypasses > 0);
        printf("PASS: multi-file random + EOF + LRU (%llu evictions, 30000 ops 100%% identical)\n",
               static_cast<unsigned long long>(pool.Stats().evictions));
    }

    // 3. Exact invalidation on Close + stale handle detection when GameFile struct is reused
    {
        FakeDiskFile f;
        f.handle = 0x3001;
        f.data.assign(4096, 0xAA);

        ReadAheadPool<8> pool;
        pool.Configure(16 * 1024, 4 * 1024);

        uint8_t buf[16]{};
        uint64_t got = 0;
        bool cached = false;
        auto doRead = [&]() {
            return pool.Read(
                &f, f.handle, 0, 16, buf, &got, &cached,
                [&](uint64_t o, size_t blk, unsigned char* b, uint64_t* n) { return DirectReadFrom(f, o, blk, b, n); },
                [&](uint64_t o, uint64_t l, void* d, uint64_t* n) { return DirectReadFrom(f, o, l, d, n); });
        };

        assert(doRead() == 0 && got == 16 && buf[0] == 0xAA);
        // Simulate Close + reopen with new content
        assert(pool.Invalidate(&f) == true);
        f.data.assign(4096, 0xBB);
        assert(doRead() == 0 && got == 16 && buf[0] == 0xBB);

        // Simulate GameFile memory reuse with a DIFFERENT OS handle (even without Close)
        f.handle = 0x3002;
        f.data.assign(4096, 0xCC);
        assert(doRead() == 0 && got == 16 && buf[0] == 0xCC);
        assert(pool.Stats().staleHandleDrops == 1);
        printf("PASS: Close invalidation + stale-handle drop\n");
    }

    printf("ALL ReadAheadPool tests PASSED!\n");
    return 0;
}
