#pragma once

// Verified targets for SaveFast on Steam 1.0.12.74 binaries.
// CivilizationVI_DX12.exe sha256 9d5c0ce047493126a3b0606cabc7f8b03e203c19cf107588784647005045bc39
// CivilizationVI.exe      sha256 080928a2820d341f4dfaa07877d7b11a6a1a007752c39f09330a70993b10456b

#include "../../../core/TargetVerify.h"
#include <cstdint>

namespace civ6perf::savefast {

enum RangeId {
    kR_ZlibOStreamCtor = 0,
    kR_ZlibOStreamFlush,
    kR_ZlibOStreamWriteSlice,
    kR_ZlibOStreamWriteRaw,
    kR_ZlibIStreamCtor,
    kR_ZlibIStreamDtor,
    kR_ZlibIStreamDelDtor,
    kR_ZlibIStreamReadSlice,
    kR_ZlibIStreamReadRaw,
    kR_DeflateInit127,
    kR_InflateInit127,
    kR_Inflate127,
    kR_InflateEnd127,
    kR_MemBufEnsureCap,
    kR_DoGameStateSaveRequest,
    kRangeCount
};

struct ExeTargets {
    const char* exe;
    uint32_t zlibIStreamVtableRva;
    RangeRef r[kRangeCount];
};

static const ExeTargets kTargetsDX12 = {
    "CivilizationVI_DX12.exe",
    0x107e0c0,
    {
        { "ZlibOStream_Ctor",       0x9a0710, 0x37,  0x30209885e4d81628ull },
        { "ZlibOStream_Flush",      0x9a08a0, 0xed,  0xfb9a3c2660c62fd6ull },
        { "ZlibOStream_WriteSlice", 0x9a0b60, 0xfd,  0xb83fe5ee6976f91dull },
        { "ZlibOStream_WriteRaw",   0x9a0c60, 0x47,  0x2c0f1403d6cb830full },
        { "ZlibIStream_Ctor",       0x9a06d0, 0x37,  0xacf40e828811a048ull },
        { "ZlibIStream_Dtor",       0x9a0750, 0x42,  0x0c882eecfdbbc12full },
        { "ZlibIStream_DelDtor",    0x9a07e0, 0x53,  0xa2e9961899c84515ull },
        { "ZlibIStream_ReadSlice",  0x9a09c0, 0x197, 0x7a3f2d38849714d9ull },
        { "ZlibIStream_ReadRaw",    0x9a0240, 0x7d,  0xacba1dac1d326a12ull },
        { "deflateInit_127",        0xef5220, 0x32,  0x7db3a0b37621e239ull },
        { "inflateInit_127",        0x6fdf20, 0xdb,  0x93dad1fe1e65caf0ull },
        { "inflate_127",            0x6fc680, 0x40,  0x062b6531392f9a41ull },
        { "inflateEnd_127",         0xf67250, 0x56,  0xabee66c85033d3f5ull },
        { "MemBuf_EnsureCap",       0x997e60, 0x40,  0xee265164418857c3ull },
        { "DoGameStateSaveRequest", 0x165c90, 0x40,  0x2c223e12bf8edc84ull },
    }
};

static const ExeTargets kTargetsDX11 = {
    "CivilizationVI.exe",
    0x106d510,
    {
        { "ZlibOStream_Ctor",       0x991d30, 0x37,  0x475caf8c74c730dfull },
        { "ZlibOStream_Flush",      0x991ec0, 0xed,  0xe7c8f70be5e7604eull },
        { "ZlibOStream_WriteSlice", 0x992210, 0xfd,  0x6797e36e6a2969b8ull },
        { "ZlibOStream_WriteRaw",   0x992310, 0x47,  0x8e571e6672f45eefull },
        { "ZlibIStream_Ctor",       0x991cf0, 0x37,  0x30aa3c626a4762bfull },
        { "ZlibIStream_Dtor",       0x991d70, 0x42,  0x5d0c7f4c81fec511ull },
        { "ZlibIStream_DelDtor",    0x991e00, 0x53,  0xfec934d585f25bf7ull },
        { "ZlibIStream_ReadSlice",  0x991ff0, 0x197, 0x60df83687f740099ull },
        { "ZlibIStream_ReadRaw",    0x992190, 0x7d,  0xd740615294e46956ull },
        { "deflateInit_127",        0xee74a0, 0x32,  0x7db3a0b37621e239ull },
        { "inflateInit_127",        0xf58130, 0xdb,  0xd48ef4f3e9421d83ull },
        { "inflate_127",            0x6fab00, 0x40,  0x062b6531392f9a41ull },
        { "inflateEnd_127",         0xf57fe0, 0x56,  0xabee66c85033d3f5ull },
        { "MemBuf_EnsureCap",       0x9894b0, 0x40,  0xee265164418857c3ull },
        { "DoGameStateSaveRequest", 0x165350, 0x40,  0x1a3eb05d4c3fa2e2ull },
    }
};

}  // namespace civ6perf::savefast
