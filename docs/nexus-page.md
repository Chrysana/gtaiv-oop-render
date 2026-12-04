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
IV's renderer in a separate 64-bit process, giving the game about 1.7 GB of
its 4 GB back."

1. **Banner**, and the fact strip: Game (any version in principle;
   tested on the Complete Edition 1.2.0.59), Install (a few files),
   Requires (64-bit Windows 10/11, a Vulkan GPU; DXVK x64 included).
2. **What it does.** GTA IV is a 32-bit game: 4 GB of address space, at
   most, for everything. The graphics driver and DXVK live inside those
   4 GB, about 1.7 GB of it in a long session. This mod moves them into a
   separate 64-bit process that draws every frame, so the game gets that
   space back. It looks and plays the same.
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
5. **How it was tested.** The same save and route, AddrSpaceDiag's
   snapshots every 10 s, how many runs. Frame times (milestone 6).
6. **What you give up.** Kept honest and near the top half:
   - the Steam overlay (and with it Steam's screenshot key) doesn't show
     in game; Steam's fps counter still does;
   - anything that hooks Direct3D inside the game (overlays, ReShade,
     ENB-style injectors) has nothing to hook; some can hook
     `RenderHost.exe` instead (to test: RTSS, ReShade);
   - one more process, using part of one CPU core;
   - frame-time cost (milestone 6's number).
7. **Compatibility.** FusionFix: yes. SISCO: yes, and it gains the most
   (its brake stops firing). Each other popular mod tested or listed as
   unknown. Two to look at closely: upscaler mods that hook the renderer
   inside the game (a DLSS/FSR mod that requires FusionFix turns up in
   searches), and RTX Remix (gta4-rtx), which replaces the renderer
   itself, so the two can't run together. Linux, Proton and Steam Deck:
   unknown until tested.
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
- **SISCO's author:** SISCO's page says GTA IV's own renderer isn't
  supported and DXVK is required. With this mod, SISCO's DXVK check is
  answered by the proxy's stub. Show the author run 24 (their brake never
  fires) before the page claims SISCO compatibility. ROADMAP milestone 6
  already plans to coordinate with them.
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
- **Contacting authors:** SISCO's author, yes (with run 24's results).
  FusionFix's team, no.

## The name: Headroom (decided 2026-12-03)

**Headroom**, with the subtitle "GTA IV's renderer in its own 64-bit
process". It says what the player gets rather than how; it's one word, easy
to search, and not taken on Nexus (checked 2026-12-03); and it sits well
beside SISCO ("SISCO uses the headroom"). The runner-up was **Offload**.
Avoid "64" up front (IV64, GTA IV x64): players would read it as a 64-bit
port of the game. The repo keeps its name, `gtaiv-oop-render`, for now.
