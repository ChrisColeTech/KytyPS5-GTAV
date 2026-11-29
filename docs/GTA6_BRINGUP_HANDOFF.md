# GTA VI (PPSA38500) Bring-up — Handoff

Status: **not in gameplay.** The game boots, plays the intro, loads for 14+ minutes
(10,000+ compute shaders compiled, zero dispatch skips, zero specialization aborts,
zero TDRs), then stalls at the loading screen on a cross-queue release-counter
deadlock. This document is the complete handoff: what is fixed, what is proven
broken, how to build/run/test, and every trap that cost time.

Branch: `gta6` at `e669a5cf` (previous: `30c29645`). Base: upstream KytyPS5 main
`61db2f88` + Sparky-us `gta6-download-01` shim (`6dd1568b`). 91 files, +7,746 lines
vs base. `docs/BUILD_ENVIRONMENT_GUIDE.md` is the build guide; this doc is the
bring-up state and remaining work.

## 1. What works

- Boots to `Title ID: PPSA38500`, intro video + audio, save data/settings created.
- Loading runs at full speed; loads menu/world content for 14+ minutes.
- **0 `SHADER DISPATCH SKIP`, 0 `shader resource specialization failed`** in deep runs.
- No GPU TDR / driver crash since the session-16 inline-await fix.
- Warm runs are fast: driver pipeline cache warm-up 259 s cold → **794 ms warm**.

## 2. Fixed (all in tree — do not regress)

| Area | Fix |
|---|---|
| Loading stall (first) | Missing NID exports: Agc `*GetSize` family, `AcquireMemSetEngine`, `PrimeUtcl2`, `DcbMemSemaphore`, AMPR PRT measure (`sky)` |
| GPU-selected formatted stores | Original runtime descriptor decode + indirect-buffer store path (`spirvEmitterMemory.cpp` `DefineIndirectBufferStoreFormat`/`StoreIndirectFormatted`, IR validation, tracking) — 440+ skips/run → 0 |
| RAGE fatal `0x908bd3a40` | Decoded the flusher's 30 s no-progress watchdog (`0x90847c190`, heartbeat `0x90e0e75d0`); load-time guest patch widens six `mov r13d/r15d,0x1e` sites to 300 checks (`KYTY_GTA6_WATCHDOG_COUNT`, 0 disables) |
| Compile storms | Async graphics/compute pipeline + shader-module compilation, prefetch with a shadow CommandProcessor (`PrefetchScan`, real register replay incl. UCONFIG), speculative adopt-by-key with key parity, priority lanes, 8 workers |
| Driver-cache races | `DriverCacheMutex` external sync; per-worker scratch caches; merge cadence + merge-at-save; cold store writes `.bin` after warm-up |
| Image heap | Mutex serialization (async worker vs GPU thread race), capacity 262,144, patrol census (`KYTY_IMAGE_HEAP_STATS`) |
| Device lost (garbage dims) | `DispatchIndirect` bound to `maxComputeWorkGroupCount` (renderCompute.cpp) |
| Atomic image format 5 | Re-viewed as `R32_UINT` over the same bytes instead of a null image |
| `ADD_TID` | Legal for Pixel/Mesh; vertex/tess no longer `_Exit` |
| Vertex OOB underflow | Checked subtraction + per-binding validation/skip with named diagnostics (renderDraw.cpp) |
| Producer-less draws | Budget cancel-skip replaced by inline await of the exact dependency (`AwaitDependencyDone`, `KYTY_ASYNC_INLINE_MS`=30000) — 3,347 skips/run → 0 |
| Compile churn | Bounded specialization variants (`KYTY_CALLABLE_VARIANTS`=8, `KYTY_SPEC_VARIANTS`=32) + exact-content duplicate guard — 680/560/80 compiles per hash → ≤8; CS stabilizes |
| wave64 cost | Single-lane emission when no cross-lane op (`KYTY_WAVE64_SINGLE`, default on; only 32/298 qualify) |
| Indirect compute prefetch | Prefetched with real group counts; async-compute submissions suspend; prefetch never executes AGC FLIP packets (was an `!Active` assert source) |
| Last skip | Empty indirect-selector fallback (`KYTY_INDIRECT_EMPTY_FALLBACK`, default on) |
| Harness/tooling | `contrib/gta6/Test-GTA6.ps1` (auto-Cross, sampling, reports, CSV), `symbolize.py`, `Setup-GameDir.ps1`, `Start-GTA6.ps1` |
| Diagnostics | All-thread crash dumps (host/guest symbolized frames), eventflag/condvar wait/signal tracing with starved-object markers, GPU work trace, stall watchdog, PROGKEY stats, guest image dump |

## 3. The open wall (start here)

**Async cross-queue release-counter deadlock at the loading screen.**

Stall dump:
```
q0[front] suspend packet=0xc0053c00 op=0x3c addr=0x1004278be0 value=0x80a
  wait 0x1004278be0 released by: (NO QUEUED RELEASE)
q17 … addr=0x1004279160 value=0x80a  (NO QUEUED RELEASE)
q25/q33/q41/q49 likewise
gpu thread: phase=process in_phase=166999ms progress+0 … last=q49/type0
```
Every active compute queue front waits on a label value that no queued or past
submission carries. Flips freeze (`last_flip_age` grows), then the guest aborts at
`0x908bd3a40`.

Prime suspects (verify with a release tracker, do not assume):
1. Async-compute suspend/requeue path drops/advances a release.
2. PM4 `WRITE_DATA`/`RELEASE_MEM` publish-once coalesces away a needed label write.
3. Release writes not flushed before the waiter observes them.
4. A suspended submission carrying the release is drained rather than re-queued.

Method that works here: gated release tracker (`(address,value,queue,submission,offset,state)`
on write; `(address,ref,queue,submission)` on wait; print who should carry each
release and that submission's state), then fix the exact path. Constraints: skips
stay 0, flips must not freeze, no unbounded inline waits.

Secondary (only after the deadlock):
- Callable-module persistence: warm adoption aborts at `ShaderCalls.cpp:77`
  (`code < user_data_base || …`); needs the call source's `user_data_base/count/back_code`
  stored with the record and a guard in `PrepareShaderSource`.
- Warm store from an aborted run stalls the next run: validate/truncate incomplete
  tail records (BuildStamp only validates the exe mtime).
- 2,493 unresolved `/app0/...` APR paths: benign at shallow depth; verify at depth.
  Serving them would need RPF9 TOC decoding (build-key tables from `eboot.bin`) — last resort.
- GPU-written descriptor dwords drift between dispatches (same SRT slot goes from
  `[address,stride]` to float-looking payloads) — this caused the variant churn;
  bounded but unexplained. If SRT resolution is wrong this also explains stale
  linked-list data (`f372dca14e2f91f5` hang) — worth a correctness pass.

## 4. Repro

```powershell
. "$env:LOCALAPPDATA\KytyTools\kyty-env.ps1"
cmake --build _Build/gta6 --target kyty_emulator --parallel 20 2>&1 | Out-File "$env:TEMP\build.log"

$env:KYTY_ASYNC_MODULE='1'; $env:KYTY_PREFETCH='1'; $env:KYTY_ASYNC_WORKERS='8'
$env:KYTY_STALL_TOPOLOGY='1'; $env:KYTY_GPU_WATCHDOG='1'; $env:KYTY_PROGKEY_STATS='1'
powershell -NoProfile -ExecutionPolicy Bypass -File "D:\Projects\KytyPS5-GTAV\contrib\gta6\Test-GTA6.ps1" -TimeoutMin 12 -AutoCrossRepeat 200
Remove-Item Env:KYTY_ASYNC_MODULE, Env:KYTY_PREFETCH, Env:KYTY_ASYNC_WORKERS, Env:KYTY_STALL_TOPOLOGY, Env:KYTY_GPU_WATCHDOG, Env:KYTY_PROGKEY_STATS
```
Runs land in `E:\Games\PS5\GTA6-Kyty-run\runs\<stamp>\{stdout.log,stderr.log,summary.txt,crash-report.txt}`;
guest printf in `E:\Games\PS5\GTA6-Kyty-run\_kyty.txt` (overwritten per run; traces can be GB).
Symbolize: `python contrib\gta6\symbolize.py --map _Build\gta6\kyty_emulator_clang_lld_link.map --log <stdout.log>`.

Watch: `gpu thread: … skips=` (must be ~0), `presentation: … flips/last_flip_age`,
`Shaders:` counts, `phase=process` stall lines, `(NO QUEUED RELEASE)`.

## 5. Environment and traps (each cost hours)

- **Toolchain**: VS 2022 17.14, clang-cl 21.1.8 (`C:\Program Files\LLVM\bin`),
  CMake 3.28 (`C:\Program Files\CMake\bin`), Ninja 1.13.2 and glslang 16.6.0 under
  `%LOCALAPPDATA%\KytyTools\{ninja,glslang}`. Env script:
  `%LOCALAPPDATA%\KytyTools\kyty-env.ps1` (PATH + vcvars64 import) — source it in
  every build shell. Build dir `_Build\gta6` (Ninja, clang-cl, Release,
  `KYTY_BUILD_LAUNCHER=OFF`, IPO OFF, compiler launcher disabled).
- **Never pipe a running build** through `Select-Object`/`Select-String` — it kills
  ninja mid-run and poisons `.ninja_deps` (`FindFirstFileExA(Note: including file: …)`).
  Out-File first, read after. Recovery: delete `_Build\gta6\.ninja_deps` +
  `.ninja_log`, full rebuild (~20 min).
- **openxr `loader.rc.res` poisoning**: cmcldeps emits rc.exe `/showIncludes` with
  extra spaces → ninja misparses → deps poison. Hand-patched to
  `%LOCALAPPDATA%\KytyTools\rc-deps.ps1` (rule
  `RC_COMPILER__openxr_loader_unscanned_Release` keeps `depfile = $DEP_FILE`,
  `deps = gcc`; command calls the wrapper). **A CMake reconfigure silently reverts
  this** — restore it after any reconfigure and keep
  `DEP_FILE = _deps\openxr-build\src\loader\CMakeFiles\openxr_loader.dir\loader.rc.res.d`
  on that edge in `build.ninja`.
- **Reconfigure** may hit "zarchive patch does not apply": delete
  `_Build\gta6\_deps\zarchive_source-*`, retry.
- **Shader store**: `_PipelineCache\PPSA38500.shaders` (first 8 bytes = BuildStamp
  from exe mtime; any rebuild invalidates it) + `PPSA38500.bin` (driver cache).
  Warm = second run of the same exe. Force-kills truncate the store → odd behavior
  (device lost with legal dims, early stalls): delete both and rerun cold, or
  restore a backup and patch the stamp to the current exe mtime.
- **Never run the emulator in the foreground** — it blocks and waits.
- **Harness**: auto-Cross presses matter. 3 presses missed the boot prompt and
  faked "random loading stalls"; default is now 40 (every 5 s from 15 s). Use
  `-AutoCrossRepeat 200` for sustained input.
- **GPU**: machine has 2× RTX 5090 + Intel iGPU (no AMD — the fork's target
  hardware is an RX 9070 XT, not this box). Driver TDRs accumulate (78 in one
  uptime); after repeated resets every run crashed inside the driver
  (`Unhandled host exception … pc=0x00007ff8b07b6c70 access=1 address=0x158`) —
  reboot clears it. No TDRs since the inline-await fix; if it reappears, stop and
  reboot rather than hammering.
- `--graphics-debug-dump` disables the shader store (structure runs only).
- `KYTY_STALL_HEARTBEAT` perturbs timing — keep OFF for measurement; `KYTY_FLIP_TRACE`
  is structure-only and can produce multi-GB logs.

## 6. Gates (defaults in parentheses)

`KYTY_ASYNC_MODULE` (off; required for depth) · `KYTY_PREFETCH` (implied by async module) ·
`KYTY_ASYNC_WORKERS` (1; 8 best) · `KYTY_ASYNC_INLINE_MS` (30000) ·
`KYTY_CALLABLE_VARIANTS` (8) · `KYTY_SPEC_VARIANTS` (32) ·
`KYTY_WAVE64_SINGLE` (on) · `KYTY_WAVE64_STATS` · `KYTY_INDIRECT_EMPTY_FALLBACK` (on) ·
`KYTY_GTA6_WATCHDOG_COUNT` (300) · `KYTY_STALL_TOPOLOGY` · `KYTY_GPU_WATCHDOG` ·
`KYTY_PROGKEY_STATS` · `KYTY_IMAGE_HEAP_STATS` · `KYTY_GPU_WORK_TRACE` ·
`KYTY_SHADER_ID_LOG` · `KYTY_DISPATCH_DUMP_ID` · `KYTY_FLUSH_DISPATCHES` (forensics) ·
`KYTY_VALIDATION_NONFATAL` · `KYTY_NO_PIPELINE_CACHE_SAVE` · `KYTY_PREFETCH_GRAPHICS` (on).

## 7. Guest/emulator map (from RE)

- Gfx flusher = **guest thread 19** (also the fatal site). Waits per-item done-flags
  (`event@0x100676b1xxx` bit 1, wait `0x908bd1ea6`) signaled by workers 23–26
  (`0x908bc1e95`); workers wait flip-paced go-flags (`event@0x100676b06xx`,
  signal `0x908bd26c8`); fillers (tids 2–15) wait `dependency@` flags
  (wait `0x908481d3e`, signals `0x9000ec58b`/`0x90079de85`).
- Driver flush `0x9000b44e0`: submits fresh (`AgcDriverSubmitDcb`) or patches a
  jump + arms a rewind (`AgcJumpPatchSetTarget_0300`, `AgcRewindPatchSetRewindState`).
- Frame-batch gate labels `0x10042_78xx–92xx` (stride 0x20); flip counter `0x1055c00000`.
- Watchdog `0x90847c190` (heartbeat `0x90e0e75d0`, 30×1 s countdown);
  fatal stub `0x908bd3a40` (`mov dword [0], 0x4d8bd421`), handler slot `0x90e0e75e0`.
- Submissions are **live spans** into guest memory (no snapshots; hash==live verified).
- EOP interrupts dead by design (`int_sel=0` everywhere) — the game is label/timeout-driven.
- Flip delivery works end-to-end (refuted as a bug); REWIND never suspends (refuted).

## 8. File map

- `src/graphics/guest_gpu/graphicsRun.{cpp,h}` — CP scheduler, suspend/requeue/boost,
  inline awaits, gates, stall topology, watchdog, prefetch backlog. **Start here.**
- `src/graphics/guest_gpu/command_processor/pm4Handlers.cpp` — WAIT_REG_MEM /
  RELEASE_MEM / WRITE_DATA / draws / dispatches, `PrefetchScan`, gate scan.
- `src/graphics/host_gpu/renderer/pipeline/pipelineCache.{h,cpp}` — AsyncCompiler,
  prefetch/speculation, variant caps, inline await, store save/load.
- `src/graphics/host_gpu/renderer/pipeline/pipelineSerialization.cpp` — store format.
- `src/graphics/shader/recompiler/**` — decode/translate/emit; descriptor
  materialization (`ir/passes/ResourceMaterialization.cpp`), tracking
  (`ir/passes/ResourceTracking.cpp`), SPIR-V (`backend/spirv/*`).
- `src/graphics/host_gpu/renderer/{commandScheduler,masterSemaphore,renderDraw,renderCompute,bufferCache,imageHeap}.cpp`
  — submission/semaphore/flips, vertex/indirect bounds, caches.
- `src/loader/runtimeLinker.cpp`, `src/loader/guestInstructionPatcher.cpp` — crash
  dumps; load-time patches (watchdog widening, CLZERO).
- `contrib/gta6/*` — Setup-GameDir.ps1, Start-GTA6.ps1, Test-GTA6.ps1, symbolize.py.

## 9. Verification record (best runs)

| Run | Config | Result |
|---|---|---|
| 20261128-165929 | gated warm | VS152 · PS762 · **CS10201** · GS313 @843 s; 0 device lost/fatal; 1 skip |
| 20261128-142841 | gated | VS133 · PS705 · CS4957 · GS257 @631 s; vertex-desc garbage (fixed) |
| 20261128-134236 | gated | prefetch metrics: 141 prefetch vs 368 exec posts, 0 skips |
| session 18 | gated cold | compiles/hash ≤8; CS 2052 flat; then release deadlock |
| default | no gates | boots, CS 331 in 2 min, no fault |

Nothing committed since `e669a5cf`; the working tree is clean.
