// The render host, the proxy's side: see host.h.

#include "host.h"

#include <algorithm>
#include <cstring>
#include <new>

#include "proxy.h"
#include "ring.h"

namespace proxy::host {
namespace {

bool g_configured = false;
std::wstring g_path, g_args;
uint64_t g_capacity = 64ull << 20;

HANDLE g_mapping, g_dataEvent, g_spaceEvent, g_process;
ring::Header* g_ring;
bool g_streaming = false;
bool g_started = false;  // one host per game process

constexpr ULONGLONG kStallLimitMs = 10000;

struct Stats {
    unsigned long long bytes = 0, waits = 0;
    double waitSeconds = 0;
};
Stats g_interval, g_total;

double seconds(LONG64 ticks)
{
    static const double perSecond = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return static_cast<double>(f.QuadPart);
    }();
    return ticks / perSecond;
}

LONG64 now()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

std::wstring setting(const wchar_t* env, const wchar_t* key, const wchar_t* def)
{
    wchar_t v[1024] = L"";
    if (GetEnvironmentVariableW(env, v, _countof(v))) return v;
    GetPrivateProfileStringW(L"Proxy", key, def, v, _countof(v), (moduleDir() + L"D3D9Proxy.ini").c_str());
    return v;
}

bool hostExited(DWORD* code)
{
    if (!g_process || WaitForSingleObject(g_process, 0) != WAIT_OBJECT_0) return false;
    GetExitCodeProcess(g_process, code);
    return true;
}

void disconnect(const char* why)
{
    if (!g_streaming) return;
    g_streaming = false;
    g_ring->writerClosed.store(1, std::memory_order_release);
    SetEvent(g_dataEvent);
    log("host: stopped streaming after %.1f MB: %s. The game carries on; see RenderHost.log",
        g_total.bytes / 1048576.0, why);
}

// The host is gone, or reports it stopped reading.
bool hostGone()
{
    DWORD code = 0;
    if (hostExited(&code)) {
        char why[96];
        snprintf(why, sizeof why, "the render host exited (code %lu)", code);
        disconnect(why);
        return true;
    }
    if (g_ring->reader.load(std::memory_order_acquire) == static_cast<uint32_t>(ring::Reader::Gone)) {
        disconnect("the render host stopped reading");
        return true;
    }
    return false;
}

}  // namespace

bool configure()
{
    g_configured = _wcsicmp(setting(L"D3D9PROXY_HOST", L"Host", L"").c_str(), L"mirror") == 0;
    if (!g_configured) return false;
    g_path = setting(L"D3D9PROXY_HOST_PATH", L"HostPath", L"renderhost\\RenderHost.exe");
    if (g_path.size() < 2 || (g_path[1] != L':' && g_path[0] != L'\\')) g_path = moduleDir() + g_path;
    g_args = setting(L"D3D9PROXY_HOST_ARGS", L"HostArgs", L"");
    const UINT mb = std::clamp<UINT>(
        GetPrivateProfileIntW(L"Proxy", L"HostRingMB", 64, (moduleDir() + L"D3D9Proxy.ini").c_str()), 4, 512);
    g_capacity = static_cast<uint64_t>(mb) << 20;
    log("host: mirror configured: %s%s%s, %u MB ring", narrow(g_path).c_str(), g_args.empty() ? "" : " ",
        narrow(g_args).c_str(), mb);
    return true;
}

bool start()
{
    if (!g_configured || g_started) return g_streaming;
    g_started = true;
    const DWORD id = GetCurrentProcessId();
    const uint64_t bytes = sizeof(ring::Header) + g_capacity;
    g_mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, static_cast<DWORD>(bytes >> 32),
                                   static_cast<DWORD>(bytes), ring::name(id, L"ring").c_str());
    if (g_mapping && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(g_mapping);
        g_mapping = nullptr;
    }
    void* view = g_mapping ? MapViewOfFile(g_mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0) : nullptr;
    g_dataEvent = CreateEventW(nullptr, FALSE, FALSE, ring::name(id, L"data").c_str());
    g_spaceEvent = CreateEventW(nullptr, FALSE, FALSE, ring::name(id, L"space").c_str());
    if (!view || !g_dataEvent || !g_spaceEvent) {
        log("host: can't make the ring (%llu MB, error %lu); not streaming", g_capacity >> 20, GetLastError());
        return false;
    }
    g_ring = new (view) ring::Header{};
    std::memcpy(g_ring->magic, "D3D9RNG", 8);
    g_ring->version = ring::kVersion;
    g_ring->headerBytes = sizeof(ring::Header);
    g_ring->capacity = g_capacity;

    std::wstring cmd = L"\"" + g_path + L"\" --game " + std::to_wstring(id);
    if (!g_args.empty()) cmd += L" " + g_args;
    const std::wstring dir = g_path.substr(0, g_path.find_last_of(L'\\') + 1);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(g_path.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                        dir.empty() ? nullptr : dir.c_str(), &si, &pi)) {
        log("host: can't start %s (error %lu); not streaming", narrow(g_path).c_str(), GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    g_process = pi.hProcess;
    g_streaming = true;
    log("host: started RenderHost.exe (pid %lu), streaming through a %llu MB ring", pi.dwProcessId, g_capacity >> 20);
    return true;
}

bool write(const uint8_t* p, size_t n)
{
    if (!g_streaming) return false;
    if (hostGone()) return false;
    const uint64_t cap = g_ring->capacity;
    uint8_t* base = ring::data(g_ring);
    uint64_t w = g_ring->written.load(std::memory_order_relaxed);
    LONG64 waitStart = 0;
    ULONGLONG stalledSince = 0;
    while (n) {
        const uint64_t r = g_ring->read.load(std::memory_order_acquire);
        const uint64_t room = cap - (w - r);
        if (room == 0) {
            if (!waitStart) {
                waitStart = now();
                ++g_interval.waits;
                ++g_total.waits;
            }
            if (!stalledSince) stalledSince = GetTickCount64();
            if (GetTickCount64() - stalledSince > kStallLimitMs) {
                disconnect("the render host read nothing for 10 s");
                return false;
            }
            if (hostGone()) return false;
            WaitForSingleObject(g_spaceEvent, 50);
            continue;
        }
        stalledSince = 0;
        const uint64_t chunk = std::min<uint64_t>(n, room);
        const uint64_t at = w % cap;
        const uint64_t first = std::min(chunk, cap - at);
        std::memcpy(base + at, p, static_cast<size_t>(first));
        if (chunk > first) std::memcpy(base, p + first, static_cast<size_t>(chunk - first));
        w += chunk;
        p += chunk;
        n -= static_cast<size_t>(chunk);
        g_ring->written.store(w, std::memory_order_release);
        SetEvent(g_dataEvent);
        g_interval.bytes += chunk;
        g_total.bytes += chunk;
    }
    if (waitStart) {
        const double s = seconds(now() - waitStart);
        g_interval.waitSeconds += s;
        g_total.waitSeconds += s;
    }
    return true;
}

void close()
{
    if (!g_streaming) return;
    g_streaming = false;
    g_ring->writerClosed.store(1, std::memory_order_release);
    SetEvent(g_dataEvent);
    log("host: stream closed after %.1f MB (waited for ring space %llu times, %.2f s in all)",
        g_total.bytes / 1048576.0, g_total.waits, g_total.waitSeconds);
}

std::string stats()
{
    if (!g_started) return {};
    char line[256];
    snprintf(line, sizeof line,
             "host%s: %.1f MB sent this interval (%.1f MB in all); waited for ring space %llu times, %.1f ms",
             g_streaming ? "" : " (stopped)", g_interval.bytes / 1048576.0, g_total.bytes / 1048576.0, g_interval.waits,
             g_interval.waitSeconds * 1000.0);
    g_interval = {};
    return line;
}

}  // namespace proxy::host
