# GTA VI (PPSA38500) Bring-up — Handoff

Status: **partially implemented and not in gameplay.** The current GPU 1 wall is a flip-paced
guest producer absence documented in
`D:\Projects\KytyPS5-GTAV\docs\GTA6_BRINGUP_COMPLETION_PLAN.md` section 14. In
retained pre-change game runs, GTA VI boots, plays the intro, loads for 14+ minutes, compiles
10,000+ compute shaders with zero *reported* dispatch skips and zero specialization aborts, then
stalls at the loading screen with several cross-queue release counters behind. The game-specific
producer-loss mechanism remains unresolved, and the current production changes have not been
validated in GTA VI. This document is the complete handoff: what is fixed, what is proven broken,
how to build/run/test, and every trap that cost time.

2026-11-29 implementation update: the release-ledger core, strict correctness defaults, both
materialization regression fixes, deferred EOP label publication, shader-store schema header,
and Windows driver-cache replacement are implemented in the dirty worktree. Callable persistence,
mutation-epoch fixtures, `f372dca14e2f91f5` isolation, and gameplay acceptance remain incomplete.
The warm shader-store crash at NVIDIA PC `0x00007ff8cb157906` was not a bad module or unhealthy
adapter: `WriteDriverCache()` passed a null `m_driver_cache` to `vkGetPipelineCacheData` when
driver-cache initialization was intentionally disabled. A function-boundary null guard fixes every
caller; the full shader-store selector passed three consecutive runs on explicit Vulkan device
index 1. Loading-screen exit and gameplay remain unvalidated.

2026-11-29 focused validation update: AGC, PM4 WAIT, cross-queue release, indirect-buffer, wave64,
shader-store lifecycle, buffer publication, resource materialization, resource tracking, and the
focused CTest entries pass on explicit Vulkan physical-device index 1. Three GTA VI runs used
`-ExtraArgs @('--gpu','1')`; none reached gameplay. The ledger proves the current early wall waits
on `0x0000001055c00200` one value behind after monotonically progressing releases, with no queued
PM4 producer and zero correctness counters. Immediate release publication did not clear the wall
and was removed. Exact logs and the remaining producer-trace action are in
`D:\Projects\KytyPS5-GTAV\docs\GTA6_BRINGUP_COMPLETION_PLAN.md` section 14.

2026-11-29 provenance correction: request/completion minus trigger count is normal vblank queue
depth, not lost notification. Bounded lifecycle history proved the two outstanding requests were
`Ready` and one was `not-due`; presented flip count and trigger count remain exactly equal. The
corresponding GPU 1 parity fixture passes. A separate release-label defect was then proven and
fixed: an overlapping GPU-dirty label could fault recursively from its deferred callback. Such
labels now finish/read back on the GPU thread before publication; adjacent labels retain deferred
backing-alias publication. After that fix, the terminal host readback deadlock disappeared.

The current blocker is guest-side `dependency@0x100242fa040` in
`E:\Games\PS5\GTA6-Kyty-run\runs\20261129-083425`: 66 waits versus 65 signals, waiter thread 15,
wait caller `0x0000000908481d3e`, signal caller `0x00000009008de915`, signal thread 7. The guest
watchdog fires after 422 seconds with zero emulator correctness counters and healthy presentation.
Full evidence and tests are in
`D:\Projects\KytyPS5-GTAV\docs\GTA6_BRINGUP_COMPLETION_PLAN.md` section 15.

2026-11-29 dependency correction: `dependency@0x100242fa040` is not missing a transition. Its
counts advance from 66/65 to 67/66 in one run, proving the producer signals and the consumer
immediately enters the next generation. Guest continuation `0x00000009008de915` is part of a
lock-free work-ring insertion and wakeup path. The current limit is the guest render-heartbeat
sentinel after upstream work stops, not video-out delivery, event-flag semantics, or the resolved
host readback cycle. `D:\Projects\KytyPS5-GTAV\docs\GTA6_BRINGUP_COMPLETION_PLAN.md` section 16
contains the corrected evidence and exact run/test paths.

2026-11-29 fresh investigation update: heartbeat `0x000000090e0e75d0` is a native-clock timestamp.
Its complete direct writer set is `0x0000000901a1d802`, `0x0000000901a1da08`,
`0x00000009021d15d1`, `0x00000009021d168e`, `0x00000009021d17e8`, and
`0x00000009021d197f`; the watchdog resets on any changed value. AGC ledger records now carry guest
thread/caller/API/packet provenance. Fresh runs identify thread 19/caller
`0x00000009000b4916` as the graphics DCB producer and `0x0000000908524e80` as a compute ACB caller.
A bounded formatted-store table format/stride-consistency defect was fixed; the full resource
tracking suite still fails at a later unproved induction/indexed-byte-offset proof case.
No run reached gameplay. `D:\Projects\KytyPS5-GTAV\docs\GTA6_BRINGUP_COMPLETION_PLAN.md` section 17
records every fresh run and the unresolved post-title `0xCFFFFFFF`, which does not yet have enough
evidence to classify as external.

2026-11-29 upstream/fork execution update: bounded opt-in shader attribution is implemented under
`KYTY_SHADER_ATTRIBUTION` and captured in
`E:\Games\PS5\GTA6-Kyty-run\runs\20261129-104621` (cold, clean exit at 105 s) and
`E:\Games\PS5\GTA6-Kyty-run\runs\20261129-104815` (warm, 601 s). No captured module had a resolved
jump table, so PR #1978 was not applicable. Guarded-load density exists, but the warm critical path
is overwhelmingly speculative compute-pipeline queue delay, so the memory-model-risky PR #1977 was
not ported. The top warm key `6b9b828b7839bce1` accumulated 5,201,746 ms across 188 records, of
which 5,170,194 ms was queue delay. Full evidence, fields, test logs, and the next provenance-based
experiment are in `D:\Projects\KytyPS5-GTAV\docs\GTA6_BRINGUP_COMPLETION_PLAN.md` section 18.
Gameplay remains unreached. Final acceptance is blocked locally by the later packed-material
resource-tracking regression and the storage-readback portion of the broad GPU-command-lane fixture;
neither is classified as external.

2026-11-29 continuation: the `3f68a283` provenance subset and a proven local coalescing fix are now
retained. Exact GPU-dirty byte ranges suppress only speculative descriptor/SRT compilation; adjacent
and CPU-stable ranges remain eligible, publication/readback restores eligibility, and execution
always uses authoritative bytes. Still-running speculative ProgramKeys are no longer erased and
duplicated, and speculative modules no longer create compute pipelines before execution validates
their full specialization. In the final same-executable/cache A/B, speculative pipeline records
fell from 1,744 to zero and the five measured storm keys fell from 5,274,148 cumulative queue ms to
29 ms. Flip parity remained exact and every correctness counter stayed zero. Full resource tracking
and the broad GPU-command-lane suite now pass; the latter test's storage-readback crash was a
stack-label lifetime error under deferred publication. A retained 20-minute run reached
VS132/PS579/CS2558/GS190 but did not leave loading. Exact tests, paths, and A/B tables are in
`D:\Projects\KytyPS5-GTAV\docs\GTA6_BRINGUP_COMPLETION_PLAN.md` section 19.
Final-binary confirmation is `E:\Games\PS5\GTA6-Kyty-run\runs\20261129-124837`: 603 s,
VS121/PS499/CS2591/GS122, exact 1410-event flip parity, zero correctness counters, and no host
exception or device loss. Loading still did not exit.

2026-11-29 warm-restore continuation: shader-store restoration is capped at four workers after
12-way `vkCreateShaderModule` restoration proved nondeterministic. With a validated driver cache,
compute and stored graphics pipelines are created on first use; stored graphics keys remain
placeholders so runtime creation does not duplicate store records. The exact dependency wait is
240 seconds by default and still terminates rather than skipping required work. The corrected
image-range heartbeat diagnostic proves final run
`E:\Games\PS5\GTA6-Kyty-run\runs\20261129-162514` restored in 88,943 ms and then stopped guest
submissions at 1,549 requests. At the first stall snapshot the host GPU had zero queued
submissions, commands, or compiles and zero correctness counters. The heartbeat and guest producer
stop together; the remaining blocker is upstream guest render/update or service scheduling, not a
host GPU queue dependency. Final executable SHA-256 is
`D016340A9CBC42F85B39E63D03CACBCB96422AFD0C87915D4615D9829D4FB7EE`. Gameplay remains unreached.

2026-11-29 transition-ring update: a behavior-neutral 64-entry transition ring now records every
heartbeat store (six loader thunks) and every AGC DCB/ACB enqueue with guest thread, caller and
packet, and the GPU stall watchdog emits one bounded snapshot at the first sustained idle
(`KYTY_GTA6_TRANSITION_RING`). Static mapping found no single common gate: the frame tick is
paced by a guest TSC frame pacer and a `lock cmpxchg` handshake on `0x90afaedf0`, the loading
pump by a guest work flag plus `Usleep`, the flusher thread by event flags; the watchdog itself
also stores to the heartbeat at four reset sites. The deterministic instrumentation test
`guest_transition_ring_tests` passes. The one permitted game run
`E:\Games\PS5\GTA6-Kyty-run\runs\20261129-174558` (5.05 minutes, warm store, GPU 1) instrumented
all six sites and ran with zero correctness counters, but **the `162514` idle transition did not
reproduce**: the game passed flip request 1549 and reached 3614, three transient 20-second
pauses resumed by themselves, and the cap arrived during a compile-bound pause (heartbeat still
26 s, `compiles+230`, 18 blocked submissions). No snapshot was captured, the Step-4 question is
unanswered, no branch was taken, no fix is justified, and the second run was not authorized.
Full record: `D:\Projects\KytyPS5-GTAV\docs\GTA6_BRINGUP_COMPLETION_PLAN.md` section 21.

Branch: `gta6` at `bf25d043` (production changes at `e669a5cf`, previous production
change `30c29645`; the transition-ring work is uncommitted in the worktree). Base: upstream KytyPS5 main
`61db2f88` + Sparky-us `gta6-download-01` shim (`6dd1568b`). 91 files, +7,746 lines
vs base. `D:\Projects\KytyPS5-GTAV\docs\BUILD_ENVIRONMENT_GUIDE.md` is the build guide; this doc is the
bring-up state and remaining work.

## 1. What worked in retained game runs

- Boots to `Title ID: PPSA38500`, intro video + audio, save data/settings created.
- Loading runs at full speed; loads menu/world content for 14+ minutes.
- **0 reported `SHADER DISPATCH SKIP`, 0 `shader resource specialization failed`** in the
  best deep runs. Semantic fallback paths are not included in that skip count.
- No GPU TDR occurred in the retained deep game runs after the session-16 inline-await fix. The
  later warm-store access violation was the fixed null pipeline-cache-handle call described above.
- Warm runs are fast: driver pipeline cache warm-up 259 s cold → **794 ms warm**.

## 2. Fixed (all in tree — do not regress)

| Area | Fix |
|---|---|
| Loading stall (first) | Missing NID exports: Agc `*GetSize` family, `AcquireMemSetEngine`, `PrimeUtcl2`, `DcbMemSemaphore`, AMPR PRT measure (`sky)` |
| GPU-selected formatted stores | Original runtime descriptor decode + indirect-buffer store path (`D:\Projects\KytyPS5-GTAV\src\graphics\shader\recompiler\backend\spirv\spirvEmitterMemory.cpp` `DefineIndirectBufferStoreFormat`/`StoreIndirectFormatted`, IR validation, tracking) — 440+ skips/run → 0 |
| RAGE fatal `0x908bd3a40` | Decoded the flusher's 30 s no-progress watchdog (`0x90847c190`, heartbeat `0x90e0e75d0`); load-time guest patch widens six `mov r13d/r15d,0x1e` sites to 300 checks. Audit note: `KYTY_GTA6_WATCHDOG_COUNT=0` currently selects 30, not disabled. |
| Compile storms | Async graphics/compute pipeline + shader-module compilation, prefetch with a shadow CommandProcessor (`PrefetchScan`, real register replay incl. UCONFIG), speculative adopt-by-key with key parity, priority lanes, 8 workers |
| Driver-cache races | `DriverCacheMutex` external sync; per-worker scratch caches; merge cadence + merge-at-save; cold store writes `.bin` after warm-up |
| Image heap | Mutex serialization (async worker vs GPU thread race), capacity 262,144, patrol census (`KYTY_IMAGE_HEAP_STATS`) |
| Device lost (garbage dims) | `DispatchIndirect` bound to `maxComputeWorkGroupCount` (`D:\Projects\KytyPS5-GTAV\src\graphics\host_gpu\renderer\renderCompute.cpp`). Audit note: this safety skip is not counted. |
| Atomic image format 5 | Re-viewed as `R32_UINT` over the same bytes instead of a null image. Audit note: the implementation is over-broad and fails an existing format-eligibility test. |
| `ADD_TID` | Legal for Pixel/Mesh; vertex/tess no longer `_Exit` |
| Vertex OOB underflow | Checked subtraction + per-binding validation/skip with named diagnostics (`D:\Projects\KytyPS5-GTAV\src\graphics\host_gpu\renderer\renderDraw.cpp`). Audit note: invalid binding skips are not counted. |
| Producer-less draws | Budget cancel-skip replaced by inline await of the exact dependency (`AwaitDependencyDone`, `KYTY_ASYNC_INLINE_MS`=30000) — 3,347 skips/run → 0 |
| Compile churn | Bounded specialization variants (`KYTY_CALLABLE_VARIANTS`=8, `KYTY_SPEC_VARIANTS`=32) + exact-content duplicate guard — 680/560/80 compiles per hash → ≤8; CS stabilizes. Audit note: cap fallback can bind incompatible specialization code. |
| wave64 cost | Single-lane emission when no cross-lane op (`KYTY_WAVE64_SINGLE`, default on; only 32/298 qualify) |
| Indirect compute prefetch | Prefetched with real group counts; async-compute submissions suspend; prefetch never executes AGC FLIP packets (was an `!Active` assert source) |
| Last reported skip | Empty indirect-selector fallback (`KYTY_INDIRECT_EMPTY_FALLBACK`, default on). Audit note: this is an uncounted semantic skip and must be removed from correctness mode. |
| Harness/tooling | `D:\Projects\KytyPS5-GTAV\contrib\gta6\Test-GTA6.ps1` (auto-Cross, sampling, reports, CSV), `D:\Projects\KytyPS5-GTAV\contrib\gta6\symbolize.py`, `D:\Projects\KytyPS5-GTAV\contrib\gta6\Setup-GameDir.ps1`, `D:\Projects\KytyPS5-GTAV\contrib\gta6\Start-GTA6.ps1` |
| Diagnostics | All-thread crash dumps (host/guest symbolized frames), eventflag/condvar wait/signal tracing with starved-object markers, GPU work trace, stall watchdog, PROGKEY stats, guest image dump |

## 3. Open wall and 2026-11-29 audit correction

The loading-screen symptom is real: several compute queues wait one or two counter
values behind, flips eventually stop, and the guest watchdog aborts. The earlier claim
that the missing producer was proven is **withdrawn**. The topology diagnostic in
`D:\Projects\KytyPS5-GTAV\src\graphics\guest_gpu\graphicsRun.cpp` has four concrete
false-negative paths:

- `GuestGpu::StallTopologyString` collects releases and reports each waiter in one pass,
  so a waiter cannot see a writer visited later.
- The currently executing submission is popped from its queue and absent from the snapshot.
- Unstarted submissions have an empty cursor stack, and only cursor spans are scanned; their
  root command buffers are not scanned. Future indirect-buffer targets are also absent.
- The 32-bit WAIT decoder reports `packet[6]` (poll interval) as the mask; the mask is
  `packet[5]`. It also ignores `WRITE_DATA` producers and historical writes.

The captured example at
`E:\Games\PS5\GTA6-Kyty-run\runs\20261128-165929\stdout.log:4728-4770`
therefore does not prove `(NO QUEUED RELEASE)`. It shows genuine lagging counters, but
not why they lag.

What is now validated:

- `CommandProcessor::ProcessPm4` does not advance a suspended WAIT or async compile packet.
- Ordinary blocked submissions are requeued at the front; only suspend points behind an
  unarmed REWIND are drained.
- `CommandProcessor::WriteData` performs every write; there is no publish-once coalescer.
- A deterministic two-queue WAIT/RELEASE test passes, as do nested WAIT resume and semaphore
  resume tests. This refutes a generic cross-queue scheduler/requeue failure, but not a
  GTA VI-specific producer mutation, missing indirect chain, early publication, or semantic
  producer failure.

At the time of the audit, the highest-priority unresolved work was a complete release ledger
covering enqueue, in-flight, requeue, completion, live-buffer mutation, `RELEASE_MEM`, and
`WRITE_DATA`. Its core is now implemented and has focused deterministic coverage; the remaining
in-flight snapshot assertion and intentional mutation-epoch fixtures are listed in
`D:\Projects\KytyPS5-GTAV\docs\GTA6_BRINGUP_COMPLETION_PLAN.md` section 12. The exact original
phase plan and pass/fail gates remain preserved there.

Secondary issue corrections:

- Torn shader-store tails are already validated and truncated by
  `PipelineCache::WarmUp` in
  `D:\Projects\KytyPS5-GTAV\src\graphics\host_gpu\renderer\pipeline\pipelineSerialization.cpp`.
  `CheckShaderStore` covers torn, truncated, checksum-damaged, and stale stores. On this
  The warm restart crash was caused by `WriteDriverCache()` calling Vulkan with a null cache handle;
  after guarding that boundary, the full selector passes repeatedly on GPU 1.
- Callable modules remain intentionally excluded from persistence. Re-adoption needs caller
  code, `back_code`, user-data base/count, and reconstruction validation, not merely a guard at
  `D:\Projects\KytyPS5-GTAV\src\graphics\shader\recompiler\ShaderCalls.cpp:77`.
- The unresolved APR-path count was not reproducible from the retained deep-run stdout/stderr.
  `ResolveOnePath` in `D:\Projects\KytyPS5-GTAV\src\libs\libAmpr.cpp` only resolves mounted
  host files; RPF9 support remains a last resort after logging whether missing IDs are read.
- Descriptor drift is not safely "bounded": `Program::FindModule` can return a module compiled
  for a different specialization after the cap, and the default empty-selector fallback runs
  with null children. Neither path increments the skip counter. Zero reported skips therefore
  does not currently mean zero semantic skips.
- `resource_materialization_tests` and `resource_tracking_tests` currently fail against the
  landed atomic-image reinterpretation and nested pointer-table scan behavior, respectively.

## 4. Repro

```powershell
. "C:\Users\Risky Biz\AppData\Local\KytyTools\kyty-env.ps1"
cmake --build "D:\Projects\KytyPS5-GTAV\_Build\gta6" --target kyty_emulator --parallel 20 *> "C:\Users\Risky Biz\AppData\Local\Temp\kyty-gta6-build.log"

$env:KYTY_ASYNC_MODULE='1'; $env:KYTY_PREFETCH='1'; $env:KYTY_ASYNC_WORKERS='8'
$env:KYTY_STALL_TOPOLOGY='1'; $env:KYTY_GPU_WATCHDOG='1'; $env:KYTY_PROGKEY_STATS='1'
powershell -NoProfile -ExecutionPolicy Bypass -File "D:\Projects\KytyPS5-GTAV\contrib\gta6\Test-GTA6.ps1" -TimeoutMin 12 -AutoCrossRepeat 200
Remove-Item Env:KYTY_ASYNC_MODULE, Env:KYTY_PREFETCH, Env:KYTY_ASYNC_WORKERS, Env:KYTY_STALL_TOPOLOGY, Env:KYTY_GPU_WATCHDOG, Env:KYTY_PROGKEY_STATS
```
For the explicit GPU 1 adapter or the transition ring, call the script from a PowerShell session
(`& .\Test-GTA6.ps1 -TimeoutMin 5 -ExtraArgs @('--gpu','1')`); `powershell -File` passes the
array literal as text and the harness aborts before launching.
Runs land in `E:\Games\PS5\GTA6-Kyty-run\runs\<stamp>\{stdout.log,stderr.log,summary.txt,crash-report.txt}`;
guest printf in `E:\Games\PS5\GTA6-Kyty-run\_kyty.txt` (overwritten per run; traces can be GB).
Symbolize: `python "D:\Projects\KytyPS5-GTAV\contrib\gta6\symbolize.py" --map "D:\Projects\KytyPS5-GTAV\_Build\gta6\kyty_emulator_clang_lld_link.map" --log <absolute-stdout-log>`.

Watch: `gpu thread: … skips=` (must be ~0), `presentation: … flips/last_flip_age`,
`Shaders:` counts, `phase=process` stall lines, `(NO QUEUED RELEASE)`.

## 5. Environment and traps (each cost hours)

- **Toolchain**: VS 2022 17.14, clang-cl 21.1.8 (`C:\Program Files\LLVM\bin`),
  CMake 3.28 (`C:\Program Files\CMake\bin`), Ninja 1.13.2 and glslang 16.6.0 under
  `%LOCALAPPDATA%\KytyTools\{ninja,glslang}`. Env script:
  `C:\Users\Risky Biz\AppData\Local\KytyTools\kyty-env.ps1` (PATH + vcvars64 import) — source it in
  every build shell. Build dir `D:\Projects\KytyPS5-GTAV\_Build\gta6` (Ninja, clang-cl, Release,
  `KYTY_BUILD_LAUNCHER=OFF`, IPO OFF, compiler launcher disabled).
- **Never pipe a running build** through `Select-Object`/`Select-String` — it kills
  ninja mid-run and poisons `.ninja_deps` (`FindFirstFileExA(Note: including file: …)`).
  Out-File first, read after. Recovery: delete `D:\Projects\KytyPS5-GTAV\_Build\gta6\.ninja_deps` +
  `D:\Projects\KytyPS5-GTAV\_Build\gta6\.ninja_log`, full rebuild (~20 min).
- **openxr `loader.rc.res` poisoning**: cmcldeps emits rc.exe `/showIncludes` with
  extra spaces → ninja misparses → deps poison. Hand-patched to
  `C:\Users\Risky Biz\AppData\Local\KytyTools\rc-deps.ps1` (rule
  `RC_COMPILER__openxr_loader_unscanned_Release` keeps `depfile = $DEP_FILE`,
  `deps = gcc`; command calls the wrapper). **A CMake reconfigure silently reverts
  this** — restore it after any reconfigure and keep
  `DEP_FILE = _deps\openxr-build\src\loader\CMakeFiles\openxr_loader.dir\loader.rc.res.d`
  on that edge in `D:\Projects\KytyPS5-GTAV\_Build\gta6\build.ninja`.
- **Reconfigure** may hit "zarchive patch does not apply": delete
  `D:\Projects\KytyPS5-GTAV\_Build\gta6\_deps\zarchive_source-*`, retry. Without network,
  `git -C D:\Projects\KytyPS5-GTAV\_Build\gta6\_deps\zarchive_source-src checkout -- .` restores
  the two patched files and the patch applies again. Any new file under `src/` re-globs and
  reconfigures on the next build, which reverts the OpenXR RC rule above: reconfigure first,
  restore the rule, then build.
- **Shader store**: `E:\Games\PS5\GTA6-Kyty-run\_PipelineCache\PPSA38500.shaders` (first 8 bytes = BuildStamp
  from exe mtime; any rebuild invalidates it) + `E:\Games\PS5\GTA6-Kyty-run\_PipelineCache\PPSA38500.bin` (driver cache).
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
`KYTY_VALIDATION_NONFATAL` · `KYTY_NO_PIPELINE_CACHE_SAVE` · `KYTY_PREFETCH_GRAPHICS` (on) ·
`KYTY_GTA6_TRANSITION_RING` (off; six heartbeat-store thunks, AGC provenance ring, one-shot
idle snapshot) · `KYTY_GTA6_EARLY_STOP_IDLE_S` (0; snapshot then window-close exit with status
`0x6A06`) · `KYTY_GTA6_PAUSE_SNAPSHOT_S` (0; one snapshot when only the heartbeat is still).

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

- `D:\Projects\KytyPS5-GTAV\src\graphics\guest_gpu\graphicsRun.{cpp,h}` — CP scheduler, suspend/requeue/boost,
  inline awaits, gates, stall topology, watchdog, prefetch backlog. **Start here.**
- `D:\Projects\KytyPS5-GTAV\src\graphics\guest_gpu\command_processor\pm4Handlers.cpp` — WAIT_REG_MEM /
  RELEASE_MEM / WRITE_DATA / draws / dispatches, `PrefetchScan`, gate scan.
- `D:\Projects\KytyPS5-GTAV\src\graphics\host_gpu\renderer\pipeline\pipelineCache.{h,cpp}` — AsyncCompiler,
  prefetch/speculation, variant caps, inline await, store save/load.
- `D:\Projects\KytyPS5-GTAV\src\graphics\host_gpu\renderer\pipeline\pipelineSerialization.cpp` — store format.
- `D:\Projects\KytyPS5-GTAV\src\graphics\shader\recompiler\**` — decode/translate/emit; descriptor
  materialization (`D:\Projects\KytyPS5-GTAV\src\graphics\shader\recompiler\ir\passes\ResourceMaterialization.cpp`), tracking
  (`D:\Projects\KytyPS5-GTAV\src\graphics\shader\recompiler\ir\passes\ResourceTracking.cpp`), SPIR-V (`D:\Projects\KytyPS5-GTAV\src\graphics\shader\recompiler\backend\spirv\*`).
- `D:\Projects\KytyPS5-GTAV\src\graphics\host_gpu\renderer\{commandScheduler,masterSemaphore,renderDraw,renderCompute,bufferCache,imageHeap}.cpp`
  — submission/semaphore/flips, vertex/indirect bounds, caches.
- `D:\Projects\KytyPS5-GTAV\src\loader\runtimeLinker.cpp`, `D:\Projects\KytyPS5-GTAV\src\loader\guestInstructionPatcher.cpp` — crash
  dumps; load-time patches (watchdog widening, heartbeat-store thunks, CLZERO).
- `D:\Projects\KytyPS5-GTAV\src\loader\guestTransitionRing.{h,cpp}` — 64-entry heartbeat/AGC ring, thunk builder, one-shot idle/pause tracker.
- `D:\Projects\KytyPS5-GTAV\tests\GuestTransitionRingTests.cpp` — `guest_transition_ring_tests` (CTest `gta6_transition_ring`).
- `D:\Projects\KytyPS5-GTAV\contrib\gta6\*` — `D:\Projects\KytyPS5-GTAV\contrib\gta6\Setup-GameDir.ps1`, `D:\Projects\KytyPS5-GTAV\contrib\gta6\Start-GTA6.ps1`, `D:\Projects\KytyPS5-GTAV\contrib\gta6\Test-GTA6.ps1`, `D:\Projects\KytyPS5-GTAV\contrib\gta6\symbolize.py`.

## 9. Verification record (best runs)

| Run | Config | Result |
|---|---|---|
| 20261128-165929 | gated warm | VS152 · PS762 · **CS10201** · GS313 @843 s; 0 device lost/fatal; 1 skip |
| 20261128-142841 | gated | VS133 · PS705 · CS4957 · GS257 @631 s; vertex-desc garbage (fixed) |
| 20261128-134236 | gated | prefetch metrics: 141 prefetch vs 368 exec posts, 0 skips |
| session 18 | gated cold | compiles/hash ≤8; CS 2052 flat; then release deadlock |
| default | no gates | boots, CS 331 in 2 min, no fault |

The prior audit changed only tests, test registration, and bring-up documentation. The
implementation work recorded below builds on it. Existing untracked runtime directories remain
untouched. Nothing was committed or pushed.

## 10. 2026-11-29 implementation and blocker

- Baseline executable SHA-256: `2EE3352DA3A64BA3FFE854CB7B531C098CE1DC13A62D93F10DD387B25E38058D`.
- Baseline shader-store SHA-256: `6945F4347A116F08371D232D20460345E17B957D4A1286ED689ABC148575B1B4`.
- Baseline driver-cache SHA-256: `335D2B1D285621276532680516B181CE8851B189A2D367EB72ED5A7728031A95`.
- Baseline backup: `E:\Games\PS5\GTA6-Kyty-run\_PipelineCache\bringup-baselines\20261129-043824`.
- GPU/driver: two NVIDIA GeForce RTX 5090 devices, driver `616.92`.
- `D:\Projects\KytyPS5-GTAV\_Build\gta6\resource_materialization_tests.exe`: passed.
- `D:\Projects\KytyPS5-GTAV\_Build\gta6\resource_tracking_tests.exe`: passed; full log at
  `C:\Users\RiskYB~1\AppData\Local\Temp\opencode\resource_tracking_tests-final.log`.
- `D:\Projects\KytyPS5-GTAV\_Build\gta6\shader_recompiler_compute_tests.exe --cross-queue-release-only`:
  passed before the driver failure. It covers RELEASE_MEM, WRITE_DATA, 32/64-bit masks,
  suspend/requeue, and an entered indirect release span.
- `D:\Projects\KytyPS5-GTAV\_Build\gta6\shader_recompiler_compute_tests.exe --shader-cache-only`:
  cold creation passed; the first warm restart faulted in the host Vulkan driver. Evidence is
  `C:\Users\RISKYB~1\AppData\Local\Temp\opencode\shader-cache-only.log:9-99`.
- The aggregate build of `agc_tests`, `resource_materialization_tests`,
  `resource_tracking_tests`, `shader_recompiler_compute_tests`, and `kyty_emulator` succeeded.
  `D:\Projects\KytyPS5-GTAV\_Build\gta6\kyty_emulator.exe` linked successfully.
- The OpenXR wrapper remained present in
  `D:\Projects\KytyPS5-GTAV\_Build\gta6\CMakeFiles\rules.ninja`, and the `DEP_FILE` edge remained
  present in `D:\Projects\KytyPS5-GTAV\_Build\gta6\build.ninja`.

The prior clean-reboot prerequisite is withdrawn: device health is confirmed and neither GPU
recorded a TDR/reset. Current explicit-adapter evidence and the next standalone record-2 isolation
action are documented in
`D:\Projects\KytyPS5-GTAV\docs\GTA6_BRINGUP_COMPLETION_PLAN.md` section 13. Do not launch GTA VI
until stored-module adoption on explicit Vulkan physical-device index 1 exits without a host
exception.
