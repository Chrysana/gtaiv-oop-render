#include "interop.h"

#include <intrin.h>

#include <string>

#include "proxy.h"

namespace proxy::interop {
namespace {

// The two interfaces, declared here in DXVK 3.1.1's vtable order
// (src/d3d9/d3d9_interfaces.h). Vulkan handles are opaque to the proxy.
using VkHandle = void*;
struct __declspec(novtable) IInterop : IUnknown {
    virtual void STDMETHODCALLTYPE GetInstanceHandle(VkHandle* instance) = 0;
    virtual void STDMETHODCALLTYPE GetPhysicalDeviceHandle(UINT adapter, VkHandle* physicalDevice) = 0;
};
struct __declspec(novtable) IInterop1 : IInterop {
    virtual HRESULT STDMETHODCALLTYPE GetInstanceExtensions(UINT* count, const char** names) = 0;
};

constexpr GUID kIID_Interop = {0x3461a81b, 0xce41, 0x485b, {0xb6, 0xb5, 0xfc, 0xf0, 0x8b, 0xa6, 0xa6, 0xbd}};
constexpr GUID kIID_Interop1 = {0xd6589ed4, 0x7a37, 0x4096, {0xba, 0xc2, 0x22, 0x3b, 0x25, 0xae, 0x31, 0xd2}};

enum class Mode { Log, Stub, Refuse, Pass };

Mode mode()
{
    static const Mode m = [] {
        wchar_t v[16] = L"";
        if (!GetEnvironmentVariableW(L"D3D9PROXY_INTEROP", v, _countof(v)))
            GetPrivateProfileStringW(L"Proxy", L"Interop", L"log", v, _countof(v),
                                     (moduleDir() + L"D3D9Proxy.ini").c_str());
        if (_wcsicmp(v, L"stub") == 0) return Mode::Stub;
        if (_wcsicmp(v, L"refuse") == 0) return Mode::Refuse;
        if (_wcsicmp(v, L"pass") == 0) return Mode::Pass;
        return Mode::Log;
    }();
    return m;
}

std::string moduleOf(void* address)
{
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCWSTR>(address), &m))
        return "(no module)";
    wchar_t path[MAX_PATH] = L"";
    GetModuleFileNameW(m, path, _countof(path));
    const std::wstring p = path;
    return narrow(p.substr(p.find_last_of(L'\\') + 1));
}

const char* name(REFIID riid) { return riid == kIID_Interop1 ? "ID3D9VkInteropInterface1" : "ID3D9VkInteropInterface"; }

// The first 8 calls of each method are logged, then calls 16, 32, 64, ...,
// so a module that polls shows up without flooding the log.
enum Method { kInstance, kPhysicalDevice, kExtensions, kMethods };
LONG g_calls[kMethods];

LONG countCall(Method m, bool* logIt)
{
    const LONG n = InterlockedIncrement(&g_calls[m]);
    *logIt = n <= 8 || (n & (n - 1)) == 0;
    return n;
}

// Forwards everything to DXVK's interop object. Like DXVK's, its other
// interfaces are the IDirect3D9's: QueryInterface for anything else goes to
// the IDirect3D9 wrapper, so nothing reaches the real IDirect3D9 this way.
// With no real object (Interop=stub) it is the proxy's own: it says DXVK is
// here, as it will be in the render host, but has no Vulkan handles to give
// (null, no extensions). SISCO 1.0.8 only checks that the query succeeds.
class InteropProxy final : public IInterop1 {
public:
    InteropProxy(IUnknown* parent, IInterop* real, IInterop1* real1) : parent_(parent), real_(real), real1_(real1)
    {
        parent_->AddRef();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
    {
        if (!out) return E_POINTER;
        if (riid == kIID_Interop || (riid == kIID_Interop1 && (real1_ || !real_))) {
            AddRef();
            *out = static_cast<IInterop1*>(this);
            return S_OK;
        }
        return parent_->QueryInterface(riid, out);
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG n = InterlockedDecrement(&refs_);
        if (n == 0) {
            log("interop: wrapper released");
            delete this;
        }
        return n;
    }

    void STDMETHODCALLTYPE GetInstanceHandle(VkHandle* instance) override
    {
        void* caller = _ReturnAddress();
        if (real_) real_->GetInstanceHandle(instance);
        else if (instance) *instance = nullptr;
        bool logIt;
        const LONG n = countCall(kInstance, &logIt);
        if (logIt)
            log("interop: %s: GetInstanceHandle -> %p%s (call %ld)", moduleOf(caller).c_str(),
                instance ? *instance : nullptr, stubNote(), n);
    }

    void STDMETHODCALLTYPE GetPhysicalDeviceHandle(UINT adapter, VkHandle* physicalDevice) override
    {
        void* caller = _ReturnAddress();
        if (real_) real_->GetPhysicalDeviceHandle(adapter, physicalDevice);
        else if (physicalDevice) *physicalDevice = nullptr;
        bool logIt;
        const LONG n = countCall(kPhysicalDevice, &logIt);
        if (logIt)
            log("interop: %s: GetPhysicalDeviceHandle(adapter %u) -> %p%s (call %ld)", moduleOf(caller).c_str(),
                adapter, physicalDevice ? *physicalDevice : nullptr, stubNote(), n);
    }

    HRESULT STDMETHODCALLTYPE GetInstanceExtensions(UINT* count, const char** names) override
    {
        void* caller = _ReturnAddress();
        const UINT asked = count ? *count : 0;
        HRESULT hr = D3D_OK;
        if (real1_) hr = real1_->GetInstanceExtensions(count, names);
        else if (count) *count = 0;
        else hr = D3DERR_INVALIDCALL;
        bool logIt;
        const LONG n = countCall(kExtensions, &logIt);
        if (logIt) {
            std::string list;
            if (names && count && SUCCEEDED(hr))
                for (UINT i = 0; i < *count && list.size() < 1500; ++i)
                    list += std::string(i ? ", " : ": ") + (names[i] ? names[i] : "(null)");
            log("interop: %s: GetInstanceExtensions(room for %u%s) -> 0x%08lX, %u extensions%s%s (call %ld)",
                moduleOf(caller).c_str(), asked, names ? "" : ", count only", hr, count ? *count : 0, list.c_str(),
                stubNote(), n);
        }
        return hr;
    }

private:
    const char* stubNote() const { return real_ ? "" : " (Interop=stub: no Vulkan in this process)"; }

    ~InteropProxy()
    {
        if (real_) real_->Release();
        if (real1_) real1_->Release();
        parent_->Release();
    }

    LONG refs_ = 1;
    IUnknown* parent_;
    IInterop* real_;    // null: Interop=stub
    IInterop1* real1_;  // null if DXVK doesn't offer ID3D9VkInteropInterface1 (or a stub)
};

}  // namespace

bool query(IUnknown* parent, IUnknown* real, REFIID riid, void** out, void* caller, HRESULT* result)
{
    if (riid != kIID_Interop && riid != kIID_Interop1) return false;
    *out = nullptr;
    const std::string who = moduleOf(caller);
    // GameDxvk=0 (no real object): there's nothing to pass on or log, so pass
    // and log mean the stub too.
    const Mode m = !real && mode() != Mode::Refuse ? Mode::Stub : mode();
    switch (m) {
    case Mode::Stub:
        *out = static_cast<IInterop1*>(new InteropProxy(parent, nullptr, nullptr));
        *result = S_OK;
        log("interop: %s asked for %s: the proxy's own, with no Vulkan handles (Interop=stub), as in the render "
            "host",
            who.c_str(), name(riid));
        return true;
    case Mode::Refuse:
        *result = E_NOINTERFACE;
        log("interop: %s asked for %s: refused (Interop=refuse), as with no DXVK in the game", who.c_str(), name(riid));
        return true;
    case Mode::Pass:
        *result = real->QueryInterface(riid, out);
        log("interop: %s asked for %s -> 0x%08lX, the real interface (Interop=pass)", who.c_str(), name(riid),
            *result);
        return true;
    case Mode::Log:
        break;
    }
    IInterop* r = nullptr;
    IInterop1* r1 = nullptr;
    *result = real->QueryInterface(kIID_Interop, reinterpret_cast<void**>(&r));
    if (SUCCEEDED(*result)) real->QueryInterface(kIID_Interop1, reinterpret_cast<void**>(&r1));
    if (SUCCEEDED(*result) && riid == kIID_Interop1 && !r1) *result = E_NOINTERFACE;
    if (FAILED(*result)) {
        if (r) r->Release();
        log("interop: %s asked for %s -> 0x%08lX (DXVK doesn't offer it)", who.c_str(), name(riid), *result);
        return true;
    }
    *out = static_cast<IInterop1*>(new InteropProxy(parent, r, r1));
    log("interop: %s asked for %s: wrapped, calls are logged (Interop=log; DXVK %s ID3D9VkInteropInterface1)",
        who.c_str(), name(riid), r1 ? "also offers" : "doesn't offer");
    return true;
}

}  // namespace proxy::interop
