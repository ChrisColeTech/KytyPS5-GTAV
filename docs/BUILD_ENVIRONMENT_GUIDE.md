# Build Environment Guide

This guide covers a fresh clone through a running game, for both branches of this
repository. Scripts resolve the repository from their own location and can be called
from any working directory. Game dumps, keys, and firmware are not included or
downloaded.

## 1. Branches

| Branch | Purpose | Base |
|---|---|---|
| `main` | GTA V (PPSA04263) tuned fork: hardware ray tracing, RDNA4 wave64 splitting, hybrid-CPU tuning. See the README. | TheCruZ/KytyPS5-GTA + ViniciusDean perf stack |
| `gta6` | GTA VI (PPSA38500) bring-up: latest upstream KytyPS5 main + the GTA6 Test 01 shim + local NID patches. | KytyPS5/KytyPS5 `61db2f88` + `Sparky-us/KytyPS5-GTA6-Tests` `gta6-download-01` tip |

The two branches have diverged hard (102 conflicting files in a trial merge, mostly the
shader recompiler), so each builds from its own build directory.

## 2. Toolchain

| Tool | Version used | Source |
|---|---|---|
| Visual Studio 2022 Community | 17.14 (MSVC 14.44, for headers/libs via `vcvars64`) | visualstudio.microsoft.com |
| clang-cl | 21.1.8 | `C:\Program Files\LLVM\bin` or LLVM releases |
| CMake | 3.28+ (project supports 3.19...4.3) | `C:\Program Files\CMake` |
| Ninja | 1.13.2 | `%LOCALAPPDATA%\KytyTools\ninja` (GitHub release zip) |
| glslang | 16.6.0 (`glslang.exe`; CMake accepts `glslang` in place of `glslangValidator`) | `%LOCALAPPDATA%\KytyTools\glslang` (Khronos release zip) |
| Qt | 6.8.3 or 6.9.3 `msvc2022_64`, only for `KYTY_BUILD_LAUNCHER=ON` | `C:\Qt`, `D:\Qt` |
| sccache | optional, **do not use** (see section 8) | - |

The portable tools live in `%LOCALAPPDATA%\KytyTools\`. An environment script that
prepends them to PATH and imports the VS dev environment exists at
`%LOCALAPPDATA%\KytyTools\kyty-env.ps1`:

```powershell
. "$env:LOCALAPPDATA\KytyTools\kyty-env.ps1"   # then cmake/ninja/glslang/clang-cl work
```

Configure downloads git submodules plus FetchContent packages (opus, xbyak, zydis,
zstd, ZArchive) and prebuilt FFmpeg; network access is required on first configure.

## 3. One-Time Setup

```powershell
git submodule update --init --depth 1
. "$env:LOCALAPPDATA\KytyTools\kyty-env.ps1"
```

## 4. Build

Build the emulator (skip the Qt launcher; the CLI is all a game needs):

```powershell
. "$env:LOCALAPPDATA\KytyTools\kyty-env.ps1"
cmake -S . -B _Build/gta6 -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_INTERPROCEDURAL_OPTIMIZATION=OFF `
  -DKYTY_BUILD_LAUNCHER=OFF -DKYTY_BUILD_ORIGIN=Fork `
  -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl `
  -DCMAKE_C_COMPILER_LAUNCHER= -DCMAKE_CXX_COMPILER_LAUNCHER=
cmake --build _Build/gta6 --target kyty_emulator --parallel 20
```

Result: `_Build/gta6/kyty_emulator.exe`. Verify the GTA6 banner:

```powershell
_Build\gta6\kyty_emulator.exe --help
# GTA6 Gameplay Test 01 - experimental video-output shim and crash diagnostics
```

For GTA V, repeat with `-B _Build/gtav` from the `main` branch; build target
`launcher` instead if you want the Qt game list (`-DCMAKE_PREFIX_PATH=<Qt dir>`).

Never run builds under `Select-String`/`Where-Object` pipelines that terminate the
build early — killing ninja mid-run corrupts `.ninja_deps`. Pipe to a log file and
read the tail instead.

## 5. Game Setup

Kyty mounts `--game <dir>` as `/app0` and loads `/app0/eboot.bin`. PS5 dumps keep
`eboot.bin` in a `source\` folder and the data under `app0\`, which Kyty cannot load
directly. Build a flat layout with junctions and hardlinks (no data is copied):

```powershell
powershell -ExecutionPolicy Bypass -File .\contrib\gta6\Setup-GameDir.ps1 `
    -DumpDir "E:\Games\PS5\Grand Theft Auto VI PPSA38500 v01.002.001" `
    -GameDir "D:\Games\GTA6-Kyty"
```

Put the game directory on a local NVMe/SSD. Loading streams ~290 GB of RPF archives;
a USB hard disk reads deep-sequential at ~40 MB/s and collapses to ~1 MB/s under the
game's random access pattern. Junctions and hardlinks must live on the same volume as
their targets, so a copy (robocopy, **without** `/MT`) is required to move data
between volumes.

## 6. Launch

```powershell
powershell -ExecutionPolicy Bypass -File .\contrib\gta6\Start-GTA6.ps1
```

The script picks the newest emulator build, creates a timestamped log directory under
`<GameDir>-run\`, applies the compatibility profile, launches, waits, and prints the
last log lines. Working-directory-relative state (`_SaveData`, `_PipelineCache`,
`_DownloadData`, `_kyty.txt`) stays inside the run directory.

| Flag | Why |
|---|---|
| `--shader-cache` | Keep compiled pipelines between boots; the warm cache saves minutes |
| `--printf-direction File` | Guest printf to `_kyty.txt` (the game's own debug log) |
| `--redzone` | Windows red-zone protection; some titles crash without it |
| `--readback-linear/tiled/storage-images` | CPU-side reads of GPU-written data |
| `--sync-raw-image-buffers` | Serialize raw image buffer reads |
| `--flush-draws 1` | Submit GPU work every draw; slows frames but keeps state consistent |
| `--tessellation`, `--occlusion-queries` | Feature gates GTA VI exercises |

`--guest-tsc` (PS5 1.6 GHz TSC) and `--trinity` (PS5 Pro path) were both tested and do
not change the outcome for GTA VI; omit them.

## 7. Patches Carried On The `gta6` Branch

| Patch | Source | Content | Status |
|---|---|---|---|
| GTA6 Test 01 shim | `Sparky-us/KytyPS5-GTA6-Tests` `6dd1568b` | `sceVideoOutSetGlobalBlendSpace` implementation, bounded crash diagnostics, build banner | in branch base |
| Agc GetSize family | issue KytyPS5#2552 `gtavi_bringup.patch` | 19 NID exports: `Acb/Dcb *GetSize`, `PrimeUtcl2`, `DcbMemSemaphore`, Acb workload aliases; `MeasureAmmCommandSizeAllocatePaForPrt` (`2yYv9QWB3hU`) | applied, builds |
| PR #2567 | open upstream PR | wave64 compute workgroups over the host invocation limit run as two 32-lane subgroups; `subgroup_size` in `CompiledShaderInfo` | applied cleanly |
| PR #2599 | open upstream PR | guest CLZERO lowered to native `movnti` streaming stores on CPUs without CLZERO | applied cleanly |
| Resource scan extensions | `gtavi_bringup.patch` | scalar-table scanning (262144-row limit), indirect-buffer byte-bounds normalization, sampler-descriptor fallback, bulk table reads + scan cache | applied with conflict resolution |
| Skip-on-fail dispatch | this fork | materialization/tracking failures skip the draw instead of `EXIT`; oversized storage buffers clamp with a warning | applied |
| Crash diagnostics v2 | this fork | ±256-byte fault window, 64 stack words, ret-site call decoding | applied |

Upstream already had: `sceKernelHasTrinityMode` (`yu17wG8L5FI`),
`AmmCommandBufferAllocatePaForPrt` (`d3lKWPM6odc`), `AgcAcquireMemSetEngine`
(`W0WEyog0f74`), partial Agc GetSize coverage, and the dispatch-skip infrastructure.

## 8. Known Wall

With everything above, GTA VI boots, renders the intro, creates save data and
settings, and blasts through loading — then dies with a deterministic RAGE
sentinel (`mov dword [0], 0x4d8bd421`) at the loading→gameplay transition.

### The crash chain, decoded

1. The trap is reached through an **indirect `call rax`** where `rax` was loaded from a
   handler global that holds the crash stub's address; the surrounding code is a
   **timed wait** (TSC→time, division by 1,000,000, poll of a completion flag,
   crash handler invoked on timeout).
2. The completion flag has exactly **one writer** (guest `0x90449606c`, reached only
   through a virtual call registered at `0x90DDB0450`); the flag is never set.
3. The **Bink pipeline is fully idle**: `BinkAsy0-3` (video workers) and `Bink Snd`
   (audio) all park in the game's counting-sema wait (`0x904492e90`), whose condvar
   received **2 signals in ~150 s** (vs 1945 timed waits).
4. Four **compute shaders are dispatch-skipped** (`resource materialization failed`):
   `0x1f38282694b2b476`, `0xc91bddd7692c344b`, `0x40fce521f47c54f9`,
   `0x349dc5f572ba8a6a` — the same class the community report hit. Because they do
   core simulation/culling work, skipping them leaves game state inconsistent and the
   watchdog fires. **The skips are the root cause of the sentinel.**

### Why materialization fails (stderr.log)

```
indirect buffers require exact linear index or byte bounds:
  descriptor=4ae00000,00010010,0ae00000,30005004 swizzle=false add_tid=false
  oob=3 indexed=true formatted=true read=false written=true max_extent=4
indirect candidate resource=8 source=2 table_source=1
  base=0x10046f9fb0 size=3145728 type=0 runtime_stride=16 records=196608
  ... candidates=10 candidate_offset=0x10 key=1 stride=16 step=16
```

GPU-selected **formatted writes** through a **196,608-record, 16-byte-stride, 3 MB
descriptor table** with `oob=3` (clamped) semantics. The scan finds 6–10 distinct
candidate descriptors, but binding refuses because the GPU-computed selector index
cannot be proven bounded, and the recompiled shader implements no clamp.

### The fix

Dynamic per-invocation **candidate compare chains** in the recompiler — generalize
upstream PR #2590's function-table linking (Returnal) to buffer descriptors: at call
time read the table entry, compare against the 6–10 materialized candidates, bind the
matching child, fall back to a null descriptor otherwise. This is the remaining
upstream-grade shader-recompiler work; no flag combination, storage speed, or launch
profile change can route around it.

### Ruled out

Launch flags, the Trinity/PS5 Pro path, TSC scaling, wave64 compute semantics
(forced two-lane), PlayGo, network stubs, `SaveData_native` (patched but never
called), storage speed (2318 flips complete; loading outruns the watchdog), the
`memory:$%p,%d,%d` stat probes (RAGE string-table/packfile probes; ENOENT is
expected), the `Bink Snd` sema starvation (a downstream symptom, not a cause).

## 9. Troubleshooting

| Symptom | Cause | Fix |
|---|---|---|
| `ninja: error: FindFirstFileExA(Note: including file: ...)` | The OpenXR loader's `rc.exe` emits `/showIncludes` with extra spaces; ninja misparses them into a poisoned deps entry | Patch the `RC_COMPILER__openxr_loader_unscanned_Release` rule in `_Build/gta6/CMakeFiles/rules.ninja` to invoke `%LOCALAPPDATA%\KytyTools\rc-deps.ps1` (wrapper around rc.exe that writes a clean depfile), then delete `.ninja_deps` + `.ninja_log` and rebuild. Reapply after any reconfigure. |
| Build recompiles `loader.rc.res` on every invocation | cmcldeps never writes the depfile ninja expects | Same wrapper; it always writes a minimal depfile, so the edge settles |
| Configure fails: `zarchive... patch does not apply` | Dirty FetchContent copy from an interrupted build | Delete `_Build/gta6/_deps/zarchive_source-*` and reconfigure |
| `EXIT_IF(!MaterializeResources...)` abort | Shader resource materialization failed | Should no longer EXIT (skip-on-fail); if it does, the log names the shader hash |
| `Unresolved import stub called: ...` | Game called an import Kyty does not implement | Decode the NID, implement or stub properly; a stub returns 0 silently |
| Stuck on the loading screen for many minutes | Storage too slow for the streamer, or the pre-NID-patch build | Move the game directory to an NVMe; rebuild current `gta6` |
| `Recovering Vulkan swapchain` spam, flip timeouts | Window resized during load | Don't resize/maximize while loading; restart windowed |
| First boot of a new build stutters | Per-build pipeline cache warm-up | Expected; warm cache persists in `_PipelineCache` |

## 10. Verification Record

Verified on 2026-11-27 (this machine: i5-14600K, RX 9070 XT, 32 GB):

| Check | Result |
|---|---|
| `gta6` configure + build (clang-cl 21.1.8, Ninja, glslang 16.6.0) | `kyty_emulator.exe` links, banner confirmed |
| Boot PPSA38500 v01.002.001 | Intro renders, audio plays, save data + settings created |
| Loading after NID patches | ~100+ shaders across all stages in well under a minute; the pre-patch 5-minute stall is gone |
| Loading→gameplay transition | Deterministic RAGE sentinel (see section 8); not yet passed |
| GTA V `main` branch | Untouched; builds separately in `_Build/gtav` |

## 11. GTA VI tuning gates

The deep (cold pipeline cache) path benefits from speculative compile prefetch and
extra compiler workers. These are opt-in so a default run keeps its previous timing:

| Variable | Effect |
|---|---|
| `KYTY_ASYNC_MODULE=1` | Asynchronous first-compile of modules (required for deep GTA VI). |
| `KYTY_PREFETCH=1` | Enqueue-time speculative prefetch; implied by `KYTY_ASYNC_MODULE`, `0` disables. |
| `KYTY_ASYNC_WORKERS=N` | Parallel compiler workers (1-16, default 1). Compile storms are throughput-bound. |
| `KYTY_ASYNC_WAIT_MS` | Per-submission wait budget (default 3000). `600000` disables skipping. |

Prefetch walks each queued submission through a per-queue shadow processor, delegating
the real state-setting handlers and speculating compute dispatches. Execution-time jobs
always outrank speculation, and a speculative module is only adopted when its
specialization matches the executing draw's freshly materialized resources. Compile-time
diagnostics remain `KYTY_STALL_TOPOLOGY` and `KYTY_FLIP_TRACE`.
