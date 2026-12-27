#pragma once

// Portable SQLite connection classification & PRAGMA tuning policy.
// Separated from Windows/MinHook code so it can be exhaustively unit-tested natively.

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace civ6perf::sqlite_fast {

// SQLite open flags (from sqlite3.h).
inline constexpr int kSqliteOpenReadOnly  = 0x00000001;
inline constexpr int kSqliteOpenReadWrite = 0x00000002;
inline constexpr int kSqliteOpenMemory    = 0x00000080;

enum class DbKind : uint8_t {
    Memory = 0,
    DebugCacheDump = 1,
    PersistentDisk = 2,
};

struct TuningOptions {
    int cacheSizeKiB = 32768;       // 32 MiB negative cache_size; 0 = leave SQLite default
    int mmapSizeMiB = 32;           // 32 MiB PRAGMA mmap_size on read-only non-Localization disk DBs; 0 = off
    bool tempStoreMemory = true;    // PRAGMA temp_store = MEMORY
    bool fastDebugDumps = true;     // synchronous=OFF + journal_mode=MEMORY on Debug*.sqlite dumps
    bool normalSyncPersistent = true; // synchronous=NORMAL on writable persistent disk DBs
};

struct PragmaPlan {
    static constexpr size_t kMaxPragmas = 5;
    DbKind kind = DbKind::PersistentDisk;
    bool writable = false;
    size_t count = 0;
    char sql[kMaxPragmas][64]{};

    void Push(const char* stmt) {
        if (count >= kMaxPragmas || !stmt) return;
        snprintf(sql[count], sizeof(sql[count]), "%s", stmt);
        ++count;
    }
};

namespace detail {

inline bool EqualsCaseInsensitive(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        const unsigned char ca = static_cast<unsigned char>(*a++);
        const unsigned char cb = static_cast<unsigned char>(*b++);
        if (std::tolower(ca) != std::tolower(cb)) return false;
    }
    return *a == '\0' && *b == '\0';
}

inline bool ContainsCaseInsensitive(const char* haystack, const char* needle) {
    if (!haystack || !needle || *needle == '\0') return false;
    const size_t nlen = std::strlen(needle);
    for (const char* p = haystack; *p != '\0'; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] != '\0' &&
               std::tolower(static_cast<unsigned char>(p[i])) ==
               std::tolower(static_cast<unsigned char>(needle[i]))) {
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

inline const char* BaseName(const char* path) {
    if (!path) return "";
    const char* last = path;
    for (const char* p = path; *p != '\0'; ++p) {
        if (*p == '/' || *p == '\\') last = p + 1;
    }
    return last;
}

}  // namespace detail

inline DbKind ClassifyDatabase(const char* path, int sqliteFlags) {
    if (!path || path[0] == '\0') return DbKind::Memory;
    if ((sqliteFlags & kSqliteOpenMemory) != 0) return DbKind::Memory;
    if (detail::EqualsCaseInsensitive(path, ":memory:")) return DbKind::Memory;
    if (detail::ContainsCaseInsensitive(path, "mode=memory")) return DbKind::Memory;

    // Strip any URI query string before comparing basename.
    const char* base = detail::BaseName(path);
    char clean[128];
    size_t len = 0;
    while (base[len] != '\0' && base[len] != '?' && len + 1 < sizeof(clean)) {
        clean[len] = base[len];
        ++len;
    }
    clean[len] = '\0';

    // Ephemeral scratch dumps overwritten from RAM on every content configure/load.
    if (detail::EqualsCaseInsensitive(clean, "DebugGameplay.sqlite") ||
        detail::EqualsCaseInsensitive(clean, "DebugConfiguration.sqlite") ||
        detail::EqualsCaseInsensitive(clean, "DebugLocalization.sqlite")) {
        return DbKind::DebugCacheDump;
    }

    return DbKind::PersistentDisk;
}

inline int ClampCacheSizeKiB(int kib) {
    if (kib <= 0) return 0;
    if (kib < 2000) return 2000;
    if (kib > 262144) return 262144;
    return kib;
}

inline int ClampMmapSizeMiB(int mib) {
    if (mib <= 0) return 0;
    if (mib > 256) return 256;
    return mib;
}

inline void BuildPragmaPlan(const char* path, int sqliteFlags, const TuningOptions& opts, PragmaPlan& out) {
    out = PragmaPlan{};
    out.kind = ClassifyDatabase(path, sqliteFlags);
    out.writable = (sqliteFlags & kSqliteOpenReadWrite) != 0;

    if (opts.tempStoreMemory) {
        out.Push("PRAGMA temp_store = MEMORY;");
    }

    const int cacheKiB = ClampCacheSizeKiB(opts.cacheSizeKiB);
    if (cacheKiB > 0) {
        char buf[64];
        snprintf(buf, sizeof(buf), "PRAGMA cache_size = -%d;", cacheKiB);
        out.Push(buf);
    }

    const int mmapMiB = ClampMmapSizeMiB(opts.mmapSizeMiB);
    const bool isLocDb = detail::ContainsCaseInsensitive(path, "Localization");
    if (mmapMiB > 0 && out.kind != DbKind::Memory && !out.writable && !isLocDb) {
        char buf[64];
        snprintf(buf, sizeof(buf), "PRAGMA mmap_size = %llu;",
                 static_cast<unsigned long long>(mmapMiB) * 1024ULL * 1024ULL);
        out.Push(buf);
    }

    if (out.kind == DbKind::DebugCacheDump && out.writable && opts.fastDebugDumps) {
        out.Push("PRAGMA synchronous = OFF;");
        out.Push("PRAGMA journal_mode = MEMORY;");
    } else if (out.kind == DbKind::PersistentDisk && out.writable && opts.normalSyncPersistent) {
        // Keep journal_mode unchanged on persistent DBs to avoid -wal/-shm compatibility hazards
        // with read-only opens or external single-file copies.
        out.Push("PRAGMA synchronous = NORMAL;");
    }
}

}  // namespace civ6perf::sqlite_fast
