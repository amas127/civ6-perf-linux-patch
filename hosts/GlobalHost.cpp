// Civ6PerfLinux_Global - Extensible Global plugin host for Civ6DllLoader.
// Discovers and orchestrates all registered Global IPerfModule instances with
// per-module fault/verification isolation, shared HookMux, unified INI & logging.
//
// Process-exit safety (Windows / Wine / Proton):
//   All host state is held in immortal process-lifetime heap objects (ZERO C++ atexit
//   destructors). On DLL_PROCESS_DETACH with lpvReserved != nullptr (ExitProcess),
//   DllMain performs ONLY lock-free atomic flag clears via DisableSharedCloseHook() and
//   IPerfModule::OnProcessExit() so late calls from CivilizationVI.exe during
//   LdrShutdownProcess immediately pass through with zero locks, waits, or heap ops.

#ifndef CIV6_PLUGIN_GLOBAL
#define CIV6_PLUGIN_GLOBAL
#endif
#include "HookAPI.h"
#include "../core/Config.h"
#include "../core/HookMux.h"
#include "../core/Logger.h"
#include "../core/Module.h"
#include "../core/Platform.h"
#include "../core/SharedCloseHook.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#ifndef CIV6PERF_VERSION_STR
#define CIV6PERF_VERSION_STR "0.2.0"
#endif

#ifndef CIV6PERF_DEV_BUILD
#define CIV6PERF_DEV_BUILD 1
#endif

namespace {

using namespace civ6perf;

static constexpr const char* kHostName = "Civ6PerfLinux_Global";

// Immortal process-lifetime host state (never destroyed by atexit during DLL_PROCESS_DETACH).
struct HostState {
    HookAPI* api = nullptr;
    Logger log;
    Config cfg;
    std::wstring iniPath;
    HookMux mux;
    ModuleContext ctx{};
    std::vector<std::unique_ptr<IPerfModule>> modules;
    std::vector<ModuleRunState> states;
    SRWLOCK gcStatusLock = SRWLOCK_INIT;
    std::vector<std::pair<std::string, std::string>> gcStatuses;
    bool installed = false;
};

static std::atomic<HostState*> g_host{nullptr};
static std::atomic<bool> g_processExiting{false};
static std::atomic<bool> g_configModifiedSinceBoot{false};

static HostState* EnsureHost() {
    HostState* h = g_host.load(std::memory_order_acquire);
    if (!h) {
        h = new HostState();
        g_host.store(h, std::memory_order_release);
    }
    return h;
}

static bool MuxInstallHook(void* target, void* detour, void** original) {
    HostState* h = g_host.load(std::memory_order_acquire);
    return h && h->api && h->api->InstallHook && h->api->InstallHook(target, detour, original);
}

static bool MuxPatch(void* target, const void* bytes, size_t len) {
    HostState* h = g_host.load(std::memory_order_acquire);
    return h && h->api && h->api->Patch && h->api->Patch(target, bytes, len);
}

static bool MuxUnpatch(void* target) {
    HostState* h = g_host.load(std::memory_order_acquire);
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

static void DumpStatus(HostState& h) {
    h.log.Say("%s %s status (%zu modules):", kHostName, CIV6PERF_VERSION_STR, h.states.size());
    for (const auto& st : h.states) {
        h.log.Say("  - %-16s : %-13s %s", st.mod->Name(), StatusName(st.status), st.detail.c_str());
    }
}

// ---------------- Lua Configuration Bridge (Civ6PerfConfig) ----------------
// Exposed to every engine lua_State (including FrontEnd / MainMenu) via
// Civ6DllLoader's RegisterGlobalScript so FrontEndUI_Civ6PerfConfig can read
// and atomically write Civ6PerfLinux.ini while preserving comments.

static std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                        &out[0], n, nullptr, nullptr);
    return out;
}

static bool ReadLuaStringArg(HookAPI* api, void* L, int idx, std::string& out) {
    if (!api || !api->LuaType || !api->LuaCheckLString) return false;
    if (api->LuaType(L, idx) != 4 /*LUA_TSTRING*/) return false;
    unsigned long long len = 0;
    const char* s = api->LuaCheckLString(L, idx, &len);
    if (!s) return false;
    out.assign(s, static_cast<size_t>(len));
    return true;
}

static bool ReadLuaValueAsIniString(HookAPI* api, void* L, int idx, std::string& out) {
    if (!api || !api->LuaType) return false;
    const int t = api->LuaType(L, idx);
    if (t == 4 /*LUA_TSTRING*/) {
        return ReadLuaStringArg(api, L, idx, out);
    }
    if (t == 1 /*LUA_TBOOLEAN*/ && api->LuaToBoolean) {
        out = api->LuaToBoolean(L, idx) ? "1" : "0";
        return true;
    }
    if (t == 3 /*LUA_TNUMBER*/ && api->LuaToInteger) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%d", api->LuaToInteger(L, idx));
        out = buf;
        return true;
    }
    return false;
}

static Config LoadCurrentDiskConfig(const HostState& h) {
    if (h.iniPath.empty()) return h.cfg;
    Config disk = Config::LoadFile(h.iniPath);
    return disk.fileFound ? disk : h.cfg;
}

static int __fastcall lPerfGetVersion(void* L) {
    HostState* h = g_host.load(std::memory_order_acquire);
    if (!h || !h->api || !h->api->LuaPushFString) return 0;
    h->api->LuaPushFString(L, "%s", CIV6PERF_VERSION_STR);
    return 1;
}

static int __fastcall lPerfGetIniPath(void* L) {
    HostState* h = g_host.load(std::memory_order_acquire);
    if (!h || !h->api || !h->api->LuaPushFString) return 0;
    const std::string utf8 = WideToUtf8(h->iniPath);
    h->api->LuaPushFString(L, "%s", utf8.c_str());
    return 1;
}

static int __fastcall lPerfNeedsRestart(void* L) {
    HostState* h = g_host.load(std::memory_order_acquire);
    if (!h || !h->api || !h->api->LuaPushBoolean) return 0;
    h->api->LuaPushBoolean(L, g_configModifiedSinceBoot.load(std::memory_order_acquire));
    return 1;
}

static int __fastcall lPerfGetBool(void* L) {
    HostState* h = g_host.load(std::memory_order_acquire);
    if (!h || !h->api || !h->api->LuaPushBoolean) return 0;
    std::string sec, key;
    const bool defVal = (h->api->LuaType && h->api->LuaToBoolean && h->api->LuaType(L, 3) == 1)
                            ? (h->api->LuaToBoolean(L, 3) != 0)
                            : false;
    if (!ReadLuaStringArg(h->api, L, 1, sec) || !ReadLuaStringArg(h->api, L, 2, key)) {
        h->api->LuaPushBoolean(L, defVal);
        return 1;
    }
    const Config disk = LoadCurrentDiskConfig(*h);
    h->api->LuaPushBoolean(L, disk.GetBool(sec.c_str(), key.c_str(), defVal));
    return 1;
}

static int __fastcall lPerfGetInt(void* L) {
    HostState* h = g_host.load(std::memory_order_acquire);
    if (!h || !h->api || !h->api->LuaPushInteger) return 0;
    std::string sec, key;
    const int defVal = (h->api->LuaType && h->api->LuaToInteger && h->api->LuaType(L, 3) == 3)
                           ? h->api->LuaToInteger(L, 3)
                           : 0;
    if (!ReadLuaStringArg(h->api, L, 1, sec) || !ReadLuaStringArg(h->api, L, 2, key)) {
        h->api->LuaPushInteger(L, defVal);
        return 1;
    }
    const Config disk = LoadCurrentDiskConfig(*h);
    h->api->LuaPushInteger(L, disk.GetInt(sec.c_str(), key.c_str(), defVal));
    return 1;
}

static int __fastcall lPerfGetString(void* L) {
    HostState* h = g_host.load(std::memory_order_acquire);
    if (!h || !h->api || !h->api->LuaPushFString) return 0;
    std::string sec, key, defVal;
    ReadLuaStringArg(h->api, L, 3, defVal);
    if (!ReadLuaStringArg(h->api, L, 1, sec) || !ReadLuaStringArg(h->api, L, 2, key)) {
        h->api->LuaPushFString(L, "%s", defVal.c_str());
        return 1;
    }
    const Config disk = LoadCurrentDiskConfig(*h);
    const std::string val = disk.GetString(sec.c_str(), key.c_str(), defVal);
    h->api->LuaPushFString(L, "%s", val.c_str());
    return 1;
}

static int __fastcall lPerfSetValue(void* L) {
    HostState* h = g_host.load(std::memory_order_acquire);
    if (!h || !h->api || !h->api->LuaPushBoolean) return 0;
    std::string sec, key, val;
    if (h->iniPath.empty() ||
        !ReadLuaStringArg(h->api, L, 1, sec) ||
        !ReadLuaStringArg(h->api, L, 2, key) ||
        !ReadLuaValueAsIniString(h->api, L, 3, val)) {
        h->api->LuaPushBoolean(L, false);
        return 1;
    }
    const bool ok = Config::WriteUpdatesAtomic(h->iniPath, {Config::EntryUpdate{sec, key, val}});
    if (ok) {
        g_configModifiedSinceBoot.store(true, std::memory_order_release);
        h->log.FileLine("[ConfigUI] Updated [%s] %s=%s (restart required)",
                        sec.c_str(), key.c_str(), val.c_str());
    } else {
        h->log.Say("[ConfigUI] Failed to write [%s] %s=%s to Civ6PerfLinux.ini",
                   sec.c_str(), key.c_str(), val.c_str());
    }
    h->api->LuaPushBoolean(L, ok);
    return 1;
}

static int __fastcall lPerfSetBatch(void* L) {
    HostState* h = g_host.load(std::memory_order_acquire);
    if (!h || !h->api || !h->api->LuaPushBoolean) return 0;
    HookAPI* api = h->api;
    if (h->iniPath.empty() || !api->LuaType || !api->LuaObjLen || !api->LuaRawGetI ||
        !api->LuaGetField || !api->LuaPop || api->LuaType(L, 1) != 5 /*LUA_TTABLE*/) {
        api->LuaPushBoolean(L, false);
        return 1;
    }

    const unsigned long long count = api->LuaObjLen(L, 1);
    std::vector<Config::EntryUpdate> updates;
    updates.reserve(static_cast<size_t>(count));

    for (unsigned long long i = 1; i <= count; ++i) {
        api->LuaRawGetI(L, 1, static_cast<int>(i));  // push item table
        if (api->LuaType(L, -1) == 5 /*LUA_TTABLE*/) {
            std::string sec, key, val;
            api->LuaGetField(L, -1, "section");
            const bool hasSec = ReadLuaStringArg(api, L, -1, sec);
            api->LuaPop(L, 1);

            api->LuaGetField(L, -1, "key");
            const bool hasKey = ReadLuaStringArg(api, L, -1, key);
            api->LuaPop(L, 1);

            api->LuaGetField(L, -1, "value");
            const bool hasVal = ReadLuaValueAsIniString(api, L, -1, val);
            api->LuaPop(L, 1);

            if (hasSec && hasKey && hasVal) {
                updates.push_back(Config::EntryUpdate{std::move(sec), std::move(key), std::move(val)});
            }
        }
        api->LuaPop(L, 1);  // pop item
    }

    if (updates.empty()) {
        api->LuaPushBoolean(L, false);
        return 1;
    }

    const bool ok = Config::WriteUpdatesAtomic(h->iniPath, updates);
    if (ok) {
        g_configModifiedSinceBoot.store(true, std::memory_order_release);
        h->log.FileLine("[ConfigUI] Saved %zu config update(s) to Civ6PerfLinux.ini (restart required)",
                        updates.size());
    } else {
        h->log.Say("[ConfigUI] Failed to save %zu config update(s) to Civ6PerfLinux.ini",
                   updates.size());
    }
    api->LuaPushBoolean(L, ok);
    return 1;
}

static int __fastcall lPerfGetRuntimeStatus(void* L) {
    HostState* h = g_host.load(std::memory_order_acquire);
    if (!h || !h->api || !h->api->LuaCreateTable || !h->api->LuaPushFString || !h->api->LuaSetTable) {
        return 0;
    }
    HookAPI* api = h->api;
    AcquireSRWLockShared(&h->gcStatusLock);
    const int nTotal = static_cast<int>(h->states.size() + h->gcStatuses.size());
    api->LuaCreateTable(L, 0, nTotal);
    for (const auto& st : h->states) {
        if (!st.mod) continue;
        api->LuaPushFString(L, "%s", st.mod->Name());
        api->LuaPushFString(L, "%s", StatusName(st.status));
        api->LuaSetTable(L, -3);
    }
    for (const auto& kv : h->gcStatuses) {
        api->LuaPushFString(L, "%s", kv.first.c_str());
        api->LuaPushFString(L, "%s", kv.second.c_str());
        api->LuaSetTable(L, -3);
    }
    ReleaseSRWLockShared(&h->gcStatusLock);
    return 1;
}

static int __fastcall lPerfIsDevBuild(void* L) {
    HostState* h = g_host.load(std::memory_order_acquire);
    if (!h || !h->api || !h->api->LuaPushBoolean) return 0;
    h->api->LuaPushBoolean(L, CIV6PERF_DEV_BUILD != 0);
    return 1;
}

static void ExposeConfigLuaGlobals(void* L) {
    HostState* h = g_host.load(std::memory_order_acquire);
    if (!L || !h || !h->api || !h->api->LuaNewGlobalTable ||
        !h->api->LuaPushCFunctionField || !h->api->LuaPop) {
        return;
    }
    HookAPI* api = h->api;
    api->LuaNewGlobalTable(L, "Civ6PerfConfig", 0, 10);
    api->LuaPushCFunctionField(L, -1, "GetVersion",
        reinterpret_cast<void*>(&lPerfGetVersion), "Civ6Perf_GetVersion");
    api->LuaPushCFunctionField(L, -1, "GetIniPath",
        reinterpret_cast<void*>(&lPerfGetIniPath), "Civ6Perf_GetIniPath");
    api->LuaPushCFunctionField(L, -1, "NeedsRestart",
        reinterpret_cast<void*>(&lPerfNeedsRestart), "Civ6Perf_NeedsRestart");
    api->LuaPushCFunctionField(L, -1, "GetBool",
        reinterpret_cast<void*>(&lPerfGetBool), "Civ6Perf_GetBool");
    api->LuaPushCFunctionField(L, -1, "GetInt",
        reinterpret_cast<void*>(&lPerfGetInt), "Civ6Perf_GetInt");
    api->LuaPushCFunctionField(L, -1, "GetString",
        reinterpret_cast<void*>(&lPerfGetString), "Civ6Perf_GetString");
    api->LuaPushCFunctionField(L, -1, "SetValue",
        reinterpret_cast<void*>(&lPerfSetValue), "Civ6Perf_SetValue");
    api->LuaPushCFunctionField(L, -1, "SetBatch",
        reinterpret_cast<void*>(&lPerfSetBatch), "Civ6Perf_SetBatch");
    api->LuaPushCFunctionField(L, -1, "GetRuntimeStatus",
        reinterpret_cast<void*>(&lPerfGetRuntimeStatus), "Civ6Perf_GetRuntimeStatus");
    api->LuaPushCFunctionField(L, -1, "IsDevBuild",
        reinterpret_cast<void*>(&lPerfIsDevBuild), "Civ6Perf_IsDevBuild");
    api->LuaPop(L, 1);
}

}  // namespace

extern "C" __declspec(dllexport) int OnLoad(HookContext* ctx) {
    if (!HookContext_IsCompatible(ctx)) return 0;
    HostState& h = *EnsureHost();
    if (h.installed) {
        h.log.Say("%s: OnLoad called again - already initialized", kHostName);
        return 1;
    }

    h.api = HookAPI_Resolve(ctx);
    if (!HookAPI_RequireAll(h.api, &HookAPI::Log, &HookAPI::InstallHook, &HookAPI::GetImageInfo)) {
        return 0;
    }

    h.log.Open(ResolveLogPath(), h.api->Log, /*truncate=*/true);
    h.iniPath = ResolveConfigPath();
    h.cfg = h.iniPath.empty() ? Config{} : Config::LoadFile(h.iniPath);
    h.mux.Init(&MuxInstallHook, &MuxPatch, &MuxUnpatch);

    if (h.api->RegisterGlobalScript) {
        h.api->RegisterGlobalScript(&ExposeConfigLuaGlobals);
        h.log.FileLine("[ConfigUI] Registered Civ6PerfConfig Lua API (ini=%ls)",
                       h.iniPath.empty() ? L"(none)" : h.iniPath.c_str());
    }

    h.ctx = ModuleContext{};
    h.ctx.api = h.api;
    h.ctx.mux = &h.mux;
    h.ctx.log = &h.log;
    h.ctx.config = &h.cfg;
    h.ctx.image = DetectExeImage(h.api);
    h.ctx.isWine = IsRunningUnderWine();

    h.log.FileLine("==== %s %s loaded (exe=%s, wine=%d, ini=%s) ====",
                   kHostName, CIV6PERF_VERSION_STR,
                   h.ctx.image.base ? h.ctx.image.name : "unknown",
                   h.ctx.isWine ? 1 : 0,
                   h.cfg.fileFound ? "loaded" : "defaults");
    for (const auto& w : h.cfg.warnings) {
        h.log.Say("%s ini warning: %s", kHostName, w.c_str());
    }

    if (!h.ctx.image.base) {
        h.log.Say("%s: unrecognized game executable - no Global modules loaded", kHostName);
        return 0;
    }

    const bool masterEnable = h.cfg.GetBool("General", "EnableGlobal", true);
    h.modules = ModuleRegistry<ModuleDomain::Global>::Instance().CreateAllSorted();
    h.states.clear();
    h.states.reserve(h.modules.size());

    int activeCount = 0;
    int enabledCount = 0;

    for (auto& mod : h.modules) {
        ModuleRunState rs{};
        rs.mod = mod.get();

        if (!masterEnable) {
            rs.status = ModuleStatus::Disabled;
            rs.detail = "General.EnableGlobal=0";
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

    h.installed = true;
    DumpStatus(h);
    return (activeCount > 0 || enabledCount == 0) ? 1 : 0;
}

extern "C" __declspec(dllexport) void OnUnload() {
    HostState* h = g_host.load(std::memory_order_acquire);
    if (!h || !h->installed || g_processExiting.load(std::memory_order_acquire)) return;
    DisableSharedCloseHook();
    for (auto it = h->states.rbegin(); it != h->states.rend(); ++it) {
        if (it->status == ModuleStatus::Active && it->mod) {
            it->mod->Shutdown(h->ctx);
        }
    }
    h->log.FileLine("==== %s unloaded ====", kHostName);
    h->log.Close();
    h->installed = false;
}

extern "C" __declspec(dllexport) void OnMessage(const char* topic, const void* data, size_t len) {
    HostState* h = g_host.load(std::memory_order_acquire);
    if (!topic || !h || g_processExiting.load(std::memory_order_acquire)) return;
    if (strcmp(topic, "status") == 0) {
        DumpStatus(*h);
        return;
    }
    if (strcmp(topic, "civ6perf_gc_status") == 0 && data && len > 0) {
        std::vector<std::pair<std::string, std::string>> parsed;
        const char* p = static_cast<const char*>(data);
        const char* end = p + len;
        while (p < end) {
            const char* nl = static_cast<const char*>(std::memchr(p, '\n', static_cast<size_t>(end - p)));
            const char* lineEnd = nl ? nl : end;
            const char* eq = static_cast<const char*>(std::memchr(p, '=', static_cast<size_t>(lineEnd - p)));
            if (eq && eq > p && eq + 1 < lineEnd) {
                parsed.emplace_back(std::string(p, static_cast<size_t>(eq - p)),
                                    std::string(eq + 1, static_cast<size_t>(lineEnd - eq - 1)));
            }
            p = nl ? (nl + 1) : end;
        }
        AcquireSRWLockExclusive(&h->gcStatusLock);
        h->gcStatuses = std::move(parsed);
        ReleaseSRWLockExclusive(&h->gcStatusLock);
        return;
    }
    for (auto& st : h->states) {
        if (st.status == ModuleStatus::Active && st.mod) {
            st.mod->OnMessage(topic, data, len, h->log);
        }
    }
}

BOOL APIENTRY DllMain(HMODULE /*module*/, DWORD reason, LPVOID lpvReserved) {
    if (reason == DLL_PROCESS_DETACH && lpvReserved != nullptr) {
        // Note: Do NOT call DisableThreadLibraryCalls so mimalloc's TLS DLL_THREAD_DETACH
        // callback can reclaim thread-local heaps when game worker threads exit.
        // Process is terminating via ExitProcess (LdrShutdownProcess holds the Loader Lock).
        // Perform ONLY lock-free atomic passthrough transitions; never lock, wait, or free.
        g_processExiting.store(true, std::memory_order_release);
        DisableSharedCloseHook();
        if (HostState* h = g_host.load(std::memory_order_acquire)) {
            for (auto& st : h->states) {
                if (st.status == ModuleStatus::Active && st.mod) {
                    st.mod->OnProcessExit();
                }
            }
        }
    }
    return TRUE;
}
