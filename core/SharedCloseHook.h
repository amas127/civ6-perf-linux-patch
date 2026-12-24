#pragma once

// Shared Platform::File::Close multiplexer hook for Global modules.
// Any Global module (FastIO, SaveList, future I/O caches) calls EnsureSharedCloseHook()
// and registers a HookMux::CloseObserver without cross-DLL exports or load-order coupling.

#include "HookMux.h"
#include <cstdint>
#include <string>

#ifdef _WIN32

namespace civ6perf {

namespace detail {

typedef uint32_t(__fastcall* FnPlatformFileClose)(void* file);

inline HookMux* g_sharedCloseMux = nullptr;
inline FnPlatformFileClose g_origPlatformFileClose = nullptr;

inline uint32_t __fastcall Detour_SharedPlatformFileClose(void* file) {
    const uint32_t preErr = g_sharedCloseMux ? g_sharedCloseMux->DispatchPreClose(file) : 0;
    const uint32_t closeRc = g_origPlatformFileClose(file);
    if (g_sharedCloseMux) g_sharedCloseMux->DispatchPostClose(file, closeRc, preErr);
    return preErr ? preErr : closeRc;
}

}  // namespace detail

inline bool EnsureSharedCloseHook(HookMux* mux, void* closeTarget, std::string* reason = nullptr) {
    if (!mux || !closeTarget) return false;
    detail::g_sharedCloseMux = mux;
    return mux->EnsureSharedHook(
        closeTarget,
        reinterpret_cast<void*>(&detail::Detour_SharedPlatformFileClose),
        reinterpret_cast<void**>(&detail::g_origPlatformFileClose),
        "Platform::File::Close",
        reason);
}

}  // namespace civ6perf

#endif  // _WIN32
