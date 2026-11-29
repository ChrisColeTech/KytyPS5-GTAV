# Unattended GTA VI bring-up run: boots the game, presses Cross automatically,
# monitors progress, and writes a per-run report with a symbolized thread dump.
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File .\Test-GTA6.ps1 `
#       [-GameDir D:\Games\GTA6-Kyty] [-Emulator <exe>] [-AutoCrossMs 15000] `
#       [-AutoCrossRepeat 3] [-TimeoutMin 20] [-ExtraArgs ...]
#
# Each run creates "<GameDir>-run\runs\<timestamp>\" containing stdout.log,
# stderr.log, a summary.txt and the symbolized crash report. An index row is
# appended to "<GameDir>-run\runs\index.csv".

param(
    [string]$GameDir      = "E:\Games\PS5\GTA6-Kyty",
    [string]$Emulator     = "",
    [int]$AutoCrossMs     = 15000,
    [int]$AutoCrossRepeat = 40,
    [int]$TimeoutMin      = 20,
    [string[]]$ExtraArgs  = @()
)

$ErrorActionPreference = "Stop"

if (-not $Emulator) {
    $cand = Get-ChildItem "D:\Projects\KytyPS5-GTAV\_Build" -Recurse -Filter "kyty_emulator.exe" -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if (-not $cand) { throw "kyty_emulator.exe not found; build it first or pass -Emulator" }
    $Emulator = $cand.FullName
}
if (-not (Test-Path (Join-Path $GameDir "eboot.bin"))) {
    throw "no eboot.bin under $GameDir; run Setup-GameDir.ps1 first"
}

$runRoot = Join-Path (Split-Path $GameDir -Parent) "GTA6-Kyty-run"
$stamp   = Get-Date -Format "yyyyMMdd-HHmmss"
$runDir  = Join-Path $runRoot "runs\$stamp"
New-Item -ItemType Directory -Force -Path $runDir | Out-Null

# Keep working-directory state (saves, caches, guest printf) in the shared run root
# but put per-run logs in the run directory.
$env:KYTY_AUTO_CROSS_MS     = "$AutoCrossMs"
$env:KYTY_AUTO_CROSS_REPEAT = "$AutoCrossRepeat"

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

Write-Output ("run dir : {0}" -f $runDir)
Write-Output ("emulator: {0}" -f $Emulator)
Write-Output ("game    : {0}" -f $GameDir)
Write-Output ("autocross: {0} ms x{1}" -f $AutoCrossMs, $AutoCrossRepeat)

$stdout = Join-Path $runDir "stdout.log"
$stderr = Join-Path $runDir "stderr.log"
$kyty  = Join-Path $runRoot "_kyty.txt"

$sw = [System.Diagnostics.Stopwatch]::StartNew()
$proc = Start-Process -FilePath $Emulator -ArgumentList $args `
    -WorkingDirectory $runRoot `
    -RedirectStandardOutput $stdout -RedirectStandardError $stderr `
    -PassThru -NoNewWindow

$samples = New-Object System.Collections.Generic.List[string]
while (-not $proc.HasExited -and $sw.Elapsed.TotalMinutes -lt $TimeoutMin) {
    Start-Sleep -Seconds 15
    $shaders = ""
    if (Test-Path $stdout) {
        $last = Select-String -Path $stdout -Pattern "^Shaders:" | Select-Object -Last 1
        if ($last) { $shaders = ($last.Line -replace 'Shaders:\s*', '') }
    }
    $kytyMb = 0
    if (Test-Path $kyty) { $kytyMb = [math]::Round((Get-Item $kyty).Length / 1MB, 1) }
    $cpu = 0
    if (-not $proc.HasExited) { $cpu = [math]::Round($proc.CPU, 0) }
    $samples.Add(("t={0,4}s cpu={1,5}s shaders=[{2}] kyty.txt={3}MB" -f `
        [int]$sw.Elapsed.TotalSeconds, $cpu, $shaders, $kytyMb))
    Write-Output $samples[$samples.Count - 1]
}
$timedOut = -not $proc.HasExited
if ($timedOut) {
    Write-Output "timeout reached; stopping emulator"
    Stop-Process -Id $proc.Id -Force
    Start-Sleep -Seconds 2
}
$exitCode = "timeout"
if (-not $timedOut -and $proc.HasExited) { $exitCode = $proc.ExitCode }
$sw.Stop()

# ---- Summary -------------------------------------------------------------
$summaryLines = @(
    ("run      : {0}" -f $stamp),
    ("emulator : {0}" -f $Emulator),
    ("exit     : {0}  wall={1:N0}s" -f $exitCode, $sw.Elapsed.TotalSeconds),
    ("autocross: {0} ms x{1}" -f $AutoCrossMs, $AutoCrossRepeat),
    "",
    "--- samples ---"
) + $samples

$summaryPath = Join-Path $runDir "summary.txt"
$summaryLines | Out-File $summaryPath -Encoding utf8

# ---- Symbolized crash report ---------------------------------------------
$symPath = Join-Path $runDir "crash-report.txt"
$mapFile = "D:\Projects\KytyPS5-GTAV\_Build\gta6\kyty_emulator_clang_lld_link.map"
if (Test-Path $mapFile) {
    python "D:\Projects\KytyPS5-GTAV\contrib\gta6\symbolize.py" --map $mapFile --log $stdout |
        Out-File $symPath -Encoding utf8
} else {
    "linker map not found; skipped symbolization" | Out-File $symPath -Encoding utf8
}

# ---- Index ---------------------------------------------------------------
$indexPath = Join-Path $runRoot "runs\index.csv"
if (-not (Test-Path $indexPath)) {
    "timestamp,exit,wall_s,autocross_ms,kyty_mb" | Out-File $indexPath -Encoding utf8
}
$kytyMb = 0
if (Test-Path $kyty) { $kytyMb = [math]::Round((Get-Item $kyty).Length / 1MB, 1) }
("{0},{1},{2:N0},{3},{4}" -f $stamp, $exitCode, $sw.Elapsed.TotalSeconds, $AutoCrossMs, $kytyMb) |
    Out-File $indexPath -Append -Encoding utf8

Write-Output ""
Write-Output ("exit code: {0}" -f $exitCode)
Write-Output ("summary  : {0}" -f $summaryPath)
Write-Output ("report   : {0}" -f $symPath)
if (Test-Path $symPath) { Get-Content $symPath | Select-Object -First 40 }

