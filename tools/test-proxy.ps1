<#
.SYNOPSIS
Builds both presets and tests the D3D9 proxy outside the game: proxytest in
every mode, then a capture replayed by both replayers.

.DESCRIPTION
Runs in a bench folder (default build\bench) that holds a copy of the game's
x86 DXVK as dxvk_d3d9.dll; it's copied from the game folder the first time
(only read from there). Modes:

  passthrough   every call forwarded unchanged
  loopback      through the command buffer, shadow state, caches, refcounts
  verify        loopback with ShadowVerify: every answer checked against DXVK
  capture       loopback recording a capture, then replayed by the x64
                replayer (Windows' D3D9, and x64 DXVK if -Dxvk64 exists) and
                the x86 one (the game's DXVK)
  host          loopback with Host=mirror: the stream goes through the
                shared-memory ring to RenderHost.exe, which replays it live
                through x64 DXVK (skipped without -Dxvk64)

Fails if proxytest reports a failure, the log has any "mismatch:" or
"loopback error" line, a replay has errors, or the render host has errors
or replayed fewer frames than proxytest rendered. proxytest opens a window, so this refuses to run while
GTAIV.exe is running.

.EXAMPLE
.\tools\test-proxy.ps1
.\tools\test-proxy.ps1 -Modes loopback,capture -Seconds 5
#>
param(
    [string[]]$Modes = @("passthrough", "loopback", "verify", "capture", "host"),
    [int]$Seconds = 2,
    [string]$Bench = (Join-Path (Split-Path -Parent $PSScriptRoot) "build\bench"),
    [string]$GameDir,  # where to copy DXVK from (default: $env:GTAIV_DIR, or found through Steam)
    # x64 DXVK for a 64-bit replay through DXVK, the render host's setup (skipped if missing)
    [string]$Dxvk64 = (Join-Path (Split-Path -Parent $PSScriptRoot) "dxvk-3.1.1\x64\d3d9.dll"),
    [switch]$NoBuild
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "gta-common.ps1")
$repo = Split-Path -Parent $PSScriptRoot
$cmake = "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"

if (Get-Process GTAIV -ErrorAction SilentlyContinue) { throw "GTA IV is running; proxytest opens a window. Close the game first." }

if (-not $NoBuild) {
    foreach ($preset in "x64", "x86") {
        $out = & $cmake --build --preset "$preset-release" 2>&1
        if ($LASTEXITCODE -ne 0) {
            $out | Select-String "error" | Select-Object -First 20 | ForEach-Object { $_.Line -replace '\[.*vcxproj\]', '' }
            throw "$preset build failed"
        }
        $out | Select-String "warning" | ForEach-Object { $_.Line -replace '\[.*vcxproj\]', '' }
    }
}

# The bench: proxy, proxytest, DXVK, and an ini with a short report interval.
New-Item -ItemType Directory -Force $Bench | Out-Null
$dxvk = Join-Path $Bench "dxvk_d3d9.dll"
if (-not (Test-Path $dxvk)) {
    $GameDir = Resolve-GtaIVDir $GameDir  # only needed the first time
    $source = @("vulkan.dll", "dxvk_d3d9.dll") | ForEach-Object { Join-Path $GameDir $_ } |
        Where-Object { (Test-Path $_) -and (Get-Item $_).VersionInfo.ProductName -eq "DXVK" } | Select-Object -First 1
    if (-not $source) { throw "No DXVK found in $GameDir to copy into the bench; put an x86 DXVK d3d9 there as dxvk_d3d9.dll." }
    Copy-Item $source $dxvk
    "bench: copied DXVK from $source"
}
$x86 = Join-Path $repo "build\x86\src"
$x64 = Join-Path $repo "build\x64\src"
Copy-Item "$x86\proxy\RelWithDebInfo\vulkan.dll", "$x86\proxy\RelWithDebInfo\proxytest.exe" $Bench -Force
Set-Content (Join-Path $Bench "D3D9Proxy.ini") "[Proxy]`r`nReportSeconds=1" -Encoding ascii

$failures = 0
$capture = Join-Path $Bench "proxytest.d3d9cap"
Push-Location $Bench  # DXVK writes its logs to the current folder
try {
$hostExe = Join-Path $x64 "host\RelWithDebInfo\RenderHost.exe"
$hostLog = Join-Path $Bench "RenderHost.log"
foreach ($mode in $Modes) {
    "=== $mode"
    if ($mode -eq "host" -and -not (Test-Path $Dxvk64)) { "(no x64 DXVK at ${Dxvk64}: skipping)"; continue }
    $env:D3D9PROXY_MODE = if ($mode -eq "passthrough") { "passthrough" } else { "loopback" }
    $env:D3D9PROXY_VERIFY = if ($mode -eq "verify") { "1" } else { "0" }
    $env:D3D9PROXY_CAPTURE = if ($mode -eq "capture") { $capture } else { $null }
    $env:D3D9PROXY_INTEROP = if ($mode -eq "verify") { "stub" } else { "log" }  # DXVK interop (1c): both kinds
    $env:D3D9PROXY_HOST = if ($mode -eq "host") { "mirror" } else { $null }
    $env:D3D9PROXY_HOST_PATH = if ($mode -eq "host") { $hostExe } else { $null }
    $env:D3D9PROXY_HOST_ARGS = if ($mode -eq "host") { "--d3d9 `"$Dxvk64`" --log `"$hostLog`"" } else { $null }
    if ($mode -eq "host") { Remove-Item $hostLog -ErrorAction SilentlyContinue }
    $out = & (Join-Path $Bench "proxytest.exe") (Join-Path $Bench "vulkan.dll") $Seconds 2>&1
    $failures += [int]$LASTEXITCODE
    $out | Select-String -CaseSensitive "^FAIL|failure\(s\)|rendered" | ForEach-Object { $_.Line }
    $log = Get-Content (Join-Path $Bench "D3D9Proxy.log")
    $log | Select-String "mismatch|loopback error|warning|note:|totals|capture: (can't|stopped)|host: |stream to" |
        ForEach-Object { "  " + ($_.Line -replace '^[\d:.]+\s+', '') }
    if ($log | Select-String "mismatch:") { "FAIL  mismatches in the log"; $failures++ }
    if ($log | Select-String "loopback error") { "FAIL  loopback errors in the log (stale handles, malformed commands)"; $failures++ }

    if ($mode -eq "host") {
        # The host finishes the stream after proxytest exits.
        Get-Process RenderHost -ErrorAction SilentlyContinue | Wait-Process -Timeout 60 -ErrorAction SilentlyContinue
        $hl = if (Test-Path $hostLog) { Get-Content $hostLog } else { @() }
        $hl | Select-String "stopped:|^replayed|^errors|frames/s" | ForEach-Object { "  host: " + ($_.Line -replace '^[\d:.]+\s+', '') }
        $rendered = [int](($out | Select-String "rendered (\d+) frames").Matches.Groups[1].Value)
        $replayed = ($hl | Select-String "^replayed \d+ records, (\d+) frames").Matches
        $errLine = ($hl | Select-String "^errors: (.*)").Matches
        if (-not $replayed -or -not $errLine) { "FAIL  render host: no summary in $hostLog"; $failures++ }
        else {
            $frames = [int]$replayed[0].Groups[1].Value
            $errs = (([regex]::Matches(($errLine[0].Groups[1].Value -replace ';.*', ''), '(\d+)') | ForEach-Object { [int]$_.Value }) | Measure-Object -Sum).Sum
            if ($errs -gt 0) { "FAIL  render host: $errs errors"; $failures++ }
            if ($frames -lt $rendered) { "FAIL  render host replayed $frames frames, proxytest rendered $rendered"; $failures++ }
        }
    }

    if ($mode -eq "capture") {
        $replays = @(@{ Name = "x64 replay (Windows D3D9)"; Exe = "$x64\replay\RelWithDebInfo\replay.exe"; Args = @() },
                     @{ Name = "x86 replay (DXVK x86)"; Exe = "$x86\replay\RelWithDebInfo\replay.exe"; Args = @("--d3d9", $dxvk) })
        if (Test-Path $Dxvk64) {
            $replays += @{ Name = "x64 replay (DXVK x64)"; Exe = "$x64\replay\RelWithDebInfo\replay.exe"; Args = @("--d3d9", $Dxvk64) }
        } else {
            "(no x64 DXVK at ${Dxvk64}: skipping that replay)"
        }
        foreach ($r in $replays) {
            $out = & $r.Exe $capture --hidden @($r.Args) 2>&1
            $code = $LASTEXITCODE
            "$($r.Name): " + (($out | Select-String "^replayed|^errors") -join "; ")
            if ($code -ne 0) { "FAIL  $($r.Name): $code errors"; $out | Select-Object -First 20; $failures++ }
        }
    }
}
} finally {
    Pop-Location
    Remove-Item Env:D3D9PROXY_MODE, Env:D3D9PROXY_VERIFY -ErrorAction SilentlyContinue
    Remove-Item Env:D3D9PROXY_CAPTURE, Env:D3D9PROXY_INTEROP -ErrorAction SilentlyContinue
    Remove-Item Env:D3D9PROXY_HOST, Env:D3D9PROXY_HOST_PATH, Env:D3D9PROXY_HOST_ARGS -ErrorAction SilentlyContinue
}
""
if ($failures) { "$failures failure(s)"; exit 1 } else { "all passed" }
