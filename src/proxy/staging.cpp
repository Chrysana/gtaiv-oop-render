// Buffer locks answered on the game side: see staging.h.

#include "staging.h"

#include <algorithm>
#include <unordered_map>
#include <vector>

#include "proxy.h"

namespace proxy::staging {
namespace {

constexpr DWORD kReplayableFlags = D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE | D3DLOCK_NO_DIRTY_UPDATE | D3DLOCK_NOSYSLOCK;
constexpr UINT kPage = 4096;

struct OpenLock {
    UINT offset, size;
    DWORD flags;
};

// The buffer's contents, in memory that Windows watches for writes: Unlock
// sends only the pages the game wrote, not the whole locked range (GTA IV
// sometimes locks a whole 1.5 MB buffer to write a little of it, hundreds of
// times a frame).
class Copy {
public:
    Copy() = default;
    Copy(const Copy&) = delete;
    Copy& operator=(const Copy&) = delete;
    ~Copy() { release(); }

    // Zeroed memory of this size (a new buffer's contents are undefined anyway).
    bool resize(UINT n)
    {
        if (n == size_) return data_ != nullptr;
        release();
        data_ = static_cast<uint8_t*>(VirtualAlloc(nullptr, n, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH,
                                                   PAGE_READWRITE));
        size_ = data_ ? n : 0;
        return data_ != nullptr;
    }
    uint8_t* data() const { return data_; }
    UINT size() const { return size_; }

    // The written byte ranges within [offset, offset + n), each clipped to
    // it, in order; the pages' written state is reset.
    template <class F>
    bool forEachWritten(UINT offset, UINT n, F&& f)
    {
        const UINT first = offset / kPage * kPage;
        const UINT last = std::min<UINT>((offset + n + kPage - 1) / kPage * kPage, (size_ + kPage - 1) / kPage * kPage);
        ULONG_PTR count = (last - first) / kPage;
        pages_.resize(count);
        DWORD granularity = 0;
        if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, data_ + first, last - first, pages_.data(), &count, &granularity) !=
            0)
            return false;
        UINT runStart = 0, runEnd = 0;
        bool inRun = false;
        for (ULONG_PTR i = 0; i < count; ++i) {
            const UINT page = static_cast<UINT>(static_cast<uint8_t*>(pages_[i]) - data_);
            if (inRun && page == runEnd) {
                runEnd += kPage;
                continue;
            }
            if (inRun) emit(runStart, runEnd, offset, n, f);
            runStart = page;
            runEnd = page + kPage;
            inRun = true;
        }
        if (inRun) emit(runStart, runEnd, offset, n, f);
        return true;
    }

private:
    template <class F>
    static void emit(UINT start, UINT end, UINT offset, UINT n, F& f)
    {
        const UINT a = std::max(start, offset), b = std::min(end, offset + n);
        if (b > a) f(a, b - a);
    }
    void release()
    {
        if (data_) VirtualFree(data_, 0, MEM_RELEASE);
        data_ = nullptr;
        size_ = 0;
    }

    uint8_t* data_ = nullptr;
    UINT size_ = 0;
    std::vector<void*> pages_;
};

struct Staged {
    Copy copy;
    std::vector<OpenLock> open;  // locks not yet unlocked, innermost last
};
// Leaf lock: taken after the loopback lock (unlock encodes while holding it),
// or on its own (onDestroy runs under the wrapper map's lock). Nothing else is
// acquired while holding it, except the loopback lock's recursion in Encoder.
SRWLOCK g_lock = SRWLOCK_INIT;
std::unordered_map<const WrapperCore*, Staged> g_staged;
unsigned long long g_bytes = 0;
struct Counters {
    unsigned long long locks = 0, uploads = 0, uploadBytes = 0, lockedBytes = 0;
};
Counters g_total, g_reported;
bool g_watchFailedLogged = false;

void encodeUpload(const WrapperCore& c, const Copy& copy, UINT offset, UINT n, DWORD flags)
{
    lb::Encoder e(lb::Op::UploadBuffer, c.handle, 12 + lb::blobBytes(n));
    e.put(c.kind == Kind::VertexBuffer ? lb::UploadTarget::VertexBuffer : lb::UploadTarget::IndexBuffer);
    e.put(offset);
    e.put(flags);
    e.blob(copy.data() + offset, n);
    ++g_total.uploads;
    g_total.uploadBytes += n;
}

}  // namespace

bool lock(WrapperCore& c, UINT offset, UINT size, void** data, DWORD flags)
{
    if (!lb::g_enabled || !data || !c.descKnown || c.handle == lb::kNoHandle || (flags & D3DLOCK_READONLY)) return false;
    const bool vb = c.kind == Kind::VertexBuffer;
    if (!vb && c.kind != Kind::IndexBuffer) return false;
    const DWORD usage = vb ? c.desc.vertexBuffer.Usage : c.desc.indexBuffer.Usage;
    const D3DPOOL pool = vb ? c.desc.vertexBuffer.Pool : c.desc.indexBuffer.Pool;
    const UINT total = vb ? c.desc.vertexBuffer.Size : c.desc.indexBuffer.Size;
    if (offset >= total) return false;
    if (!(usage & D3DUSAGE_DYNAMIC) || pool != D3DPOOL_DEFAULT) return lockStatic(c, offset, size, data, flags);
    const UINT n = size ? size : total - offset;
    if (n > total - offset) return false;  // out of range: let DXVK answer it
    AcquireSRWLockExclusive(&g_lock);
    Staged& s = g_staged[&c];
    const UINT had = s.copy.size();
    const bool ok = s.copy.resize(total);
    g_bytes = g_bytes - had + s.copy.size();
    if (ok) {
        s.open.push_back({offset, n, flags & kReplayableFlags});
        *data = s.copy.data() + offset;
        ++g_total.locks;
        g_total.lockedBytes += n;
    }
    ReleaseSRWLockExclusive(&g_lock);
    return ok;  // out of memory: DXVK answers it
}

bool unlock(WrapperCore& c)
{
    if (!lb::g_enabled) return false;
    lb::lock();  // first: the lock order is loopback, then this one
    AcquireSRWLockExclusive(&g_lock);
    auto it = g_staged.find(&c);
    const bool mine = it != g_staged.end() && !it->second.open.empty();
    if (mine) {
        Staged& s = it->second;
        const OpenLock o = s.open.back();
        s.open.pop_back();
        // Only the written pages, unless another lock on this buffer is still
        // open (its writes may share our pages): then the whole range.
        bool watched = false;
        if (s.open.empty()) {
            bool first = true;
            watched = s.copy.forEachWritten(o.offset, o.size, [&](UINT at, UINT n) {
                // A discard applies once, to the first piece; the rest go into the same new buffer.
                const DWORD flags = first ? o.flags : (o.flags & ~D3DLOCK_DISCARD) | D3DLOCK_NOOVERWRITE;
                encodeUpload(c, s.copy, at, n, flags);
                first = false;
            });
            if (!watched && !g_watchFailedLogged) {
                g_watchFailedLogged = true;
                log("staging: GetWriteWatch failed (error %lu); sending whole locked ranges", GetLastError());
            }
        }
        if (!watched) encodeUpload(c, s.copy, o.offset, o.size, o.flags);
    }
    ReleaseSRWLockExclusive(&g_lock);
    lb::unlock();
    return mine || unlockStatic(c);
}

void onDestroy(const WrapperCore* c)
{
    if (!lb::g_enabled) return;
    onDestroyTransient(c);
    AcquireSRWLockExclusive(&g_lock);
    if (auto it = g_staged.find(c); it != g_staged.end()) {
        g_bytes -= it->second.copy.size();
        g_staged.erase(it);
    }
    ReleaseSRWLockExclusive(&g_lock);
}

std::string stats(double frames)
{
    if (!lb::g_enabled) return {};
    AcquireSRWLockExclusive(&g_lock);
    const Counters d{g_total.locks - g_reported.locks, g_total.uploads - g_reported.uploads,
                     g_total.uploadBytes - g_reported.uploadBytes, g_total.lockedBytes - g_reported.lockedBytes};
    g_reported = g_total;
    const size_t buffers = g_staged.size();
    const double mb = g_bytes / 1048576.0;
    ReleaseSRWLockExclusive(&g_lock);
    if (!g_total.locks) return {};
    if (frames <= 0) frames = 1;
    char line[320];
    snprintf(line, sizeof line,
             "staging: %.1f buffer locks/frame answered on the game side (%.0f KB/frame locked, %.0f KB/frame "
             "written and sent in %.1f uploads/frame), %zu dynamic buffers copied (%.1f MB)",
             d.locks / frames, d.lockedBytes / frames / 1024.0, d.uploadBytes / frames / 1024.0, d.uploads / frames,
             buffers, mb);
    return line;
}

}  // namespace proxy::staging
