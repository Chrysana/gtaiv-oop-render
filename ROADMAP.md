# Roadmap

## Why this approach

- **A 64-bit binary patch** isn't possible: the instruction encoding, pointer
  sizes, struct layouts and calling conventions all change.
- **Static recompilation** (x86 → C → x64) keeps the game's memory in a 4 GB
  guest block, so the ceiling stays the same as with Large Address Aware
  (GTAIV.exe 1.2.0.59 already has the LAA flag). Truly widening pointers would
  need full-decompilation work, like re3.
- **Out-of-process rendering** goes after the real constraint. SISCO's
  "address-space brake" and its fragmentation warnings show that heavily
  modded GTA IV hits the 32-bit *address space* limit. If DXVK and the driver
  live in another process, their allocations leave the game's 4 GB.

```
GTAIV.exe (32-bit)                         RenderHost.exe (64-bit)
┌──────────────────────────────┐           ┌───────────────────────────┐
│ game + FusionFix + SISCO     │           │ decoder → replays calls   │
│   ↓ D3D9 calls               │  shared   │   ↓                       │
│ proxy d3d9 (fake devices,    │ ═memory═► │ DXVK x64 d3d9 → Vulkan    │
│ handles, staging ring)       │   ring    │   ↓                       │
└──────────────────────────────┘           │ GPU driver (64-bit space) │
                                           └───────────────────────────┘
```

Split at **D3D9**, not Vulkan: DXVK ships an x64 build, so the host is just an
ordinary 64-bit D3D9 program. Splitting at the Vulkan layer would leave DXVK
inside the 32-bit process.

## Milestones

### 0. Measure (go/no-go) — *in progress*
`src/diag/AddrSpaceDiag.asi`: snapshots of the address space showing free
space, fragmentation, and owners by module or mapped file.

**Question to answer:** how much of the 4 GB do DXVK, the Vulkan driver and
their mappings take, compared with the game's own heaps and streaming arena?
If the game's heaps dominate, moving rendering out frees little, and the
project needs rethinking.

- [x] Region walk, owner table, free-block histogram, CSV timeline
- [x] First run on DXVK (2026-11-26, 70 s idle in the safehouse; findings below)

**First results (idle, DXVK 3.1.1, RX 9070 XT):** about 2.6 GB of 4 GB used
within 10 s of loading. Largest free block about 1.25 GB, so fragmentation
isn't a problem while idle.

| Owner | VA | Whose |
|---|---|---|
| Private, 400 MB | 400 MB | Game: streaming arena (matches SISCO's `arena 409600 KB`) |
| Private, 152 MB | 152 MB | Game: audio heap (matches SISCO's `audio heap 152 MiB`) |
| Private, 128 MB | 128 MB | Game: main heap (matches SISCO's `main heap 128 MiB`) |
| `amdvlk32.dll` + `amdxc32.dll` + `amdenc32.dll` | ~305 MB | Driver code (Vulkan driver, shader compiler, encoder) |
| Mapped `<anonymous section>` | ~130 MB growth after load | Probably DXVK/driver mappings (to confirm) |
| Remaining private | ~1.3 GB in ~500 allocations | **Unknown**: RAGE resource data, DXVK, or driver? |
| `vulkan.dll` (DXVK code) | 7.5 MB | DXVK |

At least ~430 MB clearly belongs to the driver side and would leave the game
process. Whether it's more than that depends on who owns the unknown 1.3 GB,
and that's what 0b answers. Provisional verdict: **go**, pending 0b.
- [ ] Run a long modded session **on DXVK** (see the note below) and compare it
      with a native-D3D9 session
- [x] **0b:** attribute `MEM_PRIVATE` memory to callers. MinHook on the
      ntdll allocate, map, free and unmap calls. A frame-pointer stack walk
      (with a raw-stack scan as fallback) charges each allocation to the first
      non-Windows module. The table is lock-free, with one entry per 64 KB.
      Verified with `loadtest.exe`.
- [x] First driving session with 0b (2026-11-26, 131 s, SISCO budget 4000 MB)
- [x] Lag check (run A, 111 s, same setup): no lag. The diagnostic costs
      ~0.2% of one core in total (220 ms of hook time over 111 s, ~2 µs per
      call, worst single call 2.2 ms), plus a ~15 ms snapshot every 10 s on
      its own thread. The earlier lag was most likely a one-off, probably
      first-time shader compilation; not reproduced.
- [x] Long session (2026-11-26, 21.7 min, watched live with AddrSpaceMon):
      usage climbed to 3.5 GB by ~10 min. Then **SISCO's brake** stepped in
      when the largest free block hit 500 MB (`brake held at 587 s: budget
      4000 -> 2288 MB`, then `ceiling set at 2288 MB`) and held it flat at
      500 MB for the remaining 11 min. Normal exit, no crash. At the plateau:
      game 1032, unrecorded ~900, driver 841, renderer ~235, other 169,
      mods 105 MB. Movable: ~1.08 GB certain, plus ~0.9 GB unrecorded.
      **The address space caps SISCO's streaming budget at 2288 MB, out of
      the 4000 MB the card allows.** Raising that ceiling is the concrete,
      measurable goal for out-of-process rendering.
- [ ] **0c (optional):** confirm what "unrecorded" is. Hook the win32u
      `NtGdiDdDDI*` calls (`Lock2`, `CreateAllocation`, ...) and record the
      CPU pointers they return. By construction, unrecorded memory was
      created by a system call other than the memory ones. The 16/32 MB fully
      committed chunks look like GPU-heap mappings made by the graphics kernel
      for the driver.

**0b results (131 s of driving, 3405 MB used, largest free block 618 MB and falling):**

| Category | MB | Notes |
|---|---|---|
| game | 1017 | arena 400 + audio 152 + main heap 128 + ~340 that grows while driving |
| unrecorded | 881 | 16/32 MB private blocks created without a 32-bit ntdll call. Probably kernel WDDM allocations made for the driver. Grows while driving. |
| GPU driver | 780 | 305 code + 467 private (amdvlk32 heaps, amdxc32 128 MB reserve) |
| renderer | 274 | DXVK: 159 private + ~100 mapped (likely its 32-bit texture paging) |
| mods / other / Windows / before hooks | 125 / 154 / 95 / 77 | FusionFix 94 MB private; Steam overlay and fossilize layer ~64 MB |

Movable to the render host: **at least 1054 MB (31%)**, and up to **~1.9 GB
(57%)** if the unrecorded memory is driver-side. Verdict: **go**. Address
space ran down fast: free memory fell from 1457 MB to 691 MB in two minutes,
with SISCO's budget set to 4000 MB.

### 1. Pass-through proxy
A 32-bit `d3d9` proxy wrapping every interface (`IDirect3D9`, `Device`,
textures, surfaces, buffers, shaders, queries, state blocks) and forwarding to
the real implementation in-process. The game must behave identically with
FusionFix and SISCO.

- [x] **1a:** `vulkan.dll` proxy (all 17 exports; DXVK renamed to
      `dxvk_d3d9.dll`). Wraps `IDirect3D9` and the device, with per-frame
      call statistics. Wrapper bodies are generated from `d3d9.h`. Tested
      outside the game with `proxytest` and real DXVK 3.1.1.
- [x] 1a in the game (2026-11-26): works with FusionFix's Vulkan path, SISCO
      and the Steam overlay, with no noticeable performance change. Findings:
  - The game **presents through the swap chain** (`GetSwapChain` is its first
    device call, and device `Present` is never called), so frame stats need
    swap-chain wrapping (1b).
  - SISCO: `DXVK (version not found)`. It finds DXVK through the interop
    QueryInterface `{3461A81B-CE41-485B-B6B5-FCF08BA6A6BD}`, which passes
    through to DXVK, but reads DXVK's version from `vulkan.dll`. Cosmetic:
    all of SISCO's features stay on.
  - Startup: `Direct3DCreate9(0x80000020)`. `CreateDevice` with
    `PUREDEVICE|MULTITHREADED` fails in DXVK, then
    `HARDWARE_VP|MULTITHREADED` succeeds. Another component creates a
    throwaway `SOFTWARE_VP` device (overlay vtable probing). Fullscreen
    2560x1440 @ 360 Hz.
  - API surface: 15 `IDirect3D9` methods and **54 of 119 device methods**,
    including many **Get\* state queries** (`GetRenderState`,
    `GetSamplerState`, `GetTexture`, `GetViewport`, shader and stream
    getters). Out of process, these must be answered from a **shadow copy of
    the device state** in the proxy, not by a round trip. Also used: state
    blocks, `DrawPrimitiveUP` (inline vertex data), `SetStreamSourceFreq`
    (instancing), `CreateQuery`, `EvictManagedResources`.
  - One unexplained crash on the first launch (access violation in unmapped
    code, before the proxy logged anything); a retry worked. Add a minidump
    writer if it recurs.
- [x] **1b:** wrap every object the device hands out: 13 wrapped types,
      297 methods across 15 interfaces, generated from `d3d9.h`. Identity
      comes from a real→wrapper map; unwrapping from cookies in a
      `WrapperCore` placed right after each wrapper's vtable pointer.
      Lifetime: the wrapper is freed when the real object's count reaches
      zero, and texture surfaces and volumes are linked to their texture
      (shared count). `proxytest` passes 35/35 checks: identity, containers,
      locks, draws, queries, state blocks, render targets, Reset, swap-chain
      Present, release order, and no leaks.
- [x] 1b in the game (2026-11-26, 5 min, normal exit): **0 warnings**,
      meaning no object reached the proxy around the wrappers. Average
      59.1 fps (apparently capped at 60; one dip to 41). Only two
      QueryInterface bypasses remain: DXVK interop on IDirect3D9 (SISCO) and
      the refused Device9Ex query.
  - **Per-frame profile in gameplay: ~51k D3D9 calls per frame on average,
    up to 95k**, with ~7.8k draws. Biggest: `SetStreamSource` and
    `SetIndices` (~one per draw), pixel and vertex shader constants (~15.7k),
    `SetRenderState` (~6k), `SetTexture` (~3k). Locks: ~200 vertex-buffer
    and ~20 texture locks per frame.
  - **Consequence for the render host:** ~3 million calls/s at 60 fps. The
    encoding must be batched, with no system call per call, at roughly
    50–100 ns per call. Redundant `SetStreamSource`/`SetIndices` calls
    should be filtered out on the game side using the shadow state.
  - Live wrappers go up and down with streaming (max 54k, 43k at exit), so
    no unbounded leak. Per-kind created/destroyed counts are now in the
    stats report, to confirm next run.
  - Per-kind run (2026-11-26, 260 s, normal exit): at exit, 16.6k textures,
    18.8k vertex and 18.7k index buffers, 1.8k shaders, a fixed pool of 512
    queries, 7 state blocks. Textures are destroyed as the game streams
    (up to ~790 per 10 s); buffers mostly only grew in a run this short.
    A second run confirmed buffers too: in one minute, vertex buffers went
    15,943 → 15,479 and index buffers 15,856 → 15,352. **Every kind is
    freed, so there's no wrapper leak.**
    **The proxy's own memory is negligible:** it isn't among the owners
    above 2.3 MB (56k wrappers × ~64 bytes ≈ 3.5 MB). The renderer's
    ~410 MB is DXVK itself (`dxvk_d3d9.dll` 273 MB private + 109 MB mapped).
  - **Surface churn:** ~3.6k surface wrappers created and destroyed per
    second (~60 per frame), with only ~66 alive. These are probably
    GetRenderTarget/GetDepthStencilSurface/GetBackBuffer results released
    straight away: the visible count reaches 0 while DXVK keeps the surface
    alive internally. It's harmless in-process, but the render host should
    keep those handles cached (and answer the Get* calls from the shadow
    state) rather than doing a round trip each time.
  - SISCO's brake held at 184 s this run (budget 4000 → 2276, stepping down
    to 1892 MB by 252 s), against 587 s in the 0b run. Since the proxy isn't
    the one using memory, the difference is more likely the scene and
    streaming than the proxy. A normal-mode run over the same route would
    confirm it.
- [x] **1c:** decide what to do about QueryInterface paths that reach DXVK
      directly (e.g. SISCO's DXVK interop query), since those won't work
      across processes.
  - DXVK 3.1.1's `ID3D9VkInteropInterface` has two methods,
    `GetInstanceHandle` and `GetPhysicalDeviceHandle(adapter)`, plus
    `GetInstanceExtensions` in `ID3D9VkInteropInterface1`. All of them hand
    out raw Vulkan handles, which the caller then uses with its own Vulkan
    calls. Out of process they'd be the host's, which mean nothing in the
    game.
  - Measured (2026-11-27, SISCO 1.0.8). The proxy can wrap the interface
    and log the calling module, each method and its results
    (`Interop=log`, the default), or refuse the query (`Interop=refuse`).
    The wrapper's other interfaces are the IDirect3D9 wrapper's, so it
    isn't a way around the proxy.
    - Logged: `SISCO.asi` asks for `ID3D9VkInteropInterface` once, at
      Direct3DCreate9, and releases it straight away. **It calls no
      methods**: the query is only a DXVK check.
    - Refused: SISCO falls back to checking for `vulkan-1.dll` in the
      process ("assumed: vulkan-1.dll is loaded, no interop interface").
      Everything else in its log stays the same, including the card budget
      (15,419 MB), which it gets elsewhere.
    - Out of process, `vulkan-1.dll` won't be loaded in the game, so both
      checks would fail.
  - **Decision:** the proxy answers the query itself (`Interop=stub`). The
    object says DXVK is there, which is true since the host runs DXVK, and
    returns null Vulkan handles and no extensions, logging every call. No
    Vulkan loads in the game. If a later SISCO starts calling the methods,
    the log shows it. Then the answer is to agree on something with SISCO's
    author (e.g. a memory budget query the host answers), not to load
    Vulkan into the game. Stub mode is tested in proxytest and becomes the
    default in milestone 3.
  - Stub in the game (2026-11-27): SISCO reports DXVK with no fallback
    note, and the rest of its log is identical to the real interface's.

- Log which methods GTA IV calls and how often per frame. That defines the
  API surface that actually matters.
- Find out **how FusionFix chooses and loads its renderer.** Its binary
  references `d3d9.dll`, `vulkan.dll`, `vulkan-1.dll` and `winevulkan.dll`,
  and the `GraphicsAPI` switch in `GTAIV.EFLC.FusionFix.cfg`. The proxy has to
  sit in that chain without breaking FusionFix's own D3D9 hooks.
- Find out whether the game uses `D3DPOOL_MANAGED`, and how textures from RAGE
  resources get created and released.

### 2. Loopback serialization
Encode calls into a command buffer and decode them in the same process. Add
dump-to-file, plus a 64-bit offline replayer that replays captured frames. This
tests the protocol before inter-process communication adds its own failures.

- [x] **2a: the command buffer** (`src/proxy/loopback.*`, `Mode=loopback`).
      Objects are 32-bit handles, not pointers, and pointed-to data is
      copied into the command. The generator sorts every device-side
      method into one of two tiers (`generated/loopback_tiers.txt`):
  - **69 deferred:** all Set\*, Draw\* (including the UP variants, whose
    vertex data is copied), Clear, StretchRect, Query::Issue, StateBlock
    Apply/Capture, … They're encoded and return `D3D_OK`; a failure at
    execution time is logged.
  - **163 sync:** anything that returns data or objects, plus Lock/Unlock,
    Release, Present, Reset. These flush the buffer, then run directly, and
    each is counted, because out of process every one is a round trip.
  - One recursive lock orders encoding, flushing and sync calls across the
    game's threads (the device is MULTITHREADED).
  - proxytest passes in both modes, including a new pixel check (Clear plus
    DrawPrimitiveUP, read back through GetRenderTargetData).
- [x] 2a in the game (2026-11-26, 9.5 min, normal exit, two alt-tabs with
      five Resets, all OK): **59.5–60.1 fps throughout gameplay** (capped),
      including 80k–108k-call frames. Pass-through managed 53.7 fps at 80k.
      20k–108k commands per frame (0.7–7.8 MB, mostly shader constants),
      executing in 0.7–4.2 ms per frame. **0 stale handles, and 1 deferred
      failure in total:** BeginStateBlock → INVALIDCALL once at startup,
      probably the game's own double call (pass-through never checks).
      The proxy's own memory stays under 2.3 MB; the renderer's ~430 MB is
      DXVK.
  - **Sync calls: ~900–2,100 per frame**, i.e. 55k–125k per second at
    60 fps. Out of process, at ~5–10 µs per round trip, that's far too many,
    so 2b and milestone 4 aren't optional. Typical per frame:
    - vertex-buffer `Lock` + `Unlock`: 215–711 each (→ milestone 4: write
      into a staging ring, no round trip)
    - surface `Release` 128–178, texture `Release` ~24 (→ refcounts kept on
      the game side; releases become deferred commands)
    - `GetRenderTarget` 68–95, `GetSamplerState` 71, `GetViewport` 51–69,
      `GetTexture` 32, `GetDepthStencilSurface` 21–30 (→ 2b shadow state)
    - `GetSurfaceLevel` 43–57, `Surface::GetDesc` 25–34 (→ cached on the
      game side: these never change for a given object)
- [x] **2b: shadow state, built** (`src/proxy/shadow.*`). 14 Get\* methods
      are answered on the game side: render, sampler and texture-stage
      states, textures, render targets, depth stencil, viewport, scissor,
      FVF, declaration, shaders, stream sources, indices. Slots start out
      unknown, are filled by Set\* (via 17 generated hooks) or learned from
      the device the first time they're asked for, and become unknown again
      on Reset and StateBlock::Apply. Set\* calls made while a state block
      records are ignored, and SetRenderTarget(0) resets the viewport and
      scissor rect. A destroyed wrapper's slots go back to unknown.
      `ShadowVerify=1` checks every known answer against the device and
      logs mismatches. proxytest passes in pass-through, loopback, and
      loopback with verify, including 12 new state-query checks, with zero
      mismatches.
- [x] **Per-object caches, built** (`src/proxy/cache.cpp`, 2026-11-27).
      `GetDesc` of surfaces, volumes and buffers is read once when the
      wrapper is created. A texture's `GetSurfaceLevel`, `GetCubeMapSurface`
      and `GetVolumeLevel` remember the level wrapper the device returned
      (levels live exactly as long as their texture's wrapper). `ShadowVerify=1`
      checks these too. Together they target ~70–90 sync calls per frame.
- [x] **Game-side reference counts, verify only** (`wrappers.cpp`). Every
      wrapper family (a texture and its levels share one count) keeps the
      public count as the game sees it: probed from DXVK when the wrapper is
      created, +1 for every object a D3D9 call hands out, and followed
      through AddRef/Release. Each AddRef/Release is compared with DXVK's
      answer (`refcount mismatch:`). Nothing is deferred yet: that waits for
      a game run with zero mismatches. Then Release (~150–200 per frame)
      becomes a deferred command.
- [x] A double `BeginStateBlock` is now logged as a `note:` line, so the
      next loopback run shows whether the startup INVALIDCALL is the game's
      own double call. proxytest confirms DXVK answers INVALIDCALL to it.
- [x] **2b in the game, verify mode** (2026-11-27, 12.5 min: load, driving
      through several areas, one alt-tab Reset, quit from the menu). **0
      mismatches** on every check: ~210 shadow answers, ~88 cache answers
      and ~12,500 AddRef/Release per second. 0 stale handles, a steady 60 fps.
      The startup `BeginStateBlock` INVALIDCALL is the game's own double
      call: the `note:` line came right before it.
  - Finding: even in steady gameplay ~90 shadow lookups per frame find the
    state unknown and still ask the device. Something wipes the shadow every
    frame, most likely `StateBlock::Apply`, which clears everything. The
    report now names the Get\* methods that hit unknown state and counts the
    clears per frame. If Apply is the cause, the fix is a state-block-aware
    shadow: record what each block holds (recorded blocks: the Set\* calls
    between Begin and End; `CreateStateBlock`: its type's state set;
    `Capture`: a snapshot of the shadow), and apply exactly that.
  - Finding: the game never releases its device at exit, only its
    IDirect3D9 (the real count reaches 0 while the device is alive). It
    happened in the 2a run too and is harmless at process exit, but the
    device wrapper then holds a dangling parent pointer. Totals are now
    also logged at IDirect3D9 release.
- [x] **2b without verify** (2026-11-27, ~6 min, mostly a shootout standing
      still rather than driving, so less streaming than usual). Sync calls per frame are
      down to **~590–850** (2a: ~900–2,100). The cache answered ~2 million
      calls in total, and 7.7 million more AddRef/Release matched DXVK. What's
      left per frame: surface `Release` 175–254, vertex-buffer `Lock` and
      `Unlock` 125–250 each, `GetRenderTarget` 62–91, texture `Release` 24,
      `GetSamplerState` 16–18, texture `LockRect`/`UnlockRect` up to 17,
      `GetTexture` 8.
  - **The cause of the unknown shadow state wasn't StateBlock::Apply.**
    The breakdown showed `GetRenderTarget` behind 62–91 of the ~90–118
    misses a frame, and the wrapper stats showed **~37–44k surface wrappers
    created and destroyed every 10 s**. The game gets its back buffer and
    releases it ~70 times a frame. Each time the public count reached 0,
    the proxy freed the wrapper (and its handle, and the shadow's link to
    it), although the back buffer lives on in the device. Fixed: implicit
    surfaces (swap-chain back buffers, the automatic depth stencil) keep
    their wrappers at count 0. Those wrappers are dropped only before a
    Reset (when nothing holds them, so a capture destroys their handles
    before the Reset record) or with the device. proxytest checks the
    identity across count 0.
  - The shadow is also cleared 5 times a frame by `StateBlock::Apply`
    (`GetSamplerState` 16–18 and `GetTexture` 8 misses a frame). Apply no
    longer clears render targets or the depth stencil, which state blocks
    don't hold. A state-block-aware shadow would remove the rest.
  - **Capture bug, fixed:** GTA IV creates a short-lived second device (its
    own IDirect3D9, software vertex processing) right after the real one.
    Releasing it stopped the capture after 1.3 s. The capture now stops
    with the last device, the replayer handles several, and proxytest makes
    such a device too. The 1.3 s of startup that was captured replays
    through DXVK 3.1.1 x64 with 0 errors: both devices, 920 pixel and 876
    vertex shaders from the captured bytecode, 1,024 queries, the first
    texture uploads.
- [x] **2c: capture to file and an x64 offline replayer, built**
      (`src/proxy/capture.*`, `src/proxy/protocol.h`, `src/replay/`,
      2026-11-27). The protocol header is shared by both architectures (all
      fields 32-bit, nothing pointer-sized). The capture holds the deferred
      command stream as is, a `Cap_*` record for each sync call that
      creates or returns objects (47 methods, generated, including the
      hand-written shadow and cache getters' device path), Present and
      Reset (present parameters without the window handle), uploads at
      Unlock (only the locked range, packed row by row, per format block
      size), handle destruction, and the original run's deferred failures.
      The replayer holds one reference per handle and checks every result
      and every returned object against the recorded handle. proxytest's
      capture (6.5k frames, 85k records, a Reset with resources recreated)
      replays with 0 errors and 0 objects left over in a 64-bit process
      through DXVK 3.1.1 x64 (the same version as the game's DXVK, so the
      render host's setup) and Windows' D3D9, and in a 32-bit process
      through the game's own DXVK. The dumped frames match the original,
      before and after the Reset.
      Only 4 calls can't be captured (patch draws, `GetDC`/`ReleaseDC`), and
      they're flagged if used.
- [x] **2c in the game** (2026-11-27, run 3: verify + capture). The
      capture hit its 4 GB cap after 1,300 frames (startup, Niko's
      apartment, the street outside): 14.1 million records, 155k uploads,
      0 missed calls. **It replays in the 64-bit replayer through DXVK 3.1.1
      x64 with 0 errors**, and the dumped frames are the game's frames
      (apartment interior, street with cars and pedestrians). The two
      Presents that returned D3DERR_DEVICELOST in the game (fullscreen mode
      changes before its Resets) are counted as expected, since the replay
      runs windowed. Verify mode in the same run: 0 mismatches; surface
      wrapper churn down from ~40k to 2 per 10 s; `GetRenderTarget` gone
      from the unknown-state list (~23 unknown lookups a frame, from ~90).
  - **Capture slowed the game to 2–6 fps.** It wasn't the disk (~9–15 MB/s
    in the slow stretches). 2.3 GB of the 3 GB of uploads came from three
    dynamic vertex buffers, refilled every frame, and the capture read the
    locked memory back at Unlock. A benchmark against the game's DXVK:
    dynamic default-pool buffers write at ~23 GB/s but **read at ~96 MB/s**
    (DXVK maps them where the GPU reads them). Every other kind of buffer
    and texture reads at ~28 GB/s. Fixed by staging: while capturing, Lock
    on a dynamic default-pool buffer returns a normal-memory copy of the
    buffer, and Unlock writes the locked range to the real one and records
    it from the copy. Every write goes through a lock, so the copy holds
    the buffer's contents (NOOVERWRITE stays correct). proxytest draws from
    a DISCARD-then-NOOVERWRITE dynamic buffer and checks the pixels.
    Milestone 4 needs the same thing: the game must never read from or
    hold the real resource memory.
  - Capture size: ~3.2 MB a frame on average here (median 1.7 MB, worst
    63 MB, while streaming the apartment). The 4 GB cap holds ~20 s of
    streaming-heavy play.
- [x] **Deferred AddRef/Release, built** (`wrappers.cpp`, 2026-11-27). After
      three game runs with 0 refcount mismatches, the game-side count is now
      the answer. AddRef and Release encode `Ref_AddRef`/`Ref_Release` with
      the count the game was told, and the decoder checks it against DXVK's
      (`refcount mismatch: deferred ...`). At zero the wrapper is destroyed
      at once: map entry, shadow slots, lock state. Its handles (a texture's
      levels too) go out as `FreeHandle` commands after the Release, so
      earlier commands that use the object still find it, and a handle
      can't be reused until the stream has freed it. The capture carries the
      same commands, and the replayer drops its reference at `FreeHandle`.
      `Cap_Destroy` is now only for devices, and the capture version is 2.
      Before a Reset, idle implicit surfaces are judged by the game-side
      count, and their `FreeHandle`s are flushed ahead of the Reset. This
      matches the out-of-process design: the game side decides lifetimes
      and the host follows the stream. Expected gain: the ~200–280 surface
      and texture `Release` sync calls a frame. proxytest adds a buffer
      released while bound, reuse of a freed handle, and a texture released
      while bound coming back from `GetTexture`. test-proxy now fails on any
      `loopback error` line, such as a stale handle.
- [x] **State-block-aware shadow, built** (`shadow.*`, 2026-11-27). Set\*
      calls made while recording go into a recording state, and EndStateBlock
      turns that into the block's contents. `CreateStateBlock(D3DSBT_ALL)`
      snapshots the whole shadow except targets. Apply copies the slots a
      block covers, and Capture refreshes them from the shadow. Values that
      were unknown stay unknown, setting FVF or declaration makes the other
      unknown, and a destroyed wrapper is scrubbed from every block. Only
      `D3DSBT_PIXELSTATE`/`VERTEXSTATE` blocks still clear the shadow on Apply.
      The report shows Applies followed against clears, so a game run shows
      which kinds GTA IV uses. A second BeginStateBlock no longer restarts
      the recording (D3D9 rejects it and goes on recording the first block).
      proxytest covers recorded blocks, Capture, objects and FVF in blocks,
      an ALL block, and a texture only a block holds. Verify mode had 0
      mismatches.

### 3. Out-of-process
`RenderHost.exe` (x64) runs a shared-memory ring buffer with x64 DXVK. Goal:
the main menu renders.

- **We ship our own DXVK; FusionFix's isn't used** (decided 2026-11-27,
  because the user wants to release this, e.g. on Nexus, and not wait for
  FusionFix to update DXVK). Once rendering is out of process, the game
  process loads only the proxy. The host loads the x64 DXVK we bundle (zlib
  licence: redistributable, keep its notice). DXVK 3.2 already passes
  everything outside the game on both sides (proxytest through 3.2 x32,
  replay through 3.2 x64), and captures don't depend on the DXVK version.
  What still ties us to FusionFix and SISCO:
  - FusionFix's `d3d9.dll` switcher loads a file named `vulkan.dll` when
    `GraphicsAPI = 1`. That's where the proxy sits. The proxy exports the
    whole d3d9 set, so it could also be installed as `d3d9.dll` for setups
    without FusionFix.
  - **DXVK's built-in GTAIV.exe profile.** It's chosen by exe name, so the
    host won't get it. In 3.1.1 and 3.2 (the same in both) it's
    `d3d9.hideNvidiaGpu = True`, `dxgi.maxDeviceMemory = 128`,
    `d3d9.supportDFFormats = False` and `d3d9.deviceLossOnFocusLoss = True`.
    Some of them change what IDirect3D9 reports to the game, so they matter
    for the host's answers to adapter/caps queries (step 4).
    - [x] **Done (tested in game 2026-11-28, run 13):** `src/host/dxvk.conf` carries the
          first three. The build copies it next to `RenderHost.exe`, and so
          does `gta-mode.ps1 -RenderHost`. The host sets `DXVK_CONFIG_FILE`
          to it before loading DXVK (an existing `DXVK_CONFIG_FILE` wins),
          so it doesn't depend on the working folder. Its DXVK logs `Found
          config file` and the three settings, and `test-proxy.ps1` checks
          that in every host mode. `deviceLossOnFocusLoss` is left out: the
          host is always windowed with its own hidden focus window, and
          losing the device on alt-tab is the game side's to report. Check
          the profile again whenever the bundled DXVK changes.
  - FusionFix's plugin and SISCO look for `vulkan.dll` and `vulkan-1.dll`
    to detect DXVK. SISCO says it needs DXVK (its interop interface) and is
    tested on 3.x. Out of process, `vulkan-1.dll` won't be in the game
    unless the proxy loads it. See 1c.
  - **Keeping DXVK up to date.** The host's DXVK is pinned by version and
    SHA-256 and downloaded at build or packaging time. A new DXVK release
    should open a PR that bumps the pin. Dependabot can't do this (a release
    zip isn't a package ecosystem it tracks). Use either Renovate (a custom
    regex manager on the version string, `github-releases` datasource for
    `doitsujin/dxvk`) or a small scheduled GitHub Action that compares
    `gh api repos/doitsujin/dxvk/releases/latest` with the pin. GitHub's
    hosted runners have no GPU, so CI can check that the download and build
    succeed. A local `test-proxy.ps1` run and a replay stay the gate before
    merging, along with a check of DXVK's GTAIV.exe profile for changes.

- **Biggest risk: presenting to the game's window from another process.**
  Plan A is a host-owned child window parented to the game's window (how
  Chromium's GPU process does it). Prototype this early, even before
  milestone 1 is finished.
- [x] Window prototype (`src/proto/window`): `WinTestOwner.exe` (x86, a
      window that never paints, like the game) starts `WinTestRender.exe`
      (x64), which renders into the owner's window, either through its own
      `WS_CHILD | WS_DISABLED` window ("child") or by handing the owner's
      window straight to CreateDevice ("direct"). Scripted run: hit test at
      2 s, resize to 1280x720 at 3 s, a 1.5 s owner stall at 6 s, close at 9 s.
  - **Native D3D9 (x64), both modes pass:** CreateDevice on another process's
    window works; ~3,600–4,100 fps; the hit test lands on the owner's window
    in both modes (the disabled child passes mouse input through); Reset
    follows the resize; the owner's 1.5 s stall doesn't freeze rendering
    (worst frame ≤ 14.5 ms, 0 frames over 100 ms); the renderer notices the
    window closing and exits cleanly.
  - [x] **x64 DXVK 3.2** (official release, in `build\third_party\dxvk\`):
        **both modes pass** too. ~4,300–4,900 fps, the hit test reaches the
        owner, and real mouse movement reached the owner window (126 and 40
        WM_MOUSEMOVE). The resize is followed (VK_SUBOPTIMAL, then the
        swapchain is recreated), the 1.5 s owner stall doesn't freeze
        rendering (worst ≤ 14.9 ms), and the exit is clean. The only DXVK
        error is `Failed to get surface capabilities: -13`
        (VK_ERROR_SURFACE_LOST) as the window closes, which is expected.
        The first frame took 898 ms in child mode and 138 ms in direct
        mode, which is a one-time startup cost (swapchain and pipeline
        creation on a cold cache).
  - **Decision:** both approaches work, so **direct mode is plan A**: fewer
    moving parts, and no cross-process parent/child window, whose input
    queues Windows links together. Child mode stays the fallback, for
    example if the game's own window handling fights DXVK's.
  - Consequence to plan for: anything that hooks Present inside the game
    process (the Steam overlay, FusionFix's own D3D9 hooks) will have no
    D3D9 device there to hook once rendering moves out.
  - [ ] Still to try: borderless fullscreen at the game's 2560x1440, the
        game's own fullscreen/alt-tab behaviour, and real input by hand
        (`--interactive`).

- **Order of work.** Each step keeps the game playable:
  1. **The live mirror** (`Host=mirror`). The capture's stream goes into a
     shared-memory ring instead of a file, and `RenderHost.exe` replays it
     live through x64 DXVK while the game still renders itself. This tests
     the ring, the host process and live decoding at game speed, with
     nothing at stake in game.
  2. **The host answers.** Sync calls become round trips: the host runs the
     call and sends the result back on a second ring. Lock data already
     travels as upload records. Until then, the game's own DXVK answers.
     Run 7 showed what the round trips are in steady play: ~880 of ~890
     sync calls a frame are vertex-buffer Lock/Unlock. About 98% of the
     uploads go to 7 dynamic buffers of 2.2 MB in all. So first:
     - **2a, buffer locks without round trips** (`staging.cpp`, built
       2026-11-27). Dynamic default-pool buffer locks are answered on the
       game side from a copy in normal memory, and Unlock becomes an
       `UploadBuffer` command in the stream, which the loopback decoder
       and the host both execute. This replaces the capture's own staging.
       Step 3 needs it anyway: by then there's no DXVK in the game to lock.
       Run 8: sync calls per frame went from ~890 to a median of 38, and
       the host had 0 errors. But GTA IV sometimes locks a whole 1.5 MB
       dynamic buffer hundreds of times a frame to write a little of it,
       and sending the whole range made ~100 MB a frame. So the copies are
       write-watched memory (`MEM_WRITE_WATCH` + `GetWriteWatch`), and
       Unlock sends only the 4 KB pages that were written.
     - **2b, the reply channel** for the ~10 a frame that remain: creates,
       `GetBackBuffer`, query `GetData`, `Present`, `GetFVF`, texture
       `LockRect`. Some can go too: creates can be optimistic (the game
       gets a handle at once; a failure shows up later), and
       `GetBackBuffer` and `GetFVF` can be answered on the game side.
       - Done first (built 2026-11-27): texture `GetLevelDesc` is answered
         from level 0's description, with each size halved per level
         (run 8 had spikes of 263 a frame). `GetFVF` after
         `SetVertexDeclaration` is learned once per declaration, since
         DXVK fixes it when the declaration is created. `GetBackBuffer`
         stays sync for now (once a frame): back buffers are replaced on
         `Reset`, so a cache needs care for little gain.
       - The reply channel itself (built 2026-11-27). Records of sync calls
         that return an HRESULT, and query `GetData` (now recorded for
         this), set a flag in the record header. The host replies on a
         second ring (1 MB) with its result, any output and its
         QueryPerformanceCounter time when it finished, which is the same
         clock in both processes. While the game's DXVK still renders, the
         game checks each reply against its own answer. Expected
         differences are counted but aren't errors: a query done on one
         side only, or a device lost in the game but not in the windowed
         host. The report gives the round trip (median, 95th percentile,
         max, per op). The stream now goes out in 256 KB pieces as the
         frame is built, so the host works alongside the game instead of
         getting the whole frame at `Present`. `HostReplies=wait` makes
         each call wait for its reply, for measuring. It costs more than
         step 3 will, since the game has presented by then.
       - **Tested in game** (run 10, 2026-11-28, ~6.5 min): 146,337
         replies checked against the game's DXVK, 0 mismatches. The host
         had 0 errors. Round trips while the game doesn't wait: median
         ≤ 0.3 ms, 95% under 2.5 ms in play, but 150–183 ms spikes when
         the host falls behind the stream. The game wrote up to 13 MB a
         frame into dynamic buffers there, and briefly waited for ring
         space 9 times (0.79 s in all).
       - **Run 10b** (`HostReplies=wait`, ~11 min): 190,725 replies, 0
         mismatches, 0 ring waits. Waiting costs 0.3–1.3 ms a frame, mostly
         `Present`. The creates are ≤ 0.14 ms each, so optimistic creates
         are dropped for now.
       - Not covered yet: read-back locks (`LockRect` with
         `D3DLOCK_READONLY` after `GetRenderTargetData`) and
         `TestCooperativeLevel`. The game side answers them until step 3
         needs them.
  3. **The host presents** into the game's window (direct mode, from the
     prototype), and the game's DXVK stops rendering.
     - **3a, the host's frame on screen** (`Host=present`, built and
       **tested in game** 2026-11-28, run 11: the host's frame on screen
       for ~6 minutes at 58.5–60 fps, the game waiting for the host
       ≤ 0.44 ms a frame, 0 reply mismatches, host 0 errors; the Steam
       overlay opens but can't be seen, see STATUS.md). The stream records the game's
       window (the present parameters' window word, which was 0 before),
       and the host puts its device there: windowed, its own hidden window
       as the focus window, `D3DCREATE_NOWINDOWCHANGES`. The game's DXVK
       still runs every call, so every answer the game gets stays as it
       was, but on a hidden window of the proxy's, windowed and without
       vsync. `GetPresentParameters` gives the game back what it asked
       for. Pacing: the game's `Present` waits while more than
       `HostFramesAhead` (default 2) of its Presents have no reply yet, so
       the host's vsync paces the game and the host can't fall far behind
       (input latency). Fallback: once the host is gone, the game's
       `Present` goes to its own window (`hDestWindowOverride`), and the
       host releases its devices before it says it's gone, so the window
       is free by then. Outside the game: proxytest reads its window back
       with `PrintWindow` and finds the frames, both with the host
       presenting and after the host quits (`--quit-after 30`). A host
       that doesn't present makes that check fail, as it should.
       Still the game's DXVK renders every frame (to nothing), so the GPU
       does the work twice: 3b drops that.
     - **3b, the game's DXVK stops drawing** (`GameDraws=0`, built and
       **tested in game** 2026-11-28, run 12: 11 minutes with only the host
       drawing, ~3,400 draws and clears a frame skipped in the game,
       59–60 fps, no read-backs, 0 reply mismatches). The game-side decoder skips
       draws and clears; state, uploads and `Present` (to the hidden
       window) still run, so DXVK keeps recycling its resources and every
       answer stays the same. Which answers depend on drawing? A scan of
       run 3's capture (1,300 frames): the only queries are event queries
       (1,537 made, 3,461 `Issue(END)`), and there's no
       `GetRenderTargetData`, `GetFrontBufferData`, `StretchRect`,
       `UpdateSurface` or `ColorFill`. GTA IV never calls
       `CreateRenderTarget`, so it has no lockable render target. So
       `GetData` takes the host's answer (it waits for the reply), and the
       read-backs are covered by turning drawing back on for good, logged
       (`no-draw:`): `GetRenderTargetData`, `GetFrontBufferData`, locks of
       lockable render targets and depth buffers, and read-only locks of
       default-pool surfaces. Other surface locks are logged once per
       kind. Answering read-backs from the host instead (its pixels in a
       reply) is left until a game needs it. Outside the game
       (`host-present-nodraw`): the window shows the host's frames, the
       event query gets the host's answers, and the read-back at the end
       turns drawing back on.
     - **Present borderless, whatever the game asks for.** (Built
       2026-11-28 for the test package, since the game without FusionFix
       asks for fullscreen: the proxy makes the game's window a borderless
       popup over its monitor, the host's DXVK scales the frame to it, and
       the host keeps presents to the refresh rate the game asked for.
       `test-proxy.ps1`'s `host-present-fullscreen` mode checks all three.
       Not yet tested in game.) The host owns
       the swapchain, so it can show the game's "fullscreen" as a
       borderless window at the desktop's mode (the replay already forces
       windowed). The game still gets the device-lost/Reset cycle it
       expects on alt-tab, since the proxy answers those calls, but
       there's no exclusive mode switch and no swapchain rebuild back into
       exclusive mode. Why: on 2026-11-27 the game hung twice in normal
       play (DXVK 3.1.1 alone, none of our files), both times entering
       exclusive fullscreen on a 2560x1440@360 monitor, at its own
       desktop mode (so no mode change). Once after an alt-tab
       (`VK_ERROR_DEVICE_LOST` while rebuilding the swapchain), once
       toggling windowed and fullscreen (silent after the swapchain was
       built). Run 4's loopback hang looks like the same thing. In
       FusionFix's borderless windowed mode, over a dozen alt-tabs didn't
       hang once. So exclusive fullscreen is the trigger: **borderless is
       the host's default**. Exclusive fullscreen can stay an option for
       anyone who wants it. (Also seen: leaving exclusive fullscreen,
       DXVK restores the saved mode of every monitor, not just the game's.
       Borderless avoids that too.)
  4. **No DXVK in the game.** The IDirect3D9 queries (adapters, caps,
     formats) are answered by the host or from a table it sends at startup,
     and the interop stub (1c) answers SISCO. Only then does the address
     space come back. That's when DXVK's GTAIV.exe profile has to come
     along as the host's `dxvk.conf`.
     - **4a, the host answers IDirect3D9** (built 2026-11-28, checked
       like the replies in run 10; **tested in game**, run 14: 4,032
       answers, 0 differ, over 3 adapters, DF24/RAWZ/INTZ/NVDB included). GTA IV calls `GetAdapterCount` and a
       CreateDevice that fails (`PUREDEVICE` without a vertex processing
       flag, `D3DERR_INVALIDCALL`) before any device exists, so the host
       now starts at the first `Direct3DCreate9`. The other queries come
       after the first device, all at startup (none per frame in run 13).
       All 12 query methods are hand-written (`adapter.cpp`) and recorded
       as `Cap_IDirect3D9_*` with the game's answer; a CreateDevice that
       fails in the game is a `Cap_CreateDevice` with handle 0, and the host
       tries the same call (releasing the device if it gets one). Outputs
       go through zeroed structs on both sides, so bytes the call doesn't
       write compare equal; replies carry up to 2 KB now (the adapter
       identifier is 1,100 bytes; on x64 it has 4 bytes of padding at the
       end, which aren't sent). The bench found one real difference at
       once: DXVK names the driver DLL by its own bitness (`aticfx32.dll`
       and `igdumd32.dll` in x86, `...64.dll` in x64, `nvd3dum.dll` in
       both), so the host reports the `32.dll` name. Outside the game every
       host mode checks proxytest's 102 IDirect3D9 calls (84 of them
       display modes) and its failed CreateDevice: 0 differ. proxytest's
       DXVK gets the host's `dxvk.conf` there, since the game's DXVK has
       those settings built in.
     - **4b, the device's own queries** (built 2026-12-01,
       `device_queries.cpp`). GTA IV asks for three, all at startup:
       `GetDeviceCaps`, `GetDisplayMode` and `GetCreationParameters`; it
       never calls `TestCooperativeLevel` or `GetAvailableTextureMem` with
       FusionFix (the plain game may). `TestCooperativeLevel`,
       `GetAvailableTextureMem`, `GetDeviceCaps`, `GetDisplayMode` and
       `GetNumberOfSwapChains` are recorded as `Cap_IDirect3DDevice9_*` and
       checked like 4a. `GetAvailableTextureMem` depends on what each side
       has allocated, so a different answer is logged, not counted.
       `GetCreationParameters` is answered on the game side from the
       `CreateDevice` arguments: the host's device has its own focus window
       and flags, and with `Host=present` the game's DXVK reported our
       hidden window as the focus window (a bug since step 3a, now fixed).
     - **4c, the game's DXVK not loaded at all.** What GTA IV still needs
       it for (run 18's 111 methods): creates; the getters that hand out
       objects (`GetSwapChain`, `GetBackBuffer`, shaders' `GetDevice` and
       `GetFunction`); `Present`, query `GetData`, `Reset` and
       `CreateDevice`; and the IDirect3D9 queries, which the host answers
       but the game's DXVK is still asked too. Refcounts are already counted
       on the game side (checked against DXVK), and so are the shadow
       state, the caches and every lock. In steps, each with the game's
       DXVK still there to check against:
       1. **Creates on the game side** (`deferred_creates.cpp`; **tested in
          game**, run 19, 2026-12-01: 72,650 creates, 0 descriptions
          differed): textures, cube textures, vertex and index
          buffers, shaders and vertex declarations. The game gets a wrapper
          at once, with a handle and a description worked out from the
          arguments, and the create goes into the command stream as the
          capture's record (`Cap_IDirect3DDevice9_Create*`), which the host
          already replays. The loopback decoder makes the real object and
          binds it to the waiting wrapper, checking the description against
          DXVK's. A wrapper waits in the identity map under its own address
          until then; anything that needs the real object is a sync call,
          which flushes first. `DeferCreates=0` turns it off. Queries and
          state blocks stay sync (few, and `CreateQuery` with no output is a
          support check).
       2. **The getters that hand out objects, answered on the game side**
          (`cache.cpp`; **tested in game**, run 20, 2026-12-02: 641,778
          cached answers checked, 0 mismatches; the game's sync calls are
          down to `Present` and `GetData`). `GetSwapChain(0)` and `GetBackBuffer` (the swap chain's,
          which GTA IV calls once a frame, and the device's through it) come
          from wrappers kept once DXVK has returned them. The implicit swap
          chain is an implicit wrapper now, kept at a count of 0 like the
          back buffers, so these stay valid until a `Reset`, before which
          `dropImplicitWrappers` empties the caches. Shaders' `GetFunction`
          comes from a copy of the bytecode the deferred create kept, with
          DXVK's rules for short buffers and null pointers. `GetDevice` on
          every object returns the device wrapper. The first call for each
          object is still a recorded sync call, which binds its handle on
          the host's side. Without DXVK (part 4), the swap chain and back
          buffer wrappers will have to be made at `CreateDevice` and `Reset`
          instead, with a deferred record of each so that the host binds the
          same handles.
       3. **The host's answers** (`HostAnswers`, host.h; **tested in
          game**, run 21, 2026-12-02: 0 differ, every Reset answered
          D3D_OK by the host, `GetData` the only sync call a frame). IDirect3D9's queries, the device's
          queries (`TestCooperativeLevel` among them) and `Reset` wait for
          the host's reply and the game gets the host's answer; the game's
          DXVK is still asked, only to check against. `Present` tells the
          game `D3D_OK` (the host's reply is checked and still paces it), so
          it isn't a round trip any more. Query `GetData` asks only the host:
          whether a query is done is timing, so there's nothing to compare.
          Without an answer from the host, the game falls back to its own
          DXVK's. `GetFVF` with a declaration set comes from the FVF worked
          out at the deferred create with DXVK's rule (each element maps to
          FVF bits; any element without one makes it 0), not learned from
          DXVK. That leaves `GetData` as the one round trip a frame.
       4. **The game's DXVK not loaded**, in two halves:
          - **4a, nothing GTA IV calls needs it** (**tested in game**, run
            22, 2026-12-02: in a whole session the only sync calls were
            `GetData`, the host-answered `GetDeviceCaps`, `GetDisplayMode`
            and `Reset`, and the device's last `Release`; verify 0
            mismatches). The game's DXVK is still
            loaded, but only so that verify mode can check every answer
            against it. What run 21 still asked DXVK:
            - Queries and state blocks are created on the game side, like
              textures (`CreateQuery`, `CreateStateBlock`, `EndStateBlock`).
              The calls that fail get DXVK's answers: the support check
              and the query types DXVK lacks, a state block while one is
              being recorded, `EndStateBlock` with nothing recorded.
            - Texture levels (`GetSurfaceLevel`, `GetCubeMapSurface`) are
              made the first time the game asks for one, sharing their
              texture's count.
            - The swap chain, back buffers and automatic depth stencil
              are made at `CreateDevice` and after each `Reset`, each with
              the record that binds the same handle for the host (step 2's
              note).
            - The shadow starts from DXVK's defaults (`ResetState`) at
              both, so the first `Get` of each state needs no call.
            - The device's count is kept on the game side, from DXVK's
              rule: an object counts once when the game's hold on it goes
              from 0 to 1. `QueryInterface(IDirect3DDevice9Ex)` is
              answered no.
            - `GetPresentParameters` comes from what the game passed,
              filled in.
          - **4b, without it** (built 2026-12-02; **tested in game in
            run 23**: no DXVK or GPU driver in the game process, no call
            needed a real object, host 0 errors, peak address space
            1,879 MB against run 22's 3,523 MB): `GameDxvk=0` (`gta-mode.ps1 -NoGameDxvk`). The proxy
            loads no DXVK; its other exports are stubs with DXVK's
            signatures. The command buffer goes to the host at every
            flush and nothing decodes it in the game. Only with
            `Host=present`, `GameDraws=0`, the host's answers, deferred
            creates and staged locks, without `ShadowVerify`; otherwise
            the reason is logged and DXVK is loaded.
            - `CreateDevice` and `Reset` run DXVK's checks on the game
              side (`CreateDeviceEx`, `ValidatePresentationParameters`),
              fill the present parameters in as DXVK does
              (`NormalizePresentParameters`), and take the host's answer.
              `D3DRS_POINTSIZE_MAX` comes from the host's caps.
            - `IDirect3D9` and the device count their references on the
              game side. `Present` tells the game `D3D_OK` while the host
              takes the stream, `D3DERR_DEVICELOST` once it's gone.
              `GetContainer` comes from the wrappers. The interop query
              gets the stub (`Interop=stub`, run 6).
            - Every call that would still reach a real object (the
              generated sync calls, cache and shadow misses) gets
              `noReal`: `D3DERR_INVALIDCALL`, a null out pointer, or 0,
              which is DXVK's answer for the cases that get there (a
              level or swap chain that doesn't exist, a null size).
              Each is logged once by name and counted at the end. The
              getters GTA IV never calls (`GetType`, `GetDataSize`,
              `GetStreamSourceFreq`, read-only locks, volume textures)
              have no game-side answer yet.
            - Bench (`test-proxy.ps1`'s `host-nodxvk`): proxytest runs
              with no DXVK in its process. The only calls without a real
              object are the three DXVK fails too, and the host has 0
              errors.
            - Then measure the address space (milestone 4's last step):
              **done**, run 24, 2026-12-03 (below, under milestone 4).
- [x] **Step 1, the live mirror** (2026-11-27). The proxy side is
      `host.cpp` and the ring layout is `ring.h`: 64 MB by default, one
      writer and one reader, an event each way, the same layout on x86 and
      x64. Records may span writes and the ring's end, and the host parses
      them from its own copy. The host is `src/host/main.cpp`, and the
      replayer's core moved to `replayer.cpp` so both use it. If the host
      exits, or reads nothing for 10 s while the ring is full, the proxy
      stops streaming and the game carries on.
  - Outside the game (test-proxy's `host` mode): the host replayed all
    5,514 frames proxytest rendered, through x64 DXVK, with 0 errors and no
    waits for ring space.
  - [x] In the game (run 7, 9 minutes): the host replayed 31,832 frames
        (121 GB of stream) with 0 errors, at 60 frames/s and 15–45% busy,
        and its dumped frames are the game's. The game stayed at 60 fps. It
        waited for ring space only in the first minute (~11 s in all),
        while the host built its pipelines on a cold cache and took ~4 GB
        of uploads. A warm pipeline cache and a bigger ring at startup
        would hide that. Once the host renders for real, it's loading time
        anyway.

### 4. Resources
Texture and buffer `Lock`/`Unlock` go through a staging ring in shared memory.
The game never holds the real resource data. This is the milestone that
actually frees address space.

- [x] **Locks on the game side** (`transient_staging.cpp`; tested in game,
      run 18, 2026-12-01: smooth, 58.5–60 fps).
      Dynamic default-pool buffers already were (2a, with a lasting
      write-watched copy, 2.6 MB in all). Now texture levels, cube faces,
      lockable surfaces and every other buffer are too, but with a buffer
      for that one lock, freed at Unlock: their data is what this milestone
      moves out. Unlock sends the locked rows (`UploadRect`, the layout of
      `Cap_UploadRect`) or range (`UploadBuffer`) through the stream, which
      both the loopback decoder and the host apply. The game's pitch is
      DXVK's (whole blocks, 4-byte aligned; checked in verify mode).
      The catch: the game can't see what a resource held before. A lock
      that writes only part of what it locked would lose the rest. So the
      buffer starts filled with an 8-byte marker pattern (laid by offset,
      so a solid colour can't look like it), and at Unlock runs of it that
      are still there are counted, logged, and left out of the upload (sent
      in pieces), so those parts keep their old contents on both sides with
      nothing read back. GTA IV does leave parts: it locks its streamed
      buffers whole (rounded up to 4 KB) and writes only what it uses. The
      first version read those parts back from the game's DXVK, and that
      stalled streaming badly (2026-12-01 run). A lock that reads old data
      back can't be seen by the marker: `StageWatch=1` catches it (the
      memory is unreachable until the first touch, which says whether it
      was a read). It found GTA IV reading 128x128 `R32F` tables through
      ordinary locks; textures in float formats now keep a copy of the
      whole level on the game side (18 levels, 1.1 MB in run 18). Render
      targets, depth surfaces,
      default-pool surfaces that aren't dynamic, and read-only locks still
      go to the game's DXVK.
- [x] **The address space freed** (run 24, 2026-12-03; milestone 4
      complete). The same 14-minute route, played as the game normally
      runs and with no DXVK in the game (step 4c): peak use 3,638 →
      1,943 MB, the lowest largest free block 331 → 1,890 MB. The GPU
      driver (747 MB) and the unrecorded memory (~930 MB, the driver's,
      mapped by the kernel) leave the game. SISCO's address-space brake,
      which cut its streaming budget from 4000 to 2133 MB in the normal
      game, never fires, and the game's own share grew by 261 MB.

### 5. Sync points and lifecycle
Queries, `GetRenderTargetData`, `Reset`, device loss, alt-tab, resolution
changes. Every call that has to wait for the host stalls the pipeline, so keep
them few and make them asynchronous where possible.

**Where it starts (draft, 2026-12-03).** Milestones 3 and 4 already did the
everyday half of this, so what's left is mostly what happens when things go
wrong:
- **Queries:** created on the game side; `GetData` asks only the host, about
  once a frame (54,363 in run 24's 14 minutes), with a median round trip of
  0.01 ms. Nothing to do here unless milestone 6's frame times point at it.
- **Read-backs:** GTA IV made none in any run so far (run 3's capture, and
  every `GameDraws=0` run since, where a read-back would have turned the
  game's drawing back on).
- **Reset:** answered by the host and tested in game: the graphics menu's
  resolution changes in runs 20b, 21 and 23.
- **Fullscreen and alt-tab:** the host never goes exclusive. A fullscreen
  request becomes a borderless window over the monitor, so the host's device
  is never lost and an alt-tab needs no Reset. In FusionFix's borderless mode
  that's tested; the plain game's fullscreen request is built but untested.
- **The weak spots:** with no DXVK in the game (`GameDxvk=0`) there's no
  fallback. If `RenderHost.exe` can't start, the game says it can't start
  Direct3D. If the host dies mid-game (a crash, or a GPU hang like the
  LiveKernelEvent 141s this PC logs), `Present` says `D3DERR_DEVICELOST`
  forever: the screen freezes while the game keeps running. A hung host is
  noticed (10 s without reading, or a reply or pace timeout) but ends the
  same way.

Steps, roughly in order of what a public release needs:

- [x] **5a. The host can't start: the game runs on its own DXVK.** Today
      `decideGameDxvk` picks `GameDxvk=0` at the first export call, and the
      host starts later, at the first `Direct3DCreate9`. Start the host at
      that decision instead, and if it can't start (missing, refused, or
      the rings are from another build), load the game's DXVK and run as
      the normal game, with the reason logged. Bench: a `test-proxy.ps1`
      mode with a bad `HostPath`.

      **Done (2026-12-03), tested in game in run 25.** With
      `GameDxvk=0`, `decideGameDxvk` starts the host at the first export
      call and `host::start()` waits for its `Ready` (its DXVK loaded, its
      IDirect3D9 made), up to `HostStartSeconds` (default 15). The ring
      header now carries the proxy's stream version and op table hash, and
      the host refuses another build's before `Ready`. If the host isn't
      there, exits during its start, or isn't ready in time (then it's
      ended), its rings are let go, the proxy loads the game's own D3D9 and
      runs pass-through, and the log says why. Started this way, the host
      is ready ~0.13 s after it starts. Bench: `host-nodxvk-nohost`,
      `-hostfails` (a D3D9 that isn't there) and `-hosthangs`
      (`--hang-at-start`, a 2 s limit), each checking that proxytest runs
      on its own DXVK and no `RenderHost.exe` is left.
- [x] **5b. The host dies or hangs mid-game: a clear message and a clean
      exit.** Instead of a frozen screen: the game's window leaves its
      borderless fullscreen (so the message can be seen), a message box
      says the renderer stopped and why (the host's exit code, or "hung"),
      that progress since the last save is lost, and where the logs are;
      then the game exits. The host tells a GPU device loss apart from its
      own crash: when DXVK reports the device lost, it logs that and exits
      with its own code, so the message can say "the graphics driver
      reset". Bench: kill the host during a proxytest run. In game: end
      `RenderHost.exe` from Task Manager mid-session. Optional: a real
      driver reset with `dxcap -forcetdr` (Windows SDK graphics tools).

      **Done (run 26, 2026-12-04).** Run 26d: the game's window went as
      the message came, and the mouse clicked OK. In run 26's first sessions an ended, a hung and
      a crashed host each gave the right reason, exit code 91 and no host
      left, but the message box (in the game's process) showed the cursor
      and took no clicks; Space pressed OK. GTA IV reads the mouse through
      DirectInput and a hook, and its window thread, which would let go,
      is stuck waiting for the proxy. So the message now comes from
      `RenderHost.exe --message`, a process of its own: the proxy lets it
      take the foreground, waits until its window is up (at most 5 s) and
      ends the game, leaving the message on the desktop. If it can't
      start, the box is shown in the game as before. Bench:
      `host-nodxvk-message`. With
      `GameDxvk=0`, the host stopping is the end of the game: it exits,
      crashes, says its device was lost, or gets nothing done (reads
      nothing, answers nothing) for `HostHangSeconds` (default 10; 30
      before its first frame) while the game waits for it. With
      `GameDxvk=0` those waits (`Present` pacing, the host's answers, ring
      space) have no time limit of their own: they last as long as the
      host gets on with it. Then the proxy ends the host if it's still
      there, minimizes the game's window, shows the message (the reason
      from the host's exit code, that progress since the last save is
      lost, where the logs are) and ends the game with
      `TerminateProcess` (code 91): other game threads are stuck in D3D
      calls, so a normal exit's teardown could hang. The host logs a
      crash's exception and module offset, writes `RenderHost.dmp`, and
      exits with the exception's code. A `Present` of its own that says
      `D3DERR_DEVICELOST` (with `TestCooperativeLevel` agreeing),
      `DEVICEHUNG` or `DEVICEREMOVED` makes it exit at once with code 260:
      its device is windowed, so that's the GPU, not focus. Whether DXVK
      reports a real driver reset that way is untested; if it crashes or
      hangs instead, those are caught too. With the game's DXVK loaded
      nothing changes: the game carries on. Bench: `host-nodxvk-quits`,
      `-crashes`, `-devicelost`, `-stalls` (the host's `--fail-after
      <n> hang|crash|device-lost`), each checking the reason, exit code
      91, no host left and the host's log (and dump).
- [x] **5c. The host never outlives the game.** It already exits when the
      game does (it waits on the game's process). Make it certain: the
      proxy puts the host in a job object that kills it when the game's
      last handle closes, so a game crash or Task Manager kill can't leave
      a `RenderHost.exe` behind holding the GPU. In game: end `GTAIV.exe`
      from Task Manager and check the host is gone, and its log says why.

      **Done (run 27, 2026-12-04).** In game, `GTAIV.exe` ended from Task
      Manager: with the host working it stopped with its summary; with it
      hung it ended itself 10 s later, code 261, logged. Not a
      job object after all: one that kills the host when the game's last
      handle closes would kill it at every game exit, normal ones too,
      before it writes its summary. The host already stops when the game
      exits (its main loop checks the game's process); what was missing is
      a host that can't, stuck in a D3D call (a GPU hang) or its teardown.
      So a thread of the host's (`watchGame`) waits on the game's process
      and, if the host is still there `--exit-grace` seconds later (default
      10), logs where it was (`starting`, `replaying` and the frame,
      `finishing`) straight to the log file and ends the process with exit
      code 261. Bench: `host-nodxvk-gamekilled` (proxytest ended from
      outside: the host goes in 0.2 s with its summary) and
      `-gamekilled-stuck` (the host hung: it goes after its 2 s grace, code
      261, the reason logged). In game: end `GTAIV.exe` with the host
      working, and with it hung (`-HostHangSeconds 120` so the proxy
      doesn't end it first).
- [ ] **5d. Fullscreen, focus and Windows events, tested.** With
      `-NoGameDxvk`, and FusionFix set to fullscreen rather than borderless
      (as the plain game runs, and the Nvidia tester's package):
      - start in fullscreen; alt-tab out and back; minimize; Win+D;
      - a resolution below the monitor's (the host scales the back buffer
        to the window) and a different refresh rate (the host keeps to it);
      - the game on a second monitor;
      - lock and unlock (Win+L), the monitor going to sleep and waking;
        sleep and resume of the PC (optional).
      Each should carry on with no Reset the game didn't ask for. The
      exclusive-fullscreen hang seen in normal play (STATUS, open
      questions) can't happen here, since nothing goes exclusive; worth
      noting if a long fullscreen session confirms it.
- [ ] **5e. Read-backs and the calls GTA IV never makes.** The rest of
      `noReal`'s list, for other mods and tools that might make them:
      - **First, look for read-backs in game:** the phone camera (taking
        and saving a photo), and anything else that saves an image.
        `noReal` logs the first of each by name.
      - **A read-back path,** if anything needs one: `GetRenderTargetData`,
        `GetFrontBufferData` and read-only locks run on the host, and the
        data comes back on the reply ring (which already carries
        `GetData`'s results), in pieces if it's large. A real round trip,
        so only when asked.
      - **The cheap answers on the game side:** `GetType`, `GetLevelCount`,
        `GetLOD`, `GetPriority`, private data, `GetStreamSourceFreq`, and
        the states the shadow doesn't keep yet (transforms, lights,
        materials, clip planes, shader constants). Bench-tested through
        proxytest.
      - **A texture only a state block holds:** keep its wrapper until the
        block lets it go, so `GetTexture` after the block's `Apply` finds
        it.
      - **A create that fails on the host** (out of video memory, say):
        the game was told `D3D_OK` at the deferred create. Count these and
        say so in the session's end lines; real D3D9 would have failed the
        call, but the game can't be told after the fact.

- **Surviving a GPU crash (late goal, after milestone 6).** Out of process,
  a lost Vulkan device (`VK_ERROR_DEVICE_LOST`, which DXVK can't recover
  from) kills only RenderHost, not GTA IV. 5b makes that a clean exit; a
  real recovery means starting a new host and rebuilding every texture,
  buffer, shader and piece of state. The game won't send those again, so
  someone has to keep copies, and not in the game's address space, which
  is what milestone 4 freed. One way: the resource data goes into
  pagefile-backed sections that the game holds open by handle but never
  maps (no address space used), and only the host maps them; a new host
  maps the same sections and rebuilds. Then the proxy reports a device
  loss to the game once, so GTA IV runs its own lost-device path
  (`TestCooperativeLevel`, `Reset`, its default-pool resources made again).
  That path has never been tested through the proxy (proxytest only does a
  windowed Reset), so a bench test of it comes first. Big, but on this PC,
  where GPU hangs happen, it would turn a lost session into a pause.

### 6. Performance and compatibility
GTA IV is CPU-bound and makes many draw calls, so the per-call encode cost has
to be tiny: batching, and no system call per D3D9 call. Compare frame times
with the in-process path. Test with FusionFix and SISCO. SISCO sizes its
budget from free address space, so coordinate with its author once there are
results. Then the other big mods: the test list, grouped by how each reaches
the game, is in `docs/nexus-page.md` ("Compatibility testing"). Measure the
plain game too (Windows' Direct3D 9, not DXVK, in the game), the comparison
milestone 0 planned and never ran.

- **Beyond 60 fps (late addition).** 60 fps is the target: the engine has
  known oddities at higher frame rates. Players will still run at 120 fps or
  uncapped, so test there too. At twice the frame rate the per-call cost and
  every sync round trip count twice per second, so this is where the host's
  overhead shows first. The bar is that the host adds no new problems at
  those rates and stays close to in-process frame times. Engine quirks that
  also happen in-process are out of scope.

## Open question: distribution (decide around milestone 3)

The user wants to release this publicly, e.g. on Nexus Mods. How does it
install, and does it need FusionFix?

- **FusionFix is not a requirement.** The proxy exports the whole d3d9 set,
  so the same DLL works under two names:
  - with FusionFix: `vulkan.dll`, loaded by FusionFix's `d3d9.dll` switcher
    when its Vulkan option is on (how it runs today);
  - without FusionFix: `d3d9.dll` in the game folder, loaded by the game
    itself. No ASI loader is needed for the proxy (only AddrSpaceDiag, a dev
    tool, uses one).
  An install script or installer detects FusionFix and picks the name.
- **Install script (plan, 2026-12-02).** A plain `install.bat` next to the
  release files (it needs no PowerShell execution-policy changes and works
  for anyone who unzips into the game folder):
  - **Detect:** FusionFix's ASI in `plugins\` and its `d3d9.dll` mean
    FusionFix is installed. Show what was found and let the user override
    the choice ("install for FusionFix / without FusionFix / cancel").
  - **With FusionFix:** copy the proxy as `vulkan.dll`. FusionFix only loads
    it when its Vulkan option is on, so the script says so (or sets it, once
    we know exactly where FusionFix keeps that setting). A `vulkan.dll` that
    isn't ours (FusionFix's own DXVK) gets backed up, not overwritten.
  - **Without FusionFix:** copy the proxy as `d3d9.dll`. If a `d3d9.dll`
    that isn't ours is already there (ReShade, ENB, another wrapper), stop
    and explain rather than overwrite it.
  - **Always:** copy RenderHost.exe, the bundled DXVK (in its own subfolder,
    so its `d3d9.dll` can't clash), `dxvk.conf` and `D3D9Proxy.ini`. Write a
    small install record so `uninstall.bat` removes exactly what was added
    and restores the backups.
  - **Later:** if FusionFix is installed after us, its `d3d9.dll` replaces
    our proxy silently. The proxy can't detect that, so the readme says to
    rerun the installer after installing FusionFix. A FOMOD installer (for
    mod managers) can offer the same choice if there's demand.
  - **Testing:** only ever against a copy of the game folder (the real one
    is read-only for development).
- **Either way, the game process loads no DXVK.** The host renders with the
  DXVK we bundle. With FusionFix, its Vulkan option is only how we get
  loaded.
- **Fallback:** if the host can't start, the proxy should render in-process
  (FusionFix's DXVK, our x86 DXVK, or the system D3D9) instead of failing.
- **Main audience:** FusionFix users with heavy mods (texture and vehicle
  packs, high view distance). That's most modded PC players, and it's where
  the address-space wall is (SISCO's changelog; our worst case, about 300 MB
  largest free block, was on the user's modded setup).
- **No other mods: gain unproven.** A native-D3D9 game also keeps the
  driver's D3D9 code and D3D9's system-memory copies of textures in its
  4 GB, so moving rendering out frees space there too. But a vanilla game
  may never get near the limit, and every frame pays some overhead for
  talking to another process. As a side effect, a non-FusionFix install
  would also give DXVK's performance, which overlaps what FusionFix already
  offers.
  - **To measure:** one vanilla session (FusionFix off, ideally a separate
    copy of the game) with `AddrSpaceMon.exe` running. It works from outside
    the game, without the plugin. How much do the native renderer and driver
    take, and how close does the game get to the limit?
- **Leaning:** design for FusionFix users and treat a no-FusionFix install
  as a cheap extra, not something to design around. Revisit after the
  vanilla measurement.
- Also to settle before release: licences (DXVK is zlib: bundle its notice;
  MinHook is BSD-2, but only in AddrSpaceDiag), which game versions to
  support (the proxy works at the D3D9 level, so it shouldn't depend on the
  exe version, but 1.2.0.59 is the only one tested), and SISCO
  compatibility (1c).

## Reference material
- **apitrace:** D3D9 call tracing and replay (serialization of the whole API).
- **Wine's new WoW64 mode** (`PROTON_USE_WOW64=1`): the same goal, with
  32-bit code thunking to 64-bit libraries.
- **Mesa Venus / virtio-gpu:** remoting a graphics API across a boundary.
- **Chromium's GPU process:** cross-process rendering into a browser window.
- **DXVK** source: the x64 d3d9 build becomes the host's backend.

## Notes from this machine
- GTA IV Complete Edition **1.2.0.59**, Steam, `X:\SteamLibrary\...\GTAIV\`.
  LAA flag set.
- `dinput8.dll` is Ultimate ASI Loader 9.7.4.
- **FusionFix's renderer chain** (important for milestone 1): FusionFix ships
  its own `d3d9.dll` (v5.1.2, exports `FusionFixGraphicsApiSwitch`). It reads
  `d3d9.cfg` (`API=`) and loads either `vulkan.dll` (FusionFix's DXVK build)
  or the system `d3d9.dll` ("Failed to load both vulkan.dll and d3d9.dll!").
  The in-game choice is stored as `GraphicsAPI` in
  `plugins\GTAIV.EFLC.FusionFix.cfg` (0 = DirectX 9, 1 = Vulkan). The proxy
  will probably sit where `vulkan.dll` sits.
- On 2026-11-26 the switcher and FusionFix's `vulkan.dll` had been replaced
  with DXVK 3.1.1's **x64** `d3d9.dll`, which a 32-bit game can't load.
  FusionFix then reset `GraphicsAPI` to 0, and SISCO reported native D3D9.
  As of 2026-11-27 the originals are back: FusionFix's DXVK is byte-identical
  to the official DXVK 3.1.1 x32 `d3d9.dll`.
