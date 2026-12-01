// Locks answered on the game side without a lasting copy (textures,
// surfaces, buffers outside the dynamic default pool): see staging.h.

#include "staging.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <tuple>
#include <vector>

#include "proxy.h"

namespace proxy::staging {
namespace {

constexpr DWORD kReplayableFlags = D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE | D3DLOCK_NO_DIRTY_UPDATE | D3DLOCK_NOSYSLOCK;
// The marker: an 8-byte pattern laid over the whole buffer, so a byte's
// expected value depends on its offset. Data that repeats one byte (a solid
// colour, zeros) can't look unwritten; it would have to repeat these 8 at the
// same phase.
constexpr uint8_t kPattern[8] = {0xD1, 0x7A, 0x3C, 0xE5, 0x92, 0x4F, 0xB8, 0x06};
constexpr uint32_t kMinRun = 32;  // marker bytes in a row shorter than this count only if they fill the row

// The 8 bytes of marker that start at an offset with this phase (offset % 8).
uint64_t markerWord(size_t phase)
{
    uint8_t b[8];
    for (size_t i = 0; i < 8; ++i) b[i] = kPattern[(phase + i) % 8];
    uint64_t w;
    std::memcpy(&w, b, 8);
    return w;
}

void fillMarker(uint8_t* p, size_t n)
{
    for (size_t i = 0; i < n && i < 8; ++i) p[i] = kPattern[i];
    for (size_t i = 8; i < n; i *= 2) std::memcpy(p + i, p, std::min(i, n - i));  // doubling copies keep the phase
}

struct OpenRect {
    std::unique_ptr<uint8_t[]> data;
    uint32_t pitch = 0;      // the game's row pitch
    uint32_t leftBytes = 0;  // where the rect's first row starts in data
    uint32_t rows = 0, rowBytes = 0;
    RECT rect{};
    bool hasRect = false;
    DWORD flags = 0;
    D3DFORMAT format = D3DFMT_UNKNOWN;
    uint32_t width = 0, height = 0;  // the level's
};
using Key = std::tuple<const WrapperCore*, UINT, UINT>;
struct OpenBuffer {
    std::unique_ptr<uint8_t[]> data;
    UINT offset = 0, size = 0;
    DWORD flags = 0;
};
// Leaf lock: nothing else is taken while it's held (onDestroyTransient runs
// under the wrapper map's lock; the unlocks take their entry out first, then
// work under the loopback lock alone).
SRWLOCK g_lock = SRWLOCK_INIT;
std::map<Key, OpenRect> g_open;
std::map<const WrapperCore*, std::vector<OpenBuffer>> g_openBuffers;  // innermost lock last

struct Counters {
    unsigned long long locks = 0, lockedBytes = 0, partial = 0, unwrittenBytes = 0, pieces = 0;
    unsigned logged = 0;  // partial locks logged
    Counters since(const Counters& r) const
    {
        return {locks - r.locks,
                lockedBytes - r.lockedBytes,
                partial - r.partial,
                unwrittenBytes - r.unwrittenBytes,
                pieces - r.pieces,
                0};
    }
};
Counters g_tex, g_texReported, g_buf, g_bufReported;  // under g_lock
std::set<std::pair<DWORD, uint32_t>> g_pitchChecked;  // verify mode: (format, width) whose pitch was compared

int g_enabled = -1;  // -1: not read yet

bool enabled()
{
    if (g_enabled >= 0) return g_enabled != 0;
    wchar_t v[16] = L"";
    if (!GetEnvironmentVariableW(L"D3D9PROXY_STAGE_LOCKS", v, _countof(v)))
        GetPrivateProfileStringW(L"Proxy", L"StageLocks", L"1", v, _countof(v),
                                 (moduleDir() + L"D3D9Proxy.ini").c_str());
    g_enabled = lb::g_enabled && _wtoi(v) != 0 ? 1 : 0;
    if (lb::g_enabled)
        log("lock staging: %s",
            g_enabled ? "on: texture, surface and static buffer locks are answered on the game side (StageLocks=0 "
                        "turns it off)"
                      : "off (StageLocks=0): texture, surface and static buffer locks go to the game's DXVK");
    return g_enabled != 0;
}

// Counts a lock the game left partly unwritten; true if it should be logged (the first 10 of each kind).
bool notePartial(Counters& c, unsigned long long unwritten, unsigned pieces, bool* last)
{
    if (!unwritten) return false;
    ++c.partial;
    c.unwrittenBytes += unwritten;
    c.pieces += pieces;
    if (c.logged >= 10) return false;
    *last = ++c.logged == 10;
    return true;
}

// The description of what's locked (a level of a texture or cube texture, or a surface), if it can be staged.
bool lockable(const WrapperCore& c, UINT face, UINT level, D3DSURFACE_DESC* out)
{
    if (!c.descKnown || c.handle == lb::kNoHandle) return false;
    D3DSURFACE_DESC d = c.desc.surface;
    switch (c.kind) {
    case Kind::Texture:
        if (face != 0 || level >= c.levelSlots) return false;
        break;
    case Kind::CubeTexture:
        if (face > 5 || level >= c.levelSlots / 6) return false;
        break;
    case Kind::Surface:
        if (face != 0 || level != 0) return false;
        break;
    default: return false;
    }
    d.Width = std::max(1u, d.Width >> level);
    d.Height = std::max(1u, d.Height >> level);
    if (d.Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) return false;  // the GPU draws these
    if (d.Pool == D3DPOOL_DEFAULT && !(d.Usage & D3DUSAGE_DYNAMIC)) return false;  // not lockable
    if (!lb::formatLayout(d.Format).bytesPerBlock) return false;
    *out = d;
    return true;
}

lb::UploadTarget targetOf(Kind k)
{
    return k == Kind::Texture ? lb::UploadTarget::Texture
           : k == Kind::CubeTexture ? lb::UploadTarget::CubeTexture
                                    : lb::UploadTarget::Surface;
}

// The real object's LockRect/UnlockRect (the game's DXVK; loopback lock held).
HRESULT realLock(const WrapperCore& c, UINT face, UINT level, D3DLOCKED_RECT* lr, const RECT* rect, DWORD flags)
{
    switch (c.kind) {
    case Kind::Texture: return static_cast<IDirect3DTexture9*>(c.real)->LockRect(level, lr, rect, flags);
    case Kind::CubeTexture:
        return static_cast<IDirect3DCubeTexture9*>(c.real)->LockRect(static_cast<D3DCUBEMAP_FACES>(face), level, lr,
                                                                     rect, flags);
    default: return static_cast<IDirect3DSurface9*>(c.real)->LockRect(lr, rect, flags);
    }
}
void realUnlock(const WrapperCore& c, UINT face, UINT level)
{
    switch (c.kind) {
    case Kind::Texture: static_cast<IDirect3DTexture9*>(c.real)->UnlockRect(level); break;
    case Kind::CubeTexture:
        static_cast<IDirect3DCubeTexture9*>(c.real)->UnlockRect(static_cast<D3DCUBEMAP_FACES>(face), level);
        break;
    default: static_cast<IDirect3DSurface9*>(c.real)->UnlockRect(); break;
    }
}

// Calls f(offset, n) for every run of marker the game didn't overwrite in a
// row of n bytes that starts `base` bytes into the buffer: at least kMinRun
// long, or the whole row. Steps 8 bytes at a time through written data; a
// run is found from its first whole marker word and widened byte by byte,
// then shrunk to whole elements of `unit` bytes (a texel block, an index, a
// vertex buffer's 4-byte unit; `align` is where the row starts in that grid).
// The game writes whole elements, so an element only partly like the marker
// was written, and it's sent whole: a written byte that happens to match the
// marker at a run's edge isn't lost.
template <class F>
void forEachUnwritten(const uint8_t* row, size_t base, uint32_t n, uint32_t unit, uint32_t align, F&& f)
{
    static const uint64_t words[8] = {markerWord(0), markerWord(1), markerWord(2), markerWord(3),
                                      markerWord(4), markerWord(5), markerWord(6), markerWord(7)};
    const auto marker = [&](uint32_t i) { return row[i] == kPattern[(base + i) % 8]; };
    uint32_t i = 0, doneTo = 0;  // doneTo: everything before it is reported or written
    while (i < n) {
        bool match;
        if (i + 8 <= n) {
            uint64_t w;
            std::memcpy(&w, row + i, 8);
            match = w == words[(base + i) % 8];
        } else {
            match = marker(i);
        }
        if (!match) {
            i += i + 8 <= n ? 8 : 1;
            continue;
        }
        uint32_t start = i;
        while (start > doneTo && marker(start - 1)) --start;
        uint32_t end = i + 1;
        while (end + 8 <= n) {
            uint64_t w;
            std::memcpy(&w, row + end, 8);
            if (w != words[(base + end) % 8]) break;
            end += 8;
        }
        while (end < n && marker(end)) ++end;
        i = doneTo = end;
        const uint32_t s = start + (unit - (align + start) % unit) % unit;  // whole elements only
        const uint32_t t = end - (end == n ? 0 : (align + end) % unit);     // (the row's end is an element's)
        if (t > s && (t - s >= kMinRun || (s == 0 && t == n))) f(s, t - s);
    }
}

// The parts of a row the game wrote: the gaps between its unwritten runs.
using Spans = std::vector<std::pair<uint32_t, uint32_t>>;  // [begin, end)
void writtenSpans(const uint8_t* row, size_t base, uint32_t n, uint32_t unit, uint32_t align, Spans& out,
                  unsigned long long& unwritten)
{
    out.clear();
    uint32_t at = 0;
    forEachUnwritten(row, base, n, unit, align, [&](uint32_t s, uint32_t len) {
        if (s > at) out.push_back({at, s});
        at = s + len;
        unwritten += len;
    });
    if (at < n) out.push_back({at, n});
}

}  // namespace

bool lockRect(WrapperCore& c, UINT face, UINT level, D3DLOCKED_RECT* out, const RECT* rect, DWORD flags)
{
    if (!lb::g_enabled || !out || (flags & D3DLOCK_READONLY) || !enabled()) return false;
    D3DSURFACE_DESC d;
    if (!lockable(c, face, level, &d)) return false;
    const lb::FormatLayout f = lb::formatLayout(d.Format);
    RECT r = rect ? *rect : RECT{0, 0, static_cast<LONG>(d.Width), static_cast<LONG>(d.Height)};
    r.right = std::min<LONG>(r.right, static_cast<LONG>(d.Width));
    r.bottom = std::min<LONG>(r.bottom, static_cast<LONG>(d.Height));
    // Anything unusual (empty, outside the level, not on block edges) goes to DXVK, which knows the rules.
    if (r.left < 0 || r.top < 0 || r.right <= r.left || r.bottom <= r.top || r.left % f.blockW || r.top % f.blockH)
        return false;
    OpenRect o;
    o.rows = (static_cast<uint32_t>(r.bottom - r.top) + f.blockH - 1) / f.blockH;
    o.rowBytes = (static_cast<uint32_t>(r.right - r.left) + f.blockW - 1) / f.blockW * f.bytesPerBlock;
    // The level's row pitch as DXVK gives it: whole blocks, 4-byte aligned.
    o.pitch = ((d.Width + f.blockW - 1) / f.blockW * f.bytesPerBlock + 3) & ~3u;
    o.leftBytes = static_cast<uint32_t>(r.left) / f.blockW * f.bytesPerBlock;
    o.rect = r;
    o.hasRect = rect != nullptr;
    o.flags = flags & kReplayableFlags;
    o.format = d.Format;
    o.width = d.Width;
    o.height = d.Height;
    const size_t bytes = static_cast<size_t>(o.rows) * o.pitch;
    o.data.reset(new (std::nothrow) uint8_t[bytes]);
    if (!o.data) return false;  // out of memory: DXVK answers it
    fillMarker(o.data.get(), bytes);

    // Verify mode: once per format and width, DXVK's pitch against ours (a
    // note: the game is meant to use whatever pitch it's given).
    if (lb::g_verifyShadow) {
        AcquireSRWLockExclusive(&g_lock);
        const bool check = g_pitchChecked.insert({static_cast<DWORD>(d.Format), d.Width}).second;
        ReleaseSRWLockExclusive(&g_lock);
        if (check) {
            lb::SyncScope sync;
            D3DLOCKED_RECT real{};
            if (SUCCEEDED(realLock(c, face, level, &real, nullptr, D3DLOCK_READONLY))) {
                realUnlock(c, face, level);
                if (static_cast<uint32_t>(real.Pitch) != o.pitch)
                    log("lock staging: note: format %d, width %u: pitch %u here, %d from DXVK", d.Format, d.Width,
                        o.pitch, real.Pitch);
            }
        }
    }

    out->Pitch = static_cast<INT>(o.pitch);
    out->pBits = o.data.get() + o.leftBytes;
    AcquireSRWLockExclusive(&g_lock);
    auto [it, fresh] = g_open.try_emplace({&c, face, level}, std::move(o));
    if (fresh) {
        ++g_tex.locks;
        g_tex.lockedBytes += static_cast<unsigned long long>(it->second.rows) * it->second.rowBytes;
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (!fresh) return false;  // already locked: let DXVK say so
    return true;
}

bool unlockRect(WrapperCore& c, UINT face, UINT level)
{
    if (!lb::g_enabled) return false;
    OpenRect o;
    AcquireSRWLockExclusive(&g_lock);
    auto it = g_open.find({&c, face, level});
    const bool mine = it != g_open.end();
    if (mine) {
        o = std::move(it->second);
        g_open.erase(it);
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (!mine) return false;

    // Only what the game wrote is sent: what it left unwritten (found by the
    // marker) keeps its old contents on both sides, as a lock without
    // DISCARD should. Rows with the same written parts go as one rect, so a
    // fully written lock is one upload as it always was.
    const lb::FormatLayout f = lb::formatLayout(o.format);
    uint8_t* first = o.data.get() + o.leftBytes;
    unsigned long long unwritten = 0;
    unsigned pieces = 0;
    // Rows [y0, y1), bytes [b0, b1) of each.
    const auto send = [&](uint32_t y0, uint32_t y1, uint32_t b0, uint32_t b1) {
        const bool whole = y0 == 0 && y1 == o.rows && b0 == 0 && b1 == o.rowBytes;
        RECT r = o.rect;
        if (!whole) {
            r.left = o.rect.left + static_cast<LONG>(b0 / f.bytesPerBlock * f.blockW);
            r.right = std::min<LONG>(o.rect.left + static_cast<LONG>(b1 / f.bytesPerBlock * f.blockW), o.rect.right);
            r.top = o.rect.top + static_cast<LONG>(y0 * f.blockH);
            r.bottom = std::min<LONG>(o.rect.top + static_cast<LONG>(y1 * f.blockH), o.rect.bottom);
        }
        const uint32_t rows = y1 - y0, rowBytes = b1 - b0, bytes = rows * rowBytes;
        lb::Encoder e(lb::Op::UploadRect, c.handle, 11 * 4 + lb::blobBytes(bytes));
        e.put(targetOf(c.kind));
        e.put(face);
        e.put(level);
        e.put(static_cast<uint32_t>(whole ? o.hasRect : true));
        e.put(r.left);
        e.put(r.top);
        e.put(r.right);
        e.put(r.bottom);
        e.put(o.flags);
        e.put(rows);
        e.put(rowBytes);
        uint8_t* dst = e.reserve(bytes);
        for (uint32_t y = 0; y < rows; ++y)
            std::memcpy(dst + static_cast<size_t>(y) * rowBytes, first + static_cast<size_t>(y0 + y) * o.pitch + b0,
                        rowBytes);
        ++pieces;
    };
    lb::lock();
    if (o.flags & D3DLOCK_DISCARD) {  // nothing old to keep
        send(0, o.rows, 0, o.rowBytes);
    } else {
        Spans spans, group;
        uint32_t groupStart = 0;
        const auto flushGroup = [&](uint32_t end) {
            for (const auto& [b0, b1] : group) send(groupStart, end, b0, b1);
        };
        for (uint32_t y = 0; y < o.rows; ++y) {
            writtenSpans(first + static_cast<size_t>(y) * o.pitch, o.leftBytes + static_cast<size_t>(y) * o.pitch,
                         o.rowBytes, f.bytesPerBlock, 0, spans, unwritten);
            if (y == 0 || spans != group) {
                if (y) flushGroup(y);
                group.swap(spans);
                groupStart = y;
            }
        }
        flushGroup(o.rows);
    }
    lb::unlock();

    AcquireSRWLockExclusive(&g_lock);
    bool last = false;
    const bool logIt = notePartial(g_tex, unwritten, pieces, &last);
    ReleaseSRWLockExclusive(&g_lock);
    if (logIt)
        log("lock staging: the game left %llu of %llu locked bytes unwritten (%s, format %d, level %u of %ux%u, "
            "rect %ld,%ld-%ld,%ld%s, flags 0x%lX); sent the written parts only (%u piece%s)%s",
            unwritten, static_cast<unsigned long long>(o.rows) * o.rowBytes, kindName(c.kind), o.format, level,
            o.width, o.height, o.rect.left, o.rect.top, o.rect.right, o.rect.bottom, o.hasRect ? "" : " (whole level)",
            o.flags, pieces, pieces == 1 ? "" : "s", last ? " (no more of these are logged)" : "");
    return true;
}

// ---- buffers ---------------------------------------------------------------------------

bool lockStatic(WrapperCore& c, UINT offset, UINT size, void** data, DWORD flags)
{
    if (!enabled()) return false;
    const UINT total = c.kind == Kind::VertexBuffer ? c.desc.vertexBuffer.Size : c.desc.indexBuffer.Size;
    const UINT n = size ? size : total - offset;
    if (!n || n > total - offset) return false;  // out of range: let DXVK answer it
    OpenBuffer o;
    o.data.reset(new (std::nothrow) uint8_t[n]);
    if (!o.data) return false;
    fillMarker(o.data.get(), n);
    o.offset = offset;
    o.size = n;
    o.flags = flags & kReplayableFlags;
    *data = o.data.get();
    AcquireSRWLockExclusive(&g_lock);
    g_openBuffers[&c].push_back(std::move(o));
    ++g_buf.locks;
    g_buf.lockedBytes += n;
    ReleaseSRWLockExclusive(&g_lock);
    return true;
}

bool unlockStatic(WrapperCore& c)
{
    if (!lb::g_enabled) return false;
    OpenBuffer o;
    AcquireSRWLockExclusive(&g_lock);
    auto it = g_openBuffers.find(&c);
    const bool mine = it != g_openBuffers.end() && !it->second.empty();
    if (mine) {
        o = std::move(it->second.back());
        it->second.pop_back();
        if (it->second.empty()) g_openBuffers.erase(it);
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (!mine) return false;

    const bool vb = c.kind == Kind::VertexBuffer;
    // As for textures: only the written parts are sent. Elements are indices,
    // or 4 bytes in a vertex buffer (every vertex declaration type is a
    // multiple of 4).
    const uint32_t unit = !vb && c.desc.indexBuffer.Format == D3DFMT_INDEX16 ? 2 : 4;
    unsigned long long unwritten = 0;
    unsigned pieces = 0;
    Spans spans;
    if (o.flags & D3DLOCK_DISCARD) spans.push_back({0, o.size});
    else writtenSpans(o.data.get(), 0, o.size, unit, o.offset % unit, spans, unwritten);
    lb::lock();
    for (const auto& [b0, b1] : spans) {
        lb::Encoder e(lb::Op::UploadBuffer, c.handle, 12 + lb::blobBytes(b1 - b0));
        e.put(vb ? lb::UploadTarget::VertexBuffer : lb::UploadTarget::IndexBuffer);
        e.put(o.offset + b0);
        e.put(o.flags);
        e.blob(o.data.get() + b0, b1 - b0);
        ++pieces;
    }
    lb::unlock();

    AcquireSRWLockExclusive(&g_lock);
    bool last = false;
    const bool logIt = notePartial(g_buf, unwritten, pieces, &last);
    ReleaseSRWLockExclusive(&g_lock);
    if (logIt) {
        const D3DPOOL pool = vb ? c.desc.vertexBuffer.Pool : c.desc.indexBuffer.Pool;
        const DWORD usage = vb ? c.desc.vertexBuffer.Usage : c.desc.indexBuffer.Usage;
        const UINT total = vb ? c.desc.vertexBuffer.Size : c.desc.indexBuffer.Size;
        log("lock staging: the game left %llu of %u locked bytes unwritten (%s of %u bytes, pool %d, usage 0x%lX, "
            "bytes %u-%u, flags 0x%lX); sent the written parts only (%u piece%s)%s",
            unwritten, o.size, kindName(c.kind), total, pool, usage, o.offset, o.offset + o.size, o.flags, pieces,
            pieces == 1 ? "" : "s", last ? " (no more of these are logged)" : "");
    }
    return true;
}

void onDestroyTransient(const WrapperCore* c)
{
    if (!lb::g_enabled) return;
    AcquireSRWLockExclusive(&g_lock);
    for (auto it = g_open.lower_bound({c, 0, 0}); it != g_open.end() && std::get<0>(it->first) == c;)
        it = g_open.erase(it);
    g_openBuffers.erase(c);
    ReleaseSRWLockExclusive(&g_lock);
}

std::string transientStats(double frames)
{
    if (!lb::g_enabled) return {};
    AcquireSRWLockExclusive(&g_lock);
    const Counters tt = g_tex, td = g_tex.since(g_texReported), bt = g_buf, bd = g_buf.since(g_bufReported);
    g_texReported = g_tex;
    g_bufReported = g_buf;
    const size_t open = g_open.size() + g_openBuffers.size();
    ReleaseSRWLockExclusive(&g_lock);
    if (!tt.locks && !bt.locks) return {};
    if (frames <= 0) frames = 1;
    char line[640];
    snprintf(line, sizeof line,
             "lock staging: %.1f texture and %.1f static buffer locks/frame answered on the game side (%.0f KB and "
             "%.0f KB/frame locked), %zu open; partly unwritten: %llu texture and %llu buffer locks this interval "
             "(%.0f KB left as it was, the rest sent in %llu pieces), %llu and %llu in total (%.1f MB); %llu "
             "texture and %llu static buffer locks in all",
             td.locks / frames, bd.locks / frames, td.lockedBytes / frames / 1024.0, bd.lockedBytes / frames / 1024.0,
             open, td.partial, bd.partial, (td.unwrittenBytes + bd.unwrittenBytes) / 1024.0, td.pieces + bd.pieces,
             tt.partial, bt.partial, (tt.unwrittenBytes + bt.unwrittenBytes) / 1048576.0, tt.locks, bt.locks);
    return line;
}

}  // namespace proxy::staging
