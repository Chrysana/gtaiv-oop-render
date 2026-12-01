// The D3D9 command protocol: shared by the 32-bit proxy (encoder, loopback
// decoder, capture writer) and the 64-bit tools that read the stream (the
// replayer, later the render host). Everything here has the same layout on
// x86 and x64: every field is 32 bits, and nothing pointer-sized is sent.
//
// Command layout (all fields 4-byte aligned):
//   uint16 op, uint16 reserved, uint32 total bytes, uint32 object handle, args...
//   scalar: 4 bytes. object: its handle (0 = null). blob: uint32 byte count
//   (kNull = null pointer), then the bytes, padded to 4.
//
// Captured sync calls (op names starting with Cap_, see capture.h) use the
// same layout: the inputs in parameter order, then the result, then the
// handle of every object the call returned.
#pragma once

#include <windows.h>
#include <d3d9.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace proxy::lb {

enum class Op : uint16_t {
#define PROXY_OP(name) name,
#include "generated/ops.inc"
#undef PROXY_OP
    Count
};

inline const char* const kOpNames[] = {
#define PROXY_OP(name) #name,
#include "generated/ops.inc"
#undef PROXY_OP
    "?"};

inline const char* opName(Op op)
{
    const auto i = static_cast<size_t>(op);
    return kOpNames[i < static_cast<size_t>(Op::Count) ? i : static_cast<size_t>(Op::Count)];
}

constexpr uint32_t kNull = 0xFFFFFFFF;      // blob: null pointer; returned-object handle: null out pointer
constexpr uint32_t kNoHandle = 0xFFFFFFFF;  // object without a handle (foreign, or the table was full)
constexpr uint32_t kHeaderBytes = 12;

constexpr uint32_t blobBytes(uint32_t n) { return 4 + (n == kNull ? 0 : (n + 3) & ~3u); }

// FNV-1a over every op name: a capture is only readable by a build with the same op table.
inline uint32_t opTableHash()
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < static_cast<size_t>(Op::Count); ++i) {
        for (const char* p = kOpNames[i]; *p; ++p) h = (h ^ static_cast<uint8_t>(*p)) * 16777619u;
        h = (h ^ 0xFF) * 16777619u;
    }
    return h;
}

// ---- capture files ------------------------------------------------------------------

struct CaptureHeader {
    char magic[8];         // "D3D9CAP\0"
    uint32_t version;      // kCaptureVersion
    uint32_t opCount;      // Op::Count of the writer
    uint32_t opHash;       // opTableHash() of the writer
    uint32_t headerBytes;  // sizeof(CaptureHeader)
};
// 2: wrapper handles are freed by FreeHandle commands
// 3: dynamic buffer locks are UploadBuffer commands in the stream (staging.h)
// 4: records may ask for a reply (kFlagReply); query GetData is recorded
// 5: IDirect3D9's queries (Cap_IDirect3D9_*) and failed CreateDevice calls (handle 0) are recorded
// 6: the device's queries (Cap_IDirect3DDevice9_TestCooperativeLevel and co.) are recorded
// 7: texture and surface locks are UploadRect commands in the stream (staging.h)
constexpr uint32_t kCaptureVersion = 7;
static_assert(sizeof(CaptureHeader) == 24, "capture header layout");

// ---- replies (the render host's answers, host.h) -------------------------------------
//
// A record whose reserved field has kFlagReply set asks the render host for
// a reply once it has run the call. Replies come back in the order the
// records were sent, on a second ring (ring.h), as a Reply and then
// `dataBytes` bytes of output (padded to 4). The file replayer ignores the flag.
constexpr uint16_t kFlagReply = 1;
constexpr uint32_t kMaxReplyData = 2048;  // outputs larger than this aren't sent (the largest: an adapter identifier)

enum class ReplyStatus : uint16_t {
    Ran = 0,     // the call ran; hr is its result
    NotRun = 1,  // the host couldn't run it (a stale handle or a malformed record)
};

struct Reply {
    uint32_t seq;        // 1 for the first record that asked, then counting up
    uint16_t op;         // the record's op
    uint16_t status;     // a ReplyStatus
    uint32_t hr;         // the host's result
    uint32_t dataBytes;  // output bytes after this (GetData's data); at most kMaxReplyData
    uint64_t doneTime;   // the host's QueryPerformanceCounter when it finished (the same clock in every process)
};
static_assert(sizeof(Reply) == 24, "the reply layout must be the same on x86 and x64");

// IDirect3D9's queries (step 4): the host runs them on its own IDirect3D9
// and replies with the same output the game got. Records: the inputs in
// parameter order, a word saying whether the output pointer was non-null
// (for calls that have one), then the game's result (its HRESULT, or the
// UINT/HMONITOR it returned). The reply's output is the struct, or the
// returned value as 4 bytes. Both sides fill a zeroed struct, so bytes the
// call doesn't write compare equal. CreateDevice calls that failed in the
// game are Cap_CreateDevice records with handle 0: the host tries the same
// call and replies with its result (and releases the device if it got one).
inline bool isDirect3D9Query(Op op)
{
    return op >= Op::Cap_IDirect3D9_GetAdapterCount && op <= Op::Cap_IDirect3D9_GetAdapterMonitor;
}
// The device's own queries (step 4b, device_queries.cpp): the same, on the
// device the record's handle names. Records: the inputs, the output word (for
// calls that have one), then the game's result. GetAvailableTextureMem's
// answer depends on what each side has allocated, so a different one is
// logged, not counted as a difference.
inline bool isDeviceQuery(Op op)
{
    return op >= Op::Cap_IDirect3DDevice9_TestCooperativeLevel && op <= Op::Cap_IDirect3DDevice9_GetNumberOfSwapChains;
}
// These go through the protocol as raw bytes. d3d9types.h packs to 4 on x86
// only, but their fields have the same offsets on x64; the adapter
// identifier just gets 4 bytes of padding at the end there, so only its
// first kAdapterIdentifierBytes are sent.
constexpr uint32_t kAdapterIdentifierBytes = 1100;
static_assert(offsetof(D3DADAPTER_IDENTIFIER9, DriverVersion) == 1056 &&
                  offsetof(D3DADAPTER_IDENTIFIER9, DeviceIdentifier) == 1080 &&
                  offsetof(D3DADAPTER_IDENTIFIER9, WHQLLevel) + sizeof(DWORD) == kAdapterIdentifierBytes,
              "adapter identifier layout");
static_assert(sizeof(D3DCAPS9) == 304, "caps layout");
static_assert(sizeof(D3DDISPLAYMODE) == 16, "display mode layout");
static_assert(kAdapterIdentifierBytes <= kMaxReplyData && sizeof(D3DCAPS9) <= kMaxReplyData,
              "IDirect3D9's outputs must fit in a reply");

// D3DPRESENT_PARAMETERS: 14 fields of 32 bits. The window handle goes in as
// its 32-bit value (window handles are the same in every process, and a
// 64-bit process sign-extends them). Readers use it only to present into the
// game's window (Host=present); otherwise they supply their own.
constexpr uint32_t kPresentParamsWords = 14;
constexpr size_t kPresentParamsWindowWord = 7;
inline HWND windowFromWord(uint32_t w)
{
    return reinterpret_cast<HWND>(static_cast<intptr_t>(static_cast<int32_t>(w)));
}
inline void packPresentParams(const D3DPRESENT_PARAMETERS& p, uint32_t out[kPresentParamsWords])
{
    const uint32_t v[kPresentParamsWords] = {p.BackBufferWidth,
                                             p.BackBufferHeight,
                                             static_cast<uint32_t>(p.BackBufferFormat),
                                             p.BackBufferCount,
                                             static_cast<uint32_t>(p.MultiSampleType),
                                             p.MultiSampleQuality,
                                             static_cast<uint32_t>(p.SwapEffect),
                                             static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p.hDeviceWindow)),
                                             static_cast<uint32_t>(p.Windowed),
                                             static_cast<uint32_t>(p.EnableAutoDepthStencil),
                                             static_cast<uint32_t>(p.AutoDepthStencilFormat),
                                             p.Flags,
                                             p.FullScreen_RefreshRateInHz,
                                             p.PresentationInterval};
    std::memcpy(out, v, sizeof v);
}
inline void unpackPresentParams(const uint32_t in[kPresentParamsWords], HWND window, D3DPRESENT_PARAMETERS* p)
{
    *p = {};
    p->BackBufferWidth = in[0];
    p->BackBufferHeight = in[1];
    p->BackBufferFormat = static_cast<D3DFORMAT>(in[2]);
    p->BackBufferCount = in[3];
    p->MultiSampleType = static_cast<D3DMULTISAMPLE_TYPE>(in[4]);
    p->MultiSampleQuality = in[5];
    p->SwapEffect = static_cast<D3DSWAPEFFECT>(in[6]);
    p->hDeviceWindow = window;
    p->Windowed = static_cast<BOOL>(in[8]);
    p->EnableAutoDepthStencil = static_cast<BOOL>(in[9]);
    p->AutoDepthStencilFormat = static_cast<D3DFORMAT>(in[10]);
    p->Flags = in[11];
    p->FullScreen_RefreshRateInHz = in[12];
    p->PresentationInterval = in[13];
}

// Upload records (Cap_Upload*): which part of which object the game wrote.
enum class UploadTarget : uint32_t { VertexBuffer, IndexBuffer, Texture, CubeTexture, Surface, VolumeTexture, Volume };

// Memory layout of a lockable format: blocks of blockW x blockH pixels, each
// bytesPerBlock bytes. bytesPerBlock == 0: unknown (not captured).
struct FormatLayout {
    uint32_t blockW = 1, blockH = 1, bytesPerBlock = 0;
};
inline FormatLayout formatLayout(D3DFORMAT f)
{
    switch (static_cast<DWORD>(f)) {
    case D3DFMT_A32B32G32R32F: return {1, 1, 16};
    case D3DFMT_A16B16G16R16:
    case D3DFMT_A16B16G16R16F:
    case D3DFMT_Q16W16V16U16:
    case D3DFMT_G32R32F: return {1, 1, 8};
    case D3DFMT_A8R8G8B8:
    case D3DFMT_X8R8G8B8:
    case D3DFMT_A8B8G8R8:
    case D3DFMT_X8B8G8R8:
    case D3DFMT_A2R10G10B10:
    case D3DFMT_A2B10G10R10:
    case D3DFMT_G16R16:
    case D3DFMT_G16R16F:
    case D3DFMT_R32F:
    case D3DFMT_Q8W8V8U8:
    case D3DFMT_V16U16:
    case D3DFMT_X8L8V8U8:
    case D3DFMT_A2W10V10U10:
    case D3DFMT_D32F_LOCKABLE:
    case D3DFMT_D32_LOCKABLE:
    case D3DFMT_INDEX32: return {1, 1, 4};
    case D3DFMT_R8G8B8: return {1, 1, 3};
    case D3DFMT_R5G6B5:
    case D3DFMT_X1R5G5B5:
    case D3DFMT_A1R5G5B5:
    case D3DFMT_A4R4G4B4:
    case D3DFMT_X4R4G4B4:
    case D3DFMT_A8R3G3B2:
    case D3DFMT_A8L8:
    case D3DFMT_A8P8:
    case D3DFMT_L16:
    case D3DFMT_R16F:
    case D3DFMT_V8U8:
    case D3DFMT_L6V5U5:
    case D3DFMT_D16_LOCKABLE:
    case D3DFMT_INDEX16: return {1, 1, 2};
    case D3DFMT_A8:
    case D3DFMT_L8:
    case D3DFMT_P8:
    case D3DFMT_R3G3B2:
    case D3DFMT_A4L4: return {1, 1, 1};
    case D3DFMT_UYVY:
    case D3DFMT_YUY2:
    case D3DFMT_R8G8_B8G8:
    case D3DFMT_G8R8_G8B8: return {2, 1, 4};
    case D3DFMT_DXT1:
    case MAKEFOURCC('A', 'T', 'I', '1'): return {4, 4, 8};
    case D3DFMT_DXT2:
    case D3DFMT_DXT3:
    case D3DFMT_DXT4:
    case D3DFMT_DXT5:
    case MAKEFOURCC('A', 'T', 'I', '2'): return {4, 4, 16};
    default: return {};
    }
}

}  // namespace proxy::lb
