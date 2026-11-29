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
