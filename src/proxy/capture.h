// Capture to file (milestone 2c, loopback mode only): everything a replayer
// in another process needs to redo the game's rendering, in the protocol of
// protocol.h.
//
//   deferred calls     the command buffer's bytes, appended at every flush
//   sync calls         a Cap_<Interface>_<Method> record after the real call,
//                      for every call that creates or returns objects, plus
//                      Present, Reset and the few others with side effects
//                      (pure queries are left out)
//   Lock/Unlock        a Cap_Upload* record at Unlock with the bytes the game
//                      wrote (read-only locks are left out). Dynamic buffers
//                      in the default pool don't get here: their locks are
//                      answered on the game side (staging.h), and Unlock is
//                      an UploadBuffer command, part of the deferred calls.
//                      (Their memory is also ~250x slower to read than to
//                      write: DXVK maps them where the GPU reads them.)
//                      Texture, lockable-surface and static buffer locks
//                      are staged too (UploadRect and UploadBuffer commands),
//                      unless StageLocks=0.
//   wrapper destroyed  a FreeHandle command, part of the deferred calls: the
//                      handle is gone (it may be reused)
//   device destroyed   Cap_Destroy with the device's handle
//   CreateDevice       Cap_CreateDevice, the first record (with the render
//                      host, IDirect3D9's queries may come first, and a failed
//                      CreateDevice is a Cap_CreateDevice with handle 0)
//   IDirect3D9 queries Cap_IDirect3D9_<method>, to the render host only
//                      (adapter.cpp, protocol.h)
//   anything else      Cap_Missed with the call's name: the capture is
//                      incomplete from there on (also logged)
//   deferred failure   Cap_DeferredFailed after the batch it happened in
//   query GetData      Cap_IDirect3DQuery9_GetData (for the render host's reply)
//
// With the render host (Host=mirror, host.h), records of calls that return an
// HRESULT ask for a reply, and the stream goes out in chunks as it grows, not
// only at Present, so the host works alongside the game.
//
// Enabled with D3D9Proxy.ini [Proxy] Capture=<file> (relative to the proxy's
// folder) or the environment variable D3D9PROXY_CAPTURE. It starts at
// CreateDevice and stops at CaptureFrames presents (0 = no limit) or
// CaptureMaxMB megabytes (default 4096), whichever comes first. Everything
// here runs under the loopback lock.
#pragma once

#include <windows.h>
#include <d3d9.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <utility>

#include "protocol.h"

namespace proxy {
struct WrapperCore;
}

namespace proxy::cap {

extern bool g_on;     // recording right now
extern bool g_hooks;  // the Lock/Unlock hooks run: from the capture's start on, since a
                      // staged lock may still be open when the capture stops

void configure();  // from lb::init(): reads the settings (loopback mode only)
// From Direct3DCreate9: the stream to the render host starts here, before
// any device, so the host can answer IDirect3D9's queries (step 4).
void onDirect3D();
// IDirect3D9's queries are recorded (adapter.cpp): streaming to the host, with replies.
bool queriesToHost();
// From CreateDevice: opens the file on the first device, then records the device.
void startDevice(uint32_t deviceHandle, UINT adapter, D3DDEVTYPE type, DWORD flags, const D3DPRESENT_PARAMETERS* pp);
// A CreateDevice that failed in the game: recorded with handle 0, so the host tries it too.
void failedDevice(UINT adapter, D3DDEVTYPE type, DWORD flags, const D3DPRESENT_PARAMETERS* pp, HRESULT hr);
void appendCommands(const uint8_t* data, size_t bytes);  // a flush of the command buffer
void onDestroy(const WrapperCore* core);                 // a wrapper is going away: drops its lock state
void onDeviceDestroyed(uint32_t deviceHandle);  // the capture stops with the last device
void onPresent();                                         // writes to disk; stops at the limits
void noteMissed(const char* what);                        // a call the capture can't record
// A deferred call failed when the loopback decoder ran it (in the batch just
// appended): a replayer should see the same failure, so it isn't an error there.
void noteDeferredFailure(lb::Op op, HRESULT hr);
std::string stats();                                      // one line for the periodic report

// One record. The caller holds the loopback lock and has checked g_on.
class Record {
public:
    Record(lb::Op op, uint32_t handle, uint32_t argBytes);
    ~Record();
    Record(const Record&) = delete;
    Record& operator=(const Record&) = delete;

    template <class T>
    void put(T v)
    {
        static_assert(sizeof(T) == 4, "capture scalars must be 32-bit");
        std::memcpy(p_, &v, 4);
        p_ += 4;
    }
    void blob(const void* data, uint32_t n)
    {
        put(n);
        if (n == lb::kNull) return;
        std::memcpy(p_, data, n);
        const uint32_t padded = (n + 3) & ~3u;
        std::memset(p_ + n, 0, padded - n);
        p_ += padded;
    }
    uint8_t* reserve(uint32_t n);  // a blob the caller fills in: writes the count, returns where the bytes go
    // Asks the render host for a reply (Host=mirror with HostReplies on, else
    // nothing): the record goes out when it's done, and the host's answer is
    // checked against the game's (`game`, and `n` bytes of output at `data`).
    void reply(HRESULT game, const void* data = nullptr, uint32_t n = 0);
    // The same, when the game has no answer of its own to compare (the host's is the only one).
    void replyUnchecked();
    // Logged with both answers when the reply comes back (a few, chosen calls).
    void note(std::string text) { note_ = std::move(text); }

private:
    uint8_t* p_;
    uint8_t* end_;
    uint32_t header_;  // the record's offset in the buffer
    lb::Op op_;
    bool reply_ = false;
    bool check_ = true;
    HRESULT game_ = S_OK;
    const void* data_ = nullptr;
    uint32_t dataBytes_ = 0;
    std::string note_;
};

// The handle a returned object is recorded as: kNull when the out pointer was
// null, 0 when the call failed or returned nothing, else its wrapper's handle.
uint32_t outHandle(HRESULT hr, void** out);
template <class T>
uint32_t outHandle(HRESULT hr, T** out)
{
    return outHandle(hr, reinterpret_cast<void**>(out));
}
// Byte counts of variable-length inputs.
uint32_t declBytes(const D3DVERTEXELEMENT9* elements);  // up to and including D3DDECL_END
uint32_t shaderBytes(const DWORD* function);            // up to and including the end token

// ---- locks: remembered at Lock, recorded as an upload at Unlock ----
void onLock(WrapperCore& c, IDirect3DVertexBuffer9* real, UINT offset, UINT size, void** data, DWORD flags, HRESULT hr);
void onLock(WrapperCore& c, IDirect3DIndexBuffer9* real, UINT offset, UINT size, void** data, DWORD flags, HRESULT hr);
void onLockRect(WrapperCore& c, IDirect3DTexture9* real, UINT level, const D3DLOCKED_RECT* lr, const RECT* rect,
                DWORD flags, HRESULT hr);
void onLockRect(WrapperCore& c, IDirect3DCubeTexture9* real, D3DCUBEMAP_FACES face, UINT level,
                const D3DLOCKED_RECT* lr, const RECT* rect, DWORD flags, HRESULT hr);
void onLockRect(WrapperCore& c, IDirect3DSurface9* real, const D3DLOCKED_RECT* lr, const RECT* rect, DWORD flags,
                HRESULT hr);
void onLockBox(WrapperCore& c, IDirect3DVolumeTexture9* real, UINT level, const D3DLOCKED_BOX* lb, const D3DBOX* box,
               DWORD flags, HRESULT hr);
void onLockBox(WrapperCore& c, IDirect3DVolume9* real, const D3DLOCKED_BOX* lb, const D3DBOX* box, DWORD flags,
               HRESULT hr);
// Before the real Unlock: records the locked bytes. face/level 0 where the call has none.
void onUnlock(WrapperCore& c, UINT face, UINT level);

// Query GetData: not needed to replay, but recorded so the render host answers it too.
// Records a query's GetData (with the game's result `hr`) for the host's reply.
// Returns the result to give the game: in no-draw mode the host's answer (its
// output copied to `data`), otherwise `hr`.
HRESULT onGetData(WrapperCore& c, void* data, DWORD size, DWORD flags, HRESULT hr);
// Step 4c part 3 (host::answers()): GetData from the host alone, without asking
// the game's DXVK (whether a query is done is only timing, so there's nothing
// to compare). True with the host's result in `hr` and its output in `data`;
// false if there's no answer, and the game asks its own DXVK (onGetData).
bool hostGetData(WrapperCore& c, void* data, DWORD size, DWORD flags, HRESULT* hr);

}  // namespace proxy::cap
