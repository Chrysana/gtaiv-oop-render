<#
.SYNOPSIS
Saves one game session's logs out of the game folder, into captures\runs\<Name>\,
before the next launch overwrites them.

.EXAMPLE
.\tools\save-run.ps1 24a             # after a session: its logs to captures\runs\24a\
.\tools\save-run.ps1 24a -Previous   # the session before the last one (only what keeps a .prev copy)
python -I tools\compare-addrspace.py captures\runs\24a captures\runs\24b   # compare two saved sessions

.NOTES
Only reads the game folder. A session is the one AddrSpaceDiag.log describes
(its first line has the start time), so it needs AddrSpaceDiag in the game
(-Dev or -Normal -Diag in gta-mode.ps1). Files last written before that start
belong to an earlier session and are left out.
Saved, where there is one: AddrSpaceDiag.log and .csv, SISCO.log, D3D9Proxy.log
and .ini, GTAIV_d3d9.log (the game's DXVK), renderhost\RenderHost.log and
RenderHost_d3d9.log, plus mode.txt (gta-mode.ps1's view of the game folder
when saved).
-Previous saves the session before the last one from the .prev copies
(AddrSpaceDiag and D3D9Proxy keep one); the other logs only hold the last
session, so they're left out, and mode.txt isn't written.
Refuses while GTAIV.exe is running (its logs are still being written).
#>
param(
    [Parameter(Mandatory = $true)]
    [ValidatePattern('^[\w.-]+$')]
    [string]$Name,
    [switch]$Previous,
    [switch]$Force,     # replace a saved run of the same name
    [string]$GameDir    # default: $env:GTAIV_DIR, or found through Steam
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "gta-common.ps1")
$GameDir = Resolve-GtaIVDir $GameDir
$repo = Split-Path -Parent $PSScriptRoot
$dest = Join-Path $repo "captures\runs\$Name"

if (Get-Process GTAIV -ErrorAction SilentlyContinue) { throw "GTA IV is running. Save the run after it exits." }
if ((Test-Path $dest) -and -not $Force) { throw "$dest already exists (-Force replaces it)" }

$suffix = if ($Previous) { ".prev" } else { "" }
$diagLog = Join-Path $GameDir "plugins\AddrSpaceDiag$suffix.log"
if (-not (Test-Path $diagLog)) {
    throw "No $(Split-Path -Leaf $diagLog): was the session run with AddrSpaceDiag (-Dev, or -Normal -Diag)?"
}
$m = [regex]::Match((Get-Content $diagLog -TotalCount 1), '(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2})')
if (-not $m.Success) { throw "Can't read the session's start time from $diagLog" }
$start = [datetime]::ParseExact($m.Groups[1].Value, "yyyy-MM-dd HH:mm:ss", $null)

# source (in the game folder) -> saved name
$files = if ($Previous) {
    [ordered]@{
        "plugins\AddrSpaceDiag.prev.log" = "AddrSpaceDiag.log"
        "plugins\AddrSpaceDiag.prev.csv" = "AddrSpaceDiag.csv"
        "D3D9Proxy.prev.log"             = "D3D9Proxy.log"
    }
} else {
    [ordered]@{
        "plugins\AddrSpaceDiag.log"         = "AddrSpaceDiag.log"
        "plugins\AddrSpaceDiag.csv"         = "AddrSpaceDiag.csv"
        "plugins\SISCO.log"                 = "SISCO.log"
        "D3D9Proxy.log"                     = "D3D9Proxy.log"
        "D3D9Proxy.ini"                     = "D3D9Proxy.ini"
        "GTAIV_d3d9.log"                    = "GTAIV_d3d9.log"
        "renderhost\RenderHost.log"         = "RenderHost.log"
        "renderhost\RenderHost_d3d9.log"    = "RenderHost_d3d9.log"
    }
}

if (Test-Path $dest) { Remove-Item -Recurse -Force $dest }
New-Item -ItemType Directory -Force $dest | Out-Null
"session started $($start.ToString('yyyy-MM-dd HH:mm:ss')); saving to $dest"
foreach ($src in $files.Keys) {
    $path = Join-Path $GameDir $src
    if (-not (Test-Path $path)) { continue }
    $item = Get-Item $path
    # A small slack: the ini is written by gta-mode.ps1 just before the launch.
    $cutoff = if ($src -eq "D3D9Proxy.ini") { [datetime]::MinValue } else { $start.AddSeconds(-5) }
    if ($item.LastWriteTime -lt $cutoff) {
        "  left out: $src (last written $($item.LastWriteTime.ToString('HH:mm:ss')), an earlier session)"
        continue
    }
    Copy-Item $path (Join-Path $dest $files[$src])
    "  saved: $src"
}
if (-not $Previous) {
    & (Join-Path $PSScriptRoot "gta-mode.ps1") -GameDir $GameDir | Set-Content (Join-Path $dest "mode.txt") -Encoding utf8
    "  saved: mode.txt (the game folder's mode now)"
}

# A short summary, from AddrSpaceDiag's timeline.
$csv = Join-Path $dest "AddrSpaceDiag.csv"
if (Test-Path $csv) {
    $rows = @(Import-Csv $csv)
    if ($rows.Count) {
        $peak = ($rows | Measure-Object -Property { [double]$_.used_mb } -Maximum).Maximum
        $low = ($rows | Measure-Object -Property { [double]$_.largest_free_mb } -Minimum).Minimum
        ""
        "{0:N0} s: peak address space used {1:N0} MB, lowest largest free block {2:N0} MB" -f [double]$rows[-1].elapsed_s, $peak, $low
    }
}
$sisco = Join-Path $dest "SISCO.log"
if (Test-Path $sisco) {
    Select-String -Path $sisco -Pattern 'brake|ceiling|budget' | ForEach-Object { "SISCO: $($_.Line.Trim())" }
}
