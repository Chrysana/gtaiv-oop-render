# Status and next steps

Last updated: 2026-11-27. For the plan and the detailed findings, see
[ROADMAP.md](ROADMAP.md). For how to build and use each tool, see
[README.md](README.md).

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
| 3, step 2b: the reply channel (`host.cpp`, `src/host`) | **Built** (2026-11-27), not yet tested in game. The host replies to every recorded sync call (and query `GetData`) on a second ring, and the game checks each reply against its own DXVK's answer. Outside the game (test-proxy `host`, `host-wait`): every reply back, 0 mismatches. When each call waits, the host answers `Present` in a median 0.15 ms (95%: 0.5 ms) |
| 4–6 | Not started |

**Game folder right now:** `-Normal` (plain DXVK 3.1.1, none of this
project's files load).

**Crash dumps:** on (`tools\crash-dumps.ps1 -Enable`, minidumps, newest 5
in `crashdumps\`).

**Build state:** both presets build with no warnings. The generated code in
`src/proxy/generated/` is current (`python -I tools\gen_d3d9_wrappers.py`).
`.\tools\test-proxy.ps1` passes in every mode, including `host` and
`host-wait` (the render host's replies, 0 mismatches).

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

## Next: run 10 (the host's replies)

`.\tools\gta-mode.ps1 -Dev -Loopback -RenderHost`, then play 5+ minutes
(loading, driving, ideally one alt-tab). Play in FusionFix's borderless
windowed mode: exclusive fullscreen hangs on alt-tab even without our files
(open questions). Replies are checked as they come in; the game doesn't
wait for them. What to look for in `D3D9Proxy.log`:
- the `replies:` lines: 0 mismatches, 0 data mismatches, 0 not run. "Other
  success codes" (a query done on one side only) and "device lost (game
  only)" are expected.
- the round trip: the median and 95th percentile, overall and for
  `Present`, `GetData`, `GetBackBuffer` and the creates. That's what each
  call would cost once the host answers for real (step 3).
- that fps and ring waits stay as in runs 8b/9, now that the stream goes
  out in 256 KB pieces.
- the `host replies:` summary when the game quits.

Then, optionally, run 10b with `-HostReplies wait`: every call waits for
its reply. Expect lower fps, since the game also waits for its own
`Present` first. It shows what the round trips cost in a frame.

## Next work (no game needed)

1. Milestone 3, step 2b's rest: making the creates optimistic (ROADMAP.md,
   order of work). Whether that's worth it depends on run 10's round
   trips for the creates.
2. Step 3: the host presents into the game's window, borderless by default
   (ROADMAP.md, step 3), and the game's DXVK stops rendering. By then the
   game uses the host's replies instead of its own DXVK's answers.
3. Milestone 4: resources out of the game. Dynamic buffer locks are
   already staged on the game side (2a). Next would be texture locks and
   the other buffers, so the game never holds the real resource data.

## Open questions and loose ends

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
  up to ~1 GB of "unrecorded" memory, likely the driver's).
- The window prototype hasn't tested borderless fullscreen at 2560x1440 or
  the game's real alt-tab behaviour. Better tested with the real host.
- Anything that hooks D3D9 in the game process (the Steam overlay,
  FusionFix's hooks) will have no device to hook once rendering moves out.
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
.\tools\gta-mode.ps1 -Dev                     # proxy (pass-through) + AddrSpaceDiag
.\tools\gta-mode.ps1 -Dev -Loopback           # proxy in loopback mode
.\tools\gta-mode.ps1 -Dev -Loopback -Verify   # ... checking every game-side answer
.\tools\gta-mode.ps1 -Dev -Loopback -Capture  # ... recording a capture
.\tools\test-proxy.ps1                        # build + test everything outside the game
build\x64\src\monitor\RelWithDebInfo\AddrSpaceMon.exe --interval 2   # live memory monitor
```
