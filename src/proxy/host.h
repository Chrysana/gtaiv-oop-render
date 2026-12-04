// The render host (milestone 3): RenderHost.exe, 64-bit, started by the
// proxy, replays the game's command stream through x64 DXVK.
//
// First step, the live mirror (D3D9Proxy.ini [Proxy] Host=mirror, loopback
// mode only): the stream a capture would write to a file (capture.h) goes
// into a shared-memory ring (ring.h) instead, and the host replays it as the
// game plays. The game still renders through its own DXVK, so nothing the
// game sees changes: this tests the ring, the host and live decoding.
//
// Step 2b, the replies: records of sync calls ask the host for its answer
// (protocol.h, kFlagReply), and the host sends its result and outputs back
// on a second ring. The game still uses its own DXVK's answer, and checks the
// host's against it. The periodic report shows how long the round trips take
// (from the record going into the ring to the host finishing the call).
//
// Step 3a, the host presents (Host=present): the host's device goes on the
// game's window (the stream records it), so what the player sees is the
// host's frame. The game's own DXVK carries on with everything else, but on
// a hidden window of the proxy's, windowed and without vsync, so it never
// touches the game's window. The game's Present waits while the host is more
// than HostFramesAhead frames behind (counted by the host's Present replies),
// which keeps the latency down and paces the game to the host's display. If
// the host goes away, the game's Present goes to the game's window again.
//
//   Host=mirror|present    on (environment: D3D9PROXY_HOST)
//   HostPath=<exe>         default renderhost\RenderHost.exe next to the proxy
//                          (D3D9PROXY_HOST_PATH)
//   HostArgs=<args>        added to the host's command line, e.g. --show or
//                          --dump 600 menu.bmp (D3D9PROXY_HOST_ARGS)
//   HostRingMB=<n>         the ring's size, default 64
//   HostReplies=<mode>     check (default): replies are checked as they come in;
//                          the game never waits for them.
//                          wait: every call that asked waits for its reply, as
//                          it will once the host answers for real (step 3). The
//                          game's own DXVK has already presented, so this costs
//                          more than step 3 will: it's for measuring.
//                          off: no replies (D3D9PROXY_HOST_REPLIES; present
//                          needs them, so it turns off into check)
//   HostFramesAhead=<n>    present: how many frames the game may be ahead of
//                          the host's last Present, default 2 (1-8)
//   GameDraws=0            present: the game's DXVK stops drawing (step 3b,
//                          loopback.h), and query GetData takes the host's
//                          answer (D3D9PROXY_GAME_DRAWS; default 1)
//
// Step 4, no DXVK in the game, starts with IDirect3D9: the host starts at the
// first Direct3DCreate9 (not at the first device), and IDirect3D9's queries
// and failed CreateDevice calls go to it too (adapter.cpp), and so do the
// device's own queries (device_queries.cpp, step 4b). For now the game checks
// those answers against its own DXVK's, like the replies in step 2b.
//
// Step 4c part 3, the host's answers (Host=present, HostAnswers=1, the
// default): those queries, Reset and TestCooperativeLevel wait for the host's
// reply, and the game gets the host's answer; its own DXVK is still asked, to
// check against. Present tells the game D3D_OK (the host's reply is checked,
// and still paces the game). Query GetData doesn't ask the game's DXVK at all
// (whether a query is done is only timing): the host's answer is the only one.
// If the host has no answer, the game falls back to its own DXVK's.
//   HostAnswers=0          off: the game takes its own DXVK's answers, and the
//                          host's are only checked (D3D9PROXY_HOST_ANSWERS)
//
// If the host exits, or gets nothing done for HostHangSeconds while the ring
// is full, the proxy stops streaming (logged) and the game carries on. In
// wait mode, a reply that takes over 5 s ends the waiting (checking carries on).
//
// Milestone 5b, the host stops mid-game with no DXVK in the game
// (GameDxvk=0): nothing else can draw, so the game can't carry on. If the
// host exits, crashes, says its GPU device was lost, or gets nothing done
// (reads nothing, answers nothing) for HostHangSeconds while the game waits
// for it (a Present ahead of it, an answer, ring space), the proxy ends the
// host if it's still there, minimizes the game's window, shows a message (the
// reason from the host's exit code, that progress since the last save is
// lost, where the logs are) and ends the game (ring::kGameExitHostLost). The
// message is shown by RenderHost.exe --message, which stays up after the
// game has gone (in the game, the box's OK took no mouse clicks: run 26); only
// if that can't start is it shown in the game, which ends after OK. With
// GameDxvk=0 the game's waits for the host have no time limit of their own:
// they last as long as it gets on with it.
//   HostHangSeconds=<n>    default 10 (2-300); before the host's first frame,
//                          at least 30 (D3D9PROXY_HOST_HANG_SECONDS)
//   HostLostMessage=0      no message box (the bench tests); the game still
//                          ends (D3D9PROXY_HOST_LOST_MESSAGE)
//
// Milestone 5a, the start: start() waits until the host says it's ready (its
// DXVK loaded, its IDirect3D9 made, the rings from the same build). With
// GameDxvk=0 the host starts at the first export call, so if it can't start
// the game loads its own D3D9 instead (loopback.h).
//   HostStartSeconds=<n>   how long to wait for it, default 15 (1-120); then
//                          it's ended (D3D9PROXY_HOST_START_SECONDS)
#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <string>

#include "protocol.h"

namespace proxy::host {

bool configure();  // from cap::configure(): true if Host=mirror or Host=present
bool presenting();  // Host=present is configured (whether or not the host is still there)
bool gameDraws();   // false: Host=present with GameDraws=0
bool streaming();   // the host is started and still taking the stream
// Makes the rings, starts the host and waits until it's ready (at the first
// Direct3DCreate9, or with GameDxvk=0 at the first export call). False on
// failure (logged): then the host is ended and its rings let go. Only tries once.
bool start();
// Appends bytes to the ring, waiting for space if it's full. False once the
// host is gone (then the stream has stopped).
bool write(const uint8_t* data, size_t bytes);
void close();  // no more data: waits briefly for the last replies, then the host finishes and exits

bool replies();  // records should ask for replies (streaming, and HostReplies isn't off)
bool answers();  // step 4c part 3: the game takes the host's answers (Host=present, HostAnswers=1, replies on)
bool answersConfigured();  // Host=present with HostAnswers=1 (whether or not the host has started)
// A record that asked for a reply has gone into the ring: `game` is the
// game's own result, with `n` bytes of output at `data` to compare, and
// `sentAt` is sendTime() from just before it went in (the round trip starts
// there). Takes in the replies that have arrived; in wait mode, waits for this one.
// A `note` is logged with both answers when the reply comes back. check=false:
// the game has no answer of its own (`game` is ignored), so there's nothing to compare.
long long sendTime();
void sent(lb::Op op, HRESULT game, const void* data, uint32_t n, long long sentAt, const char* note = nullptr,
          bool check = true);

// The host's answer instead of the game's: call wantAnswer() before the
// record that asks for a reply is sent, then answer() waits for that reply
// (up to 5 s; 30 s before the host's first reply, while it starts) and copies
// the host's output (at most `size` bytes) to `data` if its result is S_OK.
// False if there's no answer (the host is gone, or it couldn't run the call).
void wantAnswer();
bool answer(HRESULT* hr, void* data, uint32_t size);
void dropAnswer();  // wantAnswer() without answer(): forget it

// The host's answer replaces the game's, when answers() is on: construct it
// before the record that asks for a reply, call take() once that record has
// gone out. take() leaves `hr` and `data` alone if there's no answer.
class HostAnswer {
public:
    HostAnswer() : on_(answers())
    {
        if (on_) wantAnswer();
    }
    ~HostAnswer()
    {
        if (on_ && !taken_) dropAnswer();
    }
    HostAnswer(const HostAnswer&) = delete;
    HostAnswer& operator=(const HostAnswer&) = delete;
    explicit operator bool() const { return on_; }
    bool take(HRESULT* hr, void* data = nullptr, uint32_t size = 0)
    {
        if (!on_ || taken_) return false;
        taken_ = true;
        return answer(hr, data, size);
    }

private:
    bool on_;
    bool taken_ = false;
};

// IDirect3D9's answers (step 4): how many the host gave and how many differ
// from the game's, per method. Empty if none, or (onlyIfNew) none since the last call.
std::string direct3DStats(bool onlyIfNew);
std::string stats();                    // one line for the periodic report, empty if not streaming
std::string replyStats(double frames);  // the replies' line, empty if there are none

}  // namespace proxy::host
