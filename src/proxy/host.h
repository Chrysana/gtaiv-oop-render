// The render host (milestone 3): RenderHost.exe, 64-bit, started by the
// proxy, replays the game's command stream through x64 DXVK.
//
// First step, the live mirror (D3D9Proxy.ini [Proxy] Host=mirror, loopback
// mode only): the stream a capture would write to a file (capture.h) goes
// into a shared-memory ring (ring.h) instead, and the host replays it as the
// game plays. The game still renders through its own DXVK, so nothing the
// game sees changes: this tests the ring, the host and live decoding.
//
//   Host=mirror            on (environment: D3D9PROXY_HOST)
//   HostPath=<exe>         default renderhost\RenderHost.exe next to the proxy
//                          (D3D9PROXY_HOST_PATH)
//   HostArgs=<args>        added to the host's command line, e.g. --show or
//                          --dump 600 menu.bmp (D3D9PROXY_HOST_ARGS)
//   HostRingMB=<n>         the ring's size, default 64
//
// If the host exits, or reads nothing for 10 s while the ring is full, the
// proxy stops streaming (logged) and the game carries on.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace proxy::host {

bool configure();  // from cap::configure(): true if Host=mirror
// At the first device: makes the ring and starts the host. False on failure (logged).
bool start();
// Appends bytes to the ring, waiting for space if it's full. False once the
// host is gone (then the stream has stopped).
bool write(const uint8_t* data, size_t bytes);
void close();  // no more data: the host finishes and exits
std::string stats();  // one line for the periodic report, empty if not streaming

}  // namespace proxy::host
