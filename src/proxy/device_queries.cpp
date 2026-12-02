// The device's own queries (step 4b, no DXVK in the game): caps, display
// mode, cooperative level, texture memory, swap-chain count and creation
// parameters. Like IDirect3D9's (adapter.cpp), each still goes to the game's
// own DXVK; when streaming to the render host it's also recorded
// (Cap_IDirect3DDevice9_*, protocol.h), the host runs it on its device, and
// the game checks the host's answer against its own (host.h). With the host's
// answers (4c part 3, host::answers()), the game gets the host's answer.
//
// GetCreationParameters is answered on the game side, from what the game
// passed to CreateDevice: with Host=present the real device sits on our
// hidden window (and the host's device has its own focus window and flags),
// so neither DXVK can tell the game what it asked for. The game's DXVK is
// still asked, and anything but the focus window must agree.
//
// They're rare (GTA IV asks for caps, the display mode and the creation
// parameters at startup), so each is a sync call that flushes first.

#include <cstdio>

#include "host.h"
#include "proxy.h"

namespace proxy {
namespace {

uint32_t word(const void* p) { return p ? 1u : 0u; }

}  // namespace

HRESULT STDMETHODCALLTYPE Device9Proxy::TestCooperativeLevel()
{
    countCall(kIdx_TestCooperativeLevel);
    lb::SyncScope sync;
    if (sync.active()) countSync(kIdx_TestCooperativeLevel);
    const HRESULT hr = real_->TestCooperativeLevel();
    HRESULT result = hr;
    if (sync.active() && cap::queriesToHost()) {
        host::HostAnswer answer;
        {
            cap::Record r(lb::Op::Cap_IDirect3DDevice9_TestCooperativeLevel, handle_, 4);
            r.put(hr);
            r.reply(hr);
        }
        answer.take(&result);
    }
    return result;
}

UINT STDMETHODCALLTYPE Device9Proxy::GetAvailableTextureMem()
{
    countCall(kIdx_GetAvailableTextureMem);
    lb::SyncScope sync;
    if (sync.active()) countSync(kIdx_GetAvailableTextureMem);
    const UINT n = real_->GetAvailableTextureMem();
    UINT result = n;
    if (sync.active() && cap::queriesToHost()) {
        host::HostAnswer answer;
        {
            cap::Record r(lb::Op::Cap_IDirect3DDevice9_GetAvailableTextureMem, handle_, 4);
            r.put(n);
            r.reply(D3D_OK, &n, sizeof n);
        }
        HRESULT hr = D3D_OK;
        answer.take(&hr, &result, sizeof result);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE Device9Proxy::GetDeviceCaps(D3DCAPS9* out)
{
    countCall(kIdx_GetDeviceCaps);
    lb::SyncScope sync;
    if (sync.active()) countSync(kIdx_GetDeviceCaps);
    D3DCAPS9 caps{};
    HRESULT hr = real_->GetDeviceCaps(out ? &caps : nullptr);
    if (sync.active() && cap::queriesToHost()) {
        host::HostAnswer answer;
        {
            cap::Record r(lb::Op::Cap_IDirect3DDevice9_GetDeviceCaps, handle_, 8);
            r.put(word(out));
            r.put(hr);
            r.reply(hr, out ? &caps : nullptr, sizeof caps);
        }
        answer.take(&hr, out ? &caps : nullptr, sizeof caps);
    }
    if (out && SUCCEEDED(hr)) *out = caps;
    return hr;
}

HRESULT STDMETHODCALLTYPE Device9Proxy::GetDisplayMode(UINT swapChain, D3DDISPLAYMODE* out)
{
    countCall(kIdx_GetDisplayMode);
    lb::SyncScope sync;
    if (sync.active()) countSync(kIdx_GetDisplayMode);
    D3DDISPLAYMODE m{};
    HRESULT hr = real_->GetDisplayMode(swapChain, out ? &m : nullptr);
    if (sync.active() && cap::queriesToHost()) {
        host::HostAnswer answer;
        {
            cap::Record r(lb::Op::Cap_IDirect3DDevice9_GetDisplayMode, handle_, 12);
            r.put(swapChain);
            r.put(word(out));
            r.put(hr);
            r.reply(hr, out ? &m : nullptr, sizeof m);
            if (SUCCEEDED(hr) && out) {
                char note[96];
                snprintf(note, sizeof note, "(swap chain %u: %ux%u@%u, format %d)", swapChain, m.Width, m.Height,
                         m.RefreshRate, m.Format);
                r.note(note);
            }
        }
        answer.take(&hr, out ? &m : nullptr, sizeof m);
    }
    if (out && SUCCEEDED(hr)) *out = m;
    return hr;
}

UINT STDMETHODCALLTYPE Device9Proxy::GetNumberOfSwapChains()
{
    countCall(kIdx_GetNumberOfSwapChains);
    lb::SyncScope sync;
    if (sync.active()) countSync(kIdx_GetNumberOfSwapChains);
    const UINT n = real_->GetNumberOfSwapChains();
    UINT result = n;
    if (sync.active() && cap::queriesToHost()) {
        host::HostAnswer answer;
        {
            cap::Record r(lb::Op::Cap_IDirect3DDevice9_GetNumberOfSwapChains, handle_, 4);
            r.put(n);
            r.reply(D3D_OK, &n, sizeof n);
        }
        HRESULT hr = D3D_OK;
        answer.take(&hr, &result, sizeof result);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE Device9Proxy::GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS* out)
{
    countCall(kIdx_GetCreationParameters);
    if (!out) return D3DERR_INVALIDCALL;
    // The game's DXVK, for the check. Not a sync call in the out-of-process
    // version: the answer is ours.
    D3DDEVICE_CREATION_PARAMETERS real{};
    HRESULT hr;
    {
        lb::SyncScope sync;
        hr = real_->GetCreationParameters(&real);
    }
    static unsigned logged = 0;
    if (SUCCEEDED(hr) && logged < 5) {
        const bool focusOurs = hidden_ && real.hFocusWindow == hidden_;
        const bool same = real.AdapterOrdinal == created_.AdapterOrdinal && real.DeviceType == created_.DeviceType &&
                          real.BehaviorFlags == created_.BehaviorFlags &&
                          (real.hFocusWindow == created_.hFocusWindow || focusOurs);
        if (!same) {
            ++logged;
            log("device mismatch: GetCreationParameters: the game asked for adapter %u, type %d, focus %p, flags "
                "0x%lX; its DXVK says adapter %u, type %d, focus %p, flags 0x%lX. The game gets what it asked for",
                created_.AdapterOrdinal, created_.DeviceType, static_cast<void*>(created_.hFocusWindow),
                created_.BehaviorFlags, real.AdapterOrdinal, real.DeviceType, static_cast<void*>(real.hFocusWindow),
                real.BehaviorFlags);
        } else if (focusOurs && !logged) {
            ++logged;
            log("device: GetCreationParameters: the game gets its own focus window %p (its DXVK's device is on our "
                "hidden window %p)",
                static_cast<void*>(created_.hFocusWindow), static_cast<void*>(hidden_));
        }
    }
    *out = created_;
    return D3D_OK;
}

}  // namespace proxy
