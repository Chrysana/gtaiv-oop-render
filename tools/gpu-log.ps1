<#
.SYNOPSIS
Logs GPU and CPU use per process (GTAIV.exe and RenderHost.exe) during a game
run, then prints a summary. Opens no window: safe to run while playing.

.DESCRIPTION
Waits for GTAIV.exe to start (up to -WaitMinutes), then every -Interval
seconds samples, for GTAIV.exe, RenderHost.exe and the whole system:
  - GPU: Windows' "GPU Engine" counters, summed per engine type. The "gpu"
    column is what Task Manager shows for a process: its busiest engine
    type. "3d" and "copy" are those engine types on their own.
  - CPU: the process's processor time over the interval, as a share of the
    whole machine (all logical processors).
It stops when GTAIV.exe exits and writes a CSV (default: captures\gpu-<time>.csv
in the repo, gitignored) plus a summary: median, 95th percentile and max of
each column, over the samples where the game was running.

Steam's in-game counter shows the same totals for the whole system; this
splits them between the game and the render host. Reading the counters
takes about 1.5 s on the dev PC, so samples come at least that far apart.
The system columns include every other program using the GPU.

.EXAMPLE
.\tools\gpu-log.ps1                     # start it, then start the game
.\tools\gpu-log.ps1 -Interval 1 -Out run13.csv
#>
param(
    [double]$Interval = 2,
    [string]$Out,
    [int]$WaitMinutes = 15,
    [string]$Game = "GTAIV"  # the game's process name (another program's, for testing)
)

$ErrorActionPreference = "Stop"
$repo = Split-Path -Parent $PSScriptRoot
if (-not $Out) {
    New-Item -ItemType Directory -Force (Join-Path $repo "captures") | Out-Null
    $Out = Join-Path $repo ("captures\gpu-" + (Get-Date -Format "yyyyMMdd-HHmmss") + ".csv")
}
$cpus = [Environment]::ProcessorCount
$names = @($Game, "RenderHost")

"waiting for $Game.exe (up to $WaitMinutes min)..."
$deadline = (Get-Date).AddMinutes($WaitMinutes)
while (-not (Get-Process $Game -ErrorAction SilentlyContinue)) {
    if ((Get-Date) -gt $deadline) { throw "$Game.exe didn't start within $WaitMinutes minutes" }
    Start-Sleep -Milliseconds 500
}
"$Game.exe is running: logging every $Interval s to $Out (stops when the game exits)"

# GPU use per pid and engine type, from one counter read.
function Get-GpuByPid {
    $byPid = @{}
    $samples = (Get-Counter "\GPU Engine(*)\Utilization Percentage" -ErrorAction SilentlyContinue).CounterSamples
    foreach ($s in $samples) {
        if ($s.InstanceName -notmatch '^pid_(\d+)_.*_engtype_(.+)$') { continue }
        $id = [int]$Matches[1]
        $type = $Matches[2].ToLowerInvariant()
        if (-not $byPid.ContainsKey($id)) { $byPid[$id] = @{} }
        $byPid[$id][$type] = [double]$byPid[$id][$type] + $s.CookedValue
    }
    $byPid
}

function Get-Busiest($engines) {
    if (-not $engines -or $engines.Count -eq 0) { return 0.0 }
    ($engines.Values | Measure-Object -Maximum).Maximum
}

$rows = New-Object System.Collections.Generic.List[object]
$lastCpu = @{}
$lastTime = Get-Date
while ($true) {
    $procs = @{}
    foreach ($n in $names) { $procs[$n] = Get-Process $n -ErrorAction SilentlyContinue | Select-Object -First 1 }
    if (-not $procs[$Game]) { break }
    $gpu = Get-GpuByPid
    $now = Get-Date
    $span = ($now - $lastTime).TotalSeconds
    $lastTime = $now

    $row = [ordered]@{ time = $now.ToString("HH:mm:ss") }
    $total = @{}
    foreach ($engines in $gpu.Values) {
        foreach ($t in $engines.Keys) { $total[$t] = [double]$total[$t] + $engines[$t] }
    }
    foreach ($n in $names) {
        $p = $procs[$n]
        $engines = if ($p -and $gpu.ContainsKey($p.Id)) { $gpu[$p.Id] } else { @{} }
        $row["$n.gpu"] = [math]::Round((Get-Busiest $engines), 1)
        $row["$n.3d"] = [math]::Round([double]$engines["3d"], 1)
        $row["$n.copy"] = [math]::Round([double]$engines["copy"], 1)
        $cpu = ""
        if ($p) {
            $t = $p.TotalProcessorTime.TotalSeconds
            $key = "$n/$($p.Id)"
            if ($lastCpu.ContainsKey($key) -and $span -gt 0) { $cpu = [math]::Round(100 * ($t - $lastCpu[$key]) / $span / $cpus, 1) }
            $lastCpu[$key] = $t
        }
        $row["$n.cpu"] = $cpu
    }
    $row["system.gpu"] = [math]::Round((Get-Busiest $total), 1)
    $row["system.3d"] = [math]::Round([double]$total["3d"], 1)
    $rows.Add([pscustomobject]$row)
    Start-Sleep -Milliseconds ([int](1000 * $Interval))
}

if ($rows.Count -eq 0) { "no samples"; return }
$rows | Export-Csv -NoTypeInformation -Path $Out
"game exited: $($rows.Count) samples in $Out"

# Summary: median, 95th percentile and max per column (CPU: shares of the whole machine, $cpus logical processors).
function Get-Stat([double[]]$v, [double]$p) {
    if ($v.Count -eq 0) { return "" }
    $s = $v | Sort-Object
    $s[[math]::Min($s.Count - 1, [int][math]::Floor($p * $s.Count))]
}
"{0,-18} {1,8} {2,8} {3,8}" -f "", "median", "95%", "max"
foreach ($col in $rows[0].PSObject.Properties.Name | Where-Object { $_ -ne "time" }) {
    $v = [double[]]@($rows | ForEach-Object { $_.$col } | Where-Object { $_ -ne "" -and $null -ne $_ })
    if ($v.Count -eq 0) { continue }
    "{0,-18} {1,8} {2,8} {3,8}" -f $col, (Get-Stat $v 0.5), (Get-Stat $v 0.95), (($v | Measure-Object -Maximum).Maximum)
}
