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
  watch         loopback with StageWatch: staged locks' memory watched; proxytest
                reads one before writing it, which must be caught
  capture       loopback recording a capture, then replayed by the x64
                replayer (Windows' D3D9, and x64 DXVK if -Dxvk64 exists) and
                the x86 one (the game's DXVK)
  host          loopback with Host=mirror: the stream goes through the
                shared-memory ring to RenderHost.exe, which replays it live
                through x64 DXVK and replies to the sync calls; the proxy
                checks the replies as they come in (skipped without -Dxvk64)
  host-wait     the same, with every sync call waiting for its reply
  host-present  loopback with Host=present (step 3a): the render host
                presents into proxytest's window, and proxytest's own DXVK
                renders to a hidden window. proxytest checks that its window
                shows the frames
  host-present-fallback
                the same, but the host quits after 30 frames: proxytest's
                window must show its frames again (the proxy presents there
                itself once the host is gone)
  host-present-nodraw
                host-present with GameDraws=0 (step 3b): proxytest's own
                DXVK skips draws and clears, the host draws, and query
                GetData gets the host's answer. At the end a read-back
                (GetRenderTargetData) must turn drawing back on
  host-present-fullscreen
                host-present-nodraw, with proxytest asking for fullscreen
                at 30 Hz (as the game without FusionFix asks for
                fullscreen): its window must become borderless over its
                monitor (for 2 s it covers that screen), the host must keep
                to 30 frames/s, and the window gets its style back when the
                device goes
  host-nodxvk   Host=present with GameDraws=0 and GameDxvk=0 (step 4c part
                4b): proxytest's process loads no DXVK at all. The proxy and
                the render host answer everything; the only calls that may
                find no real object are DXVK's own failures (a level or swap
                chain that doesn't exist, a null size). proxytest leaves out
                the read-backs and the getters GTA IV never calls
  host-nodxvk-nohost, host-nodxvk-hostfails, host-nodxvk-hosthangs
                host-nodxvk's settings, but the render host can't start
                (milestone 5a): its exe is missing; it exits during its
                start (a D3D9 that isn't there); it never says it's ready
                (--hang-at-start, with a 2 s limit). Each time the proxy
                must load proxytest's DXVK after all and run pass-through,
                log why, and leave no RenderHost.exe behind
  host-nodxvk-quits, host-nodxvk-crashes, host-nodxvk-devicelost,
  host-nodxvk-stalls
                host-nodxvk, but the render host fails at its 30th frame
                (milestone 5b): it exits (--quit-after), crashes, says its
                GPU device was lost, or stops reading and replying (with a 2
                s HostHangSeconds). Each time the proxy must end proxytest
                with exit code 91 (no message box: HostLostMessage=0), log
                why, and leave no RenderHost.exe behind; a crash must leave
                RenderHost.dmp
  host-nodxvk-message
                host-nodxvk-quits with the message on: the proxy must start
                RenderHost.exe --message and end proxytest (91) without
                waiting for it; the message's window must still be up after,
                with the reason. The test closes it
  host-nodxvk-gamekilled, host-nodxvk-gamekilled-stuck
                host-nodxvk, with proxytest ended from outside (as Task
                Manager would) 3 s in (milestone 5c). The render host must
                go with it: a working one notices, logs "stopped: the game
                exited" and its summary, and exits at once; a stuck one
                (--fail-after 30 hang) ends itself after its --exit-grace
                (2 s here), logging where it was, with exit code 261

Fails if proxytest reports a failure, the log has any "mismatch:" or
"loopback error" line, a replay has errors, the render host has errors or
replayed fewer frames than proxytest rendered, or a reply didn't come back
or didn't match. In the host modes, IDirect3D9's queries must have the same
answers from the host (proxytest's DXVK gets the host's dxvk.conf for that,
as the game's DXVK has those settings built in). proxytest opens a window, so this refuses to run while
GTAIV.exe is running.

.EXAMPLE
.\tools\test-proxy.ps1
.\tools\test-proxy.ps1 -Modes loopback,capture -Seconds 5
#>
param(
    [string[]]$Modes = @("passthrough", "loopback", "verify", "watch", "capture", "host", "host-wait", "host-present",
                         "host-present-fallback", "host-present-nodraw", "host-present-fullscreen", "host-nodxvk",
                         "host-nodxvk-nohost", "host-nodxvk-hostfails", "host-nodxvk-hosthangs", "host-nodxvk-quits",
                         "host-nodxvk-crashes", "host-nodxvk-devicelost", "host-nodxvk-stalls",
                         "host-nodxvk-message", "host-nodxvk-gamekilled", "host-nodxvk-gamekilled-stuck"),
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
    $isNoHost = $mode -in "host-nodxvk-nohost", "host-nodxvk-hostfails", "host-nodxvk-hosthangs"  # the host can't start (5a)
    $isLost = $mode -in "host-nodxvk-quits", "host-nodxvk-crashes", "host-nodxvk-devicelost", "host-nodxvk-stalls", "host-nodxvk-message"  # it stops mid-game (5b)
    $isMessage = $mode -eq "host-nodxvk-message"
    $isKilled = $mode -in "host-nodxvk-gamekilled", "host-nodxvk-gamekilled-stuck"  # the game is ended from outside (5c)
    $isHost = $mode -like "host*" -and -not $isNoHost -and -not $isLost -and -not $isKilled
    $isPresent = $mode -like "host-present*"
    $isFallback = $mode -eq "host-present-fallback"
    $isFullscreen = $mode -eq "host-present-fullscreen"
    $isNoDraw = $mode -eq "host-present-nodraw" -or $isFullscreen
    $isNoDxvk = $mode -eq "host-nodxvk"
    if ($isNoDxvk) { $isPresent = $true }
    if (($isHost -or $isLost -or $isKilled) -and -not (Test-Path $Dxvk64)) { "(no x64 DXVK at ${Dxvk64}: skipping)"; continue }
    $env:D3D9PROXY_MODE = if ($mode -eq "passthrough") { "passthrough" } else { "loopback" }
    $env:D3D9PROXY_VERIFY = if ($mode -eq "verify") { "1" } else { "0" }
    $env:D3D9PROXY_CAPTURE = if ($mode -eq "capture") { $capture } else { $null }
    $env:D3D9PROXY_INTEROP = if ($mode -eq "verify") { "stub" } else { "log" }  # DXVK interop (1c): both kinds
    $env:D3D9PROXY_HOST = if ($isPresent) { "present" } elseif ($isHost) { "mirror" } else { $null }
    $env:D3D9PROXY_HOST_PATH = if ($isHost) { $hostExe } else { $null }
    $env:D3D9PROXY_HOST_ARGS = if ($isHost) { "--d3d9 `"$Dxvk64`" --log `"$hostLog`"$(if ($isFallback) { ' --quit-after 30' })" } else { $null }
    $env:D3D9PROXY_HOST_REPLIES = if ($mode -eq "host-wait") { "wait" } elseif ($isHost) { "check" } else { $null }
    $env:D3D9PROXY_GAME_DRAWS = if ($isNoDraw -or $isNoDxvk) { "0" } else { $null }
    $env:D3D9PROXY_GAME_DXVK = if ($isNoDxvk) { "0" } else { $null }
    $env:D3D9PROXY_STAGE_WATCH = if ($mode -eq "watch") { "1" } else { $null }
    $env:D3D9PROXY_TEST_FULLSCREEN = if ($isFullscreen) { "30" } else { $null }
    $env:D3D9PROXY_TEST_NO_HOST = $null
    $env:D3D9PROXY_HOST_START_SECONDS = $null
    $env:D3D9PROXY_HOST_HANG_SECONDS = $null
    $env:D3D9PROXY_HOST_LOST_MESSAGE = $null
    $hostDump = Join-Path $Bench "RenderHost.dmp"
    if ($isLost) {
        # host-nodxvk's settings; then the host fails at its 30th frame, and nobody is there to click a message.
        $env:D3D9PROXY_HOST = "present"
        $env:D3D9PROXY_HOST_REPLIES = "check"
        $env:D3D9PROXY_GAME_DRAWS = "0"
        $env:D3D9PROXY_GAME_DXVK = "0"
        $env:D3D9PROXY_HOST_PATH = $hostExe
        $fail = switch ($mode) {
            "host-nodxvk-quits" { "--quit-after 30" }
            "host-nodxvk-message" { "--quit-after 30" }
            "host-nodxvk-crashes" { "--fail-after 30 crash" }
            "host-nodxvk-devicelost" { "--fail-after 30 device-lost" }
            "host-nodxvk-stalls" { "--fail-after 30 hang" }
        }
        $env:D3D9PROXY_HOST_ARGS = "--d3d9 `"$Dxvk64`" --log `"$hostLog`" $fail"
        $env:D3D9PROXY_HOST_LOST_MESSAGE = if ($isMessage) { $null } else { "0" }
        if ($mode -eq "host-nodxvk-stalls") { $env:D3D9PROXY_HOST_HANG_SECONDS = "2" }
        Remove-Item $hostLog, $hostDump -ErrorAction SilentlyContinue
    }
    if ($isKilled) {
        # host-nodxvk's settings, the proxy's hang limit out of the way: the test ends proxytest itself.
        $env:D3D9PROXY_HOST = "present"
        $env:D3D9PROXY_HOST_REPLIES = "check"
        $env:D3D9PROXY_GAME_DRAWS = "0"
        $env:D3D9PROXY_GAME_DXVK = "0"
        $env:D3D9PROXY_HOST_PATH = $hostExe
        $env:D3D9PROXY_HOST_ARGS = "--d3d9 `"$Dxvk64`" --log `"$hostLog`" --exit-grace 2$(if ($mode -like '*-stuck') { ' --fail-after 30 hang' })"
        $env:D3D9PROXY_HOST_HANG_SECONDS = "60"
        $env:D3D9PROXY_HOST_LOST_MESSAGE = "0"
        Remove-Item $hostLog -ErrorAction SilentlyContinue
    }
    if ($isNoHost) {
        # host-nodxvk's settings; then what breaks the host's start.
        $env:D3D9PROXY_HOST = "present"
        $env:D3D9PROXY_HOST_REPLIES = "check"
        $env:D3D9PROXY_GAME_DRAWS = "0"
        $env:D3D9PROXY_GAME_DXVK = "0"
        $env:D3D9PROXY_TEST_NO_HOST = "1"
        $env:D3D9PROXY_HOST_PATH = if ($mode -eq "host-nodxvk-nohost") { Join-Path $Bench "missing\RenderHost.exe" } else { $hostExe }
        $env:D3D9PROXY_HOST_ARGS = switch ($mode) {
            "host-nodxvk-hostfails" { "--d3d9 `"$(Join-Path $Bench 'missing-d3d9.dll')`" --log `"$hostLog`"" }
            "host-nodxvk-hosthangs" { "--hang-at-start --log `"$hostLog`"" }
            default { $null }
        }
        if ($mode -eq "host-nodxvk-hosthangs") { $env:D3D9PROXY_HOST_START_SECONDS = "2" }
        Remove-Item $hostLog -ErrorAction SilentlyContinue
    }
    # With the host, proxytest's DXVK gets the host's dxvk.conf, as the game's DXVK has the same settings
    # built in (its GTAIV.exe profile): the IDirect3D9 answers must agree.
    $env:DXVK_CONFIG_FILE = if ($isHost -or $isLost -or $isKilled) { Join-Path (Split-Path -Parent $hostExe) "dxvk.conf" } else { $null }
    if ($isHost) { Remove-Item $hostLog -ErrorAction SilentlyContinue }
    if ($isKilled) {
        # Milestone 5c: proxytest (asked for 60 s) is ended 3 s in, as from Task Manager, and the render
        # host must go with it, with its log saying why.
        $outFile = Join-Path $Bench "proxytest-out.txt"
        $game = Start-Process (Join-Path $Bench "proxytest.exe") -ArgumentList "`"$(Join-Path $Bench 'vulkan.dll')`"", 60 `
            -NoNewWindow -PassThru -RedirectStandardOutput $outFile
        Start-Sleep -Seconds 3
        $hostProc = $null
        $hostInfo = Get-CimInstance Win32_Process -Filter "ParentProcessId=$($game.Id) and Name='RenderHost.exe'" | Select-Object -First 1
        if ($hostInfo) {
            $hostProc = Get-Process -Id $hostInfo.ProcessId -ErrorAction SilentlyContinue
            if ($hostProc) { $null = $hostProc.Handle }  # held, for its exit code
        }
        if ($game.HasExited) { "FAIL  proxytest ended by itself (code $($game.ExitCode)) before it was ended" ; $failures++ }
        Stop-Process -Id $game.Id -Force
        $killedAt = Get-Date
        $game.WaitForExit()
        if (-not $hostProc) { "FAIL  no RenderHost.exe running under proxytest"; $failures++ }
        else {
            $gone = $hostProc.WaitForExit(12000)
            $after = ((Get-Date) - $killedAt).TotalSeconds
            if (-not $gone) {
                "FAIL  RenderHost.exe (pid $($hostProc.Id)) still running 12 s after proxytest was ended"; $failures++
                Stop-Process -Id $hostProc.Id -Force
            } else {
                "  host: gone $([math]::Round($after, 1)) s after proxytest was ended, exit code $($hostProc.ExitCode)"
                if ($mode -like '*-stuck') {
                    if ($hostProc.ExitCode -ne 261) { "FAIL  the stuck host's exit code is $($hostProc.ExitCode), not 261"; $failures++ }
                    if ($after -lt 1.5) { "FAIL  the stuck host went before its 2 s grace"; $failures++ }
                } else {
                    if ($hostProc.ExitCode -ne 0) { "FAIL  the host's exit code is $($hostProc.ExitCode), not 0 (no replay errors)"; $failures++ }
                    if ($after -gt 1.9) { "FAIL  the working host took $([math]::Round($after, 1)) s to go (its watchdog's grace is 2 s)"; $failures++ }
                }
            }
        }
        $out = if (Test-Path $outFile) { Get-Content $outFile } else { @() }
        $LASTEXITCODE = 0
    } else {
    $out = & (Join-Path $Bench "proxytest.exe") (Join-Path $Bench "vulkan.dll") $Seconds 2>&1
    }
    if ($isLost) {
        # The proxy ends proxytest itself, with its own exit code (ring.h, kGameExitHostLost).
        if ($LASTEXITCODE -ne 0x5B) { "FAIL  proxytest's exit code is $LASTEXITCODE, not 91 (ended by the proxy)"; $failures++ }
    } else { $failures += [int]$LASTEXITCODE }
    $out | Select-String -CaseSensitive "^FAIL|failure\(s\)|rendered" | ForEach-Object { $_.Line }
    $log = Get-Content (Join-Path $Bench "D3D9Proxy.log")
    $log | Select-String "mismatch|loopback error|warning|note:|totals|capture: (can.t|stopped)|host: |host repl|host answer|stream to|present: |no-draw: |IDirect3D9 answers|device: |lock staging: (on|off|the|note|watch|keeping)|deferred create|GameDxvk|no DXVK|real D3D9|without a real object" |
        ForEach-Object { "  " + ($_.Line -replace '^[\d:.]+\s+', '') }
    if ($log | Select-String "mismatch:") { "FAIL  mismatches in the log"; $failures++ }
    if ($log | Select-String "loopback error") { "FAIL  loopback errors in the log (stale handles, malformed commands)"; $failures++ }
    if ($isNoHost) {
        # Milestone 5a: no host, so proxytest's own DXVK, pass-through, the reason logged, no host left behind.
        if (-not ($log | Select-String "GameDxvk=0: the render host didn't start")) { "FAIL  the proxy didn't say the host didn't start"; $failures++ }
        if ($log | Select-String "GameDxvk=0: the game's DXVK isn't loaded") { "FAIL  GameDxvk=0 was taken up without a host"; $failures++ }
        if (-not ($log | Select-String "real D3D9: .*dxvk_d3d9\.dll")) { "FAIL  the proxy didn't load proxytest's DXVK"; $failures++ }
        if (-not ($log | Select-String "mode: pass-through")) { "FAIL  the proxy didn't fall back to pass-through"; $failures++ }
        $why = switch ($mode) {
            "host-nodxvk-nohost" { "host: .*missing\\RenderHost\.exe isn't there \(error [23]\)" }
            "host-nodxvk-hostfails" { "host: started RenderHost\.exe \(pid \d+\), but it exited during its start \(code 255\)" }
            "host-nodxvk-hosthangs" { "host: started RenderHost\.exe \(pid \d+\), but it wasn't ready after 2 s \(ended it\); not streaming" }
        }
        if (-not ($log | Select-String $why)) { "FAIL  the log doesn't give the reason ($why)"; $failures++ }
        $hostPid = ($log | Select-String "started RenderHost\.exe \(pid (\d+)\)").Matches | Select-Object -First 1
        if ($hostPid -and (Get-Process -Id ([int]$hostPid.Groups[1].Value) -ErrorAction SilentlyContinue)) {
            "FAIL  RenderHost.exe (pid $($hostPid.Groups[1].Value)) is still running"; $failures++
        }
        $hostSays = @{ "host-nodxvk-hostfails" = "can't load Direct3DCreate9"; "host-nodxvk-hosthangs" = "--hang-at-start: not saying it's ready" }[$mode]
        if ($hostSays) {
            $hl = if (Test-Path $hostLog) { Get-Content $hostLog } else { @() }
            $hl | ForEach-Object { "  host: " + ($_ -replace '^[\d:.]+\s+', '') }
            if (-not ($hl | Select-String -SimpleMatch $hostSays)) { "FAIL  RenderHost.log doesn't say: $hostSays"; $failures++ }
        }
    }
    if ($isLost) {
        # Milestone 5b: the host stopped mid-game with no DXVK in proxytest: the reason logged, proxytest
        # ended, no host left behind, and the host's log says what it did.
        $why = switch ($mode) {
            "host-nodxvk-quits" { "it exited \(code 0\)" }
            "host-nodxvk-message" { "it exited \(code 0\)" }
            "host-nodxvk-crashes" { "it crashed \(exception 0xC0000005\)" }
            "host-nodxvk-devicelost" { "its graphics device was lost" }
            "host-nodxvk-stalls" { "it stopped responding \(nothing read or answered for 2 s\)" }
        }
        if (-not ($log | Select-String "GameDxvk=0: the game's DXVK isn't loaded")) { "FAIL  GameDxvk=0 wasn't taken up"; $failures++ }
        if (-not ($log | Select-String "host: the render host stopped mid-game: $why")) { "FAIL  the log doesn't give the reason ($why)"; $failures++ }
        if ($isMessage) {
            # The message comes from a process of its own, which outlives proxytest (run 26: in the game's
            # process its OK took no mouse clicks).
            $shown = ($log | Select-String "host: showing the message \(RenderHost\.exe --message, pid (\d+)\)").Matches | Select-Object -First 1
            if (-not $shown) { "FAIL  the proxy didn't show the message from RenderHost.exe --message (or it wasn't up in 5 s)"; $failures++ }
            else {
                $msgPid = [int]$shown.Groups[1].Value
                $msg = Get-Process -Id $msgPid -ErrorAction SilentlyContinue
                $cmdLine = (Get-CimInstance Win32_Process -Filter "ProcessId=$msgPid" -ErrorAction SilentlyContinue).CommandLine
                if (-not $msg) { "FAIL  the message's process (pid $msgPid) is gone: it didn't outlive proxytest"; $failures++ }
                elseif ($msg.MainWindowTitle -ne "GTA IV: the renderer stopped") { "FAIL  the message's window is '$($msg.MainWindowTitle)'"; $failures++ }
                else { "  message: '$($msg.MainWindowTitle)' up in pid $msgPid after proxytest ended" }
                if ($cmdLine -notlike "*has stopped: it exited (code 0).*RenderHost.log in*") { "FAIL  the message doesn't give the reason: $cmdLine"; $failures++ }
                if ($msg) { Stop-Process -Id $msgPid -Force; $msg.WaitForExit(5000) | Out-Null }
            }
        } elseif (-not ($log | Select-String "host: no message \(HostLostMessage=0\)")) { "FAIL  no sign the message was left out"; $failures++ }
        if (-not ($log | Select-String "host: the game exits \(code 91\)")) { "FAIL  the proxy didn't say it ends the game"; $failures++ }
        if ($mode -eq "host-nodxvk-stalls" -and -not ($log | Select-String "host: ended RenderHost\.exe \(it's gone\)")) {
            "FAIL  the proxy didn't end the hung host"; $failures++
        }
        $hostPid = ($log | Select-String "started RenderHost\.exe \(pid (\d+)\)").Matches | Select-Object -First 1
        if (-not $hostPid) { "FAIL  the host never started"; $failures++ }
        elseif (Get-Process -Id ([int]$hostPid.Groups[1].Value) -ErrorAction SilentlyContinue) {
            "FAIL  RenderHost.exe (pid $($hostPid.Groups[1].Value)) is still running"; $failures++
        }
        $hl = if (Test-Path $hostLog) { Get-Content $hostLog } else { @() }
        $hl | Select-String "stopped:|fail-after|crashed|device was lost|exiting" | ForEach-Object { "  host: " + ($_.Line -replace '^[\d:.]+\s+', '') }
        $hostSays = switch ($mode) {
            "host-nodxvk-quits" { "stopped: --quit-after" }
            "host-nodxvk-message" { "stopped: --quit-after" }
            "host-nodxvk-crashes" { "crashed: exception 0xC0000005 at RenderHost\.exe\+0x" }
            "host-nodxvk-devicelost" { "exiting \(code 260\) without releasing the device" }
            "host-nodxvk-stalls" { "--fail-after: hanging" }
        }
        if (-not ($hl | Select-String $hostSays)) { "FAIL  RenderHost.log doesn't say: $hostSays"; $failures++ }
        if ($mode -eq "host-nodxvk-crashes" -and -not ((Test-Path $hostDump) -and (Get-Item $hostDump).Length -gt 0)) {
            "FAIL  the host's crash left no RenderHost.dmp"; $failures++
        }
    }
    if ($isKilled) {
        $hl = if (Test-Path $hostLog) { Get-Content $hostLog } else { @() }
        $hl | Select-String "stopped:|fail-after|^replayed|^errors|the game exited" | ForEach-Object { "  host: " + ($_.Line -replace '^[\d:.]+\s+', '') }
        if ($mode -like '*-stuck') {
            if (-not ($hl | Select-String "the game exited 2 s ago and the host is still here \(replaying, frame 30\): stuck; ending it \(code 261\)")) {
                "FAIL  RenderHost.log doesn't say the stuck host ended itself"; $failures++
            }
        } else {
            if (-not ($hl | Select-String "stopped: the game exited;")) { "FAIL  RenderHost.log doesn't say the game exited"; $failures++ }
            if (-not ($hl | Select-String "^errors: 0 result mismatches")) { "FAIL  RenderHost.log has no summary (or errors)"; $failures++ }
            if ($hl | Select-String "is still here") { "FAIL  the working host's watchdog fired"; $failures++ }
        }
    }
    if ($mode -ne "passthrough" -and -not $isNoHost -and -not $isLost -and -not $isKilled) {
        # Texture and static buffer locks answered on the game side (milestone 4): proxytest leaves part of
        # a texture lock and of a buffer lock unwritten, which the proxy leaves out of the upload (its
        # read-backs check that the old contents stayed).
        $staged = ($log | Select-String "lock staging: .*; (\d+) texture and (\d+) static buffer locks in all").Matches
        if (-not ($staged | Where-Object { [double]$_.Groups[1].Value -gt 0 })) { "FAIL  no texture locks were staged"; $failures++ }
        if (-not ($staged | Where-Object { [double]$_.Groups[2].Value -gt 0 })) { "FAIL  no static buffer locks were staged"; $failures++ }
        if (-not ($log | Select-String "lock staging: the game left \d+ of \d+ locked bytes unwritten \(Texture.*sent the written parts only \(([2-9]|\d\d+) pieces\)")) {
            "FAIL  lock staging didn't notice (or leave out) the unwritten texels"; $failures++
        }
        if (-not ($log | Select-String "lock staging: the game left \d+ of \d+ locked bytes unwritten \(VertexBuffer.*sent the written parts only")) {
            "FAIL  lock staging didn't notice (or leave out) the unwritten buffer bytes"; $failures++
        }
        if (-not ($log | Select-String "lock staging: keeping copies of format 114 textures")) {
            "FAIL  lock staging kept no copy of proxytest's R32F table"; $failures++
        }
        # Creates answered on the game side (step 4c): textures, buffers, shaders, declarations, queries,
        # state blocks and surfaces (levels, the swap chain's back buffers, the auto depth stencil) all
        # deferred, and DXVK's descriptions the same as the ones the game was given.
        $made = @(($log | Select-String "deferred creates: .*\(textures (\d+), buffers (\d+), shaders (\d+), declarations (\d+), queries (\d+), state blocks (\d+), surfaces (\d+) this interval\), \d+ in all; \d+ bound to the game's DXVK \(\d+ released before that\), (\d+) descriptions differed").Matches)
        if (-not $made) { "FAIL  no deferred-create stats in the log"; $failures++ }
        else {
            $kinds = @('', 'texture', 'buffer', 'shader', 'declaration', 'query', 'state block', 'surface')
            foreach ($i in 1..7) {
                if (-not ($made | Where-Object { [int]$_.Groups[$i].Value -gt 0 })) { "FAIL  no deferred creates of kind $($kinds[$i])"; $failures++ }
            }
            if ($made | Where-Object { [int]$_.Groups[8].Value -gt 0 }) { "FAIL  a deferred create's description differed from DXVK's"; $failures++ }
        }
    }
    if ($mode -eq "watch") {
        if (-not ($log | Select-String "lock staging: watch on")) { "FAIL  the watch didn't start"; $failures++ }
        if (-not ($log | Select-String "lock staging: watch: the game read a staged lock before writing it \(VertexBuffer of 4096 bytes, bytes 3072-4096.*from proxytest\.exe\+0x")) {
            "FAIL  the watch didn't catch proxytest's read before write"; $failures++
        }
        if ($log | Select-String "watch: the game read a staged lock before writing it \(Texture") {
            "FAIL  the watch saw a texture read proxytest doesn't make"; $failures++
        }
    }

    if ($isPresent -and -not $isNoDxvk -and -not ($log | Select-String "present: the game's DXVK renders to a hidden window")) {
        "FAIL  the proxy didn't put its device on a hidden window"; $failures++
    }
    if ($isNoDxvk) {
        # No DXVK in the process: decided, no DXVK loaded, the host's device on the window, and the only
        # calls without a real object are the ones DXVK fails too (proxytest asks for them on purpose).
        if (-not ($log | Select-String "GameDxvk=0: the game's DXVK isn't loaded")) { "FAIL  GameDxvk=0 wasn't taken up"; $failures++ }
        if (-not ($log | Select-String "real D3D9: none \(GameDxvk=0\)")) { "FAIL  the proxy didn't leave DXVK out"; $failures++ }
        if (-not ($log | Select-String "present: no DXVK in the game: the render host makes the device")) { "FAIL  no device made by the host alone"; $failures++ }
        $expected = @("IDirect3DDevice9::GetSwapChain", "IDirect3DTexture9::GetLevelDesc", "IDirect3DVertexShader9::GetFunction")
        $noReal = ($log | Select-String "calls without a real object \(no DXVK\): (.*)").Matches | Select-Object -Last 1
        if ($noReal) {
            foreach ($entry in ($noReal.Groups[1].Value -split ", ")) {
                $name = $entry -replace ' \d+$', ''
                if ($expected -notcontains $name) { "FAIL  $name found no real object (no DXVK) and DXVK wouldn't have failed it"; $failures++ }
            }
        } else { "FAIL  no count of calls without a real object (proxytest makes some on purpose)"; $failures++ }
    }
    if ($isFallback -and -not ($log | Select-String "present: the render host is gone; the game presents to its own window again")) {
        "FAIL  the proxy didn't fall back to presenting itself"; $failures++
    }
    if ($isNoDraw) {
        if (-not ($log | Select-String "no-draw: the game's DXVK skips draws and clears")) { "FAIL  no-draw didn't start"; $failures++ }
        $skipped = ($log | Select-String "draws and clears skipped \(no-draw\): (\d+)/frame").Matches |
            Where-Object { [int]$_.Groups[1].Value -gt 0 }
        if (-not $skipped) { "FAIL  no-draw skipped no draws"; $failures++ }
        if (-not ($log | Select-String "the host's answers: ")) { "FAIL  no-draw: GetData never took the host's answer"; $failures++ }
        if (-not ($log | Select-String "no-draw: the game's DXVK draws again from here: the game reads a render target back")) {
            "FAIL  no-draw: the read-back didn't turn drawing back on"; $failures++
        }
    }
    if ($isHost) {
        # The replies: every one back, none different (timing and device-lost differences are fine).
        # With the fallback, the host quits early: the replies after that never come.
        $sum = ($log | Select-String "host replies: (\d+) of (\d+) received.*?; (\d+) mismatches, (\d+) data mismatches, (\d+) the host couldn't run").Matches
        if (-not $sum) {
            # Once the host is gone the proxy stops streaming and writes no summary: the interval lines above have it.
            if (-not $isFallback) { "FAIL  no reply summary in the log"; $failures++ }
        }
        else {
            $g = $sum[0].Groups
            if ($g[1].Value -ne $g[2].Value -and -not $isFallback) { "FAIL  $($g[1].Value) of $($g[2].Value) replies came back"; $failures++ }
            if ([int]$g[3].Value + [int]$g[4].Value + [int]$g[5].Value -gt 0) { "FAIL  replies differ from the game's answers"; $failures++ }
            if ([int]$g[2].Value -eq 0) { "FAIL  no replies were asked for"; $failures++ }
        }
        if (-not $isFallback -and ($log | Select-String "host replies: stopped checking")) { "FAIL  the proxy stopped checking replies"; $failures++ }
        # IDirect3D9's queries (step 4): the host answered every one the same, the failed CreateDevice too,
        # and the vendor depth formats were asked about.
        # (No DXVK: most are the only answer, with nothing to check against.)
        $d3d = ($log | Select-String "IDirect3D9 answers from the host: (\d+) checked, (\d+) differ(?:, (\d+) the only answer \(no DXVK in the game\))? \((.*)\)").Matches | Select-Object -Last 1
        if (-not $d3d) { "FAIL  no IDirect3D9 answers from the host"; $failures++ }
        else {
            $answered = [int]$d3d.Groups[1].Value + [int]("0" + $d3d.Groups[3].Value)
            if ($answered -lt 12) { "FAIL  only $answered IDirect3D9 answers"; $failures++ }
            if ($isNoDxvk -and -not $d3d.Groups[3].Value) { "FAIL  no DXVK, but no answer was the host's alone"; $failures++ }
            if ([int]$d3d.Groups[2].Value -gt 0) { "FAIL  $($d3d.Groups[2].Value) IDirect3D9 answers differ from the game's"; $failures++ }
            $list = $d3d.Groups[4].Value
            if ($list -notmatch "CreateDevice [2-9]") { "FAIL  the failed CreateDevice wasn't answered"; $failures++ }
            # The device's own queries (step 4b), each answered at least once.
            foreach ($q in "TestCooperativeLevel", "GetAvailableTextureMem", "GetDeviceCaps", "GetDisplayMode", "GetNumberOfSwapChains") {
                if ($list -notmatch "device $q [1-9]") { "FAIL  the host didn't answer the device's $q"; $failures++ }
            }
        }
        if ($isPresent -and -not $isNoDxvk -and -not ($log | Select-String "device: GetCreationParameters: the game gets its own focus window")) {
            "FAIL  GetCreationParameters: no sign the game got its own focus window back"; $failures++
        }
        if (-not ($log | Select-String "host answer: IDirect3D9_CheckDeviceFormat \(DF24")) { "FAIL  no DF24 answer logged"; $failures++ }
        # The host finishes the stream after proxytest exits: wait for that process, then read its log
        # (shared, retrying: something may still hold it for a moment after the host exits).
        $hostPid = ($log | Select-String "started RenderHost\.exe \(pid (\d+)\)").Matches | Select-Object -First 1
        if ($hostPid) { Wait-Process -Id ([int]$hostPid.Groups[1].Value) -Timeout 60 -ErrorAction SilentlyContinue }
        $hl = @()
        for ($try = 0; $try -lt 20 -and (Test-Path $hostLog); $try++) {
            try {
                $fs = [IO.File]::Open($hostLog, 'Open', 'Read', 'ReadWrite')
                try { $hl = (New-Object IO.StreamReader($fs)).ReadToEnd() -split "`r?`n" } finally { $fs.Close() }
                if ($hl | Select-String "^errors: ") { break }
            } catch { }
            Start-Sleep -Milliseconds 250
        }
        $hl | Select-String "stopped:|^replayed|^errors|frames/s" | ForEach-Object { "  host: " + ($_.Line -replace '^[\d:.]+\s+', '') }
        $rendered = [int](($out | Select-String "rendered (\d+) frames").Matches.Groups[1].Value)
        $replayed = ($hl | Select-String "^replayed \d+ records, (\d+) frames").Matches
        $errLine = ($hl | Select-String "^errors: (.*)").Matches
        if (-not $replayed -or -not $errLine) { "FAIL  render host: no summary in $hostLog"; $failures++ }
        else {
            $frames = [int]$replayed[0].Groups[1].Value
            $errs = (([regex]::Matches(($errLine[0].Groups[1].Value -replace ';.*', ''), '(\d+)') | ForEach-Object { [int]$_.Value }) | Measure-Object -Sum).Sum
            if ($errs -gt 0) { "FAIL  render host: $errs errors"; $failures++ }
            if ($isFallback) {
                if ($frames -ne 30) { "FAIL  render host replayed $frames frames, not the 30 of --quit-after"; $failures++ }
            } elseif ($frames -lt $rendered) { "FAIL  render host replayed $frames frames, proxytest rendered $rendered"; $failures++ }
        }
        # The host's DXVK got the game's profile from dxvk.conf (DXVK logs its effective configuration).
        $dxvkLog = Join-Path (Split-Path -Parent $hostExe) "RenderHost_d3d9.log"
        if (-not ($hl | Select-String "DXVK config: .*dxvk\.conf")) { "FAIL  render host: no dxvk.conf"; $failures++ }
        elseif (-not ((Test-Path $dxvkLog) -and (Select-String -Path $dxvkLog -Pattern "d3d9\.supportDFFormats = False" -Quiet))) {
            "FAIL  render host: its DXVK didn't apply dxvk.conf ($dxvkLog)"; $failures++
        }
        if ($isPresent -and -not ($hl | Select-String "CreateDevice: .*, on the game's window")) {
            "FAIL  render host: its device isn't on proxytest's window"; $failures++
        }
        if ($isFullscreen) {
            if (-not ($log | Select-String "present: the game asked for fullscreen .*borderless")) { "FAIL  fullscreen: the proxy didn't go borderless"; $failures++ }
            if (-not ($hl | Select-String "frame rate: kept to 30 Hz")) { "FAIL  fullscreen: the host didn't keep to 30 Hz"; $failures++ }
            $limit = 30 * $Seconds * 1.25 + 5
            if ($rendered -gt $limit -or $rendered -lt 30 * $Seconds * 0.5) { "FAIL  fullscreen: $rendered frames in $Seconds s, not about 30/s"; $failures++ }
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
    Remove-Item Env:D3D9PROXY_HOST, Env:D3D9PROXY_HOST_PATH, Env:D3D9PROXY_HOST_ARGS, Env:D3D9PROXY_HOST_REPLIES -ErrorAction SilentlyContinue
    Remove-Item Env:D3D9PROXY_GAME_DRAWS, Env:DXVK_CONFIG_FILE, Env:D3D9PROXY_TEST_FULLSCREEN -ErrorAction SilentlyContinue
    Remove-Item Env:D3D9PROXY_STAGE_WATCH, Env:D3D9PROXY_GAME_DXVK -ErrorAction SilentlyContinue
    Remove-Item Env:D3D9PROXY_TEST_NO_HOST, Env:D3D9PROXY_HOST_START_SECONDS -ErrorAction SilentlyContinue
    Remove-Item Env:D3D9PROXY_HOST_HANG_SECONDS, Env:D3D9PROXY_HOST_LOST_MESSAGE -ErrorAction SilentlyContinue
}
""
if ($failures) { "$failures failure(s)"; exit 1 } else { "all passed"; exit 0 }  # not proxytest's last exit code
