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
inline constexpr int kSqliteOpenCreate    = 0x00000004;
inline constexpr int kSqliteOpenUri       = 0x00000040;
inline constexpr int kSqliteOpenMemory    = 0x00000080;

enum class DbKind : uint8_t {
    Memory = 0,
    DebugCacheDump = 1,
    PersistentDisk = 2,
};

struct TuningOptions {
    int cacheSizeKiB = 32768;         // 32 MiB negative cache_size; 0 = leave SQLite default
    int mmapSizeMiB = 32;             // 32 MiB PRAGMA mmap_size on read-only non-Localization disk DBs; 0 = off
    bool tempStoreMemory = true;      // PRAGMA temp_store = MEMORY
    bool fastDebugDumps = true;       // synchronous=OFF + journal_mode=MEMORY on Debug*.sqlite dumps
    bool normalSyncPersistent = true; // synchronous=NORMAL on writable persistent disk DBs
    bool immutableReadOnly = true;    // Open static read-only on-disk DBs with ?immutable=1 URI (skips Wine lock/stat syscalls)
};

struct PragmaPlan {
    static constexpr size_t kMaxPragmas = 6;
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

inline bool StartsWithCaseInsensitive(const char* str, const char* prefix) {
    if (!str || !prefix) return false;
    while (*prefix) {
        if (*str == '\0') return false;
        if (std::tolower(static_cast<unsigned char>(*str++)) !=
            std::tolower(static_cast<unsigned char>(*prefix++))) {
            return false;
        }
    }
    return true;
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
        out.Push("PRAGMA locking_mode = EXCLUSIVE;");
    } else if (out.kind == DbKind::PersistentDisk && out.writable && opts.normalSyncPersistent) {
        // Keep journal_mode unchanged on persistent DBs to avoid -wal/-shm compatibility hazards
        // with read-only opens or external single-file copies.
        out.Push("PRAGMA synchronous = NORMAL;");
    }
}

// Returns true iff a read-only on-disk DB open can safely use SQLite's `?immutable=1` URI
// mode to eliminate per-query Win32/Wine file locking (ZwLockFile/ZwUnlockFile) and
// -journal/-wal stat syscalls (ZwQueryFullAttributesFile).
// Explicitly excludes interactive/mutable user DBs (Mods.sqlite, HallOfFame.sqlite) that
// may be written by another connection during the same session.
inline bool ShouldUseImmutableUri(const char* path, int sqliteFlags, const TuningOptions& opts) {
    if (!opts.immutableReadOnly) return false;
    if (!path || path[0] == '\0' || path[0] == ':') return false;
    if ((sqliteFlags & (kSqliteOpenReadWrite | kSqliteOpenCreate | kSqliteOpenMemory)) != 0) return false;
    if (detail::StartsWithCaseInsensitive(path, "file:")) return false;
    // Skip UNC network paths (\\server\share or //server/share).
    if ((path[0] == '\\' && path[1] == '\\') || (path[0] == '/' && path[1] == '/')) return false;
    if (ClassifyDatabase(path, sqliteFlags) == DbKind::Memory) return false;

    const char* base = detail::BaseName(path);
    char clean[128];
    size_t len = 0;
    while (base[len] != '\0' && base[len] != '?' && len + 1 < sizeof(clean)) {
        clean[len] = base[len];
        ++len;
    }
    clean[len] = '\0';

    if (detail::EqualsCaseInsensitive(clean, "Mods.sqlite") ||
        detail::EqualsCaseInsensitive(clean, "HallOfFame.sqlite")) {
        return false;
    }
    return true;
}

// Formats a zero-alloc SQLite `?immutable=1` URI into `outBuf`. Returns false on overflow.
inline bool BuildImmutableUri(const char* path, char* outBuf, size_t outCap) {
    if (!path || path[0] == '\0' || !outBuf || outCap < 32) return false;

    const bool isWinDrive = (std::isalpha(static_cast<unsigned char>(path[0])) != 0) &&
                            (path[1] == ':') && (path[2] == '\\' || path[2] == '/');
    const bool isPosixAbs = (path[0] == '/');
    const char* prefix = isWinDrive ? "file:///" : (isPosixAbs ? "file://" : "file:");
    const char* suffix = "?immutable=1";

    size_t pos = 0;
    auto appendStr = [&](const char* s) -> bool {
        while (*s) {
            if (pos + 1 >= outCap) return false;
            outBuf[pos++] = *s++;
        }
        return true;
    };
    auto appendChar = [&](char c) -> bool {
        if (pos + 1 >= outCap) return false;
        outBuf[pos++] = c;
        return true;
    };

    if (!appendStr(prefix)) return false;
    for (const char* p = path; *p != '\0'; ++p) {
        const char c = *p;
        if (c == '\\') {
            if (!appendChar('/')) return false;
        } else if (c == '%') {
            if (!appendStr("%25")) return false;
        } else if (c == '?') {
            if (!appendStr("%3F")) return false;
        } else if (c == '#') {
            if (!appendStr("%23")) return false;
        } else {
            if (!appendChar(c)) return false;
        }
    }
    if (!appendStr(suffix)) return false;
    outBuf[pos] = '\0';
    return true;
}

}  // namespace civ6perf::sqlite_fast
