#pragma once

// Shared Platform::File::Close multiplexer hook for Global modules.
// Any Global module (FastIO, SaveList, future I/O caches) calls EnsureSharedCloseHook()
// and registers a HookMux::CloseObserver without cross-DLL exports or load-order coupling.
//
// Process-exit safe: DisableSharedCloseHook() atomically clears g_sharedCloseMux during
// DLL_PROCESS_DETACH so late Close() calls from CivilizationVI.exe during LdrShutdownProcess
// immediately pass through to g_origPlatformFileClose with zero locks or memory reads.

#include "HookMux.h"
#include <atomic>
#include <cstdint>
#include <string>

#ifdef _WIN32

namespace civ6perf {

namespace detail {

typedef uint32_t(__fastcall* FnPlatformFileClose)(void* file);

inline std::atomic<HookMux*> g_sharedCloseMux{nullptr};
inline FnPlatformFileClose g_origPlatformFileClose = nullptr;

inline uint32_t __fastcall Detour_SharedPlatformFileClose(void* file) {
    HookMux* const mux = g_sharedCloseMux.load(std::memory_order_acquire);
    if (!mux) {
        return g_origPlatformFileClose(file);
    }
    const uint32_t preErr = mux->DispatchPreClose(file);
    const uint32_t closeRc = g_origPlatformFileClose(file);
    if (HookMux* const muxAfter = g_sharedCloseMux.load(std::memory_order_acquire)) {
        muxAfter->DispatchPostClose(file, closeRc, preErr);
    }
    return preErr ? preErr : closeRc;
}

}  // namespace detail

inline bool EnsureSharedCloseHook(HookMux* mux, void* closeTarget, std::string* reason = nullptr) {
    if (!mux || !closeTarget) return false;
    detail::g_sharedCloseMux.store(mux, std::memory_order_release);
    return mux->EnsureSharedHook(
        closeTarget,
        reinterpret_cast<void*>(&detail::Detour_SharedPlatformFileClose),
        reinterpret_cast<void**>(&detail::g_origPlatformFileClose),
        "Platform::File::Close",
        reason);
}

inline void DisableSharedCloseHook() noexcept {
    if (HookMux* const mux = detail::g_sharedCloseMux.exchange(nullptr, std::memory_order_acq_rel)) {
        mux->DisableAllObservers();
    }
}

}  // namespace civ6perf

#endif  // _WIN32
