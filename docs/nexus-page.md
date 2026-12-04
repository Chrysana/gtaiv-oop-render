# The Nexus page: plan

A working plan for the eventual Nexus Mods page (started 2026-12-03). Not the
page itself: what it should say, what it needs before it can say it, and the
decisions still open.

## What the two example pages do

**SISCO** ([mod 1453](https://www.nexusmods.com/gta4/mods/1453)): the whole
description is **one tall designed image** (dark theme, yellow section
heads). Its order:
1. Name and a one-line promise ("Solves streaming issues and keeps traffic
   and ped variety").
2. A three-fact strip: **Game** (1.0.8.0 & Complete Edition), **Install**
   (three files), **Requires** (DXVK 3.x, included).
3. **What it does**, in two short paragraphs, then two benefit cards.
4. **What the problem looks like**: a screenshot of missing buildings.
5. **What you actually get**: measured numbers as bars (car variety 7 → 22,
   pop-in 122k → 62k frames per km), with the machine named and "your
   numbers will differ, the direction is the point".
6. **How it was tested**: the method in plain words (a doubled texture pack,
   the same route, 79 runs).
7. **What it changes**: a table of the game's limits against SISCO's.
8. **While you play**: the address-space brake, explained for players.
9. **Installing**: four numbered steps, then where its log is.
10. **Reporting a bug**: which log files to send.

Changelog in Nexus's changelog section, in plain language. Strict
permissions: no re-uploads, modifications or forks without asking.

**FusionFix** ([mod 716](https://www.nexusmods.com/gta4/mods/716)): ordinary
formatted text (BBCode). Two notes at the top (which game version it's for;
report issues on GitHub), feature lists, then installation in two ways (zip
or installer). GitHub is the real home; the Nexus page points there. 42
images, 5 videos and 8 articles carry the visuals instead of the description.

**What to take from each:**
- SISCO's **structure** suits this mod almost exactly: a measured,
  one-number claim, the method behind it, and plain instructions. Run 24
  already has the numbers it needs.
- FusionFix's **format**: text, not one image. An image can't be searched,
  read by a screen reader, translated or copied from (file names,
  paths), and every change means re-rendering it. Use images where they
  help (a banner, the chart, a diagram) and text for the rest.
- Both say exactly **which logs to send** with a bug report. Do the same.

## Outline

**Name:** Headroom. **About this mod** (Nexus's one-line summary): "Runs GTA
IV's renderer in a separate 64-bit process, giving the game up to about
1.7 GB of its 4 GB back." (1.7 GB is the DXVK figure; see #4 for the plain
game's.)

**The two setups the page has to speak to.** GTA IV is a native Direct3D 9
game; DXVK is only there when a mod puts it there:
- **Plain game:** Windows' Direct3D 9 runtime and the graphics driver's
  Direct3D 9 part run inside the game. Headroom moves both out, and goes
  in as `d3d9.dll`.
- **Modded with DXVK** (FusionFix, or a standalone DXVK mod): DXVK and the
  driver's Vulkan part run inside the game. Headroom moves both out. With
  FusionFix it goes in as `vulkan.dll`; with a standalone DXVK mod, in
  place of that mod's `d3d9.dll`.
In both cases the frames are drawn by DXVK x64 in `RenderHost.exe`. For
a plain-game player that's a change of renderer as well (see #6).

1. **Banner**, and the fact strip: Game (any version in principle;
   tested on the Complete Edition 1.2.0.59), Install (a few files),
   Requires (64-bit Windows 10/11, a Vulkan GPU; DXVK x64 included).
2. **What it does.** GTA IV is a 32-bit game: 4 GB of address space, at
   most, for everything. Whatever draws the game lives inside those 4 GB
   too: on a plain install, Windows' Direct3D 9 and the graphics driver;
   with FusionFix or another DXVK mod, DXVK and the driver. In a long
   session with DXVK that's about 1.7 GB. This mod moves the renderer and
   the driver into a separate 64-bit process that draws every frame, so
   the game gets that space back either way. It looks and plays the same.
3. **What the problem looks like.** Running out of address space: SISCO's
   brake cutting the streaming budget (the world thins out), out-of-memory
   crashes with big mod setups.
4. **What you actually get.** The chart: address space used over a
   14-minute drive, the normal game against this mod, with the 4 GB line.
   Then run 24's figures:
   - peak used: 3,638 → 1,943 MB;
   - largest free block: 331 → 1,890 MB at its lowest;
   - SISCO's budget: cut from 4000 to 2133 MB → never cut.
   The machine named (RX 9070 XT, FusionFix + SISCO), plus the Nvidia
   tester's numbers once they're in, and "the driver's share differs by
   GPU and driver".
   **The plain game's figure is still to measure.** Run 24 compared
   FusionFix's DXVK with Headroom. The page also needs the plain game:
   Windows' Direct3D 9 and the driver's Direct3D 9 part, against Headroom
   (milestone 0 listed this comparison and never ran it). Two sources:
   a session on this PC with FusionFix's renderer set to Direct3D 9 (SISCO
   off: it doesn't support Direct3D 9), and the Nvidia tester's package,
   whose baseline session is the plain Steam game. Then say both numbers,
   or the smaller one if they differ a lot.
5. **How it was tested.** The same save and route, AddrSpaceDiag's
   snapshots every 10 s, how many runs. Frame times (milestone 6).
6. **What you give up.** Kept honest and near the top half:
   - **on a plain install, the renderer changes:** frames come from DXVK
     (Vulkan) instead of Windows' Direct3D 9. That needs a Vulkan GPU,
     and DXVK's usual behaviour comes with it (shaders compiled the first
     time they're seen; its GTA IV settings are included). Most GTA IV
     players already use DXVK for its performance, but it's a change;
   - the Steam overlay (and with it Steam's screenshot key) doesn't show
     in game; Steam's fps counter still does;
   - anything that hooks Direct3D inside the game (overlays, ReShade,
     ENB-style injectors) has nothing to hook; some can hook
     `RenderHost.exe` instead (to test: RTSS, ReShade);
   - one more process, using part of one CPU core;
   - frame-time cost (milestone 6's number).
7. **Compatibility.** A table from the test list below: each mod tested,
   with "works", "works, with a note", "doesn't work (why)" or "not
   tested". FusionFix: yes. SISCO: yes, and it gains the most (its brake
   stops firing). Linux, Proton and Steam Deck: unknown until tested.
   **Game versions:** the proxy doesn't touch the game's code, only its
   Direct3D 9 calls, so any version should work; say that it has only
   been tested on the Complete Edition. Without FusionFix the proxy goes
   in as `d3d9.dll` rather than `vulkan.dll` (the test package already
   does this for the plain Steam game).
8. **Installing,** numbered, SISCO-style. **Uninstalling,** just as clearly,
   since a file of FusionFix's is replaced.
9. **If something goes wrong:** what the player sees (5a falls back to the
   normal renderer; 5b's message when the render host stops), and which
   files to send: `D3D9Proxy.log`, `RenderHost.log`, and any crash dump.
10. **How it works,** for the curious: a short diagram (game → command
    stream in shared memory → RenderHost.exe → DXVK x64 → GPU) and a link
    to GitHub's ROADMAP for the long version.
11. **Credits and licence.** DXVK (zlib licence), FusionFix and SISCO
    for what they made possible, source on GitHub under MIT with the
    Commons Clause (THIRD_PARTY_NOTICES.md lists the rest).
12. **How it was made.** Said plainly: planned and tested by a person
    (the author), coded with AI (Claude). Every claim on the page comes
    from in-game test runs, and the logs and method are on GitHub.

## Compatibility testing: the big mods

Picked from Nexus's most-endorsed GTA IV mods (checked 2026-12-03), grouped
by how each reaches the game, since that decides whether Headroom can work
with it. Each gets a session with Headroom (`-NoGameDxvk`) and, where it
matters, AddrSpaceDiag.

**1. Renderer and graphics mods (the real risk).** They hook Direct3D 9
inside the game, or are the renderer themselves. With Headroom there's no
device in the game for them to hook.
- **FusionFix** (mod 716): tested since milestone 1. Its shaders and
  effects come through the game's own calls, so they work.
- **DLSS-IV** (by ChunkLeChuck, SISCO's author): native DLSS, FSR and XeSS,
  frame generation and HDR; needs FusionFix. It must reach the GPU's own
  images, most likely through DXVK's interop, as SISCO does, and the
  proxy's interop stub has no real Vulkan objects to give it. Expect it
  not to work in the game process. Worth raising with the author
  together with SISCO: it could only work running inside the host.
- **Standalone DXVK mods:** "GTA4 DXVK" (DIRECREEP, one of the three most
  endorsed) and "DXVK GPLAsync" (ValentynL). Both are a `d3d9.dll` in the
  game folder: the same file Headroom takes on an install without
  FusionFix. Headroom brings its own DXVK, so it replaces them; test that,
  and whether the host should read the player's `dxvk.conf`.
- **ReShade presets** ("Photorealistic Visuals", "Cinematic IVisuals"):
  ReShade is a `d3d9.dll` (or `dxgi.dll`) in the game folder and hooks the
  device there. To test: ReShade x64 loaded in `RenderHost.exe` instead,
  in front of its DXVK. If that works, ReShade presets keep working, and
  the page can say how to set it up.
- **ENB** ("iCEnhancer 3.0 Natural", "Excellent ENB"): ENB's GTA IV
  `d3d9.dll` is 32-bit only and made for the game's own process. Expect it
  not to work; test to be sure, and say so plainly.
- **RTX Remix** (gta4-rtx; "Rivers of Blood" ships an RTX Remix version):
  Remix is the renderer itself, so it can't run with Headroom. Say so.

**2. Script and gameplay mods (should just work).** ASI or script mods
that use the game's own functions and don't touch Direct3D: "Liberty's
Legacy Trainer" (the most endorsed), "Simple Native Trainer", "Liberty City
Customs", "Realistic Handling and Physics". A trainer's menu is drawn by
the game, so it should show. A short session each: load, open the menu or
use the feature, drive.

**3. Texture and model packs (where Headroom should shine).** No hooks,
just bigger assets, which fill the address space faster: "Warcaco Graphics
Mod" (874 MB of textures), "Higher Resolution Vehicle Pack" and "Higher
Resolution Miscellaneous Pack" (Ash735). A run-24-style comparison with one
of them installed is the page's best evidence: the normal game against
Headroom with a heavy pack, as SISCO's page measured with its doubled
texture pack.

**4. Data mods (low risk).** Timecycles ("DayL's Natural Timecycle"), sound
("GTA 4 Sound Overhaul"), saves: nothing for Headroom to touch. One check
that a timecycle's look is unchanged is enough.

**Optional file:** AddrSpaceMon, the live monitor, so players can watch
their own address space with and without the mod. It's the most convincing
thing the page can offer: the claim checked on the player's own PC.

## Media to make

- The chart (from `captures\runs\24a` and `24b`'s `AddrSpaceDiag.csv`):
  used address space and the largest free block over time, both sessions,
  the 4 GB ceiling marked. The page's main picture.
- A banner.
- The diagram for "How it works".
- Maybe a short video: AddrSpaceMon beside the game, both ways.
- Screenshots show nothing new (the frames are identical), which is
  itself worth one line, with run 3's frame comparison as proof.

## Before the page can go up

- **Milestone 5a–5c:** the fallback when the host can't start, a clean
  exit when it dies, no host left behind. A public release can't freeze
  on a player's screen.
- **Milestone 6:** frame times against the normal game, 120 fps and
  uncapped, compatibility checks, and the install story (which file goes
  where, with and without FusionFix).
- **The Nvidia tester's results,** so the page doesn't rest on one AMD PC.
- **The plain game's figure** (#4): Windows' Direct3D 9 against Headroom.
- **The compatibility tests** above, and the heavy-texture-pack
  comparison.
- **SISCO's author:** SISCO's page says GTA IV's own renderer isn't
  supported and DXVK is required. With this mod, SISCO's DXVK check is
  answered by the proxy's stub. Show the author run 24 (their brake never
  fires) before the page claims SISCO compatibility. ROADMAP milestone 6
  already plans to coordinate with them. They also wrote DLSS-IV, which
  likely can't work with Headroom as things stand (see the compatibility
  tests): one conversation covers both.
- **FusionFix:** no contact expected (decided 2026-12-03). The proxy
  installs as `vulkan.dll`, the file FusionFix's renderer switcher loads,
  replacing their DXVK, as SISCO did. So the installer and the page have to
  cope on their own: a FusionFix update that puts its `vulkan.dll` back
  turns the mod off (the game then runs normally), and the page should say
  how to tell and what to do.

## Decided (2026-12-03)

- **Text, not one image,** for the description.
- **Game versions:** should work with every version (it only intercepts
  Direct3D 9); the page says it has only been tested on the Complete
  Edition.
- **Permissions:** anyone may take it, change it and improve it, as long
  as the author is credited and it isn't sold (the licence: MIT with the
  Commons Clause). The Nexus permission fields say the same: re-uploads,
  modifications and forks allowed with credit, no paid use.
- **Bug reports:** both open, GitHub issues and Nexus's bugs tab; expect
  most on Nexus if the mod gets traction.
- **AI disclosure:** yes, plainly: human planning and testing, AI coded.
  Also set Nexus's AI permission field to match, and check Nexus's
  current rules for anything else they ask of AI-made mods.
- **Contacting authors:** SISCO's author (also DLSS-IV's), yes, once
  Headroom is ready to release, with run 24's results. FusionFix's team,
  no.

## The name: Headroom (decided 2026-12-03)

**Headroom**, with the subtitle "GTA IV's renderer in its own 64-bit
process". It says what the player gets rather than how; it's one word, easy
to search, and not taken on Nexus (checked 2026-12-03); and it sits well
beside SISCO ("SISCO uses the headroom"). The runner-up was **Offload**.
Avoid "64" up front (IV64, GTA IV x64): players would read it as a 64-bit
port of the game. The repo keeps its name, `gtaiv-oop-render`, for now.
