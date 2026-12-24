#pragma once

#include <cstdint>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <intrin.h>
#endif

namespace civ6perf {

// Optional CPUID probe callback for deterministic unit testing of hybrid CPU topology.
using CpuIdProbeFn = void (*)(int out[4], int leaf, int subleaf, int logicalCpu);

// Detects hybrid CPU P-core bitmask via CPUID leaf 0x1A (coreType == 0x40 = Intel Core / P-core,
// 0x20 = Intel Atom / E-core). Returns 0 on uniform/non-hybrid CPUs or if fewer than 4 P-threads
// or 0 E-threads are present (fail-safe).
inline uint64_t DetectHybridPCoreMask(uint64_t procMask, int* outPCount, int* outECount,
                                      CpuIdProbeFn probeOverride = nullptr) {
    if (outPCount) *outPCount = 0;
    if (outECount) *outECount = 0;
    if (procMask == 0) return 0;

    int regs0[4] = {};
    if (probeOverride) {
        probeOverride(regs0, 0, 0, -1);
    } else {
#ifdef _WIN32
        __cpuid(regs0, 0);
#elif defined(__x86_64__) || defined(__i386__)
        __asm__ __volatile__("cpuid"
                             : "=a"(regs0[0]), "=b"(regs0[1]), "=c"(regs0[2]), "=d"(regs0[3])
                             : "a"(0), "c"(0));
#else
        return 0;
#endif
    }
    if (regs0[0] < 0x1A) return 0;

#ifdef _WIN32
    HANDLE hThread = GetCurrentThread();
    DWORD_PTR origMask = 0;
    bool haveOrigMask = false;
#endif

    uint64_t pMask = 0;
    int pCnt = 0;
    int eCnt = 0;

    for (int b = 0; b < 64; ++b) {
        const uint64_t bit = (1ull << b);
        if ((procMask & bit) == 0) continue;

        if (!probeOverride) {
#ifdef _WIN32
            const DWORD_PTR prev = SetThreadAffinityMask(hThread, static_cast<DWORD_PTR>(bit));
            if (prev == 0) continue;
            if (!haveOrigMask) {
                origMask = prev;
                haveOrigMask = true;
            }
#else
            // Live per-CPU affinity probing is Windows-only; POSIX tests use probeOverride.
            break;
#endif
        }

        int regs1A[4] = {};
        if (probeOverride) {
            probeOverride(regs1A, 0x1A, 0, b);
        } else {
#if defined(__x86_64__) || defined(__i386__)
            __asm__ __volatile__("cpuid"
                                 : "=a"(regs1A[0]), "=b"(regs1A[1]), "=c"(regs1A[2]), "=d"(regs1A[3])
                                 : "a"(0x1A), "c"(0));
#endif
        }
        const uint8_t coreType = static_cast<uint8_t>((static_cast<uint32_t>(regs1A[0]) >> 24) & 0xFFu);
        if (coreType == 0x40u) {
            pMask |= bit;
            ++pCnt;
        } else if (coreType == 0x20u) {
            ++eCnt;
        }
    }

#ifdef _WIN32
    if (haveOrigMask && !probeOverride) {
        SetThreadAffinityMask(hThread, origMask);
    }
#endif

    if (outPCount) *outPCount = pCnt;
    if (outECount) *outECount = eCnt;
    if (pCnt < 4 || eCnt == 0) return 0;
    return pMask;
}

#ifdef _WIN32
inline bool IsRunningUnderWine() {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    return ntdll && GetProcAddress(ntdll, "wine_get_version") != nullptr;
}

inline std::wstring GetModuleDirectory(const void* addrInModule) {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(addrInModule), &self) ||
        !self) {
        return {};
    }
    wchar_t buf[1024] = {};
    const DWORD n = GetModuleFileNameW(self, buf, 1023);
    if (n == 0) return {};
    const std::wstring p(buf, n);
    const size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring{} : p.substr(0, slash);
}

inline std::wstring ParentDirectory(const std::wstring& dir) {
    if (dir.empty()) return {};
    size_t end = dir.size();
    while (end > 0 && (dir[end - 1] == L'\\' || dir[end - 1] == L'/')) --end;
    const size_t slash = dir.find_last_of(L"\\/", end > 0 ? end - 1 : 0);
    return slash == std::wstring::npos ? std::wstring{} : dir.substr(0, slash);
}

inline std::wstring GetCiv6LogsDir() {
    wchar_t base[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH)) return {};
    return std::wstring(base) + L"\\Firaxis Games\\Sid Meier's Civilization VI\\Logs";
}

inline bool FileExistsW(const std::wstring& path) {
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

// Allocate RW memory within +-2 GB of `nearAddr` (reachable by a 5-byte x64 rel32 call/jmp).
inline uint8_t* AllocNearExecutable(const void* nearAddr, size_t size) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
    const uintptr_t minApp = reinterpret_cast<uintptr_t>(si.lpMinimumApplicationAddress);
    const uintptr_t maxApp = reinterpret_cast<uintptr_t>(si.lpMaximumApplicationAddress);
    const uintptr_t t = reinterpret_cast<uintptr_t>(nearAddr);
    const uintptr_t reach = 0x7FF00000;
    const uintptr_t lo = (t > reach + minApp) ? t - reach : minApp;
    const uintptr_t hi = (maxApp - t > reach) ? t + reach : maxApp;
    MEMORY_BASIC_INFORMATION mbi{};
    for (uintptr_t a = (t / gran) * gran; a >= lo && a >= gran;) {
        if (!VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof mbi)) break;
        if (mbi.State == MEM_FREE) {
            void* p = VirtualAlloc(reinterpret_cast<void*>(a), size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (p) return static_cast<uint8_t*>(p);
        }
        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.State == MEM_FREE ? mbi.BaseAddress : mbi.AllocationBase);
        if (base < gran) break;
        const uintptr_t next = ((base - 1) / gran) * gran;
        if (next >= a) break;
        a = next;
    }
    for (uintptr_t a = ((t + gran - 1) / gran) * gran; a <= hi;) {
        if (!VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof mbi)) break;
        if (mbi.State == MEM_FREE) {
            void* p = VirtualAlloc(reinterpret_cast<void*>(a), size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (p) return static_cast<uint8_t*>(p);
        }
        const uintptr_t endR = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        const uintptr_t next = ((endR + gran - 1) / gran) * gran;
        if (next <= a) break;
        a = next;
    }
    return nullptr;
}

inline bool FitsRel32(const void* from, const void* to) {
    const intptr_t d = reinterpret_cast<intptr_t>(to) - reinterpret_cast<intptr_t>(from);
    return d >= INT32_MIN && d <= INT32_MAX;
}
#endif

}  // namespace civ6perf
