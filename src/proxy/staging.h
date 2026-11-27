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

}  // namespace proxy::staging
