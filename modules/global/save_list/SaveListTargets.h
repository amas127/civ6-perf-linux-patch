#pragma once

// Verified targets for SaveList (header + FileIStream read-ahead) on Steam 1.0.12.74 binaries.
// CivilizationVI_DX12.exe sha256 9d5c0ce047493126a3b0606cabc7f8b03e203c19cf107588784647005045bc39
// CivilizationVI.exe      sha256 080928a2820d341f4dfaa07877d7b11a6a1a007752c39f09330a70993b10456b

#include "../../../core/TargetVerify.h"
#include <cstdint>

namespace civ6perf::savelist {

enum RangeId {
    kR_ReadHeader,
    kR_ReadFileAt,
    kR_StreamRead,
    kR_StreamCtor,
    kR_OpenFile,
    kR_MapParse,
    kR_RecordParse,
    kR_ValueParse,
    kR_ProcessQuery,
    kR_Close,
    kRangeCount
};

struct ExeTargets {
    const char* exe;
    RangeRef r[kRangeCount];
    uint32_t streamVtable;
};

static const ExeTargets kTargetsDX12 = {
    "CivilizationVI_DX12.exe",
    {
        { "ReadHeader",   0x16a580, 0x93,  0x2a51760898777126ull },
        { "ReadFileAt",   0x997410, 0xb0,  0xb77bbca57c49aec0ull },
        { "StreamRead",   0x9a0640, 0x85,  0xeb450878ec018fb9ull },
        { "StreamCtor",   0x9a03c0, 0x4e,  0xdba5c8f8b9c1e882ull },
        { "OpenFile",     0x996630, 0xb5,  0x722370e0262606c9ull },
        { "MapParse",     0x7adf10, 0x354, 0xfd56b2c039abae9full },
        { "RecordParse",  0x7a8a70, 0xe1,  0x63c3ed06d5629991ull },
        { "ValueParse",   0x7a3410, 0x3d5, 0xc3102992a2697540ull },
        { "ProcessQuery", 0x165b60, 0x121, 0x70fb87c06846ba2aull },
        { "Close",        0x996f00, 0x55,  0x4fba9c349bd40086ull },
    },
    0x107e060
};

static const ExeTargets kTargetsDX11 = {
    "CivilizationVI.exe",
    {
        { "ReadHeader",   0x169c40, 0x93,  0xe1d0c20a60abb2ddull },
        { "ReadFileAt",   0x988a80, 0xb0,  0x9f3bfb46dd453d56ull },
        { "StreamRead",   0x991c50, 0x85,  0x0929396079ecd3a3ull },
        { "StreamCtor",   0x9919e0, 0x4e,  0x541a5505b185c0d1ull },
        { "OpenFile",     0x987ca0, 0xb5,  0x299f0dfe0cad19c7ull },
        { "MapParse",     0x7acb30, 0x354, 0xe97590e56e51d8fbull },
        { "RecordParse",  0x7a7800, 0xe1,  0xecb3453a0d547c68ull },
        { "ValueParse",   0x7a2020, 0x3d5, 0x1c768a6cd0695a2bull },
        { "ProcessQuery", 0x165220, 0x121, 0x62ff415497d20527ull },
        { "Close",        0x988570, 0x55,  0x09fef98b19b3fc8bull },
    },
    0x106d4b0
};

}  // namespace civ6perf::savelist
