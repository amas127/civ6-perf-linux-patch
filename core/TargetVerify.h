#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace civ6perf {

// Portable image descriptor populated by the host from HookAPI::GetImageInfo
// (or from a mapped PE buffer in offline tests).
struct ImageView {
    int imageId = 0;       // matches HookImageId
    bool isDx12 = false;
    bool isDx11 = false;
    bool isGameCoreXP2 = false;
    const char* name = "";
    uintptr_t base = 0;
    size_t size = 0;

    bool InBounds(uintptr_t rva, size_t len) const {
        return base != 0 && rva <= size && len <= size - rva;
    }

    const uint8_t* Ptr(uintptr_t rva, size_t len = 1) const {
        return InBounds(rva, len) ? reinterpret_cast<const uint8_t*>(base + rva) : nullptr;
    }

    void* MutPtr(uintptr_t rva, size_t len = 1) const {
        return InBounds(rva, len) ? reinterpret_cast<void*>(base + rva) : nullptr;
    }
};

// Standard FNV-1a 64-bit hash used across all fail-closed binary range checks.
inline uint64_t Fnv1a64(const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < len; ++i) {
        h = (h ^ p[i]) * 0x100000001b3ull;
    }
    return h;
}

struct RangeRef {
    const char* name;
    uint32_t rva;
    uint32_t len;
    uint64_t fnv;
};

// Verifies an array of FNV-1a64 byte ranges against an ImageView.
// Appends human-readable diagnostics for any mismatch to `failed`.
inline bool VerifyRanges(const ImageView& img, const RangeRef* ranges, size_t count, std::string* failed) {
    bool ok = true;
    for (size_t i = 0; i < count; ++i) {
        const RangeRef& r = ranges[i];
        const uint8_t* p = img.Ptr(r.rva, r.len);
        if (!p) {
            if (failed) *failed += (failed->empty() ? "" : ", ") + std::string(r.name) + " (outside image)";
            ok = false;
            continue;
        }
        const uint64_t h = Fnv1a64(p, r.len);
        if (h != r.fnv) {
            if (failed) {
                char buf[220];
                snprintf(buf, sizeof buf, "%s@0x%x (hash %016llx != %016llx%s)",
                         r.name, r.rva,
                         static_cast<unsigned long long>(h),
                         static_cast<unsigned long long>(r.fnv),
                         p[0] == 0xE9 ? "; entry is E9 jmp - hooked by another plugin" : "");
                *failed += (failed->empty() ? "" : ", ") + std::string(buf);
            }
            ok = false;
        }
    }
    return ok;
}

// Entry prologue classification (handles pre-existing MinHook E9 / hot-patch EB jumps).
enum class EntryState { Match, HookedByOther, Mismatch };

inline bool TailMatchesAfterJump(const uint8_t* p, const uint8_t* want, size_t from, size_t len) {
    size_t i = from;
    while (i < len && i < from + 10 && p[i] != want[i] && (p[i] == 0x90 || p[i] == 0xCC)) ++i;
    return i < len && memcmp(p + i, want + i, len - i) == 0;
}

inline EntryState ClassifyPrologue(const uint8_t* p, const uint8_t* want, size_t len) {
    if (!p || !want || len == 0) return EntryState::Mismatch;
    if (memcmp(p, want, len) == 0) return EntryState::Match;
    if (p[0] == 0xE9 && len > 5 && TailMatchesAfterJump(p, want, 5, len)) return EntryState::HookedByOther;
    if (p[0] == 0xEB && len > 2 && TailMatchesAfterJump(p, want, 2, len)) return EntryState::HookedByOther;
    return EntryState::Mismatch;
}

inline bool PrologueUsable(const uint8_t* p, const uint8_t* want, size_t len) {
    return ClassifyPrologue(p, want, len) != EntryState::Mismatch;
}

inline bool MaskedMatch(const uint8_t* p, const uint8_t* want, const uint8_t* mask, size_t len) {
    if (!p || !want || !mask) return false;
    for (size_t i = 0; i < len; ++i) {
        if ((p[i] & mask[i]) != (want[i] & mask[i])) return false;
    }
    return true;
}

inline bool CheckRel32(const ImageView& img, uintptr_t insnRva, size_t dispOff, size_t insnLen, uintptr_t targetRva) {
    const uint8_t* p = img.Ptr(insnRva, insnLen);
    if (!p || dispOff + 4 > insnLen) return false;
    int32_t disp = 0;
    memcpy(&disp, p + dispOff, sizeof disp);
    const intptr_t computed = static_cast<intptr_t>(insnRva) + static_cast<intptr_t>(insnLen) + static_cast<intptr_t>(disp);
    return computed >= 0 && static_cast<uintptr_t>(computed) == targetRva;
}

inline bool FindRel32CallTo(const uint8_t* code, uint32_t span, const uint8_t* expectedTarget) {
    if (!code || span < 5 || !expectedTarget) return false;
    for (uint32_t i = 0; i <= span - 5; ++i) {
        if (code[i] == 0xE8) {
            int32_t rel = 0;
            memcpy(&rel, code + i + 1, sizeof rel);
            if (code + i + 5 + rel == expectedTarget) return true;
        }
    }
    return false;
}

}  // namespace civ6perf
