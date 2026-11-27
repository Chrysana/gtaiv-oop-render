// The shared-memory ring between the proxy (32-bit, in the game) and
// RenderHost.exe (64-bit): a byte pipe with one writer and one reader. The
// proxy writes the stream that a capture file would hold (capture.h); the
// host reads it in order and replays it. Records may span the end of the
// ring and any number of writes: the reader collects bytes and parses
// records from its own copy.
//
// Named objects (Local\ namespace, <id> = the game's process id):
//   gtaiv-oopr-<id>-ring    the mapping: a Header, then `capacity` data bytes
//   gtaiv-oopr-<id>-data    auto-reset event: the writer wrote something
//   gtaiv-oopr-<id>-space   auto-reset event: the reader freed some space
//
// The layout is the same on x86 and x64 (fixed-width fields, 64-bit atomics
// that are lock-free on both).
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>

namespace proxy::ring {

constexpr uint32_t kVersion = 1;

enum class Reader : uint32_t {
    Starting = 0,  // the host hasn't opened the ring yet
    Ready = 1,     // the host is reading
    Gone = 2,      // the host stopped reading (an error, or it's done)
};

#pragma warning(push)
#pragma warning(disable : 4324)  // padded: on purpose, so each side's counter has its own cache line
struct Header {
    char magic[8];  // "D3D9RNG"
    uint32_t version;
    uint32_t headerBytes;
    uint64_t capacity;  // data bytes after the header
    alignas(64) std::atomic<uint64_t> written;  // writer: bytes written so far
    alignas(64) std::atomic<uint64_t> read;     // reader: bytes consumed so far
    alignas(64) std::atomic<uint32_t> writerClosed;  // 1: nothing more will be written
    std::atomic<uint32_t> reader;                    // a Reader value
};
#pragma warning(pop)
static_assert(std::atomic<uint64_t>::is_always_lock_free, "the ring needs lock-free 64-bit atomics");
static_assert(sizeof(Header) == 256, "the ring header must have the same layout on x86 and x64");

inline uint8_t* data(Header* h) { return reinterpret_cast<uint8_t*>(h) + h->headerBytes; }

inline std::wstring name(uint32_t id, const wchar_t* what)
{
    wchar_t buf[64];
    swprintf_s(buf, L"Local\\gtaiv-oopr-%u-%s", id, what);
    return buf;
}

}  // namespace proxy::ring
