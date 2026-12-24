#pragma once

// Verified targets for FastIO on Steam 1.0.12.74 binaries.
// CivilizationVI_DX12.exe sha256 9d5c0ce047493126a3b0606cabc7f8b03e203c19cf107588784647005045bc39
// CivilizationVI.exe      sha256 080928a2820d341f4dfaa07877d7b11a6a1a007752c39f09330a70993b10456b

#include "../../../core/TargetVerify.h"
#include <cstdint>

namespace civ6perf::fastio {

enum RangeId {
    kR_Close = 0,
    kR_WriteFileAtRaw,
    kR_WriteFileAtSlice,
    kR_OStreamWriteSlice,
    kR_OStreamWriteRaw,
    kR_OStreamOpen,
    kR_OStreamOpen1,
    kRangeCount
};

struct ExeTargets {
    const char* exe;
    RangeRef r[kRangeCount];
};

static const ExeTargets kTargetsDX12 = {
    "CivilizationVI_DX12.exe",
    {
        { "Close",                   0x996f00, 0x55, 0x4fba9c349bd40086ull },
        { "WriteFileAt_raw",         0x997660, 0xaf, 0xd3e98eb80c0b6cbbull },
        { "WriteFileAt_slice",       0x997710, 0x9f, 0x56ad2ff1e141e2e5ull },
        { "FileOStream_Write_slice", 0x99fe20, 0x37, 0xdc8e99cb18925822ull },
        { "FileOStream_Write_raw",   0x99fe60, 0x57, 0x613e85b4b93da594ull },
        { "FileOStream_Open",        0x99f820, 0x56, 0x486b462de63832bfull },
        { "FileOStream_Open1",       0x99f880, 0x6a, 0x58b51a004c2b4f53ull },
    }
};

static const ExeTargets kTargetsDX11 = {
    "CivilizationVI.exe",
    {
        { "Close",                   0x988570, 0x55, 0x09fef98b19b3fc8bull },
        { "WriteFileAt_raw",         0x988cd0, 0xaf, 0x729d0206187e8411ull },
        { "WriteFileAt_slice",       0x988d80, 0x9f, 0x8e28125112bcc559ull },
        { "FileOStream_Write_slice", 0x9914b0, 0x37, 0x861a3b994e507f82ull },
        { "FileOStream_Write_raw",   0x9914f0, 0x57, 0xaa95889603fad0d4ull },
        { "FileOStream_Open",        0x990eb0, 0x56, 0x4acc0ae5275ae0bfull },
        { "FileOStream_Open1",       0x990f10, 0x6a, 0xb6a415ece03218d3ull },
    }
};

}  // namespace civ6perf::fastio
