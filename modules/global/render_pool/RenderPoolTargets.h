#pragma once

// Verified targets for RenderPoolFast on Steam 1.0.12.74 binaries.
// CivilizationVI_DX12.exe sha256 9d5c0ce047493126a3b0606cabc7f8b03e203c19cf107588784647005045bc39
// CivilizationVI.exe      sha256 080928a2820d341f4dfaa07877d7b11a6a1a007752c39f09330a70993b10456b

#include "../../../core/TargetVerify.h"
#include <cstdint>

namespace civ6perf::renderpool {

enum CommonRangeId {
    kR_CmdStreamCtor = 0,
    kR_UpdateSubresourceMem,
    kR_UpdateSubresourceInv,
    kR_EngineAlloc,
    kR_EngineFree,
    kCommonRangeCount
};

enum Dx12ExtraRangeId {
    kR_TransientPoolInit = kCommonRangeCount,
    kR_TransientPoolAlloc,
    kR_TransientChunkPush,
    kR_TransientDescPush,
    kR_TransientGpuCreate,
    kDx12RangeCount
};

struct Dx12Targets {
    const char* exe;
    uint32_t gPoolAllocRva;   // 0x14f40b040
    uint32_t gChunksListRva;  // 0x14f40b060
    uint32_t gDescsListRva;   // 0x14f40b080
    RangeRef r[kDx12RangeCount];
};

struct Dx11Targets {
    const char* exe;
    RangeRef r[kCommonRangeCount];
};

static const Dx12Targets kTargetsDX12 = {
    "CivilizationVI_DX12.exe",
    0xf40b040,
    0xf40b060,
    0xf40b080,
    {
        { "CmdStream_Ctor",       0x954f30, 0x40, 0x8a8c436ea655c024ull },
        { "UpdateSubresourceMem", 0x955600, 0x40, 0xd5b90ca36c9f99daull },
        { "UpdateSubresourceInv", 0x957380, 0x40, 0x1c0ef44a35ff6a43ull },
        { "EngineAlloc",          0x990ca0, 0x14, 0xc2cff7de89ba9978ull },
        { "EngineFree",           0x990bc0, 0x07, 0xdab11aadff805439ull },
        { "TransientPool_Init",   0x975ee0, 0x71, 0xdfb738a13743f66bull },
        { "TransientPool_Alloc",  0x975ab0, 0x40, 0x3ac6d19788e62003ull },
        { "TransientChunk_Push",  0x9757c0, 0x40, 0x01bd4f4ea62dd70bull },
        { "TransientDesc_Push",   0x975670, 0x40, 0x6fde1068d25b04afull },
        { "TransientGpu_Create",  0x969c40, 0x40, 0xa0fecaca2ce9d473ull },
    }
};

static const Dx11Targets kTargetsDX11 = {
    "CivilizationVI.exe",
    {
        { "CmdStream_Ctor",       0x9611f0, 0x40, 0xc5d7067d50cca56bull },
        { "UpdateSubresourceMem", 0x9618c0, 0x40, 0xd5b90ca36c9f99daull },
        { "UpdateSubresourceInv", 0x963640, 0x40, 0x7db36cac815a6e75ull },
        { "EngineAlloc",          0x9822d0, 0x14, 0x21305c7ad366be0aull },
        { "EngineFree",           0x982210, 0x07, 0x2a45f4efbc97459bull },
    }
};

}  // namespace civ6perf::renderpool
