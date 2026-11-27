<#
.SYNOPSIS
Turns Windows Error Reporting crash dumps for GTAIV.exe on or off.

.DESCRIPTION
When GTAIV.exe crashes with an unhandled exception, Windows writes a dump to
the folder given (by default <repo>\crashdumps), keeping the newest few. This
catches crashes anywhere, including before the proxy has loaded or logged
anything (like the one-off 0xC0000005 at the proxy's first launch), and
needs no code in the game process.

It uses the LocalDumps key under HKLM, so it must run from an elevated
PowerShell. It changes nothing in the game folder. If the game or a mod
catches the crash itself, no dump is written.

Open a dump in Visual Studio or WinDbg, with the proxy's .pdb files from
build\x86\src\proxy\RelWithDebInfo next to it.

.EXAMPLE
.\tools\crash-dumps.ps1 -Enable           # minidumps (a few MB each)
.\tools\crash-dumps.ps1 -Enable -Full     # full memory (up to ~4 GB each)
.\tools\crash-dumps.ps1 -Disable
.\tools\crash-dumps.ps1                   # show the current setting
#>
param(
    [switch]$Enable,
    [switch]$Disable,
    [switch]$Full,
    [string]$Folder = (Join-Path (Split-Path -Parent $PSScriptRoot) "crashdumps"),
    [int]$Count = 5
)

$ErrorActionPreference = "Stop"
$key = "HKLM:\SOFTWARE\Microsoft\Windows\Windows Error Reporting\LocalDumps\GTAIV.exe"

function Test-Admin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    (New-Object Security.Principal.WindowsPrincipal $id).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

if ($Enable -and $Disable) { throw "Use -Enable or -Disable, not both." }

if ($Enable -or $Disable) {
    if (-not (Test-Admin)) { throw "Run this from an elevated PowerShell (it writes under HKLM)." }
}

if ($Enable) {
    New-Item -ItemType Directory -Force $Folder | Out-Null
    New-Item -Force $key | Out-Null
    New-ItemProperty -Path $key -Name DumpFolder -PropertyType ExpandString -Value $Folder -Force | Out-Null
    New-ItemProperty -Path $key -Name DumpType -PropertyType DWord -Value ($(if ($Full) { 2 } else { 1 })) -Force | Out-Null
    New-ItemProperty -Path $key -Name DumpCount -PropertyType DWord -Value $Count -Force | Out-Null
} elseif ($Disable) {
    if (Test-Path $key) { Remove-Item $key -Recurse }
}

if (Test-Path $key) {
    $p = Get-ItemProperty $key
    $type = switch ($p.DumpType) { 1 { "minidump" } 2 { "full" } default { "custom ($($p.DumpType))" } }
    "Crash dumps for GTAIV.exe: on ($type, newest $($p.DumpCount) kept) -> $($p.DumpFolder)"
} else {
    "Crash dumps for GTAIV.exe: off"
}
