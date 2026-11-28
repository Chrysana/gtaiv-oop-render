// The replayer's core: executes the records of the proxy's stream (protocol.h,
// capture.h) on a D3D9 device in this process. Shared by replay.exe (a
// capture file) and RenderHost.exe (the live stream from the game, through a
// shared-memory ring). Errors and notes go to stdout.
#pragma once

#include <windows.h>
#include <d3d9.h>

#include <cstdint>
#include <string>

#include "protocol.h"

namespace replay {

struct Errors {
    unsigned long long resultMismatch = 0, stale = 0, bindMismatch = 0, deferredFailed = 0, uploadFailed = 0,
                       missed = 0, malformed = 0, deviceLost = 0;
    unsigned long long total() const
    {
        return resultMismatch + stale + bindMismatch + deferredFailed + uploadFailed + malformed;
    }
};
extern Errors g_err;

// Checks a stream's header (the first bytes of a capture). On failure, prints why.
bool checkHeader(const proxy::lb::CaptureHeader& h);

// Devices are created on `window`, shown unless `hidden`. With
// `gameWindow` (the render host's --present), they go on the window the
// stream records instead (the game's), windowed, and `window` is only their
// focus window; a stream without one (an older capture) falls back to `window`.
void setup(IDirect3D9* d3d, HWND window, bool hidden, bool gameWindow = false);

// One record: `p` points at its header, and its `total` bytes are all there.
void execute(const uint8_t* p, uint32_t total);

// What the last record executed did, for the render host's reply (protocol.h).
struct Outcome {
    bool ran = true;   // false: a stale handle or a malformed record kept it from running
    HRESULT hr = D3D_OK;
    uint32_t dataBytes = 0;  // output (query GetData), at most kMaxReplyData
    uint8_t data[proxy::lb::kMaxReplyData] = {};
};
const Outcome& lastOutcome();

// The render host: a device that asked for fullscreen at some refresh rate
// presents at most at that rate (the replay is windowed, so the monitor's
// own rate would apply otherwise). Off by default (replay.exe runs flat out).
void limitRate(bool on);
double rateWaitSeconds();  // time spent keeping to those rates, so far
// The record at p asks for a reply.
inline bool wantsReply(const uint8_t* p)
{
    uint16_t flags;
    std::memcpy(&flags, p + 2, 2);
    return (flags & proxy::lb::kFlagReply) != 0;
}

// The record at p: its op and size, if its header is complete (avail >= 12).
// Returns false if the size is malformed (smaller than a header).
bool peek(const uint8_t* p, proxy::lb::Op* op, uint32_t* total);

bool isPresent(proxy::lb::Op op);
IDirect3DDevice9* currentDevice();
bool dumpBackBuffer(IDirect3DDevice9* dev, const std::wstring& path);  // 24-bit BMP
void countRecord(proxy::lb::Op op);                                       // for the busiest-records line

// Releases everything still bound (devices last) and prints the summary:
// deferred failures, errors and the busiest records. Returns the error count.
unsigned long long finish(unsigned long long records, unsigned long long frames, double seconds, double megabytes);

}  // namespace replay
