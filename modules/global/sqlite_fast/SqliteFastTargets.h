#pragma once

// Fail-closed targets for DatabaseDLL_FinalRelease.dll (shared by both DX11 and DX12).

#include "core/TargetVerify.h"
#include <cstdint>

namespace civ6perf::sqlite_fast {

inline constexpr const wchar_t* kDatabaseDllName = L"DatabaseDLL_FinalRelease.dll";
inline constexpr const char* kCreateConnectionExport =
    "?CreateConnection@Database@@YAPEAVIDatabaseConnection1@1@PEBDHPEAVIDatabaseLogger@1@@Z";

inline constexpr uint32_t kR_CreateConnection = 0x001020u;
inline constexpr uint32_t kR_ConnectionCtor   = 0x0013C0u;
inline constexpr uint32_t kR_ExecuteSingle    = 0x001AE0u;
inline constexpr size_t   kExecuteSingleSlot  = 4u;  // vtable offset +0x20

inline constexpr RangeRef kTargetsDatabaseDll[] = {
    {"CreateConnection", 0x001020, 0x38, 0x1145a8388647ae23ull},
    {"ConnectionCtor",   0x0013C0, 0x28, 0xe36d09633cde088full},
    {"ExecuteSingle",    0x001AE0, 0x30, 0x6c4ea55e45522c7dull},
};

}  // namespace civ6perf::sqlite_fast
