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
| 2b: shadow state (`shadow.*`) | Built, passes proxytest. **Not yet tested in game** |
| 2b+: per-object caches (`cache.cpp`: GetDesc, GetSurfaceLevel & co.) | Built 2026-11-27, passes proxytest. **Not yet tested in game** |
| Game-side reference counts, checked against DXVK (`wrappers.cpp`) | Built 2026-11-27, verify only (nothing deferred yet). 0 mismatches in proxytest. **Not yet tested in game** |
| 2c: capture to file + replayer (`capture.*`, `protocol.h`, `src/replay`) | Built 2026-11-27. proxytest's capture replays with 0 errors in a 64-bit process through DXVK 3.1.1 x64 (the render host's setup) and Windows' D3D9, and in a 32-bit one through the game's DXVK. **Not yet tested in game** |
| 1c, 3–6 | Not started |

**Game folder right now:** dev mode, loopback with verify
(`-Dev -Loopback -Verify`, set by the user at 09:22 on 2026-11-27, with
today's proxy build), ready for run 1 below.

**Build state:** both presets build with no warnings. The generated code in
`src/proxy/generated/` is current (`python -I tools\gen_d3d9_wrappers.py`).
`.\tools\test-proxy.ps1` passes.

**Repository:** public at https://github.com/Chrysana/gtaiv-oop-render
(branch `main`, MIT with the Commons Clause). When a step's state changes,
update `docs/progress.json` and run `python -I tools\gen_progress.py`, so
the README's progress card stays current.

## Next: two game runs (the game must be closed to switch)

**Run 1: verify (5–10 minutes, drive around)**

```powershell
cd "D:\Coding Projects\gtaiv_64bit"
.\tools\gta-mode.ps1 -Dev -Loopback -Verify
```

What to look for in `GTAIV\D3D9Proxy.log` (or hand it to Claude):
- `shadow mismatch:`, `cache mismatch:` and `refcount mismatch:` lines. There
  should be none. The `shadow:`, `cache:` and `refcounts:` lines in each
  report count them.
- A `note: BeginStateBlock called while a state block is already being
  recorded` line right before the startup `BeginStateBlock` failure. If it's
  there, the game makes the double call itself, which closes that loose end.

**Run 2: capture, then keep playing (a few minutes)**

```powershell
.\tools\gta-mode.ps1 -Dev -Loopback -Capture
```

- The capture records the first 3600 frames (about a minute: startup,
  menus, the first load) to `captures\gtaiv.d3d9cap` in this repo, then
  stops by itself (`capture: stopped` in the log). Expect it to be large
  (up to the 4 GB cap) and the game to stutter while it's recording.
- Keep playing a few minutes after it stops, for the sync-call numbers:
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

1. If the refcount mismatch count is 0: defer Release. Release returns the
   game-side count, and the real Release becomes a deferred command (the
   handle is freed when the command runs). That removes ~150–200 sync calls
   per frame.
2. Fix whatever the capture replay finds (formats, lock patterns, missing
   records). The capture format is the protocol milestone 3 will send live.
3. 1c: decide how SISCO's DXVK interop query (`{3461A81B-…}` on IDirect3D9)
   should behave once DXVK lives in another process.
4. Milestone 3: `RenderHost.exe` takes the command stream over shared memory
   and presents directly to the game's window. Its decoder is the
   replayer's (`decode.inc` + `replay.inc`). proxytest can drive it before
   the game does.
5. Milestone 4: vertex-buffer Lock/Unlock (215–711 each per frame) through a
   staging ring instead of a round trip.

## Open questions and loose ends

- The startup `BeginStateBlock` INVALIDCALL in loopback mode: run 1 should
  settle it (see above). proxytest confirms DXVK answers INVALIDCALL to a
  second BeginStateBlock.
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
