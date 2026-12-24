#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <mutex>
#endif

namespace civ6perf {

// In-DLL hook manager & multiplexer.
//
// Why this exists:
//   Civ6DllLoader's HookEngine allows at most ONE plugin detour per target address.
//   Inside a host DLL, HookMux:
//     1. Tracks exclusive hooks per address (preventing silent intra-DLL collisions).
//     2. Tracks raw byte patches (Patch/Unpatch) so Shutdown cleans them reliably.
//     3. Provides a zero-allocation, exit-safe pre/post observer chain on a single hooked
//        target (e.g., Platform::File::Close), using native Win32 SRWLOCK on Windows
//        (avoiding libwinpthread mutexes in statically linked DLLs under Wine/Proton).
class HookMux {
public:
    using InstallHookFn = bool (*)(void* target, void* detour, void** original);
    using PatchFn = bool (*)(void* target, const void* bytes, size_t len);
    using UnpatchFn = bool (*)(void* target);

    static constexpr size_t kMaxCloseObservers = 8;

    void Init(InstallHookFn installFn, PatchFn patchFn = nullptr, UnpatchFn unpatchFn = nullptr) {
        ScopedLock lock(mu_);
        installFn_ = installFn;
        patchFn_ = patchFn;
        unpatchFn_ = unpatchFn;
        exclusiveOwners_.clear();
        patches_.clear();
        sharedCloseTarget_ = nullptr;
        sharedCloseInstalled_ = false;
        closeObserverCount_ = 0;
        observersDisabled_.store(false, std::memory_order_release);
    }

    // Lock-free emergency bypass for DLL_PROCESS_DETACH (lpvReserved != nullptr).
    void DisableAllObservers() noexcept {
        observersDisabled_.store(true, std::memory_order_release);
    }

    // Install an exclusive hook owned by `moduleName`.
    bool InstallExclusive(void* target, void* detour, void** original,
                          const char* moduleName, std::string* reason = nullptr) {
        if (!target || !detour || !original) {
            if (reason) *reason = "invalid hook argument";
            return false;
        }
        ScopedLock lock(mu_);
        if (!installFn_) {
            if (reason) *reason = "HookMux not initialized";
            return false;
        }
        const auto it = exclusiveOwners_.find(target);
        if (it != exclusiveOwners_.end()) {
            if (reason) *reason = "target already hooked inside host by module '" + it->second + "'";
            return false;
        }
        *original = nullptr;
        if (!installFn_(target, detour, original) || !*original) {
            if (reason) *reason = "loader refused hook (already held by another plugin?)";
            return false;
        }
        exclusiveOwners_[target] = moduleName ? moduleName : "?";
        return true;
    }

    // Register a shared hook target where multiple modules may observe the same
    // function through a single multiplexer detour installed once.
    bool EnsureSharedHook(void* target, void* muxDetour, void** muxOriginal,
                          const char* label, std::string* reason = nullptr) {
        if (!target || !muxDetour || !muxOriginal) return false;
        ScopedLock lock(mu_);
        if (sharedCloseInstalled_ && sharedCloseTarget_ == target) {
            return true;
        }
        if (!installFn_) {
            if (reason) *reason = "HookMux not initialized";
            return false;
        }
        if (exclusiveOwners_.find(target) != exclusiveOwners_.end()) {
            if (reason) *reason = "target already claimed exclusively";
            return false;
        }
        *muxOriginal = nullptr;
        if (!installFn_(target, muxDetour, muxOriginal) || !*muxOriginal) {
            if (reason) *reason = "loader refused shared hook";
            return false;
        }
        sharedCloseTarget_ = target;
        sharedCloseInstalled_ = true;
        exclusiveOwners_[target] = std::string("shared:") + (label ? label : "mux");
        return true;
    }

    // ---- Shared Platform::File::Close Observer Chain ----
    struct CloseObserver {
        const char* owner = "";
        int priority = 100;
        uint32_t (*preClose)(void* file, void* userCtx) = nullptr;
        void (*postClose)(void* file, uint32_t closeRc, uint32_t preErr, void* userCtx) = nullptr;
        void* userCtx = nullptr;
    };

    void AddCloseObserver(const CloseObserver& obs) {
        ScopedLock lock(mu_);
        if (closeObserverCount_ >= kMaxCloseObservers) return;
        closeObservers_[closeObserverCount_++] = obs;
        std::stable_sort(closeObservers_, closeObservers_ + closeObserverCount_,
                         [](const CloseObserver& a, const CloseObserver& b) {
                             return a.priority < b.priority;
                         });
    }

    void RemoveCloseObservers(const char* owner) {
        if (!owner) return;
        ScopedLock lock(mu_);
        size_t w = 0;
        for (size_t i = 0; i < closeObserverCount_; ++i) {
            const char* o = closeObservers_[i].owner;
            if (!o || std::string(o) != owner) {
                closeObservers_[w++] = closeObservers_[i];
            }
        }
        closeObserverCount_ = w;
    }

    uint32_t DispatchPreClose(void* file) const {
        if (observersDisabled_.load(std::memory_order_acquire)) return 0;
        CloseObserver snap[kMaxCloseObservers];
        size_t n = 0;
        {
            ScopedLock lock(mu_);
            if (observersDisabled_.load(std::memory_order_relaxed) || closeObserverCount_ == 0) return 0;
            n = closeObserverCount_;
            for (size_t i = 0; i < n; ++i) snap[i] = closeObservers_[i];
        }
        uint32_t firstErr = 0;
        for (size_t i = 0; i < n; ++i) {
            if (snap[i].preClose) {
                const uint32_t rc = snap[i].preClose(file, snap[i].userCtx);
                if (rc != 0 && firstErr == 0) firstErr = rc;
            }
        }
        return firstErr;
    }

    void DispatchPostClose(void* file, uint32_t closeRc, uint32_t preErr) const {
        if (observersDisabled_.load(std::memory_order_acquire)) return;
        CloseObserver snap[kMaxCloseObservers];
        size_t n = 0;
        {
            ScopedLock lock(mu_);
            if (observersDisabled_.load(std::memory_order_relaxed) || closeObserverCount_ == 0) return 0 ? void() : void();
            n = closeObserverCount_;
            for (size_t i = 0; i < n; ++i) snap[i] = closeObservers_[i];
        }
        for (size_t i = 0; i < n; ++i) {
            if (snap[i].postClose) {
                snap[i].postClose(file, closeRc, preErr, snap[i].userCtx);
            }
        }
    }

    // ---- Byte Patch Tracking ----
    bool ApplyPatch(void* target, const void* bytes, size_t len,
                    const char* moduleName, std::string* reason = nullptr) {
        ScopedLock lock(mu_);
        if (!patchFn_ || !unpatchFn_) {
            if (reason) *reason = "loader does not offer Patch/Unpatch";
            return false;
        }
        if (!patchFn_(target, bytes, len)) {
            if (reason) *reason = "loader refused patch (overlapping patch or hook)";
            return false;
        }
        patches_.push_back({target, moduleName ? moduleName : "?"});
        return true;
    }

    bool RevertPatch(void* target) {
        ScopedLock lock(mu_);
        if (!unpatchFn_) return false;
        const bool ok = unpatchFn_(target);
        patches_.erase(
            std::remove_if(patches_.begin(), patches_.end(),
                           [target](const PatchRecord& p) { return p.target == target; }),
            patches_.end());
        return ok;
    }

    size_t ExclusiveHookCount() const {
        ScopedLock lock(mu_);
        return exclusiveOwners_.size();
    }

    bool IsOwnedBy(void* target, const char* moduleName) const {
        ScopedLock lock(mu_);
        const auto it = exclusiveOwners_.find(target);
        return it != exclusiveOwners_.end() && moduleName && it->second == moduleName;
    }

private:
#ifdef _WIN32
    using MutexType = SRWLOCK;
    struct ScopedLock {
        SRWLOCK& m;
        explicit ScopedLock(SRWLOCK& lk) : m(lk) { AcquireSRWLockExclusive(&m); }
        ~ScopedLock() { ReleaseSRWLockExclusive(&m); }
    };
    mutable SRWLOCK mu_ = SRWLOCK_INIT;
#else
    using MutexType = std::mutex;
    using ScopedLock = std::lock_guard<std::mutex>;
    mutable std::mutex mu_;
#endif

    struct PatchRecord {
        void* target;
        std::string owner;
    };

    InstallHookFn installFn_ = nullptr;
    PatchFn patchFn_ = nullptr;
    UnpatchFn unpatchFn_ = nullptr;
    std::unordered_map<void*, std::string> exclusiveOwners_;
    std::vector<PatchRecord> patches_;

    void* sharedCloseTarget_ = nullptr;
    bool sharedCloseInstalled_ = false;
    CloseObserver closeObservers_[kMaxCloseObservers]{};
    size_t closeObserverCount_ = 0;
    std::atomic<bool> observersDisabled_{false};
};

}  // namespace civ6perf
