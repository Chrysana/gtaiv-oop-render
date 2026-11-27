# Shared helpers for the tools\*.ps1 scripts (dot-sourced).

# The folder that holds GTAIV.exe: $env:GTAIV_DIR if set, otherwise the Steam
# library that has Grand Theft Auto IV installed. Returns $null if neither.
function Find-GtaIVDir {
    if ($env:GTAIV_DIR -and (Test-Path (Join-Path $env:GTAIV_DIR "GTAIV.exe"))) { return $env:GTAIV_DIR }
    $steam = (Get-ItemProperty "HKCU:\Software\Valve\Steam" -Name SteamPath -ErrorAction SilentlyContinue).SteamPath
    if (-not $steam) { return $null }
    $libraries = @($steam)
    $vdf = Join-Path $steam "steamapps\libraryfolders.vdf"
    if (Test-Path $vdf) {
        foreach ($m in [regex]::Matches((Get-Content $vdf -Raw), '"path"\s+"([^"]+)"')) {
            $libraries += $m.Groups[1].Value -replace '\\\\', '\'
        }
    }
    foreach ($lib in $libraries | Select-Object -Unique) {
        $dir = Join-Path $lib "steamapps\common\Grand Theft Auto IV\GTAIV"
        if (Test-Path (Join-Path $dir "GTAIV.exe")) { return $dir }
    }
    return $null
}

# A -GameDir parameter's value, or the detected folder; throws if there's none.
function Resolve-GtaIVDir([string]$given) {
    if ($given) { return $given }
    $found = Find-GtaIVDir
    if (-not $found) { throw "Can't find GTA IV. Pass -GameDir <folder with GTAIV.exe> or set GTAIV_DIR." }
    return $found
}
