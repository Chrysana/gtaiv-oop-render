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
| Game-side reference counts, checked against DXVK (`wrappers.cpp`) | **Tested in game**: 0 mismatches over ~9 million AddRef/Release. Nothing deferred yet |
| 2c: capture to file + replayer (`capture.*`, `protocol.h`, `src/replay`) | Built 2026-11-27. proxytest's capture replays with 0 errors in a 64-bit process through DXVK 3.1.1 x64 (the render host's setup) and Windows' D3D9, and in a 32-bit one through the game's DXVK. **Not yet tested in game** |
| 1c, 3–6 | Not started |

**Game folder right now:** dev mode, loopback with verify
(`-Dev -Loopback -Verify`), with the proxy build used for run 1. Run 2's
`-Dev ...` copies in the newer build (with the shadow breakdown).

**Build state:** both presets build with no warnings. The generated code in
`src/proxy/generated/` is current (`python -I tools\gen_d3d9_wrappers.py`).
`.\tools\test-proxy.ps1` passes.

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

## Next: run 2 (the game must be closed to switch)

**Run 2: capture, then keep playing (a few minutes)**

```powershell
.\tools\gta-mode.ps1 -Dev -Loopback -Capture
```

- The capture records the first 3600 frames (about a minute: startup,
  menus, the first load) to `captures\gtaiv.d3d9cap` in this repo, then
  stops by itself (`capture: stopped` in the log). Expect it to be large
  (up to the 4 GB cap) and the game to stutter while it's recording.
- Keep playing a few minutes after it stops, for the sync-call numbers and
  the new shadow breakdown (`state unknown: ...`, `cleared ... times/frame`):
  compare `sync calls/frame` with 2a's ~900–2,100. GetSamplerState,
  GetRenderTarget, GetViewport, GetTexture, GetDepthStencilSurface,
  GetSurfaceLevel and GetDesc should all be gone from the "sync calls per
  frame" list. What's left should be vertex-buffer Lock/Unlock and Release.
- Any `capture: can't record ...` line names a call the capture missed.
- Then, with the game closed, replay it:
  ```powershell
  build\x64\src\replay\RelWithDebInfo\replay.exe captures\gtaiv.d3d9cap --d3d9 dxvk-3.1.1\x64\d3d9.dll --dump 600 f600.bmp --dump 3000 f3000.bmp
  ```

Afterwards `.\tools\gta-mode.ps1 -Normal` to play without any of this.

Optional, any time (elevated PowerShell): `.\tools\crash-dumps.ps1 -Enable`,
so a crash leaves a dump in `crashdumps\`.

## After the game runs

1. Defer Release (the refcount check passed in game). Release returns the
   game-side count, and the real Release becomes a deferred command (the
   handle is freed when the command runs). That removes ~150–200 sync calls
   per frame.
2. If run 2 shows `StateBlock::Apply` behind the unknown shadow state: make
   the shadow state-block-aware (ROADMAP.md, 2b findings).
3. Fix whatever the capture replay finds (formats, lock patterns, missing
   records). The capture format is the protocol milestone 3 will send live.
4. 1c: decide how SISCO's DXVK interop query (`{3461A81B-…}` on IDirect3D9)
   should behave once DXVK lives in another process.
5. Milestone 3: `RenderHost.exe` takes the command stream over shared memory
   and presents directly to the game's window. Its decoder is the
   replayer's (`decode.inc` + `replay.inc`). proxytest can drive it before
   the game does.
6. Milestone 4: vertex-buffer Lock/Unlock (215–711 each per frame) through a
   staging ring instead of a round trip.

## Open questions and loose ends

- The very first proxy launch crashed once (0xC0000005, before the proxy
  logged anything), and a retry worked. It hasn't happened since.
  `tools\crash-dumps.ps1` is ready if it comes back.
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
