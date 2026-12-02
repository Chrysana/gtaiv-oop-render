// Capture to file: see capture.h.

#include "proxy.h"

#include <algorithm>
#include <climits>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>
#include <type_traits>
#include <vector>

#include "host.h"

namespace proxy::cap {

bool g_on = false;
bool g_hooks = false;

namespace {

std::wstring g_path;              // empty: capture not configured
bool g_toHost = false;            // Host=mirror: the stream goes to the render host, not a file
unsigned g_maxFrames = 0;         // 0: no limit
unsigned long long g_maxBytes = 0;
bool g_finished = false;          // one capture per process
unsigned g_liveDevices = 0;       // devices recorded and not yet released

HANDLE g_file = INVALID_HANDLE_VALUE;
constexpr size_t kBufferBytes = 8 << 20;
constexpr size_t kStreamChunk = 256 << 10;  // to the render host: send once this much has gathered
std::vector<uint8_t> g_out;  // records not yet written to the file
size_t g_used = 0;

struct Totals {
    unsigned long long written = 0, records = 0, uploads = 0, uploadBytes = 0, missed = 0, frames = 0;
};
Totals g_total;
std::set<std::string> g_missedNames;

void stop(const char* why);

void writeOut()
{
    if (g_used && g_file != INVALID_HANDLE_VALUE) {
        DWORD done = 0;
        if (!WriteFile(g_file, g_out.data(), static_cast<DWORD>(g_used), &done, nullptr) || done != g_used)
            log("capture: write failed (error %lu); the file is incomplete", GetLastError());
        g_total.written += done;
    } else if (g_used && g_toHost) {
        const size_t n = g_used;
        g_used = 0;
        if (host::write(g_out.data(), n)) g_total.written += n;
        else stop("the render host is gone");
        return;
    }
    g_used = 0;
}

uint8_t* grow(size_t n)
{
    if (g_used + n > g_out.size()) {
        writeOut();
        if (n > g_out.size()) g_out.resize(n);
    }
    uint8_t* p = g_out.data() + g_used;
    g_used += n;
    return p;
}

void stop(const char* why)
{
    if (!g_on) return;
    g_on = false;  // first: writeOut may come back here if the host is gone
    g_finished = true;
    if (g_file != INVALID_HANDLE_VALUE) {
        writeOut();
        CloseHandle(g_file);
        g_file = INVALID_HANDLE_VALUE;
    } else if (g_toHost) {
        writeOut();
        host::close();
    }
    log("%s: stopped (%s) after %llu frames, %.1f MB, %llu records, %llu missed calls",
        g_toHost ? "stream to the render host" : "capture", why, g_total.frames, g_total.written / 1048576.0,
        g_total.records, g_total.missed);
}

// ---- locks ----------------------------------------------------------------------------

struct LockInfo {
    lb::UploadTarget target{};
    UINT face = 0, level = 0;
    bool skip = false;          // read-only (nothing to record) or an unsupported format
    const char* missed = nullptr;  // why it can't be recorded, if so
    DWORD flags = 0;            // the flags a replayer may reuse
    const uint8_t* data = nullptr;
    // buffers
    UINT offset = 0, size = 0;
    // rects and boxes
    bool hasArea = false;
    RECT rect{};
    D3DBOX box{};
    uint32_t rows = 0, rowBytes = 0, slices = 1, pitch = 0, slicePitch = 0;
};
using LockKey = std::tuple<const WrapperCore*, UINT, UINT>;
std::map<LockKey, std::vector<LockInfo>> g_locks;

constexpr DWORD kReplayableFlags = D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE | D3DLOCK_NO_DIRTY_UPDATE | D3DLOCK_NOSYSLOCK;

void pushLock(const WrapperCore& c, UINT face, UINT level, const LockInfo& info)
{
    g_locks[{&c, face, level}].push_back(info);
}

template <class Real>
UINT bufferSize(const WrapperCore& c, Real* real)
{
    if (c.descKnown) return c.kind == Kind::VertexBuffer ? c.desc.vertexBuffer.Size : c.desc.indexBuffer.Size;
    if constexpr (std::is_same_v<Real, IDirect3DVertexBuffer9>) {
        D3DVERTEXBUFFER_DESC d{};
        return SUCCEEDED(real->GetDesc(&d)) ? d.Size : 0;
    } else {
        D3DINDEXBUFFER_DESC d{};
        return SUCCEEDED(real->GetDesc(&d)) ? d.Size : 0;
    }
}

template <class Real>
void lockBuffer(WrapperCore& c, Real* real, lb::UploadTarget target, UINT offset, UINT size, void** data, DWORD flags,
                HRESULT hr)
{
    if (!g_on || FAILED(hr) || !data || !*data) return;
    LockInfo info;
    info.target = target;
    info.flags = flags & kReplayableFlags;
    info.skip = (flags & D3DLOCK_READONLY) != 0;
    info.data = static_cast<const uint8_t*>(*data);
    const UINT total = bufferSize(c, real);
    info.offset = offset;
    info.size = size ? size : (total > offset ? total - offset : 0);
    if (total && offset + info.size > total) info.size = total > offset ? total - offset : 0;
    // (Dynamic default-pool buffers don't get here: staging.cpp answers their
    // locks, and their bytes are UploadBuffer commands in the stream.)
    pushLock(c, 0, 0, info);
}

// A locked rectangle of a surface with this description.
void lockRect(WrapperCore& c, lb::UploadTarget target, UINT face, UINT level, const D3DSURFACE_DESC& d,
              const D3DLOCKED_RECT* lr, const RECT* rect, DWORD flags, HRESULT hr)
{
    if (!g_on || FAILED(hr) || !lr || !lr->pBits) return;
    LockInfo info;
    info.target = target;
    info.face = face;
    info.level = level;
    info.flags = flags & kReplayableFlags;
    info.skip = (flags & D3DLOCK_READONLY) != 0;
    info.data = static_cast<const uint8_t*>(lr->pBits);
    info.pitch = static_cast<uint32_t>(lr->Pitch);
    info.hasArea = rect != nullptr;
    RECT r = rect ? *rect : RECT{0, 0, static_cast<LONG>(d.Width), static_cast<LONG>(d.Height)};
    r.right = std::min<LONG>(r.right, static_cast<LONG>(d.Width));
    r.bottom = std::min<LONG>(r.bottom, static_cast<LONG>(d.Height));
    info.rect = r;
    const lb::FormatLayout f = lb::formatLayout(d.Format);
    if (!f.bytesPerBlock) {
        info.skip = true;
        if (!(flags & D3DLOCK_READONLY)) info.missed = "LockRect of a format the capture doesn't know";
    } else if (r.right > r.left && r.bottom > r.top) {
        info.rows = (static_cast<uint32_t>(r.bottom - r.top) + f.blockH - 1) / f.blockH;
        info.rowBytes = (static_cast<uint32_t>(r.right - r.left) + f.blockW - 1) / f.blockW * f.bytesPerBlock;
    }
    pushLock(c, face, level, info);
}

void lockBox(WrapperCore& c, lb::UploadTarget target, UINT level, const D3DVOLUME_DESC& d, const D3DLOCKED_BOX* lbx,
             const D3DBOX* box, DWORD flags, HRESULT hr)
{
    if (!g_on || FAILED(hr) || !lbx || !lbx->pBits) return;
    LockInfo info;
    info.target = target;
    info.level = level;
    info.flags = flags & kReplayableFlags;
    info.skip = (flags & D3DLOCK_READONLY) != 0;
    info.data = static_cast<const uint8_t*>(lbx->pBits);
    info.pitch = static_cast<uint32_t>(lbx->RowPitch);
    info.slicePitch = static_cast<uint32_t>(lbx->SlicePitch);
    info.hasArea = box != nullptr;
    D3DBOX b = box ? *box : D3DBOX{0, 0, d.Width, d.Height, 0, d.Depth};
    b.Right = std::min(b.Right, d.Width);
    b.Bottom = std::min(b.Bottom, d.Height);
    b.Back = std::min(b.Back, d.Depth);
    info.box = b;
    const lb::FormatLayout f = lb::formatLayout(d.Format);
    if (!f.bytesPerBlock) {
        info.skip = true;
        if (!(flags & D3DLOCK_READONLY)) info.missed = "LockBox of a format the capture doesn't know";
    } else if (b.Right > b.Left && b.Bottom > b.Top && b.Back > b.Front) {
        info.rows = (b.Bottom - b.Top + f.blockH - 1) / f.blockH;
        info.rowBytes = (b.Right - b.Left + f.blockW - 1) / f.blockW * f.bytesPerBlock;
        info.slices = b.Back - b.Front;
    }
    pushLock(c, 0, level, info);
}

}  // namespace

// ---- setup and the file ---------------------------------------------------------------

void configure()
{
    const std::wstring ini = moduleDir() + L"D3D9Proxy.ini";
    wchar_t path[MAX_PATH] = L"";
    if (!GetEnvironmentVariableW(L"D3D9PROXY_CAPTURE", path, MAX_PATH))
        GetPrivateProfileStringW(L"Proxy", L"Capture", L"", path, MAX_PATH, ini.c_str());
    if (host::configure()) {  // the render host takes the stream instead of a file, with no limits
        g_toHost = true;
        g_maxFrames = 0;
        g_maxBytes = ULLONG_MAX;
        if (*path) log("capture: Capture= ignored: Host=mirror sends the stream to the render host instead");
        return;
    }
    if (!*path) return;
    g_path = path;
    if (g_path.size() < 2 || (g_path[1] != L':' && g_path[0] != L'\\')) g_path = moduleDir() + g_path;
    g_maxFrames = GetPrivateProfileIntW(L"Proxy", L"CaptureFrames", 0, ini.c_str());
    g_maxBytes = static_cast<unsigned long long>(GetPrivateProfileIntW(L"Proxy", L"CaptureMaxMB", 4096, ini.c_str()))
                 << 20;
    log("capture: configured: %s (%u frames max, %llu MB max)", narrow(g_path).c_str(), g_maxFrames, g_maxBytes >> 20);
}

namespace {

// Opens the file or starts the host, and writes the header. False if it can't (then never again).
bool open()
{
    if (g_on) return true;
    if ((g_path.empty() && !g_toHost) || g_finished) return false;
    if (g_toHost) {
        if (!host::start()) {
            g_finished = true;
            return false;
        }
    } else {
        g_file = CreateFileW(g_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
        if (g_file == INVALID_HANDLE_VALUE) {
            log("capture: can't create %s (error %lu); not capturing", narrow(g_path).c_str(), GetLastError());
            g_finished = true;
            return false;
        }
    }
    g_out.resize(kBufferBytes);
    lb::CaptureHeader h{};
    std::memcpy(h.magic, "D3D9CAP", 8);
    h.version = lb::kCaptureVersion;
    h.opCount = static_cast<uint32_t>(lb::Op::Count);
    h.opHash = lb::opTableHash();
    h.headerBytes = sizeof h;
    std::memcpy(grow(sizeof h), &h, sizeof h);
    g_on = true;
    g_hooks = true;
    if (!g_toHost) log("capture: recording to %s", narrow(g_path).c_str());
    return true;
}

void deviceRecord(uint32_t deviceHandle, UINT adapter, D3DDEVTYPE type, DWORD flags, const D3DPRESENT_PARAMETERS* pp,
                  HRESULT game)
{
    uint32_t words[lb::kPresentParamsWords] = {};
    if (pp) lb::packPresentParams(*pp, words);
    Record r(lb::Op::Cap_CreateDevice, deviceHandle, 12 + lb::blobBytes(sizeof words));
    r.put(adapter);
    r.put(type);
    r.put(flags);
    r.blob(words, sizeof words);
    r.reply(game);
}

}  // namespace

void onDirect3D()
{
    if (g_toHost) open();  // a file capture starts at the first device
}

bool queriesToHost() { return g_on && g_toHost && host::replies(); }

void startDevice(uint32_t deviceHandle, UINT adapter, D3DDEVTYPE type, DWORD flags, const D3DPRESENT_PARAMETERS* pp)
{
    if (!open()) return;
    ++g_liveDevices;
    deviceRecord(deviceHandle, adapter, type, flags, pp, D3D_OK);
}

void failedDevice(UINT adapter, D3DDEVTYPE type, DWORD flags, const D3DPRESENT_PARAMETERS* pp, HRESULT hr)
{
    if (!g_on) return;
    deviceRecord(0, adapter, type, flags, pp, hr);
}

void appendCommands(const uint8_t* data, size_t bytes)
{
    if (!g_on || !bytes) return;
    std::memcpy(grow(bytes), data, bytes);
    if (g_toHost && g_used >= kStreamChunk) writeOut();  // keeps the host busy while the game builds the frame
}

void onDestroy(const WrapperCore* core)
{
    if (!g_hooks) return;
    for (auto it = g_locks.begin(); it != g_locks.end();)
        it = std::get<0>(it->first) == core ? g_locks.erase(it) : std::next(it);
    // No record: the handle is freed by a FreeHandle command in the stream.
}

void onDeviceDestroyed(uint32_t deviceHandle)
{
    if (!g_on) return;
    if (deviceHandle != lb::kNoHandle) Record r(lb::Op::Cap_Destroy, deviceHandle, 0);
    // GTA IV makes a short-lived second device at startup: only the last one ends the capture.
    if (g_liveDevices && --g_liveDevices == 0) stop("the last device was released");
}

void onPresent()
{
    if (!g_on) return;
    ++g_total.frames;
    writeOut();
    if (g_maxFrames && g_total.frames >= g_maxFrames) stop("frame limit reached");
    else if (g_total.written >= g_maxBytes) stop("size limit reached");
}

void noteMissed(const char* what)
{
    if (!g_on) return;
    ++g_total.missed;
    if (g_missedNames.insert(what).second)
        log("capture: can't record %s; the capture is incomplete from here (logged once)", what);
    const auto n = static_cast<uint32_t>(std::strlen(what));
    Record r(lb::Op::Cap_Missed, 0, lb::blobBytes(n));
    r.blob(what, n);
}

void noteDeferredFailure(lb::Op op, HRESULT hr)
{
    if (!g_on) return;
    Record r(lb::Op::Cap_DeferredFailed, 0, 8);
    r.put(static_cast<uint32_t>(op));
    r.put(hr);
}

std::string stats()
{
    if (!g_on && !g_finished) return {};
    char line[256];
    snprintf(line, sizeof line,
             "%s%s: %llu frames, %.1f MB written, %llu records, %llu uploads (%.1f MB, besides the staged buffer "
             "locks in the stream), %llu missed calls",
             g_toHost ? "stream" : "capture", g_on ? "" : " (stopped)", g_total.frames, g_total.written / 1048576.0,
             g_total.records, g_total.uploads, g_total.uploadBytes / 1048576.0, g_total.missed);
    return line;
}

// ---- records ----------------------------------------------------------------------------

Record::Record(lb::Op op, uint32_t handle, uint32_t argBytes)
{
    const uint32_t total = lb::kHeaderBytes + argBytes;
    uint8_t* p = grow(total);
    const uint16_t op16 = static_cast<uint16_t>(op), reserved = 0;
    std::memcpy(p, &op16, 2);
    std::memcpy(p + 2, &reserved, 2);
    std::memcpy(p + 4, &total, 4);
    std::memcpy(p + 8, &handle, 4);
    p_ = p + lb::kHeaderBytes;
    end_ = p + total;
    header_ = static_cast<uint32_t>(p - g_out.data());
    op_ = op;
    ++g_total.records;
}

Record::~Record()
{
    if (p_ != end_) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            log("capture error: a record wrote %d bytes more than it reserved", static_cast<int>(p_ - end_));
        }
    }
    if (reply_) {
        const long long at = host::sendTime();
        writeOut();  // the host can't answer what it hasn't got
        if (g_on) host::sent(op_, game_, data_, dataBytes_, at, note_.empty() ? nullptr : note_.c_str(), check_);
    }
}

void Record::replyUnchecked()
{
    reply(S_OK);
    check_ = false;
}

void Record::reply(HRESULT game, const void* data, uint32_t n)
{
    if (!g_toHost || !host::replies()) return;
    std::memcpy(g_out.data() + header_ + 2, &lb::kFlagReply, 2);
    reply_ = true;
    game_ = game;
    data_ = data;
    dataBytes_ = data ? std::min(n, lb::kMaxReplyData) : 0;
}

uint8_t* Record::reserve(uint32_t n)
{
    put(n);
    uint8_t* data = p_;
    const uint32_t padded = (n + 3) & ~3u;
    std::memset(p_ + n, 0, padded - n);
    p_ += padded;
    return data;
}

uint32_t outHandle(HRESULT hr, void** out)
{
    if (!out) return lb::kNull;
    if (FAILED(hr) || !*out) return 0;
    const WrapperCore* c = coreOf(*out);
    return c->cookie1 == kCookie1 && c->cookie2 == kCookie2 ? c->handle : lb::kNoHandle;
}

uint32_t declBytes(const D3DVERTEXELEMENT9* e)
{
    if (!e) return lb::kNull;
    uint32_t n = 0;
    while (n < 256 && e[n].Stream != 0xFF) ++n;
    return (n + 1) * sizeof(D3DVERTEXELEMENT9);
}

uint32_t shaderBytes(const DWORD* f)
{
    if (!f) return lb::kNull;
    const DWORD major = (f[0] >> 8) & 0xFF;
    size_t i = 1;
    while (i < (1u << 20) && f[i] != 0x0000FFFF) {
        const DWORD t = f[i];
        if ((t & 0xFFFF) == 0xFFFE)
            i += 1 + ((t >> 16) & 0x7FFF);  // comment: its length is in the token
        else if (major >= 2)
            i += 1 + ((t >> 24) & 0xF);  // shader model 2+: instruction length in the token
        else
            ++i;  // 1.x: scan (operand tokens have bit 31 set, so never match the end token)
    }
    return static_cast<uint32_t>((i + 1) * sizeof(DWORD));
}

// ---- locks ------------------------------------------------------------------------------

void onLock(WrapperCore& c, IDirect3DVertexBuffer9* real, UINT offset, UINT size, void** data, DWORD flags, HRESULT hr)
{
    lockBuffer(c, real, lb::UploadTarget::VertexBuffer, offset, size, data, flags, hr);
}

void onLock(WrapperCore& c, IDirect3DIndexBuffer9* real, UINT offset, UINT size, void** data, DWORD flags, HRESULT hr)
{
    lockBuffer(c, real, lb::UploadTarget::IndexBuffer, offset, size, data, flags, hr);
}

void onLockRect(WrapperCore& c, IDirect3DTexture9* real, UINT level, const D3DLOCKED_RECT* lr, const RECT* rect,
                DWORD flags, HRESULT hr)
{
    if (!g_on || FAILED(hr)) return;
    D3DSURFACE_DESC d{};
    real->GetLevelDesc(level, &d);
    lockRect(c, lb::UploadTarget::Texture, 0, level, d, lr, rect, flags, hr);
}

void onLockRect(WrapperCore& c, IDirect3DCubeTexture9* real, D3DCUBEMAP_FACES face, UINT level,
                const D3DLOCKED_RECT* lr, const RECT* rect, DWORD flags, HRESULT hr)
{
    if (!g_on || FAILED(hr)) return;
    D3DSURFACE_DESC d{};
    real->GetLevelDesc(level, &d);
    lockRect(c, lb::UploadTarget::CubeTexture, static_cast<UINT>(face), level, d, lr, rect, flags, hr);
}

void onLockRect(WrapperCore& c, IDirect3DSurface9* real, const D3DLOCKED_RECT* lr, const RECT* rect, DWORD flags,
                HRESULT hr)
{
    if (!g_on || FAILED(hr)) return;
    D3DSURFACE_DESC d = c.desc.surface;
    if (!c.descKnown) real->GetDesc(&d);
    lockRect(c, lb::UploadTarget::Surface, 0, 0, d, lr, rect, flags, hr);
}

void onLockBox(WrapperCore& c, IDirect3DVolumeTexture9* real, UINT level, const D3DLOCKED_BOX* lbx, const D3DBOX* box,
               DWORD flags, HRESULT hr)
{
    if (!g_on || FAILED(hr)) return;
    D3DVOLUME_DESC d{};
    real->GetLevelDesc(level, &d);
    lockBox(c, lb::UploadTarget::VolumeTexture, level, d, lbx, box, flags, hr);
}

void onLockBox(WrapperCore& c, IDirect3DVolume9* real, const D3DLOCKED_BOX* lbx, const D3DBOX* box, DWORD flags,
               HRESULT hr)
{
    if (!g_on || FAILED(hr)) return;
    D3DVOLUME_DESC d = c.desc.volume;
    if (!c.descKnown) real->GetDesc(&d);
    lockBox(c, lb::UploadTarget::Volume, 0, d, lbx, box, flags, hr);
}

void onUnlock(WrapperCore& c, UINT face, UINT level)
{
    if (!g_hooks) return;
    auto it = g_locks.find({&c, face, level});
    if (it == g_locks.end() || it->second.empty()) return;  // locked before the capture started, or failed
    const LockInfo info = it->second.back();
    it->second.pop_back();
    if (it->second.empty()) g_locks.erase(it);
    if (!g_on) return;
    if (info.missed) noteMissed(info.missed);
    if (info.skip || c.handle == lb::kNoHandle) return;

    using lb::UploadTarget;
    if (info.target == UploadTarget::VertexBuffer || info.target == UploadTarget::IndexBuffer) {
        Record r(lb::Op::Cap_UploadBuffer, c.handle, 12 + lb::blobBytes(info.size));
        r.put(info.target);
        r.put(info.offset);
        r.put(info.flags);
        r.blob(info.data, info.size);
        ++g_total.uploads;
        g_total.uploadBytes += info.size;
    } else if (info.target == UploadTarget::VolumeTexture || info.target == UploadTarget::Volume) {
        const uint32_t bytes = info.rows * info.rowBytes * info.slices;
        Record r(lb::Op::Cap_UploadBox, c.handle, 13 * 4 + lb::blobBytes(bytes));
        r.put(info.target);
        r.put(info.level);
        r.put(static_cast<uint32_t>(info.hasArea));
        r.put(info.box.Left);
        r.put(info.box.Top);
        r.put(info.box.Right);
        r.put(info.box.Bottom);
        r.put(info.box.Front);
        r.put(info.box.Back);
        r.put(info.flags);
        r.put(info.rows);
        r.put(info.rowBytes);
        r.put(info.slices);
        uint8_t* out = r.reserve(bytes);
        for (uint32_t s = 0; s < info.slices; ++s)
            for (uint32_t y = 0; y < info.rows; ++y)
                std::memcpy(out + (s * info.rows + y) * info.rowBytes,
                            info.data + static_cast<size_t>(s) * info.slicePitch + static_cast<size_t>(y) * info.pitch,
                            info.rowBytes);
        ++g_total.uploads;
        g_total.uploadBytes += bytes;
    } else {
        const uint32_t bytes = info.rows * info.rowBytes;
        Record r(lb::Op::Cap_UploadRect, c.handle, 11 * 4 + lb::blobBytes(bytes));
        r.put(info.target);
        r.put(info.face);
        r.put(info.level);
        r.put(static_cast<uint32_t>(info.hasArea));
        r.put(info.rect.left);
        r.put(info.rect.top);
        r.put(info.rect.right);
        r.put(info.rect.bottom);
        r.put(info.flags);
        r.put(info.rows);
        r.put(info.rowBytes);
        uint8_t* out = r.reserve(bytes);
        for (uint32_t y = 0; y < info.rows; ++y)
            std::memcpy(out + y * info.rowBytes, info.data + static_cast<size_t>(y) * info.pitch, info.rowBytes);
        ++g_total.uploads;
        g_total.uploadBytes += bytes;
    }
}

// ---- queries ----------------------------------------------------------------------------

HRESULT onGetData(WrapperCore& c, void* data, DWORD size, DWORD flags, HRESULT hr)
{
    if (!g_on) return hr;
    if (c.handle == lb::kNoHandle) {
        noteMissed("IDirect3DQuery9::GetData with an object that has no handle");
        return hr;
    }
    const bool ask = lb::g_skipDraws;  // no-draw: the game's DXVK didn't draw, the host did
    if (ask) host::wantAnswer();
    {
        Record r(lb::Op::Cap_IDirect3DQuery9_GetData, c.handle, 12);
        r.put(static_cast<uint32_t>(size));
        r.put(flags);
        r.put(hr);
        // The data only counts once the query is done (S_OK); before that it's untouched.
        r.reply(hr, hr == S_OK ? data : nullptr, size);
    }  // sent to the host here
    HRESULT host = hr;
    if (ask && host::answer(&host, data, size)) return host;
    return hr;
}

bool hostGetData(WrapperCore& c, void* data, DWORD size, DWORD flags, HRESULT* hr)
{
    if (!g_on || c.handle == lb::kNoHandle) return false;
    host::HostAnswer answer;
    if (!answer) return false;
    {
        Record r(lb::Op::Cap_IDirect3DQuery9_GetData, c.handle, 12);
        r.put(static_cast<uint32_t>(size));
        r.put(flags);
        r.put(static_cast<uint32_t>(S_FALSE));  // the game has no result of its own
        r.replyUnchecked();
    }  // sent to the host here
    return answer.take(hr, data, size);
}

}  // namespace proxy::cap
