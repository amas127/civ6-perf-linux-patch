#pragma once

#include "core/TargetVerify.h"
#include <cstdint>

namespace civ6perf::fts_fast {

// Verified against installed Steam Civ 6 DX11 (CivilizationVI.exe), DX12 (CivilizationVI_DX12.exe),
// and DatabaseDLL_FinalRelease.dll. All 16-byte prologues are identical across DX11 and DX12.

static constexpr RangeRef kTargetsDX11[] = {
    {"FTS_AddData",    0x00bd680, 16, 0x3ca25b0656091252ull},
    {"FTS_ClearData",  0x00bd950, 16, 0x39201d1cc4a1e762ull},
    {"FTS_CreateCtx",  0x00bd9f0, 16, 0x69e107f29f797209ull},
    {"FTS_DestroyCtx", 0x00bdcd0, 16, 0x7d9d90242a6bd0a9ull},
    {"FTS_Optimize",   0x00bdec0, 16, 0x39201d1cc4a1e762ull},
    {"FTS_Search",     0x00bdf70, 16, 0xbb257b1461112e49ull},
    {"FTS_Shutdown",   0x00be2a0, 16, 0xdd596fa8b68b2dcaull},
};

static constexpr RangeRef kTargetsDX12[] = {
    {"FTS_AddData",    0x00be5c0, 16, 0x3ca25b0656091252ull},
    {"FTS_ClearData",  0x00be890, 16, 0x39201d1cc4a1e762ull},
    {"FTS_CreateCtx",  0x00be930, 16, 0x69e107f29f797209ull},
    {"FTS_DestroyCtx", 0x00bec10, 16, 0x7d9d90242a6bd0a9ull},
    {"FTS_Optimize",   0x00bee00, 16, 0x39201d1cc4a1e762ull},
    {"FTS_Search",     0x00beeb0, 16, 0xbb257b1461112e49ull},
    {"FTS_Shutdown",   0x00bf1e0, 16, 0xdd596fa8b68b2dcaull},
};

static constexpr RangeRef kTargetsDatabaseDll[] = {
    {"BeginTransaction", 0x0001910, 16, 0xc3fdce92b29997e5ull},
    {"Commit",           0x0001980, 16, 0xc2ecc707190481ccull},
};

static constexpr uint32_t kR_AddData_DX11    = 0x00bd680;
static constexpr uint32_t kR_ClearData_DX11  = 0x00bd950;
static constexpr uint32_t kR_CreateCtx_DX11  = 0x00bd9f0;
static constexpr uint32_t kR_DestroyCtx_DX11 = 0x00bdcd0;
static constexpr uint32_t kR_Optimize_DX11   = 0x00bdec0;
static constexpr uint32_t kR_Search_DX11     = 0x00bdf70;
static constexpr uint32_t kR_Shutdown_DX11   = 0x00be2a0;

static constexpr uint32_t kR_AddData_DX12    = 0x00be5c0;
static constexpr uint32_t kR_ClearData_DX12  = 0x00be890;
static constexpr uint32_t kR_CreateCtx_DX12  = 0x00be930;
static constexpr uint32_t kR_DestroyCtx_DX12 = 0x00bec10;
static constexpr uint32_t kR_Optimize_DX12   = 0x00bee00;
static constexpr uint32_t kR_Search_DX12     = 0x00beeb0;
static constexpr uint32_t kR_Shutdown_DX12   = 0x00bf1e0;

static constexpr wchar_t kDatabaseDllName[] = L"DatabaseDLL_FinalRelease.dll";
static constexpr uint32_t kR_DbBeginTransaction = 0x0001910;
static constexpr uint32_t kR_DbCommit           = 0x0001980;
static constexpr size_t kBeginTransactionSlot   = 13;  // +0x68
static constexpr size_t kCommitSlot             = 16;  // +0x80
static constexpr size_t kFtsConnOffset          = 0x08;

}  // namespace civ6perf::fts_fast
