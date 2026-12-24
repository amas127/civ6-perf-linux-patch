#pragma once

#include "core/TargetVerify.h"
#include <cstdint>

namespace civ6perf::string_intern {

// Verified against installed Steam Civ 6 DX11 (CivilizationVI.exe) and DX12 (CivilizationVI_DX12.exe).
// GlobalStr_Intern: String::Global intern table lookup/insert (called by 5,976+ call sites across
//                   BLP deserialization, ArtDef consumer config, UI loading, and StartupGame).
// GlobalStr_GetTbl: Returns the process-immortal singleton GlobalStringTable*.

static constexpr RangeRef kTargetsDX11[] = {
    {"GlobalStr_Intern", 0x09affc0, 16, 0xd557b63fe1367e53ull},
    {"GlobalStr_GetTbl", 0x09b0220, 12, 0xcba957f15322c6feull},
};

static constexpr RangeRef kTargetsDX12[] = {
    {"GlobalStr_Intern", 0x09be640, 16, 0xd557b63fe1367e53ull},
    {"GlobalStr_GetTbl", 0x09be8a0, 12, 0xcba957f15322c6feull},
};

static constexpr uint32_t kR_GlobalStrIntern_DX11 = 0x09affc0;
static constexpr uint32_t kR_GlobalStrGetTbl_DX11 = 0x09b0220;

static constexpr uint32_t kR_GlobalStrIntern_DX12 = 0x09be640;
static constexpr uint32_t kR_GlobalStrGetTbl_DX12 = 0x09be8a0;

// Verified layout of Firaxis GlobalStringTable entry (0x9b0108..0x9b0134):
//   +0x00: uint32_t id
//   +0x08: Entry* next
//   +0x10: char text[len + 1] (null-terminated, allocated in immortal bump arena)
static constexpr size_t kEntryTextOffset = 0x10;

}  // namespace civ6perf::string_intern
