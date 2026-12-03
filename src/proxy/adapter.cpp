// IDirect3D9's queries (step 4, no DXVK in the game): adapters, display
// modes, caps and format checks. Each one still goes to the game's own DXVK.
// When streaming to the render host, each is also recorded (Cap_IDirect3D9_*,
// protocol.h), the host runs it on its own IDirect3D9, and the game checks the
// host's answer against its own (host.h). With the host's answers (4c part 3,
// host::answers()) the game waits for the host's reply and gets its answer;
// without one (the host is gone), the game's DXVK's. With no DXVK in the game
// (GameDxvk=0, part 4b) the host's answer is the only one; without it, the
// game is told D3DERR_NOTAVAILABLE (a count of 0, no monitor).
//
// Outputs go through a zeroed struct on our side, so whatever the call
// doesn't write is zero on both sides and compares equal; the game's struct
// is only written when the call succeeds.

#include <cstdio>
#include <string>

#include "host.h"
#include "proxy.h"

namespace proxy {
namespace {

// Holds the loopback lock while IDirect3D9's queries are being recorded.
class Recording {
public:
    Recording() : on_(lb::g_enabled)
    {
        if (!on_) return;
        lb::lock();
        on_ = cap::queriesToHost();
        if (!on_) lb::unlock();
    }
    ~Recording()
    {
        if (on_) lb::unlock();
    }
    Recording(const Recording&) = delete;
    Recording& operator=(const Recording&) = delete;
    explicit operator bool() const { return on_; }

private:
    bool on_;
};

// D3DFORMAT values that are FOURCCs of vendor extensions (DF16, DF24, INTZ,
// NULL, ATI1, ...), not the standard ones (DXTn, UYVY, YUY2, MET1, the
// packed RGBG formats). The game's choice of depth and shadow paths hangs on
// these, so their answers are logged.
bool vendorFormat(D3DFORMAT f)
{
    const auto v = static_cast<DWORD>(f);
    if (v < 0x01000000) return false;  // not a FOURCC
    switch (f) {
    case D3DFMT_DXT1:
    case D3DFMT_DXT2:
    case D3DFMT_DXT3:
    case D3DFMT_DXT4:
    case D3DFMT_DXT5:
    case D3DFMT_UYVY:
    case D3DFMT_YUY2:
    case D3DFMT_MULTI2_ARGB8:
    case D3DFMT_R8G8_B8G8:
    case D3DFMT_G8R8_G8B8: return false;
    default: return true;
    }
}

std::string fourcc(D3DFORMAT f)
{
    const auto v = static_cast<DWORD>(f);
    std::string s;
    for (int i = 0; i < 4; ++i) {
        const char c = static_cast<char>((v >> (8 * i)) & 0xFF);
        s += c >= 0x20 && c < 0x7F ? c : '?';
    }
    return s;
}

const char* resourceName(D3DRESOURCETYPE t)
{
    switch (t) {
    case D3DRTYPE_SURFACE: return "surface";
    case D3DRTYPE_VOLUME: return "volume";
    case D3DRTYPE_TEXTURE: return "texture";
    case D3DRTYPE_VOLUMETEXTURE: return "volume texture";
    case D3DRTYPE_CUBETEXTURE: return "cube texture";
    case D3DRTYPE_VERTEXBUFFER: return "vertex buffer";
    case D3DRTYPE_INDEXBUFFER: return "index buffer";
    default: return "?";
    }
}

uint32_t word(const void* p) { return p ? 1u : 0u; }

// The record asks for the host's reply; checked against the game's answer if
// there is one (GameDxvk=0: none, the host's is all there is).
void ask(cap::Record& r, bool checked, HRESULT game, const void* data = nullptr, uint32_t n = 0)
{
    if (checked)
        r.reply(game, data, n);
    else
        r.replyUnchecked();
}

}  // namespace

UINT STDMETHODCALLTYPE Direct3D9Proxy::GetAdapterCount()
{
    countCall(kIdx_GetAdapterCount);
    const UINT n = real_ ? real_->GetAdapterCount() : 0u;
    UINT result = n;
    if (Recording rec; rec) {
        host::HostAnswer answer;
        {
            cap::Record r(lb::Op::Cap_IDirect3D9_GetAdapterCount, 0, 4);
            r.put(n);
            ask(r, real_ != nullptr, D3D_OK, &n, sizeof n);
        }
        HRESULT hr = D3D_OK;
        answer.take(&hr, &result, sizeof result);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE Direct3D9Proxy::GetAdapterIdentifier(UINT adapter, DWORD flags, D3DADAPTER_IDENTIFIER9* out)
{
    countCall(kIdx_GetAdapterIdentifier);
    D3DADAPTER_IDENTIFIER9 id{};
    HRESULT hr = real_ ? real_->GetAdapterIdentifier(adapter, flags, out ? &id : nullptr) : D3DERR_NOTAVAILABLE;
    if (Recording rec; rec) {
        host::HostAnswer answer;
        {
            cap::Record r(lb::Op::Cap_IDirect3D9_GetAdapterIdentifier, 0, 16);
            r.put(adapter);
            r.put(flags);
            r.put(word(out));
            r.put(hr);
            ask(r, real_ != nullptr, hr, out ? &id : nullptr, lb::kAdapterIdentifierBytes);
            if (SUCCEEDED(hr) && out) {
                char note[160];
                snprintf(note, sizeof note, "(adapter %u: \"%.64s\", vendor %04lX, device %04lX)", adapter, id.Description,
                         id.VendorId, id.DeviceId);
                r.note(note);
            }
        }
        answer.take(&hr, out ? &id : nullptr, lb::kAdapterIdentifierBytes);
    }
    if (out && SUCCEEDED(hr)) *out = id;
    return hr;
}

UINT STDMETHODCALLTYPE Direct3D9Proxy::GetAdapterModeCount(UINT adapter, D3DFORMAT format)
{
    countCall(kIdx_GetAdapterModeCount);
    const UINT n = real_ ? real_->GetAdapterModeCount(adapter, format) : 0u;
    UINT result = n;
    if (Recording rec; rec) {
        host::HostAnswer answer;
        {
            cap::Record r(lb::Op::Cap_IDirect3D9_GetAdapterModeCount, 0, 12);
            r.put(adapter);
            r.put(format);
            r.put(n);
            ask(r, real_ != nullptr, D3D_OK, &n, sizeof n);
            char note[64];
            snprintf(note, sizeof note, "(adapter %u, format %d: %u modes)", adapter, format, n);
            r.note(note);
        }
        HRESULT hr = D3D_OK;
        answer.take(&hr, &result, sizeof result);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE Direct3D9Proxy::EnumAdapterModes(UINT adapter, D3DFORMAT format, UINT mode,
                                                           D3DDISPLAYMODE* out)
{
    countCall(kIdx_EnumAdapterModes);
    D3DDISPLAYMODE m{};
    HRESULT hr = real_ ? real_->EnumAdapterModes(adapter, format, mode, out ? &m : nullptr) : D3DERR_NOTAVAILABLE;
    if (Recording rec; rec) {
        host::HostAnswer answer;
        {
            cap::Record r(lb::Op::Cap_IDirect3D9_EnumAdapterModes, 0, 20);
            r.put(adapter);
            r.put(format);
            r.put(mode);
            r.put(word(out));
            r.put(hr);
            ask(r, real_ != nullptr, hr, out ? &m : nullptr, sizeof m);
        }
        answer.take(&hr, out ? &m : nullptr, sizeof m);
    }
    if (out && SUCCEEDED(hr)) *out = m;
    return hr;
}

HRESULT STDMETHODCALLTYPE Direct3D9Proxy::GetAdapterDisplayMode(UINT adapter, D3DDISPLAYMODE* out)
{
    countCall(kIdx_GetAdapterDisplayMode);
    D3DDISPLAYMODE m{};
    HRESULT hr = real_ ? real_->GetAdapterDisplayMode(adapter, out ? &m : nullptr) : D3DERR_NOTAVAILABLE;
    if (Recording rec; rec) {
        host::HostAnswer answer;
        {
            cap::Record r(lb::Op::Cap_IDirect3D9_GetAdapterDisplayMode, 0, 12);
            r.put(adapter);
            r.put(word(out));
            r.put(hr);
            ask(r, real_ != nullptr, hr, out ? &m : nullptr, sizeof m);
            if (SUCCEEDED(hr) && out) {
                char note[96];
                snprintf(note, sizeof note, "(adapter %u: %ux%u@%u, format %d)", adapter, m.Width, m.Height,
                         m.RefreshRate, m.Format);
                r.note(note);
            }
        }
        answer.take(&hr, out ? &m : nullptr, sizeof m);
    }
    if (out && SUCCEEDED(hr)) *out = m;
    return hr;
}

HRESULT STDMETHODCALLTYPE Direct3D9Proxy::CheckDeviceType(UINT adapter, D3DDEVTYPE type, D3DFORMAT adapterFormat,
                                                          D3DFORMAT backBufferFormat, BOOL windowed)
{
    countCall(kIdx_CheckDeviceType);
    HRESULT hr = real_ ? real_->CheckDeviceType(adapter, type, adapterFormat, backBufferFormat, windowed) : D3DERR_NOTAVAILABLE;
    if (Recording rec; rec) {
        host::HostAnswer answer;
        {
            cap::Record r(lb::Op::Cap_IDirect3D9_CheckDeviceType, 0, 24);
            r.put(adapter);
            r.put(type);
            r.put(adapterFormat);
            r.put(backBufferFormat);
            r.put(windowed);
            r.put(hr);
            ask(r, real_ != nullptr, hr);
        }
        answer.take(&hr);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Direct3D9Proxy::CheckDeviceFormat(UINT adapter, D3DDEVTYPE type, D3DFORMAT adapterFormat,
                                                            DWORD usage, D3DRESOURCETYPE resource, D3DFORMAT format)
{
    countCall(kIdx_CheckDeviceFormat);
    HRESULT hr = real_ ? real_->CheckDeviceFormat(adapter, type, adapterFormat, usage, resource, format) : D3DERR_NOTAVAILABLE;
    if (Recording rec; rec) {
        host::HostAnswer answer;
        {
            cap::Record r(lb::Op::Cap_IDirect3D9_CheckDeviceFormat, 0, 28);
            r.put(adapter);
            r.put(type);
            r.put(adapterFormat);
            r.put(usage);
            r.put(resource);
            r.put(format);
            r.put(hr);
            ask(r, real_ != nullptr, hr);
            if (vendorFormat(format)) {
                char note[128];
                snprintf(note, sizeof note, "(%s, usage 0x%lX, %s)", fourcc(format).c_str(), usage,
                         resourceName(resource));
                r.note(note);
            }
        }
        answer.take(&hr);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Direct3D9Proxy::CheckDeviceMultiSampleType(UINT adapter, D3DDEVTYPE type,
                                                                     D3DFORMAT surfaceFormat, BOOL windowed,
                                                                     D3DMULTISAMPLE_TYPE samples, DWORD* qualityLevels)
{
    countCall(kIdx_CheckDeviceMultiSampleType);
    DWORD q = 0;
    HRESULT hr =
        real_ ? real_->CheckDeviceMultiSampleType(adapter, type, surfaceFormat, windowed, samples, qualityLevels ? &q : nullptr) : D3DERR_NOTAVAILABLE;
    if (Recording rec; rec) {
        host::HostAnswer answer;
        {
            cap::Record r(lb::Op::Cap_IDirect3D9_CheckDeviceMultiSampleType, 0, 28);
            r.put(adapter);
            r.put(type);
            r.put(surfaceFormat);
            r.put(windowed);
            r.put(samples);
            r.put(word(qualityLevels));
            r.put(hr);
            ask(r, real_ != nullptr, hr, qualityLevels ? &q : nullptr, sizeof q);
        }
        answer.take(&hr, qualityLevels ? &q : nullptr, sizeof q);
    }
    if (qualityLevels && SUCCEEDED(hr)) *qualityLevels = q;
    return hr;
}

HRESULT STDMETHODCALLTYPE Direct3D9Proxy::CheckDepthStencilMatch(UINT adapter, D3DDEVTYPE type,
                                                                 D3DFORMAT adapterFormat, D3DFORMAT renderTargetFormat,
                                                                 D3DFORMAT depthStencilFormat)
{
    countCall(kIdx_CheckDepthStencilMatch);
    HRESULT hr =
        real_ ? real_->CheckDepthStencilMatch(adapter, type, adapterFormat, renderTargetFormat, depthStencilFormat) : D3DERR_NOTAVAILABLE;
    if (Recording rec; rec) {
        host::HostAnswer answer;
        {
            cap::Record r(lb::Op::Cap_IDirect3D9_CheckDepthStencilMatch, 0, 24);
            r.put(adapter);
            r.put(type);
            r.put(adapterFormat);
            r.put(renderTargetFormat);
            r.put(depthStencilFormat);
            r.put(hr);
            ask(r, real_ != nullptr, hr);
        }
        answer.take(&hr);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Direct3D9Proxy::CheckDeviceFormatConversion(UINT adapter, D3DDEVTYPE type,
                                                                      D3DFORMAT sourceFormat, D3DFORMAT targetFormat)
{
    countCall(kIdx_CheckDeviceFormatConversion);
    HRESULT hr = real_ ? real_->CheckDeviceFormatConversion(adapter, type, sourceFormat, targetFormat) : D3DERR_NOTAVAILABLE;
    if (Recording rec; rec) {
        host::HostAnswer answer;
        {
            cap::Record r(lb::Op::Cap_IDirect3D9_CheckDeviceFormatConversion, 0, 20);
            r.put(adapter);
            r.put(type);
            r.put(sourceFormat);
            r.put(targetFormat);
            r.put(hr);
            ask(r, real_ != nullptr, hr);
        }
        answer.take(&hr);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Direct3D9Proxy::GetDeviceCaps(UINT adapter, D3DDEVTYPE type, D3DCAPS9* out)
{
    countCall(kIdx_GetDeviceCaps);
    D3DCAPS9 caps{};
    HRESULT hr = real_ ? real_->GetDeviceCaps(adapter, type, out ? &caps : nullptr) : D3DERR_NOTAVAILABLE;
    if (Recording rec; rec) {
        host::HostAnswer answer;
        {
            cap::Record r(lb::Op::Cap_IDirect3D9_GetDeviceCaps, 0, 16);
            r.put(adapter);
            r.put(type);
            r.put(word(out));
            r.put(hr);
            ask(r, real_ != nullptr, hr, out ? &caps : nullptr, sizeof caps);
        }
        answer.take(&hr, out ? &caps : nullptr, sizeof caps);
    }
    if (out && SUCCEEDED(hr)) *out = caps;
    return hr;
}

HMONITOR STDMETHODCALLTYPE Direct3D9Proxy::GetAdapterMonitor(UINT adapter)
{
    countCall(kIdx_GetAdapterMonitor);
    HMONITOR m = real_ ? real_->GetAdapterMonitor(adapter) : HMONITOR{};
    if (Recording rec; rec) {
        // Monitor handles are the same in every process: the 32-bit value is compared.
        const auto v = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(m));
        host::HostAnswer answer;
        {
            cap::Record r(lb::Op::Cap_IDirect3D9_GetAdapterMonitor, 0, 8);
            r.put(adapter);
            r.put(v);
            ask(r, real_ != nullptr, D3D_OK, &v, sizeof v);
        }
        HRESULT hr = D3D_OK;
        uint32_t host = v;
        if (answer.take(&hr, &host, sizeof host)) m = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(host));
    }
    return m;
}

}  // namespace proxy
