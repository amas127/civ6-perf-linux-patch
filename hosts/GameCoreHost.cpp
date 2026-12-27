// Civ6PerfLinux_GameCore - Extensible GameCore plugin host for Civ6DllLoader.
// Reloaded cleanly on every GameCore_XP2 session load; orchestrates all registered
// GameCore IPerfModule instances with per-module isolation, HookMux, unified INI & logging.
//
// Process-exit safety: host state is immortal during ExitProcess (lpvReserved != nullptr)
// while still freeing cleanly on explicit FreeLibrary after OnUnload().

#ifndef CIV6_PLUGIN_GAMECORE
#define CIV6_PLUGIN_GAMECORE
#endif
#include "HookAPI.h"
#include "../core/Config.h"
#include "../core/HookMux.h"
#include "../core/Logger.h"
#include "../core/Module.h"
#include "../core/Platform.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#ifndef CIV6PERF_VERSION_STR
#define CIV6PERF_VERSION_STR "0.2.0"
#endif

namespace {

using namespace civ6perf;

static constexpr const char* kHostName = "Civ6PerfLinux_GameCore";

struct GameCoreHostState {
    HookAPI* api = nullptr;
    Logger log;
    Config cfg;
    HookMux mux;
    ModuleContext ctx{};
    std::vector<std::unique_ptr<IPerfModule>> modules;
    std::vector<ModuleRunState> states;
};

static std::atomic<GameCoreHostState*> g_host{nullptr};
static std::atomic<bool> g_processExiting{false};

static GameCoreHostState* EnsureHost() {
    GameCoreHostState* h = g_host.load(std::memory_order_acquire);
    if (!h) {
        h = new GameCoreHostState();
        g_host.store(h, std::memory_order_release);
    }
    return h;
}

static bool MuxInstallHook(void* target, void* detour, void** original) {
    GameCoreHostState* h = g_host.load(std::memory_order_acquire);
    return h && h->api && h->api->InstallHook && h->api->InstallHook(target, detour, original);
}

static bool MuxPatch(void* target, const void* bytes, size_t len) {
    GameCoreHostState* h = g_host.load(std::memory_order_acquire);
    return h && h->api && h->api->Patch && h->api->Patch(target, bytes, len);
}

static bool MuxUnpatch(void* target) {
    GameCoreHostState* h = g_host.load(std::memory_order_acquire);
    return h && h->api && h->api->Unpatch && h->api->Unpatch(target);
}

static std::wstring ResolveConfigPath() {
    const std::wstring pluginDir = GetModuleDirectory(reinterpret_cast<const void*>(&ResolveConfigPath));
    if (pluginDir.empty()) return {};
    const std::wstring parentIni = ParentDirectory(pluginDir) + L"\\Civ6PerfLinux.ini";
    if (FileExistsW(parentIni)) return parentIni;
    return pluginDir + L"\\Civ6PerfLinux.ini";
}

static std::wstring ResolveLogPath() {
    const std::wstring logsDir = GetCiv6LogsDir();
    if (logsDir.empty()) return {};
    return logsDir + L"\\Civ6PerfLinux_GameCore.log";
}

static ImageView DetectGameCoreImage(HookAPI* api) {
    ImageView view{};
    if (!api->IsImageLoaded || !api->IsImageLoaded(kHookImageGameCoreXP2)) return view;
    HookImageInfo info{};
    info.structSize = sizeof(HookImageInfo);
    if (!api->GetImageInfo(kHookImageGameCoreXP2, &info) || !info.base) return view;
    view.imageId = static_cast<int>(kHookImageGameCoreXP2);
    view.isGameCoreXP2 = true;
    view.name = "GameCore_XP2_FinalRelease.dll";
    view.base = info.base;
    view.size = info.imageSize;
    return view;
}

static void DumpStatus(GameCoreHostState& h) {
    h.log.Say("%s %s status (%zu modules):", kHostName, CIV6PERF_VERSION_STR, h.states.size());
    for (const auto& st : h.states) {
        h.log.Say("  - %-16s : %-13s %s", st.mod->Name(), StatusName(st.status), st.detail.c_str());
    }
}

}  // namespace

extern "C" __declspec(dllexport) int OnLoad(HookContext* ctx) {
    if (!HookContext_IsCompatible(ctx)) return 0;
    GameCoreHostState& h = *EnsureHost();

    h.api = HookAPI_Resolve(ctx);
    if (!HookAPI_RequireAll(h.api, &HookAPI::Log, &HookAPI::InstallHook,
                            &HookAPI::GetImageInfo, &HookAPI::IsImageLoaded)) {
        return 0;
    }

    h.log.Open(ResolveLogPath(), h.api->Log, /*truncate=*/false);
    const std::wstring iniPath = ResolveConfigPath();
    h.cfg = iniPath.empty() ? Config{} : Config::LoadFile(iniPath);
    h.mux.Init(&MuxInstallHook, &MuxPatch, &MuxUnpatch);

    h.ctx = ModuleContext{};
    h.ctx.api = h.api;
    h.ctx.mux = &h.mux;
    h.ctx.log = &h.log;
    h.ctx.config = &h.cfg;
    h.ctx.image = DetectGameCoreImage(h.api);
    h.ctx.isWine = IsRunningUnderWine();

    h.log.FileLine("==== %s %s loaded (image=%s, wine=%d, ini=%s) ====",
                   kHostName, CIV6PERF_VERSION_STR,
                   h.ctx.image.base ? h.ctx.image.name : "not-xp2",
                   h.ctx.isWine ? 1 : 0,
                   h.cfg.fileFound ? "loaded" : "defaults");
    for (const auto& w : h.cfg.warnings) {
        h.log.Say("%s ini warning: %s", kHostName, w.c_str());
    }

    if (!h.ctx.image.base) {
        h.log.Say("%s: GameCore XP2 (Gathering Storm) not loaded - inactive", kHostName);
        return 0;
    }

    const bool masterEnable = h.cfg.GetBool("General", "EnableGameCore", true);
    h.modules = ModuleRegistry<ModuleDomain::GameCore>::Instance().CreateAllSorted();
    h.states.clear();
    h.states.reserve(h.modules.size());

    int activeCount = 0;
    int enabledCount = 0;

    for (auto& mod : h.modules) {
        ModuleRunState rs{};
        rs.mod = mod.get();

        if (!masterEnable) {
            rs.status = ModuleStatus::Disabled;
            rs.detail = "General.EnableGameCore=0";
            h.states.push_back(std::move(rs));
            continue;
        }

        mod->LoadConfig(h.cfg, h.log);
        if (!mod->IsEnabled()) {
            rs.status = ModuleStatus::Disabled;
            rs.detail = "Enable=0 in ini";
            h.states.push_back(std::move(rs));
            continue;
        }
        ++enabledCount;

        std::string failReason;
        if (!mod->VerifyTargets(h.ctx, failReason)) {
            rs.status = ModuleStatus::VerificationFailed;
            rs.detail = failReason.empty() ? "target verification failed" : failReason;
            h.log.ModuleSay(mod->Name(), "NOT active: verification failed on %s (%s)",
                            h.ctx.image.name, rs.detail.c_str());
            h.states.push_back(std::move(rs));
            continue;
        }

        std::string detail;
        rs.status = mod->Install(h.ctx, detail);
        rs.detail = std::move(detail);
        if (rs.status == ModuleStatus::Active) {
            ++activeCount;
            h.log.ModuleSay(mod->Name(), "active on %s: %s", h.ctx.image.name, rs.detail.c_str());
        } else {
            h.log.ModuleSay(mod->Name(), "inactive (%s): %s", StatusName(rs.status), rs.detail.c_str());
        }
        h.states.push_back(std::move(rs));
    }

    DumpStatus(h);
    if (h.api && h.api->BroadcastMessage) {
        std::string payload;
        payload.reserve(h.states.size() * 32);
        for (const auto& st : h.states) {
            if (!st.mod) continue;
            payload += st.mod->Name();
            payload.push_back('=');
            payload += StatusName(st.status);
            payload.push_back('\n');
        }
        h.api->BroadcastMessage("civ6perf_gc_status", payload.data(), payload.size());
    }
    return (activeCount > 0 || enabledCount == 0) ? 1 : 0;
}

extern "C" __declspec(dllexport) void OnUnload() {
    GameCoreHostState* h = g_host.load(std::memory_order_acquire);
    if (!h || g_processExiting.load(std::memory_order_acquire)) return;
    for (auto it = h->states.rbegin(); it != h->states.rend(); ++it) {
        if (it->status == ModuleStatus::Active && it->mod) {
            it->mod->Shutdown(h->ctx);
        }
    }
    h->states.clear();
    h->modules.clear();
    h->log.FileLine("==== %s unloaded ====", kHostName);
    h->log.Close();
}

extern "C" __declspec(dllexport) void OnMessage(const char* topic, const void* data, size_t len) {
    GameCoreHostState* h = g_host.load(std::memory_order_acquire);
    if (!topic || !h || g_processExiting.load(std::memory_order_acquire)) return;
    if (strcmp(topic, "status") == 0) {
        DumpStatus(*h);
        return;
    }
    for (auto& st : h->states) {
        if (st.status == ModuleStatus::Active && st.mod) {
            st.mod->OnMessage(topic, data, len, h->log);
        }
    }
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID lpvReserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
    } else if (reason == DLL_PROCESS_DETACH) {
        if (lpvReserved != nullptr) {
            g_processExiting.store(true, std::memory_order_release);
            if (GameCoreHostState* h = g_host.load(std::memory_order_acquire)) {
                for (auto& st : h->states) {
                    if (st.status == ModuleStatus::Active && st.mod) {
                        st.mod->OnProcessExit();
                    }
                }
            }
        } else {
            // Explicit FreeLibrary after normal GameCore unload: release host heap block.
            if (GameCoreHostState* h = g_host.exchange(nullptr, std::memory_order_acq_rel)) {
                delete h;
            }
        }
    }
    return TRUE;
}
