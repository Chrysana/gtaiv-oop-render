// proxytest: a 32-bit D3D9 program for testing the proxy outside the game.
//   proxytest.exe <path\to\proxy\vulkan.dll> [seconds]
// Loads the proxy explicitly (as FusionFix's switcher does), creates a
// windowed device, and checks the wrapping rules: object identity, parent and
// child links, locks, draws, queries, state blocks, render targets, a Reset,
// swap-chain Present and clean release. Prints PASS/FAIL per check; the exit
// code is the number of failures.
//
// It opens a visible window: never run it while the game is running.

#include <windows.h>
#include <d3d9.h>

#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>

static int g_failures = 0;
#define CHECK(cond, what)                                                       \
    do {                                                                        \
        const bool ok_ = (cond);                                                \
        std::printf("%s  %s\n", ok_ ? "PASS" : "FAIL", what);                   \
        if (!ok_) ++g_failures;                                                 \
    } while (0)

static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

#ifndef PW_RENDERFULLCONTENT
#define PW_RENDERFULLCONTENT 0x00000002
#endif

// Whether the window shows a frame of the render loop: its clear colour
// (green 32, blue 64) near the top right, where no triangle is. Read through
// PrintWindow, which gets the window's own content even if it's covered.
// With Host=present, that content comes from the render host.
static bool windowShowsFrame(HWND w)
{
    RECT rc{};
    GetClientRect(w, &rc);
    if (rc.right < 64 || rc.bottom < 64) return false;
    HDC wdc = GetDC(w);
    HDC mem = CreateCompatibleDC(wdc);
    HBITMAP bmp = CreateCompatibleBitmap(wdc, rc.right, rc.bottom);
    HGDIOBJ old = SelectObject(mem, bmp);
    const BOOL printed = PrintWindow(w, mem, PW_CLIENTONLY | PW_RENDERFULLCONTENT);
    const COLORREF c = GetPixel(mem, rc.right - 20, 10);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(w, wdc);
    if (!printed || c == CLR_INVALID) return false;
    const int g = GetGValue(c), b = GetBValue(c);
    return g >= 24 && g <= 40 && b >= 56 && b <= 72;
}

struct Vertex {
    float x, y, z, rhw;
    DWORD color;
};
static const DWORD kFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE;

// A proxy setting as the proxy reads it: the environment variable, else
// D3D9Proxy.ini [Proxy] next to the proxy DLL.
static std::wstring proxySetting(const wchar_t* dll, const wchar_t* env, const wchar_t* key)
{
    wchar_t v[64] = L"";
    if (GetEnvironmentVariableW(env, v, _countof(v))) return v;
    wchar_t full[MAX_PATH * 2] = L"";
    GetFullPathNameW(dll, _countof(full), full, nullptr);
    std::wstring ini = full;
    ini = ini.substr(0, ini.find_last_of(L"\\/") + 1) + L"D3D9Proxy.ini";
    GetPrivateProfileStringW(L"Proxy", key, L"", v, _countof(v), ini.c_str());
    return v;
}

template <class T>
static void release(T*& p)
{
    if (p) p->Release();
    p = nullptr;
}

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2) {
        std::fputs("usage: proxytest <proxy vulkan.dll> [seconds]\n", stderr);
        return 2;
    }
    const int seconds = argc > 2 ? _wtoi(argv[2]) : 3;
    // The proxy's settings, as the proxy decides them (environment, then its ini).
    // D3D9PROXY_TEST_NO_HOST=1: the render host is set up to fail its start
    // (milestone 5a), so the proxy falls back to pass-through whatever the mode.
    wchar_t noHost[4] = L"";
    GetEnvironmentVariableW(L"D3D9PROXY_TEST_NO_HOST", noHost, _countof(noHost));
    const bool loopback = _wcsicmp(proxySetting(argv[1], L"D3D9PROXY_MODE", L"Mode").c_str(), L"loopback") == 0 &&
                          _wtoi(noHost) == 0;
    if (_wtoi(noHost)) std::printf("note  the render host won't start: expecting pass-through\n");
    // No-draw (Host=present, GameDraws=0): the proxy's own DXVK doesn't draw, so
    // reading pixels back would find nothing; only the render host draws.
    const bool noDraw = loopback && proxySetting(argv[1], L"D3D9PROXY_GAME_DRAWS", L"GameDraws") == L"0";
    // No DXVK in this process (GameDxvk=0, step 4c part 4b; with no-draw only):
    // the proxy and the render host answer everything. Calls GTA IV never
    // makes, which would need DXVK to answer (read-only locks, volume locks,
    // GetType, GetDataSize, GetStreamSourceFreq), are left out.
    const bool noDxvk = noDraw && proxySetting(argv[1], L"D3D9PROXY_GAME_DXVK", L"GameDxvk") == L"0";
    if (noDxvk) std::printf("note  no DXVK: skipping read-only locks and the getters GTA IV never calls\n");
    // D3D9PROXY_TEST_FULLSCREEN=<Hz>: ask for fullscreen at that rate, as the
    // game without FusionFix does. Only with Host=present, where the proxy
    // keeps the real device windowed: never a real mode change on the bench.
    wchar_t fsHz[8] = L"";
    GetEnvironmentVariableW(L"D3D9PROXY_TEST_FULLSCREEN", fsHz, _countof(fsHz));
    const bool presenting = _wcsicmp(proxySetting(argv[1], L"D3D9PROXY_HOST", L"Host").c_str(), L"present") == 0;
    const UINT fullscreenHz = loopback && presenting ? _wtoi(fsHz) : 0;

    WNDCLASSW wc{};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"proxytest";
    RegisterClassW(&wc);
    HWND window = CreateWindowW(L"proxytest", L"D3D9 proxy test", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 640,
                                480, nullptr, nullptr, wc.hInstance, nullptr);

    HMODULE dll = LoadLibraryW(argv[1]);
    if (!dll) {
        std::printf("FAIL  LoadLibrary(proxy): %lu\n", GetLastError());
        return 1;
    }
    using CreateFn = IDirect3D9*(WINAPI*)(UINT);
    auto create = reinterpret_cast<CreateFn>(GetProcAddress(dll, "Direct3DCreate9"));
    IDirect3D9* d3d = create ? create(D3D_SDK_VERSION) : nullptr;
    CHECK(d3d != nullptr, "Direct3DCreate9");
    if (!d3d) return 1;

    // --- DXVK's Vulkan interop on IDirect3D9, as SISCO asks for it (1c). With
    // the default Interop=log the proxy hands out a logging wrapper, with
    // Interop=stub an object of its own with no Vulkan handles. Either way its
    // other interfaces are the IDirect3D9 wrapper's, never the real object's.
    {
        char interopMode[16] = "";
        GetEnvironmentVariableA("D3D9PROXY_INTEROP", interopMode, sizeof interopMode);
        const bool stub = _stricmp(interopMode, "stub") == 0 || noDxvk;  // no DXVK: the stub, whatever the mode
        struct __declspec(novtable) IInterop : IUnknown {
            virtual void STDMETHODCALLTYPE GetInstanceHandle(void** instance) = 0;
            virtual void STDMETHODCALLTYPE GetPhysicalDeviceHandle(UINT adapter, void** physicalDevice) = 0;
        };
        const GUID iidInterop = {0x3461a81b, 0xce41, 0x485b, {0xb6, 0xb5, 0xfc, 0xf0, 0x8b, 0xa6, 0xa6, 0xbd}};
        const ULONG refsBefore = (d3d->AddRef(), d3d->Release());
        IInterop* interop = nullptr;
        if (SUCCEEDED(d3d->QueryInterface(iidInterop, reinterpret_cast<void**>(&interop))) && interop) {
            void* instance = reinterpret_cast<void*>(1);  // must be overwritten
            void* physical = reinterpret_cast<void*>(1);
            interop->GetInstanceHandle(&instance);
            interop->GetPhysicalDeviceHandle(D3DADAPTER_DEFAULT, &physical);
            if (stub)
                CHECK(!instance && !physical, "DXVK interop (stub): no Vulkan handles");
            else
                CHECK(instance && physical, "DXVK interop: Vulkan instance and physical device handles");
            IDirect3D9* back = nullptr;
            interop->QueryInterface(IID_IDirect3D9, reinterpret_cast<void**>(&back));
            CHECK(back == d3d, "DXVK interop: its IDirect3D9 is the wrapper");
            release(back);
            interop->Release();
            CHECK((d3d->AddRef(), d3d->Release()) == refsBefore, "DXVK interop: released, IDirect3D9 count back");
        } else {
            std::printf("note  no DXVK interop interface (not DXVK, or Interop=refuse)\n");
        }
    }

    // --- IDirect3D9's queries, as GTA IV makes them (step 4: with the render
    // host, each is also answered by the host and checked against these).
    {
        const UINT adapters = d3d->GetAdapterCount();
        CHECK(adapters >= 1, "GetAdapterCount");
        D3DADAPTER_IDENTIFIER9 id{};
        CHECK(SUCCEEDED(d3d->GetAdapterIdentifier(D3DADAPTER_DEFAULT, 0, &id)) && id.VendorId != 0,
              "GetAdapterIdentifier");
        const UINT modes = d3d->GetAdapterModeCount(D3DADAPTER_DEFAULT, D3DFMT_X8R8G8B8);
        bool allModes = modes > 0;
        for (UINT i = 0; i < modes; ++i) {
            D3DDISPLAYMODE m{};
            allModes = allModes && SUCCEEDED(d3d->EnumAdapterModes(D3DADAPTER_DEFAULT, D3DFMT_X8R8G8B8, i, &m)) &&
                       m.Width && m.Height;
        }
        CHECK(allModes, "GetAdapterModeCount and EnumAdapterModes");
        D3DDISPLAYMODE desktop{};
        CHECK(SUCCEEDED(d3d->GetAdapterDisplayMode(D3DADAPTER_DEFAULT, &desktop)) && desktop.Width,
              "GetAdapterDisplayMode");
        CHECK(SUCCEEDED(d3d->CheckDeviceType(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, desktop.Format, D3DFMT_X8R8G8B8, TRUE)),
              "CheckDeviceType");
        // Whatever the answers: plain formats, and the vendor depth formats
        // GTA IV asks about (DF16 and DF24 depend on dxvk.conf's supportDFFormats).
        const D3DFORMAT kVendor[] = {static_cast<D3DFORMAT>(MAKEFOURCC('D', 'F', '1', '6')),
                                     static_cast<D3DFORMAT>(MAKEFOURCC('D', 'F', '2', '4')),
                                     static_cast<D3DFORMAT>(MAKEFOURCC('I', 'N', 'T', 'Z')),
                                     static_cast<D3DFORMAT>(MAKEFOURCC('N', 'U', 'L', 'L'))};
        for (D3DFORMAT f : kVendor)
            d3d->CheckDeviceFormat(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, desktop.Format, D3DUSAGE_DEPTHSTENCIL,
                                   D3DRTYPE_TEXTURE, f);
        CHECK(SUCCEEDED(d3d->CheckDeviceFormat(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, desktop.Format,
                                               D3DUSAGE_RENDERTARGET, D3DRTYPE_TEXTURE, D3DFMT_A16B16G16R16F)),
              "CheckDeviceFormat");
        DWORD quality = 0;
        d3d->CheckDeviceMultiSampleType(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, TRUE,
                                        D3DMULTISAMPLE_4_SAMPLES, &quality);
        CHECK(SUCCEEDED(d3d->CheckDepthStencilMatch(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, desktop.Format,
                                                    D3DFMT_X8R8G8B8, D3DFMT_D24S8)),
              "CheckDepthStencilMatch");
        d3d->CheckDeviceFormatConversion(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, D3DFMT_A8R8G8B8);
        D3DCAPS9 caps{};
        CHECK(SUCCEEDED(d3d->GetDeviceCaps(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, &caps)) && caps.MaxTextureWidth,
              "GetDeviceCaps");
        CHECK(d3d->GetAdapterMonitor(D3DADAPTER_DEFAULT) != nullptr, "GetAdapterMonitor");
    }

    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.hDeviceWindow = window;
    pp.EnableAutoDepthStencil = TRUE;
    pp.AutoDepthStencilFormat = D3DFMT_D24S8;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    if (fullscreenHz) {
        pp.Windowed = FALSE;
        pp.BackBufferWidth = 640;
        pp.BackBufferHeight = 480;
        pp.FullScreen_RefreshRateInHz = fullscreenHz;
    }
    IDirect3DDevice9* dev = nullptr;
    // GTA IV's first try: a pure device without a vertex processing flag,
    // which fails. With the render host, the host tries it too.
    HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
                                   D3DCREATE_PUREDEVICE | D3DCREATE_MULTITHREADED, &pp, &dev);
    CHECK(FAILED(hr) && !dev, "CreateDevice without a vertex processing flag fails");
    if (dev) release(dev);
    hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING |
                           D3DCREATE_MULTITHREADED, &pp, &dev);
    CHECK(SUCCEEDED(hr), "CreateDevice");
    if (FAILED(hr)) return 1;
    if (fullscreenHz) {
        // Present borderless: the window covers its monitor, with no frame.
        MONITORINFO mi{};
        mi.cbSize = sizeof mi;
        GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY), &mi);
        RECT wr{};
        GetWindowRect(window, &wr);
        const LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE);
        CHECK((style & WS_POPUP) && !(style & WS_CAPTION) && EqualRect(&wr, &mi.rcMonitor),
              "fullscreen asked for: the window is borderless over its monitor");
    }

    // --- a short-lived second device, as GTA IV makes at startup (its own
    // IDirect3D9, software vertex processing), released right away. A capture
    // must keep recording the first device.
    {
        IDirect3D9* d3d2 = create(D3D_SDK_VERSION);
        D3DPRESENT_PARAMETERS pp2 = pp;
        pp2.EnableAutoDepthStencil = FALSE;
        IDirect3DDevice9* probe = nullptr;
        const HRESULT hr2 = d3d2 ? d3d2->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
                                                      D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp2, &probe)
                                 : E_FAIL;
        const ULONG probeLeft = probe ? probe->Release() : 1;
        const ULONG d3d2Left = d3d2 ? d3d2->Release() : 1;
        CHECK(SUCCEEDED(hr2) && probeLeft == 0 && d3d2Left == 0,
              "a second device on its own IDirect3D9, created and released");
    }

    // --- the device's own queries (step 4b: the render host answers them too)
    {
        const HRESULT coop = dev->TestCooperativeLevel();
        CHECK(coop == D3D_OK, "TestCooperativeLevel");
        CHECK(dev->GetAvailableTextureMem() > 0, "GetAvailableTextureMem");
        D3DCAPS9 devCaps{}, adapterCaps{};
        d3d->GetDeviceCaps(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, &adapterCaps);
        CHECK(SUCCEEDED(dev->GetDeviceCaps(&devCaps)) && devCaps.MaxTextureWidth == adapterCaps.MaxTextureWidth &&
                  devCaps.PixelShaderVersion == adapterCaps.PixelShaderVersion,
              "Device::GetDeviceCaps agrees with IDirect3D9's");
        D3DDISPLAYMODE mode{};
        CHECK(SUCCEEDED(dev->GetDisplayMode(0, &mode)) && mode.Width && mode.Height, "Device::GetDisplayMode");
        CHECK(dev->GetNumberOfSwapChains() == 1, "GetNumberOfSwapChains");
        // With Host=present the real device's focus window is the proxy's
        // hidden one: the program still gets back what it passed.
        D3DDEVICE_CREATION_PARAMETERS cp{};
        CHECK(SUCCEEDED(dev->GetCreationParameters(&cp)) && cp.hFocusWindow == window &&
                  cp.AdapterOrdinal == D3DADAPTER_DEFAULT && cp.DeviceType == D3DDEVTYPE_HAL &&
                  cp.BehaviorFlags == (D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED),
              "GetCreationParameters: what CreateDevice was given");
    }

    // --- the state a device starts with, and has again after a Reset (step 4c
    // part 4a: the proxy sets its shadow to DXVK's defaults with no call to
    // DXVK). Every getter is read; in verify mode each answer is also checked
    // against DXVK's. Shaders, the declaration and the FVF survive a Reset.
    const auto checkDefaults = [&](const char* when, bool atCreate) {
        char what[200];
        const auto say = [&](const char* s) {
            std::snprintf(what, sizeof what, "%s: %s", when, s);
            return what;
        };
        bool ok = true;
        DWORD v = 0;
        for (DWORD s = 0; s <= 260; ++s) {
            v = 0xDEADBEEF;
            const HRESULT h = dev->GetRenderState(static_cast<D3DRENDERSTATETYPE>(s), &v);
            const bool invalid = s > 255 || (s > 0 && s < 7);
            if (invalid ? h != D3DERR_INVALIDCALL : h != D3D_OK) ok = false;
            if (!invalid && (s == 0 || s > D3DRS_BLENDOPALPHA) && v != 0) ok = false;
        }
        CHECK(ok, say("GetRenderState 0-260: 1-6 and above 255 fail, 0 and 210-255 read 0"));
        const auto rs = [&](D3DRENDERSTATETYPE s) {
            DWORD x = 0xDEADBEEF;
            dev->GetRenderState(s, &x);
            return x;
        };
        CHECK(rs(D3DRS_ZENABLE) == D3DZB_TRUE && rs(D3DRS_CULLMODE) == D3DCULL_CCW && rs(D3DRS_LIGHTING) == TRUE &&
                  rs(D3DRS_COLORWRITEENABLE) == 0xF && rs(D3DRS_ALPHAREF) == 0 && rs(D3DRS_SRCBLEND) == D3DBLEND_ONE &&
                  rs(D3DRS_ZFUNC) == D3DCMP_LESSEQUAL && rs(D3DRS_STENCILMASK) == 0xFFFFFFFF,
              say("render states: DXVK's defaults (z on with the auto depth stencil, cull CCW, lighting on)"));
        ok = true;
        for (DWORD st = 0; st < 8; ++st)
            for (DWORD t = 1; t <= D3DTSS_CONSTANT; ++t)
                if (FAILED(dev->GetTextureStageState(st, static_cast<D3DTEXTURESTAGESTATETYPE>(t), &v))) ok = false;
        const auto tss = [&](DWORD st, D3DTEXTURESTAGESTATETYPE t) {
            DWORD x = 0xDEADBEEF;
            dev->GetTextureStageState(st, t, &x);
            return x;
        };
        CHECK(ok && tss(0, D3DTSS_COLOROP) == D3DTOP_MODULATE && tss(1, D3DTSS_COLOROP) == D3DTOP_DISABLE &&
                  tss(0, D3DTSS_ALPHAOP) == D3DTOP_SELECTARG1 && tss(3, D3DTSS_TEXCOORDINDEX) == 3 &&
                  tss(2, D3DTSS_COLORARG1) == D3DTA_TEXTURE,
              say("texture stage states: DXVK's defaults"));
        ok = true;
        const DWORD samplers[] = {0, 1, 7, 15, D3DDMAPSAMPLER, D3DVERTEXTEXTURESAMPLER0, D3DVERTEXTEXTURESAMPLER3};
        for (DWORD s : samplers) {
            for (DWORD t = 1; t <= D3DSAMP_DMAPOFFSET; ++t)
                if (FAILED(dev->GetSamplerState(s, static_cast<D3DSAMPLERSTATETYPE>(t), &v))) ok = false;
            DWORD u = 0, mag = 0, mip = 1, aniso = 0;
            dev->GetSamplerState(s, D3DSAMP_ADDRESSU, &u);
            dev->GetSamplerState(s, D3DSAMP_MAGFILTER, &mag);
            dev->GetSamplerState(s, D3DSAMP_MIPFILTER, &mip);
            dev->GetSamplerState(s, D3DSAMP_MAXANISOTROPY, &aniso);
            if (u != D3DTADDRESS_WRAP || mag != D3DTEXF_POINT || mip != D3DTEXF_NONE || aniso != 1) ok = false;
            IDirect3DBaseTexture9* t = reinterpret_cast<IDirect3DBaseTexture9*>(1);
            if (FAILED(dev->GetTexture(s, &t)) || t) ok = false;
            if (t && t != reinterpret_cast<IDirect3DBaseTexture9*>(1)) t->Release();
        }
        CHECK(ok, say("samplers: wrap, point, no mips, anisotropy 1, no texture"));
        {
            // A sampler D3D9 doesn't have (16): DXVK reads 0 and no texture.
            DWORD bad = 0xDEADBEEF;
            IDirect3DBaseTexture9* t = reinterpret_cast<IDirect3DBaseTexture9*>(1);
            const HRESULT h1 = dev->GetSamplerState(16, D3DSAMP_ADDRESSU, &bad), h2 = dev->GetTexture(16, &t);
            CHECK(h1 == D3D_OK && bad == 0 && h2 == D3D_OK && !t, say("sampler 16: reads 0 and no texture"));
        }
        IDirect3DSurface9 *rt = nullptr, *bb = nullptr, *ds = nullptr;
        dev->GetRenderTarget(0, &rt);
        dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
        dev->GetDepthStencilSurface(&ds);
        D3DSURFACE_DESC bd{}, dd{};
        if (bb) bb->GetDesc(&bd);
        if (ds) ds->GetDesc(&dd);
        CHECK(rt && rt == bb && bd.Usage == D3DUSAGE_RENDERTARGET && bd.Pool == D3DPOOL_DEFAULT && bd.Width &&
                  bd.Format == pp.BackBufferFormat,
              say("render target 0 is back buffer 0, described as DXVK does"));
        CHECK(ds && dd.Usage == D3DUSAGE_DEPTHSTENCIL && dd.Format == pp.AutoDepthStencilFormat &&
                  dd.Width == bd.Width && dd.Height == bd.Height,
              say("the auto depth stencil is the depth surface, the back buffer's size"));
        ok = true;
        for (DWORD i = 1; i < 4; ++i) {
            IDirect3DSurface9* none = nullptr;
            if (dev->GetRenderTarget(i, &none) != D3DERR_NOTFOUND || none) ok = false;
            release(none);
        }
        CHECK(ok, say("render targets 1-3: not found"));
        release(rt);
        release(bb);
        release(ds);
        D3DVIEWPORT9 vp{};
        RECT sr{};
        dev->GetViewport(&vp);
        dev->GetScissorRect(&sr);
        CHECK(vp.X == 0 && vp.Y == 0 && vp.Width == bd.Width && vp.Height == bd.Height && vp.MinZ == 0.0f &&
                  vp.MaxZ == 1.0f && sr.left == 0 && sr.top == 0 && sr.right == LONG(bd.Width) &&
                  sr.bottom == LONG(bd.Height),
              say("viewport and scissor: the back buffer"));
        ok = true;
        for (UINT i = 0; i < 16; ++i) {
            IDirect3DVertexBuffer9* sb = nullptr;
            UINT off = 1, stride = 1;
            dev->GetStreamSource(i, &sb, &off, &stride);
            if (sb) {
                ok = false;
                sb->Release();
            }
            UINT div = 0;
            if (!noDxvk) dev->GetStreamSourceFreq(i, &div);
            if (div != 1 && !noDxvk) ok = false;
        }
        IDirect3DIndexBuffer9* ib0 = nullptr;
        dev->GetIndices(&ib0);
        if (ib0) {
            ok = false;
            ib0->Release();
        }
        CHECK(ok, say("no streams (frequency 1) and no indices"));
        // Shaders, declaration and FVF: none at creation; a Reset leaves them.
        IDirect3DVertexShader9* vs = nullptr;
        IDirect3DPixelShader9* ps = nullptr;
        IDirect3DVertexDeclaration9* vd = nullptr;
        DWORD fvf = 0xDEADBEEF;
        dev->GetVertexShader(&vs);
        dev->GetPixelShader(&ps);
        // (After the Reset an FVF is set: DXVK then gives its own declaration
        // for it, Windows' D3D9 none, and the x64 replay would differ.)
        if (atCreate) dev->GetVertexDeclaration(&vd);
        dev->GetFVF(&fvf);
        if (atCreate) CHECK(!vs && !ps && !vd && fvf == 0, say("no shaders, declaration or FVF"));
        release(vs);
        release(ps);
        release(vd);
    };
    checkDefaults("after CreateDevice", true);

    // --- the device's count: DXVK counts each object the program holds once
    // (part 4a: the proxy counts on the game side, from the same rule).
    {
        const auto count = [&] {
            dev->AddRef();
            return dev->Release();
        };
        const ULONG base = count();
        IDirect3DTexture9* t = nullptr;
        dev->CreateTexture(16, 16, 2, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &t, nullptr);
        const ULONG withTex = count();
        IDirect3DSurface9 *l0 = nullptr, *l1 = nullptr;
        if (t) {
            t->GetSurfaceLevel(0, &l0);
            t->GetSurfaceLevel(1, &l1);
        }
        const ULONG withLevels = count();
        IDirect3DSwapChain9* sc = nullptr;
        dev->GetSwapChain(0, &sc);
        const ULONG withChain = count();
        IDirect3DSurface9* bb = nullptr;
        if (sc) sc->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &bb);
        const ULONG withBb = count();
        release(bb);
        release(sc);
        release(t);
        const ULONG levelsOnly = count();  // the levels keep their texture
        release(l0);
        release(l1);
        const ULONG after = count();
        std::printf("      device count: %lu, texture %lu, levels %lu, swap chain %lu, back buffer %lu, "
                    "levels only %lu, after %lu\n",
                    base, withTex, withLevels, withChain, withBb, levelsOnly, after);
        CHECK(withTex == base + 1 && withLevels == base + 1 && withChain == base + 2 && withBb == base + 3 &&
                  levelsOnly == base + 1 && after == base,
              "device count: one per object held (a texture and its levels count once)");
    }

    // --- query and state-block creates, as DXVK answers them (part 4a: on the
    // game side, with no call to DXVK)
    {
        IDirect3DQuery9* q = reinterpret_cast<IDirect3DQuery9*>(1);
        CHECK(dev->CreateQuery(D3DQUERYTYPE_OCCLUSION, nullptr) == D3D_OK &&
                  dev->CreateQuery(D3DQUERYTYPE_TIMESTAMPFREQ, nullptr) == D3D_OK &&
                  dev->CreateQuery(D3DQUERYTYPE_VERTEXSTATS, nullptr) == D3DERR_NOTAVAILABLE &&
                  dev->CreateQuery(D3DQUERYTYPE_PIPELINETIMINGS, &q) == D3DERR_NOTAVAILABLE &&
                  q == reinterpret_cast<IDirect3DQuery9*>(1),
              "CreateQuery: support checks, and a type DXVK lacks leaves the pointer alone");
        q = nullptr;
        // (Occlusion: the x64 replay through Windows' D3D9 may not have timestamps.)
        const HRESULT hq = dev->CreateQuery(D3DQUERYTYPE_OCCLUSION, &q);
        CHECK(hq == D3D_OK && q && (noDxvk || (q->GetType() == D3DQUERYTYPE_OCCLUSION && q->GetDataSize() == sizeof(DWORD))),
              "CreateQuery(occlusion): its type and data size");
        release(q);
        IDirect3DStateBlock9* sb = reinterpret_cast<IDirect3DStateBlock9*>(1);
        CHECK(dev->CreateStateBlock(static_cast<D3DSTATEBLOCKTYPE>(7), &sb) == D3DERR_INVALIDCALL && !sb,
              "CreateStateBlock of a type D3D9 doesn't have fails, the pointer cleared");
        sb = reinterpret_cast<IDirect3DStateBlock9*>(1);
        CHECK(dev->EndStateBlock(&sb) == D3DERR_INVALIDCALL && sb == reinterpret_cast<IDirect3DStateBlock9*>(1) &&
                  dev->EndStateBlock(nullptr) == D3DERR_INVALIDCALL,
              "EndStateBlock with nothing recorded fails, the pointer left alone");
        dev->BeginStateBlock();
        sb = reinterpret_cast<IDirect3DStateBlock9*>(1);
        const HRESULT during = dev->CreateStateBlock(D3DSBT_ALL, &sb);
        IDirect3DStateBlock9* rec = nullptr;
        const HRESULT end = dev->EndStateBlock(&rec);
        CHECK(during == D3DERR_INVALIDCALL && sb == reinterpret_cast<IDirect3DStateBlock9*>(1) && end == D3D_OK && rec,
              "CreateStateBlock while recording fails, the pointer left alone; the recording still ends");
        release(rec);
        IDirect3DStateBlock9* pix = nullptr;
        CHECK(SUCCEEDED(dev->CreateStateBlock(D3DSBT_PIXELSTATE, &pix)) && pix, "CreateStateBlock(pixel state)");
        release(pix);
        // GTA IV asks whether the device is an IDirect3DDevice9Ex: it isn't.
        void* ex = reinterpret_cast<void*>(1);
        CHECK(dev->QueryInterface(IID_IDirect3DDevice9Ex, &ex) == E_NOINTERFACE && !ex,
              "Device::QueryInterface(IDirect3DDevice9Ex): no");
    }

    // --- top-level identity
    IDirect3D9* parent = nullptr;
    dev->GetDirect3D(&parent);
    CHECK(parent == d3d, "GetDirect3D returns the IDirect3D9 wrapper");
    release(parent);

    // --- swap chain and back buffer identity
    {
        // The implicit swap chain belongs to the device: nothing holding it
        // (count 0) doesn't end it, and its wrapper is kept (step 4c: the
        // proxy answers GetSwapChain from it).
        IDirect3DSwapChain9 *scA = nullptr, *scB = nullptr;
        dev->GetSwapChain(0, &scA);
        const ULONG scLeft = scA ? scA->Release() : 1;
        dev->GetSwapChain(0, &scB);
        CHECK(scA && scA == scB && scLeft == 0, "the implicit swap chain keeps its wrapper at count 0");
        release(scB);
        IDirect3DSwapChain9* none = nullptr;
        CHECK(FAILED(dev->GetSwapChain(1, &none)) && !none, "GetSwapChain(1) fails: there is one swap chain");
    }
    IDirect3DSwapChain9 *sc1 = nullptr, *sc2 = nullptr;
    dev->GetSwapChain(0, &sc1);
    dev->GetSwapChain(0, &sc2);
    CHECK(sc1 && sc1 == sc2, "GetSwapChain twice returns the same wrapper");
    IDirect3DDevice9* scDev = nullptr;
    sc1->GetDevice(&scDev);
    CHECK(scDev == dev, "SwapChain::GetDevice returns the device wrapper");
    release(scDev);
    IDirect3DSurface9 *bb1 = nullptr, *bb2 = nullptr, *rt0 = nullptr;
    dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb1);
    sc1->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &bb2);
    dev->GetRenderTarget(0, &rt0);
    CHECK(bb1 && bb1 == bb2 && bb1 == rt0, "back buffer: device, swap chain and GetRenderTarget agree");
    IDirect3DSwapChain9* bbContainer = nullptr;
    bb1->GetContainer(IID_IDirect3DSwapChain9, reinterpret_cast<void**>(&bbContainer));
    CHECK(bbContainer == sc1, "BackBuffer::GetContainer(swap chain) returns the swap-chain wrapper");
    {
        // With Host=present the real swap chain is on a hidden window: the
        // program still gets back the window and mode it asked for.
        D3DPRESENT_PARAMETERS got{};
        CHECK(SUCCEEDED(sc1->GetPresentParameters(&got)) && got.hDeviceWindow == window && got.Windowed == pp.Windowed &&
                  got.PresentationInterval == pp.PresentationInterval && got.BackBufferWidth > 0,
              "SwapChain::GetPresentParameters: the window and mode asked for, the size filled in");
    }
    release(bbContainer);
    release(sc2);
    release(bb2);
    IDirect3DSurface9 *ds1 = nullptr, *ds2 = nullptr;
    dev->GetDepthStencilSurface(&ds1);
    dev->GetDepthStencilSurface(&ds2);
    CHECK(ds1 && ds1 == ds2, "GetDepthStencilSurface twice returns the same wrapper");
    release(ds2);

    // --- texture, its surfaces, locks, and SetTexture/GetTexture identity
    IDirect3DTexture9* tex = nullptr;
    hr = dev->CreateTexture(64, 64, 0, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, nullptr);
    CHECK(SUCCEEDED(hr) && tex, "CreateTexture (managed, full mip chain)");
    IDirect3DSurface9 *lvl0a = nullptr, *lvl0b = nullptr, *lvl1 = nullptr;
    tex->GetSurfaceLevel(0, &lvl0a);
    tex->GetSurfaceLevel(0, &lvl0b);
    tex->GetSurfaceLevel(1, &lvl1);
    CHECK(lvl0a && lvl0a == lvl0b && lvl1 && lvl1 != lvl0a, "GetSurfaceLevel: same level same wrapper, other level another");
    IDirect3DTexture9* texContainer = nullptr;
    lvl0a->GetContainer(IID_IDirect3DTexture9, reinterpret_cast<void**>(&texContainer));
    CHECK(texContainer == tex, "Surface::GetContainer(texture) returns the texture wrapper");
    release(texContainer);
    // Level descriptions (loopback: computed from level 0's, cache.cpp).
    {
        D3DSURFACE_DESC d2{}, d6{};
        const HRESULT h2 = tex->GetLevelDesc(2, &d2), h6 = tex->GetLevelDesc(6, &d6);
        D3DSURFACE_DESC bad{};
        const HRESULT h7 = tex->GetLevelDesc(7, &bad);  // a 64x64 chain has levels 0-6
        CHECK(SUCCEEDED(h2) && d2.Width == 16 && d2.Height == 16 && d2.Format == D3DFMT_A8R8G8B8 &&
                  d2.Pool == D3DPOOL_MANAGED && SUCCEEDED(h6) && d6.Width == 1 && d6.Height == 1 && FAILED(h7),
              "Texture::GetLevelDesc: 16x16 at level 2, 1x1 at level 6, level 7 fails");
        IDirect3DCubeTexture9* cube = nullptr;
        D3DSURFACE_DESC c1{};
        if (SUCCEEDED(dev->CreateCubeTexture(32, 0, 0, D3DFMT_DXT1, D3DPOOL_MANAGED, &cube, nullptr)))
            cube->GetLevelDesc(3, &c1);
        CHECK(cube && c1.Width == 4 && c1.Height == 4 && c1.Format == D3DFMT_DXT1,
              "CubeTexture::GetLevelDesc: a DXT1 cube's level 3 is 4x4");
        release(cube);
    }
    D3DLOCKED_RECT lr{};
    hr = tex->LockRect(0, &lr, nullptr, 0);
    if (SUCCEEDED(hr)) {
        for (int y = 0; y < 64; ++y) std::memset(static_cast<char*>(lr.pBits) + y * lr.Pitch, 0x80, 64 * 4);
        tex->UnlockRect(0);
    }
    CHECK(SUCCEEDED(hr), "Texture::LockRect/UnlockRect");
    if (!noDxvk) {
        hr = lvl1->LockRect(&lr, nullptr, D3DLOCK_READONLY);
        if (SUCCEEDED(hr)) lvl1->UnlockRect();
        CHECK(SUCCEEDED(hr), "Surface::LockRect (mip 1)");
    }
    {
        // Texture locks staged on the game side (milestone 4): a rect written
        // in part (one row of it left alone), a lock that writes nothing,
        // then a level-surface lock and a cube face. A read-only lock sees
        // every write, and the texels the game didn't touch keep their value.
        RECT part{8, 8, 24, 16};  // 16x8
        hr = tex->LockRect(0, &lr, &part, 0);
        if (SUCCEEDED(hr)) {
            for (int y = 0; y < 8; ++y)
                if (y != 3) std::memset(static_cast<char*>(lr.pBits) + y * lr.Pitch, 0x40, 16 * 4);
            tex->UnlockRect(0);
        }
        HRESULT h2 = tex->LockRect(0, &lr, nullptr, 0);  // writes nothing
        if (SUCCEEDED(h2)) tex->UnlockRect(0);
        RECT half{32, 32, 48, 40};  // 16x8, only the left 8 texels of each row written
        HRESULT h4 = tex->LockRect(0, &lr, &half, 0);
        if (SUCCEEDED(h4)) {
            for (int y = 0; y < 8; ++y) std::memset(static_cast<char*>(lr.pBits) + y * lr.Pitch, 0x50, 8 * 4);
            tex->UnlockRect(0);
        }
        IDirect3DSurface9* s1 = nullptr;
        tex->GetSurfaceLevel(1, &s1);
        HRESULT h3 = s1 ? s1->LockRect(&lr, nullptr, 0) : E_FAIL;
        if (SUCCEEDED(h3)) {
            for (int y = 0; y < 32; ++y) std::memset(static_cast<char*>(lr.pBits) + y * lr.Pitch, 0x22, 32 * 4);
            s1->UnlockRect();
        }
        bool ok = SUCCEEDED(hr) && SUCCEEDED(h2) && SUCCEEDED(h3) && SUCCEEDED(h4);
        if (noDxvk) {  // nothing to read back from: the locks themselves are checked
        } else if (SUCCEEDED(tex->LockRect(0, &lr, nullptr, D3DLOCK_READONLY))) {
            const auto px = [&](int x, int y) { return static_cast<const uint8_t*>(lr.pBits)[y * lr.Pitch + x * 4]; };
            ok = ok && px(8, 8) == 0x40 && px(23, 15) == 0x40 && px(8, 11) == 0x80 && px(23, 11) == 0x80 &&
                 px(0, 0) == 0x80 && px(63, 63) == 0x80 && px(32, 32) == 0x50 && px(39, 39) == 0x50 &&
                 px(40, 32) == 0x80 && px(47, 39) == 0x80 && px(31, 32) == 0x80;
            tex->UnlockRect(0);
        } else {
            ok = false;
        }
        if (noDxvk) {
        } else if (s1 && SUCCEEDED(s1->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
            ok = ok && static_cast<const uint8_t*>(lr.pBits)[31 * lr.Pitch + 31 * 4] == 0x22;
            s1->UnlockRect();
        } else {
            ok = false;
        }
        release(s1);
        CHECK(ok, "texture locks: written rows arrive, unwritten texels keep their value");
        IDirect3DCubeTexture9* cube = nullptr;
        bool cubeOk = SUCCEEDED(dev->CreateCubeTexture(16, 1, 0, D3DFMT_DXT1, D3DPOOL_MANAGED, &cube, nullptr));
        if (cubeOk && SUCCEEDED(cube->LockRect(D3DCUBEMAP_FACE_NEGATIVE_Y, 0, &lr, nullptr, 0))) {
            for (int y = 0; y < 4; ++y) std::memset(static_cast<char*>(lr.pBits) + y * lr.Pitch, 0x5A, 4 * 8);
            cube->UnlockRect(D3DCUBEMAP_FACE_NEGATIVE_Y, 0);
            if (!noDxvk) {
                cubeOk = SUCCEEDED(cube->LockRect(D3DCUBEMAP_FACE_NEGATIVE_Y, 0, &lr, nullptr, D3DLOCK_READONLY)) &&
                         static_cast<const uint8_t*>(lr.pBits)[3 * lr.Pitch + 31] == 0x5A;
                if (cubeOk) cube->UnlockRect(D3DCUBEMAP_FACE_NEGATIVE_Y, 0);
            }
        } else {
            cubeOk = false;
        }
        release(cube);
        CHECK(cubeOk, "cube texture lock (DXT1): the rows arrive");
    }
    dev->SetTexture(0, tex);
    IDirect3DBaseTexture9* bound = nullptr;
    dev->GetTexture(0, &bound);
    CHECK(bound == tex, "SetTexture then GetTexture returns the same wrapper");
    release(bound);
    release(lvl0b);

    // --- descriptions (answered from the wrapper's cache in loopback mode)
    D3DSURFACE_DESC sd{}, sd2{};
    hr = lvl1->GetDesc(&sd);
    CHECK(SUCCEEDED(hr) && sd.Width == 32 && sd.Height == 32 && sd.Format == D3DFMT_A8R8G8B8 &&
              sd.Pool == D3DPOOL_MANAGED && sd.Type == D3DRTYPE_SURFACE,
          "Surface::GetDesc (mip 1: 32x32 A8R8G8B8, managed)");
    lvl1->GetDesc(&sd2);
    CHECK(std::memcmp(&sd, &sd2, sizeof sd) == 0, "Surface::GetDesc twice gives the same answer");
    {
        // A level's reference count is its texture's, in both directions.
        const ULONG texUp = tex->AddRef();
        const ULONG lvlUp = lvl1->AddRef();
        const ULONG lvlDown = lvl1->Release();
        const ULONG texDown = tex->Release();
        CHECK(lvlUp == texUp + 1 && lvlDown == texUp && texDown == texUp - 1,
              "a texture level shares its texture's reference count");
        IDirect3DResource9* res = nullptr;
        lvl1->QueryInterface(IID_IDirect3DResource9, reinterpret_cast<void**>(&res));
        CHECK(res == lvl1, "Surface::QueryInterface(IDirect3DResource9) returns the wrapper");
        release(res);
    }

    // --- cube and volume textures
    IDirect3DCubeTexture9* cube = nullptr;
    dev->CreateCubeTexture(32, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &cube, nullptr);
    IDirect3DSurface9* face = nullptr;
    if (cube) cube->GetCubeMapSurface(D3DCUBEMAP_FACE_NEGATIVE_Y, 0, &face);
    IDirect3DCubeTexture9* faceContainer = nullptr;
    if (face) face->GetContainer(IID_IDirect3DCubeTexture9, reinterpret_cast<void**>(&faceContainer));
    CHECK(cube && face && faceContainer == cube, "cube texture: face surface's container is the cube wrapper");
    release(faceContainer);
    IDirect3DSurface9* face2 = nullptr;
    if (cube) cube->GetCubeMapSurface(D3DCUBEMAP_FACE_NEGATIVE_Y, 0, &face2);
    IDirect3DSurface9* otherFace = nullptr;
    if (cube) cube->GetCubeMapSurface(D3DCUBEMAP_FACE_POSITIVE_Z, 0, &otherFace);
    CHECK(face2 == face && otherFace && otherFace != face,
          "GetCubeMapSurface: same face same wrapper, another face another");
    release(face2);
    release(otherFace);
    dev->SetTexture(1, cube);
    dev->GetTexture(1, &bound);
    CHECK(bound == cube, "GetTexture returns a cube texture as its own wrapper");
    release(bound);
    dev->SetTexture(1, nullptr);
    IDirect3DVolumeTexture9* vol = nullptr;
    IDirect3DVolume9* slice = nullptr;
    if (!noDxvk) {  // volume textures aren't made on the game side, nor their locks staged (GTA IV has none)
        dev->CreateVolumeTexture(16, 16, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &vol, nullptr);
        if (vol) vol->GetVolumeLevel(0, &slice);
        IDirect3DVolumeTexture9* volContainer = nullptr;
        if (slice) slice->GetContainer(IID_IDirect3DVolumeTexture9, reinterpret_cast<void**>(&volContainer));
        CHECK(vol && slice && volContainer == vol, "volume texture: volume's container is the volume-texture wrapper");
        release(volContainer);
        IDirect3DVolume9* slice2 = nullptr;
        if (vol) vol->GetVolumeLevel(0, &slice2);
        D3DVOLUME_DESC vd{};
        if (slice2) slice2->GetDesc(&vd);
        CHECK(slice2 == slice && vd.Width == 16 && vd.Height == 16 && vd.Depth == 4,
              "GetVolumeLevel twice returns the same wrapper; Volume::GetDesc is 16x16x4");
        release(slice2);
        D3DLOCKED_BOX lb{};
        hr = slice ? slice->LockBox(&lb, nullptr, 0) : E_FAIL;
        if (SUCCEEDED(hr)) slice->UnlockBox();
        CHECK(SUCCEEDED(hr), "Volume::LockBox");
    }

    // --- buffers, declarations, draws
    IDirect3DVertexBuffer9* vb = nullptr;
    dev->CreateVertexBuffer(3 * sizeof(Vertex), D3DUSAGE_WRITEONLY, kFvf, D3DPOOL_DEFAULT, &vb, nullptr);
    void* data = nullptr;
    hr = vb ? vb->Lock(0, 0, &data, D3DLOCK_DISCARD) : E_FAIL;
    if (SUCCEEDED(hr)) {
        const Vertex tri[3] = {{320, 50, 0.5f, 1, 0xFFFF0000}, {560, 400, 0.5f, 1, 0xFF00FF00}, {80, 400, 0.5f, 1, 0xFF0000FF}};
        std::memcpy(data, tri, sizeof tri);
        vb->Unlock();
    }
    CHECK(SUCCEEDED(hr), "VertexBuffer::Lock/Unlock");
    IDirect3DIndexBuffer9* ib = nullptr;
    dev->CreateIndexBuffer(3 * sizeof(WORD), D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &ib, nullptr);
    hr = ib ? ib->Lock(0, 0, &data, 0) : E_FAIL;
    if (SUCCEEDED(hr)) {
        const WORD idx[3] = {0, 1, 2};
        std::memcpy(data, idx, sizeof idx);
        ib->Unlock();
    }
    CHECK(SUCCEEDED(hr), "IndexBuffer::Lock/Unlock");
    {
        // A managed buffer's locks, staged on the game side (milestone 4):
        // filled, then a range written in part. A read-only lock sees the
        // writes, and the bytes the game didn't touch keep their value.
        IDirect3DVertexBuffer9* mvb = nullptr;
        bool ok = SUCCEEDED(dev->CreateVertexBuffer(4096, 0, 0, D3DPOOL_MANAGED, &mvb, nullptr));
        void* p = nullptr;
        if (ok && SUCCEEDED(mvb->Lock(0, 0, &p, 0))) {
            std::memset(p, 0x11, 4096);
            mvb->Unlock();
        } else {
            ok = false;
        }
        if (ok && SUCCEEDED(mvb->Lock(1024, 1024, &p, 0))) {
            std::memset(p, 0x77, 256);  // bytes 1024-1279; 1280-2047 left alone
            mvb->Unlock();
        } else {
            ok = false;
        }
        // A lock read before it's written (what the watch, StageWatch=1, is for;
        // staged, the read sees the marker), and the pointer's alignment.
        if (ok && SUCCEEDED(mvb->Lock(3072, 1024, &p, 0))) {
            ok = (reinterpret_cast<uintptr_t>(p) & 15) == 0;
            const volatile uint8_t old = *static_cast<volatile uint8_t*>(p);
            (void)old;
            std::memset(p, 0x33, 1024);
            mvb->Unlock();
        } else {
            ok = false;
        }
        if (noDxvk) {
        } else if (ok && SUCCEEDED(mvb->Lock(0, 0, &p, D3DLOCK_READONLY))) {
            const auto* b = static_cast<const uint8_t*>(p);
            ok = b[0] == 0x11 && b[1023] == 0x11 && b[1024] == 0x77 && b[1279] == 0x77 && b[1280] == 0x11 &&
                 b[2047] == 0x11 && b[3071] == 0x11 && b[3072] == 0x33 && b[4095] == 0x33;
            mvb->Unlock();
        } else {
            ok = false;
        }
        release(mvb);
        CHECK(ok, "managed buffer locks: writes arrive, unwritten bytes keep their value");
    }
    {
        // A float texture used as a table, as GTA IV does with R32F: filled,
        // then read back through an ordinary lock (flags 0), then one texel
        // changed. Staged, the proxy keeps a copy so the read sees the data.
        IDirect3DTexture9* table = nullptr;
        bool ok = SUCCEEDED(dev->CreateTexture(16, 16, 1, 0, D3DFMT_R32F, D3DPOOL_MANAGED, &table, nullptr));
        D3DLOCKED_RECT tr{};
        const auto at = [&](int x, int y) {
            return reinterpret_cast<float*>(static_cast<uint8_t*>(tr.pBits) + y * tr.Pitch) + x;
        };
        if (ok && SUCCEEDED(table->LockRect(0, &tr, nullptr, 0))) {
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x) *at(x, y) = static_cast<float>(y * 16 + x) * 1.5f;
            table->UnlockRect(0);
        } else {
            ok = false;
        }
        if (ok && SUCCEEDED(table->LockRect(0, &tr, nullptr, 0))) {
            ok = *at(5, 7) == 117 * 1.5f && *at(15, 15) == 255 * 1.5f;  // read back, nothing written
            table->UnlockRect(0);
        } else {
            ok = false;
        }
        RECT one{2, 2, 3, 3};
        if (ok && SUCCEEDED(table->LockRect(0, &tr, &one, 0))) {
            ok = *static_cast<float*>(tr.pBits) == 34 * 1.5f;
            *static_cast<float*>(tr.pBits) = 99.0f;
            table->UnlockRect(0);
        } else {
            ok = false;
        }
        // (No DXVK: an ordinary lock reads the proxy's copy the same way.)
        if (ok && SUCCEEDED(table->LockRect(0, &tr, nullptr, noDxvk ? 0 : D3DLOCK_READONLY))) {
            ok = *at(2, 2) == 99.0f && *at(3, 2) == 35 * 1.5f && *at(5, 7) == 117 * 1.5f;
            table->UnlockRect(0);
        } else {
            ok = false;
        }
        release(table);
        CHECK(ok, "float texture as a table: locks read back what was written, changes arrive");
    }
    {
        // Shaders (deferred creates, step 4c: answered on the game side), read
        // back with GetFunction; and a buffer released before anything ran its
        // create, then a sync call.
        static const DWORD vs[] = {0xFFFE0200, 0x0200001F, 0x80000000, 0x900F0000,  // vs_2_0, dcl_position v0
                                   0x02000001, 0xC00F0000, 0x90E40000, 0x0000FFFF};  // mov oPos, v0
        static const DWORD ps[] = {0xFFFF0200, 0x02000001, 0x800F0800, 0xA0E40000, 0x0000FFFF};  // ps_2_0, mov oC0, c0
        IDirect3DVertexShader9* v = nullptr;
        IDirect3DPixelShader9* p = nullptr;
        const HRESULT hv = dev->CreateVertexShader(vs, &v), hp = dev->CreatePixelShader(ps, &p);
        CHECK(SUCCEEDED(hv) && SUCCEEDED(hp), "CreateVertexShader/CreatePixelShader");
        UINT size = 0, psize = sizeof(DWORD) * 16;
        DWORD back[16] = {};
        const HRESULT gv = v ? v->GetFunction(nullptr, &size) : E_FAIL;
        const HRESULT gp = p ? p->GetFunction(back, &psize) : E_FAIL;
        if (FAILED(gv) || size != sizeof vs || FAILED(gp) || std::memcmp(back, ps, sizeof ps) != 0)
            std::printf("  GetFunction: vs 0x%08lX size %u, ps 0x%08lX size %u, first word 0x%08lX\n",
                        static_cast<unsigned long>(gv), size, static_cast<unsigned long>(gp), psize,
                        static_cast<unsigned long>(back[0]));
        CHECK(SUCCEEDED(gv) && size == sizeof vs && SUCCEEDED(gp) && std::memcmp(back, ps, sizeof ps) == 0,
              "Shader::GetFunction gives the bytecode back");
        {
            // As DXVK answers: as much as fits, and a null size fails.
            DWORD part[3] = {}, whole[16] = {};
            UINT partSize = sizeof part, wholeSize = sizeof whole;
            const HRESULT hPart = v ? v->GetFunction(part, &partSize) : E_FAIL;
            const HRESULT hWhole = v ? v->GetFunction(whole, &wholeSize) : E_FAIL;
            const HRESULT hNull = v ? v->GetFunction(whole, nullptr) : S_OK;
            CHECK(SUCCEEDED(hPart) && std::memcmp(part, vs, sizeof part) == 0 && SUCCEEDED(hWhole) &&
                      std::memcmp(whole, vs, sizeof vs) == 0 && hNull == D3DERR_INVALIDCALL,
                  "Shader::GetFunction: a short buffer gets what fits, a null size fails");
            IDirect3DDevice9* vDev = nullptr;
            if (v) v->GetDevice(&vDev);
            CHECK(vDev == dev && (!v || v->GetDevice(nullptr) == D3DERR_INVALIDCALL),
                  "Shader::GetDevice: the device wrapper; a null pointer fails");
            release(vDev);
        }
        release(v);
        release(p);
        IDirect3DVertexBuffer9* gone = nullptr;
        ULONG left = 99;
        if (SUCCEEDED(dev->CreateVertexBuffer(256, 0, 0, D3DPOOL_MANAGED, &gone, nullptr))) left = gone->Release();
        D3DDEVICE_CREATION_PARAMETERS cp{};
        CHECK(left == 0 && SUCCEEDED(dev->GetCreationParameters(&cp)),
              "a buffer released before its create ran, then a sync call");
    }
    D3DVERTEXBUFFER_DESC vbd{};
    D3DINDEXBUFFER_DESC ibd{};
    if (vb) vb->GetDesc(&vbd);
    if (ib) ib->GetDesc(&ibd);
    CHECK(vbd.Size == 3 * sizeof(Vertex) && vbd.FVF == kFvf && vbd.Pool == D3DPOOL_DEFAULT, "VertexBuffer::GetDesc");
    CHECK(ibd.Size == 3 * sizeof(WORD) && ibd.Format == D3DFMT_INDEX16, "IndexBuffer::GetDesc");
    dev->SetStreamSource(0, vb, 0, sizeof(Vertex));
    IDirect3DVertexBuffer9* gotVb = nullptr;
    UINT offset = 0, stride = 0;
    dev->GetStreamSource(0, &gotVb, &offset, &stride);
    CHECK(gotVb == vb && stride == sizeof(Vertex), "SetStreamSource then GetStreamSource returns the same wrapper");
    release(gotVb);
    dev->SetIndices(ib);
    IDirect3DIndexBuffer9* gotIb = nullptr;
    dev->GetIndices(&gotIb);
    CHECK(gotIb == ib, "SetIndices then GetIndices returns the same wrapper");
    release(gotIb);
    const D3DVERTEXELEMENT9 elems[] = {{0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITIONT, 0},
                                       {0, 16, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0},
                                       D3DDECL_END()};
    IDirect3DVertexDeclaration9 *decl = nullptr, *gotDecl = nullptr;
    dev->CreateVertexDeclaration(elems, &decl);
    dev->SetVertexDeclaration(decl);
    dev->GetVertexDeclaration(&gotDecl);
    CHECK(decl && gotDecl == decl, "SetVertexDeclaration then GetVertexDeclaration returns the same wrapper");
    release(gotDecl);
    // GetFVF while a declaration is set: the FVF DXVK works out from its
    // elements (4c part 3 answers it on the game side; verify mode compares).
    {
        DWORD fvf = 1;
        dev->GetFVF(&fvf);
        CHECK(fvf == (D3DFVF_XYZRHW | D3DFVF_DIFFUSE), "GetFVF with a declaration (XYZRHW, DIFFUSE)");
        const D3DVERTEXELEMENT9 texElems[] = {
            {0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
            {0, 12, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_NORMAL, 0},
            {0, 24, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
            {0, 32, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 2},
            D3DDECL_END()};
        const D3DVERTEXELEMENT9 noFvfElems[] = {
            {0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
            {0, 12, D3DDECLTYPE_SHORT2N, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},  // no FVF equivalent
            D3DDECL_END()};
        IDirect3DVertexDeclaration9 *texDecl = nullptr, *noFvfDecl = nullptr;
        dev->CreateVertexDeclaration(texElems, &texDecl);
        dev->CreateVertexDeclaration(noFvfElems, &noFvfDecl);
        dev->SetVertexDeclaration(texDecl);
        fvf = 1;
        dev->GetFVF(&fvf);
        CHECK(fvf == (D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_TEX3 | D3DFVF_TEXCOORDSIZE2(0) | D3DFVF_TEXCOORDSIZE3(2)),
              "GetFVF with a declaration (XYZ, NORMAL, texcoords 0 and 2)");
        dev->SetVertexDeclaration(noFvfDecl);
        fvf = 1;
        dev->GetFVF(&fvf);
        CHECK(fvf == 0, "GetFVF with a declaration that has no FVF equivalent is 0");
        dev->SetVertexDeclaration(decl);
        release(texDecl);
        release(noFvfDecl);
    }

    // --- query and state block
    IDirect3DQuery9* query = nullptr;
    hr = dev->CreateQuery(D3DQUERYTYPE_EVENT, nullptr);
    CHECK(SUCCEEDED(hr), "CreateQuery(event, null) support check");
    dev->CreateQuery(D3DQUERYTYPE_EVENT, &query);
    IDirect3DStateBlock9* sb = nullptr;
    dev->CreateStateBlock(D3DSBT_ALL, &sb);
    CHECK(query && sb, "CreateQuery and CreateStateBlock");
    dev->BeginStateBlock();
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    IDirect3DStateBlock9* recorded = nullptr;
    dev->EndStateBlock(&recorded);
    CHECK(recorded != nullptr, "BeginStateBlock/EndStateBlock");
    {
        // A second BeginStateBlock while recording: D3D9 says INVALIDCALL. In
        // loopback mode it's deferred (D3D_OK now) and the proxy logs a note
        // plus the deferred failure.
        dev->BeginStateBlock();
        const HRESULT second = dev->BeginStateBlock();
        IDirect3DStateBlock9* twice = nullptr;
        dev->EndStateBlock(&twice);
        std::printf("      second BeginStateBlock returned 0x%08lX\n", static_cast<unsigned long>(second));
        CHECK(loopback ? second == D3D_OK : second == D3DERR_INVALIDCALL,
              "a second BeginStateBlock fails (pass-through) or is deferred (loopback)");
        CHECK(twice != nullptr, "EndStateBlock after a double BeginStateBlock still returns a block");
        release(twice);
    }

    // --- render to a texture, then back to the back buffer
    IDirect3DTexture9* rtTex = nullptr;
    dev->CreateTexture(256, 256, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &rtTex, nullptr);
    IDirect3DSurface9* rtSurf = nullptr;
    if (rtTex) rtTex->GetSurfaceLevel(0, &rtSurf);
    dev->SetRenderTarget(0, rtSurf);
    IDirect3DSurface9* gotRt = nullptr;
    dev->GetRenderTarget(0, &gotRt);
    CHECK(rtSurf && gotRt == rtSurf, "SetRenderTarget(texture level) then GetRenderTarget returns the same wrapper");
    release(gotRt);
    dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF204060, 1, 0);
    dev->SetRenderTarget(0, bb1);
    hr = dev->StretchRect(rtSurf, nullptr, bb1, nullptr, D3DTEXF_LINEAR);
    CHECK(SUCCEEDED(hr), "StretchRect(texture surface -> back buffer)");

    // --- pixels: the deferred calls (in loopback mode) really execute, in order.
    // Clear the 256x256 target, draw a red triangle in its top-left half, read back.
    // (Not in no-draw mode: the read-backs would turn drawing back on. That's
    // tested once at the end.)
    if (noDraw) std::printf("note  no-draw: skipping the pixel read-backs\n");
    if (!noDraw) {
        dev->SetRenderTarget(0, rtSurf);
        dev->SetRenderState(D3DRS_ZENABLE, FALSE);
        dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
        dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
        dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF204060, 1, 0);
        dev->BeginScene();
        dev->SetTexture(0, nullptr);
        dev->SetFVF(kFvf);
        const Vertex red[3] = {{0, 0, 0.5f, 1, 0xFFFF0000}, {200, 0, 0.5f, 1, 0xFFFF0000}, {0, 200, 0.5f, 1, 0xFFFF0000}};
        dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, red, sizeof(Vertex));
        dev->EndScene();
        IDirect3DSurface9* sys = nullptr;
        dev->CreateOffscreenPlainSurface(256, 256, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr);
        DWORD inside = 0, outside = 0;
        D3DLOCKED_RECT px{};
        if (sys && SUCCEEDED(dev->GetRenderTargetData(rtSurf, sys)) && SUCCEEDED(sys->LockRect(&px, nullptr, D3DLOCK_READONLY))) {
            auto pixel = [&](int x, int y) { return static_cast<const DWORD*>(px.pBits)[y * (px.Pitch / 4) + x] & 0xFFFFFF; };
            inside = pixel(20, 20);
            outside = pixel(250, 250);
            sys->UnlockRect();
        }
        release(sys);
        std::printf("      pixels: inside the triangle %06lX (want FF0000), outside %06lX (want 204060)\n", inside, outside);
        CHECK(inside == 0xFF0000 && outside == 0x204060, "Clear + DrawPrimitiveUP produce the expected pixels");

        // A dynamic vertex buffer, filled the way games stream geometry: a
        // DISCARD lock for the first triangle, then a NOOVERWRITE lock after
        // it for the second. (While capturing, these locks are staged.)
        IDirect3DVertexBuffer9* dyn = nullptr;
        dev->CreateVertexBuffer(64 * sizeof(Vertex), D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, kFvf, D3DPOOL_DEFAULT,
                                &dyn, nullptr);
        bool locked = false;
        if (dyn) {
            void* p = nullptr;
            const Vertex green[3] = {{256, 256, 0.5f, 1, 0xFF00FF00}, {130, 256, 0.5f, 1, 0xFF00FF00}, {256, 130, 0.5f, 1, 0xFF00FF00}};
            const Vertex blue[3] = {{0, 256, 0.5f, 1, 0xFF0000FF}, {0, 130, 0.5f, 1, 0xFF0000FF}, {126, 256, 0.5f, 1, 0xFF0000FF}};
            if (SUCCEEDED(dyn->Lock(0, 0, &p, D3DLOCK_DISCARD))) {
                std::memcpy(p, green, sizeof green);
                dyn->Unlock();
                if (SUCCEEDED(dyn->Lock(sizeof green, sizeof blue, &p, D3DLOCK_NOOVERWRITE))) {
                    std::memcpy(p, blue, sizeof blue);
                    dyn->Unlock();
                    locked = true;
                }
            }
        }
        dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF204060, 1, 0);
        dev->BeginScene();
        dev->SetStreamSource(0, dyn, 0, sizeof(Vertex));
        dev->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2);
        dev->EndScene();
        dev->SetStreamSource(0, nullptr, 0, 0);
        DWORD g = 0, b = 0, o = 0;
        dev->CreateOffscreenPlainSurface(256, 256, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr);
        if (sys && SUCCEEDED(dev->GetRenderTargetData(rtSurf, sys)) && SUCCEEDED(sys->LockRect(&px, nullptr, D3DLOCK_READONLY))) {
            auto pixel = [&](int x, int y) { return static_cast<const DWORD*>(px.pBits)[y * (px.Pitch / 4) + x] & 0xFFFFFF; };
            g = pixel(245, 245);
            b = pixel(10, 245);
            o = pixel(128, 20);
            sys->UnlockRect();
        }
        release(sys);
        release(dyn);
        std::printf("      pixels: DISCARD triangle %06lX (want 00FF00), NOOVERWRITE triangle %06lX (want 0000FF), "
                    "elsewhere %06lX (want 204060)\n", g, b, o);
        CHECK(locked && g == 0x00FF00 && b == 0x0000FF && o == 0x204060,
              "a dynamic vertex buffer filled with DISCARD then NOOVERWRITE draws the expected pixels");

        // Whole-buffer locks that write a little: in loopback mode only the
        // written pages travel (staging.cpp). A 64 KB buffer, locked whole
        // twice: first a triangle at the start, then one 40 KB in. Both must
        // draw, so the second upload mustn't touch the first page.
        IDirect3DVertexBuffer9* big = nullptr;
        constexpr UINT kFar = 40000 / sizeof(Vertex);  // a vertex index well past the first pages
        dev->CreateVertexBuffer(65536, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, kFvf, D3DPOOL_DEFAULT, &big, nullptr);
        bool bigLocked = false;
        if (big) {
            void* p = nullptr;
            const Vertex near_[3] = {{256, 256, 0.5f, 1, 0xFFFF00FF}, {130, 256, 0.5f, 1, 0xFFFF00FF}, {256, 130, 0.5f, 1, 0xFFFF00FF}};
            const Vertex far_[3] = {{0, 256, 0.5f, 1, 0xFF00FFFF}, {0, 130, 0.5f, 1, 0xFF00FFFF}, {126, 256, 0.5f, 1, 0xFF00FFFF}};
            if (SUCCEEDED(big->Lock(0, 0, &p, D3DLOCK_DISCARD))) {
                std::memcpy(p, near_, sizeof near_);
                big->Unlock();
                if (SUCCEEDED(big->Lock(0, 0, &p, D3DLOCK_NOOVERWRITE))) {
                    std::memcpy(static_cast<Vertex*>(p) + kFar, far_, sizeof far_);
                    big->Unlock();
                    bigLocked = true;
                }
            }
        }
        dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF204060, 1, 0);
        dev->BeginScene();
        dev->SetStreamSource(0, big, 0, sizeof(Vertex));
        dev->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 1);
        dev->DrawPrimitive(D3DPT_TRIANGLELIST, kFar, 1);
        dev->EndScene();
        dev->SetStreamSource(0, nullptr, 0, 0);
        DWORD nearPx = 0, farPx = 0;
        dev->CreateOffscreenPlainSurface(256, 256, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr);
        if (sys && SUCCEEDED(dev->GetRenderTargetData(rtSurf, sys)) && SUCCEEDED(sys->LockRect(&px, nullptr, D3DLOCK_READONLY))) {
            auto pixel = [&](int x, int y) { return static_cast<const DWORD*>(px.pBits)[y * (px.Pitch / 4) + x] & 0xFFFFFF; };
            nearPx = pixel(245, 245);
            farPx = pixel(10, 245);
            sys->UnlockRect();
        }
        release(sys);
        release(big);
        std::printf("      pixels: whole-buffer locks, first page %06lX (want FF00FF), 40 KB in %06lX (want 00FFFF)\n",
                    nearPx, farPx);
        CHECK(bigLocked && nearPx == 0xFF00FF && farPx == 0x00FFFF,
              "whole-buffer locks that write a little: both writes reach the buffer");

        // Releases while queued commands still use the object. In loopback
        // mode Release is answered from the game-side count and the real one
        // is a deferred command: it must run after the commands queued before
        // it, and its handle must not be reused until then.
        auto readBack = [&](int x, int y) -> DWORD {
            IDirect3DSurface9* s = nullptr;
            DWORD v = 0xDEADDEAD;
            D3DLOCKED_RECT lr{};
            dev->CreateOffscreenPlainSurface(256, 256, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &s, nullptr);
            if (s && SUCCEEDED(dev->GetRenderTargetData(rtSurf, s)) && SUCCEEDED(s->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
                v = static_cast<const DWORD*>(lr.pBits)[y * (lr.Pitch / 4) + x] & 0xFFFFFF;
                s->UnlockRect();
            }
            release(s);
            return v;
        };
        auto makeVb = [&](const Vertex (&tri)[3]) -> IDirect3DVertexBuffer9* {
            IDirect3DVertexBuffer9* v = nullptr;
            void* p = nullptr;
            if (SUCCEEDED(dev->CreateVertexBuffer(sizeof tri, D3DUSAGE_WRITEONLY, kFvf, D3DPOOL_DEFAULT, &v, nullptr)) &&
                SUCCEEDED(v->Lock(0, 0, &p, 0))) {
                std::memcpy(p, tri, sizeof tri);
                v->Unlock();
            }
            return v;
        };
        const Vertex yellow[3] = {{0, 0, 0.5f, 1, 0xFFFFFF00}, {200, 0, 0.5f, 1, 0xFFFFFF00}, {0, 200, 0.5f, 1, 0xFFFFFF00}};
        const Vertex cyan[3] = {{256, 256, 0.5f, 1, 0xFF00FFFF}, {56, 256, 0.5f, 1, 0xFF00FFFF}, {256, 56, 0.5f, 1, 0xFF00FFFF}};
        IDirect3DVertexBuffer9* once = makeVb(yellow);
        dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF204060, 1, 0);
        dev->BeginScene();
        dev->SetStreamSource(0, once, 0, sizeof(Vertex));
        const ULONG onceLeft = once ? once->Release() : 1;  // still bound: the device keeps it alive
        once = nullptr;
        dev->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 1);
        dev->EndScene();
        dev->SetStreamSource(0, nullptr, 0, 0);
        const DWORD y1 = readBack(20, 20);
        std::printf("      pixels: vertex buffer released while bound %06lX (want FFFF00)\n", y1);
        CHECK(onceLeft == 0 && y1 == 0xFFFF00, "a vertex buffer released while bound still draws");

        // The released buffer's handle is free now: new objects may reuse it.
        IDirect3DVertexBuffer9* next = makeVb(cyan);
        const ULONG up = next ? next->AddRef() : 0;
        const ULONG down = next ? next->Release() : 0;
        dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF204060, 1, 0);
        dev->BeginScene();
        dev->SetStreamSource(0, next, 0, sizeof(Vertex));
        dev->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 1);
        dev->EndScene();
        dev->SetStreamSource(0, nullptr, 0, 0);
        const DWORD c1 = readBack(245, 245), c0 = readBack(20, 20);
        std::printf("      pixels: next vertex buffer %06lX (want 00FFFF), elsewhere %06lX (want 204060)\n", c1, c0);
        CHECK(up == 2 && down == 1, "AddRef/Release on a new object count 2, then 1");
        CHECK(c1 == 0x00FFFF && c0 == 0x204060, "a vertex buffer made after a release draws its own data");
        release(next);

        // A texture released to zero while bound comes back from GetTexture.
        IDirect3DTexture9* bound1 = nullptr;
        dev->CreateTexture(8, 8, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &bound1, nullptr);
        dev->SetTexture(1, bound1);
        const ULONG boundLeft = bound1 ? bound1->Release() : 1;
        bound1 = nullptr;
        IDirect3DBaseTexture9* back = nullptr;
        dev->GetTexture(1, &back);
        dev->SetTexture(1, nullptr);
        D3DRESOURCETYPE backType = back ? back->GetType() : D3DRTYPE_FORCE_DWORD;
        const ULONG backLeft = back ? back->Release() : 1;
        CHECK(boundLeft == 0 && back && backType == D3DRTYPE_TEXTURE && backLeft == 0,
              "a texture released while bound comes back from GetTexture, and goes at the next Release");

        dev->SetRenderState(D3DRS_ZENABLE, TRUE);
        dev->SetRenderTarget(0, bb1);
    }

    // --- state queries (answered from the shadow state in loopback mode)
    {
        DWORD v = 0;
        dev->SetRenderState(D3DRS_ALPHAREF, 0x42);
        dev->GetRenderState(D3DRS_ALPHAREF, &v);
        CHECK(v == 0x42, "SetRenderState then GetRenderState");
        dev->SetSamplerState(1, D3DSAMP_MAXANISOTROPY, 4);
        dev->GetSamplerState(1, D3DSAMP_MAXANISOTROPY, &v);
        CHECK(v == 4, "SetSamplerState then GetSamplerState");
        dev->SetFVF(kFvf);
        dev->GetFVF(&v);
        CHECK(v == kFvf, "SetFVF then GetFVF");

        dev->SetTexture(2, tex);
        IDirect3DBaseTexture9* gotTex = nullptr;
        dev->GetTexture(2, &gotTex);
        CHECK(gotTex == tex, "SetTexture then GetTexture returns the same wrapper");
        release(gotTex);
        dev->SetTexture(2, nullptr);
        dev->GetTexture(2, &gotTex);
        CHECK(gotTex == nullptr, "GetTexture after unbinding returns null");

        dev->SetStreamSource(1, vb, 12, sizeof(Vertex));
        IDirect3DVertexBuffer9* gotStream = nullptr;
        UINT gotOffset = 0, gotStride = 0;
        dev->GetStreamSource(1, &gotStream, &gotOffset, &gotStride);
        CHECK(gotStream == vb && gotOffset == 12 && gotStride == sizeof(Vertex), "SetStreamSource then GetStreamSource");
        release(gotStream);
        dev->SetStreamSource(1, nullptr, 0, 0);

        // SetRenderTarget(0) resets the viewport and scissor rect to the target's size.
        dev->SetRenderTarget(0, rtSurf);
        D3DVIEWPORT9 vp{};
        RECT sc{};
        dev->GetViewport(&vp);
        dev->GetScissorRect(&sc);
        CHECK(vp.X == 0 && vp.Y == 0 && vp.Width == 256 && vp.Height == 256 && vp.MinZ == 0 && vp.MaxZ == 1,
              "SetRenderTarget(0) resets the viewport to the target's size");
        CHECK(sc.left == 0 && sc.top == 0 && sc.right == 256 && sc.bottom == 256,
              "SetRenderTarget(0) resets the scissor rect to the target's size");
        const D3DVIEWPORT9 custom{10, 20, 30, 40, 0.25f, 0.75f};
        dev->SetViewport(&custom);
        dev->GetViewport(&vp);
        CHECK(std::memcmp(&vp, &custom, sizeof vp) == 0, "SetViewport then GetViewport");
        dev->SetRenderTarget(0, bb1);

        // While a state block records, Set* calls don't change the device...
        dev->BeginStateBlock();
        dev->SetRenderState(D3DRS_ALPHAREF, 0x99);
        IDirect3DStateBlock9* block = nullptr;
        dev->EndStateBlock(&block);
        dev->GetRenderState(D3DRS_ALPHAREF, &v);
        CHECK(v == 0x42, "a Set* recorded into a state block leaves the device state alone");
        // ...until the block is applied.
        if (block) block->Apply();
        dev->GetRenderState(D3DRS_ALPHAREF, &v);
        CHECK(v == 0x99, "StateBlock::Apply changes the state");
        // State blocks don't hold render targets: Apply leaves them alone.
        dev->SetRenderTarget(0, rtSurf);
        if (block) block->Apply();
        IDirect3DSurface9* afterApply = nullptr;
        dev->GetRenderTarget(0, &afterApply);
        CHECK(afterApply == rtSurf, "StateBlock::Apply leaves the render target alone");
        release(afterApply);
        dev->SetRenderTarget(0, bb1);

        // A recorded block holds only what was recorded: Apply leaves every
        // other state alone (in loopback mode the shadow keeps answering
        // them; verify mode checks those answers), and Capture refreshes the
        // recorded states.
        dev->SetSamplerState(2, D3DSAMP_MAXANISOTROPY, 3);
        dev->SetTexture(2, tex);
        dev->SetRenderState(D3DRS_ALPHAREF, 0x11);
        if (block) block->Apply();
        DWORD aniso = 0;
        dev->GetSamplerState(2, D3DSAMP_MAXANISOTROPY, &aniso);
        IDirect3DBaseTexture9* t2 = nullptr;
        dev->GetTexture(2, &t2);
        dev->GetRenderState(D3DRS_ALPHAREF, &v);
        CHECK(v == 0x99 && aniso == 3 && t2 == tex, "a recorded block's Apply sets what it recorded and nothing else");
        release(t2);
        dev->SetTexture(2, nullptr);
        dev->SetRenderState(D3DRS_ALPHAREF, 0x55);
        if (block) block->Capture();
        dev->SetRenderState(D3DRS_ALPHAREF, 0x66);
        if (block) block->Apply();
        dev->GetRenderState(D3DRS_ALPHAREF, &v);
        CHECK(v == 0x55, "StateBlock::Capture refreshes a recorded block");

        // Objects and an FVF in a recorded block are bound again by Apply.
        dev->BeginStateBlock();
        dev->SetTexture(3, cube);
        dev->SetFVF(kFvf);
        IDirect3DStateBlock9* objBlock = nullptr;
        dev->EndStateBlock(&objBlock);
        dev->SetTexture(3, nullptr);
        dev->SetVertexDeclaration(decl);
        if (objBlock) objBlock->Apply();
        IDirect3DBaseTexture9* t3 = nullptr;
        dev->GetTexture(3, &t3);
        DWORD fvfNow = 0;
        dev->GetFVF(&fvfNow);
        CHECK(objBlock && t3 == cube && fvfNow == kFvf, "a recorded block binds its texture and FVF again");
        release(t3);
        IDirect3DVertexDeclaration9* declNow = nullptr;  // the FVF replaced it (verify mode compares)
        if (!noDxvk) dev->GetVertexDeclaration(&declNow);  // DXVK's own declaration for the FVF
        release(declNow);
        dev->SetTexture(3, nullptr);
        release(objBlock);

        // A D3DSBT_ALL block holds the whole state as it was when created.
        dev->SetRenderState(D3DRS_ALPHAREF, 0x21);
        dev->SetSamplerState(4, D3DSAMP_MAXMIPLEVEL, 2);
        dev->SetTexture(4, tex);
        IDirect3DStateBlock9* all = nullptr;
        dev->CreateStateBlock(D3DSBT_ALL, &all);
        dev->SetRenderState(D3DRS_ALPHAREF, 0x22);
        dev->SetSamplerState(4, D3DSAMP_MAXMIPLEVEL, 0);
        dev->SetTexture(4, nullptr);
        if (all) all->Apply();
        DWORD mip = 0;
        dev->GetSamplerState(4, D3DSAMP_MAXMIPLEVEL, &mip);
        IDirect3DBaseTexture9* t4 = nullptr;
        dev->GetTexture(4, &t4);
        dev->GetRenderState(D3DRS_ALPHAREF, &v);
        CHECK(all && v == 0x21 && mip == 2 && t4 == tex, "a D3DSBT_ALL block restores the state it was created with");
        release(t4);
        dev->SetTexture(4, nullptr);
        release(all);

        // A texture only a state block holds: the game's last Release frees
        // its wrapper, and Apply binds the real texture again. (Not without
        // DXVK: the game side would have to keep the wrapper for the block;
        // GTA IV never asks for a texture back like this.)
        if (!noDxvk) {
            IDirect3DTexture9* held = nullptr;
            dev->CreateTexture(4, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &held, nullptr);
            dev->BeginStateBlock();
            dev->SetTexture(5, held);
            IDirect3DStateBlock9* holder = nullptr;
            dev->EndStateBlock(&holder);
            const ULONG heldLeft = held ? held->Release() : 1;
            held = nullptr;
            if (holder) holder->Apply();
            IDirect3DBaseTexture9* t5 = nullptr;
            dev->GetTexture(5, &t5);
            CHECK(heldLeft == 0 && t5 && t5->GetType() == D3DRTYPE_TEXTURE,
                  "a texture only a state block holds comes back after Apply");
            dev->SetTexture(5, nullptr);
            release(t5);
            release(holder);
        }
        release(block);
    }

    // --- render loop: present through the swap chain (as GTA IV does)
    const ULONGLONG begin = GetTickCount64(), end = begin + seconds * 1000ull;
    unsigned frames = 0;
    bool didReset = false, presentOk = true, shownBefore = false, shownAfter = false;
    // The back buffer each frame, compared by address only (released at once).
    IDirect3DSurface9* lastBb = nullptr;
    bool sameBb = true, sameBbBeforeReset = true;
    while (GetTickCount64() < end) {
        // The window shows the frames: between 15% and 50% of the loop (before
        // the Reset), and in the last quarter (after it).
        const double at = static_cast<double>(GetTickCount64() - begin) / (seconds * 1000.0);
        if (frames % 8 == 7) {
            if (!shownBefore && at >= 0.15 && at < 0.5) shownBefore = windowShowsFrame(window);
            if (!shownAfter && at >= 0.75) shownAfter = windowShowsFrame(window);
        }
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        dev->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, D3DCOLOR_XRGB(frames % 256, 32, 64), 1.0f, 0);
        dev->BeginScene();
        sb->Capture();
        dev->SetTexture(0, nullptr);
        dev->SetFVF(kFvf);
        dev->SetStreamSource(0, vb, 0, sizeof(Vertex));
        dev->SetIndices(ib);
        dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1);
        const Vertex up[3] = {{20, 20, 0.5f, 1, 0xFFFFFFFF}, {120, 20, 0.5f, 1, 0xFFFFFFFF}, {20, 120, 0.5f, 1, 0xFFFFFFFF}};
        dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, up, sizeof(Vertex));
        sb->Apply();
        dev->EndScene();
        query->Issue(D3DISSUE_END);
        {
            // GTA IV gets its back buffer from the swap chain every frame.
            IDirect3DSurface9* frameBb = nullptr;
            sc1->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &frameBb);
            if (!frameBb || (lastBb && frameBb != lastBb)) sameBb = false;
            lastBb = frameBb;
            release(frameBb);
        }
        presentOk = presentOk && SUCCEEDED(sc1->Present(nullptr, nullptr, nullptr, nullptr, 0));
        ++frames;

        if (!didReset && GetTickCount64() + seconds * 500ull > end) {
            // Halfway: Reset. D3D9 requires releasing every DEFAULT-pool
            // resource and back-buffer/depth reference first.
            BOOL done = FALSE;
            while (query->GetData(&done, sizeof done, D3DGETDATA_FLUSH) == S_FALSE) {
            }
            CHECK(done == TRUE, "event query completes");
            dev->SetRenderTarget(0, bb1);
            dev->SetStreamSource(0, nullptr, 0, 0);
            dev->SetIndices(nullptr);
            release(rtSurf);
            release(rtTex);
            release(vb);
            release(ib);
            release(query);
            release(sb);
            release(recorded);
            release(bb1);
            release(rt0);
            release(ds1);
            hr = dev->Reset(&pp);
            CHECK(SUCCEEDED(hr), "Reset after releasing DEFAULT-pool resources");
            if (SUCCEEDED(hr)) checkDefaults("after Reset", false);
            dev->CreateVertexBuffer(3 * sizeof(Vertex), D3DUSAGE_WRITEONLY, kFvf, D3DPOOL_DEFAULT, &vb, nullptr);
            if (SUCCEEDED(vb->Lock(0, 0, &data, D3DLOCK_DISCARD))) {
                const Vertex tri[3] = {{320, 50, 0.5f, 1, 0xFFFF00FF}, {560, 400, 0.5f, 1, 0xFF00FFFF}, {80, 400, 0.5f, 1, 0xFFFFFF00}};
                std::memcpy(data, tri, sizeof tri);
                vb->Unlock();
            }
            dev->CreateIndexBuffer(3 * sizeof(WORD), D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &ib, nullptr);
            if (SUCCEEDED(ib->Lock(0, 0, &data, 0))) {
                const WORD idx[3] = {0, 1, 2};
                std::memcpy(data, idx, sizeof idx);
                ib->Unlock();
            }
            dev->CreateQuery(D3DQUERYTYPE_EVENT, &query);
            dev->CreateStateBlock(D3DSBT_ALL, &sb);
            IDirect3DSurface9* newBb = nullptr;
            sc1->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &newBb);
            IDirect3DSurface9* newRt = nullptr;
            dev->GetRenderTarget(0, &newRt);
            CHECK(newBb && newBb == newRt, "after Reset: back buffer and render target agree");
            {
                IDirect3DSwapChain9* scAfter = nullptr;
                IDirect3DSurface9* devBb = nullptr;
                dev->GetSwapChain(0, &scAfter);
                dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &devBb);
                CHECK(scAfter == sc1 && devBb == newBb,
                      "after Reset: the same swap chain, and the device and swap chain give the new back buffer");
                release(devBb);
                release(scAfter);
            }
            sameBbBeforeReset = sameBb;
            sameBb = true;
            lastBb = newBb;  // the frames after the Reset compare with this one
            release(newRt);
            release(newBb);
            // Nothing holds the back buffer or the depth stencil now (count 0),
            // but the device does: getting them again gives the same wrappers.
            IDirect3DSurface9 *rtA = nullptr, *rtB = nullptr, *dsA = nullptr, *dsB = nullptr;
            dev->GetRenderTarget(0, &rtA);
            const ULONG rtLeft = rtA ? rtA->Release() : 1;
            dev->GetRenderTarget(0, &rtB);
            dev->GetDepthStencilSurface(&dsA);
            const ULONG dsLeft = dsA ? dsA->Release() : 1;
            dev->GetDepthStencilSurface(&dsB);
            CHECK(rtA && rtA == rtB && rtLeft == 0, "the back buffer keeps its wrapper at count 0");
            CHECK(dsA && dsA == dsB && dsLeft == 0, "the automatic depth stencil keeps its wrapper at count 0");
            release(rtB);
            release(dsB);
            didReset = true;
        }
    }
    CHECK(presentOk, "SwapChain::Present every frame");
    CHECK(sameBbBeforeReset && sameBb, "SwapChain::GetBackBuffer every frame: the same back buffer until the Reset");
    CHECK(shownBefore, "the window shows the frames (before the Reset)");
    CHECK(shownAfter, "the window shows the frames (after the Reset)");

    // --- no-draw: a read-back turns the proxy's own drawing back on (it logs
    // that), and the read still works.
    if (noDraw && !noDxvk) {
        IDirect3DSurface9 *bb = nullptr, *sys = nullptr;
        D3DSURFACE_DESC d{};
        if (SUCCEEDED(sc1->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) bb->GetDesc(&d);
        if (bb) dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr);
        CHECK(sys && SUCCEEDED(dev->GetRenderTargetData(bb, sys)), "no-draw: GetRenderTargetData of the back buffer");
        release(sys);
        release(bb);
    }
    std::printf("rendered %u frames in %d s\n", frames, seconds);

    // --- release order: surface outlives its texture (shared count)
    release(lvl1);
    tex->Release();  // texture first...
    tex = nullptr;
    const ULONG lastRef = lvl0a->Release();  // ...its surface last frees both
    CHECK(lastRef == 0, "releasing a texture's last surface reference frees the texture");
    lvl0a = nullptr;
    dev->SetTexture(0, nullptr);
    release(face);
    release(cube);
    release(slice);
    release(vol);
    release(vb);
    release(ib);
    release(decl);
    release(query);
    release(sb);
    release(sc1);
    dev->SetVertexDeclaration(nullptr);

    const ULONG deviceLeft = dev->Release();
    const ULONG d3dLeft = d3d->Release();
    std::printf("final refcounts: device %lu, d3d %lu\n", deviceLeft, d3dLeft);
    CHECK(deviceLeft == 0 && d3dLeft == 0, "device and IDirect3D9 fully released");
    if (fullscreenHz) {
        // The device is gone: the window has its frame back (the proxy restores it asynchronously).
        MSG msg;
        for (int i = 0; i < 20 && (GetWindowLongPtrW(window, GWL_STYLE) & WS_CAPTION) != WS_CAPTION; ++i) {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
            Sleep(10);
        }
        CHECK((GetWindowLongPtrW(window, GWL_STYLE) & WS_CAPTION) == WS_CAPTION,
              "the device released: the window has its own style back");
    }
    DestroyWindow(window);
    std::printf("%d failure(s)\n", g_failures);
    return g_failures;
}
