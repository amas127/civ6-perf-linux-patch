// Native unit tests for SqliteFast connection classification & PRAGMA policy.

#include "modules/global/sqlite_fast/SqlitePolicy.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>

using namespace civ6perf::sqlite_fast;

static bool PlanContains(const PragmaPlan& p, const char* needle) {
    for (size_t i = 0; i < p.count; ++i) {
        if (std::strcmp(p.sql[i], needle) == 0) return true;
    }
    return false;
}

static void TestClassification() {
    // Memory DBs
    assert(ClassifyDatabase(nullptr, 0) == DbKind::Memory);
    assert(ClassifyDatabase("", 6) == DbKind::Memory);
    assert(ClassifyDatabase(":memory:", 6) == DbKind::Memory);
    assert(ClassifyDatabase(":MEMORY:", 6) == DbKind::Memory);
    assert(ClassifyDatabase("file:gameplay-1?mode=memory&cache=shared", 0x46) == DbKind::Memory);
    assert(ClassifyDatabase("file:loc-0?MODE=MEMORY&cache=shared", 0x46) == DbKind::Memory);
    assert(ClassifyDatabase("anything.sqlite", kSqliteOpenReadWrite | kSqliteOpenMemory) == DbKind::Memory);

    // Ephemeral debug cache dumps (Windows & POSIX separators, mixed case, URI query)
    assert(ClassifyDatabase("C:\\Users\\steamuser\\Documents\\My Games\\Sid Meier's Civilization VI\\Cache\\DebugGameplay.sqlite", 6)
           == DbKind::DebugCacheDump);
    assert(ClassifyDatabase("/Cache/DebugConfiguration.sqlite", 6) == DbKind::DebugCacheDump);
    assert(ClassifyDatabase("/Cache/debuglocalization.sqlite?cache=private", 6) == DbKind::DebugCacheDump);

    // Persistent disk DBs
    assert(ClassifyDatabase("C:\\Users\\steamuser\\AppData\\Local\\Firaxis Games\\Sid Meier's Civilization VI\\Mods.sqlite", 6)
           == DbKind::PersistentDisk);
    assert(ClassifyDatabase("HallOfFame.sqlite", 6) == DbKind::PersistentDisk);
    assert(ClassifyDatabase("/Cache/Localization.sqlite", 6) == DbKind::PersistentDisk);
    assert(ClassifyDatabase("MyDebugGameplay.sqlite", 6) == DbKind::PersistentDisk);
}

static void TestPragmaPlans() {
    TuningOptions opts{};

    // 1. Memory DB: temp_store + cache_size only (no synchronous/journal_mode)
    {
        PragmaPlan p;
        BuildPragmaPlan("file:gameplay-0?mode=memory&cache=shared", kSqliteOpenReadWrite | 0x40, opts, p);
        assert(p.kind == DbKind::Memory);
        assert(p.count == 2);
        assert(PlanContains(p, "PRAGMA temp_store = MEMORY;"));
        assert(PlanContains(p, "PRAGMA cache_size = -32768;"));
    }

    // 2. Writable DebugGameplay.sqlite dump: all 4 PRAGMAs
    {
        PragmaPlan p;
        BuildPragmaPlan("C:\\Cache\\DebugGameplay.sqlite", kSqliteOpenReadWrite | 4, opts, p);
        assert(p.kind == DbKind::DebugCacheDump);
        assert(p.writable);
        assert(p.count == 4);
        assert(PlanContains(p, "PRAGMA temp_store = MEMORY;"));
        assert(PlanContains(p, "PRAGMA cache_size = -32768;"));
        assert(PlanContains(p, "PRAGMA synchronous = OFF;"));
        assert(PlanContains(p, "PRAGMA journal_mode = MEMORY;"));
    }

    // 3. Read-only DebugGameplay.sqlite: MUST NOT emit write-only PRAGMAs; gets read-only mmap_size
    {
        PragmaPlan p;
        BuildPragmaPlan("C:\\Cache\\DebugGameplay.sqlite", kSqliteOpenReadOnly, opts, p);
        assert(p.kind == DbKind::DebugCacheDump);
        assert(!p.writable);
        assert(p.count == 3);
        assert(PlanContains(p, "PRAGMA temp_store = MEMORY;"));
        assert(PlanContains(p, "PRAGMA cache_size = -32768;"));
        assert(PlanContains(p, "PRAGMA mmap_size = 33554432;"));
    }

    // 3b. Read-only DebugLocalization.sqlite: skips mmap_size to avoid mapping 60+ MiB loc DB
    {
        PragmaPlan p;
        BuildPragmaPlan("C:\\Cache\\DebugLocalization.sqlite", kSqliteOpenReadOnly, opts, p);
        assert(p.kind == DbKind::DebugCacheDump);
        assert(!p.writable);
        assert(p.count == 2);
        assert(!PlanContains(p, "PRAGMA mmap_size = 33554432;"));
    }

    // 4. Writable PersistentDisk (Mods.sqlite): synchronous=NORMAL, NEVER journal_mode
    {
        PragmaPlan p;
        BuildPragmaPlan("C:\\Mods.sqlite", kSqliteOpenReadWrite | 4, opts, p);
        assert(p.kind == DbKind::PersistentDisk);
        assert(p.writable);
        assert(p.count == 3);
        assert(PlanContains(p, "PRAGMA temp_store = MEMORY;"));
        assert(PlanContains(p, "PRAGMA cache_size = -32768;"));
        assert(PlanContains(p, "PRAGMA synchronous = NORMAL;"));
        assert(!PlanContains(p, "PRAGMA journal_mode = MEMORY;"));
    }

    // 5. Read-only PersistentDisk (Mods.sqlite opened RO): NO synchronous PRAGMA, gets read-only mmap_size
    {
        PragmaPlan p;
        BuildPragmaPlan("C:\\Mods.sqlite", kSqliteOpenReadOnly, opts, p);
        assert(p.kind == DbKind::PersistentDisk);
        assert(!p.writable);
        assert(p.count == 3);
        assert(PlanContains(p, "PRAGMA mmap_size = 33554432;"));
        assert(!PlanContains(p, "PRAGMA synchronous = NORMAL;"));
    }

    // 6. Clamping and individual toggles
    {
        assert(ClampCacheSizeKiB(0) == 0);
        assert(ClampCacheSizeKiB(-5) == 0);
        assert(ClampCacheSizeKiB(100) == 2000);
        assert(ClampCacheSizeKiB(999999) == 262144);
        assert(ClampMmapSizeMiB(0) == 0);
        assert(ClampMmapSizeMiB(-1) == 0);
        assert(ClampMmapSizeMiB(32) == 32);
        assert(ClampMmapSizeMiB(1000) == 256);

        TuningOptions off{};
        off.cacheSizeKiB = 0;
        off.mmapSizeMiB = 0;
        off.tempStoreMemory = false;
        off.fastDebugDumps = false;
        off.normalSyncPersistent = false;
        PragmaPlan p;
        BuildPragmaPlan("C:\\Cache\\DebugGameplay.sqlite", kSqliteOpenReadWrite, off, p);
        assert(p.count == 0);
    }
}

int main() {
    TestClassification();
    TestPragmaPlans();
    std::printf("test_sqlite_policy: ALL PASS\n");
    return 0;
}
