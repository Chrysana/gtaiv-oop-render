<#
.SYNOPSIS
Builds the GTA IV render test package: a .zip for someone else to run on
their PC, with the base game (no FusionFix or SISCO needed).

.DESCRIPTION
The package (tools\test-package\README.txt is what the tester reads) has the
proxy as d3d9.dll (the game loads it itself), DXVK 3.1.1 x86 as dxvk_d3d9.dll
(only loaded if the render host can't start, milestone 5a), D3D9Proxy.ini
(loopback, Host=present, GameDraws=0, GameDxvk=0: no DXVK in the game), and
renderhost\ with RenderHost.exe, DXVK 3.1.1 x64 and dxvk.conf, plus
AddrSpaceMon.exe. Its RUN-TEST.bat runs a baseline session and a render host
session with AddrSpaceMon watching, then zips the logs onto the Desktop and
puts the game folder back.

Before zipping, the package's files are self-tested: proxytest runs on them
laid out as a game folder (d3d9.dll and the ini as they are, the host found at
its default path), asking for fullscreen at 60 Hz as the game without
FusionFix does. It must pass, with every IDirect3D9 answer the same and no
host errors. proxytest opens a window (for 2 s it covers the screen), so this
refuses to run while GTAIV.exe is running.

Output: build\package\GTAIV-render-test-<commit>.zip, and next to it
symbols-<commit>\ with the same binaries and their PDBs (kept here, for
reading crash dumps from the tester's run; not in the zip).

.EXAMPLE
.\tools\make-test-package.ps1
#>
param(
    [switch]$NoBuild,
    [string]$Dxvk = (Join-Path (Split-Path -Parent $PSScriptRoot) "dxvk-3.1.1")
)

$ErrorActionPreference = "Stop"
$repo = Split-Path -Parent $PSScriptRoot
$cmake = "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
if (Get-Process GTAIV -ErrorAction SilentlyContinue) { throw "GTA IV is running; the self-test opens a window. Close the game first." }

if (-not $NoBuild) {
    foreach ($preset in "x64", "x86") {
        $out = & $cmake --build --preset "$preset-release" 2>&1
        if ($LASTEXITCODE -ne 0) { $out | Select-String "error" | Select-Object -First 20; throw "$preset build failed" }
    }
}
$commit = (git -C $repo rev-parse --short HEAD).Trim()
$dirty = [bool](git -C $repo status --porcelain --untracked-files=no)
$tag = if ($dirty) { "$commit-modified" } else { $commit }

$x86 = Join-Path $repo "build\x86\src"
$x64 = Join-Path $repo "build\x64\src"
$built = @{
    Proxy   = Join-Path $x86 "proxy\RelWithDebInfo\vulkan.dll"
    Test    = Join-Path $x86 "proxy\RelWithDebInfo\proxytest.exe"
    Host    = Join-Path $x64 "host\RelWithDebInfo\RenderHost.exe"
    Monitor = Join-Path $x64 "monitor\RelWithDebInfo\AddrSpaceMon.exe"
    Dxvk32  = Join-Path $Dxvk "x32\d3d9.dll"
    Dxvk64  = Join-Path $Dxvk "x64\d3d9.dll"
}
foreach ($k in $built.Keys) { if (-not (Test-Path $built[$k])) { throw "Missing $($built[$k])" } }

$out = Join-Path $repo "build\package"
$pkg = Join-Path $out "GTAIV-render-test"
if (Test-Path $pkg) { Remove-Item $pkg -Recurse -Force }
$files = Join-Path $pkg "files"
$game = Join-Path $files "game"
New-Item -ItemType Directory -Force (Join-Path $game "renderhost") | Out-Null

# Text files with Windows line endings (cmd.exe wants them in .bat files; Notepad likes them).
function Copy-Text([string]$from, [string]$to) {
    $text = [IO.File]::ReadAllText($from) -replace "`r?`n", "`r`n"
    [IO.File]::WriteAllText($to, $text, (New-Object Text.UTF8Encoding($false)))
}
$src = Join-Path $repo "tools\test-package"
Copy-Text (Join-Path $src "RUN-TEST.bat") (Join-Path $pkg "RUN-TEST.bat")
Copy-Text (Join-Path $src "UNINSTALL.bat") (Join-Path $pkg "UNINSTALL.bat")
Copy-Text (Join-Path $src "README.txt") (Join-Path $pkg "README.txt")
Copy-Text (Join-Path $src "DXVK-LICENSE.txt") (Join-Path $pkg "DXVK-LICENSE.txt")
Copy-Text (Join-Path $repo "LICENSE") (Join-Path $pkg "LICENSE.txt")
Copy-Text (Join-Path $src "run-test.ps1") (Join-Path $files "run-test.ps1")
Copy-Text (Join-Path $src "D3D9Proxy.ini") (Join-Path $game "D3D9Proxy.ini")
Copy-Text (Join-Path $repo "src\host\dxvk.conf") (Join-Path $game "renderhost\dxvk.conf")
Copy-Item $built.Proxy (Join-Path $game "d3d9.dll")
Copy-Item $built.Dxvk32 (Join-Path $game "dxvk_d3d9.dll")
Copy-Item $built.Host (Join-Path $game "renderhost\RenderHost.exe")
Copy-Item $built.Dxvk64 (Join-Path $game "renderhost\d3d9.dll")
Copy-Item $built.Monitor (Join-Path $files "AddrSpaceMon.exe")
Set-Content (Join-Path $files "build.txt") "gtaiv-oop-render $tag, packaged $(Get-Date -Format 'yyyy-MM-dd HH:mm')" -Encoding ascii

# ---- self-test: the package's game files, as a game folder
$st = Join-Path $out "selftest"
if (Test-Path $st) { Remove-Item $st -Recurse -Force }
Copy-Item $game $st -Recurse
Copy-Item $built.Test $st
$saved = @{}
foreach ($v in "D3D9PROXY_MODE", "D3D9PROXY_HOST", "D3D9PROXY_HOST_PATH", "D3D9PROXY_HOST_ARGS", "D3D9PROXY_HOST_REPLIES",
               "D3D9PROXY_GAME_DRAWS", "D3D9PROXY_GAME_DXVK", "D3D9PROXY_HOST_ANSWERS", "D3D9PROXY_HOST_LOST_MESSAGE",
               "D3D9PROXY_HOST_HANG_SECONDS", "D3D9PROXY_HOST_START_SECONDS", "D3D9PROXY_TEST_NO_HOST",
               "D3D9PROXY_VERIFY", "D3D9PROXY_CAPTURE", "D3D9PROXY_INTEROP", "DXVK_CONFIG_FILE") {
    $saved[$v] = [Environment]::GetEnvironmentVariable($v)
    [Environment]::SetEnvironmentVariable($v, $null)
}
$failures = 0
Push-Location $st
try {
    # The game's DXVK has DXVK's GTAIV.exe profile built in; proxytest's needs dxvk.conf for the same answers.
    $env:DXVK_CONFIG_FILE = Join-Path $st "renderhost\dxvk.conf"
    $env:D3D9PROXY_TEST_FULLSCREEN = "60"
    $testOut = & (Join-Path $st "proxytest.exe") (Join-Path $st "d3d9.dll") 3 2>&1
    if ($LASTEXITCODE -ne 0) { "FAIL  proxytest: $LASTEXITCODE failure(s)"; $testOut | Select-String "^FAIL"; $failures++ }
    $hostProc = (Select-String -Path "D3D9Proxy.log" -Pattern "started RenderHost\.exe \(pid (\d+)\)").Matches | Select-Object -First 1
    if ($hostProc) { Wait-Process -Id ([int]$hostProc.Groups[1].Value) -Timeout 60 -ErrorAction SilentlyContinue }
    $log = Get-Content "D3D9Proxy.log"
    # Shared and retried: the host may hold its log for a moment after it exits.
    $hl = @()
    for ($try = 0; $try -lt 40; $try++) {
        try {
            $fs = [IO.File]::Open((Join-Path $st "renderhost\RenderHost.log"), 'Open', 'Read', 'ReadWrite')
            try { $hl = (New-Object IO.StreamReader($fs)).ReadToEnd() -split "`r?`n" } finally { $fs.Close() }
            if ($hl | Select-String "^errors: ") { break }
        } catch { }
        Start-Sleep -Milliseconds 250
    }
    $checks = @(
        @{ Ok = [bool]($log | Select-String "host: present configured"); What = "D3D9Proxy.ini: Host=present" },
        @{ Ok = [bool]($log | Select-String "GameDxvk=0: the game's DXVK isn't loaded"); What = "D3D9Proxy.ini: GameDxvk=0 taken up" },
        @{ Ok = [bool]($log | Select-String "real D3D9: none \(GameDxvk=0\)"); What = "no DXVK loaded in the game" },
        @{ Ok = [bool]($log | Select-String "present: no DXVK in the game: the render host makes the device"); What = "the device made by the host" },
        @{ Ok = [bool]($log | Select-String "present: the game asked for fullscreen .*borderless"); What = "fullscreen shown borderless" },
        @{ Ok = [bool]($log | Select-String "IDirect3D9 answers from the host: \d+ checked, 0 differ"); What = "IDirect3D9 answers the same" },
        @{ Ok = -not ($log | Select-String "mismatch:|loopback error"); What = "no mismatches in the proxy's log" },
        @{ Ok = [bool]($hl | Select-String "DXVK config: .*dxvk\.conf"); What = "the host found its dxvk.conf" },
        @{ Ok = [bool]($hl | Select-String "frame rate: kept to 60 Hz"); What = "the host keeps to 60 Hz" },
        @{ Ok = [bool]($hl | Select-String "^errors: 0 result mismatches, 0 stale handles, 0 binding mismatches, 0 deferred failures, 0 failed uploads, 0 malformed"); What = "the host had no errors" }
    )
    foreach ($c in $checks) {
        if ($c.Ok) { "ok    $($c.What)" } else { "FAIL  $($c.What)"; $failures++ }
    }
    $testOut | Select-String "rendered \d+ frames" | ForEach-Object { "      proxytest: $($_.Line)" }
} finally {
    Pop-Location
    Remove-Item Env:D3D9PROXY_TEST_FULLSCREEN -ErrorAction SilentlyContinue
    foreach ($v in $saved.Keys) { [Environment]::SetEnvironmentVariable($v, $saved[$v]) }
}
if ($failures) { throw "The package's self-test failed ($failures); not zipping. Logs: $st" }

# ---- the zip, and the symbols kept here
$zip = Join-Path $out "GTAIV-render-test-$tag.zip"
if (Test-Path $zip) { Remove-Item $zip }
Compress-Archive -Path $pkg -DestinationPath $zip
$sym = Join-Path $out "symbols-$tag"
New-Item -ItemType Directory -Force $sym | Out-Null
foreach ($f in $built.Proxy, $built.Host, $built.Monitor) {
    Copy-Item $f $sym
    $pdb = [IO.Path]::ChangeExtension($f, ".pdb")
    if (Test-Path $pdb) { Copy-Item $pdb $sym }
}
""
"package: $zip ($([math]::Round((Get-Item $zip).Length / 1MB, 1)) MB)"
"symbols: $sym"
if ($dirty) { "note: built from uncommitted changes ($commit-modified)" }
