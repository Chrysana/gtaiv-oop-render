// Buffer locks answered on the game side (milestone 3, step 2; loopback mode).
//
// Dynamic vertex and index buffers in the default pool take ~98% of GTA IV's
// buffer uploads (~440 Lock/Unlock pairs a frame, on 7 buffers of 2.2 MB in
// all), and every Lock was a round trip. Now the game writes into a copy of
// the buffer in normal memory: Lock returns a pointer into the copy, with no
// flush, and Unlock encodes an UploadBuffer command with the bytes of the
// locked range. Whoever executes the stream (the loopback decoder now, the
// render host later) locks the real buffer with the same flags and copies
// them in, in order with the draws around it.
//
// Every write goes through a lock, so the copy holds the buffer's contents,
// as NOOVERWRITE needs. Read-only locks and other buffers take the sync path.
#pragma once

#include <windows.h>
#include <d3d9.h>

#include <string>

namespace proxy {
struct WrapperCore;
}

namespace proxy::staging {

// Lock of a vertex or index buffer wrapper. True if answered here (*data is
// set; the call returns D3D_OK); false to take the normal sync path.
bool lock(WrapperCore& c, UINT offset, UINT size, void** data, DWORD flags);
// Unlock: true if it closed a lock answered here.
bool unlock(WrapperCore& c);
void onDestroy(const WrapperCore* c);  // the wrapper is going away: drops its copy
std::string stats(double frames);     // one line for the periodic report, empty if unused

// ---- locks without a lasting copy (milestone 4, transient_staging.cpp) -----------------
//
// LockRect of a texture level, a cube face's level, or a lockable surface
// (not a render target or depth stencil), and Lock of a vertex or index
// buffer outside the dynamic default pool (lock() hands those on), are
// answered on the game side too, with a buffer of its own for that lock.
// Unlock encodes an UploadRect command with the locked rows (the layout of
// Cap_UploadRect, protocol.h) or an UploadBuffer with the locked range, which
// the loopback decoder and the render host both execute. Unlike the dynamic
// buffers above, nothing is kept after Unlock: resource data is what
// milestone 4 moves out of the game.
//
// So the game never sees what a resource held before. The buffer starts
// filled with a marker pattern; at Unlock, runs of it the game didn't
// overwrite are left out of the upload, which goes as several pieces if it
// must, so those parts keep their old contents on both sides with nothing
// read back. GTA IV locks its streamed buffers whole (rounded up to 4 KB) and
// writes only what it uses: reading the rest back from the game's DXVK, as
// the first version did, stalled streaming (2026-12-01 run). A game that
// reads old contents through a lock would see the marker instead: wrong
// textures or geometry would show it, and StageWatch=1 below catches it.
//
// The memory handed out is page-aligned (VirtualAlloc), as DXVK's is.
//
//   StageLocks=0          off: these locks take the sync path
//                         (D3D9Proxy.ini [Proxy]; environment D3D9PROXY_STAGE_LOCKS)
//   StageWatch=1          a diagnostic: each lock's memory is unreachable until
//                         the game touches it, and for a while after Unlock; a
//                         read before any write, or a touch after Unlock, is
//                         logged with the code address (D3D9PROXY_STAGE_WATCH)

bool locksStaged();  // StageLocks is on (read once; logged the first time)
void readAgain();    // lb::init() fell back to pass-through (5a): locksStaged() is read again (off)
// face: a cube face (0 for the rest); level: 0 for a surface. True if answered here.
bool lockRect(WrapperCore& c, UINT face, UINT level, D3DLOCKED_RECT* out, const RECT* rect, DWORD flags);
bool unlockRect(WrapperCore& c, UINT face, UINT level);
// A vertex or index buffer that isn't dynamic in the default pool (lock() checked the rest).
bool lockStatic(WrapperCore& c, UINT offset, UINT size, void** data, DWORD flags);
bool unlockStatic(WrapperCore& c);
void onDestroyTransient(const WrapperCore* c);
std::string transientStats(double frames);  // empty if unused

}  // namespace proxy::staging
