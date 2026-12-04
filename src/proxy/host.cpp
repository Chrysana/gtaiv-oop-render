// The render host, the proxy's side: see host.h.

#include "host.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <vector>

#include "proxy.h"
#include "ring.h"

namespace proxy::host {
namespace {

enum class Replies { Off, Check, Wait };

bool g_configured = false;
bool g_present = false;  // Host=present: the host shows the frames (step 3a)
bool g_gameDraws = true;  // GameDraws=0: the game's DXVK stops drawing (step 3b)
bool g_hostAnswers = true;  // HostAnswers (step 4c part 3): the game takes the host's answers
unsigned g_framesAhead = 2;
unsigned g_startSeconds = 15;  // HostStartSeconds: how long start() waits for the host to be ready
unsigned g_hangSeconds = 10;   // HostHangSeconds: this long without progress while waiting for it, and it's hung
std::wstring g_path, g_args;
uint64_t g_capacity = 64ull << 20;
Replies g_replies = Replies::Check;

HANDLE g_mapping, g_dataEvent, g_spaceEvent, g_process;
ring::Header* g_ring;
HANDLE g_replyMapping, g_replyDataEvent, g_replySpaceEvent;
ring::Header* g_replyRing;
bool g_streaming = false;
bool g_started = false;  // one host per game process
bool g_closing = false;  // close() is running: the game is done with the host

constexpr ULONGLONG kReplyWaitLimitMs = 5000;
constexpr ULONGLONG kFirstReplyWaitLimitMs = 30000;  // CreateDevice: the host is still starting (DXVK, the device)
constexpr size_t kMaxPending = 100000;  // check mode: more than this outstanding means the replies stopped
constexpr ULONGLONG kPaceLimitMs = 5000;  // present: longer than this behind, and the game stops waiting for the host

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

// ---- replies --------------------------------------------------------------------------

struct Pending {
    uint32_t seq;
    lb::Op op;
    HRESULT game;
    std::vector<uint8_t> data;  // the game's output, if any
    LONG64 sent;
    std::string note;  // logged with both answers
    bool check = true;  // false: the game has no answer of its own to compare (GetData from the host alone)
};
std::deque<Pending> g_pending;
uint32_t g_nextSeq = 1;
unsigned g_presentsOut = 0;  // Present records whose reply hasn't come back yet
bool g_pacing = true;        // present: the game waits for the host (off after a long wait)
bool g_presented = false;    // a Present reply has come back: the host's device is up

// answer(): the reply to the record sent after wantAnswer().
bool g_wantNext = false;
uint32_t g_wanted = 0;  // its seq (0: none)
struct Answer {
    uint32_t seq = 0;
    bool ran = false;
    HRESULT hr = D3D_OK;
    uint32_t n = 0;
    uint8_t data[lb::kMaxReplyData] = {};
};
Answer g_answer;

bool isPresentOp(lb::Op op)
{
    return op == lb::Op::Cap_IDirect3DDevice9_Present || op == lb::Op::Cap_IDirect3DSwapChain9_Present;
}
bool g_checking = false;  // replies are being taken in (off after a protocol error or once streaming stops)

struct ReplyStats {
    unsigned long long asked = 0, received = 0, mismatches = 0, dataMismatches = 0, otherSuccess = 0,
                       deviceLost = 0, notRun = 0, waits = 0, paces = 0, answers = 0, noAnswer = 0,
                       unchecked = 0;  // unchecked: replies the game had nothing to compare with
    double waitSeconds = 0, paceSeconds = 0;  // paces: Present waiting for the host to catch up
    double answerSeconds = 0;                 // answers: the game using the host's answer (GetData, no-draw)
    std::vector<float> ms;                    // round trips
    std::map<lb::Op, std::vector<float>> byOp;  // the same, per op (interval only)
};
ReplyStats g_rInterval, g_rTotal;
constexpr size_t kMaxTotalSamples = 4u << 20;
unsigned g_logged = 0;  // mismatch lines logged so far
std::set<std::string> g_notes;  // note lines logged so far: each one once
constexpr size_t kMaxNotes = 100;

// IDirect3D9's answers (and CreateDevice's) and the device's queries, per op: given by the host, differing
// from the game's, and (GetAvailableTextureMem) different but not expected to be the same.
struct Direct3DTally {
    unsigned answers = 0, differ = 0, vary = 0;
    unsigned only = 0;  // of answers: with nothing of the game's to check (GameDxvk=0)
};
std::map<lb::Op, Direct3DTally> g_d3dTally;
unsigned g_d3dReported = 0;  // answers in the last direct3DStats(true) line

bool isDirect3DOp(lb::Op op)
{
    return lb::isDirect3D9Query(op) || lb::isDeviceQuery(op) || op == lb::Op::Cap_CreateDevice;
}
// Answers that depend on what each side has allocated: logged when they differ, not counted.
bool varies(lb::Op op) { return op == lb::Op::Cap_IDirect3DDevice9_GetAvailableTextureMem; }
unsigned g_variesLogged = 0;

const char* shortName(lb::Op op)
{
    const char* n = lb::opName(op);
    return std::strncmp(n, "Cap_", 4) == 0 ? n + 4 : n;
}

float percentile(std::vector<float> v, double p)  // a copy: nth_element reorders it
{
    if (v.empty()) return 0;
    const size_t i = std::min(v.size() - 1, static_cast<size_t>(p * static_cast<double>(v.size())));
    std::nth_element(v.begin(), v.begin() + static_cast<ptrdiff_t>(i), v.end());
    return v[i];
}

void stopChecking(const char* why)
{
    if (!g_checking) return;
    g_checking = false;
    log("host replies: stopped checking: %s (%zu replies outstanding)", why, g_pending.size());
    g_pending.clear();
    g_presentsOut = 0;
}

template <class F>
void bothStats(F f)
{
    f(g_rInterval);
    f(g_rTotal);
}

// One reply against the call it answers.
void check(const lb::Reply& r, const uint8_t* data, uint32_t n)
{
    if (g_pending.empty() || g_pending.front().seq != r.seq) {
        char why[128];
        if (g_pending.empty()) snprintf(why, sizeof why, "reply %u came back, but none was outstanding", r.seq);
        else snprintf(why, sizeof why, "reply %u came back, but %u was next", r.seq, g_pending.front().seq);
        stopChecking(why);
        return;
    }
    const Pending p = std::move(g_pending.front());
    g_pending.pop_front();
    if (isPresentOp(p.op)) {
        if (g_presentsOut) --g_presentsOut;
        g_presented = true;
    }
    const float ms = static_cast<float>(std::max(0.0, seconds(static_cast<LONG64>(r.doneTime) - p.sent)) * 1000.0);
    bothStats([&](ReplyStats& s) { ++s.received; });
    g_rInterval.ms.push_back(ms);
    g_rInterval.byOp[p.op].push_back(ms);
    if (g_rTotal.ms.size() < kMaxTotalSamples) g_rTotal.ms.push_back(ms);

    const HRESULT host = static_cast<HRESULT>(r.hr), game = p.game;
    if (r.seq == g_wanted) {
        g_answer.seq = r.seq;
        g_answer.ran = r.status == static_cast<uint16_t>(lb::ReplyStatus::Ran);
        g_answer.hr = host;
        g_answer.n = std::min<uint32_t>(n, lb::kMaxReplyData);
        std::memcpy(g_answer.data, data, g_answer.n);
    }
    const char* what = nullptr;  // set: a mismatch to log
    bool varied = false;
    if (!p.check) {
        bothStats([](ReplyStats& s) { ++s.unchecked; });
        if (isDirect3DOp(p.op)) {  // GameDxvk=0: the host's answer is the only one
            Direct3DTally& t = g_d3dTally[p.op];
            ++t.answers;
            ++t.only;
            if (!p.note.empty() && g_notes.size() < kMaxNotes) {
                char line[384];
                snprintf(line, sizeof line, "host answer: %s %s: 0x%08lX, the only answer (no DXVK in the game)",
                         shortName(p.op), p.note.c_str(), static_cast<unsigned long>(host));
                if (g_notes.insert(line).second)
                    log("%s%s", line, g_notes.size() == kMaxNotes ? " (no more of these are logged)" : "");
            }
        }
        return;
    }
    if (r.status != static_cast<uint16_t>(lb::ReplyStatus::Ran)) {
        bothStats([](ReplyStats& s) { ++s.notRun; });
        what = "the host couldn't run it";
    } else if (host == game) {
        if (host == S_OK && n && !p.data.empty() &&
            std::memcmp(data, p.data.data(), std::min<size_t>(n, p.data.size())) != 0) {
            if (varies(p.op)) {
                varied = true;
            } else {
                bothStats([](ReplyStats& s) { ++s.dataMismatches; });
                what = "the output differs";
            }
        }
    } else if (SUCCEEDED(host) && SUCCEEDED(game) && !isDirect3DOp(p.op)) {
        bothStats([](ReplyStats& s) { ++s.otherSuccess; });  // e.g. a query done on one side only: timing
    } else if (SUCCEEDED(host) && (game == D3DERR_DEVICELOST || game == D3DERR_DEVICENOTRESET)) {
        bothStats([](ReplyStats& s) { ++s.deviceLost; });  // the host is windowed: it doesn't lose its device
    } else {
        bothStats([](ReplyStats& s) { ++s.mismatches; });
        what = "the result differs";
    }
    if (isDirect3DOp(p.op)) {
        Direct3DTally& t = g_d3dTally[p.op];
        ++t.answers;
        if (what) ++t.differ;
        if (varied) ++t.vary;
    }
    if (varied && g_variesLogged < 5) {
        ++g_variesLogged;
        uint32_t g0 = 0, h0 = 0;
        std::memcpy(&g0, p.data.data(), std::min<size_t>(4, p.data.size()));
        std::memcpy(&h0, data, std::min<size_t>(4, n));
        log("host answer: %s: game %u, host %u (allowed to differ: each side counts its own allocations)%s",
            shortName(p.op), g0, h0, g_variesLogged == 5 ? " (no more of these are logged)" : "");
    }
    if (what && g_logged < 20) {
        ++g_logged;
        // The first 4 bytes that differ (word-aligned), or the first 4 if none do.
        size_t at = 0;
        const size_t both = std::min<size_t>(n, p.data.size());
        while (at < both && data[at] == p.data[at]) ++at;
        if (at == both) at = 0;
        at &= ~size_t{3};
        uint32_t g0 = 0, h0 = 0;
        if (at < p.data.size()) std::memcpy(&g0, p.data.data() + at, std::min<size_t>(4, p.data.size() - at));
        if (at < n) std::memcpy(&h0, data + at, std::min<size_t>(4, n - at));
        log("host reply %u: %s%s%s: %s (game 0x%08lX, host 0x%08lX; output at byte %zu: %08X vs %08X)%s", r.seq,
            shortName(p.op), p.note.empty() ? "" : " ", p.note.c_str(), what, static_cast<unsigned long>(game),
            static_cast<unsigned long>(host), at, g0, h0, g_logged == 20 ? " (no more of these are logged)" : "");
    } else if (!what && !p.note.empty() && g_notes.size() < kMaxNotes) {
        char line[384];
        snprintf(line, sizeof line, "host answer: %s %s: 0x%08lX, the same as the game's", shortName(p.op),
                 p.note.c_str(), static_cast<unsigned long>(host));
        if (g_notes.insert(line).second)
            log("%s%s", line, g_notes.size() == kMaxNotes ? " (no more of these are logged)" : "");
    }
}

// Takes in every reply that has arrived.
void poll()
{
    if (!g_checking) return;
    bool took = false;
    while (g_checking && ring::available(g_replyRing) >= sizeof(lb::Reply)) {
        lb::Reply r;
        ring::take(g_replyRing, reinterpret_cast<uint8_t*>(&r), sizeof r);  // the host puts a whole reply at once
        took = true;
        if (r.dataBytes > lb::kMaxReplyData || ring::available(g_replyRing) < ((r.dataBytes + 3) & ~3u)) {
            stopChecking("a malformed reply");
            break;
        }
        uint8_t data[lb::kMaxReplyData];
        ring::take(g_replyRing, data, (r.dataBytes + 3) & ~3u);
        check(r, data, r.dataBytes);
    }
    if (took) SetEvent(g_replySpaceEvent);
}

bool hostGone();

// No DXVK in the game (GameDxvk=0): the host is the game's only renderer, so
// if it stops mid-game the game can't carry on (milestone 5b).
bool onlyRenderer() { return !lb::g_gameDxvk; }

// How long the host has gone without reading the stream or replying. A wait
// for the host makes one and asks idleMs() as it goes: the host has work
// waiting then, so no progress means it's stuck.
class Progress {
public:
    Progress() : read_(reads()), replies_(replied()), since_(GetTickCount64()) {}
    ULONGLONG idleMs()
    {
        const uint64_t r = reads(), w = replied();
        const ULONGLONG t = GetTickCount64();
        if (r != read_ || w != replies_) {
            read_ = r;
            replies_ = w;
            since_ = t;
        }
        return t - since_;
    }

private:
    static uint64_t reads() { return g_ring->read.load(std::memory_order_acquire); }
    static uint64_t replied() { return g_replyRing->written.load(std::memory_order_acquire); }
    uint64_t read_, replies_;
    ULONGLONG since_;
};

void disconnect(const char* why);

// True (after disconnecting, which with no DXVK in the game ends it) once the
// host has made no progress for HostHangSeconds; before its device is up
// (started=false), for at least 30 s.
bool hung(Progress& progress, bool started)
{
    const ULONGLONG limit = started ? g_hangSeconds * 1000ull : std::max(g_hangSeconds * 1000ull, kFirstReplyWaitLimitMs);
    if (progress.idleMs() <= limit) return false;
    char why[128];
    snprintf(why, sizeof why, "it stopped responding (nothing read or answered for %llu s)", limit / 1000);
    disconnect(why);
    return true;
}

// Present: waits while the host is more than g_framesAhead frames behind.
// The first frame may take long (the host starts DXVK and builds pipelines).
// With no DXVK in the game it waits as long as the host is getting on with it.
void pace()
{
    if (!g_pacing || g_presentsOut <= g_framesAhead) return;
    const LONG64 t0 = now();
    static bool first = true;
    const ULONGLONG wait = first ? kFirstReplyWaitLimitMs : kPaceLimitMs;
    first = false;
    const ULONGLONG limit = GetTickCount64() + wait;
    Progress progress;
    while (g_checking && g_presentsOut > g_framesAhead) {
        if (hostGone()) break;
        if (onlyRenderer()) {
            if (hung(progress, g_presented)) break;
        } else if (GetTickCount64() > limit) {
            log("host: the render host is %u frames behind after %llu s; the game stops waiting for it", g_presentsOut,
                wait / 1000);
            g_pacing = false;
            break;
        }
        WaitForSingleObject(g_replyDataEvent, 50);
        poll();
    }
    const double s = seconds(now() - t0);
    bothStats([&](ReplyStats& st) {
        ++st.paces;
        st.paceSeconds += s;
    });
}

// ---- the stream -----------------------------------------------------------------------

bool hostExited(DWORD* code)
{
    if (!g_process || WaitForSingleObject(g_process, 0) != WAIT_OBJECT_0) return false;
    GetExitCodeProcess(g_process, code);
    return true;
}

// Why the host exited, from its exit code.
void describeExit(DWORD code, char* why, size_t size)
{
    if (code == ring::kHostExitDeviceLost)
        snprintf(why, size, "its graphics device was lost (most likely a graphics driver reset)");
    else if ((code & 0xF0000000u) == 0xC0000000u || code == 0x80000003u)
        snprintf(why, size, "it crashed (exception 0x%08lX)", code);
    else if (code > 0xFFFF)
        snprintf(why, size, "it exited (code 0x%08lX)", code);
    else
        snprintf(why, size, "it exited (code %lu)", code);
}

// The message, from a process of its own (RenderHost.exe --message), and the
// game ends once its window is up. Shown in the game's process, the box gets
// the keyboard but no mouse clicks (run 26): something of the game's still
// holds the mouse (it reads it through DirectInput and a hook) and would let
// go only on its window thread, which is stuck waiting for the proxy. With
// the game gone nothing of it is left to hold the mouse or cover the screen.
bool showMessageApart(const wchar_t* text)
{
    std::wstring cmd = L"\"" + g_path + L"\" --message " + text;  // the rest of the line, as it is
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(g_path.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        log("host: can't start RenderHost.exe --message (error %lu); showing it here", GetLastError());
        return false;
    }
    AllowSetForegroundWindow(pi.dwProcessId);  // the game has the foreground; it hands it on
    const DWORD idle = WaitForInputIdle(pi.hProcess, 5000);
    log("host: showing the message (RenderHost.exe --message, pid %lu%s)", pi.dwProcessId,
        idle == 0 ? "" : idle == WAIT_TIMEOUT ? ", not up after 5 s" : ", can't tell if it's up");
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

// The fallback: the message box in the game, on a thread of its own: the
// thread that noticed may be the game's window thread, and a message box there
// would run the game's window procedure while the stream is half written. This
// one waits without dispatching anything, holding the proxy's lock, so the
// game stands still. Its OK takes the keyboard only (Enter, Space).
DWORD WINAPI showMessage(void* text)
{
    MessageBoxW(nullptr, static_cast<const wchar_t*>(text), L"GTA IV: the renderer stopped",
                MB_OK | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
    return 0;
}

BOOL CALLBACK minimizeOurs(HWND w, LPARAM)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(w)) ShowWindowAsync(w, SW_MINIMIZE);  // posted: never waits
    return TRUE;
}

// Milestone 5b: the host stopped mid-game and there's no DXVK in the game, so
// nothing can draw. The host is ended if it's still there (a hung one holds
// the GPU and its swap chain on the game's window), the game's window is
// minimized (it's borderless over the screen), a message says what happened,
// and the game exits. TerminateProcess, not ExitProcess: other game threads
// are stuck in D3D calls, and the game's DLLs would run their teardown with
// them stuck. The game's progress since its last save is lost either way.
[[noreturn]] void endGame(const char* why)
{
    log("host: the render host stopped mid-game: %s. With no DXVK in the game (GameDxvk=0) the game can't carry "
        "on: ending it",
        why);
    if (g_process && WaitForSingleObject(g_process, 0) == WAIT_TIMEOUT) {
        TerminateProcess(g_process, 255);
        log("host: ended RenderHost.exe (%s)",
            WaitForSingleObject(g_process, 5000) == WAIT_OBJECT_0 ? "it's gone" : "still there after 5 s");
    }
    if (setting(L"D3D9PROXY_HOST_LOST_MESSAGE", L"HostLostMessage", L"1") != L"0") {
        ClipCursor(nullptr);
        EnumWindows(minimizeOurs, 0);
        const std::wstring hostDir = g_path.substr(0, g_path.find_last_of(L'\\') + 1);
        wchar_t reason[160];
        MultiByteToWideChar(CP_UTF8, 0, why, -1, reason, _countof(reason));
        static wchar_t text[2048];
        swprintf_s(text,
                   L"The render host (RenderHost.exe), which draws GTA IV, has stopped: %s.\n\n"
                   L"GTA IV can't carry on without it and will close. Progress since your last save is lost.\n\n"
                   L"The logs say more: D3D9Proxy.log in\n%s\nand RenderHost.log in\n%s",
                   reason, moduleDir().c_str(), hostDir.c_str());
        if (!showMessageApart(text)) {
            log("host: showing the message");
            if (HANDLE t = CreateThread(nullptr, 0, showMessage, text, 0, nullptr)) {
                WaitForSingleObject(t, INFINITE);
                CloseHandle(t);
            }
        }
    } else {
        log("host: no message (HostLostMessage=0)");
    }
    log("host: the game exits (code %u)", ring::kGameExitHostLost);
    TerminateProcess(GetCurrentProcess(), ring::kGameExitHostLost);
    for (;;) Sleep(INFINITE);  // TerminateProcess on itself doesn't return
}

void disconnect(const char* why)
{
    if (!g_streaming) return;
    g_streaming = false;
    g_ring->writerClosed.store(1, std::memory_order_release);
    SetEvent(g_dataEvent);
    if (onlyRenderer() && !g_closing) endGame(why);
    log("host: stopped streaming after %.1f MB: the render host stopped: %s. The game carries on; see RenderHost.log",
        g_total.bytes / 1048576.0, why);
    stopChecking("the stream stopped");
    lb::stopSkippingDraws("the render host is gone");
}

// The host is gone, or reports it stopped reading.
bool hostGone()
{
    DWORD code = 0;
    char why[128];
    if (hostExited(&code)) {
        describeExit(code, why, sizeof why);
        disconnect(why);
        return true;
    }
    if (g_ring->reader.load(std::memory_order_acquire) == static_cast<uint32_t>(ring::Reader::Gone)) {
        // It's on its way out: with no DXVK in the game, its exit code says more for the message.
        if (onlyRenderer() && !g_closing && WaitForSingleObject(g_process, 2000) == WAIT_OBJECT_0 &&
            hostExited(&code))
            describeExit(code, why, sizeof why);
        else
            snprintf(why, sizeof why, "it stopped reading");
        disconnect(why);
        return true;
    }
    return false;
}

// A mapping of sizeof(ring::Header) + capacity bytes with this name, new.
ring::Header* makeRing(const wchar_t* what, uint64_t capacity, HANDLE* mapping)
{
    const uint64_t bytes = sizeof(ring::Header) + capacity;
    *mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, static_cast<DWORD>(bytes >> 32),
                                  static_cast<DWORD>(bytes), ring::name(GetCurrentProcessId(), what).c_str());
    if (*mapping && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(*mapping);
        *mapping = nullptr;
    }
    void* view = *mapping ? MapViewOfFile(*mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0) : nullptr;
    return view ? ring::init(view, capacity, lb::kCaptureVersion, lb::opTableHash()) : nullptr;
}

void closeHandle(HANDLE* h)
{
    if (*h) CloseHandle(*h);
    *h = nullptr;
}

// start() failed: the host (if it started) is ended and everything of its is
// let go, so the game can load its own D3D9 with all of its address space.
void giveUp()
{
    if (g_process) {
        if (WaitForSingleObject(g_process, 0) == WAIT_TIMEOUT) {
            TerminateProcess(g_process, 255);
            WaitForSingleObject(g_process, 2000);
        }
        closeHandle(&g_process);
    }
    if (g_ring) UnmapViewOfFile(g_ring);
    if (g_replyRing) UnmapViewOfFile(g_replyRing);
    g_ring = g_replyRing = nullptr;
    for (HANDLE* h : {&g_mapping, &g_replyMapping, &g_dataEvent, &g_spaceEvent, &g_replyDataEvent, &g_replySpaceEvent})
        closeHandle(h);
}

// Until the host says it's ready (its DXVK loaded, its IDirect3D9 made) or
// fails. False, with the reason, if it exits, refuses the rings, or takes too long.
bool waitReady(ULONGLONG limitMs, char* why, size_t whySize)
{
    const ULONGLONG t0 = GetTickCount64();
    for (;;) {
        const auto r = static_cast<ring::Reader>(g_ring->reader.load(std::memory_order_acquire));
        if (r == ring::Reader::Ready) return true;
        DWORD code = 0;
        if (r == ring::Reader::Gone || hostExited(&code)) {
            // It may still be on its way out: its exit code says more than "gone".
            if (!hostExited(&code) && WaitForSingleObject(g_process, 2000) == WAIT_OBJECT_0)
                GetExitCodeProcess(g_process, &code);
            if (hostExited(&code))
                snprintf(why, whySize, "it exited during its start (code %lu)", code);
            else
                snprintf(why, whySize, "it gave up during its start");
            return false;
        }
        if (GetTickCount64() - t0 > limitMs) {
            snprintf(why, whySize, "it wasn't ready after %llu s (ended it)", limitMs / 1000);
            return false;
        }
        WaitForSingleObject(g_process, 10);
    }
}

}  // namespace

bool configure()
{
    const std::wstring mode = setting(L"D3D9PROXY_HOST", L"Host", L"");
    g_present = _wcsicmp(mode.c_str(), L"present") == 0;
    g_configured = g_present || _wcsicmp(mode.c_str(), L"mirror") == 0;
    if (!g_configured) return false;
    g_path = setting(L"D3D9PROXY_HOST_PATH", L"HostPath", L"renderhost\\RenderHost.exe");
    if (g_path.size() < 2 || (g_path[1] != L':' && g_path[0] != L'\\')) g_path = moduleDir() + g_path;
    g_args = setting(L"D3D9PROXY_HOST_ARGS", L"HostArgs", L"");
    const UINT mb = std::clamp<UINT>(
        GetPrivateProfileIntW(L"Proxy", L"HostRingMB", 64, (moduleDir() + L"D3D9Proxy.ini").c_str()), 4, 512);
    g_capacity = static_cast<uint64_t>(mb) << 20;
    const std::wstring replies = setting(L"D3D9PROXY_HOST_REPLIES", L"HostReplies", L"check");
    g_replies = _wcsicmp(replies.c_str(), L"off") == 0    ? Replies::Off
                : _wcsicmp(replies.c_str(), L"wait") == 0 ? Replies::Wait
                                                           : Replies::Check;
    if (g_present && g_replies == Replies::Off) {
        log("host: HostReplies=off doesn't go with Host=present (the game paces itself by the host's replies); "
            "checking them");
        g_replies = Replies::Check;
    }
    g_framesAhead = std::clamp<UINT>(
        GetPrivateProfileIntW(L"Proxy", L"HostFramesAhead", 2, (moduleDir() + L"D3D9Proxy.ini").c_str()), 1, 8);
    g_startSeconds =
        std::clamp(_wtoi(setting(L"D3D9PROXY_HOST_START_SECONDS", L"HostStartSeconds", L"15").c_str()), 1, 120);
    g_hangSeconds =
        std::clamp(_wtoi(setting(L"D3D9PROXY_HOST_HANG_SECONDS", L"HostHangSeconds", L"10").c_str()), 2, 300);
    const std::wstring draws = setting(L"D3D9PROXY_GAME_DRAWS", L"GameDraws", L"1");
    g_gameDraws = draws != L"0";
    if (!g_gameDraws && !g_present) {
        log("host: GameDraws=0 goes with Host=present (someone has to draw); the game draws");
        g_gameDraws = true;
    }
    g_hostAnswers = g_present && setting(L"D3D9PROXY_HOST_ANSWERS", L"HostAnswers", L"1") != L"0";
    char ahead[192] = "";
    if (g_present)
        snprintf(ahead, sizeof ahead, ", the game at most %u frames ahead%s%s", g_framesAhead,
                 g_gameDraws ? "" : ", the game's DXVK not drawing (GameDraws=0)",
                 g_hostAnswers ? ", the game takes the host's answers (HostAnswers=0 turns it off)"
                               : ", the game takes its own DXVK's answers (HostAnswers=0)");
    log("host: %s configured: %s%s%s, %u MB ring, replies %s%s", g_present ? "present" : "mirror",
        narrow(g_path).c_str(), g_args.empty() ? "" : " ", narrow(g_args).c_str(), mb,
        g_replies == Replies::Off ? "off" : g_replies == Replies::Wait ? "waited for" : "checked", ahead);
    return true;
}

bool start()
{
    if (!g_configured || g_started) return g_streaming;
    g_started = true;
    if (GetFileAttributesW(g_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        log("host: %s isn't there (error %lu); not streaming", narrow(g_path).c_str(), GetLastError());
        return false;
    }
    const DWORD id = GetCurrentProcessId();
    g_ring = makeRing(L"ring", g_capacity, &g_mapping);
    g_replyRing = makeRing(L"reply", ring::kReplyCapacity, &g_replyMapping);
    g_dataEvent = CreateEventW(nullptr, FALSE, FALSE, ring::name(id, L"data").c_str());
    g_spaceEvent = CreateEventW(nullptr, FALSE, FALSE, ring::name(id, L"space").c_str());
    g_replyDataEvent = CreateEventW(nullptr, FALSE, FALSE, ring::name(id, L"reply-data").c_str());
    g_replySpaceEvent = CreateEventW(nullptr, FALSE, FALSE, ring::name(id, L"reply-space").c_str());
    if (!g_ring || !g_replyRing || !g_dataEvent || !g_spaceEvent || !g_replyDataEvent || !g_replySpaceEvent) {
        log("host: can't make the rings (%llu MB, error %lu); not streaming", g_capacity >> 20, GetLastError());
        giveUp();
        return false;
    }

    std::wstring cmd = L"\"" + g_path + L"\" --game " + std::to_wstring(id);
    if (g_present) cmd += L" --present";
    if (!g_args.empty()) cmd += L" " + g_args;
    const std::wstring dir = g_path.substr(0, g_path.find_last_of(L'\\') + 1);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(g_path.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                        dir.empty() ? nullptr : dir.c_str(), &si, &pi)) {
        log("host: can't start %s (error %lu); not streaming", narrow(g_path).c_str(), GetLastError());
        giveUp();
        return false;
    }
    CloseHandle(pi.hThread);
    g_process = pi.hProcess;

    // Ready means its DXVK loaded and its IDirect3D9 made: only then is it
    // safe to leave the game without a D3D9 of its own (GameDxvk=0).
    const ULONGLONG t0 = GetTickCount64();
    char why[128];
    if (!waitReady(g_startSeconds * 1000ull, why, sizeof why)) {
        log("host: started RenderHost.exe (pid %lu), but %s; not streaming. See RenderHost.log",
            pi.dwProcessId, why);
        giveUp();
        return false;
    }
    g_streaming = true;
    g_checking = g_replies != Replies::Off;
    log("host: started RenderHost.exe (pid %lu), ready after %llu ms, streaming through a %llu MB ring (hung if it "
        "gets nothing done for %u s while the game waits for it)",
        pi.dwProcessId, GetTickCount64() - t0, g_capacity >> 20, g_hangSeconds);
    return true;
}

bool write(const uint8_t* p, size_t n)
{
    if (!g_streaming) return false;
    if (hostGone()) return false;
    LONG64 waitStart = 0;
    std::optional<Progress> progress;  // while the ring is full
    while (n) {
        const uint64_t room = ring::room(g_ring);
        if (room == 0) {
            if (!waitStart) {
                waitStart = now();
                ++g_interval.waits;
                ++g_total.waits;
            }
            if (!progress) progress.emplace();
            if (hung(*progress, true)) return false;
            if (hostGone()) return false;
            poll();  // the host may be waiting for room for its replies
            WaitForSingleObject(g_spaceEvent, 50);
            continue;
        }
        progress.reset();
        const size_t chunk = static_cast<size_t>(std::min<uint64_t>(n, room));
        ring::put(g_ring, p, chunk);
        SetEvent(g_dataEvent);
        p += chunk;
        n -= chunk;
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

bool presenting() { return g_configured && g_present; }

bool gameDraws() { return g_gameDraws; }

bool streaming() { return g_streaming; }

bool replies() { return g_streaming && g_checking; }

bool answers() { return g_hostAnswers && replies(); }

bool answersConfigured() { return g_hostAnswers; }

long long sendTime() { return now(); }

void sent(lb::Op op, HRESULT game, const void* data, uint32_t n, long long sentAt, const char* note, bool check)
{
    if (!replies()) return;
    if (g_pending.size() >= kMaxPending) {
        stopChecking("too many replies outstanding");
        return;
    }
    // First this call, then the replies: the host may have answered it already.
    const uint32_t seq = g_nextSeq++;
    if (g_wantNext) {
        g_wantNext = false;
        g_wanted = seq;
    }
    Pending p{seq, op, game, {}, sentAt, note ? note : "", check};
    if (data && n) p.data.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + n);
    g_pending.push_back(std::move(p));
    if (isPresentOp(op)) ++g_presentsOut;
    bothStats([](ReplyStats& s) { ++s.asked; });
    poll();
    if (g_present && isPresentOp(op) && g_replies != Replies::Wait) pace();
    if (g_replies != Replies::Wait) return;

    // Wait mode: until this one's back.
    const LONG64 t0 = now();
    // The first reply waits for the host to start, a CreateDevice for its device.
    const ULONGLONG wait = seq == 1 || op == lb::Op::Cap_CreateDevice ? kFirstReplyWaitLimitMs : kReplyWaitLimitMs;
    const ULONGLONG limit = GetTickCount64() + wait;
    while (g_checking && !g_pending.empty() && g_pending.front().seq <= seq) {
        if (hostGone()) break;
        if (GetTickCount64() > limit) {
            log("host replies: no reply to %s in %llu s; not waiting for replies any more (still checking them)",
                shortName(op), wait / 1000);
            g_replies = Replies::Check;
            break;
        }
        WaitForSingleObject(g_replyDataEvent, 50);
        poll();
    }
    const double s = seconds(now() - t0);
    bothStats([&](ReplyStats& st) {
        ++st.waits;
        st.waitSeconds += s;
    });
}

void wantAnswer() { g_wantNext = replies(); }

void dropAnswer()
{
    g_wantNext = false;
    g_wanted = 0;
}

bool answer(HRESULT* hr, void* data, uint32_t size)
{
    g_wantNext = false;
    const uint32_t seq = g_wanted;  // stays set while waiting: check() keeps that reply
    if (!seq) return false;
    const LONG64 t0 = now();
    // Until the first reply, the host may still be starting (DXVK, its IDirect3D9).
    const ULONGLONG wait = g_rTotal.received ? kReplyWaitLimitMs : kFirstReplyWaitLimitMs;
    const ULONGLONG limit = GetTickCount64() + wait;
    poll();
    Progress progress;
    while (g_checking && g_answer.seq != seq) {
        if (hostGone()) break;
        if (onlyRenderer()) {  // no answer of the game's to fall back on: as long as the host gets on with it
            if (hung(progress, g_rTotal.received > 0)) break;
        } else if (GetTickCount64() > limit) {
            log("host replies: no answer from the host in %llu s; the game uses its own", wait / 1000);
            break;
        }
        WaitForSingleObject(g_replyDataEvent, 50);
        poll();
    }
    g_wanted = 0;
    const double s = seconds(now() - t0);
    bothStats([&](ReplyStats& st) {
        ++st.answers;
        st.answerSeconds += s;
    });
    if (g_answer.seq != seq || !g_answer.ran) {
        bothStats([](ReplyStats& st) { ++st.noAnswer; });
        return false;
    }
    *hr = g_answer.hr;
    if (data && size && g_answer.hr == S_OK) std::memcpy(data, g_answer.data, std::min(size, g_answer.n));
    return true;
}

void close()
{
    if (!g_streaming) return;
    g_closing = true;  // the host going now is no reason to end the game (and this may be DllMain)
    // The last replies: the host still has to run what's in the ring.
    const ULONGLONG limit = GetTickCount64() + 2000;
    while (g_checking && !g_pending.empty() && GetTickCount64() < limit && !hostGone()) {
        WaitForSingleObject(g_replyDataEvent, 50);
        poll();
    }
    if (g_rTotal.asked) {
        log("host replies: %llu of %llu received; round trip median %.2f ms, 95%% %.2f ms, max %.1f ms; %llu "
            "mismatches, %llu data mismatches, %llu the host couldn't run, %llu other success codes (timing), %llu "
            "device lost in the game only; waited %.2f s for them in all, %.2f s for the host to catch up",
            g_rTotal.received, g_rTotal.asked, percentile(g_rTotal.ms, 0.5), percentile(g_rTotal.ms, 0.95),
            g_rTotal.ms.empty() ? 0.0f : *std::max_element(g_rTotal.ms.begin(), g_rTotal.ms.end()),
            g_rTotal.mismatches, g_rTotal.dataMismatches, g_rTotal.notRun, g_rTotal.otherSuccess,
            g_rTotal.deviceLost, g_rTotal.waitSeconds, g_rTotal.paceSeconds);
        if (g_rTotal.answers)
            log("host replies: the host's answers: %llu used instead of the game's (%llu of them with no answer of the "
                "game's to check), waited %.2f s for them; %llu times the host had no answer and the game used its own",
                g_rTotal.answers - g_rTotal.noAnswer, g_rTotal.unchecked, g_rTotal.answerSeconds, g_rTotal.noAnswer);
    }
    if (const std::string d = direct3DStats(false); !d.empty()) log("host replies: %s", d.c_str());
    g_checking = false;
    g_streaming = false;
    g_ring->writerClosed.store(1, std::memory_order_release);
    SetEvent(g_dataEvent);
    log("host: stream closed after %.1f MB (waited for ring space %llu times, %.2f s in all)",
        g_total.bytes / 1048576.0, g_total.waits, g_total.waitSeconds);
}

std::string direct3DStats(bool onlyIfNew)
{
    unsigned answers = 0, differ = 0, only = 0;
    for (const auto& [op, t] : g_d3dTally) {
        answers += t.answers;
        differ += t.differ;
        only += t.only;
    }
    if (!answers || (onlyIfNew && answers == g_d3dReported)) return {};
    if (onlyIfNew) g_d3dReported = answers;
    std::string line = "IDirect3D9 answers from the host: " + std::to_string(answers - only) + " checked, " +
                       std::to_string(differ) + " differ" +
                       (only ? ", " + std::to_string(only) + " the only answer (no DXVK in the game)" : "") + " (";
    bool first = true;
    for (const auto& [op, t] : g_d3dTally) {
        std::string name = shortName(op);
        if (name.rfind("IDirect3D9_", 0) == 0) name.erase(0, 11);
        else if (name.rfind("IDirect3DDevice9_", 0) == 0) name = "device " + name.substr(17);
        line += (first ? "" : ", ") + name + " " + std::to_string(t.answers);
        if (t.differ) line += " (" + std::to_string(t.differ) + " differ)";
        if (t.vary) line += " (" + std::to_string(t.vary) + " vary)";
        first = false;
    }
    return line + ")";
}

std::string stats()
{
    if (!g_started || (!g_streaming && !g_total.bytes)) return {};  // never streamed: nothing to say
    char line[256];
    snprintf(line, sizeof line,
             "host%s: %.1f MB sent this interval (%.1f MB in all); waited for ring space %llu times, %.1f ms",
             g_streaming ? "" : " (stopped)", g_interval.bytes / 1048576.0, g_total.bytes / 1048576.0, g_interval.waits,
             g_interval.waitSeconds * 1000.0);
    g_interval = {};
    return line;
}

std::string replyStats(double frames)
{
    if (!g_rTotal.asked) return {};
    ReplyStats& s = g_rInterval;
    char line[1024];
    int n = snprintf(line, sizeof line,
                     "replies%s: %llu this interval (%.1f/frame), round trip median %.2f ms, 95%% %.2f ms, max %.1f ms",
                     g_checking ? "" : " (stopped)", s.received, s.received / frames, percentile(s.ms, 0.5),
                     percentile(s.ms, 0.95), s.ms.empty() ? 0.0f : *std::max_element(s.ms.begin(), s.ms.end()));
    // The busiest ops' medians.
    std::vector<std::pair<size_t, lb::Op>> ops;
    for (const auto& [op, v] : s.byOp) ops.push_back({v.size(), op});
    std::sort(ops.rbegin(), ops.rend());
    for (size_t i = 0; i < ops.size() && i < 4 && n > 0 && n < static_cast<int>(sizeof line); ++i)
        n += snprintf(line + n, sizeof line - n, "%s%s %.2f ms", i ? ", " : " (median: ", shortName(ops[i].second),
                      percentile(s.byOp[ops[i].second], 0.5));
    if (!ops.empty() && n > 0 && n < static_cast<int>(sizeof line)) n += snprintf(line + n, sizeof line - n, ")");
    if (n > 0 && n < static_cast<int>(sizeof line))
        n += snprintf(line + n, sizeof line - n,
                      "; %llu mismatches, %llu data mismatches, %llu not run, %llu other success codes, %llu device "
                      "lost (game only); %zu outstanding",
                      s.mismatches, s.dataMismatches, s.notRun, s.otherSuccess, s.deviceLost, g_pending.size());
    if (s.waits && n > 0 && n < static_cast<int>(sizeof line))
        n += snprintf(line + n, sizeof line - n, "; waited %.2f ms/frame", s.waitSeconds * 1000.0 / frames);
    if (g_present && n > 0 && n < static_cast<int>(sizeof line))
        n += snprintf(line + n, sizeof line - n, "; paced: waited for the host %.2f ms/frame%s",
                      s.paceSeconds * 1000.0 / frames, g_pacing ? "" : " (pacing off)");
    if (s.answers && n > 0 && n < static_cast<int>(sizeof line))
        n += snprintf(line + n, sizeof line - n, "; the host's answers: %.1f/frame, waited %.2f ms/frame",
                      s.answers / frames, s.answerSeconds * 1000.0 / frames);
    if (s.unchecked && n > 0 && n < static_cast<int>(sizeof line))
        n += snprintf(line + n, sizeof line - n, " (%.1f/frame with nothing of the game's to check)", s.unchecked / frames);
    if (s.noAnswer && n > 0 && n < static_cast<int>(sizeof line))
        snprintf(line + n, sizeof line - n, "; %llu times no answer from the host (the game used its own)", s.noAnswer);
    g_rInterval = {};
    return line;
}

}  // namespace proxy::host
