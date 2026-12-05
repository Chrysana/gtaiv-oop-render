# Status and next steps

Last updated: 2026-12-04. For the plan and the detailed findings, see
[ROADMAP.md](ROADMAP.md). For how to build and use each tool, see
[README.md](README.md).

## Resume here (2026-12-04)

**Where it stopped:** **5c is done** (run 27, in game, 2026-12-04). The
render host never outlives the game. Run 27a: `GTAIV.exe` ended in Task
Manager with the host working; the host logged `stopped: the game exited`
and its whole summary (6,894 frames, 0 errors) and exited. Run 27b: the
host hung at frame 3600, `GTAIV.exe` was ended ~18 s later, and 10 s after
that the host logged `the game exited 10 s ago and the host is still here
(replaying, frame 3600): stuck; ending it (code 261)` and went. In short:
- **How:** a thread in the host (`watchGame`, host `main.cpp`) waits on the
  game's process. The main loop already stops when the game exits (`stopped:
  the game exited`, then its summary). If it hasn't finished `--exit-grace`
  seconds after the game went (default 10), it's stuck (in a D3D call, as on
  a GPU hang, or in its teardown): the thread logs where (`starting`,
  `replaying` and the frame, or `finishing`) and ends the process with exit
  code 261. The line goes straight to the log file, not through the CRT's
  stdout, whose lock the stuck thread may hold.
- **Not a job object** (as ROADMAP planned): one that kills the host when
  the game's last handle closes would kill it at every game exit too,
  normal ones included, before its summary; and a host whose own threads
  can't run is one a job couldn't do much more for.
- **Bench:** 22 modes pass. `host-nodxvk-gamekilled` ends proxytest 3 s in,
  as Task Manager would: the host was gone 0.2 s later (exit code 0, `the
  game exited` and the summary in its log). `host-nodxvk-gamekilled-stuck`
  does the same with the host hung (`--fail-after 30 hang`, `--exit-grace
  2`): gone 2.1 s later, exit code 261, `the game exited 2 s ago and the host
  is still here (replaying, frame 30): stuck; ending it (code 261)`.
- **gta-mode:** `-HostHangSeconds <n>` sets `HostHangSeconds=` (for run 27's
  session B, so the proxy doesn't end the hung host before the game is
  ended).
- The message after 5b (`RenderHost.exe --message`) is a `RenderHost.exe`
  that outlives the game on purpose; it isn't the streaming host.

**Before that, 5b was done** (run 26, in game, 2026-12-04). With no
DXVK in the game, the render host stopping mid-game ends the game cleanly
with a message. Sessions A to C (host ended in Task Manager, hung,
crashed) each gave the right reason, code 91 and no host left, but the
message box, shown in the game's process, took no mouse clicks. **Run 26d
checked the fix: the message now comes from `RenderHost.exe --message`, a
process of its own; the game's window went and the message came at the
same moment, and the mouse clicked OK.** In short:
- **What counts:** the host exits (any code), crashes (an exception code;
  it logs where and writes `RenderHost.dmp` next to its log), says its GPU
  device was lost (its own `Present` says lost, windowed, so it's the GPU:
  exit code 260), or gets nothing done (reads nothing, answers nothing)
  for `HostHangSeconds` (default 10; 30 before its first frame) while the
  game waits for it. With `GameDxvk=0` the game's waits (pacing, the
  host's answers, ring space) no longer give up after 5 s: they last as
  long as the host gets on with it.
- **Then** (`host.cpp`, `endGame`): the proxy ends the host if it's still
  there, minimizes the game's window, and starts `RenderHost.exe --message
  <text>` (the reason, progress since the last save lost, where the logs
  are; the host's `main.cpp` shows it before opening any log). It lets that
  process take the foreground, waits until its window is up (at most 5 s),
  then `TerminateProcess` with code 91. The game doesn't wait for OK. If
  the message process can't start, the box is shown in the game as before
  and the game ends after OK. `HostLostMessage=0` leaves the message out
  (bench). With the game's DXVK loaded nothing changes.
- **Why a process of its own:** in run 26 the box in the game's process
  showed the cursor but took no clicks. GTA IV reads the mouse through
  DirectInput (and has a `SetWindowsHookExA` hook), and would let go of it
  only on its window thread, which is stuck waiting for the proxy. Which of
  the two held the clicks wasn't pinned down. With the game ended, neither
  is left, and neither is its borderless window over the screen.
- **Bench:** 20 modes pass. `host-nodxvk-quits`, `-crashes`,
  `-devicelost` and `-stalls` use the host's `--fail-after <n>
  hang|crash|device-lost` (and `--quit-after`). `host-nodxvk-message`
  leaves the message on: proxytest must end with 91 while the message's
  window (`GTA IV: the renderer stopped`) is still up with the reason,
  then the test closes it. Mouse clicks can only be checked in game
  (proxytest doesn't take the mouse).
- **Untested:** whether DXVK reports a real driver reset as a lost device
  (if it crashes or hangs instead, that's caught too). Optional in game:
  `dxcap -forcetdr`.

**Before that, 5a was done** (run 25, in
game). If the render host can't start, the game runs on its own DXVK, the
normal game, and the log says why:
- **When:** with `GameDxvk=0` the host starts at the first export call
  (`decideGameDxvk`), not at the first `Direct3DCreate9`, and
  `host::start()` waits for its `Ready`: its DXVK loaded, its IDirect3D9
  made. It's ready ~0.13 s after it starts (bench), and in runs 23 and
  24b the first export call came ~1 s before `Direct3DCreate9`, so this
  costs the game nothing.
- **What counts as not starting:** the exe isn't there; it exits during
  its start (no DXVK, a D3D9 that fails, or the rings from another build:
  the ring header now carries the proxy's stream version and op table
  hash, ring version 3); or it isn't ready within `HostStartSeconds`
  (default 15; then the proxy ends it).
- **Then:** the host's rings and handles are let go, `Mode` falls back to
  pass-through (deferred creates and lock staging re-read as off), and
  `exports.cpp` loads `Real=` (FusionFix's DXVK, `dxvk_d3d9.dll`) as with
  no host at all. The log: `host: ... isn't there` or `host: started
  RenderHost.exe (pid N), but <why>; not streaming`, then `GameDxvk=0: the
  render host didn't start (see above): ... (pass-through ...)`.
- **Bench:** 15 modes pass. The three new ones, `host-nodxvk-nohost`,
  `-hostfails` and `-hosthangs`, check that proxytest runs as pass-through
  on its own DXVK with the reason logged and no `RenderHost.exe` left. The
  host has a test switch for the last, `--hang-at-start`.
- **Not covered by 5a:** a plain game (no FusionFix, no DXVK) has no
  `dxvk_d3d9.dll` to fall back to; its fallback would be Windows' D3D9
  (`Real=`), for the release's plain-game install to set. The host dying
  *after* it was ready is 5b.

**Next:** run 28 (plan below, "Run 28"): 5d's in-game checks (fullscreen,
focus, Windows events) and 5e's first step (does the phone camera read a
frame back?). Then the rest of 5e (read-backs and the calls GTA IV never
makes).

**Before that, milestone 4 was completed.** Run 24 measured it: the
same 14-minute route, played as the game normally runs and with no DXVK in
the game. **Peak address space use fell from 3,638 to 1,943 MB (−1,695 MB),
and the lowest largest free block rose from 331 to 1,890 MB.** With DXVK in
the game, the largest free block fell below 500 MB at 81 s and SISCO's brake
cut its budget from 4000 to 2133 MB; without it, the largest free block never
went below 1,890 MB and SISCO kept 4000 MB all session (see "Run 24" below).
Step 4c (the game's DXVK not loaded at all) was tested in runs 19–23.

**Part 4b: no DXVK in the game** (`GameDxvk=0`, `gta-mode.ps1
-NoGameDxvk`):
- **The switch** (`loopback.cpp`, `decideGameDxvk`): it needs
  `Mode=loopback`, `Host=present`, `GameDraws=0`, `HostAnswers=1`,
  `DeferCreates=1` and `StageLocks=1`, without `ShadowVerify`. If one is
  missing, the log names it and DXVK is loaded as before. It's decided at
  the first export call, before DXVK would load.
- **The proxy's exports** (`exports.cpp`): `D3DPERF_*` and the other
  exports are stubs with DXVK's signatures. `Direct3DCreate9` gives the
  proxy's own IDirect3D9 (none if the host isn't running, so the game
  says it can't start Direct3D). `Direct3DCreate9Ex` says
  `D3DERR_NOTAVAILABLE`; GTA IV doesn't call it.
- **Nothing decodes the command buffer in the game**: each flush goes to
  the host only.
- **`CreateDevice` and `Reset`** (`proxy.cpp`) run DXVK's checks on the
  game side (`CreateDeviceEx`, `ValidatePresentationParameters`), so the
  game's first try, a pure device without a vertex processing flag, still
  fails. They fill the present parameters in as DXVK does
  (`NormalizePresentParameters`) and take the host's answer. The host's
  device is on the game's window. `D3DRS_POINTSIZE_MAX` comes from the
  host's caps.
- **IDirect3D9 and the device** count their own references. `Present`
  says `D3D_OK` while the host takes the stream, and `D3DERR_DEVICELOST`
  (logged once) when the host is gone. `GetContainer` is answered from
  the wrappers. The interop query gets the stub (`Interop=stub`, run 6),
  whatever `Interop=` says. IDirect3D9's and the device's queries take
  the host's answer, with nothing to check it against. Without an
  answer they fail.
- **A call that would reach a real object** (the generated sync calls,
  cache and shadow misses) gets `noReal` (`proxy.h`):
  `D3DERR_INVALIDCALL`, a null out pointer, or 0. That is DXVK's answer
  for the cases that get there: a level or swap chain that doesn't
  exist, a null size. The first of each is logged (`no DXVK: <method>
  ...`), and all are counted in a line at the end (`calls without a real
  object (no DXVK): ...`). Run 22 says GTA IV makes none of them.
- **The host's answers** with nothing to check against are counted per
  method too: `IDirect3D9 answers from the host: N checked, 0 differ, M
  the only answer (no DXVK in the game) (...)`.
- **Bench:** all 12 modes pass, including the new `host-nodxvk`.
  proxytest runs with no DXVK in its process for ~6,000 frames, with a
  Reset, the probe device and the window showing the host's frames. The
  only calls without a real object are the three DXVK fails too, which
  proxytest makes on purpose. The host replays with 0 errors. In that
  mode proxytest leaves out what needs DXVK and GTA IV never calls:
  read-only locks, volume textures, `GetType`, `GetDataSize`,
  `GetStreamSourceFreq`, and a texture only a state block holds.

**Waiting on:** the Nvidia tester's results. `GTAIV-render-test-fbe79cc.zip`
went out first; `GTAIV-render-test-8654031.zip` (with lock staging, kept
copies and the device queries) is built and self-tested, to send if they
haven't run the first. Keep `build\package\symbols-fbe79cc\` and
`symbols-8654031\` until their results are read. See "Next: the test
package on an Nvidia PC" below.

**Switches for comparison runs** (`gta-mode.ps1`, all with `-Dev
-Loopback`): `-NoStageLocks`, `-StageWatch` (a diagnostic: reads before
writes and touches after Unlock, with the code address), `-NoDeferCreates`.
`-NoGameDxvk` (with `-RenderHost -Present -NoGameDraws`) leaves DXVK out of
the game.

## Where things stand

| Milestone | State |
|---|---|
| 0 / 0b: address-space profiler (`AddrSpaceDiag.asi`) | Done |
| Live monitor (`AddrSpaceMon.exe`, x64) | Done |
| 1a / 1b: D3D9 pass-through proxy (`vulkan.dll`), every object wrapped | Done. No wrapper leaks; the proxy itself uses under 2.3 MB |
| Cross-process window prototype (`src/proto/window`) | Done. x64 DXVK renders into a 32-bit process's window, in both child and direct mode. **Direct mode is plan A** |
| 2a: loopback command buffer (`Mode=loopback`) | Done and **tested in game**: 9.5 min at a steady 60 fps, 0 stale handles, 1 harmless deferred failure |
| 2b: shadow state (`shadow.*`) | **Tested in game** (verify run, 2026-11-27): 0 mismatches. ~90 lookups/frame still find the state unknown (see below) |
| 2b+: per-object caches (`cache.cpp`: GetDesc, GetSurfaceLevel & co.) | **Tested in game**: 0 mismatches, ~88 answers/frame checked |
| Game-side reference counts, checked against DXVK (`wrappers.cpp`) | **Tested in game**: 0 mismatches over ~9 million AddRef/Release |
| Deferred AddRef/Release (`Ref_*` and `FreeHandle` commands) | **Tested in game** (run 4): 0 mismatches over ~7.7 million deferred AddRef/Release, alt-tab Resets survive |
| State-block-aware shadow | **Tested in game** (run 4): 0 mismatches, every state-block Apply followed (0 clears) |
| 2c: capture to file + replayer (`capture.*`, `protocol.h`, `src/replay`) | **Tested in game** (run 3): a 1,300-frame game capture replays in a 64-bit process through DXVK 3.1.1 x64 with 0 errors, and its frames match the game's. Capturing dynamic buffers is now staged (it dropped the game to 2–6 fps) |
| **Milestone 2** | **Complete** |
| 1c: DXVK interop (`interop.cpp`) | **Done** (runs 5 and 6): SISCO only checks that the query succeeds. With the proxy's own answer (`Interop=stub`, no Vulkan in the game), SISCO sees DXVK and behaves exactly as with the real interface |
| **Milestone 1** | **Complete** |
| 3, step 1: the live mirror (`host.cpp`, `ring.h`, `src/host`) | **Tested in game** (run 7): `RenderHost.exe` mirrored 9 minutes of play live through x64 DXVK, 31,832 frames, **0 errors**, at 60 fps and 15–45% busy. Its dumped frames are the game's |
| 3, step 2a: buffer locks without round trips (`staging.cpp`) | **Tested in game** (runs 8, 8b): sync calls per frame ~890 → median 8, a steady 60 fps, no ring waits, host 0 errors. The copies are write-watched, so only written pages travel. Run 8's heavy scene (whole-buffer locks, ~100 MB a frame before the fix) hasn't been replayed since the fix |
| 3, step 2b (first part): `GetLevelDesc` and `GetFVF` on the game side | **Tested in game** (run 9, verify): 0 mismatches over 1.35 million cached answers checked against DXVK. The shadow no longer has to ask for `GetFVF` |
| 3, step 2b: the reply channel (`host.cpp`, `src/host`) | **Tested in game** (run 10, 2026-11-28): 146,337 replies, **0 mismatches**, host 0 errors over 23,228 frames. Run 10b (every call waits): 190,725 replies, 0 mismatches, waiting costs 0.3–1.3 ms a frame. The host replies to every recorded sync call (and query `GetData`) on a second ring, and the game checks each reply against its own DXVK's answer. Round trips: median ≤ 0.3 ms, 95% under 2.5 ms in play, spikes of 150–180 ms when the host falls behind |
| 3, step 3a: the host presents into the game's window (`Host=present`) | **Tested in game** (run 11, 2026-11-28): what the player sees is the host's frame, 58.5–60 fps, the game waiting for the host ≤ 0.44 ms a frame, 0 reply mismatches, host 0 errors. The game's DXVK renders to a hidden window, the host's device is on the game's window, the game is paced by the host's `Present` replies, and it presents itself again if the host goes away. proxytest reads its window back and finds the frames, with the host and after it quits |
| 3, step 3b: only the host draws (`GameDraws=0`) | **Tested in game** (run 12, 2026-11-28): 11 minutes with every frame drawn by the host alone, ~3,400 draws a frame skipped in the game, 59–60 fps, 0 reply mismatches, host 0 errors, no read-backs. The game's decoder skips draws and clears; event-query `GetData` takes the host's answer; a read-back turns drawing back on. GTA IV makes no read-backs (run 3's capture) |
| 3: the host's DXVK config (`src/host/dxvk.conf`) | **Tested in game** (run 13, 2026-11-28): the game's DXVK profile (3 of its 4 settings) for `RenderHost.exe`; its DXVK applies them, and `test-proxy.ps1` checks that. Plus `tools\gpu-log.ps1`: GPU and CPU use per process during a run |
| **Milestone 3** | **Complete** (2026-11-28): every frame on screen is drawn by `RenderHost.exe` (x64 DXVK); the game's DXVK draws nothing and uses ~0.5% of the GPU |
| 4a: the host answers IDirect3D9 (`adapter.cpp`) | **Tested in game** (run 14, 2026-11-28): **4,032 answers, 0 differ**. The host starts at the first `Direct3DCreate9`; all 12 IDirect3D9 queries and failed CreateDevice calls go to it too, and the game checks its answers. One fix found on the bench: the driver DLL's name is per bitness |
| 4b: the host answers the device's queries (`device_queries.cpp`) | **Tested in game** (run 15, 2026-12-01): 4,051 answers, 0 differ, the game's own focus window, no `device mismatch`. `TestCooperativeLevel`, `GetAvailableTextureMem`, `GetDeviceCaps`, `GetDisplayMode` and `GetNumberOfSwapChains` are recorded, the host runs them on its device, and the game checks the answers (bench: 0 differ). `GetCreationParameters` is answered on the game side from what the game passed to `CreateDevice`: with `Host=present` the game's DXVK used to report our hidden window as the focus window |
| 4: texture and static buffer locks on the game side (`transient_staging.cpp`) | `LockRect` of textures, cube faces and lockable surfaces, and `Lock` of buffers outside the dynamic default pool, get a buffer of the proxy's for that lock; Unlock sends `UploadRect`/`UploadBuffer` commands, which the game's DXVK (loopback decoder) and the host both apply. Nothing is kept after Unlock. Parts the game leaves unwritten (found by a marker pattern) are left out of the upload, so they keep their old contents on both sides. GTA IV leaves parts of nearly every streamed buffer lock unwritten (run 15). Textures in float formats keep a game-side copy of the whole level: GTA IV reads them back through ordinary locks (found with `StageWatch=1`, runs 16–17b). **Tested in game** (run 18, 2026-12-01): smooth, 58.5–60 fps. `StageLocks=0` (`gta-mode.ps1 -NoStageLocks`) turns it off |
| 4c, step 2: the object getters on the game side (`cache.cpp`) | **Tested in game** (run 20, 2026-12-02: 641,778 cached answers checked, 0 mismatches; sync calls down to `Present` and `GetData`, 59.5–60 fps): `GetSwapChain`, `GetBackBuffer` (device and swap chain) from cached implicit wrappers, emptied before a `Reset`; shaders' `GetFunction` from the bytecode the deferred create kept; `GetDevice` on every object from the device wrapper |
| 4c, step 1: creates on the game side (`deferred_creates.cpp`) | **Tested in game** (run 19, 2026-12-01: 72,650 creates, 0 descriptions differed, 58.8–63.3 fps): textures, cube textures, buffers, shaders and vertex declarations get a wrapper at once (handle, description from the arguments); the create goes into the stream as the capture's record, the loopback decoder makes the real object and binds it, checking the description (bench: 0 differ). `DeferCreates=0` (`gta-mode.ps1 -NoDeferCreates`) turns it off |
| 3: fullscreen shown borderless (`Host=present`) | **Built** (2026-11-28): when the game asks for fullscreen, its window becomes borderless over its monitor (no mode change) and the host keeps to the asked-for refresh rate. For the test package (the base game asks for fullscreen); `host-present-fullscreen` in `test-proxy.ps1` |
| Test package (`tools\make-test-package.ps1`) | **Built** (2026-11-28): a .zip for a tester with the plain Steam game (Nvidia, no FusionFix): baseline and render-host sessions with AddrSpaceMon, results zipped on their Desktop, game folder put back. Self-tested before zipping |
| 4c, step 3: the host's answers (`HostAnswers`, host.h) | **Tested in game** (run 21, 2026-12-02): IDirect3D9's and the device's queries, `TestCooperativeLevel` and `Reset` take the host's answer (the game's DXVK checks it, 0 differ); `Present` tells the game `D3D_OK`; query `GetData` asks only the host and is the only sync call left a frame; `GetFVF` from the FVF worked out at the declaration's create (verify: 0 mismatches) |
| 4c, step 4a: nothing GTA IV calls needs the game's DXVK | **Tested in game** (run 22, 2026-12-02: the only sync calls in a 6-minute session are `GetData`, the host-answered `GetDeviceCaps`, `GetDisplayMode` and `Reset`, and the last `Release`; verify 0 mismatches over 1.53 million cached answers): queries, state blocks, texture levels and the device's swap chain, back buffers and depth stencil made on the game side; the shadow starts from DXVK's defaults at `CreateDevice` and each `Reset`; the device's count kept on the game side. The game's DXVK is still loaded, to check against |
| 4c, step 4b: no DXVK in the game (`GameDxvk=0`) | **Tested in game** (run 23, 2026-12-02: a 5-minute session with two Resets, no DXVK or GPU driver in the game process, no call that needed a real object, host 0 errors, ~60 fps; peak address space 1,879 MB against run 22's 3,523). The proxy loads no DXVK; `CreateDevice` and `Reset` run DXVK's checks, fill the present parameters in and take the host's answer; counts, `Present` and `GetContainer` on the game side; calls that would need a real object get DXVK's failure (`noReal`, logged and counted). Then measuring the address space |
| 4: measuring the address space (run 24) | **Done** (2026-12-03): the same 14-minute route, normal game against no DXVK in the game. Peak use 3,638 → 1,943 MB, lowest largest free block 331 → 1,890 MB; the GPU driver's 747 MB and ~930 MB of unrecorded memory gone; SISCO's brake (budget 4000 → 2133 MB) not needed |
| **Milestone 4** | **Complete** (2026-12-03): the game runs with no DXVK and no GPU driver in its process, and gets ~1.7 GB of its address space back |
| 5a: the host can't start → the game's own DXVK (`host.cpp`, `loopback.cpp`) | **Tested in game** (run 25, 2026-12-03): a host that exits during its start, and one that hangs (ended after 15 s); each time the game ran as normal on FusionFix's DXVK, the reason logged. Bench: missing, exits, hangs. The host starts at the GameDxvk=0 decision and must say `Ready` within `HostStartSeconds`; otherwise pass-through on `Real=` |
| 5b: the host stops mid-game → a message and a clean exit (`host.cpp`, host `main.cpp`) | **Tested in game** (run 26, 2026-12-04): ended, hung and crashed hosts each gave the right reason, code 91 and no host left. The message comes from `RenderHost.exe --message` (in the game's process its OK took no clicks), and the game ends once it's up: in run 26d the game's window went as the message came, and the mouse worked. The host logs crashes and writes `RenderHost.dmp`, and exits with 260 on a lost device. Bench: 20 modes |
| 5c: the host never outlives the game (host `main.cpp`, `watchGame`) | **Tested in game** (run 27, 2026-12-04): the game ended from Task Manager with the host working (it stopped with its summary) and with it hung (it ended itself 10 s later, code 261, logged). Bench-tested: the host's watchdog thread ends it (code 261, logged) if it's still there 10 s (`--exit-grace`) after the game went; a working host goes at once with its summary. Not a job object: that would kill it at every game exit, before its summary |
| 5 | Started: queries and Reset through the host (tested), 5a, 5b and 5c done, 5d built |
| 6 | Not started |

**Game folder right now:** run 27's last session, 27b (`-Dev -Loopback
-RenderHost -Present -NoGameDraws -NoGameDxvk -HostArgs "--fail-after 3600
hang" -HostHangSeconds 120`), unless `-Normal` was run after it: the host
hangs about a minute in, every time, and the game then stays frozen for 2
minutes. Run `.\tools\gta-mode.ps1 -Normal` before normal
play.

**Crash dumps:** on (`tools\crash-dumps.ps1 -Enable`, minidumps, newest 5
in `crashdumps\`).

**Build state:** both presets build with no warnings. The generated code in
`src/proxy/generated/` is current (`python -I tools\gen_d3d9_wrappers.py`).
`.\tools\test-proxy.ps1` passes in every mode (22), including `host` and
`host-wait` (the render host's replies, 0 mismatches), `host-nodxvk`
(no DXVK in proxytest's process), the three `host-nodxvk-*` modes where
the host can't start (5a), the five where it stops mid-game (5b) and the
two where the game is ended from outside (5c).

**Repository:** public at https://github.com/Chrysana/gtaiv-oop-render
(branch `main`, MIT with the Commons Clause). When a step's state changes,
update `docs/progress.json` and run `python -I tools\gen_progress.py`, so
the README's progress card stays current.

## Run 1 (verify): done, 2026-11-27

12.5 minutes: load, driving through several areas, one alt-tab (Reset), quit
from the menu. **0 shadow, cache or refcount mismatches**, 0 stale handles, a
steady 60 fps. The startup `BeginStateBlock` failure is the game's own
double call. Two findings, both in ROADMAP.md under 2b:
- ~90 shadow lookups per frame still find the state unknown, even in steady
  gameplay: something clears the shadow every frame (likely
  `StateBlock::Apply`). The proxy now reports which Get\* methods hit
  unknown state and how often the shadow is cleared; run 2 will show it.
- The game never releases its device at exit, only its IDirect3D9. The
  totals line is now also logged then.

## Run 2 (capture, no verify): done, 2026-11-27

~6 minutes at a steady 60 fps. **Sync calls per frame: ~590–850** (2a:
~900–2,100). 7.7 million more AddRef/Release matched DXVK. Findings, in
ROADMAP.md under 2b:
- The unknown shadow state came from the back buffer: the game gets and
  releases it ~70 times a frame, and the proxy freed its wrapper at each
  count of 0 (~40k surface wrappers made and destroyed every 10 s). Fixed:
  back buffers and the automatic depth stencil keep their wrappers.
- `StateBlock::Apply` runs 5 times a frame. It no longer clears render
  targets and the depth stencil; sampler states and textures still get
  relearned (~25 lookups a frame).
- The capture stopped after 1.3 s, when the game's short-lived second
  device was released. Fixed: it stops with the last device. The 1.3 s it
  did record replays through DXVK x64 with 0 errors (1,800 shaders, both
  devices).

## Run 3 (verify + capture): done, 2026-11-27

Startup, Niko's apartment, the street outside. **0 mismatches.** The fixes
work: surface wrapper churn fell from ~40,000 to 2 per 10 s, and unknown
shadow lookups from ~90 to ~23 a frame (`GetSamplerState`, `GetTexture`:
state blocks). The capture hit its 4 GB cap after 1,300 frames and **replays
in the 64-bit replayer through DXVK x64 with 0 errors**; the dumped frames
are the game's (apartment, street).

While capturing, the game ran at 2–6 fps: the capture read back dynamic
vertex buffers, whose memory reads at ~96 MB/s (writes: ~23 GB/s). Fixed by
staging those locks in normal memory (ROADMAP.md, 2c). The frame rate came
back to 60 the moment the capture stopped.

## Run 4 (verify, then alt-tab runs): done, 2026-11-27

Tests the deferred AddRef/Release and the state-block shadow.

- **Verify run** (10 min, `-Dev -Loopback -Verify`): **0 refcount
  mismatches** over 7,658,499 deferred AddRef/Release checked against DXVK,
  0 shadow and cache mismatches, 0 loopback errors, 0 stale handles. 2.7–10
  state-block Applies a frame were followed and the shadow was **cleared 0
  times** (5 a frame before), so GTA IV only uses the block kinds already
  handled. This run had no alt-tab Reset.
- **Without verify** (`-Dev -Loopback`): **sync calls per frame, median
  ~480–535** (run 2: ~590–850), with ~300 Get calls a frame answered from
  the shadow.
- **Alt-tab in true fullscreen** (2560x1440, 360 Hz: alt-tab loses the
  device, then TestCooperativeLevel and Reset). The first loopback run hung
  the GPU about 3 s after tabbing back: an AMD driver timeout
  (LiveKernelEvent 141, `amdkmdag.sys`, GPU page fault), then DXVK's
  `VK_ERROR_DEVICE_LOST` on every submission. The Reset itself had returned
  OK and the proxy logged no errors. Reruns: normal mode survived alt-tabs,
  pass-through survived 2 Resets, and loopback survived 2 Resets. So it's 1
  hang in 3 alt-tab Resets through loopback, and none outside it (see open
  questions).

## Run 5 (DXVK interop, 1c): done, 2026-11-27

Two short pass-through runs.
- **Logged:** `SISCO.asi` asks for `ID3D9VkInteropInterface` once and
  releases it at once, **calling no methods**. It only checks whether DXVK
  is there.
- **Refused:** SISCO falls back to looking for `vulkan-1.dll` in the
  process. Its budget, card memory and settings are unchanged.

Decision (ROADMAP.md, 1c): the proxy answers the query itself, with no
Vulkan behind it (`Interop=stub`).

## Run 6 (interop stub): done, 2026-11-27

`-Dev -Interop stub`, about 2 minutes. SISCO's `direct3d` line says
`DXVK (version not found)` again, with no fallback note, and the rest of
its log (card budget 15,419 MB, `-managed`, the size line) is identical to
the runs with the real interface. The stub was released at once, with no
method calls. 1c is done.

## Run 7 (the live mirror): done, 2026-11-27

`-Dev -Loopback -RenderHost`, 9 minutes: the apartment, streets, driving.
- **Host:** replayed 31,832 frames (1.35 billion records, 121 GB of
  stream at ~150–380 MB/s) with **0 errors**, at 60 frames/s and 15–45%
  busy in steady play. It stopped when the game exited, as expected (GTA
  IV never releases its device). Frames 600, 1,800 and 3,600 are the
  game's: the apartment, a street, a drive through a park, HUD included.
- **Game:** 60 fps in 31 of 41 intervals and 58–60 in most of the rest.
  It waited for ring space for ~11 s in all, all of it in the first
  minute, while the host built its pipelines and took ~4 GB of uploads
  (29.9 and 43.6 fps there). After that it waited once in 8 minutes, for
  40 ms. The capture path, with dynamic buffers staged, keeps the game at
  60 fps. The user noticed the waits as several pauses in the first minute
  of play: the longest were 5.0, 2.7 and 1.4 s. In mirror mode they only
  cost play time, since the game waits for the host. Fixes for later: a
  bigger ring, the host warming DXVK's pipeline cache, or (mirror only)
  dropping frames instead of waiting. Once the host renders for real,
  this time moves to its own loading.
- Before it, the DRM startup crash (open questions) hit 3 more times in a
  row. The 4th launch worked.

## Run 8 (buffer locks without round trips): done, 2026-11-27

`-Dev -Loopback -RenderHost`, 6 minutes.
- **It works:** ~220–650 buffer locks a frame answered on the game side.
  Sync calls per frame fell from ~890 to a median of 38 (5–65 in normal
  play: texture `LockRect`, creates, `GetFVF`, `Present`, `GetBackBuffer`,
  query `GetData`). 0 loopback errors, only the usual `BeginStateBlock`
  failure, and the host had 0 errors over 19,959 frames.
- **One problem:** in 4 intervals the staged locks uploaded ~100 MB a
  frame (20–38 GB per 10 s to the host), the game waited for ring space,
  and fps fell to 19–51. The game locked a whole 1.5 MB dynamic buffer
  hundreds of times a frame and wrote only a little of it, and every
  Unlock sent the whole range. The same intervals had up to 263
  `IDirect3DTexture9::GetLevelDesc` calls a frame, which aren't cached yet.
- **Fixed:** the copies are now write-watched memory (`MEM_WRITE_WATCH`),
  so Unlock sends only the 4 KB pages the game wrote, as one or more
  `UploadBuffer` commands (a DISCARD applies to the first only). There's a
  new proxytest check for whole-buffer locks that write a little.

## Run 8b (write-watched copies): done, 2026-11-27

`-Dev -Loopback -RenderHost`, 6.5 minutes. **60 fps in 38 of 39
intervals, and not one wait for ring space**, not even while loading.
Sync calls per frame: median 8 (4–118; the 100+ were the first 30 s of
loading). 36–850 buffer locks a frame answered on the game side, sending
about 75–85% of the bytes locked. At most 3.3 GB per 10 s to the host, and
the host had 0 errors over 23,902 frames, 29% busy.

Run 8's heavy scene didn't come back: no 8th dynamic buffer, and no
`GetLevelDesc` spikes. It began ~2.5 min into run 8, and live wrappers fell
from ~45,600 to ~15,700 during it, so it looks like a big unload (a mission
start, death, taxi skip or save load). The page-only fix is covered by
proxytest but not yet by that scene in the game.

## Run 9 (verify, the new game-side answers): done, 2026-11-27

`-Dev -Loopback -Verify -RenderHost`, ~4.5 minutes. **0 cache, shadow
or refcount mismatches**: 1.35 million cached answers (now including the
computed `GetLevelDesc`) and 3.2 million AddRef/Release checked against
DXVK. The shadow found no state unknown. In run 8b it asked DXVK for
`GetFVF` once a frame, and now it's learned per declaration. The host had
0 errors over 15,811 frames. No `GetLevelDesc` spike like run 8's came up.

## Run 10 (the host's replies): done, 2026-11-28

`-Dev -Loopback -RenderHost`, ~6.5 minutes. No alt-tab: the only `Reset`
is the one at startup.
- **Replies: 146,337 checked, 0 mismatches**, 0 data mismatches, 0 not
  run, 0 device lost. 361 "other success codes" (a query done on one side
  only), as expected. The host replayed 23,228 frames with 0 errors and
  sent 146,700 replies.
- **Round trips.** The game doesn't wait for replies here, so a round trip
  includes however far the host is behind in the stream. Per 10 s
  interval: median 0.01–0.27 ms, and the 95th percentile under 2.5 ms in
  play (4.1 ms once). The first 20 s of loading had 13 and 434 ms.
  `Present` medians were 0.12–0.49 ms and the creates' 0.02–0.36 ms. The
  max was 150–183 ms in 10 intervals, mostly the ones where the game
  waited for ring space: those are the moments the host falls behind.
- **Sync calls:** 3–67 a frame in play (160 in the first 10 s): texture
  `LockRect`/`UnlockRect`, non-dynamic buffer locks, creates, and once a
  frame `Present`, `GetBackBuffer` and `GetData`.
- **fps:** 59–60 in 33 of 39 intervals. 52.6 in the first, 58.3 and 58.4
  twice, and 56.6, 52.0 and 57.9 at 12:10:22–42. The game didn't wait for the ring in those
  three, so the slowdown was on the game's side (it wrote 10–13 MB a frame
  into buffers then).
- **Ring waits came back:** 9 waits, 0.79 s in all, 46–243 ms per
  interval. 2 came in the first 10 s and 7 between 12:07:42 and 12:11:12.
  Run 8b had none, but this stream was heavier: up to 8.5 GB per 10 s
  (8b: 3.3 GB), because the game wrote up to 8–13 MB a frame into its
  dynamic buffers. Locked and sent bytes are about the same, so those are
  real writes, not the page rounding. For 70 s (12:06:32–12:07:42) every
  frame was identical (965.7 locks, 8,192 KB), so most likely standing
  still or a menu. The host was up to 72% busy. Still to do: a bigger ring
  or a leaner encoding of the staged writes.

## Run 10b (every call waits): done, 2026-11-28

`-Dev -Loopback -RenderHost -HostReplies wait`, ~11 minutes. About 7 of
them (12:17:19–12:24:19) were the same scene every frame, with ~30,180
calls and 3 sync calls a frame, so most likely standing still or paused.
- **Replies: 190,725, 0 mismatches**, 0 data mismatches, 0 not run (234
  other success codes). Host: 0 errors over 39,339 frames, 28% busy.
- **What waiting costs: 0.3–1.3 ms a frame** in play (4.4 ms in the first
  10 s of loading). Most of it is `Present`, at a median of 0.11–0.76 ms.
  The creates' medians were ≤ 0.14 ms, a few a frame. Two spikes, 139 and
  154 ms (12:24:59 and 12:25:29), didn't take fps below 59.
- **fps:** 59–60 in 62 of 65 intervals (45.2 while loading, 57.6 and 58.7
  once each). **0 ring waits**: when each call waits, the host can't fall
  behind.
- **So optimistic creates aren't worth doing now.** The cost is `Present`,
  and in this test the game also waits for its own DXVK's `Present` first.
  Step 3 drops that.

## DXVK 3.2 for the host: not yet (2026-11-28)

3.2 (released 2026-11-26) has almost nothing for D3D9, and it **turns off
`VK_EXT_descriptor_heap` on AMD's Windows driver** (dxvk #5837), which its
release notes say "will considerably regress CPU-bound performance on
RDNA3/4 GPUs". This PC has an RX 9070 XT (RDNA4). So the host stays on
3.1.1 for now. While the game's DXVK still renders, that also keeps the
reply checks like for like. From step 3 on, the host's DXVK no longer has
to match the game's. Then compare 3.1.1 and the newest release by the
host's busy time, and ship whichever is better (dxvk.conf can turn the
descriptor heap back on, if #5837 doesn't bite us).

## Weaker CPUs (open, 2026-11-28)

Measured on a Ryzen 7 9800X3D only. The host is 28–72% busy on one thread
at 60 fps, and most of that is DXVK work that leaves the game in step 3.
The new costs are encoding in the game, the ring copy (up to ~1 GB/s) and
decoding in the host. Risks on smaller CPUs: four cores shared by the
game's threads and the host's, lower clocks, and the 9800X3D's 96 MB L3
hiding memory traffic. Test before release, comparing against plain DXVK
under the same limits: CPU affinity (4 cores, and 4 cores without SMT
siblings) and the power plan's maximum processor state (e.g. 60%, which
turns off boost).

## Run 11 (the host's frame on screen, step 3a): done, 2026-11-28

`-Dev -Loopback -RenderHost -Present`, ~6 minutes, borderless windowed.
**What the user saw was the render host's frame**, drawn by x64 DXVK into
the game's window, and the game played as usual. The user felt "maybe the
slightest hint of lag", most likely placebo.
- **Proxy:** both of the game's devices went on hidden windows; the host's
  device went on the game's window (`CreateDevice: 2560x1440 ..., on the
  game's window`). Its swap chain is FIFO (vsync) at 2560x1440, 3 images;
  the game's DXVK presents IMMEDIATE to its hidden window.
- **fps:** 58.5–60.1 in 33 of 34 intervals (47.0 while loading). 0 waits
  for ring space.
- **Pacing:** the game waited for the host 0.0–0.44 ms a frame in play (2
  ms a frame in the first 10 s). The host is almost never 2 frames behind.
  `Present` round trips: a median of 0.14–0.84 ms per interval. So the
  host shows a frame well under 1 ms after the game's `Present`, plus the
  vsync the game's own DXVK had too. That fits the "slightest hint" being
  placebo, but nothing has measured the whole chain from input to photons
  yet.
- **Replies:** 0 mismatches, 0 data mismatches, 0 not run, in every
  interval. Host: 0 errors over 20,705 frames, 4–56% busy.
- **The Steam overlay** still opens (its cursor shows over links), but the
  overlay itself isn't visible: it hooks the game process's DXVK, which now
  presents to the hidden window (open questions).
- The only `Reset` was at startup. In borderless mode alt-tab doesn't
  `Reset`, so nothing more to see there.

Optional: run 11b with `-FramesAhead 1`, and a latency measurement
(PresentMon on GTAIV.exe in `-Normal` against RenderHost.exe in
`-Present`).

## Run 12 (only the host draws, step 3b): done, 2026-11-28

`-Dev -Loopback -RenderHost -Present -NoGameDraws`, ~11 minutes,
borderless windowed. **The game's own DXVK drew nothing**: every frame on
screen was the render host's.
- **Skipped on the game side:** a median of 3,415 draws and clears a frame
  (244–10,735). The safety valve never tripped: no `draws again` line, and
  the host never went away.
- **The only kind of surface lock** the game made: managed pool, usage 0
  (textures it fills itself), which the GPU doesn't draw. So no read-backs,
  as run 3's capture said.
- **Event queries:** ~1 `GetData` a frame took the host's answer, waiting
  0.01–0.75 ms a frame in play (3.7 ms in the first 10 s, ~10 a frame while
  loading). No answer ever timed out.
- **fps:** 59–60 in nearly every interval (39.7 while loading, 57.8–58.7
  twice, and 60.5–64.3 four times). 0 waits for ring
  space; pacing waited 0.00 ms a frame in every interval.
- **Replies:** 0 mismatches, 0 data mismatches, 0 not run. `Present` round
  trips: a median of 0.05–1.8 ms per interval. Host: 0 errors over 40,393
  frames, 4–58% busy (median 26%).
- About 6 minutes (from 13:59:32) were the same scene every frame, so most
  likely paused or standing still.
- **On screen (the user): no graphical oddities**, including the web cafe
  PCs' in-game screens (2D drawing). GPU use was about 30% (Steam's
  counter, which still shows although the overlay doesn't). Not compared
  with run 11, where it wasn't noted.

## Run 13 (the host's DXVK config, and GPU per process): done, 2026-11-28

`-Dev -Loopback -RenderHost -Present -NoGameDraws`, ~6 minutes, with
`tools\gpu-log.ps1` running alongside (`captures\gpu-20261128-142902.csv`).
- **The host's DXVK config:** `DXVK config: ...\renderhost\dxvk.conf` in
  `RenderHost.log`; its DXVK logged `Found config file` and the three
  settings as its effective configuration.
- **GPU per process** (109 samples, every ~3.4 s):

  | | median | 95% | max |
  |---|---|---|---|
  | GTAIV.exe GPU | 0.5% | 0.7% | 1.0% |
  | RenderHost.exe GPU | 28.1% | 39.9% | 47.6% |
  | whole system GPU | 30.9% | 43.9% | 50.6% |
  | GTAIV.exe CPU (of all 16 threads) | 7.1% | 10.7% | 16.1% |
  | RenderHost.exe CPU | 4.1% | 7.1% | 7.5% |

  **Practically all the GPU work is in the host now.** The game's DXVK
  uses ~0.5% (uploads and the empty Present to its hidden window). The
  system's 31% matches the ~30% Steam's counter showed in run 12; the rest
  of it is other programs.
- **fps:** 57.9–60 after loading (46.3 in the first 10 s). 0 waits for ring
  space, 0 reply mismatches, no `draws again`, no answer timed out. Host: 0
  errors over 21,665 frames.
- The only surface locks were managed-pool ones again.

## Run 14 (the host answers IDirect3D9, step 4a): done, 2026-11-28

`-Dev -Loopback -RenderHost -Present -NoGameDraws`, ~3.5 minutes, with a
visit to the graphics settings.
- **4,032 IDirect3D9 answers from the host, 0 differ:** CheckDeviceMultiSampleType
  2,496, CheckDeviceFormat 618, EnumAdapterModes 504, CheckDepthStencilMatch
  234, CheckDeviceType 144, GetAdapterModeCount 12, GetDeviceCaps 9,
  GetAdapterIdentifier 5, GetAdapterDisplayMode 3, GetAdapterCount 2,
  GetAdapterMonitor 2, CreateDevice 3 (the failing `PUREDEVICE` one
  included: `0x8876086C` on both sides). Nearly all at startup; the
  graphics menu asked no new display modes (only a few more format checks).
- **The vendor formats GTA IV asks about:** DF24 and RAWZ not available
  (`0x8876086A`), INTZ available, the same on both sides; it never asks
  for DF16. NVDB (Nvidia's depth bounds) came later, not available on both.
- **Three adapters** as DXVK reports them, one per monitor: 0 and 2 the
  RX 9070 XT, 1 the CPU's integrated `AMD Radeon(TM) Graphics`, each with
  84 modes in X8R8G8B8 and in A2R10G10B10, none in X1R5G5B5/R5G6B5.
  Identifiers, modes and caps all byte-for-byte the same.
- **Startup:** the host started 96 ms after the first `Direct3DCreate9`,
  before the first CreateDevice (it used to start inside it). The host had
  its DXVK loaded ~190 ms after starting; the game didn't wait for its
  answers (check mode).
- **Otherwise as run 13:** 59.8 fps median after loading, 0 reply
  mismatches, ~4,200 draws and clears a frame skipped in the game, no
  `draws again`, no ring waits. Host: 0 errors over 12,146 frames.

Still going to the game's DXVK every frame: texture `LockRect`/`UnlockRect`
(1–22 a frame), managed buffer locks (~3), `Present`, swap-chain
`GetBackBuffer` and query `GetData` (1 each); at startup also the device's
`GetDeviceCaps`, `GetDisplayMode` and `GetCreationParameters`, and the creates.

## Run 15 (4b and the staged locks; then 144 fps): done, 2026-12-01

`-Dev -Loopback -RenderHost -Present -NoGameDraws`, ~11.5 minutes; FusionFix's
cap at 144 fps from ~17:36:45 to ~17:39:55, then back to 60. **The user:
very stuttery, the world streamed in so slowly they fell through the ground
several times.**
- **4b works:** 4,051 IDirect3D9 and device answers, 0 differ (`device
  GetDeviceCaps` 13, `device GetDisplayMode` 6; GTA IV never calls
  `TestCooperativeLevel`, `GetAvailableTextureMem` or
  `GetNumberOfSwapChains`). `GetCreationParameters` now gives the game its
  own focus window (logged at 17:34:07); no `device mismatch`.
- **Lock staging works but stalls:** texture `LockRect` and the static
  buffer locks left the sync-call list (3 sync calls a frame in quiet
  scenes: `Present`, `GetBackBuffer`, `GetData`). But **61,051 locks were
  partly unwritten**, nearly all of the ~60,600 static buffer locks:
  `D3DPOOL_DEFAULT`, `WRITEONLY` vertex and index buffers locked whole
  (sizes are multiples of 4 KB) with flags 0, of which the game writes only
  what it uses. Each one had to flush the command buffer and read the old
  bytes back from the game's DXVK on the streaming thread, holding the
  loopback lock, so the render thread waited too. fps was below 55 in 19 of
  the 45 intervals at 60 after loading, 28.5 at worst (runs 11–14: 58–60
  nearly always), worst where
  most locks were partly unwritten (28.5 fps with 5,095 of them in 11.6
  s). Ten 128x128 `R32F` textures at startup were locked and not written at
  all. **The fix** (built since): leave the unwritten parts out of the
  upload instead, so nothing is read back.
- **144 fps:** 120–144 fps in light scenes, 93–114 in heavy ones; the host
  was 57–81% busy then (it's the limit above ~100 fps in heavy scenes). 0
  ring waits, pacing waited 0.00 ms a frame, the host's answers (`GetData`)
  waited 0.25–1.6 ms a frame. Round trips: `Present` median ~2 ms.
- **Host:** 0 errors over 48,690 frames in 679 s; 0 reply mismatches.

## Nvidia run 1 (package dc478d0): done, 2026-12-04

The first results from the Nvidia PC (`captures\runs\nvidia-1`, the
results .zip as sent). The PC: i9-12900K (16 cores, 24 threads), 32 GB, RTX
4070 Ti SUPER (driver 32.0.16.2124), two 1920x1080 monitors at 165 Hz,
Windows 11 build 26300, the plain Steam game (no FusionFix, no mods).
- **The render host session worked:** 5.5 minutes with no DXVK in the game
  (`GameDxvk=0: the game's DXVK isn't loaded`, `real D3D9: none`). The game
  asked for fullscreen at 1920x1080, 165 Hz, and got the borderless window;
  the host kept to 165 Hz (`frame rate: kept to 165 Hz`). **35,378 frames,
  0 errors**, and 165 fps in most intervals once in the city (the plain game
  has no frame cap, so the host's pacing at the refresh rate set it). The
  host was busy 15–53% per interval. It stopped with `the game exited` and
  its summary.
- **5 Resets, all D3D_OK:** at the start, at 22:30:31 and 22:31:08 (in the
  menus; the second after 31 s at 1.6 fps, probably the game in the
  background: in fullscreen GTA IV Resets on its own when it gets focus
  back, which run 28 will show here too), and two at 22:32:52 and
  22:33:00, around a reload (the wrappers fell from 22,595 to 3,700).
- **No memory readings:** AddrSpaceMon got `cannot open the process: error
  5` (access denied) in both sessions, gave up, and with `--once` that
  ended its watch. On this PC it opens the game fine, so there the game
  most likely runs as administrator. Fixed in bd7ed3e (below).
- **The plain game crashed in step 1,** 0.1 s after it started (WER:
  `c0000005`, a DEP violation in code of no module, from ntdll), before any
  of the test's files were in. No second launch was seen. So there's no
  baseline either. Whether the plain game starts at all on that PC is a
  question for the tester.
- **Windows' leak detector** (`RADAR_PRE_LEAK_64`) noted RenderHost.exe at
  22:31:29, while the city was loading: a report on fast-growing memory,
  not a crash. The host's own memory isn't logged anywhere yet; worth
  adding to its 10-second report line.
- No `notes.txt`: the tester left the last question blank.

**The fix, package bd7ed3e** (`GTAIV-render-test-bd7ed3e.zip`, self-test
passed): AddrSpaceMon keeps trying to open the game every second while that
process runs, and after 10 s of access denied says the game probably runs as
administrator; with `--once` a run counts only once it was watched for 20
s, so a game that exits before it can be opened, or crashes sooner, is
followed by waiting for the next launch. `RUN-TEST.bat` asks for
administrator rights first (once; if declined the test runs anyway), and
`system.txt` says whether it ran so. Tested here against PING.EXE (a 2 s
run not counted, a 25 s one counted) and services.exe (refused: the
retries and the hint).

## Next: the test package on an Nvidia PC

`.\tools\make-test-package.ps1` makes `build\package\GTAIV-render-test-<commit>.zip`
(fbe79cc went out first; 8654031, built 2026-12-01, adds lock staging, the
kept copies and the device queries; dc478d0, built 2026-12-04, has no DXVK
in the game (`GameDxvk=0`), with 5a's fallback to the package's
`dxvk_d3d9.dll` and 5b's message, and `run-test.ps1` waits for
`RenderHost.exe` too and collects `RenderHost.dmp` (Nvidia run 1, above);
**bd7ed3e is the current one: the same, with the memory watcher fixed and
the test run as administrator**. Check `build.txt`
in the results for which one ran). The tester runs `RUN-TEST.bat` and sends
back the results .zip. It's the plain Steam game there, so it's also the
first run of: the proxy loaded as `d3d9.dll` by the game itself, the game
without FusionFix's changes, and fullscreen shown borderless. What to look
for in the results (dc478d0: `GameDxvk=0: the game's DXVK isn't loaded`
and `real D3D9: none`, or 5a's reason if it fell back; then
`1-baseline-monitor.txt` against `2-render-host-monitor.txt` is native D3D9
against no D3D9 driver in the game at all, the address space milestone 4
freed, on Nvidia):
- the same as run 14 in `D3D9Proxy.log` and `RenderHost.log` (IDirect3D9
  answers, reply mismatches, host errors), now on Nvidia's driver, with
  DXVK's `hideNvidiaGpu` in effect on both sides;
- `present: the game asked for fullscreen ...` and the host's `frame rate:
  kept to N Hz`;
- `1-baseline-monitor.txt` against `2-render-host-monitor.txt`: native D3D9
  with Nvidia's driver against DXVK and Nvidia's Vulkan driver in the game
  (the proxy's DXVK is still loaded until step 4 is done), for the vanilla
  measurement in ROADMAP's distribution section;
- `crash-events.txt` and the tester's `notes.txt`.

Optional first, on this PC: the same mode with the game set to fullscreen
instead of FusionFix's borderless, to see the borderless path once in game.

## Runs 16 and 16b (2026-12-01): staging is what stalls

- **Run 16** (the build without read-backs, ~1 minute): still very
  stuttery, fell through the ground on the first drive. fps 72, 35.8,
  **8.6**, 54.8, 39.9, 59.9 per interval; the render host was 5% busy in
  the 8.6 one, the game never waited for it, and replaying took 2.35 ms a
  frame. So the game itself was held up, not the proxy's work or the host.
- **A plain run** (`-Normal`): streamed as usual (the user).
- **Run 16b** (`-NoStageLocks`, otherwise the same): no stutter, no
  falling, 59.4–60.2 fps in every interval after loading, with ~66 lock
  round trips a frame to the game's DXVK.
- So something about the staged locks holds GTA IV's streaming up, and it
  isn't their cost. Two candidates: (1) the memory: heap memory, 8-byte
  aligned on x86, where DXVK's mappings (and the dynamic-buffer staging,
  which works) are page-aligned; unbuffered file reads straight into a
  locked pointer would fail on it and be retried. (2) The game reads the old
  contents through a lock (it would get the marker). Built since: staged
  locks get their own pages (VirtualAlloc), and `-StageWatch` (a
  diagnostic) catches reads before writes and touches after Unlock.

## Runs 17 and 17b (2026-12-01): GTA IV reads R32F tables through locks

- **Run 17** (page-aligned staging): just as stuttery, fell through the
  ground on getting into a car (fps 43.6, 50.2, **6.6**, 59.9, 54.3, ...).
  Alignment wasn't it.
- **Run 17b** (`-StageWatch`): **46 texture locks were read before being
  written, all 128x128 `R32F` (format 114), all from `GTAIV.exe+0x635D3C`**,
  at scattered offsets; the locks have flags 0 (not `READONLY`) and write
  nothing. 0 buffer locks read, 0 touches after Unlock. The intervals with
  the most of these reads were the slowest (24.3 fps with 18). 16 of these
  textures are locked at startup and not touched at all. Nothing else
  (`UpdateSurface`, `GetRenderTargetData`, ...) fills them: they're tables
  the game fills and reads back through its own locks, likely heights.
  Staged, those reads got the marker (about -5.6e22 as a float).
- **The fix** (built since, passes the bench): textures in float formats
  (`R16F` to `A32B32G32R32F`) get a copy of the whole level kept on the
  game side, made at the first lock from the game's DXVK (one read-back per
  level; with no DXVK in the game, step 4c, it starts as zeros). Each lock
  starts with the old contents; Unlock sends what changed and updates the
  copy. A 128x128 `R32F` level is 64 KB.

## Run 18 (the staged locks with kept copies): done, 2026-12-01

`-Dev -Loopback -RenderHost -Present -NoGameDraws`, ~4 minutes: about 2 at
the 60 fps cap, driving, then uncapped. **The user: smooth, no falling
through the ground.**
- **fps at the cap:** 58.5–60.0 in every interval after loading (67.6 in
  the first), as run 16b without staging.
- **Kept copies:** two formats, `R32F` (128x128) and `A32B32G32R32F`
  (128x32), 18 texture levels, 1.1 MB in all.
- **Staging:** 187,288 texture and 65,076 static buffer locks answered on
  the game side; 64,860 buffer locks and 279 texture locks partly
  unwritten, their unwritten parts (184 MB) left as they were. The only
  sync calls left a frame: `Present`, `GetBackBuffer` and `GetData`
  (plus the creates while streaming).
- **Uncapped:** 76–121 fps in heavy scenes (the host 72–79% busy: it's the
  limit there), 159–315 fps in light ones. 0 ring waits, pacing waited
  0.00 ms a frame; the host's `GetData` answers waited 0.14–2.15 ms a frame.
- 4,051 IDirect3D9 and device answers, 0 differ; host 0 errors over 226 s.

## Run 19 (creates on the game side, 4c step 1): done, 2026-12-01

`-Dev -Loopback -RenderHost -Present -NoGameDraws`, ~2.5 minutes at the 60
fps cap.
- **72,650 creates answered on the game side**, every one bound to the
  game's DXVK's object afterwards, **0 descriptions differed**; no failed
  creates (only the usual startup `BeginStateBlock`), no stale handles, no
  refcount mismatches.
- **Sync calls a frame:** `Present`, `GetBackBuffer` and `GetData`, 1 each;
  the creates are gone from the list even while streaming.
- fps 58.8–63.3 in every interval. 4,038 IDirect3D9 answers, 0 differ;
  host 0 errors over 151 s.

Optional, if there's time (each its own short session; open items from
below that only the game can answer):
- **The host on DXVK 3.2**: add `-HostDxvk
  build\third_party\dxvk\dxvk-3.2\x64\d3d9.dll` and compare the host's busy
  time and the GPU log (`tools\gpu-log.ps1`) with a 3.1.1 session in the
  same place. Some IDirect3D9 answers may differ from the game's 3.1.1:
  that's expected now, not a failure (see "DXVK 3.2 for the host" below).
- **Weaker CPUs**: the same session with GTAIV.exe and RenderHost.exe held
  to 4 cores (Task Manager, Set affinity) or the power plan's maximum
  processor state at 60%, against plain DXVK (`-Normal`) under the same limit.
- **Above 60 fps**: FusionFix's frame-rate cap off (or 120), to see the
  host's pacing and the round trips at twice the rate.
- **Fullscreen without FusionFix's borderless**: the game set to
  fullscreen, to see the borderless path once in the game itself.

## Run 20 (the object getters, 4c part 2): done, 2026-12-02

`-Dev -Loopback -RenderHost -Present -NoGameDraws`, two sessions of about 2
minutes each at the 60 fps cap.
- **Verify** (`-Verify`): **641,778 cached answers checked against DXVK, 0
  mismatches** (about 89 a frame, `GetBackBuffer` among them); 1.49 million
  AddRef/Release checked, 0 mismatches; shadow and replies 0 mismatches;
  70,962 creates, 0 descriptions differed.
- **Normal:** **the only sync calls left are `Present` and `GetData`, 1 a
  frame each**; `GetBackBuffer` is gone (run 19 had it at 1 a frame). 2
  replies a frame, round trip median 0.6–1.2 ms. 543,653 answers from the
  cache over the session, 2.49 million refcounts checked, 0 mismatches.
- fps 59.5–60.0 in every interval after loading (55.9 while loading). The
  host: 6,427 frames in 114 s, busy 42–48%, **0 errors**. Only the usual
  startup `BeginStateBlock` deferred failure; no stale handles.
- Shader bytecode kept for `GetFunction`: 3,737 KB for 1,837 shaders.
- Each session had an alt-tab, but in FusionFix's borderless mode that
  doesn't `Reset` the device (as in run 11), so the only Resets were the
  game's own at startup. Run 20b covered a mid-game Reset.

## Run 20b (a mid-game Reset, verify): done, 2026-12-02

`-Dev -Loopback -RenderHost -Present -NoGameDraws -Verify`, ~3 minutes.
The resolution was changed in the game's graphics menu, from 2560x1440 to
1920x1080 and back: **each change is a `Reset`** (16:18:02 and 16:19:11),
both D3D_OK. Alt-tab in borderless mode doesn't make one.
- **1,220,827 cached answers checked against DXVK, 0 mismatches**, with
  `GetBackBuffer` and `GetSwapChain` asked again after each Reset (183
  learned in all). 3.14 million AddRef/Release checked, 0 mismatches.
  After each Reset the implicit swap chain's wrapper was replaced (+1 -1),
  as designed.
- The game freed and re-created its default-pool buffers around each Reset
  (about 15,000 vertex and index buffers each time): 108,921 creates in
  all, 0 descriptions differed, no stale handles.
- **The host followed both Resets:** DXVK reset its swapchain each time,
  RenderHost 10,778 frames in 190 s, busy 45–63% in play, **0 errors**.
  fps 59–60 except the 10-second intervals with a Reset (56.0 and 54.4).

## Run 21 (the host's answers, 4c part 3): done, 2026-12-02

`-Dev -Loopback -RenderHost -Present -NoGameDraws`, two sessions: verify
(~3 minutes) and normal (~4 minutes). Each changed the resolution in the
graphics menu and back, two mid-game `Reset`s per session, plus the
game's own `Reset` at startup.
- **Every `Reset` got `the host's answer: 0x00000000`** (3 a session), and
  the host's DXVK reset its swap chain each time. fps dipped only in the
  10-second intervals with a Reset (52.7–55.1).
- **IDirect3D9 answers from the host: 4,128 checked, 0 differ** in each
  session, the device's `GetDeviceCaps` (27) and `GetDisplayMode` (14)
  among them. No "no answer from the host" anywhere.
- **Verify:** 0 `mismatch:` lines; 1,021,669 cached answers and 2.6 million
  AddRef/Release checked against DXVK, 0 mismatches; the shadow checked
  ~300 answers a frame, 0 mismatches. `GetFVF` is no longer in the
  shadow's "state unknown" list, and verify compared the FVF worked out at
  the create with DXVK's every frame: 0 mismatches. 127,173 deferred
  creates, 0 descriptions differed.
- **Normal: the only sync call a frame is `GetData` (1.0)**; `Present` is
  gone from the list. 2 replies a frame (`Present` and `GetData`), the
  game never waited for the host to catch up (paced 0.00 ms a frame).
  Waiting for `GetData`'s answer cost 0.02–0.55 ms a frame in play.
  1.37 million answers from the cache and 6.2 million refcounts checked, 0
  mismatches; 125,425 deferred creates, 0 descriptions differed.
- fps 58.5–60.0 in play. The host: 14,041 frames in 242 s, busy 45–68% in
  play, **0 errors**. Only the usual startup `BeginStateBlock` deferred
  failure; no stale handles.
- **Startup:** from `Direct3DCreate9` to `CreateDevice`'s `actual:` took
  2.25 s (verify) and 1.79 s (normal). About 1.5 s of it is starting the
  host, which run 20 had too; `CreateDevice` itself took 0.05–0.07 s.
  Run 20's logs were overwritten, so there's no exact comparison. In the
  first 10 seconds (loading) the game waited 2.0–2.2 s in all for the
  host's answers (11.8–22.1 a frame, max 0.6 s for the first one while the
  host started its DXVK). Most of that is `GetData` polls during loading,
  which now wait for the host's GPU work rather than the game's no-draw
  DXVK. Loading ran at 60.6 fps (normal), so the wait didn't show.
- The sync calls left outside play (startup and Resets) are part 4's list:
  see "Resume here".

## Run 22 (nothing needs the game's DXVK, 4c part 4a): done, 2026-12-02

`-Dev -Loopback -RenderHost -Present -NoGameDraws`, two sessions: verify
(~5 minutes) and normal (~6 minutes). Each changed the resolution in the
graphics menu from 2560x1440 to 1920x1080 and back (two mid-game
`Reset`s), plus the game's own `Reset` at startup.
- **Normal: over the whole session, the only sync calls were `GetData`
  (22,107, one a frame), `GetDeviceCaps` 27, `GetDisplayMode` 14,
  `Reset` 3 and the device's last `Release`.** All but the `Release` take
  the host's answer. The game's startup probe device (its first
  IDirect3D9) made 4: `GetDeviceCaps` 2, `Reset` 1, `Release` 1.
  - `CreateQuery` is gone: 1,024 queries were made on the game side.
  - Also gone: `CreateStateBlock`/`EndStateBlock` (22), the swap chain,
    back buffers, depth stencil and texture levels (65 surfaces), and the
    shadow's first `Get`s. The shadow answered ~300 `Get`s a frame and
    asked the device for none, before and after each Reset.
- **Verify: 0 `mismatch:` lines.** 1.53 million cached answers and 3.77
  million AddRef/Release checked against DXVK, 0 mismatches. That covers
  the defaults the shadow starts from after each Reset, the device's
  count, and the game-side swap chain, back buffers, depth stencil and
  levels. 127,769 deferred creates, 0 descriptions differed.
- Every `Reset` got `the host's answer: 0x00000000` (3 a session).
  IDirect3D9 answers from the host: 4,128 checked, 0 differ. Every
  replies line: 0 mismatches, 0 data mismatches; no "no answer from the
  host". No stale handles, only the usual startup `BeginStateBlock`
  deferred failure.
- The host (normal session): 19,458 frames in 342 s, 179 GB of stream,
  **0 errors**.
- fps 58.5–60 in play, with dips in the intervals that held a Reset.
- **A slow minute in the normal session.** For about a minute at
  1920x1080 (20:41:00–20:42:10) the game ran at 46.8–57 fps.
  - The host was the slow side: busy 80–86% (55% before), 44–55 frames
    a second.
  - The round trips rose to 5.5–8.5 ms (`Present` 1.85 ms before; the
    game's `GetData` waits on the host's `Present`).
  - The game itself never waited for ring space or pacing.
  - The verify session spent 2.5 minutes at the same 1920x1080 at
    57–60 fps, and nothing in 4a runs on the host's side per frame. So
    it's the host's load in that scene, or something else on the PC,
    not 4a. Worth watching for in later runs.

## Run 23 (no DXVK in the game, 4c part 4b): done, 2026-12-02

`-Dev -Loopback -RenderHost -Present -NoGameDraws -NoGameDxvk`, one
session of ~5 minutes: load a save, play, change the resolution in the
graphics menu and back, quit from the menu, with the Steam overlay tried
at the end. **The game ran with no DXVK in its process.**
- **Nothing of DXVK's in the game:** `GameDxvk=0: the game's DXVK isn't
  loaded` and `real D3D9: none`. `GTAIV_d3d9.log` wasn't written (its last
  write is run 22's). No GPU driver either: AddrSpaceDiag's driver
  category is 0 MB all session (`amdvlk32.dll` never loads).
- **Both devices made by the host** (`present: no DXVK in the game ...`):
  the startup probe and the game's. The game's first `CreateDevice`
  (flags 0x14, no vertex processing flag) failed on the game side with
  DXVK's `D3DERR_INVALIDCALL`, as before.
- **No `no DXVK:` lines, and no `calls without a real object` line**:
  GTA IV made no call that needed a real object, as run 22 said.
- **Every `Reset`** (the probe's at startup, then the two from the
  graphics menu) got `the host's answer: 0x00000000`.
- **Sync calls over the session:** `GetData` 20,139, `GetDeviceCaps` 27,
  `GetDisplayMode` 14, `Reset` 3, `Release` 1, the same set as run 22.
  IDirect3D9: 4,127 answers came from the host alone (`the only answer`),
  with nothing in the game to check them against.
- **The host:** 0 errors over 17,544 frames in 296 s (163 GB of stream),
  busy 21–67%. 55.8–64 fps, 60 in nearly every interval. The only deferred
  failure is the usual startup `BeginStateBlock`, which the game side now
  reports itself.
- **On screen (the user):** no fps problems.
- **The Steam overlay does nothing now**, not even the invisible open of
  run 11: there is no device in the game for it to hook.
  `gameoverlayrenderer.dll` still loads and takes ~63 MB.
- **Address space (AddrSpaceDiag, first look):** against run 22's normal
  session (DXVK loaded and making every resource, but drawing nothing).
  The sessions are of similar length but weren't the same route:

  | Peak over the session | Run 22 (DXVK loaded) | Run 23 (no DXVK) |
  |---|---|---|
  | Used | 3,523 MB | 1,879 MB |
  | Lowest largest free block | 431 MB | **1,948 MB** |
  | GPU driver | 758 MB | 0 |
  | Renderer | 431 MB | 107 MB (our proxy: 65 MB mapped, the 64 MB ring; 38 MB private; 4 MB code) |
  | Unrecorded | 787 MB | 67 MB |
  | Game | 1,174 MB | 1,284 MB |
  | Session | 343 s | 292 s |

  - The game's own share was larger in run 23, so the session wasn't a
    lighter one.
  - **"Unrecorded" left with the driver**, which answers 0c's question:
    it was the driver's memory, mapped by the kernel.
  - SISCO (budget 4000 MB) logged no brake. Run 22 went below the
    500 MB where its brake started in the 0b session.
  - Saved as `captures\runs\23` (run 22's address space as
    `captures\runs\22`, from the `.prev` copies);
    `python -I tools\compare-addrspace.py captures\runs\22 captures\runs\23`
    gives the table above.

## Run 24 (measuring the address space, milestone 4's last step): done, 2026-12-03

Two sessions of the same play, each from a fresh start: the game as it
normally runs, then with no DXVK in the game. AddrSpaceDiag runs in both.
1. **Pick a route** you can repeat: the same save, a fast car, through as
   much of the map as you can (new areas are what fill the address space;
   the 0b session reached 3.5 GB by ~10 minutes and SISCO's brake held at
   587 s). **12–15 minutes**, timed. No resolution change this time.
2. **Session A, the baseline:** `.\tools\gta-mode.ps1 -Normal -Diag`
   (FusionFix's DXVK draws as for any player, with only AddrSpaceDiag
   added). Play the route, quit from the menu, then
   `.\tools\save-run.ps1 24a`. Note the fps from Steam's counter.
3. **Session B:** `.\tools\gta-mode.ps1 -Dev -Loopback -RenderHost
   -Present -NoGameDraws -NoGameDxvk`. The same route and length, quit from
   the menu, then `.\tools\save-run.ps1 24b`. Note the fps.
4. `.\tools\gta-mode.ps1 -Normal` before normal play.

If session A crashes (out of address space), that's a result: note when,
and save it all the same. If `save-run` is forgotten before the next
launch, `.\tools\save-run.ps1 24a -Previous` recovers AddrSpaceDiag's log
(not SISCO's).

**First try at session A (21:39): a GPU hang**, ~30 s after loading, on
leaving the safehouse. Windows logged `LiveKernelEvent 141` (video engine
timeout) at 21:40:35 and closed the game as hung at 21:40:44, so no dump.
It wasn't the address space (2,759 MB used, largest free block 1,030 MB)
and nothing of ours was in the game but AddrSpaceDiag. This PC has logged
dozens of these 141s since 2026-11-24, before the project started, so it's
the driver or the GPU. Saved as `captures\runs\24a-gpuhang`.

**Second try (21:43): very stuttery**, stopped after ~70 s. No new GPU
timeout was logged; drivers often run badly after recovering from one, so
a reboot comes before trying again. AddrSpaceDiag's hooks cost 0.17 s over
the 71 s, as in smooth runs. Saved as `captures\runs\24a-stutter`. Even
this short, it shows the baseline: 3,152 MB used and a 759 MB largest free
block at 71 s (run 23: 1,643 MB and 2,043 MB at 60 s), with the GPU
driver at 762 MB and unrecorded memory at 727 MB.

**Run 24 itself (2026-12-03, after a reboot):** both sessions played the
same route, 845 s (A) and 864 s (B), quit from the menu, saved as
`captures\runs\24a` and `24b`. `python -I tools\compare-addrspace.py
captures\runs\24a captures\runs\24b`:

| Over the session | 24a (normal game) | 24b (no DXVK in the game) | Difference |
|---|---|---|---|
| Peak used | 3,638 MB | 1,943 MB | **−1,695 MB** |
| Lowest largest free block | 331 MB | **1,890 MB** | +1,559 MB |
| Lowest free | 458 MB | 2,153 MB | +1,695 MB |
| Peak: Game | 1,095 MB | 1,356 MB | +261 MB |
| Peak: GPU driver | 747 MB | 0 MB | −747 MB |
| Peak: Renderer (DXVK, or our proxy) | 374 MB | 99 MB | −275 MB |
| Peak: Unrecorded | 1,000 MB | 67 MB | −933 MB |
| Peak: Mods | 121 MB | 106 MB | −16 MB |
| Peak: Other (Steam, Social Club) | 154 MB | 168 MB | +14 MB |
| Peak: Windows code | 94 MB | 87 MB | −7 MB |
| Largest free block first below 1,500 / 1,000 / 500 MB | 20 / 61 / 81 s | never | |

- **Timeline:** A reached 3,567 MB used and a 427 MB largest free block
  by minute 2, and stayed at 3,600–3,640 MB and 331–363 MB for the rest.
  B levelled off at ~1,936 MB used and a 1,890 MB largest free block from
  minute 3.
- **SISCO:** in A its brake held at 73 s (budget 4000 → 2645 MB, largest
  free 506 MB), stepped down four more times to 2133 MB by 281 s, and set
  that as its ceiling at 20:34 ("address space flat, world pressing"). In B
  it logged no brake: the budget stayed at 4000 MB all session.
- **The game's own share grew by 261 MB in B**, with SISCO's budget not
  cut: more of the world streamed in, which is the point. B still used
  1,700 MB less in all.
- **The driver and "unrecorded" left together again** (747 + 933 MB), as in
  run 23. Our proxy in B peaked at 99 MB (64 MB of it the ring).
- **B, the host:** 0 errors over 51,913 frames in 866.6 s (447 GB of
  stream), 60 fps in nearly every interval, busy 5–62%. The usual startup
  `BeginStateBlock` deferred failure only. The proxy never waited for ring
  space and made no call that needed a real object. Sync calls over the
  session: `GetData` 54,363, `GetDeviceCaps` 8, `GetDisplayMode` 3,
  `Reset` 1, `Release` 1. IDirect3D9: 4,037 answers from the host alone.
- **On screen (the user):** A hitched at the start (loading assets and
  shaders, the first launch after a reboot), then very smooth. B didn't
  hitch at all, likely because A had already pulled the game's files into
  Windows' file cache, so the start of the two isn't a fair comparison.
- **Milestone 4 is complete.**

## Run 25 (the host can't start, 5a): done, 2026-12-03

A short check that the game falls back to FusionFix's DXVK when the render
host can't start. No route, no timing: get in game, look, quit. Both
sessions break the host on purpose through `-HostArgs`.
1. **Session A, the host fails during its start:** `.\tools\gta-mode.ps1
   -Dev -Loopback -RenderHost -Present -NoGameDraws -NoGameDxvk -HostArgs
   "--d3d9 nothere.dll"`. Start the game: it should look and run as it
   normally does (FusionFix's DXVK draws). Load the save, drive for a
   minute, quit from the menu, then `.\tools\save-run.ps1 25a`.
2. **Session B, the host hangs during its start:** the same with
   `-HostArgs "--hang-at-start"`. The game should take ~15 s longer before
   its window shows (the proxy waits that long for the host), then run as
   normal. While it runs, check Task Manager: no `RenderHost.exe`. Quit,
   then `.\tools\save-run.ps1 25b`.
3. `.\tools\gta-mode.ps1 -Normal` before normal play.

What the logs should say (`D3D9Proxy.log`): `host: started RenderHost.exe
(pid N), but it exited during its start (code 255)` (A) or `but it wasn't
ready after 15 s (ended it)` (B); then `GameDxvk=0: the render host didn't
start`, `mode: pass-through` and `real D3D9: ...dxvk_d3d9.dll`. SISCO
should find DXVK as usual (`SISCO.log`). Where the 15 s wait lands
(before the window, or on a black window) is worth noting: it's what a
player would see if the host ever hung.

**Results** (`captures\runs\25a-1`, `25a-2`, `25b`). The first try at A
stuttered (a cold file cache after the changes, as at 24a's start) and
wasn't saved; A was played twice more to be sure, both smooth.

| Session | The host | The proxy fell back after | The game |
|---|---|---|---|
| 25a-1 | exited, code 255 (`can't load Direct3DCreate9 from ...nothere.dll`) | 0.2 s | as normal |
| 25a-2 | the same (the exe took ~1.1 s to start this time) | 1.1 s | as normal |
| 25b | `--hang-at-start`: `wasn't ready after 15 s (ended it)` | 16.1 s | as normal |

- Each time: `mode: pass-through`, `real D3D9: ...dxvk_d3d9.dll`, and
  FusionFix's DXVK drew (its `GTAIV_d3d9.log` is there). SISCO found DXVK
  as usual, and its brake held at 62–83 s (run 24a: 81 s): the fallback
  is the normal game, address space and all.
- **The 15 s wait shows on the Rockstar Launcher's window**, so to a
  player a hung host looks like slow loading, not a dead game. A healthy
  host is ready within ~1 s (0.13 s on the bench), so 15 s is generous;
  left as it is.
- **5a is done.**

## Run 26 (the host stops mid-game, 5b): done

**So far** (`captures\runs\26a`, `26b`): **A passed.** `RenderHost.exe`
was ended in Task Manager at 16:01:15. The proxy logged `the render host
stopped mid-game: it exited (code 1)` at once, then `showing the message`,
and the game exited with code 91 after OK. The message box read as planned
and its OK could be clicked. **B never hung:** the plan's `--fail-after 6000`
was wrong. The host counts presented frames, and the game is capped at
60 fps, so frame 6000 comes about 100 s in, not a minute. The game was quit
at 103.5 s after 5,823 frames, so the hang never started. That says nothing
about 5b. B and C were set to frame 3600 (about 65 s in: about 10 s at
25-40 fps through the menus, then 60 fps) and saved as `26b-2` and `26c`.

**B and C passed** (`26b-2`, `26c`). B: the host hung at frame 3600
(16:07:47.571); the proxy noticed 10.0 s later, logged `it stopped
responding (nothing read or answered for 10 s)`, `ended RenderHost.exe
(it's gone)`, showed the message, and the game exited with 91 after OK. C:
the host logged `crashed: exception 0xC0000005 at RenderHost.exe+0x15927`
and wrote `RenderHost.dmp`; the proxy logged `it crashed (exception
0xC0000005)` 0.36 s later, the same message and exit. **The one fault:**
in all three sessions the message box showed the cursor, but clicking OK
did nothing; Space pressed it. Fixed by showing it from `RenderHost.exe
--message` and ending the game once it's up (see "Resume here"). Run 26d
checks that in game.

**Run 26d passed** (`26d`). The host hung at frame 3600 (16:22:09.835);
the proxy noticed 10.1 s later, ended the host (0.3 s), and the message's
window was up 2.1 s after that (`showing the message (RenderHost.exe
--message, pid 38644)`), with `the game exits (code 91)` in the same
millisecond. On screen: the game stayed frozen until then, then closed as
the message opened, at the same moment; the mouse clicked OK. So from the
hang to the message took ~12.5 s: the 10 s limit, then ~2 s for the
message process to start (the game, frozen, stays up in that time, which
is the point: the screen is never empty). Not worth shortening now.

The plan for 26d, as it was, one session: `.\tools\gta-mode.ps1 -Dev -Loopback
-RenderHost -Present -NoGameDraws -NoGameDxvk -HostArgs "--fail-after 3600
hang"` (installs the new build). Load the save and play; about 65 s after
launch the game freezes for ~10 s. Then **the game's window should vanish
and the message be left on the desktop; click OK with the mouse.** Note:
whether the game's window went before the message came, whether the
message was in front (or only flashing on the taskbar), and whether the
click worked. Task Manager before OK: one `RenderHost.exe` (the message),
no `GTAIV.exe`; after OK, neither. Then `.\tools\save-run.ps1 26d` and
`.\tools\gta-mode.ps1 -Normal`. The log should say `host: showing the
message (RenderHost.exe --message, pid N)` (no "not up after 5 s"), then
`host: the game exits (code 91)` in the same second.

The plan as it was for A to C:

A short check that the game ends cleanly, with a message, when the render
host stops mid-game. Each session: load the save, drive until things look
normal, then make the host stop. After the message, click OK: the game
should close. Before each `save-run.ps1`, note what the screen did (froze,
minimized, how long until the message).
1. **Session A, the host is ended:** `.\tools\gta-mode.ps1 -Dev -Loopback
   -RenderHost -Present -NoGameDraws -NoGameDxvk` (no `-HostArgs`). In
   game, open Task Manager (Ctrl+Shift+Esc) and end `RenderHost.exe` (on
   the Details tab; End task, not End process tree). The
   message should come at once: `has stopped: it exited (code 1)`. Then
   `.\tools\save-run.ps1 26a`.
2. **Session B, the host hangs:** the same with `-HostArgs "--fail-after
   3600 hang"` (frame 3600: about 65 s after launch, menus included; it
   counts presented frames, capped at 60 fps). Keep playing past 90 s if
   it hasn't hung by then. The game
   should freeze for ~10 s, then the message: `it stopped responding
   (nothing read or answered for 10 s)`. Task Manager afterwards: no
   `RenderHost.exe`, no `GTAIV.exe`. Then `.\tools\save-run.ps1 26b-2`.
3. **Session C, the host crashes (optional):** `-HostArgs "--fail-after
   3600 crash"`: `it crashed (exception 0xC0000005)`, and
   `renderhost\RenderHost.dmp` in the game folder. Then
   `.\tools\save-run.ps1 26c`.
4. `.\tools\gta-mode.ps1 -Normal` before normal play.

What the logs should say (`D3D9Proxy.log`): `host: the render host stopped
mid-game: <why>. With no DXVK in the game (GameDxvk=0) the game can't
carry on: ending it`, then (B) `host: ended RenderHost.exe (it's gone)`,
`host: showing the message` and `host: the game exits (code 91)`. Worth
noting: whether the message is in front and the mouse can reach it
(GTA IV clips and hides the cursor; the proxy lets the clip go), and
whether the game's window minimized.

## Run 28 (fullscreen, focus and Windows events, 5d; read-backs, 5e): to do

Two sessions, both with no DXVK in the game, so whatever happens is the
proxy's and the host's doing: `.\tools\gta-mode.ps1 -Dev -Loopback
-RenderHost -Present -NoGameDraws -NoGameDxvk` (no `-HostArgs`: that also
clears run 27's hang settings). FusionFix is set to borderless windowed now
(`Windowed = 1`, `BorderlessWindowed = 1` in `GTAIV.EFLC.FusionFix.cfg`);
session A switches the game to fullscreen in its own menu, so the proxy's
"fullscreen shown borderless" path runs in the game for the first time.
After each step, note what the screen did (fine; black; frozen; stretched
or cut off; flicker) and anything odd, with the time if it's easy (the
logs are matched up by time). If the game hangs, end `GTAIV.exe` in Task
Manager and still save the run.

**Session A: fullscreen and Windows events (~10 min).**
1. Launch, load the save. In the game's graphics settings, set
   **Windowed: Off** and apply. Expected: one `Reset` (the game asks for
   fullscreen), the picture fills the screen, sharp, no mode change (the
   screen shouldn't go black for a second as a real mode change does).
2. **Alt-tab** to the desktop, wait ~5 s, back. Twice.
3. **Win+D** (show desktop), then click the game on the taskbar.
4. **A lower resolution:** in the settings, 1920x1080, apply. Expected: a
   `Reset`, the picture still fills the screen (scaled up, a little soft).
   If the menu offers a **refresh rate**, pick a lower one (60 Hz) too.
   Drive a few seconds, then back to 2560x1440 at the refresh rate it had.
5. **Lock** (Win+L), wait ~10 s, unlock.
6. *Optional:* the **monitor off and on** (its power button, ~10 s off).
   Over DisplayPort this unplugs it as far as Windows knows, a harder test
   than sleep.
7. *Optional, with a second monitor:* **Win+Shift+Right** (or Left) moves
   the game's window to the other monitor; then back.
8. Quit from the game's menu (a normal exit). Then `.\tools\save-run.ps1
   28a`.

**Session B: starting in fullscreen, and the phone camera (~5 min).**
1. Launch again: the game now starts in fullscreen. Load the save.
2. **The phone camera:** take a photo (if the save has the camera), and if
   the phone offers to save or send it, do that; look at the photo on the
   phone. Note what it shows: the scene, black, or garbage. This is 5e's
   question: does GTA IV ever read a frame back from the GPU? With no DXVK
   in the game, a read-back can't be answered, and the log names it
   (`calls without a real object (no DXVK): ...`). If the camera isn't
   unlocked, anything else in the game that shows a still of the screen
   will do; otherwise skip it.
3. Quit from the menu. Then `.\tools\save-run.ps1 28b` and
   `.\tools\gta-mode.ps1 -Normal`. The game stays set to fullscreen, now
   real exclusive fullscreen on FusionFix's DXVK; set **Windowed: On**
   again in the game's settings if you want borderless back for normal
   play (exclusive fullscreen is where the alt-tab GPU hangs were seen).

What the logs should show (`D3D9Proxy.log`, `RenderHost.log`): `present:
the game asked for fullscreen (WxH at N Hz): its window becomes borderless
over its monitor ...`; a `Reset` only at the start, at the Windowed change
and at each resolution change, none at alt-tab, Win+D, lock or the
monitor; the host's `frame rate: kept to N Hz`; 0 host errors; and in
session B, whether a read-back turned up in the list of calls without a
real object.

## Run 27 (the host never outlives the game, 5c): done, 2026-12-04

**Results** (`captures\runs\27a`, `27b`). **A:** the host logged `stopped:
the game exited; 116.7 s` at 17:07:20.561, then its summary (6,894 frames,
0 errors), and exited with nothing from its watchdog. **B:** the host hung
at frame 3600 (17:09:53.127); `GTAIV.exe` was ended about 18 s later, and at
17:10:21.493 the host logged `the game exited 10 s ago and the host is
still here (replaying, frame 3600): stuck; ending it (code 261)`. The
proxy's log ends mid-report in both, as a killed game's does.

The plan, as it was:

Two short sessions, each ended by ending `GTAIV.exe` in Task Manager
(Ctrl+Shift+Esc, the Details tab, End task). Both with no DXVK in the game.
Before each `save-run.ps1`, note how long `RenderHost.exe` stayed in Task
Manager after `GTAIV.exe` went.
1. **Session A, a working host:** `.\tools\gta-mode.ps1 -Dev -Loopback
   -RenderHost -Present -NoGameDraws -NoGameDxvk`. Load the save, drive a
   little, then end `GTAIV.exe`. `RenderHost.exe` should go at once (well
   under a second). `RenderHost.log` should end with `stopped: the game
   exited`, then the summary (`replayed ...`, `errors: 0 ...`). Then
   `.\tools\save-run.ps1 27a`.
2. **Session B, a stuck host:** the same with `-HostArgs "--fail-after 3600
   hang" -HostHangSeconds 120`. About 65 s after launch the game freezes,
   and the proxy now waits up to 2 minutes before it would end things
   itself. Within that, end `GTAIV.exe` (if Task Manager opens behind the
   frozen game, Alt+Tab to it, or set its Options > Always on top first).
   `RenderHost.exe` should stay about 10 s, then go. `RenderHost.log`:
   `frame 3600: --fail-after: hanging`, then `the game exited 10 s ago and
   the host is still here (replaying, frame 3600): stuck; ending it (code
   261)`. Then `.\tools\save-run.ps1 27b`.
3. `.\tools\gta-mode.ps1 -Normal` before normal play.

## Next work (no game needed)

1. ~~Optimistic creates~~: not worth it for speed (run 10b), but needed for
   step 4: done as 4c part 1 (run 19).
2. ~~Step 4c part 4b~~: tested in game (run 23).
3. ~~Milestone 4's last step~~: measured in run 24 (2026-12-03), milestone
   4 complete.
4. Milestone 5: drafted in ROADMAP.md (2026-12-03), steps 5a–5e. 5a (the
   game falls back to its own DXVK when the host can't start) is done
   (run 25). 5b (a clean exit when the host dies) is done (run 26). 5c
   (the host never outlives the game) is done (run 27). Next: 5d's
   in-game checks, then 5e.
5. The Nexus page (the mod is to be called **Headroom**): a plan in
   `docs/nexus-page.md` (2026-12-03), with what it
   needs first and the decisions made (name, permissions, AI disclosure).

## Open questions and loose ends

- **Without DXVK in the game (4b), not answered on the game side yet**,
  because GTA IV never calls them (runs 22 and 23). Each gets `noReal`'s
  failure, logged once:
  - the resource and query getters that have no game-side answer:
    `GetType`, `GetDataSize`, `GetLevelCount`, `GetLOD`, `GetPriority`,
    private data;
  - `GetStreamSourceFreq` and the other getters the shadow doesn't keep
    (transforms, lights, materials, clip planes, shader constants);
  - read-only locks, volume textures and their locks,
    `GetRenderTargetData`, `GetFrontBufferData`;
  - a texture only a state block holds: its wrapper goes at the game's
    last Release, so `GetTexture` after the block's Apply finds nothing.
  - Also, a deferred call that fails is only seen by the host (counted
    there as a deferred failure). The game side knows one case and tells
    the host: a second `BeginStateBlock`, the one GTA IV makes at startup.

- Windows' own D3D9 and DXVK differ on `GetVertexDeclaration` while an
  FVF is set: DXVK returns a declaration it made for the FVF, Windows'
  D3D9 none. It only matters to the x64 replay through Windows' D3D9
  (proxytest reads the declaration at creation only). The replayer's
  "returned in the capture but not on replay" message now names the
  record, which is how this was found.

- The very first proxy launch crashed once (0xC0000005, before the proxy
  logged anything), and a retry worked. It came back on 2026-11-27 before
  run 4: a DEP fault (BEX, execute at 0x887d1a46, no module). Neither the
  proxy, FusionFix's SISCO.log nor AddrSpaceDiag wrote anything, so it
  happens before any ASI loads. It crashed again on the retry. Windows
  kept no dump, so crash dumps are now on to catch the next one.
  - Caught on 2026-11-27 (before run 7): `crashdumps\GTAIV.exe.37812.dmp`.
    3 s after launch, a background thread jumped to 0x63b116ad, outside
    any module. The main thread was sleeping in **`MTLX.dll`, Rockstar's
    DRM wrapper** (signed by Rockstar; its PDB path is
    `...\RockstarWrapper\...\MTLX.pdb`), and the crashing thread's
    registers pointed into MTLX. So it's most likely the DRM's own startup
    unpacking. FusionFix had loaded the proxy, but no D3D9 object existed
    yet, and no ASI had loaded. Every crash so far was in dev mode,
    though nothing of ours had run. If it keeps happening, a few `-Normal`
    launches will show whether it happens without our files.
- **Not ours (2026-11-27):** the same hang came back twice in normal play,
  with none of this project's files loaded (`-Normal`, DXVK 3.1.1 alone).
  Windows logged both as "Application Hang" (19:49 and 20:11), so there's
  no crash dump. Both came on the way into exclusive fullscreen on the
  2560x1440@360 OLED. That's the monitor's own desktop mode, so no
  resolution or refresh change was involved. (The `3440x1440@144` and
  `2560x1440@144` lines in DXVK's log are the other two monitors: leaving
  fullscreen, DXVK restores every monitor's saved mode.) **Borderless
  windowed: over a dozen alt-tabs, no hang**, so it's exclusive fullscreen
  itself.
  - After an alt-tab: a device lost and reset back into fullscreen, then
    `Presenter: Got VK_ERROR_DEVICE_LOST, recreating swapchain` and ~1,100
    failed submissions.
  - Toggling windowed and fullscreen: several lost/reset cycles were fine,
    then DXVK built the fullscreen swapchain (FIFO, 3 images) and logged
    nothing more.

  So run 4's hang below is GTA IV, DXVK or the driver around exclusive
  fullscreen, not the proxy. It matters for step 3, since the host will own
  that swapchain (ROADMAP: present borderless). Next time it hangs: Task
  Manager, Details, right-click GTAIV.exe, "Create memory dump file" before
  closing it.
- One GPU hang after an alt-tab Reset in true fullscreen, through loopback
  (run 4). Two more loopback alt-tabs, pass-through and normal mode were
  fine, so it may be GTA IV or the driver being flaky. If it comes back,
  take a capture (`-Dev -Loopback -Capture`, alt-tab once) and replay it:
  if the replay hangs too, it can be narrowed down without the game. Our
  test program only does a windowed Reset, never the device-lost path
  (Present failing, then TestCooperativeLevel, then Reset).
- SISCO's brake kicks in at around 500 MB largest free block. Sessions reach
  about 300 MB at worst. The out-of-process host should move ~1.2 GB (plus
  up to ~1 GB of "unrecorded" memory, likely the driver's). Run 23 (no
  DXVK in the game): the lowest largest free block was 1,948 MB, and the
  unrecorded memory went with the driver.
- The window prototype hasn't tested borderless fullscreen at 2560x1440 or
  the game's real alt-tab behaviour. Better tested with the real host.
- Anything that hooks D3D9 in the game process (the Steam overlay,
  FusionFix's hooks) will have no device to hook once rendering moves out.
  - **Seen in run 11 (step 3a):** the Steam overlay opens and takes the
    mouse, but draws on the game's DXVK swap chain, which is now on the
    hidden window, so it can't be seen. To try: the host loading Steam's
    64-bit `GameOverlayRenderer64.dll` itself (when the game has
    `GameOverlayRenderer.dll` loaded, with the game's `SteamAppId`) before
    it creates its device, so the overlay hooks the host's swap chain.
    Untested; the overlay may also want its input hooks in the window's own
    process.
  - **Run 23 (no DXVK in the game):** the overlay does nothing at all, not
    even the invisible open. Its DLL still loads in the game (~63 MB).
  - **Decided (2026-12-02): not pursued.** Losing the Steam overlay is an
    acceptable cost of out-of-process rendering; the idea above adds
    complication that isn't worth it. Steam's fps counter is separate and
    still shows.
- The capture can't record `GetDC`/`ReleaseDC` or patch draws, and the
  replayer forces windowed mode. If the game uses any of these, the log and
  the replayer say so.
- DXVK for the render host: `dxvk-3.1.1\` (official release, placed by the
  user, gitignored) is the same version as the game's. Its x32 `d3d9.dll`
  is byte-identical to the game's DXVK, so its x64 `d3d9.dll` is the
  host's. (The official 3.2 from yesterday's window prototype is in
  `build\third_party\dxvk\`.)
- The game folder's `d3d9.dll.dxvk3-backup` and `vulkan.dll.dxvk3-backup`
  are DXVK 3.1.1's **x64** `d3d9.dll`. A 32-bit game can't load that, which
  is why FusionFix's Vulkan option kept falling back to DX9 on 2026-11-26.
  They do nothing where they are now.

## Ground rules (from the user)

- The game folder is read-only for Claude. Files go there only through the
  user, or `tools\gta-mode.ps1` when the user runs it.
- Never run window-opening tests (proxytest, `test-proxy.ps1`, replay,
  WinTestOwner) while GTAIV.exe is running. Check with `Get-Process GTAIV`
  first.
- Don't copy code from other mods. SISCO's permissions forbid modifying or
  forking it.

## Handy commands

```powershell
.\tools\gta-mode.ps1                          # show the game folder's mode
.\tools\gta-mode.ps1 -Normal                  # just FusionFix + SISCO
.\tools\gta-mode.ps1 -Normal -Diag            # ... plus AddrSpaceDiag (the baseline)
.\tools\save-run.ps1 <name>                   # after a session: its logs to captures\runs\<name>
python -I tools\compare-addrspace.py captures\runs\<a> captures\runs\<b>   # address space, two sessions
.\tools\gta-mode.ps1 -Dev                     # proxy (pass-through) + AddrSpaceDiag
.\tools\gta-mode.ps1 -Dev -Loopback           # proxy in loopback mode
.\tools\gta-mode.ps1 -Dev -Loopback -Verify   # ... checking every game-side answer
.\tools\gta-mode.ps1 -Dev -Loopback -Capture  # ... recording a capture
.\tools\test-proxy.ps1                        # build + test everything outside the game
build\x64\src\monitor\RelWithDebInfo\AddrSpaceMon.exe --interval 2   # live memory monitor
```
