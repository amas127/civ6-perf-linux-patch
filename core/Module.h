#pragma once

#include "Config.h"
#include "HookMux.h"
#include "Logger.h"
#include "TargetVerify.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

struct HookAPI;

namespace civ6perf {

enum class ModuleDomain {
    Global = 1,
    GameCore = 2,
};

enum class ModuleStatus {
    Pending = 0,
    Disabled,
    Active,
    Yielded,
    VerificationFailed,
    HookFailed,
};

inline const char* StatusName(ModuleStatus s) {
    switch (s) {
        case ModuleStatus::Pending:            return "pending";
        case ModuleStatus::Disabled:           return "off";
        case ModuleStatus::Active:             return "on";
        case ModuleStatus::Yielded:            return "yielded";
        case ModuleStatus::VerificationFailed: return "verify_failed";
        case ModuleStatus::HookFailed:         return "hook_failed";
    }
    return "unknown";
}

struct ModuleContext {
    HookAPI* api = nullptr;
    HookMux* mux = nullptr;
    Logger* log = nullptr;
    const Config* config = nullptr;
    ImageView image{};
    bool isWine = false;
};

// Contract implemented by every optimization module.
// Adding a new optimization = implement IPerfModule + register with
// REGISTER_GLOBAL_PERF_MODULE(Class) or REGISTER_GAMECORE_PERF_MODULE(Class).
class IPerfModule {
public:
    virtual ~IPerfModule() = default;

    // Short unique identifier; also used as the INI [Section] name and log prefix.
    virtual const char* Name() const = 0;

    // One-line human-readable description.
    virtual const char* Description() const = 0;

    virtual ModuleDomain Domain() const = 0;

    // Lower priority initializes earlier (default 100).
    virtual int Priority() const { return 100; }

    // Read module-specific keys from `cfg` under section `Name()`.
    virtual void LoadConfig(const Config& cfg, Logger& log) = 0;

    // Whether the module is enabled after LoadConfig().
    virtual bool IsEnabled() const = 0;

    // Fail-closed verification against `ctx.image` before any hook/patch is installed.
    virtual bool VerifyTargets(const ModuleContext& ctx, std::string& failReason) = 0;

    // Install hooks/patches via `ctx.mux` (or `ctx.api`). Must handle yielding cleanly
    // if another mod already holds an address.
    virtual ModuleStatus Install(ModuleContext& ctx, std::string& detail) = 0;

    // Clean shutdown / stats flush / thread stop / Unpatch (called outside Loader Lock).
    virtual void Shutdown(ModuleContext& ctx) = 0;

    // Called from DllMain(DLL_PROCESS_DETACH, lpvReserved != nullptr) during process exit.
    // MUST be strictly lock-free, wait-free, and heap-free: flip atomic detour gates off so
    // any late calls during LdrShutdownProcess immediately tail-call the original function.
    virtual void OnProcessExit() noexcept {}

    // Optional live diagnostics/control message handler.
    virtual void OnMessage(const char* topic, const void* data, size_t len, Logger& log) {
        (void)topic;
        (void)data;
        (void)len;
        (void)log;
    }
};

struct ModuleRunState {
    IPerfModule* mod = nullptr;
    ModuleStatus status = ModuleStatus::Pending;
    std::string detail;
};

// Static module registry per domain.
// Note: Host DLLs compile module .cpp files directly (or via OBJECT libraries) so
// static registrars are never dead-stripped by the linker.
template <ModuleDomain DomainTag>
class ModuleRegistry {
public:
    using FactoryFn = std::unique_ptr<IPerfModule> (*)();

    static ModuleRegistry& Instance() {
        // Immortal process-lifetime singleton: never runs an atexit destructor during
        // DLL_PROCESS_DETACH (prevents Wine/Proton LdrShutdownProcess teardown hangs).
        static ModuleRegistry* reg = new ModuleRegistry();
        return *reg;
    }

    void Register(FactoryFn factory) {
        factories_.push_back(factory);
    }

    std::vector<std::unique_ptr<IPerfModule>> CreateAllSorted() const {
        std::vector<std::unique_ptr<IPerfModule>> out;
        out.reserve(factories_.size());
        for (FactoryFn fn : factories_) {
            if (auto m = fn()) out.push_back(std::move(m));
        }
        std::stable_sort(out.begin(), out.end(),
                         [](const std::unique_ptr<IPerfModule>& a, const std::unique_ptr<IPerfModule>& b) {
                             if (a->Priority() != b->Priority()) return a->Priority() < b->Priority();
                             return std::string(a->Name()) < std::string(b->Name());
                         });
        return out;
    }

    size_t Count() const { return factories_.size(); }

private:
    std::vector<FactoryFn> factories_;
};

template <ModuleDomain DomainTag, typename ModuleT>
struct ModuleRegistrar {
    ModuleRegistrar() {
        ModuleRegistry<DomainTag>::Instance().Register([]() -> std::unique_ptr<IPerfModule> {
            return std::make_unique<ModuleT>();
        });
    }
};

#define REGISTER_GLOBAL_PERF_MODULE(ModuleClass) \
    static ::civ6perf::ModuleRegistrar<::civ6perf::ModuleDomain::Global, ModuleClass> \
        g_civ6perf_reg_##ModuleClass{}

#define REGISTER_GAMECORE_PERF_MODULE(ModuleClass) \
    static ::civ6perf::ModuleRegistrar<::civ6perf::ModuleDomain::GameCore, ModuleClass> \
        g_civ6perf_reg_##ModuleClass{}

}  // namespace civ6perf
