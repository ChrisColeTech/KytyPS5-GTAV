# Launches GTA VI (PPSA38500) with the compatibility profile used for bring-up.
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File .\Start-GTA6.ps1 [-GameDir D:\Games\GTA6-Kyty] [-Emulator <exe>] [-RunDir <dir>] [-ExtraArgs ...]
#
# Logs land in <RunDir>\logs-<timestamp>\. Save data and the shader pipeline cache live
# inside <RunDir>, isolated from any other Kyty installation.

param(
    [string]$GameDir   = "E:\Games\PS5\GTA6-Kyty",
    [string]$Emulator  = "",
    [string]$RunDir    = "",
    [string[]]$ExtraArgs = @()
)

$ErrorActionPreference = "Stop"

if (-not $Emulator) {
    $cand = Get-ChildItem "D:\Projects\KytyPS5-GTAV\_Build" -Recurse -Filter "kyty_emulator.exe" -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if (-not $cand) { throw "kyty_emulator.exe not found; build it first or pass -Emulator" }
    $Emulator = $cand.FullName
}
if (-not $RunDir) { $RunDir = Join-Path (Split-Path $GameDir -Parent) "GTA6-Kyty-run" }
if (-not (Test-Path (Join-Path $GameDir "eboot.bin"))) { throw "no eboot.bin under $GameDir; run Setup-GameDir.ps1 first" }

New-Item -ItemType Directory -Force -Path $RunDir | Out-Null
$logDir = Join-Path $RunDir ("logs-" + (Get-Date -Format "yyyyMMdd-HHmmss"))
New-Item -ItemType Directory -Force -Path $logDir | Out-Null

# Compatibility profile: bounded crash diagnostics, image readbacks and a draw flush
# cadence that survives the loading-time watchdog.
$args = @(
    '--game', $GameDir,
    '--shader-cache',
    '--printf-direction', 'File',
    '--redzone',
    '--readback-linear-images',
    '--readback-tiled-images',
    '--readback-storage-images',
    '--sync-raw-image-buffers',
    '--flush-draws', '1',
    '--tessellation',
    '--occlusion-queries'
) + $ExtraArgs

Write-Output "emulator : $Emulator"
Write-Output "game     : $GameDir"
Write-Output "run dir  : $RunDir"
Write-Output ("args     : " + ($args -join ' '))

$proc = Start-Process -FilePath $Emulator -ArgumentList $args `
    -WorkingDirectory $RunDir `
    -RedirectStandardOutput (Join-Path $logDir "stdout.log") `
    -RedirectStandardError  (Join-Path $logDir "stderr.log") `
    -PassThru -NoNewWindow

Write-Output "pid      : $($proc.Id)"
Write-Output "logs     : $logDir"
$proc.WaitForExit()
Write-Output ("exit code: {0}" -f $proc.ExitCode)
if (Test-Path (Join-Path $logDir "stdout.log")) {
    Write-Output "--- last log lines ---"
    Get-Content (Join-Path $logDir "stdout.log") -Tail 25
}
