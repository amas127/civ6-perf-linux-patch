// Civ6PerfLinux_Global - Extensible Global plugin host for Civ6DllLoader.
// Discovers and orchestrates all registered Global IPerfModule instances with
// per-module fault/verification isolation, shared HookMux, unified INI & logging.

#ifndef CIV6_PLUGIN_GLOBAL
#define CIV6_PLUGIN_GLOBAL
#endif
#include "HookAPI.h"
#include "../core/Config.h"
#include "../core/HookMux.h"
#include "../core/Logger.h"
#include "../core/Module.h"
#include "../core/Platform.h"

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#ifndef CIV6PERF_VERSION_STR
#define CIV6PERF_VERSION_STR "0.1.0"
#endif

namespace {

using namespace civ6perf;

static constexpr const char* kHostName = "Civ6PerfLinux_Global";

static HookAPI* g_api = nullptr;
static Logger g_log;
static Config g_cfg;
static HookMux g_mux;
static ModuleContext g_ctx{};
static std::vector<std::unique_ptr<IPerfModule>> g_modules;
static std::vector<ModuleRunState> g_states;
static bool g_installed = false;

static bool MuxInstallHook(void* target, void* detour, void** original) {
    return g_api && g_api->InstallHook && g_api->InstallHook(target, detour, original);
}

static bool MuxPatch(void* target, const void* bytes, size_t len) {
    return g_api && g_api->Patch && g_api->Patch(target, bytes, len);
}

static bool MuxUnpatch(void* target) {
    return g_api && g_api->Unpatch && g_api->Unpatch(target);
}

static std::wstring ResolveConfigPath() {
    const std::wstring pluginDir = GetModuleDirectory(reinterpret_cast<const void*>(&ResolveConfigPath));
    if (pluginDir.empty()) return {};
    // Primary location: shared Binaries/Win64/Plugins/Civ6PerfLinux.ini (one config for both hosts).
    const std::wstring parentIni = ParentDirectory(pluginDir) + L"\\Civ6PerfLinux.ini";
    if (FileExistsW(parentIni)) return parentIni;
    // Fallback: sibling Civ6PerfLinux.ini next to this DLL.
    return pluginDir + L"\\Civ6PerfLinux.ini";
}

static std::wstring ResolveLogPath() {
    const std::wstring logsDir = GetCiv6LogsDir();
    if (logsDir.empty()) return {};
    return logsDir + L"\\Civ6PerfLinux_Global.log";
}

static ImageView DetectExeImage(HookAPI* api) {
    ImageView view{};
    const HookImageId imgId = HookCurrentExeImage(api);
    if (imgId == kHookImageInvalid) return view;
    HookImageInfo info{};
    info.structSize = sizeof(HookImageInfo);
    if (!api->GetImageInfo(imgId, &info) || !info.base) return view;
    view.imageId = static_cast<int>(imgId);
    view.isDx12 = (imgId == kHookImageExeDx12);
    view.isDx11 = (imgId == kHookImageExeDx11);
    view.name = view.isDx12 ? "CivilizationVI_DX12.exe" : "CivilizationVI.exe";
    view.base = info.base;
    view.size = info.imageSize;
    return view;
}

static void DumpStatus() {
    g_log.Say("%s %s status (%zu modules):", kHostName, CIV6PERF_VERSION_STR, g_states.size());
    for (const auto& st : g_states) {
        g_log.Say("  - %-16s : %-13s %s", st.mod->Name(), StatusName(st.status), st.detail.c_str());
    }
}

}  // namespace

extern "C" __declspec(dllexport) int OnLoad(HookContext* ctx) {
    if (!HookContext_IsCompatible(ctx)) return 0;
    if (g_installed) {
        g_log.Say("%s: OnLoad called again - already initialized", kHostName);
        return 1;
    }

    g_api = HookAPI_Resolve(ctx);
    if (!HookAPI_RequireAll(g_api, &HookAPI::Log, &HookAPI::InstallHook, &HookAPI::GetImageInfo)) {
        return 0;
    }

    g_log.Open(ResolveLogPath(), g_api->Log, /*truncate=*/true);
    const std::wstring iniPath = ResolveConfigPath();
    g_cfg = iniPath.empty() ? Config{} : Config::LoadFile(iniPath);
    g_mux.Init(&MuxInstallHook, &MuxPatch, &MuxUnpatch);

    g_ctx = ModuleContext{};
    g_ctx.api = g_api;
    g_ctx.mux = &g_mux;
    g_ctx.log = &g_log;
    g_ctx.config = &g_cfg;
    g_ctx.image = DetectExeImage(g_api);
    g_ctx.isWine = IsRunningUnderWine();

    g_log.FileLine("==== %s %s loaded (exe=%s, wine=%d, ini=%s) ====",
                   kHostName, CIV6PERF_VERSION_STR,
                   g_ctx.image.base ? g_ctx.image.name : "unknown",
                   g_ctx.isWine ? 1 : 0,
                   g_cfg.fileFound ? "loaded" : "defaults");
    for (const auto& w : g_cfg.warnings) {
        g_log.Say("%s ini warning: %s", kHostName, w.c_str());
    }

    if (!g_ctx.image.base) {
        g_log.Say("%s: unrecognized game executable - no Global modules loaded", kHostName);
        return 0;
    }

    const bool masterEnable = g_cfg.GetBool("General", "EnableGlobal", true);
    g_modules = ModuleRegistry<ModuleDomain::Global>::Instance().CreateAllSorted();
    g_states.clear();
    g_states.reserve(g_modules.size());

    int activeCount = 0;
    int enabledCount = 0;

    for (auto& mod : g_modules) {
        ModuleRunState rs{};
        rs.mod = mod.get();

        if (!masterEnable) {
            rs.status = ModuleStatus::Disabled;
            rs.detail = "General.EnableGlobal=0";
            g_states.push_back(std::move(rs));
            continue;
        }

        mod->LoadConfig(g_cfg, g_log);
        if (!mod->IsEnabled()) {
            rs.status = ModuleStatus::Disabled;
            rs.detail = "Enable=0 in ini";
            g_states.push_back(std::move(rs));
            continue;
        }
        ++enabledCount;

        std::string failReason;
        if (!mod->VerifyTargets(g_ctx, failReason)) {
            rs.status = ModuleStatus::VerificationFailed;
            rs.detail = failReason.empty() ? "target verification failed" : failReason;
            g_log.ModuleSay(mod->Name(), "NOT active: verification failed on %s (%s)",
                            g_ctx.image.name, rs.detail.c_str());
            g_states.push_back(std::move(rs));
            continue;
        }

        std::string detail;
        rs.status = mod->Install(g_ctx, detail);
        rs.detail = std::move(detail);
        if (rs.status == ModuleStatus::Active) {
            ++activeCount;
            g_log.ModuleSay(mod->Name(), "active on %s: %s", g_ctx.image.name, rs.detail.c_str());
        } else {
            g_log.ModuleSay(mod->Name(), "inactive (%s): %s", StatusName(rs.status), rs.detail.c_str());
        }
        g_states.push_back(std::move(rs));
    }

    g_installed = true;
    DumpStatus();
    // Succeed if at least one module activated OR all modules were intentionally disabled.
    return (activeCount > 0 || enabledCount == 0) ? 1 : 0;
}

extern "C" __declspec(dllexport) void OnUnload() {
    if (!g_installed) return;
    // Shut down in reverse initialization order.
    for (auto it = g_states.rbegin(); it != g_states.rend(); ++it) {
        if (it->status == ModuleStatus::Active && it->mod) {
            it->mod->Shutdown(g_ctx);
        }
    }
    g_log.FileLine("==== %s unloaded ====", kHostName);
    g_log.Close();
}

extern "C" __declspec(dllexport) void OnMessage(const char* topic, const void* data, size_t len) {
    if (!topic) return;
    if (strcmp(topic, "status") == 0) {
        DumpStatus();
        return;
    }
    for (auto& st : g_states) {
        if (st.status == ModuleStatus::Active && st.mod) {
            st.mod->OnMessage(topic, data, len, g_log);
        }
    }
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(module);
    return TRUE;
}
