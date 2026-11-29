# Builds a flat Kyty-compatible game directory for GTA VI (PPSA38500) from a PS5 dump.
#
# Kyty mounts --game <dir> as /app0 and loads /app0/eboot.bin. Most PS5 dumps keep
# eboot.bin in a "source" folder and the data files under "app0", which Kyty cannot
# load directly. This script creates a flat layout using directory junctions and
# file hardlinks, so no game data is copied or duplicated.
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File .\Setup-GameDir.ps1 `
#       -DumpDir "E:\Games\PS5\Grand Theft Auto VI PPSA38500 v01.002.001" `
#       -GameDir "D:\Games\GTA6-Kyty"
#
# For the fastest loading put -GameDir on a local NVMe/SSD volume. Streaming the
# ~290 GB of RPF archives from a USB hard disk starves the game's streamer and the
# initial load can appear to hang forever.
param(
    [Parameter(Mandatory = $true)][string]$DumpDir,
    [Parameter(Mandatory = $true)][string]$GameDir
)

$ErrorActionPreference = "Stop"

$source  = Join-Path $DumpDir "source"
$app0    = Join-Path $DumpDir "app0"
if (-not (Test-Path (Join-Path $source "eboot.bin"))) {
    throw "eboot.bin not found under $source -- pass the dump root as -DumpDir"
}
if (-not (Test-Path $app0)) {
    throw "app0 folder not found under $DumpDir"
}

if (Test-Path $GameDir) {
    throw "$GameDir already exists; remove it first or pick another target"
}
New-Item -ItemType Directory -Path $GameDir | Out-Null

# eboot.bin and sce_module live in the dump's source folder.
New-Item -ItemType HardLink -Path (Join-Path $GameDir "eboot.bin") `
    -Target (Join-Path $source "eboot.bin") | Out-Null
New-Item -ItemType Junction -Path (Join-Path $GameDir "sce_module") `
    -Target (Join-Path $source "sce_module") | Out-Null

# Everything else comes from the dump's app0 folder.
New-Item -ItemType Junction -Path (Join-Path $GameDir "sce_sys") `
    -Target (Join-Path $app0 "sce_sys") | Out-Null
foreach ($name in (Get-ChildItem $app0 -Directory | Where-Object Name -ne "sce_sys")) {
    New-Item -ItemType Junction -Path (Join-Path $GameDir $name.Name) `
        -Target $name.FullName | Out-Null
}
foreach ($file in (Get-ChildItem $app0 -File)) {
    New-Item -ItemType HardLink -Path (Join-Path $GameDir $file.Name) `
        -Target $file.FullName | Out-Null
}

Write-Output "Created $GameDir:"
Get-ChildItem $GameDir | ForEach-Object { Write-Output ("  {0}" -f $_.Name) }
Write-Output ""
Write-Output "Junctions and hardlinks share the dump's bytes; the dump must stay mounted at its original path."
