<#
The GTA IV render test: run by RUN-TEST.bat (or UNINSTALL.bat with -Uninstall).
Windows PowerShell 5.1 or later. See README.txt next to the .bat files.

  1. Baseline: the game as it is, with AddrSpaceMon watching its memory.
  2. The render host: our d3d9.dll in the game folder (with renderhost\, and
     a DXVK only loaded if the host can't start), the game rendered by
     RenderHost.exe with no DXVK in the game; AddrSpaceMon again.
  3. The logs and a short system summary go into a .zip on the Desktop, and
     the game folder is put back as it was.

Anything in the game folder with the same name as ours is moved to
_render-test-backup\ first and put back at the end. If this window is closed
half-way, UNINSTALL.bat (or running RUN-TEST.bat again) puts it back.
#>
param(
    [switch]$Uninstall,
    [string]$GameDir
)

$ErrorActionPreference = "Stop"
$files = Split-Path -Parent $MyInvocation.MyCommand.Path
$gameFiles = Join-Path $files "game"
$monitor = Join-Path $files "AddrSpaceMon.exe"
# Ours in the game folder (renderhost is a folder), and the logs they write there.
$ours = @("d3d9.dll", "dxvk_d3d9.dll", "D3D9Proxy.ini", "renderhost")
$logs = @("D3D9Proxy.log", "D3D9Proxy.prev.log", "GTAIV_d3d9.log")

function Say([string]$text, [string]$color = "Gray") { Write-Host $text -ForegroundColor $color }
function Step([string]$text) { Write-Host ""; Write-Host "=== $text" -ForegroundColor Cyan }

function Find-Game {
    $steam = (Get-ItemProperty "HKCU:\Software\Valve\Steam" -Name SteamPath -ErrorAction SilentlyContinue).SteamPath
    if ($steam) {
        $libraries = @($steam)
        $vdf = Join-Path $steam "steamapps\libraryfolders.vdf"
        if (Test-Path $vdf) {
            foreach ($m in [regex]::Matches((Get-Content $vdf -Raw), '"path"\s+"([^"]+)"')) {
                $libraries += $m.Groups[1].Value -replace '\\\\', '\'
            }
        }
        foreach ($lib in ($libraries | Select-Object -Unique)) {
            $dir = Join-Path $lib "steamapps\common\Grand Theft Auto IV\GTAIV"
            if (Test-Path (Join-Path $dir "GTAIV.exe")) { return $dir }
        }
    }
    return $null
}

function Wait-GameClosed {
    if (Get-Process GTAIV -ErrorAction SilentlyContinue) {
        Say "GTA IV is running. Please quit it; this waits until it has closed." Yellow
        while (Get-Process GTAIV -ErrorAction SilentlyContinue) { Start-Sleep -Seconds 1 }
    }
    # The render host finishes a moment after the game; if it stopped mid-game, its message
    # ("GTA IV: the renderer stopped") stays open until OK. Its folder can't be removed until then.
    $deadline = (Get-Date).AddSeconds(15)
    while ((Get-Process RenderHost -ErrorAction SilentlyContinue) -and (Get-Date) -lt $deadline) { Start-Sleep -Seconds 1 }
    if (Get-Process RenderHost -ErrorAction SilentlyContinue) {
        Say "A 'GTA IV: the renderer stopped' message may still be open: click its OK. This waits until it's closed." Yellow
        while (Get-Process RenderHost -ErrorAction SilentlyContinue) { Start-Sleep -Seconds 1 }
    }
}

# Puts the game folder back: removes ours and the logs, restores what was moved aside.
function Restore-Game([string]$dir) {
    $backup = Join-Path $dir "_render-test-backup"
    if (-not (Test-Path (Join-Path $backup "installed.txt"))) { return $false }
    foreach ($n in $ours + $logs) {
        $p = Join-Path $dir $n
        if (Test-Path $p) { Remove-Item $p -Recurse -Force }
    }
    foreach ($item in Get-ChildItem $backup) {
        if ($item.Name -ne "installed.txt") { Move-Item $item.FullName (Join-Path $dir $item.Name) -Force }
    }
    Remove-Item $backup -Recurse -Force
    return $true
}

# Moves aside anything that has one of our names (a DXVK of their own, old logs), and marks the folder.
function Clear-Names([string]$dir) {
    $backup = Join-Path $dir "_render-test-backup"
    New-Item -ItemType Directory -Force $backup | Out-Null
    $moved = @()
    foreach ($n in $ours + $logs) {
        $p = Join-Path $dir $n
        if (Test-Path $p) {
            Move-Item $p (Join-Path $backup $n) -Force
            $moved += $n
        }
    }
    Set-Content (Join-Path $backup "installed.txt") "The GTA IV render test moved these aside: $($moved -join ', ')" -Encoding ascii
    return $moved
}

function Watch-Game([string]$name, [string]$results) {
    Say "Waiting for GTA IV to start (start it from Steam now). This window shows its memory every 2 seconds." Yellow
    Say "When you've finished playing, quit the game normally; this window carries on by itself." Yellow
    Say "If the game crashes or closes within seconds, just start it again: this waits for one that keeps running." Yellow
    & $monitor --once --interval 2 --csv (Join-Path $results "$name.csv") |
        Tee-Object -FilePath (Join-Path $results "$name-monitor.txt")
}

function Get-SystemSummary([string]$dir) {
    $os = Get-CimInstance Win32_OperatingSystem
    $cpu = Get-CimInstance Win32_Processor | Select-Object -First 1
    $lines = @(
        "Windows:  $($os.Caption) $($os.Version) (build $($os.BuildNumber))",
        "CPU:      $($cpu.Name.Trim()) ($($cpu.NumberOfCores) cores, $($cpu.NumberOfLogicalProcessors) threads)",
        "RAM:      $([math]::Round($os.TotalVisibleMemorySize / 1MB, 1)) GB"
    )
    foreach ($g in Get-CimInstance Win32_VideoController) {
        $mode = if ($g.CurrentHorizontalResolution) {
            ", $($g.CurrentHorizontalResolution)x$($g.CurrentVerticalResolution) at $($g.CurrentRefreshRate) Hz"
        } else { ", no monitor" }
        $lines += "GPU:      $($g.Name), driver $($g.DriverVersion) ($($g.DriverDate))$mode"
    }
    Add-Type -AssemblyName System.Windows.Forms
    foreach ($s in [System.Windows.Forms.Screen]::AllScreens) {
        $lines += "Monitor:  $($s.Bounds.Width)x$($s.Bounds.Height) at $($s.Bounds.X),$($s.Bounds.Y)$(if ($s.Primary) { ' (primary)' })"
    }
    $exe = Get-Item (Join-Path $dir "GTAIV.exe")
    $lines += "GTAIV.exe: version $($exe.VersionInfo.FileVersion), $($exe.Length) bytes"
    $lines += "Game folder files: " + ((Get-ChildItem $dir | ForEach-Object { $_.Name }) -join ", ")
    $plugins = Join-Path $dir "plugins"
    if (Test-Path $plugins) { $lines += "plugins\: " + ((Get-ChildItem $plugins | ForEach-Object { $_.Name }) -join ", ") }
    return $lines
}

# ---------------------------------------------------------------------------------------

Write-Host "GTA IV render test" -ForegroundColor White
Get-ChildItem $files -Recurse -File | Unblock-File -ErrorAction SilentlyContinue  # files from a downloaded .zip

if (-not $GameDir) { $GameDir = Find-Game }
while (-not $GameDir -or -not (Test-Path (Join-Path $GameDir "GTAIV.exe"))) {
    if ($GameDir) { Say "No GTAIV.exe in $GameDir" Red }
    $GameDir = (Read-Host "Paste the folder that has GTAIV.exe in it").Trim('" ')
}
Say "Game folder: $GameDir"
$probe = Join-Path $GameDir "_render-test-write-check.tmp"
try { Set-Content $probe "x" -Encoding ascii; Remove-Item $probe }
catch {
    Say "Can't write to the game folder ($($_.Exception.Message))." Red
    Say "Close this window, right-click RUN-TEST.bat and choose 'Run as administrator'." Red
    return
}
Wait-GameClosed

if (Restore-Game $GameDir) { Say "Put the game folder back the way it was (from an earlier, unfinished run)." Green }
if ($Uninstall) {
    Say "Nothing of the test is left in the game folder." Green
    return
}

$stamp = Get-Date -Format "yyyyMMdd-HHmm"
$results = Join-Path $env:TEMP "GTAIV-render-test-$stamp"
New-Item -ItemType Directory -Force $results | Out-Null
$started = Get-Date
try {
    Get-SystemSummary $GameDir | Set-Content (Join-Path $results "system.txt") -Encoding utf8
    $admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)
    "Test window: $(if ($admin) { 'as administrator' } else { 'not as administrator' })" | Add-Content (Join-Path $results "system.txt")
    $moved = Clear-Names $GameDir
    if ($moved) { "Moved aside for the test (put back at the end): $($moved -join ', ')" | Add-Content (Join-Path $results "system.txt") }
    $settings = Join-Path $env:LOCALAPPDATA "Rockstar Games\GTA IV\Settings\SETTINGS.CFG"
    if (Test-Path $settings) { Copy-Item $settings (Join-Path $results "SETTINGS.CFG") }

    Step "Step 1 of 2: the game as it is (about 5 minutes)"
    Say "Start GTA IV, load your game, and play normally for about 5 minutes: walk, drive, look around."
    Say "Then quit to the desktop."
    Read-Host "Press Enter when you're ready to start step 1" | Out-Null
    Watch-Game "1-baseline" $results

    Step "Step 2 of 2: the game drawn by the render host (about 5 minutes)"
    Copy-Item (Join-Path $gameFiles "*") $GameDir -Recurse -Force
    Say "Installed the test files. Now the same again, about 5 minutes:"
    Say " - Start GTA IV and load your game. The first minute or two may stutter (DXVK builds its shaders)."
    Say " - If a message says 'the renderer stopped', click OK: the game closes. That's a useful result too." Yellow
    Say " - Play normally (walk, drive), then quit to the desktop."
    Say " - If the screen stays black or frozen for over 30 seconds, close the game with Alt+F4 or Task Manager." Yellow
    Say "   That's a useful result too: this window carries on." Yellow
    Read-Host "Press Enter when you're ready to start step 2" | Out-Null
    Watch-Game "2-render-host" $results
    Wait-GameClosed

    foreach ($n in $logs) {
        $p = Join-Path $GameDir $n
        if (Test-Path $p) { Copy-Item $p $results }
    }
    foreach ($n in @("RenderHost.log", "RenderHost_d3d9.log", "RenderHost.dmp")) {
        $p = Join-Path $GameDir "renderhost\$n"
        if (Test-Path $p) { Copy-Item $p $results }
    }
    # Crashes or hangs Windows noticed since the test started.
    $events = Get-WinEvent -FilterHashtable @{ LogName = "Application"; StartTime = $started } -ErrorAction SilentlyContinue |
        Where-Object { $_.ProviderName -in @("Application Error", "Application Hang", "Windows Error Reporting") -and
                       $_.Message -match "GTAIV\.exe|RenderHost\.exe" }
    if ($events) {
        $events | ForEach-Object { "$($_.TimeCreated)  $($_.ProviderName)`r`n$($_.Message)`r`n" } |
            Set-Content (Join-Path $results "crash-events.txt") -Encoding utf8
    }

    Step "Last thing"
    $notes = Read-Host "Did anything look or feel different in step 2? (a sentence, or just press Enter)"
    if ($notes) { Set-Content (Join-Path $results "notes.txt") $notes -Encoding utf8 }
}
finally {
    Wait-GameClosed
    if (Restore-Game $GameDir) { Say "The game folder is back the way it was." Green }
}

$zip = Join-Path ([Environment]::GetFolderPath("Desktop")) "GTAIV-render-test-results-$stamp.zip"
Compress-Archive -Path (Join-Path $results "*") -DestinationPath $zip -Force
Step "Done"
Say "Results: $zip" Green
Say "Please send that file back. It has the test's logs, the memory readings, and a short summary of the PC"
Say "(Windows version, CPU, RAM, graphics card and driver, monitors, and the names of the files in the game folder)."
