#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace civ6perf {

// In-DLL hook manager & multiplexer.
//
// Why this exists:
//   Civ6DllLoader's HookEngine allows at most ONE plugin detour per target address.
//   Inside a host DLL, HookMux:
//     1. Tracks exclusive hooks per address (preventing silent intra-DLL collisions).
//     2. Tracks raw byte patches (Patch/Unpatch) so Shutdown cleans them reliably.
//     3. Provides SharedEventMux<Args...> (pre/post observer chains on a single hooked
//        target, e.g., Platform::File::Close), allowing multiple independent feature
//        modules to observe the same engine function with zero cross-DLL coupling.
class HookMux {
public:
    using InstallHookFn = bool (*)(void* target, void* detour, void** original);
    using PatchFn = bool (*)(void* target, const void* bytes, size_t len);
    using UnpatchFn = bool (*)(void* target);

    void Init(InstallHookFn installFn, PatchFn patchFn = nullptr, UnpatchFn unpatchFn = nullptr) {
        std::lock_guard<std::mutex> lock(mu_);
        installFn_ = installFn;
        patchFn_ = patchFn;
        unpatchFn_ = unpatchFn;
        exclusiveOwners_.clear();
        patches_.clear();
        sharedCloseTarget_ = nullptr;
        sharedCloseInstalled_ = false;
        closeObservers_.clear();
    }

    // Install an exclusive hook owned by `moduleName`.
    // Fails cleanly if another module in this host already claimed `target`
    // or if the loader rejects the hook.
    bool InstallExclusive(void* target, void* detour, void** original,
                          const char* moduleName, std::string* reason = nullptr) {
        if (!target || !detour || !original) {
            if (reason) *reason = "invalid hook argument";
            return false;
        }
        std::lock_guard<std::mutex> lock(mu_);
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
    // Returns true if `detour` is now installed (either newly or previously for this target).
    bool EnsureSharedHook(void* target, void* muxDetour, void** muxOriginal,
                          const char* label, std::string* reason = nullptr) {
        if (!target || !muxDetour || !muxOriginal) return false;
        std::lock_guard<std::mutex> lock(mu_);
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
    // Allows FastIO, SaveList, or future I/O modules to observe Close(GameFile*)
    // cleanly on a single hooked site in deterministic priority order.
    struct CloseObserver {
        const char* owner = "";
        int priority = 100;
        // PreClose runs right before vanilla Close(file). Return non-zero error code if flush failed.
        uint32_t (*preClose)(void* file, void* userCtx) = nullptr;
        // PostClose runs right after vanilla Close(file) with the return code.
        void (*postClose)(void* file, uint32_t closeRc, uint32_t preErr, void* userCtx) = nullptr;
        void* userCtx = nullptr;
    };

    void AddCloseObserver(const CloseObserver& obs) {
        std::lock_guard<std::mutex> lock(mu_);
        closeObservers_.push_back(obs);
        std::stable_sort(closeObservers_.begin(), closeObservers_.end(),
                         [](const CloseObserver& a, const CloseObserver& b) {
                             return a.priority < b.priority;
                         });
    }

    void RemoveCloseObservers(const char* owner) {
        if (!owner) return;
        std::lock_guard<std::mutex> lock(mu_);
        closeObservers_.erase(
            std::remove_if(closeObservers_.begin(), closeObservers_.end(),
                           [owner](const CloseObserver& o) {
                               return o.owner && std::string(o.owner) == owner;
                           }),
            closeObservers_.end());
    }

    uint32_t DispatchPreClose(void* file) const {
        // Snapshot under lock so callbacks never run while holding HookMux::mu_.
        std::vector<CloseObserver> snap;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (closeObservers_.empty()) return 0;
            snap = closeObservers_;
        }
        uint32_t firstErr = 0;
        for (const auto& obs : snap) {
            if (obs.preClose) {
                const uint32_t rc = obs.preClose(file, obs.userCtx);
                if (rc != 0 && firstErr == 0) firstErr = rc;
            }
        }
        return firstErr;
    }

    void DispatchPostClose(void* file, uint32_t closeRc, uint32_t preErr) const {
        std::vector<CloseObserver> snap;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (closeObservers_.empty()) return;
            snap = closeObservers_;
        }
        for (const auto& obs : snap) {
            if (obs.postClose) {
                obs.postClose(file, closeRc, preErr, obs.userCtx);
            }
        }
    }

    // ---- Byte Patch Tracking ----
    bool ApplyPatch(void* target, const void* bytes, size_t len,
                    const char* moduleName, std::string* reason = nullptr) {
        std::lock_guard<std::mutex> lock(mu_);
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
        std::lock_guard<std::mutex> lock(mu_);
        if (!unpatchFn_) return false;
        const bool ok = unpatchFn_(target);
        patches_.erase(
            std::remove_if(patches_.begin(), patches_.end(),
                           [target](const PatchRecord& p) { return p.target == target; }),
            patches_.end());
        return ok;
    }

    size_t ExclusiveHookCount() const {
        std::lock_guard<std::mutex> lock(mu_);
        return exclusiveOwners_.size();
    }

    bool IsOwnedBy(void* target, const char* moduleName) const {
        std::lock_guard<std::mutex> lock(mu_);
        const auto it = exclusiveOwners_.find(target);
        return it != exclusiveOwners_.end() && moduleName && it->second == moduleName;
    }

private:
    struct PatchRecord {
        void* target;
        std::string owner;
    };

    mutable std::mutex mu_;
    InstallHookFn installFn_ = nullptr;
    PatchFn patchFn_ = nullptr;
    UnpatchFn unpatchFn_ = nullptr;
    std::unordered_map<void*, std::string> exclusiveOwners_;
    std::vector<PatchRecord> patches_;

    void* sharedCloseTarget_ = nullptr;
    bool sharedCloseInstalled_ = false;
    std::vector<CloseObserver> closeObservers_;
};

}  // namespace civ6perf
