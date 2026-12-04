<#
.SYNOPSIS
Switches GTA IV between normal play (FusionFix + SISCO only) and dev mode
(D3D9 proxy + AddrSpaceDiag from this repo's builds).

.EXAMPLE
.\tools\gta-mode.ps1 -Normal     # play without any of this project's files
.\tools\gta-mode.ps1 -Normal -Diag   # the same, plus AddrSpaceDiag: the baseline for measuring the address space
.\tools\gta-mode.ps1 -Dev        # put the proxy and the diagnostic back (latest builds)
.\tools\gta-mode.ps1 -Dev -Loopback   # same, with the proxy in loopback mode (milestone 2)
.\tools\gta-mode.ps1 -Dev -Loopback -Verify    # loopback, checking the shadow state and caches against DXVK
.\tools\gta-mode.ps1 -Dev -Loopback -Capture   # loopback, recording a capture (see -CaptureFrames)
.\tools\gta-mode.ps1 -Dev -Interop stub   # DXVK's interop query gets the proxy's own object, as out of process (1c)
.\tools\gta-mode.ps1 -Dev -Loopback -RenderHost   # milestone 3: RenderHost.exe mirrors the game live (-HostArgs "--show")
.\tools\gta-mode.ps1 -Dev -Loopback -RenderHost -Present   # step 3a: what you see is the render host's frame
.\tools\gta-mode.ps1 -Dev -Loopback -RenderHost -Present -NoGameDraws   # step 3b: only the host draws
.\tools\gta-mode.ps1 -Dev -Loopback -RenderHost -Present -NoGameDraws -NoGameDxvk   # 4c part 4b: no DXVK in the game
.\tools\gta-mode.ps1 -Dev -Loopback -NoStageLocks   # texture and static buffer locks go to the game's DXVK again
.\tools\gta-mode.ps1 -Dev -Loopback -StageWatch     # ... staged, and watched: reads before writes, touches after Unlock
.\tools\gta-mode.ps1 -Dev -Loopback -NoDeferCreates # creates are sync calls to the game's DXVK again
.\tools\gta-mode.ps1 -Dev -Dxvk build\third_party\dxvk\dxvk-3.2\x32\d3d9.dll   # the proxy over another DXVK
.\tools\gta-mode.ps1             # show the current state

.NOTES
Normal: vulkan.dll (proxy) is removed and dxvk_d3d9.dll (DXVK) is renamed
back to vulkan.dll; plugins\AddrSpaceDiag.asi becomes AddrSpaceDiag.asi.off
(the ASI loader only loads *.asi). Logs are left alone. -Normal -Diag keeps
the player's setup but installs the latest AddrSpaceDiag, as the baseline a
render-host session is measured against.
Dev: the reverse, copying the latest proxy and diagnostic from build\x86, and
setting Mode= in D3D9Proxy.ini (loopback with -Loopback, otherwise passthrough).
-Verify sets ShadowVerify=1, -Interop stub|refuse|pass sets Interop=, and
-Capture sets Capture=<CapturePath> and CaptureFrames=; without them those
lines are removed (the proxy then logs DXVK interop calls), so every -Dev run
states the whole setup. The capture goes to the repo's captures\ folder by
default, not the game folder.
-RenderHost copies RenderHost.exe and an x64 DXVK (-HostDxvk, default
dxvk-3.1.1\x64\d3d9.dll) into renderhost\ and sets Host=mirror (and
HostArgs=). -Present makes that Host=present: the host presents into the
game's window and the game's DXVK renders to a hidden one (-FramesAhead sets
HostFramesAhead=, default 2; -NoGameDraws sets GameDraws=0, so the game's
own DXVK stops drawing; -NoHostAnswers sets HostAnswers=0, so the game
takes its own DXVK's answers to Present, GetData, Reset and the queries
instead of the host's, step 4c part 3; -NoGameDxvk, with -NoGameDraws, sets
GameDxvk=0, so the game loads no DXVK at all and the host does everything,
step 4c part 4b). -HostReplies wait|off sets HostReplies=
(default check: the host's replies are checked as they come in).
-HostHangSeconds sets HostHangSeconds= (default 10: how long the host may get
nothing done while the game waits before it counts as hung, milestone 5b). The folder
stays after -Normal, where nothing loads it.
-NoStageLocks sets StageLocks=0: texture, surface and static buffer locks go
to the game's DXVK instead of being answered on the game side (milestone 4;
on by default in loopback mode). -StageWatch sets StageWatch=1, a
diagnostic: each staged lock's memory is unreachable until the game touches
it, and for a while after Unlock, so reads before writes and touches after
Unlock are logged with the code address. -NoDeferCreates sets
DeferCreates=0: textures, buffers, shaders and vertex declarations are
created by sync calls to the game's DXVK again, instead of on the game side
(step 4c; on by default in loopback mode).
-Dxvk <x86 d3d9.dll> copies that DXVK in as dxvk_custom_d3d9.dll and points
the proxy at it (Real= in D3D9Proxy.ini), leaving FusionFix's DXVK alone.
Without -Dxvk (and with -Normal) the custom copy and the Real= line go.
DLLs are told apart by their version info: DXVK says "DXVK", the proxy has none.
Refuses to run while GTAIV.exe is running.
#>
param(
    [switch]$Normal,
    [switch]$Diag,        # -Normal: with AddrSpaceDiag (the baseline for measuring the address space)
    [switch]$Dev,
    [switch]$Loopback,
    [switch]$Verify,
    [switch]$Capture,
    [ValidateSet("log", "stub", "refuse", "pass")]
    [string]$Interop = "log",
    [int]$CaptureFrames = 3600,
    [string]$CapturePath = (Join-Path (Split-Path -Parent $PSScriptRoot) "captures\gtaiv.d3d9cap"),
    [string]$Dxvk,
    [switch]$RenderHost,  # milestone 3: the live mirror through RenderHost.exe (needs -Loopback)
    [string]$HostArgs,    # extra RenderHost.exe options, e.g. "--show" or "--dump 600 menu.bmp"
    [switch]$Present,     # step 3a: the host presents into the game's window (needs -RenderHost)
    [ValidateRange(1, 8)]
    [int]$FramesAhead = 2,  # -Present: how far the game may run ahead of the host's Present
    [switch]$NoGameDraws,   # -Present: step 3b, the game's own DXVK stops drawing (GameDraws=0)
    [switch]$NoHostAnswers, # -Present: the game takes its own DXVK's answers, not the host's (HostAnswers=0)
    [switch]$NoGameDxvk,    # -NoGameDraws: the game loads no DXVK, the host does everything (GameDxvk=0)
    [switch]$NoStageLocks,  # loopback: texture and static buffer locks go to the game's DXVK (StageLocks=0)
    [switch]$StageWatch,    # loopback: staged locks watched for reads before writes (StageWatch=1)
    [switch]$NoDeferCreates,  # loopback: creates are sync calls again (DeferCreates=0)
    [ValidateSet("check", "wait", "off")]
    [string]$HostReplies = "check",  # the host's replies: checked as they come, waited for, or none
    [ValidateRange(0, 300)]
    [int]$HostHangSeconds = 0,  # HostHangSeconds= (0: the default, 10)
    [string]$HostDxvk = (Join-Path (Split-Path -Parent $PSScriptRoot) "dxvk-3.1.1\x64\d3d9.dll"),
    [string]$GameDir  # default: $env:GTAIV_DIR, or found through Steam
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "gta-common.ps1")
$GameDir = Resolve-GtaIVDir $GameDir
$repo = Split-Path -Parent $PSScriptRoot
$builtProxy = Join-Path $repo "build\x86\src\proxy\RelWithDebInfo\vulkan.dll"
$builtDiag = Join-Path $repo "build\x86\src\diag\RelWithDebInfo\AddrSpaceDiag.asi"
$builtHost = Join-Path $repo "build\x64\src\host\RelWithDebInfo\RenderHost.exe"
$hostDir = Join-Path $GameDir "renderhost"

$vulkan = Join-Path $GameDir "vulkan.dll"
$fusionDxvk = Join-Path $GameDir "dxvk_d3d9.dll"
$diagAsi = Join-Path $GameDir "plugins\AddrSpaceDiag.asi"
$diagOff = "$diagAsi.off"
$proxyIni = Join-Path $GameDir "D3D9Proxy.ini"
$customDxvk = Join-Path $GameDir "dxvk_custom_d3d9.dll"

# "x86" or "x64": a 32-bit game can only load an x86 DLL.
function Get-Machine([string]$path) {
    $b = [IO.File]::ReadAllBytes($path)
    $pe = [BitConverter]::ToInt32($b, 0x3C)
    switch ([BitConverter]::ToUInt16($b, $pe + 4)) { 0x14c { "x86" } 0x8664 { "x64" } default { "unknown" } }
}

# DXVK's own version string ("v3.2"); its file version info is always 10.0.17763.1.
function Get-DxvkVersion([string]$path) {
    $text = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($path))
    $m = [regex]::Match($text, "\x00(v\d+\.\d+(?:\.\d+)?)\x00")
    if ($m.Success) { $m.Groups[1].Value } else { "version unknown" }
}

# Sets [Proxy] <key>=<value> in D3D9Proxy.ini, keeping any other settings.
# A $null value removes the key.
function Set-ProxySetting([string]$key, $value) {
    $lines = if (Test-Path $proxyIni) { @(Get-Content $proxyIni) } else { @() }
    $pattern = "^\s*$([regex]::Escape($key))\s*="
    if ($null -eq $value) {
        $lines = @($lines | Where-Object { $_ -notmatch $pattern })
    } elseif ($lines -match $pattern) {
        $lines = $lines -replace "$pattern.*$", "$key=$value"
    } elseif ($lines -match '^\s*\[Proxy\]') {
        $out = @()
        foreach ($l in $lines) { $out += $l; if ($l -match '^\s*\[Proxy\]') { $out += "$key=$value" } }
        $lines = $out
    } else {
        $lines += "[Proxy]", "$key=$value"
    }
    Set-Content -Path $proxyIni -Value $lines -Encoding ascii
}

function Get-ProxySetting([string]$key) {
    if (-not (Test-Path $proxyIni)) { return $null }
    $m = Get-Content $proxyIni | Select-String -Pattern "^\s*$([regex]::Escape($key))\s*=\s*(.*)$" | Select-Object -First 1
    if ($m) { $m.Matches[0].Groups[1].Value.Trim() } else { $null }
}

function Get-ProxyMode {
    if ((Get-ProxySetting "Mode") -eq "loopback") { "loopback" } else { "passthrough" }
}

function Test-IsDxvk([string]$path) {
    (Test-Path $path) -and ((Get-Item $path).VersionInfo.ProductName -eq "DXVK")
}

function Show-State {
    $renderer = if (Test-IsDxvk $vulkan) { "DXVK (normal)" }
                elseif ((Test-Path $vulkan) -and (Test-IsDxvk $fusionDxvk)) { "D3D9 proxy (dev)" }
                elseif (Test-Path $vulkan) { "unknown vulkan.dll (neither DXVK nor proxy+DXVK)" }
                else { "no vulkan.dll" }
    $diagState = if (Test-Path $diagAsi) { "enabled" } elseif (Test-Path $diagOff) { "disabled (.asi.off)" } else { "not installed" }
    "renderer:      $renderer"
    if ($renderer -like "D3D9 proxy*") {
        "proxy mode:    $(Get-ProxyMode)"
        $v = Get-ProxySetting "ShadowVerify"
        if ($v -and $v -ne "0") { "verify:        on (ShadowVerify=$v)" }
        $c = Get-ProxySetting "Capture"
        if ($c) { "capture:       $c ($(Get-ProxySetting "CaptureFrames") frames)" }
        $h = Get-ProxySetting "Host"
        if ($h) {
            $r = Get-ProxySetting "HostReplies"
            $f = Get-ProxySetting "HostFramesAhead"
            $nd = if ((Get-ProxySetting "GameDxvk") -eq "0") { ", no DXVK in the game" }
                  elseif ((Get-ProxySetting "GameDraws") -eq "0") { ", the game's DXVK not drawing" } else { "" }
            $ahead = if ($h -eq "present") { ", frames ahead: $(if ($f) { $f } else { 2 })" } else { "" }
            $hang = Get-ProxySetting "HostHangSeconds"
            "render host:   $h $(Get-ProxySetting "HostArgs") (replies: $(if ($r) { $r } else { "check" })$ahead$nd$(if ($hang) { ", hung after $hang s" }))"
        }
        $i = Get-ProxySetting "Interop"
        if ($i) { "DXVK interop:  $i" }
        $real = Get-ProxySetting "Real"
        $realPath = Join-Path $GameDir $(if ($real) { $real } else { "dxvk_d3d9.dll" })
        if ((Get-ProxySetting "GameDxvk") -eq "0") { "DXVK used:     none in the game (GameDxvk=0)" }
        elseif (Test-Path $realPath) { "DXVK used:     $(Split-Path -Leaf $realPath) ($(Get-DxvkVersion $realPath))" }
    } elseif (Test-IsDxvk $vulkan) {
        "DXVK version:  $(Get-DxvkVersion $vulkan)"
    }
    "AddrSpaceDiag: $diagState"
}

# Installs the latest AddrSpaceDiag build (or re-enables the disabled copy).
function Enable-Diag {
    if (Test-Path $builtDiag) {
        Copy-Item $builtDiag $diagAsi -Force
        if (Test-Path $diagOff) { Remove-Item $diagOff }
        "AddrSpaceDiag: latest build installed"
    } elseif (Test-Path $diagOff) {
        Move-Item $diagOff $diagAsi -Force
        "AddrSpaceDiag: re-enabled (no build found, used the disabled copy)"
    } else {
        throw "No AddrSpaceDiag build at $builtDiag (build the x86 preset first)"
    }
}

if (-not (Test-Path (Join-Path $GameDir "GTAIV.exe"))) { throw "GTAIV.exe not found in $GameDir" }
if ($Normal -and $Dev) { throw "Pick one: -Normal or -Dev" }
if ($Loopback -and -not $Dev) { throw "-Loopback goes with -Dev" }
if ($Diag -and -not $Normal) { throw "-Diag goes with -Normal (-Dev always installs AddrSpaceDiag)" }
if (($Verify -or $Capture -or $RenderHost) -and -not $Loopback) { throw "-Verify, -Capture and -RenderHost go with -Dev -Loopback" }
if ($RenderHost -and $Capture) { throw "Pick one: -RenderHost or -Capture (both use the stream)" }
if ($HostArgs -and -not $RenderHost) { throw "-HostArgs goes with -RenderHost" }
if ($Present -and -not $RenderHost) { throw "-Present goes with -RenderHost" }
if ($PSBoundParameters.ContainsKey("FramesAhead") -and -not $Present) { throw "-FramesAhead goes with -Present" }
if ($NoGameDraws -and -not $Present) { throw "-NoGameDraws goes with -Present" }
if ($NoHostAnswers -and -not $Present) { throw "-NoHostAnswers goes with -Present" }
if ($NoGameDxvk -and (-not $NoGameDraws -or $NoHostAnswers -or $NoStageLocks -or $NoDeferCreates -or $Verify)) {
    throw "-NoGameDxvk goes with -NoGameDraws, and without -NoHostAnswers, -NoStageLocks, -NoDeferCreates and -Verify (the proxy needs them all)"
}
if ($NoStageLocks -and -not $Loopback) { throw "-NoStageLocks goes with -Loopback" }
if ($StageWatch -and ($NoStageLocks -or -not $Loopback)) { throw "-StageWatch goes with -Loopback, without -NoStageLocks" }
if ($NoDeferCreates -and -not $Loopback) { throw "-NoDeferCreates goes with -Loopback" }
if ($PSBoundParameters.ContainsKey("HostReplies") -and -not $RenderHost) { throw "-HostReplies goes with -RenderHost" }
if ($RenderHost) {
    if (-not (Test-Path $builtHost)) { throw "No RenderHost.exe at $builtHost; build the x64 preset first." }
    if (-not (Test-IsDxvk $HostDxvk)) { throw "$HostDxvk isn't a DXVK d3d9.dll" }
    if ((Get-Machine $HostDxvk) -ne "x64") { throw "$HostDxvk is $(Get-Machine $HostDxvk); the render host needs the x64 build" }
}
if ($Dxvk) {
    if (-not $Dev) { throw "-Dxvk goes with -Dev" }
    if (-not (Test-IsDxvk $Dxvk)) { throw "$Dxvk isn't a DXVK d3d9.dll (its version info doesn't say DXVK)" }
    if ((Get-Machine $Dxvk) -ne "x86") { throw "$Dxvk is $(Get-Machine $Dxvk); the game needs the x32 (x86) build" }
}
if (($Normal -or $Dev) -and (Get-Process GTAIV -ErrorAction SilentlyContinue)) {
    throw "GTA IV is running. Close it first."
}

if ($Normal) {
    if (Test-IsDxvk $vulkan) {
        "renderer already normal (vulkan.dll is DXVK)"
    } elseif (Test-IsDxvk $fusionDxvk) {
        if (Test-Path $vulkan) { Remove-Item $vulkan }        # the proxy (rebuildable from the repo)
        Rename-Item $fusionDxvk "vulkan.dll"
        "renderer: proxy removed, DXVK restored as vulkan.dll"
    } else {
        throw "Neither vulkan.dll nor dxvk_d3d9.dll is DXVK; not touching anything. Check $GameDir by hand."
    }
    if (Test-Path $customDxvk) { Remove-Item $customDxvk; "custom DXVK removed" }
    if (Test-Path $proxyIni) { Set-ProxySetting "Real" $null }
    if ($Diag) {
        Enable-Diag
    } elseif (Test-Path $diagAsi) {
        Move-Item $diagAsi $diagOff -Force
        "AddrSpaceDiag: disabled (renamed to .asi.off)"
    } else {
        "AddrSpaceDiag: already disabled"
    }
}
elseif ($Dev) {
    if (-not (Test-Path $builtProxy)) { throw "No proxy build at $builtProxy (build the x86 preset first)" }
    if (Test-IsDxvk $vulkan) {
        if (Test-Path $fusionDxvk) { throw "Both vulkan.dll and dxvk_d3d9.dll exist; not touching anything." }
        Rename-Item $vulkan "dxvk_d3d9.dll"
    } elseif (-not (Test-IsDxvk $fusionDxvk)) {
        throw "DXVK not found as vulkan.dll or dxvk_d3d9.dll; not touching anything."
    }
    Copy-Item $builtProxy $vulkan -Force
    "renderer: latest proxy installed as vulkan.dll, DXVK as dxvk_d3d9.dll"
    $mode = if ($Loopback) { "loopback" } else { "passthrough" }
    Set-ProxySetting "Mode" $mode
    "proxy mode: $mode (D3D9Proxy.ini)"
    Set-ProxySetting "ShadowVerify" $(if ($Verify) { "1" } else { $null })
    Set-ProxySetting "Interop" $(if ($Interop -ne "log") { $Interop } else { $null })
    "DXVK interop: $Interop (D3D9Proxy.ini)"
    Set-ProxySetting "StageLocks" $(if ($NoStageLocks) { "0" } else { $null })
    Set-ProxySetting "StageWatch" $(if ($StageWatch) { "1" } else { $null })
    Set-ProxySetting "DeferCreates" $(if ($NoDeferCreates) { "0" } else { $null })
    if ($Loopback) { "deferred creates: $(if ($NoDeferCreates) { 'off (DeferCreates=0)' } else { 'on' })" }
    if ($Loopback) { "lock staging: $(if ($NoStageLocks) { 'off (StageLocks=0)' } elseif ($StageWatch) { 'on, watched (StageWatch=1)' } else { 'on' })" }
    if ($RenderHost) {
        New-Item -ItemType Directory -Force $hostDir | Out-Null
        Copy-Item $builtHost (Join-Path $hostDir "RenderHost.exe") -Force
        Copy-Item $HostDxvk (Join-Path $hostDir "d3d9.dll") -Force
        Copy-Item (Join-Path $repo "src\host\dxvk.conf") (Join-Path $hostDir "dxvk.conf") -Force  # the game's DXVK profile
        $hostMode = if ($Present) { "present" } else { "mirror" }
        Set-ProxySetting "Host" $hostMode
        Set-ProxySetting "HostArgs" $(if ($HostArgs) { $HostArgs } else { $null })
        Set-ProxySetting "HostReplies" $(if ($HostReplies -ne "check") { $HostReplies } else { $null })
        Set-ProxySetting "HostFramesAhead" $(if ($Present -and $FramesAhead -ne 2) { $FramesAhead } else { $null })
        Set-ProxySetting "GameDraws" $(if ($NoGameDraws) { "0" } else { $null })
        Set-ProxySetting "HostAnswers" $(if ($NoHostAnswers) { "0" } else { $null })
        Set-ProxySetting "GameDxvk" $(if ($NoGameDxvk) { "0" } else { $null })
        Set-ProxySetting "HostHangSeconds" $(if ($HostHangSeconds) { $HostHangSeconds } else { $null })
        $drawing = if ($NoGameDxvk) { ", no DXVK in the game" } elseif ($NoGameDraws) { ", the game's DXVK not drawing" } else { "" }
        $ahead = if ($Present) { ", frames ahead: $FramesAhead$drawing, $(if ($NoHostAnswers) { "the game's own answers" } else { "the host's answers" })" } else { "" }
        "render host: $hostMode, renderhost\RenderHost.exe with DXVK $(Get-DxvkVersion $HostDxvk) x64$(if ($HostArgs) { " ($HostArgs)" }), replies: $HostReplies$ahead"
    } else {
        Set-ProxySetting "Host" $null
        Set-ProxySetting "HostArgs" $null
        Set-ProxySetting "HostReplies" $null
        Set-ProxySetting "HostFramesAhead" $null
        Set-ProxySetting "GameDraws" $null
        Set-ProxySetting "HostAnswers" $null
        Set-ProxySetting "GameDxvk" $null
        Set-ProxySetting "HostHangSeconds" $null
    }
    if ($Capture) {
        New-Item -ItemType Directory -Force (Split-Path -Parent $CapturePath) | Out-Null
        Set-ProxySetting "Capture" $CapturePath
        Set-ProxySetting "CaptureFrames" $CaptureFrames
        "capture: $CaptureFrames frames to $CapturePath"
    } else {
        Set-ProxySetting "Capture" $null
        Set-ProxySetting "CaptureFrames" $null
    }
    if ($Dxvk) {
        Copy-Item $Dxvk $customDxvk -Force
        Set-ProxySetting "Real" "dxvk_custom_d3d9.dll"
        "DXVK: $(Get-DxvkVersion $customDxvk) from $Dxvk, as dxvk_custom_d3d9.dll (FusionFix's stays as dxvk_d3d9.dll)"
    } else {
        Set-ProxySetting "Real" $null
        if (Test-Path $customDxvk) { Remove-Item $customDxvk }
    }
    if ((Test-Path $builtDiag) -or (Test-Path $diagOff)) { Enable-Diag }
}

""
Show-State
