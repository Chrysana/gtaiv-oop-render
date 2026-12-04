// Loopback serialization (milestone 2): D3D9 calls go through a command
// buffer and are decoded and executed in the same process. This tests the
// protocol, meaning handles instead of pointers, copied data and
// deferred/sync classification, before a second process is involved.
//
// Enabled with D3D9Proxy.ini [Proxy] Mode=loopback (or the environment
// variable D3D9PROXY_MODE=loopback). It's decided once, before the first
// device is created.
//
//   deferred  (Set*, Draw*, Clear, ...; see generated/loopback_tiers.txt)
//             encoded into the buffer; the caller gets D3D_OK right away.
//             A deferred call that fails when executed is logged.
//   sync      everything else: flush the buffer, then call the real object
//             directly. Counted per method, because in the out-of-process
//             version every one of them is a round trip.
//
//   Lock/Unlock  of buffers, textures and lockable surfaces: answered on the
//             game side (staging.h); Unlock is an UploadBuffer or UploadRect
//             command.
//   AddRef/Release  answered from the game-side count; the real calls are
//             commands too (Ref_AddRef/Ref_Release, wrappers.cpp). A wrapper
//             is destroyed when the game-side count reaches zero, and its
//             handle is freed by a FreeHandle command after the Release, so
//             the commands queued before it still find the object.
//
// The command layout and op table are in protocol.h.
//
// One lock (recursive) orders everything: encoding, flushing, and sync calls.
// Lock order: this lock before the wrapper map's lock, never the reverse.
#pragma once

#include <windows.h>
#include <d3d9.h>

#include <cstdint>
#include <cstring>
#include <string>

#include "protocol.h"

namespace proxy {
struct WrapperCore;
}

namespace proxy::lb {

extern bool g_enabled;  // set once by init(), before any device exists
// Shadow state (2b) verify mode: every Get* the shadow could answer is also
// asked of the device and compared. D3D9Proxy.ini [Proxy] ShadowVerify=1, or
// D3D9PROXY_VERIFY=1. The device's answer is the one returned.
extern bool g_verifyShadow;
// Step 4c part 4b: the game's DXVK is loaded (the default). GameDxvk=0 (or
// D3D9PROXY_GAME_DXVK=0) leaves it out: nothing in the game renders or
// answers but the proxy and the render host. The command buffer still goes
// to the host at every flush, but nothing decodes it here; every answer is
// the game side's or the host's, and a call that would need a real object
// gets DXVK's answer for the cases that reach it (logged once by name,
// "no DXVK:"). Only with Mode=loopback, Host=present, GameDraws=0, the
// host's answers, deferred creates and staged locks, and without
// ShadowVerify (which needs DXVK to check against); otherwise the game's
// DXVK is loaded and the reason logged. Decided by init(), which exports.cpp
// calls before it would load DXVK. Milestone 5a: init() starts the render
// host there and then, and if it isn't ready (host.h, HostStartSeconds) the
// game's DXVK is loaded after all and the proxy runs pass-through: the
// normal game, without the host. Milestone 5b: if the host stops later, the
// game ends with a message (host.h).
extern bool g_gameDxvk;
void init();            // reads the mode; logs it

// Step 3b (Host=present with GameDraws=0, host.h): the decoder skips draws
// and clears, so the game's DXVK no longer renders; everything else (state,
// uploads, Present to its hidden window) still runs, so every answer the
// game gets stays the same. The render host draws. Query GetData gets the
// host's answer (capture.cpp). Turned off for good, and logged, if the host
// goes away or the game reads a render target back.
extern bool g_skipDraws;
extern bool g_drawsBack;  // stopSkippingDraws() ran: it stays off
void stopSkippingDraws(const char* why);

// Handle table: handle -> real object. Handle 0 means null.
uint32_t allocHandle(void* real);
void freeHandle(uint32_t handle);

// The handle of a wrapped object (0 for null, kNoHandle for anything else).
uint32_t handleOfCore(const void* object);
template <class T>
uint32_t handleOf(T* p)
{
    return p ? handleOfCore(p) : 0;
}

UINT vertexCount(D3DPRIMITIVETYPE type, UINT primitives);

void lock();
void unlock();
// Deferred creates (step 4c): the wrapper waiting for handle h's real object,
// which the decoder binds when it runs the create. forgetPending: the wrapper
// went first.
void setPending(uint32_t h, WrapperCore* c);
void forgetPending(uint32_t h);
void flushLocked();  // execute everything queued; caller holds the lock

// Encodes one deferred command. Holds the lock from construction to destruction.
class Encoder {
public:
    Encoder(Op op, uint32_t handle, uint32_t argBytes);
    ~Encoder();
    Encoder(const Encoder&) = delete;
    Encoder& operator=(const Encoder&) = delete;

    template <class T>
    void put(T v)
    {
        static_assert(sizeof(T) == 4, "loopback scalars must be 32-bit");
        std::memcpy(p_, &v, 4);
        p_ += 4;
    }
    void blob(const void* data, uint32_t n)
    {
        put(n);
        if (n == kNull) return;
        std::memcpy(p_, data, n);
        const uint32_t padded = (n + 3) & ~3u;
        std::memset(p_ + n, 0, padded - n);
        p_ += padded;
    }
    // A blob the caller fills in: writes the count, returns where the bytes go.
    uint8_t* reserve(uint32_t n)
    {
        put(n);
        uint8_t* data = p_;
        const uint32_t padded = (n + 3) & ~3u;
        std::memset(p_ + n, 0, padded - n);
        p_ += padded;
        return data;
    }

private:
    uint8_t* p_;
    uint8_t* end_;
};

// A sync call: flushes, then holds the lock for the duration of the direct
// call so nothing else is encoded or executed in between. No-op in
// pass-through mode.
class SyncScope {
public:
    SyncScope();
    ~SyncScope();
    SyncScope(const SyncScope&) = delete;
    SyncScope& operator=(const SyncScope&) = delete;
    bool active() const { return active_; }

private:
    bool active_;
};

// One line for the periodic report (counters since the last call).
std::string stats(double frames);
std::string shadowStats(double frames);  // shadow.cpp

}  // namespace proxy::lb
