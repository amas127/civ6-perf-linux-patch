#pragma once

// Verified targets for SyncFix on Steam 1.0.12.74 binaries.
// CivilizationVI_DX12.exe sha256 9d5c0ce047493126a3b0606cabc7f8b03e203c19cf107588784647005045bc39
// CivilizationVI.exe      sha256 080928a2820d341f4dfaa07877d7b11a6a1a007752c39f09330a70993b10456b

#include "../../../core/TargetVerify.h"
#include <cstdint>

namespace civ6perf::syncfix {

enum RangeId {
    kR_Register,
    kR_Unregister,
    kR_Erase,
    kR_DoInsertKey,
    kR_IndexOperator,
    kR_DoRehash,
    kR_GetRehashRequired,
    kR_Alloc,
    kR_Free,
    kR_Ctor,
    kR_PrimeTable,
    kRangeCount
};

struct ExeTargets {
    const char* exe;
    RangeRef r[kRangeCount];
    uint32_t vtable;
};

static const ExeTargets kTargetsDX12 = {
    "CivilizationVI_DX12.exe",
    {
        { "Register",          0x7f77c0, 0xaae, 0x39d08a4753c1e015ull },
        { "Unregister",        0x7f9200, 0xac6, 0xcac9b355e662ee26ull },
        { "Erase",             0x7f9e20, 0x97,  0xb85caf6a20c4d442ull },
        { "DoInsertKey",       0x7f2f30, 0x127, 0x4d990795a6503685ull },
        { "IndexOperator",     0x7f2200, 0x72,  0x9448fa22efeb7839ull },
        { "DoRehash",          0x7f3160, 0x103, 0x57a1dce829df5cedull },
        { "GetRehashRequired", 0xea2520, 0x1db, 0x1a38ecd48b5174caull },
        { "Alloc",             0xea1dd0, 0x1d,  0xdfeea8ea30b1a2edull },
        { "Free",              0x267cd0, 0x8,   0x0cfca63a65d66eddull },
        { "Ctor",              0x7f1d50, 0xe3,  0x322fdfcec995d955ull },
        { "PrimeTable",        0x11395f0,0x400, 0x68bdc6063ad25103ull },
    },
    0x104eaf8
};

static const ExeTargets kTargetsDX11 = {
    "CivilizationVI.exe",
    {
        { "Register",          0x7f65b0, 0xaae, 0x15b0dccc7859772bull },
        { "Unregister",        0x7f7ff0, 0xac6, 0xaefd840dcea53fc2ull },
        { "Erase",             0x7f8c10, 0x97,  0xae14406e8900e6f8ull },
        { "DoInsertKey",       0x7f1d30, 0x127, 0xbe73c22a6fa1c66aull },
        { "IndexOperator",     0x7f1000, 0x72,  0x9448fa22efeb7839ull },
        { "DoRehash",          0x7f9ac0, 0x103, 0xff84edcbf8e8d6f5ull },
        { "GetRehashRequired", 0xe94770, 0x1db, 0x5d4108449569bc7bull },
        { "Alloc",             0xe94030, 0x1d,  0x6bece56d0f957331ull },
        { "Free",              0x648b70, 0x8,   0x5373d7b52a70823cull },
        { "Ctor",              0x7f0b50, 0xe3,  0xff7ccf819003d4d2ull },
        { "PrimeTable",        0x1128740,0x400, 0x68bdc6063ad25103ull },
    },
    0x103f5b8
};

}  // namespace civ6perf::syncfix
