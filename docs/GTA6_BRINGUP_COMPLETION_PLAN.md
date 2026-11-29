# GTA VI Bring-up Completion Plan

Status date: 2026-11-29
Repository: `D:\Projects\KytyPS5-GTAV`
Branch and reviewed HEAD: `gta6` at `16513317`
Reviewed production commits: `30c29645`, `e669a5cf`
Reviewed documentation commit: `16513317`

Current status: **partially implemented and not validated in gameplay.** The dirty worktree now
contains production changes for the release ledger, strict correctness behavior, the two proven
materialization regressions, EOP label publication, and shader-store/cache hardening, as detailed
in `D:\Projects\KytyPS5-GTAV\docs\GTA6_BRINGUP_COMPLETION_PLAN.md` section 12. The loading-screen
counter stall remains reproduced only in retained pre-change logs; its game-specific producer-loss
mechanism and loading-screen exit are not proven. Both NVIDIA adapters are healthy and no TDR or
reset occurred. The repeated warm-store access violation was traced to `WriteDriverCache()` passing
a null `m_driver_cache` to `vkGetPipelineCacheData`, not to module creation. The function now returns
when no driver cache exists, and the complete shader-store selector passes repeatedly on explicit
Vulkan device index 1. Section 13 records the evidence.

Sections 1-11 preserve the original investigation baseline and ordered execution plan. Statements
there that describe work as unimplemented are historical audit findings; section 12 is the current
implementation and blocker record. This document does not claim that gameplay works or that the
final acceptance criteria have passed.

## 1. Evidence Baseline

The strongest retained stall evidence is
`E:\Games\PS5\GTA6-Kyty-run\runs\20261128-165929\stdout.log:4728-4770`.
It shows multiple async queues waiting one or two values behind on labels in
`0x000000100427xxxx`. It does not prove that no producer exists because the diagnostic in
`D:\Projects\KytyPS5-GTAV\src\graphics\guest_gpu\graphicsRun.cpp:626-783`:

- omits the currently executing submission after it is popped from a queue;
- scans only cursor stacks, so an unstarted submission with an empty stack contributes no root
  packets;
- scans no future indirect-buffer target and no historical write;
- limits inspection to eight submissions per queue;
- correlates releases and waits in one pass, so earlier waiters cannot see later releases;
- recognizes `RELEASE_MEM` but not `WRITE_DATA`; and
- decodes a 32-bit WAIT's poll interval at `packet[6]` as its mask; the mask is `packet[5]`.

The observed `mask=0x19` in that log is therefore diagnostic corruption, not the mask used by
the handler. `CpOpWaitRegMemSized<uint32_t>` at
`D:\Projects\KytyPS5-GTAV\src\graphics\guest_gpu\command_processor\pm4Handlers.cpp:1358-1379`
passes the correct mask.

## 2. WAIT/Release Lifecycle Review

### WAIT_REG_MEM

`CpOpWaitRegMemSized` decodes the packet and calls `CommandProcessor::WaitRegMem` at
`D:\Projects\KytyPS5-GTAV\src\graphics\guest_gpu\graphicsRun.cpp:1015-1039`.
An unsatisfied comparison marks `Pm4SuspendReason::WaitRegMem` and sets `m_suspended`.
`CommandProcessor::ProcessPm4` returns before advancing `cursor.offset_dw` at
`D:\Projects\KytyPS5-GTAV\src\graphics\guest_gpu\graphicsRun.cpp:1890-1897`.
This preserves the WAIT for retry.

### RELEASE_MEM

`CpOpReleaseMem` at
`D:\Projects\KytyPS5-GTAV\src\graphics\guest_gpu\command_processor\pm4Handlers.cpp:1193-1208`
decodes data selector, interrupt selector, address, data, context, and GL2 writeback.
`CommandProcessor::ReleaseMem` at
`D:\Projects\KytyPS5-GTAV\src\graphics\guest_gpu\graphicsRun.cpp:2181-2262` publishes the
label immediately on the CPU, optionally through the direct-memory backing alias. An interrupt
is deferred to the host scheduler tick, but the label write is not. The slice is submitted only
when `GuestGpu::Process` later calls `BufferFlush`.

This ordering is safe for command-processor consumers only because all host GPU work uses one
Vulkan queue and the producer slice is flushed before another queue is selected. It is not a
faithful EOP guarantee for a guest CPU consumer: the guest can observe the label before the host
GPU work completes. That can expose stale producer data and is a plausible contributor to the
`f372dca14e2f91f5` data-dependent hang, but it does not explain a label that remains behind.

### WRITE_DATA

`CpOpWriteData` calls `CommandProcessor::WriteData` at
`D:\Projects\KytyPS5-GTAV\src\graphics\guest_gpu\graphicsRun.cpp:1058-1093`.
Every DWORD is written through a volatile pointer. There is no deduplication or publish-once
coalescer in this tree. The prior coalescing hypothesis is refuted.

The volatile read/write pairing is not C++ inter-thread synchronization. Guest CPU access can
race these writes. Aligned 32-bit and 64-bit labels should eventually use `std::atomic_ref` with
release/acquire semantics, while preserving the backing-alias path for watched GPU memory.

### Submission, suspend, requeue, boost, drain, completion

`GuestGpu::Enqueue` at
`D:\Projects\KytyPS5-GTAV\src\graphics\guest_gpu\graphicsRun.cpp:1303-1354` assigns a sequence
and borrows the guest command span. Prefetch copies the root span, but real execution remains a
live borrowed span.

`GuestGpu::ThreadRun` at
`D:\Projects\KytyPS5-GTAV\src\graphics\guest_gpu\graphicsRun.cpp:1364-1719` pops one unblocked
front, processes it, and pushes an incomplete normal front back to the same queue front. It
does not drop a normal suspended submission. A rear out-of-order pick, enabled only by
`KYTY_HOL_UNBLOCK`, is inserted behind the blocked front.

Async module jobs are boosted by job ID in `PipelineCache::GetProgram` at
`D:\Projects\KytyPS5-GTAV\src\graphics\host_gpu\renderer\pipeline\pipelineCache.cpp:1247-1307`.
Async compute remains suspended after the normal budget instead of skipping. Graphics work
waits inline for up to `KYTY_ASYNC_INLINE_MS`; timeout cancels suspension and advances the PM4
packet without recording the draw or dispatch. That is a real semantic skip.

Drain applies only to `SuspendPoint` objects behind a front suspended on an unarmed REWIND at
`D:\Projects\KytyPS5-GTAV\src\graphics\guest_gpu\graphicsRun.cpp:1657-1685`. It does not drain
a command submission carrying a release. The prior broad drain hypothesis is refuted for the
current code.

Completion removes the submission only when its cursor stack is empty. Existing tests prove
nested WAIT resume and semaphore resume. The new deterministic two-queue test proves that a
blocked async queue does not prevent another async queue's `RELEASE_MEM` from running and that
the resumed suffix executes.

## 3. Ranked Root-cause Findings

| Rank | Finding | Confidence | Impact | Smallest correct action |
|---|---|---:|---:|---|
| 1 | The release diagnostic produces false `(NO QUEUED RELEASE)` results and omits the in-flight submission. | Certain | Blocks root-cause identification; can drive a wrong scheduler fix. | Replace it with a two-pass, event-based release ledger before changing scheduling. |
| 2 | “Zero skips” is a false correctness signal. `Program::FindModule` returns a module with a different specialization after a cap, and unresolved selector keys default to null children without incrementing the skip counter. | High | Producer dispatches can run with wrong descriptor semantics, leaving stale counters/lists while diagnostics claim success. | Make mismatch/fallback explicit counters; default correctness mode must not bind a mismatched module or silently empty a selector. |
| 3 | Live command spans and indirect targets can change while a submission is suspended, but only a capped root hash is recorded. | Medium-high | A tail release or chain can be rewritten before retry, making a real producer disappear. | Ledger packet identity at first execution and hash every entered indirect span; log mutations with before/after packet bytes. Do not snapshot production commands until mutation is proven. |
| 4 | EOP label publication precedes host GPU completion and uses non-atomic guest-memory access. | Medium | Guest CPU can consume stale producer data; races are undefined in C++. | Defer label publication to the producer submission tick and use aligned release/acquire atomics. Validate queue progress before adopting. |
| 5 | Bounded inline timeout still advances without the producer and can create the downstream `f372...` hang. | High for behavior, medium for current wall | A compile delay becomes silent data loss. | Treat timeout as a hard diagnostic failure in correctness runs; never advance a producer packet without recording it. |
| 6 | Generic cross-queue requeue drops WAIT or RELEASE. | Low; directly refuted by focused tests | Would be critical if a GTA VI-only path disproves the tests. | Do not rewrite requeue logic without ledger evidence. |
| 7 | `WRITE_DATA` coalesces away repeated publication. | Refuted | None in current tree. | No production change. |
| 8 | Rewind suspend-point drain removes a release command submission. | Low; current drain handles only suspend points | Potential CP-state risk, not observed release loss. | Add a focused rewind-boundary state test; do not use drain as the first wall fix. |

## 4. Concrete Correctness Defects Outside the Wall

### 4.1 Variant caps bind incompatible code

`PipelineCache::Program::FindModule` at
`D:\Projects\KytyPS5-GTAV\src\graphics\host_gpu\renderer\pipeline\pipelineCache.cpp:810-878`
returns the first module after `KYTY_CALLABLE_VARIANTS` or `KYTY_SPEC_VARIANTS` is reached,
even when `candidate.specialization != specialization`. Fresh resource bindings do not repair
SPIR-V that was specialized for a different format, dimension, stride, swizzle, mapping, or
search iteration count.

Smallest fix: remove the incompatible fallback. Cache pressure must be solved by fixing SRT
resolution or by compiling a genuinely generic runtime-decoded path. Until then, exceeding a
cap in correctness mode must stop with the specialization diff and source-read trace.

### 4.2 Empty-selector fallback is a semantic skip

`IndirectEmptyFallbackEnabled` and `MaterializeIndirectDescriptor` at
`D:\Projects\KytyPS5-GTAV\src\graphics\shader\recompiler\ir\passes\ResourceMaterialization.cpp:351-367`
and `:966-986` convert a failed selector read into an empty selection by default. The dispatch
runs and can release its queue gate, but its outputs are wrong.

Smallest fix: default this fallback off. Add a separate `semantic_fallbacks` counter and require
it to be zero at acceptance. If a producer timing issue is proven, synchronize/read back the
selector source rather than substituting null resources.

### 4.3 Nested pointer-table cap regression

The existing `resource_tracking_tests` failure proves that the raised scalar-table row limit
is applied to pointer tables. `MaterializeIndirectDescriptor` chooses
`MaxIndirectScalarTableRows` for every scalar table, then performs nested pointer reads before
the lower candidate cap rejects the expansion.

Exact change: in
`D:\Projects\KytyPS5-GTAV\src\graphics\shader\recompiler\ir\passes\ResourceMaterialization.cpp`
use the large scalar row limit only for flat scalar tables. Pointer tables and any table that
expands children must enforce `MaxIndirectDescriptorProbes` before the first read.

Invariant: an over-cap plan performs zero specialization-memory reads and allocates no child
descriptors.

### 4.4 Atomic image reinterpretation is over-broad

`BuildResourceSpecialization` at
`D:\Projects\KytyPS5-GTAV\src\graphics\shader\recompiler\ir\passes\ResourceMaterialization.cpp:1132-1163`
reinterprets every unsupported atomic format as `R32_UINT`. The existing
`resource_materialization_tests` failure proves this changes signed 8/16-bit atomic eligibility.
The width calculation also divides texel width by four regardless of original bytes per texel,
which is only appropriate for a one-byte format such as the observed format 5 (`k8UInt`).

Smallest fix: whitelist only the captured, validated descriptor/operation combination. Compute
the byte extent with `NumBytesPerElement`, preserve pitch/array geometry, and add execution tests
for first/last word, OOB, signedness, and atomic return value. Reject all other unsupported
formats.

### 4.5 Vertex and indirect-dispatch skips evade the global skip count

`AcquireVertexBuffers` in
`D:\Projects\KytyPS5-GTAV\src\graphics\host_gpu\renderer\renderDraw.cpp:680-715` silently leaves
an invalid binding empty. `RenderExecutor::DispatchIndirect` in
`D:\Projects\KytyPS5-GTAV\src\graphics\host_gpu\renderer\renderCompute.cpp:552-579` silently
drops dimensions above host limits. Neither increments `PipelineSkipCount`.

Smallest fix: add distinct correctness counters (`invalid_vertex_binding`,
`invalid_indirect_dimensions`, `semantic_fallbacks`) and require all to be zero. Keep the host
safety checks, but do not call a run correct when they fire.

### 4.6 Watchdog configuration documentation and code disagree

`Gta6WatchdogTolerance` in
`D:\Projects\KytyPS5-GTAV\src\loader\runtimeLinker.cpp:74-86` maps
`KYTY_GTA6_WATCHDOG_COUNT=0` to 30. Existing documentation says zero disables the patch.

Smallest fix: define zero as “do not patch” and log the effective mode once, or update every
operator document if 30 is intentionally retained.

### 4.7 Driver cache replacement is not robust on Windows

`PipelineCache::WriteDriverCache` at
`D:\Projects\KytyPS5-GTAV\src\graphics\host_gpu\renderer\pipeline\pipelineCache.cpp:1853-1873`
writes a temporary file then calls `std::filesystem::rename` over an existing destination. On
Windows this can fail instead of replacing the existing cache. The current shader-store test
removes the destination before subsequent saves, so it does not cover replacement.

Smallest fix: use an atomic replace operation supported on Windows, retain the old file on
failure, and add a test that replaces an existing valid cache twice.

### 4.8 Async diagnostics are inaccurate with multiple workers

`AsyncCompiler` exposes one `m_running_kind`, key, and timestamp for up to 16 workers at
`D:\Projects\KytyPS5-GTAV\src\graphics\host_gpu\renderer\pipeline\pipelineCache.cpp:638-666`.
Workers overwrite each other's fields. This can falsely name the job blocking a queue.

Smallest fix: one running slot per worker, with worker ID, job ID, queue age, and elapsed time.

## 5. Secondary Open Issues

### Callable-module persistence and adoption

Callable modules are intentionally not stored at
`D:\Projects\KytyPS5-GTAV\src\graphics\host_gpu\renderer\pipeline\pipelineCache.cpp:1098-1103`.
Persisting only SPIR-V is insufficient because warm lookup must reconstruct and refresh the live
call source before comparing function code.

The new record must include:

- caller code and `back_code`;
- stage, wave size, shader hash, user-data base, and user-data count;
- compute input static state needed by `PrepareCallTargets`;
- the resource-plan schema version; and
- a flag that the module has calls.

On load, bounds-check these fields, call `PrepareShaderSource`, and treat
`D:\Projects\KytyPS5-GTAV\src\graphics\shader\recompiler\ShaderCalls.cpp:77` as a recoverable
unsupported source, not a process abort. Adopt a stored callable module only after current call
targets, function bytes, specialization, and push-data window match its record.

### Warm shader-store integrity

Torn-tail handling is already implemented at
`D:\Projects\KytyPS5-GTAV\src\graphics\host_gpu\renderer\pipeline\pipelineSerialization.cpp:140-170`
and covered by `CheckShaderStore` at
`D:\Projects\KytyPS5-GTAV\tests\ShaderRecompilerComputeTests.cpp:51315-51509`.

The focused test reached cold creation and then crashed in the Vulkan driver during the warm
restart. This is unresolved. Required next evidence is a repeat after a clean reboot, Vulkan
validation, and record-by-record module ID logging. Do not label every aborted store corrupt;
first distinguish malformed record, valid SPIR-V rejected by the driver, stale driver cache,
and driver instability.

Compatibility policy:

- Add an explicit store magic and schema version to `StoreHeader`.
- Keep executable build stamp, SPIR-V profile, device limits, and all code-generation gates in
  the compatibility key.
- A header mismatch starts a new store; no in-place cross-schema migration is required.
- A valid header plus damaged tail truncates to the last verified frame.
- A semantic record failure truncates at that record and logs record type, byte offset, sizes,
  and checksum status.
- Preserve the old file until the replacement header is durably flushed.

### APR paths

`ResolveOnePath` at `D:\Projects\KytyPS5-GTAV\src\libs\libAmpr.cpp:142-213` resolves only paths
mounted by `GetRealFilename`. The retained deep-run stdout/stderr inspected in this investigation
does not contain the claimed 2,493 missing-path lines, so that count is not independently
validated.

Add aggregated diagnostics: normalized path, call count, first/last time, whether an ID was
returned, whether a read command later referenced it, requested byte range, and downstream
result. Missing probes that are never read are benign. Implement RPF9 TOC decoding only if a
missing path is later read and blocks progress after GPU correctness gates pass.

### Descriptor/SRT drift

The current variant caps hide rather than solve drift. For each changed specialization, log the
resource-plan source, all specialization read ranges, a content hash, descriptor DWORDs, decoded
fields, writer tick, and whether bytes came from clean backing or GPU readback. Compare two
consecutive dispatches of the same key.

Pass condition: a specialization changes only when a source range's bytes changed and the
decoded descriptor remains valid for that use. A float-looking payload in a descriptor slot is
a hard failure, not a reason to reuse the first module.

### Hanging shader `f372dca14e2f91f5`

First determine whether `f372dca14e2f91f5` is a guest shader hash or a compiled module ID by
running with `KYTY_SHADER_ID_LOG=1`. `KYTY_DISPATCH_DUMP_ID` expects a compiled module ID.

Capture the dispatch's group counts, module ID, guest hash, specialization fingerprint, every
buffer descriptor, first 32 bytes, specialization read set, producer submission/tick, and the
last writer. Re-run once with `KYTY_FLUSH_DISPATCHES=1` to isolate the first unsignaled host tick.

Pass condition: the same inputs complete repeatedly under flush isolation. If data changes,
trace the producer. If identical valid data still hangs, reduce the shader and inspect control
flow/SPIR-V. Never solve this by skipping the dispatch or clamping valid work.

## 6. Ordered Implementation Phases

### Phase 0: Preserve a baseline

Record `git -C "D:\Projects\KytyPS5-GTAV" status --short`, emulator hash, GPU driver version,
cache hashes, and one cold/warm run pair. Do not delete the only reproducing cache; copy it to an
absolute timestamped backup under
`E:\Games\PS5\GTA6-Kyty-run\_PipelineCache\bringup-baselines`.

Bisection point: `16513317` plus the test/document changes from this investigation.

### Phase 1: Release ledger, no behavior change

Change only
`D:\Projects\KytyPS5-GTAV\src\graphics\guest_gpu\graphicsRun.cpp`,
`D:\Projects\KytyPS5-GTAV\src\graphics\guest_gpu\graphicsRun.h`, and
`D:\Projects\KytyPS5-GTAV\src\graphics\guest_gpu\command_processor\commandProcessor.h`.

Assign every submission a stable state: queued, selected/in-flight, suspended with reason and
cursor, requeued, completed, or drained. Record every entered root/indirect span and packet
identity. Record WAIT observations and both `RELEASE_MEM` and memory-destination `WRITE_DATA`
writes as `(address, width, value, queue, sequence, span, offset, state, host tick, timestamp)`.
Keep a bounded history by relevant label address.

At stall, collect all events first and correlate second. Include the in-flight submission and
root buffers with empty stacks. Print expected comparison using the correct width/mask.

Pass: the existing queue tests pass unchanged; diagnostics do not alter queue order; a synthetic
trace with the writer visited after the waiter still identifies it. Removal criterion: reduce
the ledger to low-cost counters after three consecutive acceptance runs identify no new missing
edge.

### Phase 2: Eliminate false correctness

Default `KYTY_INDIRECT_EMPTY_FALLBACK` off. Remove incompatible module fallback at variant cap.
Add complete semantic-fallback counters. Make an inline dependency timeout fatal in correctness
mode while retaining a separately named performance experiment.

Pass: all shader resource tests pass; game runs report zero dispatch skips, zero draw skips,
zero semantic fallbacks, zero invalid descriptors, and zero dependency timeouts.

Rollback: each behavior change is separate. If loading regresses, use the new trace to fix the
producer/readback dependency instead of restoring silent substitution.

### Phase 3: Fix proven materialization regressions

Fix pointer-table cap enforcement first, then narrow atomic reinterpretation. Add exact tests for
the observed GTA VI format 5 descriptor and reject unrelated formats.

Pass: `D:\Projects\KytyPS5-GTAV\_Build\gta6\resource_materialization_tests.exe` and `D:\Projects\KytyPS5-GTAV\_Build\gta6\resource_tracking_tests.exe` both return zero,
and focused GPU formatted-store/atomic selectors pass.

Bisection point: one change for pointer caps, one for atomic views.

### Phase 4: Resolve label ordering and memory model

Use the Phase 1 ledger to decide whether label writes must be tied to host completion. Implement
a scheduler completion callback for EOP labels, carrying a stable value copy and submission
tick. Use `std::atomic_ref` for aligned guest CPU-visible label access. Preserve backing alias
writes and prove that waiter retries continue while callbacks execute.

Pass: cross-queue test with a deliberately delayed producer does not publish early; CPU consumer
sees producer bytes before label; no deadlock occurs with all compute queues waiting.

Rollback: retain a gate for the old immediate publication for one bisection cycle only; remove it
after cold and warm acceptance.

### Phase 5: Command-span lifetime proof

Hash every executed indirect span at entry and retry. If mutation is observed, identify the guest
ownership boundary. Prefer pinning/copying only the active submission's fetched packet stream,
not all command memory. Preserve intentional rewind/jump patch updates through explicit patch
epochs.

Pass: no unclassified mutation; intentional rewind patch is recognized; a tail release cannot
disappear between suspend and retry.

### Phase 6: Shader-store and callable persistence

Add explicit versioning and robust replacement first. Make the existing warm-store selector pass
twice after a clean reboot. Then add callable records and guarded adoption.

Pass: cold, warm, torn-tail, damaged-record, stale-header, existing-destination replacement, and
callable-adoption tests all pass. A warm game run performs no callable recompile for unchanged
inputs and no stale adoption for changed function bytes.

### Phase 7: SRT drift and `f372...`

Remove variant caps from the diagnostic run. Trace the first invalid transition and its producer.
Fix the source plan or synchronization. Re-run the isolated hanging shader with identical inputs.

Pass: specialization count stabilizes because inputs are stable, not because a cap returns wrong
code; `f372...` completes repeatedly with no TDR.

### Phase 8: APR only if demanded by evidence

Run at depth with aggregate APR diagnostics. Implement RPF9 only for paths that are actually read
and whose failure remains on the critical path after GPU fixes.

Pass: every required APR read returns exact bytes and size; probe-only misses may remain with a
documented allowlist.

## 7. Exact Verification Commands

Build without filtering the running build:

```powershell
. "C:\Users\Risky Biz\AppData\Local\KytyTools\kyty-env.ps1"
cmake --build "D:\Projects\KytyPS5-GTAV\_Build\gta6" --target shader_recompiler_compute_tests agc_tests resource_materialization_tests resource_tracking_tests kyty_emulator --parallel 20
```

If configuration regenerated, restore the OpenXR RC wrapper in
`D:\Projects\KytyPS5-GTAV\_Build\gta6\CMakeFiles\rules.ninja` before building and verify the
`DEP_FILE` edge in `D:\Projects\KytyPS5-GTAV\_Build\gta6\build.ninja`.

Focused tests:

```powershell
& "D:\Projects\KytyPS5-GTAV\_Build\gta6\agc_tests.exe"
& "D:\Projects\KytyPS5-GTAV\_Build\gta6\resource_materialization_tests.exe"
& "D:\Projects\KytyPS5-GTAV\_Build\gta6\resource_tracking_tests.exe"
& "D:\Projects\KytyPS5-GTAV\_Build\gta6\shader_recompiler_compute_tests.exe" --pm4-wait-only
& "D:\Projects\KytyPS5-GTAV\_Build\gta6\shader_recompiler_compute_tests.exe" --cross-queue-release-only
& "D:\Projects\KytyPS5-GTAV\_Build\gta6\shader_recompiler_compute_tests.exe" --shader-cache-only
& "D:\Projects\KytyPS5-GTAV\_Build\gta6\shader_recompiler_compute_tests.exe" --indirect-buffer-only
```

Pass: every process exits zero. The shader-cache selector must complete cold and all internal warm,
torn, damaged, and stale cycles without a host exception.

Correctness game run:

```powershell
$env:KYTY_ASYNC_MODULE='1'
$env:KYTY_PREFETCH='1'
$env:KYTY_ASYNC_WORKERS='8'
$env:KYTY_STALL_TOPOLOGY='1'
$env:KYTY_GPU_WATCHDOG='1'
$env:KYTY_PROGKEY_STATS='1'
$env:KYTY_SHADER_ID_LOG='1'
$env:KYTY_INDIRECT_EMPTY_FALLBACK='0'
$env:KYTY_CALLABLE_VARIANTS='0'
$env:KYTY_SPEC_VARIANTS='0'
powershell -NoProfile -ExecutionPolicy Bypass -File "D:\Projects\KytyPS5-GTAV\contrib\gta6\Test-GTA6.ps1" -TimeoutMin 20 -AutoCrossRepeat 240
```

For implementation, define zero variant caps as “unlimited”; current code does not provide that
meaning, so do not run this command until Phase 2 changes the parser.

Pass: loading exits; flips continue; no label remains unsatisfied without a ledger owner; no
skip/fallback/timeout counters increment; no host exception, device loss, or TDR occurs.

## 8. Risk Controls and Rollback

- One phase per commit when implementation begins; no combined queue, shader, and store commit.
- Keep correctness gates default-on during validation. Performance gates may be reintroduced only
  after equivalent output is proven.
- Never enable `KYTY_HOL_UNBLOCK` as a root fix. It applies only a few base packets and executes a
  later same-queue submission out of order, which can violate full CP state and resource order.
- Never accept loading-screen exit if any semantic fallback counter is nonzero.
- Preserve the reproducing cache and log set before schema changes.
- If a driver TDR occurs, stop game testing and reboot before the next hardware run.
- Never pipe a running build through a filtering command.

## 9. Final Acceptance Criteria

All criteria are required:

1. Loading-screen exit on three consecutive cold starts and three consecutive warm starts.
2. At least 60 minutes of sustained gameplay per accepted cold/warm pair.
3. Flips continue with bounded `last_flip_age`; no queue remains blocked without an identified,
   progressing producer.
4. Zero shader dispatch skips, draw skips, semantic fallbacks, invalid vertex bindings, invalid
   indirect dimensions, specialization substitutions, and dependency timeouts.
5. Zero deadlocks, guest watchdog aborts, device losses, driver TDRs, and host exceptions.
6. Warm store survives normal exit, force termination at record boundaries, a torn final frame,
   checksum damage, and existing destination replacement.
7. Callable warm adoption recompiles only when caller/callee bytes or specialization change.
8. `f372dca14e2f91f5` completes repeatedly under isolated dispatch flushing and normal batching.
9. APR critical reads are all served; unresolved probe-only paths are classified and allowlisted.
10. All focused tests above and the repository's relevant CTest entries pass.

## 10. Completeness Matrix

| Issue | Evidence | Planned solution | Test | Acceptance gate |
|---|---|---|---|---|
| Cross-queue counter stall | Retained deep log shows lagging labels; missing producer claim invalid | Phase 1 ledger, then evidence-specific fix | PM4 WAIT and cross-queue selectors plus game ledger replay | Loading exits with no ownerless wait |
| Async suspend/requeue | Cursor advances only after non-suspended handler; focused tests pass | Preserve logic unless ledger disproves | `--pm4-wait-only`, `--cross-queue-release-only` | No dropped/replayed packet |
| WRITE_DATA coalescing | No coalescer exists | No change | WAIT resume writes visible suffix once | Remains refuted |
| Release visibility/order | Immediate CPU publication before host completion | Tick-bound callback and atomic memory order | Delayed producer/CPU consumer integration test | Data visible before label, no deadlock |
| Rewind drain | Only suspend points drain | Add state-boundary coverage | Rewind selector plus new CP-state test | No state loss or release drain |
| Callable persistence | Explicitly disabled; warm reconstruction incomplete | Versioned source metadata and guarded adoption | Callable cold/warm/mutated-callee test | No abort or stale module |
| Torn store | Code truncates; existing test covers it | Retain and version | `--shader-cache-only` | Cold/warm/torn/damaged all pass |
| Warm driver crash | Focused warm restart crashed in driver | Reboot reproduction, validation, record isolation | `--shader-cache-only` twice | Zero host exceptions |
| Driver-cache replacement | Windows rename-over-existing risk | Atomic replace | Existing-destination replacement test | Two successive saves load |
| APR paths | Claimed count not present in retained deep logs | Aggregate critical-use tracing; RPF9 only if needed | Missing probe vs required read fixture; deep run | All critical reads served |
| Descriptor/SRT drift | Specialization diffs and caps in code | Trace source bytes/writers; fix source/sync | Consecutive-dispatch snapshot replay | Changes are byte-justified and valid |
| Variant caps | Wrong specialization can be returned | Remove incompatible fallback | Cap-exhaustion test with distinct formats | No mismatched module bind |
| Empty selector fallback | Default null substitution, no skip count | Default off; synchronize source; count fallback | Unreadable selector test | Zero semantic fallbacks |
| Nested pointer cap | Existing resource-tracking test fails | Enforce child cap before reads | `D:\Projects\KytyPS5-GTAV\_Build\gta6\resource_tracking_tests.exe` | Zero reads on over-cap plan |
| Atomic image format 5 | Broad reinterpretation; existing test fails | Whitelist observed case; byte-correct geometry | `D:\Projects\KytyPS5-GTAV\_Build\gta6\resource_materialization_tests.exe` plus GPU atomic test | Exact return/data/OOB semantics |
| Invalid indirect dimensions | Safety skip is uncounted | Keep guard, add correctness counter, fix producer | Indirect bounds/producer test | Counter zero |
| Invalid vertex binding | Empty binding is uncounted | Count and fix descriptor source | Vertex OOB/invalid descriptor test | Counter zero |
| `f372dca14e2f91f5` | Prior hang attribution; no retained dispatch dump located | Map hash/ID, snapshot inputs, trace producer, isolate | Flush-dispatch replay | Repeated completion, no TDR |
| Watchdog default/zero | Code and documentation disagree | Define and log zero semantics | Configuration unit test | Operator intent matches behavior |
| Wave64 single-lane | Default optimization guarded by IR feature flags | Retain, expand cross-lane classification tests | `--wave64-only` | Bit-exact wave32/wave64 cases |
| Image heap concurrency | Heap lock added; no focused race test | Add multiworker acquire/invalidate stress | Threaded image-heap stress under sanitizer-capable build | No race/deadlock, stable identities |
| Async worker diagnostics | Single running slot overwritten by workers | Per-worker state | Eight-worker deterministic job test | Every running dependency named |

## 11. Investigation Validation Record

Run on 2026-11-29 from `D:\Projects\KytyPS5-GTAV`:

- Four focused targets built successfully after the documented ZArchive cleanup and OpenXR RC
  wrapper restoration.
- `D:\Projects\KytyPS5-GTAV\_Build\gta6\agc_tests.exe`: 17/17 passed.
- `D:\Projects\KytyPS5-GTAV\_Build\gta6\shader_recompiler_compute_tests.exe --pm4-wait-only`:
  passed.
- `D:\Projects\KytyPS5-GTAV\_Build\gta6\shader_recompiler_compute_tests.exe --cross-queue-release-only`:
  passed.
- `D:\Projects\KytyPS5-GTAV\_Build\gta6\resource_materialization_tests.exe`: failed at
  “signed storage conversion changed atomic format eligibility.”
- `D:\Projects\KytyPS5-GTAV\_Build\gta6\resource_tracking_tests.exe`: failed at
  “oversized nested pointer table performed reads before enforcing its candidate cap.”
- `D:\Projects\KytyPS5-GTAV\_Build\gta6\shader_recompiler_compute_tests.exe --shader-cache-only`:
  cold phase passed; warm restart ended in a Vulkan-driver access violation. No warm-store pass is
  claimed.
- No GTA VI game run was launched during this investigation. Hardware-dependent acceptance remains
  unvalidated.

## 12. Implementation Record (2026-11-29)

This section records the autonomous implementation attempt in the current dirty worktree. It does
not supersede any unmet acceptance gate above.

### Phase status

| Phase | Status | Implementation/evidence | Remaining gate |
|---|---|---|---|
| 0 baseline | Complete | Recorded executable/cache hashes, NVIDIA `616.92`, and copied both reproducing cache files to `E:\Games\PS5\GTA6-Kyty-run\_PipelineCache\bringup-baselines\20261129-043824`. | No pre-change cold/warm game pair was run because the retained warm-store crash was already a safety risk. |
| 1 release ledger | Implemented, deterministic core pass | `D:\Projects\KytyPS5-GTAV\src\graphics\guest_gpu\graphicsRun.cpp` and `D:\Projects\KytyPS5-GTAV\src\graphics\guest_gpu\graphicsRun.h` now retain stable sequence/state, roots, entered indirect spans, WAIT observations, RELEASE_MEM/WRITE_DATA history, correct width/mask, two-pass future writers, bounded address history, and active-span byte mutation deltas. `--cross-queue-release-only` passed. | Add a deterministic in-flight snapshot and intentional rewind mutation-epoch fixture before claiming every lifecycle edge is proven. |
| 2 false correctness | Partially complete | Empty selector fallback defaults off; zero variant caps mean unlimited; finite caps abort instead of binding mismatched SPIR-V; dependency timeout aborts unless `KYTY_ALLOW_DEPENDENCY_TIMEOUT_SKIP` is explicitly set; counters cover specialization cap, invalid vertex binding, invalid indirect dimensions, and dependency timeout. Watchdog count zero now disables widening. | Add a counter at the resource-layer origin for every invalid descriptor and explicit semantic-fallback opt-in; expose the aggregate in periodic game diagnostics. |
| 3 materialization | Complete for proven regressions | Nested pointer rows enforce `MaxIndirectDescriptorProbes` before reads; atomic reinterpretation is limited to non-64-bit `k8UInt`, uses byte-correct rounded word extent, and signed/other formats reject. Both resource executables pass. A latent formatted-store test now also rejects unproved format/swizzle drift. | GPU execution-level atomic return/OOB coverage remains to run. |
| 4 label ordering | Implemented, focused pass | RELEASE_MEM immediate labels are tick-bound priority callbacks; aligned labels use release/acquire `std::atomic_ref`; backing aliases are retained. Cross-queue RELEASE_MEM and WRITE_DATA progress passed. | Add a deliberately delayed GPU producer/data-before-label Vulkan test. |
| 5 command lifetime | Partially complete | Every active root/indirect span has a full hash and first-byte mutation evidence; completed entries never dereference expired borrowed memory. Indirect tail release passed. | Rewind/jump patch epochs and suspend-time tail mutation need dedicated deterministic fixtures and classification. |
| 6 shader store | Store hardening complete; callable persistence partial | Added magic/schema, build/device/profile compatibility fields, damaged-tail offset logging, record-level module diagnostics, and `ReplaceFileW`/`MoveFileExW` durable destination replacement. `WriteDriverCache()` now safely ignores an intentionally absent cache. Unsupported callable source reconstruction no longer aborts. | Callable persistence/adoption metadata is not implemented. |
| 7 SRT/f372 | Not complete | Wrong variant-cap substitution is removed and formatted descriptor drift now rejects unproved changes. | Map and capture `f372dca14e2f91f5` during the next GPU 1 game run. |
| 8 APR | Evidence says defer | No RPF9 implementation was added. | Aggregate APR diagnostics are still required once GPU correctness permits a deep run; no actually-read critical missing path has been evidenced. |
| 9 review | Partial | Build completed; `git diff --check` passed; active ledger lifetime, Windows replacement, and null-cache Vulkan boundaries were reviewed and corrected. | Complete the remaining focused GPU tests and concurrency/serialization review. |

### Verification record

| Invocation | Result | Evidence |
|---|---|---|
| Build targets `agc_tests resource_materialization_tests resource_tracking_tests shader_recompiler_compute_tests kyty_emulator` under `D:\Projects\KytyPS5-GTAV\_Build\gta6` | Pass | Direct build completed 93/93 and linked `D:\Projects\KytyPS5-GTAV\_Build\gta6\kyty_emulator.exe`. |
| `D:\Projects\KytyPS5-GTAV\_Build\gta6\resource_materialization_tests.exe` | Pass | `C:\Users\RISKYB~1\AppData\Local\Temp\opencode\resource_materialization_tests-final.log` |
| `D:\Projects\KytyPS5-GTAV\_Build\gta6\resource_tracking_tests.exe` | Pass | `C:\Users\RISKYB~1\AppData\Local\Temp\opencode\resource_tracking_tests-final.log` |
| `D:\Projects\KytyPS5-GTAV\_Build\gta6\shader_recompiler_compute_tests.exe --cross-queue-release-only` | Pass | Console result `CrossQueueReleaseProgress ok`. |
| `D:\Projects\KytyPS5-GTAV\_Build\gta6\shader_recompiler_compute_tests.exe --shader-cache-only` with `KYTY_TEST_GPU=1` | Pass, three consecutive runs | Console run plus `C:\Users\RISKYB~1\AppData\Local\Temp\opencode\shader-cache-gpu1-nullguard-run2.log` and `C:\Users\RISKYB~1\AppData\Local\Temp\opencode\shader-cache-gpu1-nullguard-run3.log`. |
| GTA VI cold/warm/gameplay | Not run | Hardware testing stopped immediately after the driver access violation. |

### Completeness matrix

| Original issue | Implementation | Test/result | Remaining risk |
|---|---|---|---|
| Cross-queue counter stall | Address-indexed lifecycle ledger and two-pass planned/executed writer correlation | Cross-queue selector passed | Real game producer remains unknown until safe hardware run. |
| Async suspend/requeue/in-flight | Stable sequence and selected/suspended/requeued/completed/drained states | Cross-queue suspend/retry passed | Dedicated in-flight snapshot assertion absent. |
| WRITE_DATA producer | Memory-destination writes recorded by address/value/width/packet | Cross-queue WRITE_DATA producer passed | GDS writes intentionally excluded from memory-label history. |
| WAIT mask/width | Handler observation plus fixed 32-bit diagnostic index | 32-bit `0xffffffff` and 64-bit all-ones masks passed | None known. |
| Release visibility/order | Tick completion callback and release/acquire aligned labels | Cross-queue progress passed | GPU data-before-label test blocked. |
| Live span mutation/indirect | Root and entered indirect hashes, bounded before/after bytes, no completed-span dereference | Indirect release passed | Intentional patch epoch taxonomy absent. |
| Wrong specialization fallback | No mismatched return; zero unlimited; finite cap fatal/counted | Build passed | No isolated finite-cap subprocess test yet. |
| Empty selector fallback | Default off | Resource suites passed | Explicit opt-in fallback is not yet globally counted. |
| Dependency timeout skip | Default fatal; separately named experiment retained and counted | Build passed | Timeout subprocess test absent. |
| Invalid vertex/indirect work | Dedicated counters added | Build passed | Counter-zero game acceptance unavailable. |
| Nested pointer cap | Flat-only large scalar limit | Resource tracking passed | None known. |
| Atomic format 5 | Exact unsigned 8-bit case and byte geometry | Resource materialization passed | GPU atomic execution test not rerun. |
| Watchdog zero semantics | Zero now means no patch | Build passed | Configuration unit test absent. |
| Store schema/tail | Magic/schema/device compatibility and tail offset diagnostics | Full selector passed three consecutive GPU 1 runs | Game-scale warm adoption remains to validate. |
| Windows cache replacement | Write-through `ReplaceFileW`/`MoveFileExW`; existing destination retained until success | Replacement assertions passed in the shader-store selector | Game-scale replacement remains to validate. |
| Callable persistence | Unsupported source is recoverable | Build passed | Persistence/adoption itself remains unimplemented. |
| Descriptor/SRT drift | Wrong cap fallback removed; formatted format/swizzle drift rejects | Resource tracking passed | Full writer provenance and `f372...` capture unavailable. |
| APR/RPF9 | No speculative implementation | Not run | Add aggregate diagnostics after GPU blocker. |
| Warm Vulkan crash | `WriteDriverCache()` now returns when `m_driver_cache` is null | Full selector passed three consecutive times on Vulkan device index 1; no TDR/reset | Fixed; retain the selector as regression coverage. |

## 13. Explicit Adapter Validation Record (2026-11-29)

`D:\Projects\KytyPS5-GTAV\tests\ShaderRecompilerComputeTests.cpp` now accepts
`KYTY_TEST_GPU=<Vulkan physical-device index>`. An explicit value must parse completely, be in
range, and satisfy the test feature requirements; it never falls back to another adapter. Every
Vulkan test process prints its selected index, device name, and UUID.

The idle adapter was selected with `KYTY_TEST_GPU=1` and identified as NVIDIA GeForce RTX 5090,
UUID `285dfebd3dbd12100b4c3568ba99b1dc`. The initial rerun is recorded at
`C:\Users\RISKYB~1\AppData\Local\Temp\opencode\shader-cache-gpu1-20261129.log`. It loaded module
records 0 and 1, then faulted at NVIDIA PC `0x00007ff8cb157906` while processing record 2.

Store schema 3 then added an exact XXH3 SPIR-V checksum and unconditional SPIR-V-Tools validation
before `vkCreateShaderModule`. The second GPU 1 run is recorded at
`C:\Users\RISKYB~1\AppData\Local\Temp\opencode\shader-cache-gpu1-schema3-20261129.log`. Records 0,
1, and 2 all passed frame checksum, stored-vs-loaded SPIR-V checksum, and Vulkan 1.3 validation.
Record 2 was vertex module `0x3224965707ca2154`, 212 words, SPIR-V hash
`0x0eab4f10714b432c`; `vkCreateShaderModule` then reproduced the same NVIDIA PC and null write.

No Windows TDR, reset, device-lost event, or global device-health failure occurred. Subsequent call
trace analysis proved that module creation had completed: warm-up then called `WriteDriverCache()`
from `D:\Projects\KytyPS5-GTAV\src\graphics\host_gpu\renderer\pipeline\pipelineSerialization.cpp`
while the test's empty title ID had caused `InitializeDriverCache()` to leave `m_driver_cache` null.
`WriteDriverCache()` unconditionally passed that null handle to `vkGetPipelineCacheData`; NVIDIA's
handle stub dereferenced it. The function now returns immediately for a null cache, protecting the
warm-up, checkpoint, and `Save()` callers.

The complete `--shader-cache-only` selector then passed three consecutive times on explicit Vulkan
device index 1, including duplicate adoption, torn/damaged-tail recovery, stale-store handling, and
existing-destination driver-cache replacement. The redirected evidence is
`C:\Users\RISKYB~1\AppData\Local\Temp\opencode\shader-cache-gpu1-nullguard-run2.log` and
`C:\Users\RISKYB~1\AppData\Local\Temp\opencode\shader-cache-gpu1-nullguard-run3.log`; the first
passing run was observed directly in the console. The former warm-driver blocker is closed.

Additional work completed without another GPU process:

- Aggregate correctness diagnostics now report semantic fallbacks, invalid descriptors, invalid
  vertex bindings, invalid indirect dimensions, specialization caps, and dependency timeouts.
- Async compiler running-job state is per worker; aggregate diagnostics identify the longest-running
  worker instead of allowing workers to overwrite one shared slot.
- APR diagnostics aggregate normalized guest path resolution and successful file-read counts,
  timestamps, requested ranges, bytes returned, IDs, and downstream result. No RPF9 support was
  added because no actually-read missing path has been evidenced.
- `D:\Projects\KytyPS5-GTAV\_Build\gta6\resource_materialization_tests.exe` passed with log
  `C:\Users\RISKYB~1\AppData\Local\Temp\opencode\resource-materialization-final-gpu1-session.log`.
- `D:\Projects\KytyPS5-GTAV\_Build\gta6\resource_tracking_tests.exe` passed with log
  `C:\Users\RISKYB~1\AppData\Local\Temp\opencode\resource-tracking-final-gpu1-session.log`.
- `D:\Projects\KytyPS5-GTAV\_Build\gta6\kyty_emulator.exe` and
  `D:\Projects\KytyPS5-GTAV\_Build\gta6\shader_recompiler_compute_tests.exe` rebuilt successfully.

## 14. GPU 1 Focused Validation and Current Game Blocker (2026-11-29)

All Vulkan selectors below explicitly selected NVIDIA GeForce RTX 5090 Vulkan physical-device
index 1, UUID `285dfebd3dbd12100b4c3568ba99b1dc`:

| Test | Result | Complete log |
|---|---|---|
| `D:\Projects\KytyPS5-GTAV\_Build\gta6\agc_tests.exe` | 17/17 passed | `C:\Users\RISKYB~1\AppData\Local\Temp\opencode\agc-tests-gpu1.log` |
| `D:\Projects\KytyPS5-GTAV\_Build\gta6\shader_recompiler_compute_tests.exe --pm4-wait-only` | Passed | `C:\Users\RISKYB~1\AppData\Local\Temp\opencode\pm4-wait-gpu1.log` |
| `D:\Projects\KytyPS5-GTAV\_Build\gta6\shader_recompiler_compute_tests.exe --cross-queue-release-only` | Passed | `C:\Users\RISKYB~1\AppData\Local\Temp\opencode\cross-queue-release-gpu1.log` |
| `D:\Projects\KytyPS5-GTAV\_Build\gta6\shader_recompiler_compute_tests.exe --indirect-buffer-only` | Passed after narrowing swizzle validation to actually read format components | `C:\Users\RISKYB~1\AppData\Local\Temp\opencode\indirect-buffer-gpu1-fixed.log` |
| `D:\Projects\KytyPS5-GTAV\_Build\gta6\shader_recompiler_compute_tests.exe --wave64-only` | Passed | `C:\Users\RISKYB~1\AppData\Local\Temp\opencode\wave64-gpu1.log` |
| `D:\Projects\KytyPS5-GTAV\_Build\gta6\shader_recompiler_compute_tests.exe --shader-cache-lifecycle-only` | Passed | `C:\Users\RISKYB~1\AppData\Local\Temp\opencode\shader-cache-lifecycle-gpu1.log` |
| `D:\Projects\KytyPS5-GTAV\_Build\gta6\shader_recompiler_compute_tests.exe --buffer-publication-only` | Passed | `C:\Users\RISKYB~1\AppData\Local\Temp\opencode\buffer-publication-gpu1.log` |
| Focused CTest `resource_materialization`, `resource_tracking`, `gta6_cross_queue_release` | Passed after the same swizzle correction | `C:\Users\RISKYB~1\AppData\Local\Temp\opencode\ctest-gta6-focused-gpu1-fixed.log` |

The swizzle regression was caused by comparing all four descriptor selectors for a formatted
resource. Formatted stores ignore destination swizzle, and a one-component load depends only on
`DstSelX`. `D:\Projects\KytyPS5-GTAV\src\graphics\shader\recompiler\ir\passes\ResourceMaterialization.cpp`
now compares only the format components the shader reads while retaining exact format, geometry,
alignment, and OOB validation.

Three GTA VI runs were launched only through
`D:\Projects\KytyPS5-GTAV\contrib\gta6\Test-GTA6.ps1` with
`-ExtraArgs @('--gpu','1')`. The baseline at
`E:\Games\PS5\GTA6-Kyty-run\_PipelineCache\bringup-baselines\20261129-043824` remained untouched.
The 20-minute cold run is `E:\Games\PS5\GTA6-Kyty-run\runs\20261129-070908`; the 12-minute
immediate-label diagnostic run is `E:\Games\PS5\GTA6-Kyty-run\runs\20261129-073133`; and the warm
run is `E:\Games\PS5\GTA6-Kyty-run\runs\20261129-074410`. None reached gameplay. Immediate CPU
publication increased early flips but did not clear the wall, so the diagnostic gate was removed
and deferred EOP publication remains the production behavior.

The current uniquely evidenced wall is earlier than the retained deep-loading wall. The release
ledger shows graphics queue 0 waiting on `0x0000001055c00200` exactly one value behind, for example
`value=0x8e6`, `ref=0x8e7`, with no queued PM4 release for that address. Historical release writes
show the label advancing monotonically through `0x8e6`; root and indirect span hashes are stable,
and every aggregate correctness counter remains zero. Presentation had 569 requests/completions
but only 567 event triggers when the cold run stopped flipping. The guest then supplied no producer
submission for the next flip-paced value.

APR evidence does not justify RPF9 support: successful archive reads have IDs, exact requested
ranges, byte counts, and zero results; missing nested `/app0/./data/...` paths are resolve-only
probes and never reach the APR read-command path. `f372dca14e2f91f5` is not reached in these runs.

Remaining executable action: trace the guest-side owner that should enqueue the next producer for
`0x0000001055c00200`, beginning with the two missing video-out event triggers and guest event
waiters in `E:\Games\PS5\GTA6-Kyty-run\runs\20261129-070908\crash-report.txt`. Do not rewrite PM4
queue ordering or add RPF9 support without that producer evidence.

## 15. Video-out Provenance Correction and Moved Blocker (2026-11-29)

The “two missing video-out triggers” interpretation was disproved. Bounded lifecycle history in
`D:\Projects\KytyPS5-GTAV\src\graphics\presentation\videoOut.cpp` records request ID, group, bus,
buffer index, source, state, and transitions through reserve, prepare, completion, not-due pacing,
presentation/trigger, replacement, and cancellation. At
`E:\Games\PS5\GTA6-Kyty-run\runs\20261129-080826\stdout.log:68`, requests 1565 and 1566 were both
`Ready`; request 1565 was explicitly `not-due`, request 1564 had just been
`presented-triggered`, cancellation was zero, and `last_flip_age=29ms`. Thus
`requests=1566`, `completes=1566`, `flips=1564`, `triggers=1564` is correct: completion means GPU
preparation is ready, while a flip event is delivered only when vblank pacing presents it.

`D:\Projects\KytyPS5-GTAV\_Build\gta6\shader_recompiler_compute_tests.exe --flip-rate-only`
now asserts exact request/completion/presentation-trigger parity and an empty lifecycle queue after
delivery. It passed on explicit GPU 1 with log
`C:\Users\RISKYB~1\AppData\Local\Temp\opencode\flip-lifecycle-gpu1-explicit.log`.

The later run `E:\Games\PS5\GTA6-Kyty-run\runs\20261129-081219` progressed to 152 compute shaders
and 7,499 presented flips/triggers. It exposed a real host deadlock: the GPU thread waited in
`CommandScheduler::WaitPriorityOperations`, while a deferred RELEASE_MEM callback wrote directly
to an overlapping GPU-dirty protected range, faulted, and attempted readback from the priority
callback. Symbolized host frames include `BufferCache::ReadMemory`,
`BufferCache::DownloadBufferMemory`, `CommandScheduler::WaitPriorityOperations`, and
`RenderContext::HandleFault`.

The smallest fix is in
`D:\Projects\KytyPS5-GTAV\src\graphics\guest_gpu\graphicsRun.cpp`: a release label overlapping
GPU-dirty producer bytes now completes and reads back that exact range on the GPU thread, then
publishes the label. A non-overlapping label remains a tick-bound deferred callback and uses the
backing alias, avoiding unrelated downloads. Existing `GpuCommandLane` coverage proves overlapping,
adjacent, and clean label behavior; it passed on GPU 1 at
`C:\Users\RISKYB~1\AppData\Local\Temp\opencode\gpu-command-lane-release-label-gpu1.log`.
Cross-queue release also passed at
`C:\Users\RISKYB~1\AppData\Local\Temp\opencode\cross-queue-release-overlap-fix-gpu1.log`.

The post-fix run `E:\Games\PS5\GTA6-Kyty-run\runs\20261129-083425` no longer shows the terminal
host GPU/readback deadlock and reached 145 compute shaders, but the guest watchdog fired at 422
seconds. The current uniquely evidenced blocker is guest dependency event
`dependency@0x100242fa040`: 66 waits, 65 signals, waiter thread 15, wait caller
`0x0000000908481d3e`, last signal caller `0x00000009008de915`, signal thread 7. Presentation and
all correctness counters remain clean. This is now the next producer edge to trace; it is not a
video-out notification loss and must not be bypassed by injecting a signal or widening the
watchdog.

## 16. Dependency Generation Correction and Current Limit (2026-11-29)

The `dependency@0x100242fa040` count difference is also not a missing signal. In
`E:\Games\PS5\GTA6-Kyty-run\runs\20261129-083425\stdout.log`, the first snapshot reports 66 waits
and 65 signals; the later snapshot reports 67 waits and 66 signals. The producer did signal the
66th generation and thread 15 immediately consumed it and entered generation 67. A sibling work
dependency shows the same steady-state `N` waits / `N-1` signals pattern at 99,091/99,090.

Disassembly of guest continuation `0x00000009008de915` from
`E:\Games\PS5\GTA6-Kyty-run\_Dump_guest_image.bin` shows a lock-free ring insertion followed by a
wakeup call: it reserves a slot with `lock cmpxchg`, stores the work-item pointer, publishes the slot
sequence, updates worker accounting, calls the wake routine, and continues at `0x00000009008de915`.
It is a normal work-queue producer, not evidence that event-flag clear/generation semantics lost a
transition. No signal injection or event-flag semantic change is justified.

The bounded video-out lifecycle diagnostics and release-label overlap fix were retained. The GPU 1
flip parity test passes at
`C:\Users\RISKYB~1\AppData\Local\Temp\opencode\flip-lifecycle-gpu1-explicit.log`; overlapping,
adjacent, and clean RELEASE_MEM behavior passes at
`C:\Users\RISKYB~1\AppData\Local\Temp\opencode\gpu-command-lane-release-label-gpu1.log`; and
cross-queue release passes at
`C:\Users\RISKYB~1\AppData\Local\Temp\opencode\cross-queue-release-overlap-fix-gpu1.log`.

The warm run `E:\Games\PS5\GTA6-Kyty-run\runs\20261129-081219` reached 152 compute shaders and
7,499 parity-correct flips/triggers before timing out. The post-overlap-fix run
`E:\Games\PS5\GTA6-Kyty-run\runs\20261129-083425` reached 145 compute shaders and then hit the
guest sentinel at `0x0000000908bd3a40` after 422 seconds. It has no terminal host GPU/readback
deadlock, no video event mismatch, and zero correctness counters. The current limit is therefore
the guest render-heartbeat watchdog after upstream game work stops; the retained diagnostics do not
yet identify a single missing emulator producer. Further work must map the guest heartbeat owner
and the last completed work item rather than treating an actively consumed dependency generation
as missing.

## 17. Heartbeat Ownership, Provenance, and Fresh Runs (2026-11-29)

`D:\Projects\KytyPS5-GTAV\contrib\gta6\find_guest_memory_refs.py` proves that heartbeat
`0x000000090e0e75d0` is a native-clock timestamp, not a counter. The watchdog reads it at
`0x000000090847c38e`, `0x000000090847c431`, and `0x000000090847c4be`, and resets its countdown
whenever the value changes. All six non-watchdog writers store the return from
`0x0000000908f665c0`: `0x0000000901a1d802`, `0x0000000901a1da08`,
`0x00000009021d15d1`, `0x00000009021d168e`, `0x00000009021d17e8`, and
`0x00000009021d197f`. The first pair brackets the render/update routine beginning at
`0x0000000901a1d7f0`; the other four are progress points in the service routine beginning at
`0x00000009021d14a0`. The retained `083425` log predates writer provenance, so it cannot prove
which site wrote last.

AGC ledger records now include guest thread, caller, API kind, packet pointer, root command span,
PM4 sequence, indirect spans, waits, releases, and completion state. Fresh runs identify graphics
DCBs as thread 19/caller `0x00000009000b4916` and compute ACBs including caller
`0x0000000908524e80`. Run `20261129-092417` captured graphics sequence 2751 selected with 179
entered spans while queues 17/25/33/41 waited on frame-batch generation `0x630`; its GPU stack was
in `AwaitDependencyDone()`/`PipelineCache::PrepareComputePipeline()`, an active cold compile wait.

Stall output previously printed all 4,096 retained completed indirect submissions and their
wait/write cross-products. It now prints every live submission plus the eight most recent completed
submissions. A separate deterministic failure showed that one bounded formatted-store table could
mix `k32UInt` and `k32Float` candidates. Materialization now enforces one table-local format while
continuing to ignore destination swizzle for store-only resources. The new format/stride checks
pass, but the full resource-tracking executable still fails later because one unproved
induction/indexed-byte-offset construction is accepted; no pass is claimed.

| Run | Result |
|---|---|
| `E:\Games\PS5\GTA6-Kyty-run\runs\20261129-091551` | VS83/PS91/CS326; active compile wait; pre-bound ledger produced 338,862 lines; `0xCFFFFFFF`. |
| `E:\Games\PS5\GTA6-Kyty-run\runs\20261129-092417` | VS84/PS96/CS396 at 480 s; zero correctness counters; `0xCFFFFFFF`. |
| `E:\Games\PS5\GTA6-Kyty-run\runs\20261129-093302` | Warm, 2,144 parity-correct flips; clean exit 0; no gameplay. |
| `E:\Games\PS5\GTA6-Kyty-run\runs\20261129-093704` | Warm, no topology; post-title `0xCFFFFFFF`; no exception record. |
| `E:\Games\PS5\GTA6-Kyty-run\runs\20261129-094024` | No driver-cache save; same result, disproving save as cause. |
| `E:\Games\PS5\GTA6-Kyty-run\runs\20261129-094450` | Exit hooks added; same result without a guest exit call. |
| `E:\Games\PS5\GTA6-Kyty-run\runs\20261129-094539` | Graphics-debug isolation progressed to VS12/PS19/CS50 and clean debug completion. |
| `E:\Games\PS5\GTA6-Kyty-run\runs\20261129-094840` | Shader store and driver-cache save disabled; same post-title status. |

GPU 1 UUID `285dfebd-3dbd-1210-0b4c-3568ba99b1dc`: AGC 17/17, resource materialization,
PM4 wait, and cross-queue release pass. Resource tracking fails at the later proof case described
above. The broad GPU-command-lane fixture still
reaches an older graphics interrupt assertion that assumes immediate label publication and is not
claimed passing. Gameplay was not reached. The post-title `0xCFFFFFFF` has no emulator exception,
guest exit-export call, or Windows 4101/14 reset event and is avoided by graphics-debug mode; that
is not enough evidence to classify it as an external blocker.

## 18. Upstream/Fork Shader Attribution Execution (2026-11-29)

The phase-attribution subset of ViniciusDean `16f6f9b195cec67864dab3aa76a456f634d97003`
was manually adapted to the local multi-worker architecture. `KYTY_SHADER_ATTRIBUTION=1` enables it;
`KYTY_SHADER_ATTRIBUTION_MS` defaults to 100 ms, and output is capped at 4,096 records. Each
`SHADER_ATTR` record carries program/module key, specialization and resource-plan fingerprints,
stage, worker, queued/running/completed state, speculative/required provenance, queue, translation,
IR/pass, SPIR-V emission, `vkCreateShaderModule`, pipeline and total dependency time, words,
callable/store status, resolved jump-table/target count and fallback, guarded-load count,
selection-merge/Phi density, and Wave64 mode. The deterministic selector
`D:\Projects\KytyPS5-GTAV\_Build\gta6\shader_recompiler_compute_tests.exe --shader-attribution-only`
passes; log: `C:\Users\RISKYB~1\AppData\Local\Temp\opencode\shader-attribution-upstream-plan-final.log`.

The cache before the experiment was preserved at
`E:\Games\PS5\GTA6-Kyty-run\_PipelineCache\bringup-baselines\20261129-upstream-plan-pre-cold`.
The original `E:\Games\PS5\GTA6-Kyty-run\_PipelineCache\bringup-baselines\20261129-043824`
was not changed. Final-build captures used explicit `--gpu 1` through
`D:\Projects\KytyPS5-GTAV\contrib\gta6\Test-GTA6.ps1`:

| Run | Cache/result | Objective attribution |
|---|---|---|
| `E:\Games\PS5\GTA6-Kyty-run\runs\20261129-104621` | Cold cache; clean guest exit 0 at 105 s; VS86/PS104/CS358/GS6; no gameplay. The requested 10-minute duration was impossible because the title exited normally. | Largest individual modules included `055fccb4f4a3e6f5` (172,931 words, 1,626 ms pipeline), `65d95f5537ed2638` (455,896 words, 437 ms translation), `e031a96c0f46c064` (401,324 words, 371 ms translation), and `21214b48a86d7fd2` (829,704 words, 219 ms translation/76 ms pipeline). |
| `E:\Games\PS5\GTA6-Kyty-run\runs\20261129-104815` | Warm, same executable/settings; reached the 601 s harness boundary, VS28/PS316/CS1616/GS20; no gameplay or recorded fault. | Cumulative critical path is queue dominated: `6b9b828b7839bce1` 188 jobs/5,201,746 ms total wait/5,170,194 ms queue; `f961da553770ac00` 113/2,136,793/2,118,483; `7fac7b0bddae63f0` 75/1,908,667/1,901,021; `3f97a6871acd6fda` 90/1,809,279/1,799,114; `f372dca14e2f91f5` 165/1,638,860/1,552,115. These are speculative compute-pipeline variants, not giant module translation. The largest execution-required module was `f372d3a2c0cf514a`: 495,625 words, 568 ms translation, 45 ms IR, 71 ms emission, 1 ms module creation, 845 guarded loads, 1,361 selection merges and 6,278 Phi nodes. |

No captured attribution record had a resolved jump table (`jump_tables=0`), so PR #1978 was not
applicable and no structurization code was ported or A/B claimed. PR #1977 is shape-applicable to
some large modules, but not to the dominant cumulative phase: queue delay from speculative pipeline
variants exceeds translation/emission by orders of magnitude. Because #1977 speculates memory reads
and the captured dominant problem is scheduling/provenance, it was not ported and no fabricated A/B
number is reported. The evidence instead makes stale speculative specialization/pipeline suppression
from ViniciusDean `3f68a2830c820436726a8399344f315a145d2021` the next experiment; it was not rushed into
this run without the required GPU-written provenance plumbing. Exact execution jobs were not
materially queued in the cold capture, so GPU-thread stealing from `ff53d199962daf3a8405c9c54dc9a1781d0ffe31`
was not implemented.

The harness now preserves `timeout` after its own `Stop-Process` rather than replacing it with
`0xCFFFFFFF`. The stale graphics interrupt test was updated for deferred label publication. The
original bounded formatted-store induction/indexed-byte-offset assertion now distinguishes strict
finite proof from the safe runtime-decoded indirect-buffer path. Homogeneous runtime descriptor
tables validate format/stride/swizzle table-locally, and oversized affine descriptor tables receive
a no-read preflight.

Final verification is not accepted. `resource_materialization_tests.exe` and
`--shader-attribution-only` pass, and `git diff --check` passes. Full resource tracking reaches a
later packed-material selector failure at
`C:\Users\RISKYB~1\AppData\Local\Temp\opencode\resource-tracking-final-attempt2.log`.
The broad GPU-command-lane selector advances beyond the old immediate-publication assertions but
then faults in its storage-readback fixture; evidence is
`C:\Users\RISKYB~1\AppData\Local\Temp\opencode\gpu-command-lane-upstream-plan-final.log`.
These are local test blockers, not external blockers. No #1978/#1977 lowering or speculative queue
policy change is retained, and gameplay was not reached.

## 19. Provenance Suppression and Queue-Coalescing Follow-up (2026-11-29)

The conditional follow-up from ViniciusDean
`3f68a2830c820436726a8399344f315a145d2021` is implemented without its GTA V layout floors or
title constants. `BufferCache` now mirrors exact GPU-dirty byte ranges behind a thread-safe
provenance lock and monotonically increasing generation. `LibKernel::Memory::MayBeGpuWritten`
exposes that exact query to speculative shader materialization. A speculative SRT/descriptor read
records the exact unstable range and declines module compilation before SPIR-V/module/pipeline work;
execution uses the existing authoritative GPU-thread readback path and is never suppressed.
Adjacent bytes do not match. RELEASE_MEM/readback removes the exact dirty range and makes it
eligible again.

The same investigation proved a second queue defect. When execution encountered a still-running
speculative `ProgramKey`, the old path erased its slot and posted an execution duplicate while the
old job continued and immediately chained a compute pipeline. Prefetch also posted pipelines for
already-cached modules before execution validated their specialization. The retained default-on
`KYTY_STABLE_SPECULATION` policy now keeps one owner until validation, compares the full
specialization/resource plan before adoption, and creates a compute pipeline only after execution
adopts or requests the module. `KYTY_STABLE_SPECULATION=0` exists only for the measured A/B.
No incompatible specialization is coalesced.

Deterministic coverage is in
`D:\Projects\KytyPS5-GTAV\tests\ShaderRecompilerComputeTests.cpp`: exact overlapping, adjacent,
clean and post-readback provenance on GPU 1; deferred label lifetime; stable/unstable/changed
specialization adoption; and execution-required worker accounting. The full broad selector passes at
`C:\Users\RISKYB~1\AppData\Local\Temp\opencode\gpu-command-lane-lifetime-fixed.log`.
The storage-readback crash was a test-owned lifetime bug: a stack label left scope while deferred
RELEASE_MEM still held its address. The label now lives through priority completion and the test no
longer assumes immediate publication.

The resource regression was a production/test architecture mismatch. GPU-indexed packed formatted
stores now intentionally use the strict runtime-decoded `IndirectBuffer` path, so the host performs
zero mutable candidate reads. The old test incorrectly required three finite-specialization reads.
It now requires explicit `IndirectBuffer`, no planning-only descriptor reads, and no accidental
finite candidate root. Raw affine tables still receive a no-read candidate-cap preflight. Full
resource tracking passes at
`C:\Users\RISKYB~1\AppData\Local\Temp\opencode\resource-tracking-runtime-paths.log`.

Final A/B used executable SHA-256
`4873857F2F2CBF82392FB1F7CF477973C564EE53CAC034E47DF410D6D72D4FCB`, explicit GPU 1, and the
identical restored cache
`E:\Games\PS5\GTA6-Kyty-run\_PipelineCache\bringup-baselines\20261129-provenance-ab3-start`:

| Metric | Disabled `20261129-122014` | Retained `20261129-123049` |
|---|---:|---:|
| Wall/result | 603 s timeout | 603 s timeout |
| Speculative attribution records | 1,865 | 78 |
| Speculative pipeline records | 1,744 | 0 |
| Required attribution records / cumulative wait | 1,559 / 404,341 ms | 1,329 / 405,384 ms |
| Speculation posted/started/completed | 183 / 176 / 175 | 144 / 144 / 144 |
| Discarded/deferred/adopted | 21 / 0 / 145 | 20 / 0 / 122 |
| Final shaders | VS131 PS533 CS2749 GS164 | VS116 PS464 CS2655 GS96 |
| Flip/event parity | 1380/1380/1380/1380 | 1668/1668/1668/1668 |
| Correctness/skip counters | all zero | all zero |

Target-key cumulative `(jobs, queue_ms, wait_ms)` changed as follows:

| Key | Disabled | Retained |
|---|---:|---:|
| `6b9b828b7839bce1` | 260, 1,636,269, 1,686,629 | 0, 0, 0 |
| `f961da553770ac00` | 278, 2,138,651, 2,188,068 | 0, 0, 0 |
| `7fac7b0bddae63f0` | 48, 523,758, 528,744 | 0, 0, 0 |
| `3f97a6871acd6fda` | 92, 502,084, 512,115 | 1, 7, 80 |
| `f372dca14e2f91f5` | 129, 473,386, 545,621 | 3, 22, 114 |

The higher disabled shader count is not accepted as deeper work because 1,744 records were
speculative pipelines. The retained run completed 288 more parity-correct flips and reduced those
five keys from 5,274,148 queue ms to 29 ms. A separate retained 20-minute run,
`E:\Games\PS5\GTA6-Kyty-run\runs\20261129-115813`, continued deterministically to
VS132/PS579/CS2558/GS190 before harness timeout, with zero correctness counters and no host fault.
Loading did not exit. The remaining evidenced wall is guest work/presentation starvation after
periods of correct deeper execution, not speculative pipeline queue saturation.

After narrowing homogeneous format/stride enforcement to formatted writes and updating the GPU
execution fixture for the runtime-decoded formatted-store path, final executable
`E17ADE18DBA8FEEF1A85F08CEAB91DAC36042BEB659FAEB3C3F42CAC8D5462F6` completed the retained
10-minute run `E:\Games\PS5\GTA6-Kyty-run\runs\20261129-124837`: timeout classification at 603 s,
VS121/PS499/CS2591/GS122, speculation 147 posted/started/completed, 20 discarded, zero deferred in
this capture, 121 adopted, and exact 1410/1410/1410/1410 request/completion/flip/trigger parity.
All correctness counters remained zero and no host exception/device loss occurred. The complete
indirect-buffer GPU selector passes at
`C:\Users\RISKYB~1\AppData\Local\Temp\opencode\indirect-buffer-provenance-fixed3.log`.

## 20. Warm Restore Stabilization and First Absent Producer (2026-11-29)

Parallel record restoration cut the 436.1 MB shader-store adoption from more than 14 minutes to
48-65 seconds. A validated driver cache makes eager creation of stored pipelines unnecessary:
compute pipelines were already lazy, and stored graphics pipelines are now also created on first
use. Their keys remain in the map, so runtime creation does not append duplicate store records.
This also avoids the serialized 1,032-pipeline warm-up that consumed the full run
`20261129-155013`.

Twelve simultaneous large `vkCreateShaderModule` calls were not deterministic on this driver.
`20261129-162310` exited during restore near record 1,043, and another run remained in restore for
the full harness window. Store record restoration is therefore capped at four workers while cold
pipeline compilation keeps its existing worker count. The shader-store selector passes on explicit
GPU 1 with four restore workers. The exact dependency timeout remains fatal rather than skipping
work, but its default is now 240 seconds: `20261129-161947` proved that a required first-use compute
pipeline can exceed the old 30-second budget. This remains below the guest's 300-second watchdog
and does not advance an incomplete dispatch.

`KYTY_PROGRESS_TIMELINE` now reads heartbeat `0x000000090e0e75d0` through a loader-validated image
range rather than managed-memory backing. Disassembly confirms it is a native-clock timestamp; the
guest watchdog deliberately faults at `0x0000000908bd3a40` after 300 unchanged one-second samples.
Smoke run `20261129-161425` restored in 50,036 ms, reached 5,780 exact completions/triggers, and
showed the heartbeat changing through ordinary compile bursts.

Final binary SHA-256
`D016340A9CBC42F85B39E63D03CACBCB96422AFD0C87915D4615D9829D4FB7EE` ran on GPU 1 in
`E:\Games\PS5\GTA6-Kyty-run\runs\20261129-162514`. Restore completed in 88,943 ms. The run reached
1,549 requests before upstream guest work stopped. At the first 20-second snapshot the host GPU was
idle with zero submissions, zero commands, zero compiles, no dependency timeout, no skip or
correctness counter, and exact completed presentation state. The heartbeat stopped with the
submission producer and the guest watchdog later fired around 496 seconds. This rules out a queued
host GPU dependency or pipeline backlog as the first stopped subsystem. The remaining task is to
identify why the guest render/update or service writer stops scheduling work; gameplay remains
unreached.

## 21. Idle-Transition Ring Instrumentation and Bounded Capture Attempt (2026-11-29)

This section records the bounded plan executed after section 20: static mapping, a
behavior-neutral 64-entry transition ring with loader thunks on the six heartbeat stores, a
deterministic instrumentation test, and one capped game run. Nothing was committed or pushed.

### Static mapping (no build, no run)

- Heartbeat `0x000000090e0e75d0` holds `sceKernelReadTsc` (import stub `0x908f665c0` resolves to
  `Libs::LibKernel::KernelReadTsc`). An independent displacement scan over the dumped image finds
  ten direct stores:   the six known writers plus four watchdog self-stores at `0x90847c30d`,
  `0x90847c324`, `0x90847c486`, `0x90847c49f` (`0x90847c4be` is its read). Those four run only in
  the watchdog's reset branches (over-long sleep or flag), which is why they do not mask a stall.
- Frame tick `0x901a1d7f0` stores at `0x901a1d802` (+0x12) and `0x901a1da08` (+0x218), each directly
  behind `call ReadTsc`. Its callers are `0x901a1e599` in `0x901a1e520`, `0x906f65253` in
  `0x906f64750` and `0x906f70b41` in `0x906f705e0`; all three share the shape
  `call 0x901203ff0; call 0x901959330; <input>; call 0x901a1d7f0; call/jmp 0x9002eda50`.
  `0x901a1e520` is called from main loop `0x90113c130` at `0x90113d221` and `0x90113d797` and
  tail-jumped from `0x905309475` and `0x90530a9e7`. `0x906f64750` is registered as callback
  `[0x90e6b6ff0]` by `0x908bd0fc0`, the function that also creates the flusher thread.
- Service pump `0x9021d14a0(mode)` (60+ call sites): stores at `0x9021d15d1` (detailed path),
  `0x9021d168e` (state != 1 / mode == 1 path), `0x9021d17e8` (poll loop
  `0x9021d17a0`-`0x9021d1853`: `Usleep(n*1000)` via `0x908f670e0`, then re-test
  `[[0x90e5565a8]+0x13aa8]`, backoff byte `0x90e555d68`) and `0x9021d197f` (stats path when
  pending work != 0). It exits at `0x9021d189b` once that flag is zero.
- Main loop `0x90113c130` is paced by frame pacer `0x90113e0e0` (TSC spin until `[0x90afad648]`
  has elapsed since `[0x90afad640]`; `Usleep(2000)` fallback at `0x90113e2b2`) and by a
  `lock cmpxchg` handshake on `0x90afaedf0` (states 0/1/2/4; polled with `Usleep(1000)` at
  `0x90113d273`, `0x90113d646`, `0x90113d7b6`). Its peers live in `0x9041170xx`, `0x90472cd10`,
  `0x905307xx`-`0x905309xx` and `0x906f66xxx`; every transition is a `lock cmpxchg`, so no HLE
  object is involved. In the retained `162514` fault dump, thread 19's live chain is this main
  loop (`0x90113c8f8`) into the pacer's `Usleep(2000)` (`0x90113e2b7`).
- Flusher thread entry `0x908bd10e0` waits on `WaitEventFlag([0x90e6b4d20+i*0x30+0x18], 1, 0x21)`
  at `0x908bd1ea1` (token bucket `lock xadd [+0x28]` with `SignalSema` back-pressure at
  `0x908bd1eee`), on `WaitEventFlag([0x90e6b6530+j*0x40+0x10], 1, 0x21)` at `0x908bd1f2c` for
  j < `[0x90e6b665c]`, and on `WaitSema` at `0x908bd2625`. It submits DCBs at `0x908bd1eb2` and
  `0x908bd24d2` into driver flush `0x9000b44e0` and wakes workers 23-26 with
  `SetEventFlag(go, 1)` at `0x908bd26c3`.
- Import names resolved through the stubs and linker map: `0x908f665c0` ReadTsc,
  `0x908f670e0` Usleep, `0x908f677b0` WaitEventFlag, `0x908f677d0` SetEventFlag,
  `0x908f675f0` WaitSema, `0x908f67600` SignalSema, `0x908f67630`/`0x908f67650` MutexLock/Unlock.
- Gate outcome: **none**. The tick is gated by guest-side TSC pacing and a cmpxchg handshake, the
  pump by a guest work flag plus `Usleep`, and the flusher by event flags. No single common gate
  exists, so the plan continued to instrumentation.

### Instrumentation design

`D:\Projects\KytyPS5-GTAV\src\loader\guestTransitionRing.{h,cpp}` (new) holds a fixed 64-entry
lock-free ring (`TransitionRingEntry`: sequence, host ns, previous, value, caller, work,
submission, kind, site, thread, queue) and the one-shot `TransitionIdleTracker`. Producers do one
relaxed `fetch_add` plus plain stores; formatting happens only in the snapshot.

- `KYTY_GTA6_TRANSITION_RING` (default off). At load time, in the writable window next to
  `WidenGta6WatchdogTolerance`, `InstallGta6HeartbeatThunks` verifies each site is exactly
  `48 89 05 disp32` to the heartbeat, allocates one RWX runtime page at `0x910000000` (within
  rel32 of every site), and replaces each 7-byte store with `call rel32; nop; nop`.
  The thunk pushes all GPRs and flags, saves xmm0-15 in its own frame, calls the SysV recorder
  with (site, previous heartbeat, new value, rbp), restores everything, then performs the
  original `mov [heartbeat], rax` and returns. `GuestGpu::Enqueue` appends DCB/ACB provenance
  (api, queue, submission, guest thread, caller, packet, first command dword).
- The GPU stall watchdog advances the tracker every 2 s: idle = heartbeat unchanged and every
  GPU/host counter flat and `GuestGpu::HasQueuedWork()` false, armed only after work exists and
  the heartbeat has changed once. The first sustained idle (6 s, or the early-stop threshold)
  emits one bounded snapshot: ring, last writer/DCB/ACB record, and three context samples of the
  last writer's thread, the last DCB and ACB producer threads and the flusher thread (entry
  `0x908bd10e0`), each with `ret_emu+`/`ret_guest+` stack words, wait object and a
  parked-host / spinning-guest verdict, followed by the existing guest-sync tables.
- `KYTY_GTA6_EARLY_STOP_IDLE_S` (default 0). When the idle hold reaches it, the snapshot is
  emitted and `WindowRequestExit(0x6A06)` posts `SDL_EVENT_QUIT`, so the emulator leaves through
  the normal window-close path (`WindowRun` returns, `PipelineCache::Save()`, `quick_exit(0x6A06)`).
  `Emulator::Execute` now exits with `WindowExitStatus()` instead of a literal 0.
- `KYTY_GTA6_PAUSE_SNAPSHOT_S` (default 0), added after the run below: one snapshot once the
  heartbeat alone has been still that long while the host GPU is busy. Idle events outrank it.
- `PthreadDiagInfo` gained pointer-only `waiting_sema`/`waiting_equeue` fields, set and cleared
  around `KernelWaitSema`/`KernelWaitEqueue` without any formatting.

### Deterministic instrumentation test

`D:\Projects\KytyPS5-GTAV\tests\GuestTransitionRingTests.cpp` (CTest `gta6_transition_ring`) builds
the production thunks, installs them over a fake writer in a guest-range page and drives it with
Xbyak-generated code holding distinct patterns in every GPR and xmm0-15 and a ZF|CF|PF flag
pattern. It proves for all six sites: registers, flags and xmm preserved; the heartbeat equals
the stored value; exactly one ring record with site, thread, caller `[rbp+8]`, previous and new
value; normal return. It also proves the ring keeps exactly its newest 64 records in order, and
that the tracker emits Snapshot, EarlyStop and Pause exactly once, resets on a heartbeat change,
a busy tick or an unreadable heartbeat, and never follows an idle snapshot with a pause.
Result: passed. Log: `C:\Users\RISKYB~1\AppData\Local\Temp\opencode\gta6\transition-ring-tests.log`.

### Game run

`E:\Games\PS5\GTA6-Kyty-run\runs\20261129-174558`, executable SHA-256
`CF1C9A71455ADB1DB618802BB3B60E5C64122B9DA17FC595CFBBF44CA85DB9EF`, GPU 1 through
`D:\Projects\KytyPS5-GTAV\contrib\gta6\Test-GTA6.ps1 -TimeoutMin 5 -ExtraArgs @('--gpu','1')`, with
`KYTY_ASYNC_MODULE=1`, `KYTY_PREFETCH=1`, `KYTY_ASYNC_WORKERS=8`, `KYTY_GPU_WATCHDOG=1`,
`KYTY_PROGRESS_TIMELINE=1`, `KYTY_GTA6_TRANSITION_RING=1`, `KYTY_GTA6_EARLY_STOP_IDLE_S=20`.
Warm store: the live `PPSA38500.shaders` (the intact `162514` store) was snapshotted to
`E:\Games\PS5\GTA6-Kyty-run\_PipelineCache\bringup-baselines\20261129-pre-transition-ring` and its
BuildStamp (offset 12, the exe's `last_write_time` count) was set to the new executable's mtime.
The log confirms `compiling shaders and pipelines from _PipelineCache\PPSA38500.shaders (436.3 MB)`
and all six sites instrumented (`_kyty.txt`: `heartbeat site 1..6 -> thunk 0x9100000000..`).

Result: harness timeout at 302 s wall, exit `timeout`. **The idle transition was not reached.**
The heartbeat changed throughout (every timeline sample `unchanged=0ms` except the last), all
correctness counters stayed zero, and the game passed the `162514` stop point: flip requests
1549 became 3614. Three transient `LOADING STALL: presenting without compiling for 20 seconds`
dumps (requests 1761, 2647, 3252) each resumed by themselves. At the cap the state was a
compile-bound pause, not an idle host: `heartbeat ... unchanged=26009ms iters+21667 progress+779
pm4+66 compiles+230 queues: submissions=18 commands=1 flip_preps=0 q0=2 q1=2 q9=3B q17=2B
q25=2B q33=3B q41=2B q49=2B`, `requests=3614 ... last_flip_age=28037ms`, and `_kyty.txt` ends in
`Equeue wait timedout: GPU Flip Event` beside direct-memory mappings. The idle snapshot and the
early stop therefore never fired, and no snapshot exists for this run. The existing stall dumps
show 136-138 of 141-144 threads parked in host waits during the three transient pauses.

Consequence: the `162514` absent-producer transition did not reproduce in this run, so it is not
deterministic across warm runs, and the Step-4 binary question (last writer and whether its
thread or thread 19 sits in an HLE wait/lock or on a guest-data branch) is **unanswered**.
Branch 5A/5B was not taken, no focused reproducer exists, and no fix is justified. The second
game run is not authorized. Total game time consumed: 5.05 minutes (one run).

Final executable (pause trigger added, not run in-game) SHA-256
`D91F54DAC737172F3D6C44485B860096AB5FF3E1E3C88F84FBB554A9A3DA0962`; `git diff --check` passes. The
live store stamp now matches this executable, so the next run starts warm.

### Status of the section 10 issues

The repository documents carry no literal `GTA6-nnn` identifiers; the seventeen issues are the
section 10 matrix rows. None of their statuses changes: no primitive, shader, resource or sync
code was modified, and no run reached gameplay. Only two rows gain evidence: "Cross-queue
counter stall" now has the `174558` compile-bound pause with blocked compute queues as a
distinct, self-resolving state that must not be confused with the idle transition, and the
watchdog row gains the four self-store sites.

### Next decisive action

One bounded run (5-minute cap, same executable and warm store) with `KYTY_GTA6_TRANSITION_RING=1`,
`KYTY_GTA6_EARLY_STOP_IDLE_S=20` and `KYTY_GTA6_PAUSE_SNAPSHOT_S=20`. Whichever trigger fires
first yields the ring and the parked positions of the last writer's thread and the flusher
thread; a `trigger=pause` snapshot during the ~274 s compile storm is itself the answer to
whether the guest waits on an HLE object or on guest data.
