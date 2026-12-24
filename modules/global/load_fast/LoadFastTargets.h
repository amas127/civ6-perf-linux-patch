#pragma once

#include "core/TargetVerify.h"
#include <cstdint>

namespace civ6perf::load_fast {

// Verified against installed Steam Civ 6 DX11 (CivilizationVI.exe) and DX12 (CivilizationVI_DX12.exe).
// All 16-byte entry prologues are identical across DX11 and DX12.
//
// Loc_LoadXML:        Modding LocalizedText XML file loader (reads file buffer -> calls XMLSerializer_Load)
// XMLSerializer_Load: Database::XMLSerializer::Load(self, filename, xmlBuf, len)

static constexpr RangeRef kTargetsDX11[] = {
    {"Loc_LoadXML",        0x0262190, 16, 0xd8b4c3012c462ed7ull},
    {"XMLSerializer_Load", 0x079de90, 16, 0x60d3efd802971575ull},
};

static constexpr RangeRef kTargetsDX12[] = {
    {"Loc_LoadXML",        0x0263160, 16, 0xd8b4c3012c462ed7ull},
    {"XMLSerializer_Load", 0x079f1e0, 16, 0x60d3efd802971575ull},
};

static constexpr uint32_t kR_LocLoadXml_DX11       = 0x0262190;
static constexpr uint32_t kR_XmlSerializer_DX11    = 0x079de90;

static constexpr uint32_t kR_LocLoadXml_DX12       = 0x0263160;
static constexpr uint32_t kR_XmlSerializer_DX12    = 0x079f1e0;

static constexpr wchar_t kLocalizationDllName[] = L"Localization_FinalRelease.dll";
static constexpr char kGetCurrentLanguageExport[] =
    "?GetCurrentLanguage@Localization@@YAAEBVLanguage@1@XZ";
static constexpr char kLanguageGetTypeExport[] =
    "?GetType@Language@Localization@@QEBAPEBDXZ";

}  // namespace civ6perf::load_fast
