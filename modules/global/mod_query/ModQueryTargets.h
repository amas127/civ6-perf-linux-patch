#pragma once

// Verified targets for ModQuery on Steam 1.0.12.74 binaries.
// CivilizationVI_DX12.exe sha256 9d5c0ce047493126a3b0606cabc7f8b03e203c19cf107588784647005045bc39
// CivilizationVI.exe      sha256 080928a2820d341f4dfaa07877d7b11a6a1a007752c39f09330a70993b10456b

#include "../../../core/TargetVerify.h"
#include <cstdint>

namespace civ6perf::modquery {

enum RangeId {
    kR_ProcessInput,
    kR_GetStatement,
    kR_EnabledMods,
    kR_Shutdown,
    kR_ModList,
    kR_UIUpdate,
    kR_CompareNoCase,
    kRangeCount
};

struct ExeTargets {
    const char* exe;
    RangeRef r[kRangeCount];
};

static const ExeTargets kTargetsDX12 = {
    "CivilizationVI_DX12.exe",
    {
        { "ProcessInput",  0x895320, 0x234, 0xeedab25f2015f61full },
        { "GetStatement",  0xf26650, 0xcf,  0x899f12673bbc1154ull },
        { "EnabledMods",   0xb416a0, 0x949, 0xe79379cf7357eca0ull },
        { "Shutdown",      0xb406d0, 0x1e6, 0x1b2a5b45fb89d8e2ull },
        { "ModList",       0xb42480, 0x3a,  0xcd539a2ea8a595c6ull },
        { "UIUpdate",      0x89a750, 0x9e,  0x8be4e5cb705da784ull },
        { "CompareNoCase", 0x992d80, 0x1cc, 0x68961ef8df9d514eull },
    }
};

static const ExeTargets kTargetsDX11 = {
    "CivilizationVI.exe",
    {
        { "ProcessInput",  0x892c80, 0x234, 0xdd02dbac11f9c403ull },
        { "GetStatement",  0xf17a30, 0xcf,  0x899f12673bbc1154ull },
        { "EnabledMods",   0xb32af0, 0x949, 0x0267f9949912ee78ull },
        { "Shutdown",      0xb31b30, 0x1e6, 0xc14b0df3edae267dull },
        { "ModList",       0xb338d0, 0x3a,  0x8b9dd764d4879b50ull },
        { "UIUpdate",      0x898030, 0x9e,  0x2f6dfffed882291bull },
        { "CompareNoCase", 0x9843f0, 0x1cc, 0x5a8b416f5b46ffceull },
    }
};

}  // namespace civ6perf::modquery
