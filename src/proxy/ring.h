// The shared-memory ring between the proxy (32-bit, in the game) and
// RenderHost.exe (64-bit): a byte pipe with one writer and one reader. The
// proxy writes the stream that a capture file would hold (capture.h); the
// host reads it in order and replays it. Records may span the end of the
// ring and any number of writes: the reader collects bytes and parses
// records from its own copy.
//
// The replies (protocol.h, Reply) come back the same way on a second, smaller
// ring, with the host as the writer and the proxy as the reader.
//
// Named objects (Local\ namespace, <id> = the game's process id), all made by
// the proxy:
//   gtaiv-oopr-<id>-ring           the stream's mapping: a Header, then `capacity` data bytes
//   gtaiv-oopr-<id>-data           auto-reset event: the writer wrote something
//   gtaiv-oopr-<id>-space          auto-reset event: the reader freed some space
//   gtaiv-oopr-<id>-reply          the replies' mapping
//   gtaiv-oopr-<id>-reply-data     the same two events for the replies
//   gtaiv-oopr-<id>-reply-space
//
// The layout is the same on x86 and x64 (fixed-width fields, 64-bit atomics
// that are lock-free on both).
#pragma once

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>

namespace proxy::ring {

constexpr uint32_t kVersion = 3;  // 2: the reply ring; 3: the writer's build (streamVersion, opHash)
constexpr uint64_t kReplyCapacity = 1 << 20;

// RenderHost's exit codes: its replay error count (0-255; 255 also when it
// can't start), a crash's exception code, or one of these:
constexpr uint32_t kHostExitDeviceLost = 260;  // its GPU device was lost (most likely a driver reset)
constexpr uint32_t kHostExitGameGone = 261;    // the game was gone and the host stuck (milestone 5c)
// The game's exit code when the proxy ends it because the render host stopped
// mid-game with no DXVK in the game (milestone 5b, host.h).
constexpr uint32_t kGameExitHostLost = 0x5B;

enum class Reader : uint32_t {
    Starting = 0,  // the host hasn't opened the ring yet
    Ready = 1,     // the host is reading (its D3D9 loaded and its IDirect3D9 made)
    Gone = 2,      // the host stopped reading (an error, or it's done)
};

#pragma warning(push)
#pragma warning(disable : 4324)  // padded: on purpose, so each side's counter has its own cache line
struct Header {
    char magic[8];  // "D3D9RNG"
    uint32_t version;
    uint32_t headerBytes;
    uint64_t capacity;  // data bytes after the header
    // The writer's build: its capture version and op table (protocol.h). The
    // host checks them before it says Ready, so a host from another build is
    // refused at the start, while the game can still load its own D3D9.
    uint32_t streamVersion;
    uint32_t opHash;
    alignas(64) std::atomic<uint64_t> written;  // writer: bytes written so far
    alignas(64) std::atomic<uint64_t> read;     // reader: bytes consumed so far
    alignas(64) std::atomic<uint32_t> writerClosed;  // 1: nothing more will be written
    std::atomic<uint32_t> reader;                    // a Reader value
};
#pragma warning(pop)
static_assert(std::atomic<uint64_t>::is_always_lock_free, "the ring needs lock-free 64-bit atomics");
static_assert(sizeof(Header) == 256, "the ring header must have the same layout on x86 and x64");

inline uint8_t* data(Header* h) { return reinterpret_cast<uint8_t*>(h) + h->headerBytes; }

// A new ring's header, in a fresh mapping of sizeof(Header) + capacity bytes.
inline Header* init(void* view, uint64_t capacity, uint32_t streamVersion, uint32_t opHash)
{
    auto* h = new (view) Header{};
    std::memcpy(h->magic, "D3D9RNG", 8);
    h->version = kVersion;
    h->headerBytes = sizeof(Header);
    h->capacity = capacity;
    h->streamVersion = streamVersion;
    h->opHash = opHash;
    return h;
}
inline bool valid(const Header* h) { return std::memcmp(h->magic, "D3D9RNG", 8) == 0 && h->version == kVersion; }

// The writer's side: how much fits now, and appending up to that much.
inline uint64_t room(const Header* h)
{
    return h->capacity - (h->written.load(std::memory_order_relaxed) - h->read.load(std::memory_order_acquire));
}
inline void put(Header* h, const uint8_t* p, size_t n)  // n <= room(h)
{
    const uint64_t cap = h->capacity, w = h->written.load(std::memory_order_relaxed);
    const size_t at = static_cast<size_t>(w % cap), first = std::min<size_t>(n, static_cast<size_t>(cap) - at);
    std::memcpy(data(h) + at, p, first);
    if (n > first) std::memcpy(data(h), p + first, n - first);
    h->written.store(w + n, std::memory_order_release);
}

// The reader's side: how much is waiting, and taking n bytes of it.
inline uint64_t available(const Header* h)
{
    return h->written.load(std::memory_order_acquire) - h->read.load(std::memory_order_relaxed);
}
inline void take(Header* h, uint8_t* out, size_t n)  // n <= available(h)
{
    const uint64_t cap = h->capacity, r = h->read.load(std::memory_order_relaxed);
    const size_t at = static_cast<size_t>(r % cap), first = std::min<size_t>(n, static_cast<size_t>(cap) - at);
    std::memcpy(out, data(h) + at, first);
    if (n > first) std::memcpy(out + first, data(h), n - first);
    h->read.store(r + n, std::memory_order_release);
}

inline std::wstring name(uint32_t id, const wchar_t* what)
{
    wchar_t buf[64];
    swprintf_s(buf, L"Local\\gtaiv-oopr-%u-%s", id, what);
    return buf;
}

}  // namespace proxy::ring
