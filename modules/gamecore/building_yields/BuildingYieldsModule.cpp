// BuildingYieldsModule - Accelerates City::Buildings::FindUpdateChange (0x10aa90) and
// City::Buildings::FindUpdateChangeCityStates (0x10ab40) via yield-first filtering and
// hoisted player building-replacement table lookup (100% pointer-identical to vanilla).
// Portions (FindUpdateChange optimization and target contracts) derived from bingyang1132/civ6-performance (MIT).

#ifndef CIV6_PLUGIN_GAMECORE
#define CIV6_PLUGIN_GAMECORE
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "../GameCoreTargets.h"

#include <atomic>
#include <string>

namespace civ6perf::gamecore {

namespace {

struct BuildingYieldMod {
    int32_t building;   // +0x00
    int32_t yield;      // +0x04
    int32_t delta;      // +0x08
};
static_assert(sizeof(BuildingYieldMod) == 0x0c, "BuildingYieldMod layout");

typedef BuildingYieldMod*(__fastcall* FnFindUpdateChange)(void* self, int32_t buildingType, int32_t yieldType);
typedef void*(__fastcall* FnEditPlayer)(int32_t playerId);

static constexpr const char* kMod = "BuildingYields";

static bool g_cfgEnable = true;
static std::atomic<bool> g_active{false};
static FnEditPlayer g_editPlayer = nullptr;
static FnFindUpdateChange g_origFuc = nullptr;
static FnFindUpdateChange g_origFucCs = nullptr;

template <size_t kModsOff, size_t kCountOff>
static inline BuildingYieldMod* FastFindUpdateChangeImpl(void* self, int32_t buildingType, int32_t yieldType,
                                                         FnFindUpdateChange origFn) {
    if (__builtin_expect(!g_active.load(std::memory_order_relaxed) || !self || !g_editPlayer, 0)) {
        return origFn(self, buildingType, yieldType);
    }
    const char* s = static_cast<const char*>(self);
    BuildingYieldMod* begin = *reinterpret_cast<BuildingYieldMod* const*>(s + kModsOff);
    const uint32_t count = *reinterpret_cast<const uint32_t*>(s + kCountOff);
    BuildingYieldMod* const end = begin + count;
    if (count == 0) return end;

    const int32_t* replTable = nullptr;
    bool replResolved = false;

    for (BuildingYieldMod* p = begin; p != end; ++p) {
        if (p->yield != yieldType) continue;
        if (p->building == buildingType) return p;

        if (!replResolved) {
            replResolved = true;
            const char* city = *reinterpret_cast<const char* const*>(s + kOffBuildingsCity);
            if (!city) return origFn(self, buildingType, yieldType);
            const int32_t owner = *reinterpret_cast<const int32_t*>(city + kOffCityOwner);
            const char* player = static_cast<const char*>(g_editPlayer(owner));
            if (player) {
                const char* holder = *reinterpret_cast<const char* const*>(player + kOffPlayerBuildingMap);
                if (holder) replTable = *reinterpret_cast<const int32_t* const*>(holder + kOffBuildingMapTable);
            }
        }
        const int32_t mapped = (p->building >= 0 && replTable) ? replTable[p->building] : -1;
        if (mapped == buildingType) return p;
    }
    return end;
}

static BuildingYieldMod* __fastcall Detour_FindUpdateChange(void* self, int32_t buildingType, int32_t yieldType) {
    return FastFindUpdateChangeImpl<kOffBuildingsMods, kOffBuildingsModCount>(self, buildingType, yieldType, g_origFuc);
}

static BuildingYieldMod* __fastcall Detour_FindUpdateChangeCityStates(void* self, int32_t buildingType, int32_t yieldType) {
    return FastFindUpdateChangeImpl<kOffBuildingsCsMods, kOffBuildingsCsModCount>(self, buildingType, yieldType, g_origFucCs);
}

class BuildingYieldsModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "FastFindUpdateChange for City::Buildings and CityStates modifier lookup";
    }
    ModuleDomain Domain() const override { return ModuleDomain::GameCore; }
    int Priority() const override { return 30; }

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgEnable = cfg.GetBool(kMod, "Enable", true, &w);
        if (!w.empty()) log.ModuleSay(kMod, "config warning: %s", w.c_str());
    }

    bool IsEnabled() const override { return g_cfgEnable; }

    bool VerifyTargets(const ModuleContext& ctx, std::string& failReason) override {
        const ImageView& img = ctx.image;
        const bool playerOk = VerifyPrologue(img, kP_EditPlayer, &failReason) &&
                              VerifyPrologue(img, kP_GetPlayer, &failReason) &&
                              VerifyRel(img, "EditPlayerGame", &failReason) &&
                              VerifyRel(img, "EditPlayerJmp", &failReason);
        fucOk_ = playerOk && VerifyPrologue(img, kP_FindUpdateChange, &failReason) &&
                 VerifySite(img, "FucBody", &failReason) &&
                 VerifyRel(img, "FucEditPlayer", &failReason);
        fucCsOk_ = playerOk && VerifyPrologue(img, kP_FindUpdateChangeCityStates, &failReason) &&
                   VerifySite(img, "FucCsBody", &failReason) &&
                   VerifyRel(img, "FucCsEditPlayer", &failReason);
        return fucOk_ || fucCsOk_;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_origFuc = nullptr;
        g_origFucCs = nullptr;
        g_editPlayer = reinterpret_cast<FnEditPlayer>(ctx.image.MutPtr(kPrologues[kP_EditPlayer].rva));

        bool hookedMain = false;
        bool hookedCs = false;
        std::string reason;
        if (fucOk_) {
            hookedMain = ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_FindUpdateChange].rva),
                reinterpret_cast<void*>(&Detour_FindUpdateChange),
                reinterpret_cast<void**>(&g_origFuc), kMod, &reason);
        }
        if (fucCsOk_) {
            hookedCs = ctx.mux->InstallExclusive(
                ctx.image.MutPtr(kPrologues[kP_FindUpdateChangeCityStates].rva),
                reinterpret_cast<void*>(&Detour_FindUpdateChangeCityStates),
                reinterpret_cast<void**>(&g_origFucCs), kMod, &reason);
        }

        if (hookedMain && hookedCs) {
            g_active.store(true, std::memory_order_release);
            detail = "active (buildings + citystates)";
            return ModuleStatus::Active;
        }
        if (hookedMain || hookedCs) {
            g_active.store(true, std::memory_order_release);
            detail = hookedMain ? "active (buildings only)" : "active (citystates only)";
            return ModuleStatus::Active;
        }
        detail = "yielded (" + reason + ")";
        return ModuleStatus::Yielded;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        g_active.store(false, std::memory_order_release);
        g_origFuc = nullptr;
        g_origFucCs = nullptr;
        g_editPlayer = nullptr;
    }

    void OnProcessExit() noexcept override {
        g_active.store(false, std::memory_order_relaxed);
    }

private:
    bool fucOk_ = false;
    bool fucCsOk_ = false;
};

REGISTER_GAMECORE_PERF_MODULE(BuildingYieldsModule);

}  // namespace
}  // namespace civ6perf::gamecore
