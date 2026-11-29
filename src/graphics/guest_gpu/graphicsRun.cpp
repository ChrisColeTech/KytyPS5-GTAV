#include "graphics/guest_gpu/graphicsRun.h"

#include "common/assert.h"
#include "common/debugCounters.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "common/timer.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"
#include "graphics/guest_gpu/command_processor/pm4Dispatch.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/guest_gpu/pm4.h"
#include "graphics/host_gpu/renderer/debug.h"
#include "graphics/host_gpu/renderer/gpuWorkTrace.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/renderer/sync.h"
#include "graphics/presentation/videoOut.h"
#include "graphics/presentation/window.h"
#include "graphics/shader/shader.h"
#include "kernel/memory.h"
#include "libs/errno.h"
#include "loader/guestTransitionRing.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <semaphore>
#include <thread>
#include <vector>

// runtimeLinker.cpp: the crash-path guest-sync snapshot, without terminating; printed
// by the stall watchdog below (KYTY_STALL_TOPOLOGY) so a loading stall names the
// event flag or condvar the guest waits and the sync edge that went silent.
namespace Loader {
void KytyDumpGuestSyncDiagnostics();
bool KytyTryReadGuestMemory(uint64_t address, void* data, uint64_t size);
void KytyDumpTransitionSnapshot(uint64_t heartbeat_stopped_ns, bool heartbeat_valid,
                                uint64_t heartbeat, const char* trigger);
} // namespace Loader

namespace Libs::Graphics {

// Presentation diagnostics, gated by KYTY_FLIP_TRACE (see videoOut.cpp): log
// PM4 ring suspensions and GPU-thread queue state so a stalled
// loading-to-gameplay transition can be traced to the guest memory condition
// the ring waits on.
static bool Pm4SuspendTraceEnabled() {
	static const bool enabled = std::getenv("KYTY_FLIP_TRACE") != nullptr;
	return enabled;
}

// Stall-topology diagnostics gate: no per-event traces, only the watchdog stall
// dumps below carry the suspension points and the label releases the queued
// submissions carry (see StallTopologyString).
static bool StallTopologyEnabled() {
	static const bool enabled = std::getenv("KYTY_STALL_TOPOLOGY") != nullptr;
	return enabled;
}

// The periodic pick-loop heartbeat is opt-in (KYTY_STALL_HEARTBEAT): the two-second queue-lock and
// string build perturbs the loading-to-gameplay race enough to hide the deep transition stall, so
// KYTY_STALL_TOPOLOGY alone keeps only the enqueue hash and the stall-time topology dump.
static bool StallHeartbeatEnabled() {
	static const bool enabled =
	    StallTopologyEnabled() && std::getenv("KYTY_STALL_HEARTBEAT") != nullptr;
	return enabled;
}

// Stall watchdog gate: runs WITHOUT the per-event FLIPT logs (which write
// synchronously to a slow log and perturb GPU-thread timing).
static bool GpuWatchdogEnabled() {
	static const bool enabled =
	    std::getenv("KYTY_GPU_WATCHDOG") != nullptr || Pm4SuspendTraceEnabled() ||
	    StallTopologyEnabled();
	return enabled;
}

// Speculative compile prefetch gate. It is part of the shared path but opt-in so a default
// clean run keeps its previous workload: KYTY_PREFETCH=1 enables it for any title, and the
// GTA VI deep path (which already runs the async module compiler) enables it implicitly.
// KYTY_PREFETCH=0 forces it off for A/B runs.
static bool PrefetchEnabled() {
	static const bool enabled = [] {
		if (const auto* value = std::getenv("KYTY_PREFETCH"); value != nullptr) {
			return std::strcmp(value, "0") != 0;
		}
		return std::getenv("KYTY_ASYNC_MODULE") != nullptr;
	}();
	return enabled;
}

// How far ahead speculation may run: copies of queued submission spans and the number of
// commands scanned between picks. Bounded so a burst cannot grow guest memory use or starve
// the ring's own work.
static constexpr uint64_t PrefetchSpanLimitDw  = 4u * 1024u * 1024u;
static constexpr uint64_t PrefetchBacklogLimitDw = 64u * 1024u * 1024u;
static constexpr int      PrefetchSweepsPerPick  = 8;

// Iteration counter of the GPU thread, watched by the stall watchdog below.
static std::atomic<uint64_t> g_gpu_thread_iterations {0};

// Completed submissions, commands and suspend points, watched by the same watchdog:
// a ring that only requeues while a posted pipeline job hangs shows iterations moving
// but no progress, so the watchdog dumps all threads (the compiler thread included).
static std::atomic<uint64_t> g_gpu_progress {0};

// Completed PM4 command submissions only: flip preparations and one-shot commands keep
// moving during a stalled ring, so the watchdog's progress branch watches this instead.
static std::atomic<uint64_t> g_pm4_completions {0};

// What the GPU thread is doing right now, so a stall dump names the phase instead of
// guessing from counters: a thread parked in a compile scan, a native command or host
// flush is a very different stall from one spinning in the pick loop.
enum class GpuThreadPhase : uint32_t {
	Idle,        // no work: parked on m_work_available
	Prefetch,    // RunPrefetch (speculative shadow scan, may post/await compiles)
	Command,     // executing a SendCommand callback (buffer unmap, scheduler wait)
	Process,     // executing a queued submission on a CommandProcessor
	Drain,       // running drained suspend points out of order
	AllBlocked,  // pick loop found every queue front blocked (100 ms retry sleep)
	Shutdown,
};
static std::atomic<uint32_t> g_gpu_thread_phase {static_cast<uint32_t>(GpuThreadPhase::Idle)};
static std::atomic<uint32_t> g_gpu_thread_phase_detail {0}; // queue id or submission type
static std::atomic<uint64_t> g_gpu_thread_phase_since_ns {0};
static std::atomic<uint64_t> g_prefetch_ns {0};
static std::atomic<uint64_t> g_prefetch_scans {0};
static std::atomic<uint64_t> g_process_ns {0};
static std::atomic<uint64_t> g_process_ns_max {0};
static std::atomic<uint32_t> g_last_process_queue {0};
static std::atomic<uint32_t> g_last_process_type {0};
static std::atomic<uint64_t> g_last_process_ns {0};
static std::atomic<uint64_t> g_commands_run {0};
static std::atomic<uint64_t> g_flip_preps_run {0};
static std::atomic<uint64_t> g_suspend_points_run {0};

static const char* GpuThreadPhaseName(uint32_t phase) {
	switch (static_cast<GpuThreadPhase>(phase)) {
		case GpuThreadPhase::Idle: return "idle";
		case GpuThreadPhase::Prefetch: return "prefetch";
		case GpuThreadPhase::Command: return "command";
		case GpuThreadPhase::Process: return "process";
		case GpuThreadPhase::Drain: return "drain";
		case GpuThreadPhase::AllBlocked: return "all-blocked";
		case GpuThreadPhase::Shutdown: return "shutdown";
	}
	return "?";
}

static void SetGpuThreadPhase(GpuThreadPhase phase, uint32_t detail = 0) {
	g_gpu_thread_phase_detail.store(detail, std::memory_order_relaxed);
	g_gpu_thread_phase_since_ns.store(Common::SteadyNs(), std::memory_order_relaxed);
	g_gpu_thread_phase.store(static_cast<uint32_t>(phase), std::memory_order_relaxed);
}

#ifdef _WIN32
#include <tlhelp32.h>
// Diagnostics: the basename of the module containing an address, if any.
static bool DumpModuleName(uint64_t address) {
	HMODULE module = nullptr;
	if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
	                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                        reinterpret_cast<LPCWSTR>(reinterpret_cast<void*>(address)),
	                        &module) == FALSE ||
	    module == nullptr) {
		return false;
	}
	wchar_t path[MAX_PATH] {};
	GetModuleFileNameW(module, path, MAX_PATH);
	const std::wstring_view view {path};
	const auto slash = view.find_last_of(L"\\/");
	std::printf("%ls+0x%llx",
	            slash == std::wstring_view::npos ? path : view.data() + slash + 1,
	            static_cast<unsigned long long>(
	                address - reinterpret_cast<uint64_t>(static_cast<void*>(module))));
	return true;
}

// Dumps the suspended GPU thread's parked stack in the crash-report format
// (ret_emu+0x../ret_guest+0x.. words) so the symbolizer resolves it.
static void DumpGpuThreadStack(void* native_handle) {
	auto* handle = static_cast<HANDLE>(native_handle);
	if (handle == nullptr) {
		return;
	}
	if (SuspendThread(handle) == static_cast<DWORD>(-1)) {
		return;
	}
	CONTEXT context {};
	context.ContextFlags = CONTEXT_FULL;
	if (GetThreadContext(handle, &context) != FALSE) {
		std::printf("--- GPU thread stall: rip=0x%016llx rsp=0x%016llx",
		            static_cast<unsigned long long>(context.Rip),
		            static_cast<unsigned long long>(context.Rsp));
		DumpModuleName(context.Rip);
		std::printf(" ---\n");
		MEMORY_BASIC_INFORMATION info {};
		int emu_shown = 0, guest_shown = 0;
		std::printf("  raw=[");
		int raw_shown = 0;
		for (size_t w = 0; w < 256; w++) {
			const auto address = context.Rsp + w * sizeof(uint64_t);
			if (VirtualQuery(reinterpret_cast<LPCVOID>(address), &info, sizeof(info)) == 0 ||
			    info.State != MEM_COMMIT) {
				break;
			}
			uint64_t word = 0;
			std::memcpy(&word, reinterpret_cast<const void*>(address), sizeof(word));
			if (word >= 0x140000000ull && word < 0x142000000ull) {
				continue;
			}
			if (word >= 0x900000000ull && word < 0x9c0000000ull) {
				continue;
			}
			if (word == 0) {
				continue;
			}
			if (raw_shown < 48) {
				std::printf("%s", raw_shown == 0 ? "" : " ");
				if (!DumpModuleName(word)) {
					std::printf("0x%016llx", static_cast<unsigned long long>(word));
				}
				raw_shown++;
			}
		}
		std::printf("]\n");
		for (size_t w = 0; w < 512 && (emu_shown < 16 || guest_shown < 24); w++) {
			const auto address = context.Rsp + w * sizeof(uint64_t);
			if (VirtualQuery(reinterpret_cast<LPCVOID>(address), &info, sizeof(info)) == 0 ||
			    info.State != MEM_COMMIT) {
				break;
			}
			uint64_t word = 0;
			std::memcpy(&word, reinterpret_cast<const void*>(address), sizeof(word));
			if (word >= 0x140000000ull && word < 0x142000000ull && emu_shown < 16) {
				std::printf("%s ret_emu+0x%llx", emu_shown == 0 ? "  emu=[" : " ",
				    static_cast<unsigned long long>(word - 0x140000000ull));
				emu_shown++;
			} else if (word >= 0x900000000ull && word < 0x9c0000000ull && guest_shown < 24) {
				std::printf("%s ret_guest+0x%llx", guest_shown == 0 ? "  guest=[" : " ",
				    static_cast<unsigned long long>(word - 0x900000000ull));
				guest_shown++;
			}
		}
		if (emu_shown != 0) {
			std::printf("]\n");
		}
		if (guest_shown != 0) {
			std::printf("]\n");
		}
		std::fflush(stdout);
	}
	ResumeThread(handle);
}

// Stall-watchdog diagnostics: one rip line per process thread, so a wait cycle
// (mutex held by a second parked thread) is visible from the dump alone.
static void DumpAllThreadsBrief() {
	const auto pid     = GetCurrentProcessId();
	const auto self    = GetCurrentThreadId();
	const auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
	if (snapshot == INVALID_HANDLE_VALUE) {
		return;
	}
	THREADENTRY32 entry {};
	entry.dwSize = sizeof(entry);
	std::printf("--- GPU thread stall: all threads ---\n");
	if (Thread32First(snapshot, &entry) != FALSE) {
		do {
			if (entry.th32OwnerProcessID != pid || entry.th32ThreadID == self) {
				continue;
			}
			const auto handle = OpenThread(
			    THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE,
			    entry.th32ThreadID);
			if (handle == nullptr) {
				continue;
			}
			if (SuspendThread(handle) == static_cast<DWORD>(-1)) {
				CloseHandle(handle);
				continue;
			}
			CONTEXT context {};
			context.ContextFlags = CONTEXT_CONTROL;
			if (GetThreadContext(handle, &context) != FALSE) {
				std::printf("  tid=%lu rip=0x%016llx",
				            static_cast<unsigned long>(entry.th32ThreadID),
				            static_cast<unsigned long long>(context.Rip));
				DumpModuleName(context.Rip);
				MEMORY_BASIC_INFORMATION info {};
				int emu_shown = 0;
				for (size_t w = 0; w < 256 && emu_shown < 8; w++) {
					const auto address = context.Rsp + w * sizeof(uint64_t);
					if (VirtualQuery(reinterpret_cast<LPCVOID>(address), &info, sizeof(info)) ==
					        0 ||
					    info.State != MEM_COMMIT) {
						break;
					}
					uint64_t word = 0;
					std::memcpy(&word, reinterpret_cast<const void*>(address), sizeof(word));
					if (word >= 0x140000000ull && word < 0x142000000ull) {
						std::printf("%s ret_emu+0x%llx", emu_shown == 0 ? " emu=[" : " ",
						    static_cast<unsigned long long>(word - 0x140000000ull));
						emu_shown++;
					}
				}
				if (emu_shown != 0) {
					std::printf("]");
				}
				std::printf("\n");
			}
			ResumeThread(handle);
			CloseHandle(handle);
		} while (Thread32Next(snapshot, &entry) != FALSE);
	}
	std::fflush(stdout);
	CloseHandle(snapshot);
}
#endif

// A one-line snapshot of the GPU thread's phase and the work counters since the previous
// watchdog sample, so a stall dump distinguishes "parked in a compile" from "spinning in
// the pick loop" without reading the per-thread stacks first.
static void DumpGpuThreadPhase(uint64_t iterations_delta, uint64_t progress_delta,
                               uint64_t completions_delta, uint64_t compiles_delta) {
	const auto now        = Common::SteadyNs();
	const auto phase      = g_gpu_thread_phase.load(std::memory_order_relaxed);
	const auto since      = g_gpu_thread_phase_since_ns.load(std::memory_order_relaxed);
	const auto in_phase_ms = now > since ? (now - since) / 1000000ull : 0;
	std::printf("--- gpu thread: phase=%s detail=%u in_phase=%llums iters+%llu progress+%llu"
	            " pm4+%llu compiles+%llu skips=%llu semantic=%llu invalid_desc=%llu"
	            " invalid_vertex=%llu invalid_indirect=%llu spec_caps=%llu dep_timeouts=%llu"
	            " cmds=%llu flips=%llu points=%llu"
	            " prefetch_scans=%llu prefetch=%llums process=%llums(peak %llums)"
	            " last=q%u/type%u/%llums ---\n",
	            GpuThreadPhaseName(phase),
	            g_gpu_thread_phase_detail.load(std::memory_order_relaxed),
	            static_cast<unsigned long long>(in_phase_ms),
	            static_cast<unsigned long long>(iterations_delta),
	            static_cast<unsigned long long>(progress_delta),
	            static_cast<unsigned long long>(completions_delta),
	            static_cast<unsigned long long>(compiles_delta),
	            static_cast<unsigned long long>(PipelineSkipCount()),
	            static_cast<unsigned long long>(PipelineCorrectnessFailureCount(
	                CorrectnessFailure::SemanticFallback)),
	            static_cast<unsigned long long>(PipelineCorrectnessFailureCount(
	                CorrectnessFailure::InvalidDescriptor)),
	            static_cast<unsigned long long>(PipelineCorrectnessFailureCount(
	                CorrectnessFailure::InvalidVertexBinding)),
	            static_cast<unsigned long long>(PipelineCorrectnessFailureCount(
	                CorrectnessFailure::InvalidIndirectDimensions)),
	            static_cast<unsigned long long>(PipelineCorrectnessFailureCount(
	                CorrectnessFailure::SpecializationCap)),
	            static_cast<unsigned long long>(PipelineCorrectnessFailureCount(
	                CorrectnessFailure::DependencyTimeout)),
	            static_cast<unsigned long long>(g_commands_run.load(std::memory_order_relaxed)),
	            static_cast<unsigned long long>(g_flip_preps_run.load(std::memory_order_relaxed)),
	            static_cast<unsigned long long>(g_suspend_points_run.load(std::memory_order_relaxed)),
	            static_cast<unsigned long long>(g_prefetch_scans.load(std::memory_order_relaxed)),
	            static_cast<unsigned long long>(g_prefetch_ns.load(std::memory_order_relaxed) /
	                                            1000000ull),
	            static_cast<unsigned long long>(g_process_ns.load(std::memory_order_relaxed) /
	                                            1000000ull),
	            static_cast<unsigned long long>(g_process_ns_max.load(std::memory_order_relaxed) /
	                                            1000000ull),
	            g_last_process_queue.load(std::memory_order_relaxed),
	            g_last_process_type.load(std::memory_order_relaxed),
	            static_cast<unsigned long long>(g_last_process_ns.load(std::memory_order_relaxed) /
	                                            1000000ull));
	std::printf("--- presentation: %s---\n", Libs::VideoOut::VideoOutPresentationStatsString().c_str());
	std::fflush(stdout);
}

// Sustained idle before the one-shot transition snapshot; an early-stop threshold
// (KYTY_GTA6_EARLY_STOP_IDLE_S) replaces it so the exit snapshot is the only one.
// KYTY_GTA6_PAUSE_SNAPSHOT_S additionally snapshots once when the heartbeat alone has been
// still that long (the host GPU may be busy compiling meanwhile).
static Loader::TransitionIdleConfig TransitionIdleConfigFromEnv() {
	Loader::TransitionIdleConfig config;
	const auto early_stop = Loader::TransitionRingEarlyStopSeconds();
	config.early_stop_after_ns = static_cast<uint64_t>(early_stop) * 1000000000ull;
	config.snapshot_after_ns =
	    early_stop != 0 ? config.early_stop_after_ns : 6ull * 1000000000ull;
	config.pause_after_ns =
	    static_cast<uint64_t>(Loader::TransitionRingPauseSnapshotSeconds()) * 1000000000ull;
	return config;
}

static void GpuWatchdogRun(GuestGpu* gpu, void* native_handle) {
#ifdef _WIN32
	if (!GpuWatchdogEnabled() && !Loader::TransitionRingEnabled()) {
		return;
	}
	uint64_t last_iterations = 0;
	uint64_t last_progress   = 0;
	uint64_t last_completions = 0;
	uint64_t last_compiles   = 0;
	int      stalled_samples = 0;
	int      dumps           = 0;
	int      progress_dumps  = 0;
	int      loading_dumps    = 0;
	const bool timeline = std::getenv("KYTY_PROGRESS_TIMELINE") != nullptr;
	uint32_t timeline_samples = 0;
	uint64_t timeline_iterations = 0, timeline_progress = 0, timeline_completions = 0,
	         timeline_compiles = 0;
	uint64_t timeline_heartbeat = 0, timeline_heartbeat_change_ns = 0;
	bool timeline_heartbeat_valid = false;
	// GTA VI idle-transition snapshot (KYTY_GTA6_TRANSITION_RING): one bounded dump at the
	// first sustained stop of heartbeat, guest submissions and host work, then the optional
	// early stop (KYTY_GTA6_EARLY_STOP_IDLE_S). The ring is filled by the loader thunks and
	// Enqueue; nothing here runs unless the ring is enabled.
	const bool transition_ring = Loader::TransitionRingEnabled();
	Loader::TransitionIdleTracker idle_tracker(TransitionIdleConfigFromEnv());
	uint64_t transition_iterations = 0, transition_progress = 0, transition_completions = 0;
	uint64_t transition_compiles = 0, transition_flips = 0;
	bool transition_have_previous = false;
	for (;;) {
		if (gpu->IsStopping()) {
			return;
		}
		std::this_thread::sleep_for(std::chrono::seconds(2));
		const auto iterations  = g_gpu_thread_iterations.load(std::memory_order_relaxed);
		const auto progress    = g_gpu_progress.load(std::memory_order_relaxed);
		const auto completions = g_pm4_completions.load(std::memory_order_relaxed);
		const auto compiles    = PipelineCompileCount();
		if (transition_ring) {
			uint64_t heartbeat = 0;
			const bool valid = Loader::KytyTryReadGuestMemory(Loader::Gta6HeartbeatAddress,
			                                                  &heartbeat, sizeof(heartbeat));
			const auto flips = g_flip_preps_run.load(std::memory_order_relaxed);
			const bool busy = !transition_have_previous || iterations != transition_iterations ||
			                  progress != transition_progress || completions != transition_completions ||
			                  compiles != transition_compiles || flips != transition_flips ||
			                  gpu->HasQueuedWork();
			transition_have_previous = true;
			transition_iterations = iterations;
			transition_progress = progress;
			transition_completions = completions;
			transition_compiles = compiles;
			transition_flips = flips;
			const auto event = idle_tracker.Update(Common::SteadyNs(), valid, heartbeat, busy,
			                                       Loader::TransitionRingAgcTotal());
			if (event != Loader::TransitionIdleTracker::Event::None &&
			    Loader::TransitionSnapshotClaim()) {
				Loader::KytyDumpTransitionSnapshot(
				    idle_tracker.QuietHeldNs(), valid, heartbeat,
				    event == Loader::TransitionIdleTracker::Event::Pause
				        ? "pause"
				        : (event == Loader::TransitionIdleTracker::Event::EarlyStop ? "early-stop"
				                                                                   : "idle"));
			}
			if (event == Loader::TransitionIdleTracker::Event::EarlyStop) {
				std::printf("--- GTA6 EARLY STOP: idle for %" PRIu64 "ms "
				            "(KYTY_GTA6_EARLY_STOP_IDLE_S=%u); exiting with status 0x%04x ---\n",
				            idle_tracker.IdleHeldNs() / 1000000ull,
				            Loader::TransitionRingEarlyStopSeconds(),
				            static_cast<unsigned>(Loader::TransitionEarlyStopExitStatus));
				std::fflush(stdout);
				Libs::Graphics::WindowRequestExit(Loader::TransitionEarlyStopExitStatus);
				return;
			}
		}
		if (timeline) {
			uint64_t heartbeat = 0;
			const auto valid = Loader::KytyTryReadGuestMemory(
			    Loader::Gta6HeartbeatAddress, &heartbeat, sizeof(heartbeat));
			if (valid && (!timeline_heartbeat_valid || heartbeat != timeline_heartbeat)) {
				timeline_heartbeat = heartbeat;
				timeline_heartbeat_change_ns = Common::SteadyNs();
			}
			timeline_heartbeat_valid = valid;
		}
		if (timeline && (++timeline_samples % 15u) == 0u) {
			const auto heartbeat_age_ms = timeline_heartbeat_valid && timeline_heartbeat_change_ns != 0
			                                  ? (Common::SteadyNs() - timeline_heartbeat_change_ns) / 1000000ull
			                                  : 0;
			std::printf("--- progress timeline: heartbeat=%s0x%016llx unchanged=%llums iters+%llu progress+%llu "
			            "pm4+%llu compiles+%llu queues:%s---\n",
			            timeline_heartbeat_valid ? "" : "unreadable/",
			            static_cast<unsigned long long>(timeline_heartbeat),
			            static_cast<unsigned long long>(heartbeat_age_ms),
			            static_cast<unsigned long long>(iterations - timeline_iterations),
			            static_cast<unsigned long long>(progress - timeline_progress),
			            static_cast<unsigned long long>(completions - timeline_completions),
			            static_cast<unsigned long long>(compiles - timeline_compiles),
			            gpu->StallQueuesString().c_str());
			DumpGpuThreadPhase(iterations - timeline_iterations, progress - timeline_progress,
			                   completions - timeline_completions, compiles - timeline_compiles);
			timeline_iterations = iterations;
			timeline_progress = progress;
			timeline_completions = completions;
			timeline_compiles = compiles;
		}
		if (iterations != last_iterations && compiles != last_compiles &&
		    (progress != last_progress || completions != last_completions)) {
			stalled_samples = 0;
			last_iterations = iterations;
			last_progress   = progress;
			last_completions = completions;
			last_compiles   = compiles;
			continue;
		}
		if (iterations == last_iterations && progress == last_progress) {
			stalled_samples++;
			// Four identical samples: the GPU thread has not looped for ~8 seconds.
			if (stalled_samples >= 4 && dumps < 20) {
				dumps++;
				stalled_samples = 0;
			std::printf("--- GPU thread stalled for 8 seconds ---\n");
			DumpGpuThreadPhase(iterations - last_iterations, progress - last_progress,
			                   completions - last_completions, compiles - last_compiles);
			DumpGpuThreadStack(native_handle);
			std::printf("--- GPU thread stall queues:%s---\n", gpu->StallQueuesString().c_str());
			if (StallTopologyEnabled()) {
				std::printf("--- stall topology:%s---\n", gpu->StallTopologyString().c_str());
				Loader::KytyDumpGuestSyncDiagnostics();
			}
			if (GpuWorkTrace::Enabled()) {
				std::printf("--- GPU work tail (stall) ---\n%s",
				            GpuWorkTrace::DumpSubmission(0).c_str());
			}
			DumpAllThreadsBrief();
				std::fflush(stdout);
				last_iterations = iterations;
				last_progress   = progress;
				last_completions = completions;
				last_compiles   = compiles;
			}
			continue;
		}
		if (iterations != last_iterations && compiles == last_compiles &&
		    (progress != last_progress || completions != last_completions)) {
			// The ring presents (flips continue) but compiles nothing: the game's loading
			// pipeline is stalled on something the emulator never signals. Ten flat
			// samples: ~20 seconds; dump the parked guest threads.
			stalled_samples++;
			if (stalled_samples >= 10 && loading_dumps < 4) {
				loading_dumps++;
				stalled_samples = 0;
			std::printf("--- LOADING STALL: presenting without compiling for 20 seconds"
			            ": queues:%s---\n",
			            gpu->StallQueuesString().c_str());
			DumpGpuThreadPhase(iterations - last_iterations, progress - last_progress,
			                   completions - last_completions, compiles - last_compiles);
			if (StallTopologyEnabled()) {
				std::printf("--- stall topology:%s---\n", gpu->StallTopologyString().c_str());
				Loader::KytyDumpGuestSyncDiagnostics();
			}
			if (GpuWorkTrace::Enabled()) {
				std::printf("--- GPU work tail (loading) ---\n%s",
				            GpuWorkTrace::DumpSubmission(0).c_str());
			}
			DumpAllThreadsBrief();
				std::fflush(stdout);
				last_compiles = PipelineCompileCount();
			}
			continue;
		}
		// The thread loops (requeues) but completes no PM4 ring: a posted pipeline or
		// module job, or a cross-pipe gate, never releases. Six flat samples: ~12 seconds.
		stalled_samples++;
		if (stalled_samples >= 6 && progress_dumps < 8) {
			progress_dumps++;
			stalled_samples = 0;
		std::printf("--- GPU progress stalled for 12 seconds: queues:%s---\n",
		            gpu->StallQueuesString().c_str());
		DumpGpuThreadPhase(iterations - last_iterations, progress - last_progress,
		                   completions - last_completions, compiles - last_compiles);
		if (StallTopologyEnabled()) {
			std::printf("--- stall topology:%s---\n", gpu->StallTopologyString().c_str());
			// The GPU thread's own parked stack: the brief dump below cannot name it.
			DumpGpuThreadStack(native_handle);
				Loader::KytyDumpGuestSyncDiagnostics();
		}
		DumpAllThreadsBrief();
			std::fflush(stdout);
			last_progress    = g_gpu_progress.load(std::memory_order_relaxed);
			last_completions = g_pm4_completions.load(std::memory_order_relaxed);
			last_iterations  = g_gpu_thread_iterations.load(std::memory_order_relaxed);
			last_compiles   = PipelineCompileCount();
		}
	}
#else
	(void)gpu;
	(void)native_handle;
#endif
}

static thread_local Pm4Execution* g_current_execution = nullptr;
static thread_local GuestGpu*     g_gpu_state         = nullptr;

// The async wait budget is per submission: it starts at the first async suspension of
// that submission and is not extended by execution time, so a long frame is never
// mistaken for a slow compile. Once it runs out the ring stops suspending for the rest
// of the submission and the frame's tail (gate releases and flip) executes.
constexpr uint32_t kAsyncBudgetSlots = 64;
struct AsyncBudgetSession {
	uint64_t sequence    = 0;
	uint64_t deadline_ns = 0;
};
static thread_local uint32_t g_current_queue_id        = 0;
static thread_local uint64_t g_current_submission_seq  = 0;
static AsyncBudgetSession    g_async_budget[kAsyncBudgetSlots];

static uint64_t SteadyNowNs() {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
	    std::chrono::steady_clock::now().time_since_epoch()).count());
}

static uint64_t AsyncWaitBudgetNs() {
	static const uint64_t budget_ns = [] {
		const char* text = std::getenv("KYTY_ASYNC_WAIT_MS");
		const auto  ms   = text != nullptr ? std::strtoull(text, nullptr, 10) : 3000ull;
		return (ms == 0 ? 3000ull : ms) * 1000000ull;
	}();
	return budget_ns;
}

// True once this submission has waited for async compiles for the whole budget: callers
// stop suspending on a pending compile and let the frame (and its flip) finish. The
// compile job keeps running and later frames use it.
bool Pm4AsyncBudgetExhausted() {
	if (g_current_execution == nullptr || g_current_submission_seq == 0 ||
	    g_current_queue_id >= kAsyncBudgetSlots) {
		return false;
	}
	auto&      session = g_async_budget[g_current_queue_id];
	const auto now     = SteadyNowNs();
	if (session.sequence != g_current_submission_seq) {
		session.sequence    = g_current_submission_seq;
		session.deadline_ns = now + AsyncWaitBudgetNs();
		return false;
	}
	return now >= session.deadline_ns;
}

// True while the executing ring is an async compute queue. Such a submission carries no flip
// of its own, so when its pipeline is still compiling it may stay suspended and be retried:
// the GPU thread keeps servicing the graphics queue (and presenting) meanwhile. Waiting inline
// here froze the whole GPU thread for the minutes a large first-use compute batch needs.
bool CurrentPm4IsAsyncCompute() {
	return g_current_execution != nullptr && g_current_queue_id != 0;
}

// Cancels a suspension that was requested before the wait budget ran out, so the PM4
// stream continues past the packet instead of re-executing it. The pipeline/module job
// posted by the caller is left running.
void CancelCurrentPm4Suspend() {
	if (g_current_execution == nullptr) {
		return;
	}
	g_current_execution->m_suspended     = false;
	g_current_execution->m_suspend_reason = Pm4SuspendReason::None;
}

// Suspends the PM4 ring executing on this thread, so a long operation (driver pipeline
// compilation) can continue elsewhere while the GPU thread keeps flipping and draining
// other queues. False when no ring is executing: callers fall back to blocking inline work.
bool SuspendCurrentPm4() {
	if (g_current_execution == nullptr) {
		return false;
	}
	g_current_execution->m_suspended    = true;
	g_current_execution->m_suspend_reason = Pm4SuspendReason::AsyncPipeline;
	return true;
}

GuestGpu::GuestGpu(RenderContext& renderer): m_renderer(renderer) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
	m_gfx_cp = std::make_unique<CommandProcessor>(renderer, 0);
	m_thread = std::jthread(ThreadRun, this);
	m_watchdog =
	    std::jthread(GpuWatchdogRun, this, static_cast<void*>(m_thread.native_handle()));
}

GuestGpu::~GuestGpu() {
	Shutdown();
}

void GuestGpu::Shutdown() {
	std::lock_guard shutdown_lock(m_shutdown_mutex);
	if (m_shutdown_complete) {
		return;
	}
	{
		Common::LockGuard lock(m_queue_mutex);
		m_accepting = false;
		m_stopping  = true;
		m_work_available.SignalAll();
	}
	if (m_thread.joinable()) {
		m_thread.join();
	}
	m_shutdown_complete = true;
}

bool GuestGpu::IsStopping() {
	Common::LockGuard lock(m_queue_mutex);
	return m_stopping;
}

std::string GuestGpu::StallQueuesString() {
	if (!m_queue_mutex.TryLock()) {
		return " (queue lock held)";
	}
	std::string out =
	    fmt::format(" submissions={} commands={} flip_preps={}", m_submission_count,
	                m_pending_commands.load(std::memory_order_acquire), m_flip_preps.size());
	for (uint32_t id = 0; id < QueueCount; id++) {
		auto& queue = m_queues[id];
		if (!queue.empty()) {
			out += fmt::format(" q{}={}{}", id, queue.size(),
			                   queue.front().blocked ? "B" : "");
		}
	}
	m_queue_mutex.Unlock();
	return out;
}

bool GuestGpu::HasQueuedWork() {
	// The lock is held only for the few instructions of an enqueue or pick; treat that as busy.
	if (!m_queue_mutex.TryLock()) {
		return true;
	}
	bool busy = m_submission_count != 0 || m_processing ||
	            m_pending_commands.load(std::memory_order_acquire) != 0 || !m_flip_preps.empty();
	for (const auto& queue: m_queues) {
		busy = busy || !queue.empty();
	}
	m_queue_mutex.Unlock();
	return busy;
}

// FNV-1a over a command buffer: a stall dump compares it with the
// enqueue hash to name a chain the guest rewrote (jump patch, rewind arm, a new
// frame batch) while the borrowed live span sat queued.
static uint64_t HashCommandDwords(std::span<const uint32_t> commands) {
	uint64_t           hash = 1469598103934665603ull;
	for (uint64_t i = 0; i < commands.size(); i++) {
		hash ^= commands[i];
		hash *= 1099511628211ull;
	}
	return hash;
}

void GuestGpu::LedgerEnqueue(const Submission& submission) {
	if (!StallTopologyEnabled()) return;
	std::lock_guard lock(m_ledger_mutex);
	LedgerSubmission entry {.sequence = submission.sequence,
	                        .queue_id = submission.queue_id,
	                        .type = submission.type,
	                        .tick = ++m_ledger_tick,
	                        .provenance = submission.provenance};
	if (submission.type == SubmissionType::Commands) {
		LedgerSpan root {.base = submission.commands.data(),
		                 .size = static_cast<uint32_t>(submission.commands.size()),
		                 .hash = HashCommandDwords(submission.commands)};
		const auto saved = std::min<size_t>(submission.commands.size(), 4096);
		root.initial.assign(submission.commands.begin(), submission.commands.begin() + saved);
		entry.spans.push_back(std::move(root));
	}
	m_ledger.push_back(std::move(entry));
	while (m_ledger.size() > 4096) m_ledger.pop_front();
}

void GuestGpu::LedgerStateChange(uint64_t sequence, LedgerState state, Pm4SuspendReason reason) {
	if (!StallTopologyEnabled() || sequence == 0) return;
	std::lock_guard lock(m_ledger_mutex);
	const auto found = std::ranges::find(m_ledger, sequence, &LedgerSubmission::sequence);
	if (found != m_ledger.end()) {
		found->state = state;
		found->reason = reason;
		found->tick = ++m_ledger_tick;
	}
}

void GuestGpu::LedgerEnterSpan(std::span<const uint32_t> commands, bool indirect) {
	if (!StallTopologyEnabled() || g_current_submission_seq == 0 || commands.empty()) return;
	std::lock_guard lock(m_ledger_mutex);
	const auto found = std::ranges::find(m_ledger, g_current_submission_seq,
	                                    &LedgerSubmission::sequence);
	if (found == m_ledger.end()) return;
	const auto same = std::ranges::find_if(found->spans, [&](const LedgerSpan& span) {
		return span.base == commands.data() && span.size == commands.size();
	});
	if (same != found->spans.end()) return;
	LedgerSpan span {.base = commands.data(), .size = static_cast<uint32_t>(commands.size()),
	                 .indirect = indirect, .hash = HashCommandDwords(commands)};
	const auto saved = std::min<size_t>(commands.size(), 4096);
	span.initial.assign(commands.begin(), commands.begin() + saved);
	found->spans.push_back(std::move(span));
}

void GuestGpu::LedgerObserveWait(uint64_t address, uint64_t value, uint64_t reference,
	                              uint64_t mask, uint32_t width, uint32_t function) {
	if (!StallTopologyEnabled() || g_current_submission_seq == 0) return;
	std::lock_guard lock(m_ledger_mutex);
	const auto found = std::ranges::find(m_ledger, g_current_submission_seq,
	                                    &LedgerSubmission::sequence);
	if (found == m_ledger.end()) return;
	const uint32_t span = g_current_execution != nullptr && !g_current_execution->m_buffer_stack.empty()
	                          ? static_cast<uint32_t>(g_current_execution->m_buffer_stack.size() - 1)
	                          : 0;
	const uint32_t offset = g_current_execution != nullptr && !g_current_execution->m_buffer_stack.empty()
	                            ? g_current_execution->m_buffer_stack.back().offset_dw
	                            : 0;
	found->waits.push_back({address, value, reference, mask, ++m_ledger_tick, width,
	                        function, span, offset});
	while (found->waits.size() > 32) found->waits.pop_front();
}

void GuestGpu::LedgerObserveWrite(uint64_t address, uint64_t value, uint32_t width, bool release,
	                              uint64_t sequence, uint32_t queue_id) {
	if (sequence == 0) sequence = g_current_submission_seq;
	if (queue_id == UINT32_MAX) queue_id = g_current_queue_id;
	if (!StallTopologyEnabled() || sequence == 0 || address == 0) return;
	std::lock_guard lock(m_ledger_mutex);
	const uint32_t span = g_current_execution != nullptr && !g_current_execution->m_buffer_stack.empty()
	                          ? static_cast<uint32_t>(g_current_execution->m_buffer_stack.size() - 1)
	                          : 0;
	const uint32_t offset = g_current_execution != nullptr && !g_current_execution->m_buffer_stack.empty()
	                            ? g_current_execution->m_buffer_stack.back().offset_dw
	                            : 0;
	auto& history = m_ledger_writes[address];
	history.push_back({address, value, sequence, ++m_ledger_tick,
	                   queue_id, width, span, offset, release});
	while (history.size() > 32) history.pop_front();
	if (m_ledger_writes.size() > 4096) {
		auto oldest = m_ledger_writes.begin();
		for (auto it = m_ledger_writes.begin(); it != m_ledger_writes.end(); ++it) {
			if (it->second.front().tick < oldest->second.front().tick) oldest = it;
		}
		m_ledger_writes.erase(oldest);
	}
}

std::string GuestGpu::LedgerString() {
	if (!StallTopologyEnabled()) return {};
	std::lock_guard lock(m_ledger_mutex);
	std::string out = "\n release-ledger:";
	size_t ledger_index = 0;
	for (const auto& entry: m_ledger) {
		const bool recent = ledger_index++ + 8u >= m_ledger.size();
		const bool has_indirect = std::ranges::any_of(
		    entry.spans, [](const LedgerSpan& span) { return span.indirect; });
		if (entry.state == LedgerState::Completed && !recent) continue;
		if (entry.state == LedgerState::Completed && entry.waits.empty() && !has_indirect) continue;
		out += fmt::format("\n  seq={} q={} state={} reason={} spans={} tick={}"
		                   " guest_tid={} caller=0x{:016x} api={} packet=0x{:016x}", entry.sequence,
		                   entry.queue_id, static_cast<uint32_t>(entry.state),
		                   static_cast<uint32_t>(entry.reason), entry.spans.size(), entry.tick,
		                   entry.provenance.guest_thread, entry.provenance.caller,
		                   entry.provenance.api, entry.provenance.packet);
		for (size_t index = 0; index < entry.spans.size(); ++index) {
			const auto& span = entry.spans[index];
			const bool live_span = entry.state != LedgerState::Completed &&
			                       entry.state != LedgerState::Drained;
			const auto live = live_span ? HashCommandDwords({span.base, span.size}) : span.hash;
			out += fmt::format("\n    span={} {} base=0x{:016x} size={} hash=0x{:016x}", index,
			                   span.indirect ? "indirect" : "root",
			                   reinterpret_cast<uint64_t>(span.base), span.size, live);
			if (live_span && live != span.hash) {
				out += " MUTATED";
				const auto count = std::min<size_t>(span.initial.size(), span.size);
				uint32_t shown = 0;
				for (size_t dw = 0; dw < count && shown < 8; ++dw) {
					if (span.initial[dw] != span.base[dw]) {
						out += fmt::format(" [{}]:{:08x}->{:08x}", dw, span.initial[dw], span.base[dw]);
						shown++;
					}
				}
			}
		}
		for (const auto& wait: entry.waits) {
			out += fmt::format("\n    wait addr=0x{:016x} width={} value=0x{:016x} ref=0x{:016x}"
			                   " mask=0x{:016x} func={} span={}:{} writers:", wait.address,
			                   wait.width, wait.value, wait.reference, wait.mask, wait.function,
			                   wait.span, wait.offset);
			if (const auto writes = m_ledger_writes.find(wait.address); writes != m_ledger_writes.end()) {
				for (const auto& write: writes->second) {
					out += fmt::format(" seq={}/q{}/{}=0x{:016x}@{}", write.sequence,
					                   write.queue_id, write.release ? "release" : "write_data",
					                   write.value, write.tick);
				}
			} else {
				out += " none";
			}
		}
	}
	return out;
}

std::string GuestGpu::StallTopologyString() {
	// A submission snapshot: the buffer-stack cursors are spans, so only pointers,
	// sizes and offsets are copied under the queue lock; the packets themselves are
	// read live from guest memory below, outside the lock (the GPU thread keeps it).
	struct CursorCopy {
		const uint32_t* base   = nullptr;
		uint32_t        size   = 0;
		uint32_t        offset = 0;
	};
	struct EntryCopy {
		uint32_t                queue_id       = 0;
		uint32_t                type           = 0;
		bool                    front          = false;
		bool                    blocked        = false;
		Pm4SuspendReason        reason         = Pm4SuspendReason::None;
		bool                    rewind_wait    = false;
		uint64_t                hash_enqueue   = 0;
		CursorCopy              root           = {};
		std::vector<CursorCopy> cursors;
	};
	std::vector<EntryCopy> entries;
	if (!m_queue_mutex.TryLock()) {
		return " (queue lock held)";
	}
	for (uint32_t id = 0; id < QueueCount; id++) {
		auto& queue = m_queues[id];
		for (size_t i = 0; i < queue.size() && i < 8; i++) {
			const auto& submission = queue[i];
			EntryCopy entry;
			entry.queue_id = id;
			entry.type     = static_cast<uint32_t>(submission.type);
			entry.front    = i == 0;
			entry.blocked  = submission.blocked;
			if (submission.type == SubmissionType::Commands) {
				entry.reason       = submission.execution.m_suspend_reason;
				entry.rewind_wait  = submission.execution.m_rewind_wait;
				entry.hash_enqueue = submission.hash_enqueue;
				entry.root         = {submission.commands.data(),
				                       static_cast<uint32_t>(submission.commands.size()), 0};
				for (const auto& cursor: submission.execution.m_buffer_stack) {
					entry.cursors.push_back({cursor.commands.data(),
					                         static_cast<uint32_t>(cursor.commands.size()),
					                         cursor.offset_dw});
				}
			}
			entries.push_back(std::move(entry));
		}
	}
	const size_t bringup_flip_preps = m_flip_preps.size();
	m_queue_mutex.Unlock();

	// Every label release the snapshotted submissions carry, for the wait correlation.
	struct ReleaseCopy {
		uint64_t address = 0;
		uint64_t data    = 0;
		size_t   entry   = 0;
		uint32_t width   = 0;
		bool     release = false;
	};
	std::vector<ReleaseCopy> releases;
	// First collect every future writer. Correlation below is deliberately a second pass,
	// so a waiter visited before its producer still names it.
	for (size_t index = 0; index < entries.size(); ++index) {
		const auto& entry = entries[index];
		std::vector<CursorCopy> spans = entry.cursors;
		if (spans.empty() && entry.root.base != nullptr) spans.push_back(entry.root);
		for (size_t c = 0; c < spans.size(); ++c) {
			const auto& cursor = spans[c];
			const auto size = std::min<uint64_t>(cursor.size, 65536);
			const bool top = !entry.cursors.empty() && c + 1 == spans.size();
			for (uint64_t off = top ? cursor.offset : 0; off < size; ++off) {
				const auto header = cursor.base[off] & ~1u;
				const auto opcode = (header >> 8u) & 0xffu;
				if (opcode == Pm4::IT_RELEASE_MEM && off + 7 < size) {
					const auto data_sel = (cursor.base[off + 2] >> 29u) & 0x7u;
					if (data_sel == 1u || data_sel == 2u || data_sel == 3u) {
						const auto address = (cursor.base[off + 3] & ~0x3u) |
						                     (uint64_t {cursor.base[off + 4]} << 32u);
						const auto data = cursor.base[off + 5] |
						                  (uint64_t {cursor.base[off + 6]} << 32u);
						releases.push_back({address, data, index, data_sel == 1u ? 4u : 8u, true});
					}
				} else if (opcode == Pm4::IT_WRITE_DATA && off + 4 < size) {
					const auto control = cursor.base[off + 1];
					const auto dst_sel = ((control >> 30u) & 1u) | ((control >> 7u) & 0x1eu);
					if (dst_sel != 6u) {
						const auto address = cursor.base[off + 2] |
						                     (uint64_t {cursor.base[off + 3]} << 32u);
						releases.push_back({address, cursor.base[off + 4], index, 4u, false});
					}
				}
			}
		}
	}
	std::string              out;
	if (bringup_flip_preps != 0) {
		out += fmt::format(" flip_preps_lane={}", bringup_flip_preps);
	}
	for (size_t index = 0; index < entries.size(); index++) {
		auto& entry = entries[index];
		out += fmt::format(" q{}[{}] type={} blocked={} reason={} rewind={} stack={} hash={}",
		                   entry.queue_id, entry.front ? "front" : "behind", entry.type,
		                   static_cast<int>(entry.blocked), static_cast<uint32_t>(entry.reason),
		                   static_cast<int>(entry.rewind_wait), entry.cursors.size(),
		                   entry.hash_enqueue);
		if (entry.hash_enqueue != 0) {
			const auto live = HashCommandDwords({entry.root.base, entry.root.size});
			out += fmt::format(" live=0x{:016x}{}", live,
			                   live == entry.hash_enqueue ? "" : " (REWRITTEN)");
		}
		for (size_t c = 0; c < entry.cursors.size(); c++) {
			const auto& cursor = entry.cursors[c];
			out += fmt::format("\n  c{} base=0x{:016x} size={} off={}", c,
			                   reinterpret_cast<uint64_t>(cursor.base), cursor.size,
			                   cursor.offset);
		}
		// The suspension packet itself: the cursor's offset names it for the top cursor.
		uint64_t wait_address = 0;
		if (!entry.cursors.empty()) {
			const auto& top     = entry.cursors.back();
			const auto* packet  = top.base + top.offset;
			if (top.offset + 8 <= top.size) {
				const auto header = packet[0] & ~1u;
				const auto opcode = (header >> 8u) & 0xffu;
				out += fmt::format("\n  suspend packet=0x{:08x} op=0x{:02x}", header, opcode);
				if (opcode == 0x93u || opcode == 0x3cu) { // IT_WAIT_REG_MEM[_64]
					const bool      wide     = opcode == 0x93u;
					const uint32_t align     = wide ? 0x7u : 0x3u;
					const auto      ctrl     = packet[1];
					const auto      ref      = wide ? (uint64_t {packet[4]} | (uint64_t {packet[5]} << 32))
					                               : uint64_t {packet[4]};
					const auto      mask     = wide ? (uint64_t {packet[6]} | (uint64_t {packet[7]} << 32))
					                               : uint64_t {packet[5]};
					wait_address    = (packet[2] & ~uint64_t {align}) |
					                  (uint64_t {packet[3] & 0x3ffffu} << 32);
					const auto func = ctrl & 0x7u;
					uint64_t value  = 0;
					if (wait_address != 0) {
						const volatile auto* spot = reinterpret_cast<const volatile uint8_t*>(
							static_cast<uintptr_t>(wait_address));
						for (uint32_t b = 0; b < (wide ? 8u : 4u); b++) {
							value |= uint64_t {spot[b]} << (8u * b);
						}
					}
					out += fmt::format(" addr=0x{:016x} value=0x{:016x} ref=0x{:016x}"
					                   " mask=0x{:016x} func={} satisfied={}",
					                   wait_address, value, ref, mask, func,
					                   static_cast<int>(TestWaitRegMemValue(value, ref, mask, func)));
				} else if (opcode == 0x59u) { // IT_REWIND
					out += fmt::format(" armed={}", static_cast<int>((packet[1] & 0x80000000u) != 0));
				}
			}
		}
		// The label releases this submission carries: slide over every dword (the
		// strict packet walk desyncs on handler-consumed chains; see ScanSubmissionGates).
		// Packets at offsets below the top cursor's suspension point have executed.
		int      printed = 0;
		uint64_t carried = 0;
		for (const auto& cursor: entry.cursors) {
			constexpr uint64_t budget = 65536;
			const auto size = std::min<uint64_t>(cursor.size, budget);
			const bool top_cursor = &cursor == &entry.cursors.back();
			for (uint64_t off = top_cursor ? cursor.offset : 0; off + 7 < size; off++) {
				if ((cursor.base[off] & ~1u) != 0xc0064900u) { // IT_RELEASE_MEM
					continue;
				}
				const auto address =
				    (cursor.base[off + 3] & ~0x3u) | (uint64_t {cursor.base[off + 4]} << 32);
				const auto data = cursor.base[off + 5] | (uint64_t {cursor.base[off + 6]} << 32);
				carried++;
				if (printed < 12) {
					out += fmt::format("\n  release addr=0x{:016x} data=0x{:016x}", address, data);
					printed++;
				}
			}
		}
		out += fmt::format("\n  releases carried={} writers collected={}", carried, releases.size());
		// Name the queued submissions that release what this front waits on.
		if (entry.front && wait_address != 0) {
			std::string writers;
			for (const auto& release: releases) {
				if (release.address == wait_address) {
					writers += fmt::format(" q{}[{}]{}({},{})", entries[release.entry].queue_id,
					                       entries[release.entry].front ? "front" : "behind",
					                       release.entry == index ? "self" : "other",
					                       release.release ? "release" : "write_data", release.width);
				}
			}
			out += fmt::format("\n  wait 0x{:016x} released by:{}", wait_address,
			                   writers.empty() ? " (NO QUEUED RELEASE)" : writers);
		}
		out += "\n";
	}
	out += LedgerString();
	return entries.empty() && out.empty() ? " (no queued commands)" : out;
}

void GuestGpu::SendCommand(Common::UniqueFunction<void>&& command) {
	EXIT_IF(!command);
	if (IsGpuThread()) {
		command();
		return;
	}
	Common::LockGuard lock(m_queue_mutex);
	EXIT_IF(!m_accepting);
	m_commands.push_back(std::move(command));
	m_pending_commands.fetch_add(1, std::memory_order_release);
	m_work_available.Signal();
}

void GuestGpu::ProcessCommands() {
	while (m_pending_commands.load(std::memory_order_acquire) != 0) {
		Common::UniqueFunction<void> command;
		{
			Common::LockGuard lock(m_queue_mutex);
			EXIT_IF(m_commands.empty());
			command = std::move(m_commands.front());
			m_commands.pop_front();
			EXIT_IF(m_pending_commands.fetch_sub(1, std::memory_order_acq_rel) == 0);
		}
		command();
	}
}

void GuestGpu::SendCommandSync(Common::UniqueFunction<void>&& command) {	EXIT_IF(!command);
	if (IsGpuThread()) {
		command();
		return;
	}
	std::binary_semaphore done {0};
	SendCommand([operation = std::move(command), &done]() mutable {
		operation();
		done.release();
	});
	done.acquire();
}

void GuestGpu::RunPrefetch() {
	if (!PrefetchEnabled()) {
		return;
	}
	for (int sweep = 0; sweep < PrefetchSweepsPerPick; sweep++) {
		PrefetchRequest request;
		{
			Common::LockGuard lock(m_queue_mutex);
			if (m_prefetch_requests.empty()) {
				return;
			}
			request = std::move(m_prefetch_requests.front());
			m_prefetch_requests.pop_front();
			if (!request.reset) {
				EXIT_IF(m_prefetch_pending_dw < request.commands.size());
				m_prefetch_pending_dw -= request.commands.size();
			}
		}
		EXIT_IF(request.queue_id >= QueueCount);
		auto& shadow = m_prefetch_cp[request.queue_id];
		if (shadow == nullptr) {
			const auto interrupt_event_id =
			    request.queue_id == 0
			        ? 0
			        : static_cast<int>(ComputeQueueBase + request.queue_id - 1);
			shadow = std::make_unique<CommandProcessor>(m_renderer, interrupt_event_id);
		}
		if (request.reset) {
			// Mirrors CommandProcessor::Reset at the frame boundary on the real queue.
			shadow->Reset();
			continue;
		}
		g_prefetch_scans.fetch_add(1, std::memory_order_relaxed);
		shadow->PrefetchScan(request.commands);
	}
}

void GuestGpu::Submit(std::span<const uint32_t> commands) {
	Submit(commands, SubmitProvenance {});
}

void GuestGpu::Submit(std::span<const uint32_t> commands, SubmitProvenance provenance) {
	if (commands.empty()) {
		return;
	}
	Submission submission;
	submission.type     = SubmissionType::Commands;
	submission.queue_id = 0;
	submission.commands = commands;
	submission.provenance = provenance;
	Enqueue(std::move(submission));
}

void GuestGpu::SubmitCompute(uint32_t queue, std::span<const uint32_t> commands) {
	SubmitCompute(queue, commands, SubmitProvenance {});
}

void GuestGpu::SubmitCompute(uint32_t queue, std::span<const uint32_t> commands,
	                         SubmitProvenance provenance) {
	EXIT_IF(commands.empty());

	EXIT_NOT_IMPLEMENTED(queue < ComputeQueueBase || queue >= ComputeQueueBase + ComputeQueueCount);

	const auto compute_queue = queue - ComputeQueueBase;
	Submission submission;
	submission.type     = SubmissionType::Commands;
	submission.queue_id = 1 + compute_queue;
	submission.commands = commands;
	submission.provenance = provenance;
	Enqueue(std::move(submission));
}

void GuestGpu::SubmitFlipPreparation(uint64_t request_id) {
	Submission submission;
	submission.type            = SubmissionType::FlipPreparation;
	submission.queue_id        = 0;
	submission.flip_request_id = request_id;
	Enqueue(std::move(submission));
}

void GuestGpu::SuspendPoint() {
	EXIT_IF(IsGpuThread() || CommandScheduler::InDeferredOperation());
	// Do not hold a queue lock while waiting: asynchronous work may be needed to
	// process the preceding graphics frame. The first point returns immediately.
	m_suspend_point_ready.acquire();
	Submission submission;
	submission.type = SubmissionType::SuspendPoint;
	Enqueue(std::move(submission));
	m_done_num++;
}

int GuestGpu::GetFrameNum() const {
	return m_done_num;
}

CommandProcessor& GuestGpu::GetProcessor(uint32_t queue_id) {
	if (queue_id == 0) {
		return *m_gfx_cp;
	}
	auto& processor = m_compute_cp[queue_id - 1];
	if (processor == nullptr) {
		processor = std::make_unique<CommandProcessor>(m_renderer, ComputeQueueBase + queue_id - 1);
	}
	return *processor;
}

void CommandProcessor::Reset() {
	m_sh_ctx.Reset();
	m_ucfg.Reset();
	m_ctx.Reset();
	m_saved_ctx.reset();
	m_index_type_and_size              = 0;
	m_index_buffer_size                = 0;
	m_index_base_addr                  = 0;
	m_num_instances                    = 1;
	m_num_instances_addr               = 0;
	m_predicate_skip                   = false;
	m_draw_indirect_args_base_addr     = 0;
	m_dispatch_indirect_args_base_addr = 0;
}

// Pops a pushed context, then resets the register state the operation bits name.
void CommandProcessor::ResetQueue(uint32_t op) {
	if ((op & Pm4::ResetQueueOp::PopContext) != 0 && m_saved_ctx.has_value()) {
		ApplyContextStateOperation(ContextStateOperation::Pop);
	}
	if ((op & Pm4::ResetQueueOp::CxState) != 0) {
		m_ctx.Reset();
	}
	if ((op & Pm4::ResetQueueOp::ShState) != 0) {
		m_sh_ctx.Reset();
	}
	if ((op & Pm4::ResetQueueOp::UcState) != 0) {
		m_ucfg.Reset();
	}
}

void CommandProcessor::ApplyContextStateOperation(ContextStateOperation operation) {
	switch (operation) {
		case ContextStateOperation::Clear: m_ctx.Reset(); break;
		case ContextStateOperation::Push:
			EXIT_IF(m_saved_ctx.has_value());
			m_saved_ctx.emplace(m_ctx);
			break;
		case ContextStateOperation::Pop:
			EXIT_IF(!m_saved_ctx.has_value());
			m_ctx = *m_saved_ctx;
			m_saved_ctx.reset();
			break;
		case ContextStateOperation::PushClear:
			EXIT_IF(m_saved_ctx.has_value());
			m_saved_ctx.emplace(m_ctx);
			m_ctx.Reset();
			break;
	}
}

void CommandProcessor::BufferInit() {
	m_draws = 0;
	GetScheduler().Begin(m_ctx, m_ucfg, m_sh_ctx);
}

void CommandProcessor::BufferFlush() {
	GetScheduler().Flush();
	// The occlusion counters reach a guest that polls them without waiting for a later fence.
	m_renderer.GetOcclusionQueries().Publish();
}

void CommandProcessor::BufferWait() {
	BufferInit();
	GetScheduler().Finish();
}

void CommandProcessor::WaitForRewind(bool valid) {
	if (!valid) {
		if (Pm4SuspendTraceEnabled()) {
			LOGF("\tFLIPT pm4 suspend: REWIND invalid (loop pending)\n");
		}
		EXIT_IF(g_current_execution == nullptr);
		g_current_execution->m_rewind_wait   = true;
		g_current_execution->m_suspend_reason = Pm4SuspendReason::Rewind;
		SuspendPm4();
	}
}

bool TestWaitRegMemValue(uint64_t value, uint64_t ref, uint64_t mask, uint32_t func) {
	switch (func) {
		case 0: return true;
		case 1: return (value & mask) < ref;
		case 2: return (value & mask) <= ref;
		case 3: return (value & mask) == ref;
		case 4: return (value & mask) != ref;
		case 5: return (value & mask) >= ref;
		case 6: return (value & mask) > ref;
		default: EXIT("unknown wait compare function: %" PRIu32 "\n", func);
	}

	return false;
}

template <typename T>
void CommandProcessor::WaitRegMem(uint32_t func, const T* addr, T ref, T mask, uint32_t wait_op) {
	EXIT_IF(addr == nullptr);
	if ((wait_op & ~1u) != 0) {
		EXIT("unsupported wait_reg_mem operation: 0x%08" PRIx32 "\n", wait_op);
	}

	const T value = (reinterpret_cast<uintptr_t>(addr) & (alignof(T) - 1u)) == 0
	                    ? std::atomic_ref<T>(*const_cast<T*>(addr)).load(std::memory_order_acquire)
	                    : *addr;
	if (g_gpu_state != nullptr) {
		g_gpu_state->LedgerObserveWait(reinterpret_cast<uint64_t>(addr), value, ref, mask,
		                              sizeof(T), func);
	}
	if (!TestWaitRegMemValue(value, ref, mask, func)) {
		if (g_current_execution != nullptr) {
			g_current_execution->m_suspend_reason = Pm4SuspendReason::WaitRegMem;
		}
		if (Pm4SuspendTraceEnabled()) {
			LOGF("\tFLIPT pm4 suspend: WAIT_REG_MEM addr=0x%016" PRIx64 " value=0x%016" PRIx64
			     " ref=0x%016" PRIx64 " mask=0x%016" PRIx64 " func=%u\n",
			     reinterpret_cast<uint64_t>(addr), static_cast<uint64_t>(*addr),
			     static_cast<uint64_t>(ref), static_cast<uint64_t>(mask), func);
		}
		SuspendPm4();
	}
}

template void CommandProcessor::WaitRegMem<uint32_t>(uint32_t, const uint32_t*, uint32_t, uint32_t,
                                                     uint32_t);
template void CommandProcessor::WaitRegMem<uint64_t>(uint32_t, const uint64_t*, uint64_t, uint64_t,
                                                     uint32_t);

void CommandProcessor::MemSemaphore(uint64_t* counter, bool signal, bool write) {
	if (signal) {
		*counter = write ? 1u : *counter + 1u;
	} else if (*counter == 0) {
		if (g_current_execution != nullptr) {
			g_current_execution->m_suspend_reason = Pm4SuspendReason::MemSemaphore;
		}
		if (Pm4SuspendTraceEnabled()) {
			LOGF("\tFLIPT pm4 suspend: MEM_SEMAPHORE addr=0x%016" PRIx64 " counter=0\n",
			     reinterpret_cast<uint64_t>(counter));
		}
		SuspendPm4();
	} else {
		(*counter)--;
	}
}

void CommandProcessor::WriteData(uint64_t dst, const uint32_t* src, uint32_t dw_num,
                                 uint32_t write_control) {
	const uint32_t dst_sel = ((write_control >> 30u) & 0x1u) | ((write_control >> 7u) & 0x1eu);
	const bool     write_one_address = ((write_control >> 16u) & 0x1u) != 0;

	switch (dst_sel) {
		case 0:
		case 2:
		case 4:
		case 5:
		case 6: break;
		default: EXIT("unsupported writeData destination selector 0x%02" PRIx32 "\n", dst_sel);
	}

	// A GDS destination is a 16-bit DWORD offset.
	if (dst_sel == 6) {
		for (uint32_t i = 0; i < dw_num; i++, dst += !write_one_address) {
			m_renderer.GetBufferCache().FillBuffer((dst & 0xffffu) * 4u, 4u, src[i], true);
		}
		return;
	}

	// Completion labels can be reused immediately; memcpy may write a destination twice.
	auto* output = reinterpret_cast<volatile uint32_t*>(dst);
	for (uint32_t i = 0; i < dw_num; i++) {
		if ((reinterpret_cast<uintptr_t>(output) & (alignof(uint32_t) - 1u)) == 0) {
			std::atomic_ref<uint32_t>(*const_cast<uint32_t*>(output))
			    .store(src[i], std::memory_order_release);
		} else {
			*output = src[i];
		}
		if (g_gpu_state != nullptr) {
			g_gpu_state->LedgerObserveWrite(reinterpret_cast<uint64_t>(output), src[i],
			                               sizeof(uint32_t), false);
		}
		output += !write_one_address;
	}
	if (Pm4SuspendTraceEnabled()) {
		static std::atomic<uint32_t> logged {0};
		if (logged.fetch_add(1, std::memory_order_relaxed) < 100000 && dw_num != 0) {
			LOGF("\tFLIPT write_data: dst=0x%016" PRIx64 " value=0x%08" PRIx32 " dw_num=%u\n",
			     dst, src[0], dw_num);
		}
	}
}

void CommandProcessor::WriteReferenceClock(uint64_t dst_address, uint32_t num_bytes) {
	if (dst_address == 0 || (num_bytes != sizeof(uint32_t) && num_bytes != sizeof(uint64_t)) ||
	    (dst_address & (num_bytes - 1u)) != 0) {
		EXIT("invalid reference-clock copy, dst=0x%016" PRIx64 " size=%u\n", dst_address,
		     num_bytes);
	}
	const auto value = Sync::ReadReferenceClock();
	std::memcpy(reinterpret_cast<void*>(dst_address), &value, num_bytes);
	static std::atomic<uint32_t> clock_log_count {0};
	if (clock_log_count.fetch_add(1) < 64) {
		LOGF("\t copy_data reference clock: dst=0x%016" PRIx64 " value=0x%016" PRIx64
		     " size=%u\n",
		     dst_address, value, num_bytes);
	}
}

void CommandProcessor::GetLodStats(volatile uint32_t* dst, uint32_t size, bool reset) {
	auto& counters = m_renderer.GetRenderExecutor().m_mip_stats;
	// Each of up to 256 2-dword slots after the 16-dword header holds the clamped sample count
	// (dword 0 bits 0-23), the slot id (bits 24-31), the unclamped sample count (dword 1 bits 0-23)
	// and the finest mip sampled (bits 24-27, 15 for none). A non-zero header dword 0 then marks
	// the report complete.
	if (dst != nullptr && size >= 64) {
		const auto slots = std::min((size - 64) / 8, 256u);
		for (uint32_t slot = 0; slot < slots; slot++) {
			const auto& counter = counters[slot];
			dst[16 + slot * 2]  = (slot << 24u) | uint32_t {counter.clamped};
			dst[16 + slot * 2 + 1] =
			    (uint32_t {counter.finest_level} << 24u) | uint32_t {counter.unclamped};
		}
		dst[0] = 1;
	}
	if (reset) {
		counters = {};
	}
}

void CommandProcessor::DmaData(uint8_t dst_sel, uint64_t dst_address_or_offset, uint8_t src_sel,
                               uint64_t src_address_or_offset_or_immediate, uint32_t num_bytes) {
	if (num_bytes == 0) {
		return;
	}
	auto decode_gds = [](uint8_t selector, bool& is_gds) {
		switch (selector) {
			case 0:
			case 3: is_gds = false; return true;
			case 1: is_gds = true; return true;
			default: return false;
		}
	};
	if (dst_sel == 2) {
		// kNowhere discards the GL2 prefetch destination without a guest-visible write.
		if (src_sel != 3) {
			EXIT("unsupported dmaData nowhere source selector 0x%02" PRIx8 "\n", src_sel);
		}
		return;
	}
	bool dst_gds = false;
	if (!decode_gds(dst_sel, dst_gds)) {
		EXIT("unsupported dmaData destination selector 0x%02" PRIx8 "\n", dst_sel);
	}
	auto& buffer_cache = m_renderer.GetBufferCache();
	if (src_sel == 2) {
		buffer_cache.FillBuffer(
		    dst_address_or_offset, num_bytes,
		    static_cast<uint32_t>(src_address_or_offset_or_immediate & 0xffffffffu), dst_gds);
		return;
	}
	bool src_gds = false;
	if (!decode_gds(src_sel, src_gds)) {
		EXIT("unsupported dmaData source selector 0x%02" PRIx8 "\n", src_sel);
	}
	if (src_gds && dst_gds) {
		EXIT("unsupported dmaData GDS-to-GDS copy\n");
	}
	buffer_cache.CopyBuffer(dst_address_or_offset, src_address_or_offset_or_immediate, num_bytes,
	                        dst_gds, src_gds);
}

// Diagnostics: the cross-pipe gate packets a submitted ring contains, so a stalled frame
// batch shows which pipe waits which gate label and which queued submission would write
// it. Gates are the frame-counter label block the batches release and wait on. Slides
// over every dword instead of packet-walking and follows indirect-buffer chains: a
// submission can chain buffers whose handler-consumed sizes desync a strict walk, while
// the exact-header match below stays put. The gate-block address filter keeps false
// positives silent.
static void ScanSubmissionGates(uint32_t queue_id, std::span<const uint32_t> commands, int depth) {
	static std::atomic<uint32_t> logged {0};
	static std::atomic<uint32_t> dumped {0};
	static std::atomic<uint32_t> dumped_big {0};
	if (depth > 12 || logged.load(std::memory_order_relaxed) >= 50000 ||
	    commands.size() < 2) {
		return;
	}
	if (depth == 0) {
		const bool dump_small = dumped.fetch_add(1, std::memory_order_relaxed) < 4;
		const bool dump_big = commands.size() > 1000 &&
		                       dumped_big.fetch_add(1, std::memory_order_relaxed) < 16;
		if (dump_small || dump_big) {
			std::string raw;
			for (uint32_t i = 0; i < commands.size() && i < 32; i++) {
				raw += fmt::format("{:08x} ", commands[i]);
			}
			LOGF("\tFLIPT raw: q=%u dw=%zu head=[%s]\n", queue_id, commands.size(), raw.c_str());
		}
	} else if (depth == 1) {
		static std::atomic<uint32_t> dumped_chain {0};
		if (dumped_chain.fetch_add(1, std::memory_order_relaxed) < 24) {
			std::string raw;
			for (uint32_t i = 0; i < commands.size() && i < 40; i++) {
				raw += fmt::format("{:08x} ", commands[i]);
			}
			LOGF("\tFLIPT chain: q=%u dw=%zu head=[%s]\n", queue_id, commands.size(),
			     raw.c_str());
		}
	}
	const auto log_line = [&]() { logged.fetch_add(1, std::memory_order_relaxed); };
	const auto in_gate_block = [](uint64_t address) {
		// The frame-counter label block: 0x1004278000-style labels (0x10_0427_xxxx).
		return address >= 0x1004200000ull && address < 0x1004300000ull;
	};
	// Each case checks its own packet bounds: a shared off+7 bound would miss the
	// short chain packets that close a small submission.
	for (uint32_t off = 0; off + 1 < commands.size(); off++) {
		// Predicated packets carry the predicate in bit 0; the CP masks it before dispatch.
		const auto header = commands[off] & ~1u;
		const auto opcode  = (header >> 8u) & 0xffu;
		const auto* payload = commands.data() + off + 1;
		switch (opcode) {
			case 0x49u: // IT_RELEASE_MEM
				if (header == 0xc0064900u && off + 6 < commands.size()) {
					const auto address =
					    (payload[2] & ~0x3u) | (static_cast<uint64_t>(payload[3]) << 32u);
					if (in_gate_block(address)) {
						const auto datum =
						    payload[4] | (static_cast<uint64_t>(payload[5]) << 32u);
						log_line();
						LOGF("\tFLIPT scan: q=%u release addr=0x%016" PRIx64
						     " data=0x%016" PRIx64 " int_sel=%u\n",
						     queue_id, address, datum, (payload[1] >> 24u) & 0x7u);
					}
				}
				break;
			case 0x3cu: // IT_WAIT_REG_MEM
			case 0x93u: // IT_WAIT_REG_MEM_64
				if ((header == 0xc0053c00u || header == 0xc0079300u) &&
				    off + 6 < commands.size()) {
					const auto address = (payload[1] & ~0x7u) |
					                     (static_cast<uint64_t>(payload[2] & 0x3ffffu) << 32u);
					if (in_gate_block(address)) {
						log_line();
						LOGF("\tFLIPT scan: q=%u wait addr=0x%016" PRIx64
						     " ref=0x%016" PRIx64 " ctrl=0x%08" PRIx32 "\n",
						     queue_id, address,
						     payload[3] | (static_cast<uint64_t>(payload[4]) << 32u),
						     payload[0]);
					}
				}
				break;
			case 0x59u: // IT_REWIND
				if (header == 0xc0005900u && off + 1 < commands.size()) {
					log_line();
					LOGF("\tFLIPT scan: q=%u rewind valid=%d payload=0x%08" PRIx32 "\n",
					     queue_id, static_cast<int>((payload[0] & 0x80000000u) != 0),
					     payload[0]);
				}
				break;
			case 0x3fu: { // IT_INDIRECT_BUFFER, or a branch when the length is 14
				const auto len = Pm4::PacketSizeDw(header);
				if (len == 14u && off + 13 < commands.size()) {
					// A branch: log the compare and walk both targets.
					const auto compare =
					    (payload[1] & 0xfffffff8u) | (static_cast<uint64_t>(payload[2]) << 32u);
					const auto reference =
					    payload[5] | (static_cast<uint64_t>(payload[6]) << 32u);
					const auto function = (payload[0] >> 8u) & 0x7u;
					log_line();
					LOGF("\tFLIPT scan: q=%u branch compare=0x%016" PRIx64
					     " ref=0x%016" PRIx64 " func=%u\n",
					     queue_id, compare, reference, function);
					const auto* then_buffer = reinterpret_cast<const uint32_t*>(
					    (payload[7] & 0xfffffffcu) | (static_cast<uint64_t>(payload[8]) << 32u));
					const auto then_num_dw = payload[9] & 0xfffffu;
					if (then_buffer != nullptr && then_num_dw != 0) {
						ScanSubmissionGates(queue_id, {then_buffer, then_num_dw}, depth + 1);
					}
					const auto* else_buffer = reinterpret_cast<const uint32_t*>(
					    (payload[10] & 0xfffffffcu) | (static_cast<uint64_t>(payload[11]) << 32u));
					const auto else_num_dw = payload[12] & 0xfffffu;
					if (else_buffer != nullptr && else_num_dw != 0) {
						ScanSubmissionGates(queue_id, {else_buffer, else_num_dw}, depth + 1);
					}
				} else if (len == 4u && off + 3 < commands.size()) {
					const auto* indirect_buffer = reinterpret_cast<const uint32_t*>(
					    (payload[0] & ~0x3u) | (static_cast<uint64_t>(payload[1]) << 32u));
					const auto indirect_num_dw = payload[2] & 0xfffffu;
					if (indirect_buffer != nullptr && indirect_num_dw != 0) {
						ScanSubmissionGates(queue_id, {indirect_buffer, indirect_num_dw},
						                    depth + 1);
					}
				}
				break;
			}
			default: break;
		}
	}
}

void GuestGpu::Enqueue(Submission submission) {
	static std::atomic<uint64_t> next_sequence {0};
	submission.sequence = next_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
	if (Loader::TransitionRingEnabled() && submission.type == SubmissionType::Commands) {
		Loader::TransitionRingRecordAgc(
		    submission.queue_id >= ComputeQueueBase ? Loader::TransitionRingKind::AgcAcb
		                                            : Loader::TransitionRingKind::AgcDcb,
		    submission.provenance.api, submission.queue_id, submission.sequence,
		    submission.provenance.guest_thread, submission.provenance.caller,
		    submission.provenance.packet, reinterpret_cast<uint64_t>(submission.commands.data()));
	}
	if (StallTopologyEnabled() && submission.type == SubmissionType::Commands) {
		submission.hash_enqueue = HashCommandDwords(submission.commands);
	}
	if (Pm4SuspendTraceEnabled()) {
		static std::atomic<uint32_t> enqueued {0};
		if (enqueued.fetch_add(1, std::memory_order_relaxed) < 100000) {
			LOGF("\tFLIPT enqueue: queue=%u type=%d dwords=%zu\n", submission.queue_id,
			     static_cast<int>(submission.type), submission.commands.size());
		}
		if (submission.type == SubmissionType::Commands) {
			ScanSubmissionGates(submission.queue_id, submission.commands, 0);
		}
	}
	LedgerEnqueue(submission);
	// Speculation: copy the span outside the queue lock. The GPU thread later walks it
	// through a shadow processor and posts the dispatches' compile jobs before execution
	// reaches them. The copy is bounded; anything larger simply is not speculated.
	PrefetchRequest prefetch_request;
	bool            prefetch_copy = false;
	if (PrefetchEnabled() && submission.type == SubmissionType::Commands &&
	    submission.commands.size() >= 2 &&
	    submission.commands.size() <= PrefetchSpanLimitDw) {
		prefetch_request.queue_id = submission.queue_id;
		prefetch_request.commands.assign(submission.commands.begin(), submission.commands.end());
		prefetch_copy = true;
	}
	Common::LockGuard lock(m_queue_mutex);
	EXIT_IF(!m_accepting);
	if (PrefetchEnabled()) {
		if (prefetch_copy &&
		    m_prefetch_pending_dw + prefetch_request.commands.size() <= PrefetchBacklogLimitDw) {
			m_prefetch_pending_dw += prefetch_request.commands.size();
			m_prefetch_requests.push_back(std::move(prefetch_request));
		} else if (submission.type == SubmissionType::SuspendPoint) {
			// The real CP is reset at the frame boundary; the shadow follows it.
			PrefetchRequest reset_request;
			reset_request.queue_id = submission.queue_id;
			reset_request.reset    = true;
			m_prefetch_requests.push_back(std::move(reset_request));
		}
	}
	if (submission.type == SubmissionType::FlipPreparation) {
		// The always-drained control-plane lane: never blocked behind a gfx front.
		m_flip_preps.push_back(std::move(submission));
	} else {
		m_queues[submission.queue_id].push_back(std::move(submission));
	}
	m_submission_count++;
	m_work_available.Signal();
}

void GuestGpu::WaitForIdle() {
	EXIT_IF(IsGpuThread() || CommandScheduler::InDeferredOperation());
	Common::LockGuard lock(m_queue_mutex);
	while (m_processing || !m_commands.empty() || m_submission_count != 0) {
		m_idle.Wait(&m_queue_mutex);
	}
}

void GuestGpu::ThreadRun(void* data) {
	auto* gpu = static_cast<GuestGpu*>(data);
	EXIT_IF(gpu == nullptr);
	KYTY_PROFILER_THREAD("Thread_Gpu");
	g_gpu_state = gpu;
	if (const auto processor = Common::Thread::ReserveCoreForCurrentThread(); processor >= 0) {
		Log::WriteToConsoleAndLog(fmt::format(
		    "GPU: command processor assigned to the core of logical processor {}.\n", processor));
	}

	for (;;) {
		g_gpu_thread_iterations.fetch_add(1, std::memory_order_relaxed);
		// Run speculative compiles ahead of the ring: while this thread was occupied (or
		// waiting on its own compile), newly enqueued submissions have had time to queue,
		// so their dispatches' modules can be built before execution reaches them.
		SetGpuThreadPhase(GpuThreadPhase::Prefetch);
		const auto prefetch_begin = Common::SteadyNs();
		gpu->RunPrefetch();
		g_prefetch_ns.fetch_add(Common::SteadyNs() - prefetch_begin, std::memory_order_relaxed);
		if (Pm4SuspendTraceEnabled()) {
			static std::atomic<uint64_t> next_heartbeat_ns {0};
			const uint64_t              now = Common::SteadyNs();
			if (now >= next_heartbeat_ns.load(std::memory_order_relaxed)) {
				next_heartbeat_ns.store(now + 2000000000, std::memory_order_relaxed);
				Common::LockGuard lock(gpu->m_queue_mutex);
				size_t queued = 0, blocked = 0;
				std::string queues;
				for (uint32_t id = 0; id < QueueCount; id++) {
					auto& queue = gpu->m_queues[id];
					if (queue.empty()) {
						continue;
					}
					queued += queue.size();
					if (queue.front().blocked) {
						blocked++;
					}
					queues += fmt::format(" q{}={}{}", id, queue.size(),
					                      queue.front().blocked ? "B" : "");
				}
				LOGF("\tFLIPT gpu heartbeat: iters=%llu submissions=%u queued=%zu"
				     " blocked-fronts=%zu commands=%u processing=%d flip_preps=%zu queues:%s\n",
				     static_cast<unsigned long long>(
				         g_gpu_thread_iterations.load(std::memory_order_relaxed)),
				     gpu->m_submission_count, queued, blocked,
				     gpu->m_pending_commands.load(), static_cast<int>(gpu->m_processing),
			     gpu->m_flip_preps.size(), queues.c_str());
			}
		}
		if (StallHeartbeatEnabled()) {
			// A cheap pick-loop heartbeat (no per-event traces): names the round-robin
			// cursor and every queue front's type, so a stall dump pair shows whether
			// picks happen and which front the pick loop refuses.
			static std::atomic<uint64_t> next_pick_heartbeat_ns {0};
			const uint64_t              now = Common::SteadyNs();
			if (now >= next_pick_heartbeat_ns.load(std::memory_order_relaxed)) {
				next_pick_heartbeat_ns.store(now + 2000000000, std::memory_order_relaxed);
				Common::LockGuard lock(gpu->m_queue_mutex);
				std::string queues;
				for (uint32_t id = 0; id < QueueCount; id++) {
					auto& queue = gpu->m_queues[id];
					if (!queue.empty()) {
						queues += fmt::format(" q{}={}/{}{}", id, queue.size(),
						                      static_cast<int>(queue.front().type),
						                      queue.front().blocked ? "B" : "");
					}
				}
				std::printf("--- gpu heartbeat: next_queue=%u queues:%s---\n",
				            gpu->m_next_queue, queues.c_str());
				std::fflush(stdout);
			}
		}
		Submission                   submission;
		Common::UniqueFunction<void> command;
		bool                         should_stop = false;
		{
			Common::LockGuard lock(gpu->m_queue_mutex);
			while (gpu->m_commands.empty() && gpu->m_submission_count == 0 && !gpu->m_stopping) {
				gpu->m_processing = false;
				SetGpuThreadPhase(GpuThreadPhase::Idle);
				gpu->m_idle.Signal();
				gpu->m_work_available.Wait(&gpu->m_queue_mutex);
			}
			if (gpu->m_stopping && gpu->m_commands.empty() && gpu->m_submission_count == 0) {
				gpu->m_processing = false;
				gpu->m_idle.SignalAll();
				should_stop = true;
		} else if (!gpu->m_commands.empty()) {
			if (Pm4SuspendTraceEnabled()) {
				static std::atomic<uint32_t> pops {0};
				if (pops.fetch_add(1, std::memory_order_relaxed) < 100000) {
					LOGF("\tFLIPT gpu command-priority pop (queues starve)\n");
				}
			}
			command = std::move(gpu->m_commands.front());
				gpu->m_commands.pop_front();
				EXIT_IF(gpu->m_pending_commands.fetch_sub(1, std::memory_order_acq_rel) == 0);
				gpu->m_processing = true;
			} else {
				// The control-plane lane drains first, so flip preparations are never
				// starved by a blocked gfx front while cross-pipe waits resolve.
				if (!gpu->m_flip_preps.empty()) {
					submission = std::move(gpu->m_flip_preps.front());
					gpu->m_flip_preps.pop_front();
					gpu->m_submission_count--;
					gpu->m_processing = true;
				} else {
				int selected_queue = -1;
				for (uint32_t offset = 0; offset < QueueCount; offset++) {
					const auto id = (gpu->m_next_queue + offset) % QueueCount;
					if (!gpu->m_queues[id].empty() && !gpu->m_queues[id].front().blocked) {
						selected_queue = static_cast<int>(id);
						break;
					}
				}
			if (selected_queue >= 0) {
			auto& queue = gpu->m_queues[static_cast<uint32_t>(selected_queue)];
			if (Pm4SuspendTraceEnabled()) {
				static std::atomic<uint32_t> picks {0};
				if (picks.fetch_add(1, std::memory_order_relaxed) < 100000) {
					LOGF("\tFLIPT gpu select: queue=%u size=%zu\n", selected_queue, queue.size());
				}
			}
			submission  = std::move(queue.front());
				queue.pop_front();
				gpu->m_submission_count--;
				gpu->m_next_queue = (static_cast<uint32_t>(selected_queue) + 1) % QueueCount;
				gpu->m_processing = true;
			} else {
				// Head-of-line unblocking: a cross-pipe wait at a queue front blocks the
				// writers queued behind it on the same queue, so the wait chain never gets
				// its increment. Process one queued-behind submission, out of order, while
				// the fronts stay blocked.
				static const bool hol_unblock =
				    std::getenv("KYTY_HOL_UNBLOCK") != nullptr;
				bool picked = false;
				if (hol_unblock) {
					for (uint32_t offset = 0; offset < QueueCount && !picked; offset++) {
						const auto id = (gpu->m_next_queue + offset) % QueueCount;
						auto&      queue2 = gpu->m_queues[id];
						if (queue2.size() >= 2) {
							// The out-of-order pick needs the front's pending base
							// assignments to see the state it would after the front runs.
							GuestGpu::ApplyPendingBasePackets(gpu->GetProcessor(id),
							                                  queue2.front());
							submission           = std::move(queue2[1]);
							submission.rear_front = false;
							queue2.erase(queue2.begin() + 1);
							gpu->m_submission_count--;
							// Rotate past this queue so a suspending rear pick does not
							// monopolize the unblock slot.
							gpu->m_next_queue = (id + 1) % QueueCount;
							gpu->m_processing = true;
							picked = true;
							if (Pm4SuspendTraceEnabled()) {
								static std::atomic<uint32_t> rears {0};
								if (rears.fetch_add(1, std::memory_order_relaxed) < 4096) {
									LOGF("\tFLIPT gpu hol-unblock: queue=%u\n", id);
								}
							}
						}
					}
				}
				if (!picked) {
					if (Pm4SuspendTraceEnabled()) {
						LOGF("\tFLIPT gpu all-fronts-blocked: waiting 100ms\n");
					}
					gpu->m_processing = false;
					SetGpuThreadPhase(GpuThreadPhase::AllBlocked);
					gpu->m_work_available.WaitFor(&gpu->m_queue_mutex, 100);
					for (auto& queue: gpu->m_queues) {
						if (!queue.empty()) {
							queue.front().blocked = false;
						}
					}
					continue;
				}
			}
			}
			}
		}
		if (should_stop) {
			gpu->m_gfx_cp->BufferWait();
			g_gpu_state = nullptr;
			return;
		}

		if (command) {
			{
				Common::DebugCounters::ScopedTimer busy(
				    Common::DebugCounters::Counter::GpuThreadBusyNs);
				SetGpuThreadPhase(GpuThreadPhase::Command);
				command();
			}
			g_commands_run.fetch_add(1, std::memory_order_relaxed);
			g_gpu_progress.fetch_add(1, std::memory_order_relaxed);
		
			Common::LockGuard lock(gpu->m_queue_mutex);
			gpu->m_processing = false;
			if (gpu->m_commands.empty() && gpu->m_submission_count == 0) {
				gpu->m_idle.SignalAll();
			}
			continue;
		}

		const auto process_begin = Common::SteadyNs();
		const bool complete = [&] {
			Common::DebugCounters::ScopedTimer busy(
			    Common::DebugCounters::Counter::GpuThreadBusyNs);
			SetGpuThreadPhase(GpuThreadPhase::Process, submission.queue_id);
			g_current_queue_id       = submission.queue_id;
			g_current_submission_seq = submission.sequence;
			gpu->LedgerStateChange(submission.sequence, LedgerState::Selected);
			return gpu->Process(submission);
		}();
		{
			const auto elapsed = Common::SteadyNs() - process_begin;
			g_process_ns.fetch_add(elapsed, std::memory_order_relaxed);
			auto peak = g_process_ns_max.load(std::memory_order_relaxed);
			while (peak < elapsed && !g_process_ns_max.compare_exchange_weak(
			                             peak, elapsed, std::memory_order_relaxed)) {
			}
			g_last_process_queue.store(submission.queue_id, std::memory_order_relaxed);
			g_last_process_type.store(static_cast<uint32_t>(submission.type),
			                          std::memory_order_relaxed);
			g_last_process_ns.store(elapsed, std::memory_order_relaxed);
			if (submission.type == SubmissionType::FlipPreparation) {
				g_flip_preps_run.fetch_add(1, std::memory_order_relaxed);
			} else if (submission.type == SubmissionType::SuspendPoint) {
				g_suspend_points_run.fetch_add(1, std::memory_order_relaxed);
			}
		}

		// A suspend point released while the queue lock is up: drained out of order below.
		std::vector<Submission> drained_points;
		{
			Common::LockGuard lock(gpu->m_queue_mutex);
			if (!complete) {
				gpu->LedgerStateChange(submission.sequence, LedgerState::Suspended,
				                       submission.execution.m_suspend_reason);
				if (Pm4SuspendTraceEnabled()) {
					static std::atomic<uint32_t> requeued {0};
					if (requeued.fetch_add(1, std::memory_order_relaxed) < 50000) {
						uint32_t packet = 0, opcode = 0xff, off = 0, total = 0;
						size_t  depth = submission.execution.m_buffer_stack.size();
						if (!submission.execution.m_buffer_stack.empty()) {
							const auto& cursor = submission.execution.m_buffer_stack.back();
							off   = cursor.offset_dw;
							total = static_cast<uint32_t>(cursor.commands.size());
							if (off < total) {
								packet = cursor.commands[off];
								opcode = (packet >> 8u) & 0xffu;
							}
						}
						LOGF("\tFLIPT pm4 requeue-blocked: queue=%u type=%d reason=%u"
						     " packet=0x%08" PRIx32 " op=0x%02" PRIx32 " off=%u/%u depth=%zu\n",
						     submission.queue_id, static_cast<int>(submission.type),
						     static_cast<uint32_t>(submission.execution.m_suspend_reason), packet,
						     opcode, off, total, depth);
					}
				}
				// KYTY_STALL_TOPOLOGY: whether a ring waiting on an async compile advances
				// its cursor between retries (slow forward progress) or livelocks at one
				// packet (the retry never resolves the same dependency). Sampled once a
				// second so the GPU thread is not perturbed.
				if (StallTopologyEnabled() &&
				    submission.execution.m_suspend_reason == Pm4SuspendReason::AsyncPipeline) {
					static std::atomic<uint64_t> next_ns {0};
					static uint32_t              last_off[QueueCount] {};
					static uint32_t              last_total[QueueCount] {};
					static uint8_t               seen[QueueCount] {};
					constexpr uint64_t           interval_ns = 1000000000ull;
					uint32_t                     off = 0, total = 0;
					if (!submission.execution.m_buffer_stack.empty()) {
						const auto& cursor = submission.execution.m_buffer_stack.back();
						off   = cursor.offset_dw;
						total = static_cast<uint32_t>(cursor.commands.size());
					}
					const auto now  = static_cast<uint64_t>(
					    std::chrono::duration_cast<std::chrono::nanoseconds>(
					        std::chrono::steady_clock::now().time_since_epoch()).count());
					auto due = next_ns.load(std::memory_order_relaxed);
					if (now >= due && next_ns.compare_exchange_strong(due, now + interval_ns,
					                                                  std::memory_order_relaxed)) {
						const auto queue = submission.queue_id;
						const bool same  = queue < QueueCount && seen[queue] != 0 &&
						                  last_off[queue] == off && last_total[queue] == total;
						LOGF("\tFLIPT async-requeue: queue=%u off=%u/%u depth=%zu same=%d\n",
						     queue, off, total, submission.execution.m_buffer_stack.size(),
						     static_cast<int>(same));
						if (queue < QueueCount) {
							last_off[queue]   = off;
							last_total[queue] = total;
							seen[queue]       = 1;
						}
					}
				}
				// An unarmed rewind is the CP idling at the ring wrap, not a data
				// dependency: the lap is drained. The suspend points directly behind the
				// front name that same lap boundary, so they have been reached in every
				// sense that the guest can observe, and holding them behind the idling
				// front deadlocks the ring filler on its semaphore (nothing then re-arms
				// the rewind). Run them out of order, but only until a command
				// submission: its own lap has not run yet.
				if (submission.type == SubmissionType::Commands &&
				    submission.execution.m_rewind_wait && submission.rear_front) {
					// The front is popped while it runs: queue[0] is the submission behind it.
					auto& queue = gpu->m_queues[submission.queue_id];
					size_t extracted = 0;
					while (extracted < queue.size() &&
					       queue[extracted].type == SubmissionType::SuspendPoint) {
						extracted++;
					}
					for (size_t i = 0; i < extracted; i++) {
						drained_points.push_back(std::move(queue.front()));
						queue.pop_front();
						gpu->m_submission_count--;
					}
					if (Pm4SuspendTraceEnabled() && extracted != 0) {
						static std::atomic<uint32_t> drained {0};
						if (drained.fetch_add(1, std::memory_order_relaxed) < 4096) {
							LOGF("\tFLIPT pm4 rewind-drained: queue=%u points=%zu\n",
							     submission.queue_id, extracted);
						}
					}
				}
				submission.blocked = true;
				auto& requeue = gpu->m_queues[submission.queue_id];
				if (submission.rear_front) {
					requeue.push_front(std::move(submission));
				} else {
					// An out-of-order pick suspended too: it returns behind the blocked front.
					requeue.insert(requeue.begin() + 1, std::move(submission));
				}
				gpu->m_submission_count++;
				gpu->LedgerStateChange(submission.sequence, LedgerState::Requeued,
				                       submission.execution.m_suspend_reason);
			} else {
				gpu->LedgerStateChange(submission.sequence, LedgerState::Completed);
				for (auto& queue: gpu->m_queues) {
					if (!queue.empty()) {
						queue.front().blocked = false;
					}
				}
				g_gpu_progress.fetch_add(1, std::memory_order_relaxed);
							if (submission.type == SubmissionType::Commands) {
					g_pm4_completions.fetch_add(1, std::memory_order_relaxed);
				}
			}
			gpu->m_processing = false;
			if (gpu->m_commands.empty() && gpu->m_submission_count == 0) {
				gpu->m_idle.SignalAll();
			}
		}
		for (auto& point: drained_points) {
			gpu->LedgerStateChange(point.sequence, LedgerState::Drained);
			// The suspend point's own processing: age caches and release the filler.
			SetGpuThreadPhase(GpuThreadPhase::Drain);
			(void)gpu->Process(point);
			g_suspend_points_run.fetch_add(1, std::memory_order_relaxed);
			g_gpu_progress.fetch_add(1, std::memory_order_relaxed);
				}
	}
}

// Applies a blocked front's pending base assignments to its queue's CP (see the header):
// the out-of-order pick behind it must see the same bases it would after the front runs.
void GuestGpu::ApplyPendingBasePackets(CommandProcessor& cp, const Submission& front) {
	const auto apply = [&](std::span<const uint32_t> commands, uint32_t begin) {
		for (uint32_t off = begin; off < commands.size();) {
			const auto header = commands[off];
			if (header == 0x80000000u || Pm4::PacketSizeDw(header) == 1u) {
				off += 1;
				continue;
			}
			const auto len = Pm4::PacketSizeDw(header);
			if (off + len > commands.size()) {
				return;
			}
			const auto* payload = commands.data() + off + 1;
			const auto opcode   = (header >> 8u) & 0xffu;
			if ((header & 1u) == 0u) {
				if (opcode == Pm4::IT_SET_BASE && len == 4u) {
					const auto base_index  = payload[0] & 0xfu;
					const auto shader_type = (header >> 1u) & 0x3u;
					const auto base_addr   = (payload[1] & ~0x7ull) |
					                         (static_cast<uint64_t>(payload[2] & 0xffffu) << 32u);
					if (base_index == 1u && shader_type <= 1u) {
						if (shader_type == 0u) {
							cp.SetDrawIndirectArgsBaseAddress(base_addr);
						} else {
							cp.SetDispatchIndirectArgsBaseAddress(base_addr);
						}
					}
				} else if (opcode == Pm4::IT_INDEX_BASE && len == 3u) {
					cp.SetIndexBaseAddress(payload[0] |
					                        (static_cast<uint64_t>(payload[1]) << 32u));
				}
			}
			off += len;
		}
	};
	const auto& stack = front.execution.m_buffer_stack;
	for (size_t i = 0; i < stack.size(); i++) {
		apply(stack[i].commands, i + 1 == stack.size() ? stack[i].offset_dw : 0);
	}
}

bool GuestGpu::Process(Submission& submission) {
	auto& cp = GetProcessor(submission.queue_id);

	cp.BufferInit();
	bool complete = true;

	switch (submission.type) {
		case SubmissionType::Commands:
			complete =
			    cp.Process(submission.execution, submission.commands) == Pm4ProcessResult::Complete;
			if (submission.execution.MadeProgress()) {
				cp.BufferFlush();
			}
			break;
		case SubmissionType::FlipPreparation:
			cp.PrepareCpuFlip(submission.flip_request_id);
			break;
		case SubmissionType::SuspendPoint:
			// Age caches at the frame boundary, not once per command list.
			m_renderer.RunGarbageCollector();
			cp.BufferFlush();
			cp.Reset();
			// Like completion labels, the point has executed once the CP has submitted every
			// packet before it, without waiting for the host GPU.
			m_suspend_point_ready.release();
			break;
	}

	return complete;
}

Pm4ProcessResult CommandProcessor::Process(Pm4Execution&             execution,
                                           std::span<const uint32_t> commands) {
	KYTY_PROFILER_BLOCK("CommandProcessor::Process");
	EXIT_IF(g_current_execution != nullptr);
	EXIT_IF(commands.size() > UINT32_MAX);
	if (execution.m_buffer_stack.empty() && !commands.empty()) {
		execution.m_buffer_stack.push_back({commands});
		if (g_gpu_state != nullptr) g_gpu_state->LedgerEnterSpan(commands, false);
	}
	execution.m_suspended     = false;
	execution.m_made_progress = false;
	execution.m_rewind_wait   = false;
	execution.m_suspend_reason = Pm4SuspendReason::None;

	struct ExecutionScope {
		explicit ExecutionScope(Pm4Execution& execution) { g_current_execution = &execution; }
		~ExecutionScope() { g_current_execution = nullptr; }
	} execution_scope(execution);

	ProcessPm4(execution);
	return execution.m_buffer_stack.empty() ? Pm4ProcessResult::Complete
	                                        : Pm4ProcessResult::Blocked;
}

void CommandProcessor::ProcessIndirectBuffer(std::span<const uint32_t> commands, bool chain) {
	EXIT_IF(g_current_execution == nullptr);
	EXIT_IF(!g_current_execution->m_next_buffer.empty());
	g_current_execution->m_next_buffer = commands;
	if (g_gpu_state != nullptr) g_gpu_state->LedgerEnterSpan(commands, true);
	g_current_execution->m_chain       = chain;
}

void CommandProcessor::SuspendPm4() {
	EXIT_IF(g_current_execution == nullptr);
	g_current_execution->m_suspended = true;
}

void CommandProcessor::ProcessPm4(Pm4Execution& execution) {
	const bool debug_dump = graphics_debug_dump_enabled();
	while (!execution.m_buffer_stack.empty()) {
		if (g_gpu_state != nullptr) {
			g_gpu_state->ProcessCommands();
		}
		auto& cursor = execution.m_buffer_stack.back();
		if (cursor.offset_dw == cursor.commands.size()) {
			execution.m_buffer_stack.pop_back();
			continue;
		}

		const auto* const packet        = cursor.commands.data() + cursor.offset_dw;
		const auto        total_dw      = static_cast<uint32_t>(cursor.commands.size());
		const auto        remaining_dw  = total_dw - cursor.offset_dw;
		const auto        packet_header = packet[0];
		const auto        opcode        = (packet_header >> 8u) & 0xffu;

		if (packet_header == 0x80000000u || Pm4::PacketSizeDw(packet_header) == 1u) {
			cursor.offset_dw++;
			execution.m_made_progress = true;
			continue;
		}

		EXIT_NOT_IMPLEMENTED(remaining_dw < 2);

		if (debug_dump) {
			LOGF("CP packet: offset=0x%05" PRIx32 " cmd_id=0x%08" PRIx32 " op=0x%02" PRIx32
			     " len=%" PRIu32 "\n",
			     cursor.offset_dw, packet_header, opcode, KYTY_PM4_LEN(packet_header));
		}

		if ((packet_header & 1u) != 0 && ShouldSkipPredicatedPackets()) {
			auto packet_dw = KYTY_PM4_LEN(packet_header);
			EXIT_NOT_IMPLEMENTED(packet_dw > remaining_dw);
			cursor.offset_dw += packet_dw;
			execution.m_made_progress = true;
			continue;
		}

		auto handler = g_cp_op_func[opcode];

		if (handler == nullptr) {
			const auto offset = cursor.offset_dw;
			LOGF("unknown PM4 packet: data=0x%016" PRIx64 ", num_dw=%" PRIu32
			     ", offset=0x%05" PRIx32 ", current=0x%016" PRIx64 "\n",
			     reinterpret_cast<uint64_t>(packet - offset), total_dw, offset,
			     reinterpret_cast<uint64_t>(packet));
			const auto  dump_begin = (offset > 8 ? offset - 8 : 0);
			const auto  dump_end   = std::min<uint32_t>(total_dw, offset + 16);
			auto* const base       = packet - offset;
			for (uint32_t i = dump_begin; i < dump_end; i++) {
				LOGF("\t%05" PRIx32 "%s %08" PRIx32 "\n", i, (i == offset ? ":" : " "), base[i]);
			}
			EXIT("unknown op\n\t%05" PRIx32 ":\n\tcmd_id = %08" PRIx32 "\n", offset, packet_header);
		}

		if (!g_cp_op_keeps_draw_window[opcode]) {
			m_renderer.GetBufferCache().EndDrawWindow();
		}
		const auto packet_dw =
		    handler(*this, packet_header & ~1u, packet + 1, remaining_dw, total_dw) + 1;
		EXIT_IF(packet_dw > remaining_dw);
		if (execution.m_suspended) {
			return;
		}
		cursor.offset_dw += packet_dw;
		execution.m_made_progress = true;
		if (!execution.m_next_buffer.empty()) {
			// Chains and taken branches reuse the fetcher; only calls retain a return cursor.
			if (execution.m_chain) {
				cursor = {execution.m_next_buffer};
			} else {
				execution.m_buffer_stack.push_back({execution.m_next_buffer});
			}
			execution.m_next_buffer = {};
		}
	}
}

void CommandProcessor::SetIndexType(uint32_t index_type_and_size) {
	m_index_type_and_size = index_type_and_size & 0x3u;
}

void CommandProcessor::SetIndexBaseAddress(uint64_t index_base_addr) {
	m_index_base_addr = index_base_addr;
}

void CommandProcessor::SetIndexBufferSize(uint32_t index_buffer_size) {
	m_index_buffer_size = index_buffer_size;
}

void CommandProcessor::SetDrawIndirectArgsBaseAddress(uint64_t draw_indirect_args_base_addr) {
	m_draw_indirect_args_base_addr = draw_indirect_args_base_addr;
}

void CommandProcessor::SetDispatchIndirectArgsBaseAddress(
    uint64_t dispatch_indirect_args_base_addr) {
	m_dispatch_indirect_args_base_addr = dispatch_indirect_args_base_addr;
}

void CommandProcessor::SetNumInstances(uint32_t num_instances) {
	if (num_instances == 0) {
		num_instances = 1;
	}

	m_num_instances      = num_instances;
	m_num_instances_addr = 0;
}

uint32_t CommandProcessor::NumInstances() {
	if (m_num_instances_addr != 0) {
		m_num_instances      = *reinterpret_cast<const uint32_t*>(m_num_instances_addr);
		m_num_instances_addr = 0;
	}
	return m_num_instances;
}

void CommandProcessor::SetPredication(uint32_t condition, uint32_t op, uint32_t wait_op,
                                      const volatile void* address) {
	uint64_t value = 0;

	switch (op) {
		case 0x00:
			m_predicate_skip = false;
			return;
		case 0x01: {
			EXIT_NOT_IMPLEMENTED(address == nullptr);
			m_renderer.GetOcclusionQueries().Publish();
			// One begin/end pair per DB; bit 63 marks each counter ready.
			constexpr uint64_t ready_bit = 1ull << 63u;
			const auto* results = reinterpret_cast<const volatile uint64_t*>(address);
			for (uint32_t db = 0; db < 16u; db++) {
				const auto begin = results[db * 2u];
				const auto end   = results[db * 2u + 1u];
				if ((begin & end & ready_bit) == 0) {
					if (wait_op == 0) {
						if (g_current_execution != nullptr) {
							g_current_execution->m_suspend_reason =
							    Pm4SuspendReason::Predication;
						}
						if (Pm4SuspendTraceEnabled()) {
							LOGF("\tFLIPT pm4 suspend: SET_PREDICATION addr=0x%016" PRIx64
							     " db=%u begin=0x%016" PRIx64 " end=0x%016" PRIx64 "\n",
							     reinterpret_cast<uint64_t>(address), db,
							     static_cast<uint64_t>(begin), static_cast<uint64_t>(end));
						}
						SuspendPm4();
					} else {
						m_predicate_skip = false;
					}
					return;
				}
				value += end - begin;
			}
		} break;
		case 0x03:
			// The wait selector applies only to Z-pass query readiness.
			EXIT_NOT_IMPLEMENTED(address == nullptr);
			value = *reinterpret_cast<const volatile uint64_t*>(address);
			break;
		default: EXIT("unknown predication op: 0x%08" PRIx32 "\n", op);
	}
	switch (condition) {
		case 0x00: m_predicate_skip = (value != 0); break;
		case 0x01: m_predicate_skip = (value == 0); break;
		default: EXIT("unknown predication condition: 0x%08" PRIx32 "\n", condition);
	}
}

// Submits the recorded work every N draws so the host GPU starts before a long buffer ends.
void CommandProcessor::CountDraw() {
	if (m_flush_draws == 0) {
		return;
	}
	if (m_draws == m_flush_draws) {
		GetScheduler().Flush();
		m_draws = 0;
	}
	m_draws++;
}

void CommandProcessor::DrawIndex(DrawIndexArgs args) {
	CountDraw();
	args.index_type_and_size = m_index_type_and_size;
	if (args.instance_count == 0) {
		args.instance_count = NumInstances();
	}
	m_renderer.GetRenderExecutor().DrawIndex(CurrentBuffer(), args);
}

const void* CommandProcessor::IndexAddress(uint32_t first_index) const {
	uint64_t index_size = 0;
	switch (m_index_type_and_size) {
		case 0: index_size = 2; break;
		case 1: index_size = 4; break;
		case 2: index_size = 1; break;
		default: EXIT("unknown index_type_and_size: %u\n", m_index_type_and_size);
	}
	return reinterpret_cast<const void*>(m_index_base_addr + first_index * index_size);
}

void CommandProcessor::DrawIndexOffset(uint32_t index_offset, uint32_t index_count) {
	DrawIndex({.index_count = index_count, .index_addr = IndexAddress(index_offset)});
}

static void PatchIndirectDrawOffsets(CommandProcessor& cp, IndirectDrawRegisters registers,
                                     uint32_t vertex_offset, uint32_t instance_offset,
                                     uint32_t first_index, uint32_t draw_index) {
	const auto write = [&](uint32_t location, uint32_t value) {
		if (location == Pm4::SH_NOP) {
			return;
		}
		EXIT_NOT_IMPLEMENTED(location >= Pm4::SH_NUM ||
		                     g_hw_sh_indirect_func[location] == nullptr);
		g_hw_sh_indirect_func[location](cp, location, value);
	};
	write(registers.vertex_offset, vertex_offset);
	write(registers.instance_offset, instance_offset);
	write(registers.index_offset, first_index);
	write(registers.draw_index, draw_index);
}

// Writes the GS user-data slots the packet patches; false when the shaders cannot read the
// offsets from GPU records: a first-index or subdraw-index destination, or another stage's
// user data. Also used by the prefetch scan, so both paths agree.
bool IndirectDrawOffsets(IndirectDrawRegisters registers, ShaderIndirectOffsets& offsets) {
	if (registers.index_offset != Pm4::SH_NOP || registers.draw_index != Pm4::SH_NOP) {
		return false;
	}
	for (const auto [location, slot]: {std::pair {registers.vertex_offset, &offsets.vertex},
	                                   std::pair {registers.instance_offset, &offsets.instance}}) {
		if (location == Pm4::SH_NOP) {
			continue;
		}
		const uint32_t index = location - Pm4::SPI_SHADER_USER_DATA_GS_0;
		if (index >= HW::UserSgprInfo::SGPRS_MAX) {
			return false;
		}
		*slot = static_cast<uint8_t>(index);
	}
	return true;
}

void CommandProcessor::DrawIndirectMulti(uint32_t data_offset, uint32_t max_count_or_count,
                                         const volatile uint32_t* count_addr,
                                         uint32_t stride_in_bytes, IndirectDrawRegisters registers,
                                         uint32_t draw_initiator, bool indexed) {
	CountDraw();
	EXIT_NOT_IMPLEMENTED((draw_initiator & ~0x20u) != (indexed ? 0u : 2u));
	EXIT_NOT_IMPLEMENTED(m_draw_indirect_args_base_addr == 0);
	// The guest records match Vulkan's indirect commands byte for byte.
	EXIT_NOT_IMPLEMENTED((stride_in_bytes & 3u) != 0 ||
	                     stride_in_bytes < (indexed ? sizeof(vk::DrawIndexedIndirectCommand)
	                                                : sizeof(vk::DrawIndirectCommand)));

	const auto draw_count = count_addr == nullptr
	                            ? max_count_or_count
	                            : std::min(uint32_t {*count_addr}, max_count_or_count);
	if (draw_count == 0) {
		return;
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::IndirectDraws, draw_count);

	auto&      executor  = m_renderer.GetRenderExecutor();
	const auto args_addr = m_draw_indirect_args_base_addr + data_offset;
	// NUM_INSTANCES keeps the last draw's instance count.
	m_num_instances_addr = args_addr + static_cast<uint64_t>(draw_count - 1) * stride_in_bytes +
	                       offsetof(vk::DrawIndirectCommand, instanceCount);
	// The GPU reads the records if the shaders allow; the VS prolog removes Vulkan's bases
	// from the index VGPRs and copies them only to the user SGPRs the packet patches.
	DrawIndirectArgs records {args_addr, draw_count, stride_in_bytes};
	if (IndirectDrawOffsets(registers, records.offsets)) {
		if (!indexed && executor.DrawAuto(CurrentBuffer(), {.indirect = records})) {
			return;
		}
		if (indexed && m_index_buffer_size != 0 &&
		    executor.DrawIndex(CurrentBuffer(), {.index_count         = m_index_buffer_size,
		                                         .index_addr          = IndexAddress(0),
		                                         .index_type_and_size = m_index_type_and_size,
		                                         .indirect            = records})) {
			return;
		}
	}

	const uint32_t max_indices = m_index_buffer_size != 0 ? m_index_buffer_size : UINT32_MAX;
	for (uint32_t i = 0; i < draw_count; i++) {
		const auto addr = args_addr + static_cast<uint64_t>(i) * stride_in_bytes;
		if (!indexed) {
			const auto& args = *reinterpret_cast<const vk::DrawIndirectCommand*>(addr);
			PatchIndirectDrawOffsets(*this, registers, args.firstVertex, args.firstInstance, 0, i);
			executor.DrawAuto(CurrentBuffer(), {.vertex_count   = args.vertexCount,
			                                    .instance_count = args.instanceCount,
			                                    .first_vertex   = args.firstVertex,
			                                    .first_instance = args.firstInstance,
			                                    .offset_source  = DrawOffsetSource::IndirectArgs});
			continue;
		}

		const auto& args = *reinterpret_cast<const vk::DrawIndexedIndirectCommand*>(addr);
		PatchIndirectDrawOffsets(*this, registers, static_cast<uint32_t>(args.vertexOffset),
		                         args.firstInstance, args.firstIndex, i);
		executor.DrawIndex(CurrentBuffer(), {.index_count = std::min(args.indexCount, max_indices),
		                                     .index_addr  = IndexAddress(args.firstIndex),
		                                     .instance_count      = args.instanceCount,
		                                     .index_type_and_size = m_index_type_and_size,
		                                     .base_vertex         = args.vertexOffset,
		                                     .first_instance      = args.firstInstance,
		                                     .offset_source = DrawOffsetSource::IndirectArgs});
	}
}

void CommandProcessor::DispatchDirect(uint32_t thread_group_x, uint32_t thread_group_y,
                                      uint32_t thread_group_z, uint32_t mode) {
	m_sh_ctx.SetCsWaveSize(Pm4::ComputeWaveSize(mode));
	m_renderer.GetRenderExecutor().DispatchDirect(CurrentBuffer(), thread_group_x, thread_group_y,
	                                              thread_group_z, mode, IsAsyncComputeQueue());
}

void CommandProcessor::ProcessPssr(const Pssr::Request& request) {
	EXIT_NOT_IMPLEMENTED(IsAsyncComputeQueue());
	m_renderer.GetRenderExecutor().ProcessPssr(CurrentBuffer(), request);
}

void CommandProcessor::DispatchIndirect(uint64_t args_addr, uint32_t mode) {
	EXIT_NOT_IMPLEMENTED(args_addr == 0 || (args_addr & 3u) != 0);
	if ((mode & Pm4::COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) != 0) {
		vk::DispatchIndirectCommand args;
		LibKernel::Memory::ReadGuestMemory(args_addr, &args, sizeof(args));
		DispatchDirect(args.x, args.y, args.z, mode);
		return;
	}
	m_sh_ctx.SetCsWaveSize(Pm4::ComputeWaveSize(mode));
	m_renderer.GetRenderExecutor().DispatchIndirect(CurrentBuffer(), args_addr, mode,
	                                                IsAsyncComputeQueue());
}

void CommandProcessor::DrawIndexAuto(DrawAutoArgs args) {
	CountDraw();
	if (args.instance_count == 0) {
		args.instance_count = NumInstances();
	}
	m_renderer.GetRenderExecutor().DrawAuto(CurrentBuffer(), args);
}

void CommandProcessor::WaitFlipDone(const uint64_t* label) {
	BufferFlush();

	m_renderer.GetVideoOut().WaitFlipDone(label);
}

void CommandProcessor::ReleaseMem(uint32_t data_sel, uint32_t interrupt_selector, void* address,
                                  uint64_t data, uint32_t interrupt_context_id,
                                  bool gl2_writeback) {
	if (graphics_debug_dump_enabled()) {
		LOGF("CommandProcessor::ReleaseMem()\n"
		     "\t data_sel           = %" PRIu32 "\n"
		     "\t interrupt_selector = %" PRIu32 "\n"
		     "\t address            = 0x%016" PRIx64 "\n"
		     "\t data               = 0x%016" PRIx64 "\n"
		     "\t interrupt_context  = 0x%08" PRIx32 "\n",
		     data_sel, interrupt_selector, reinterpret_cast<uint64_t>(address), data,
		     interrupt_context_id);
	} else if (Pm4SuspendTraceEnabled()) {
		static std::atomic<uint32_t> logged {0};
		if (logged.fetch_add(1, std::memory_order_relaxed) < 200000) {
			LOGF("\tFLIPT release_mem: addr=0x%016" PRIx64 " data=0x%016" PRIx64
			     " data_sel=%u int_sel=%u ctx=%u async=%d\n",
			     reinterpret_cast<uint64_t>(address), data, data_sel, interrupt_selector,
			     interrupt_context_id, static_cast<int>(IsAsyncComputeQueue()));
		}
	}

	// QueuedInterrupt: kNone, kOnly, kAfterWriteConfirm, kDataAfterWriteConfirm, kSendIntCtx.
	EXIT_NOT_IMPLEMENTED(interrupt_selector > 4);
	const bool interrupt = (interrupt_selector != 0 && interrupt_selector != 3);
	// kSendIntCtx has no label. GTA6: a graphics kOnly release still writes its
	// completion label (a cross-pipe frame counter one increment ahead of the waiters),
	// so the packet's data_sel is honored; dropping it deadlocks the frame batch.
	if (address == nullptr || interrupt_selector == 4) {
		data_sel = 0;
	}
	// A GL2 writeback makes GPU writes CPU-visible even without a signal.
	if (gl2_writeback) {
		WriteBackImages();
	}
	if (data_sel == 0 && !interrupt) {
		return;
	}

	// Dumped occlusion counters are written before any end-of-pipe signal reaches the guest.
	m_renderer.GetOcclusionQueries().Publish();

	// A label beside GPU-written bytes goes to the backing store, so they are not downloaded.
	// Other labels go through the guest mapping: its fault keeps a clean cached copy current and
	// downloads GPU-written bytes under the label before the store.
	const auto write_label = [renderer = &m_renderer, address, ledger = g_gpu_state,
	                          sequence = g_current_submission_seq,
	                          queue_id = g_current_queue_id](const void* value, uint64_t size) {
		const auto vaddr   = reinterpret_cast<uint64_t>(address);
		auto&      buffers = renderer->GetBufferCache();
		if (!GuestRange {vaddr, size}.Valid() || !buffers.IsRegionGpuModified(vaddr, size) ||
		    !LibKernel::Memory::TryWriteBacking(vaddr, value, size)) {
			if (size == sizeof(uint32_t) && (vaddr & (alignof(uint32_t) - 1u)) == 0) {
				uint32_t copy;
				std::memcpy(&copy, value, sizeof(copy));
				std::atomic_ref<uint32_t>(*static_cast<uint32_t*>(address))
				    .store(copy, std::memory_order_release);
			} else if (size == sizeof(uint64_t) && (vaddr & (alignof(uint64_t) - 1u)) == 0) {
				uint64_t copy;
				std::memcpy(&copy, value, sizeof(copy));
				std::atomic_ref<uint64_t>(*static_cast<uint64_t*>(address))
				    .store(copy, std::memory_order_release);
			} else {
				std::memcpy(address, value, size);
				std::atomic_thread_fence(std::memory_order_release);
			}
		} else {
			std::atomic_thread_fence(std::memory_order_release);
		}
		if (ledger != nullptr) {
			uint64_t recorded = 0;
			std::memcpy(&recorded, value, size);
			ledger->LedgerObserveWrite(vaddr, recorded, static_cast<uint32_t>(size), true,
			                           sequence, queue_id);
		}
	};
	const auto publish_label = [this, address, write_label](const void* value, uint64_t size) {
		const auto vaddr = reinterpret_cast<uint64_t>(address);
		auto& buffers = m_renderer.GetBufferCache();
		if (buffers.HasGpuDirtyBytes(vaddr, size)) {
			// The label overlaps producer bytes. Complete and download that exact range on the
			// GPU thread, then publish after it; a deferred callback cannot initiate readback.
			buffers.ReadMemory(vaddr, size);
			write_label(value, size);
			return;
		}
		if (size == sizeof(uint32_t)) {
			uint32_t copy;
			std::memcpy(&copy, value, sizeof(copy));
			GetScheduler().DeferPriorityOperation(
			    [write_label, copy] { write_label(&copy, sizeof(copy)); });
		} else {
			uint64_t copy;
			std::memcpy(&copy, value, sizeof(copy));
			GetScheduler().DeferPriorityOperation(
			    [write_label, copy] { write_label(&copy, sizeof(copy)); });
		}
	};
	// EndOfPipeData: kNone, kImmediate32b, kImmediate64b, kRefClk; 5 reads GDS.
	switch (data_sel) {
		case 0: break;
		case 1: {
			const auto value = static_cast<uint32_t>(data);
			publish_label(&value, sizeof(value));
			break;
		}
		case 3: data = Sync::ReadReferenceClock(); [[fallthrough]];
		case 2: publish_label(&data, sizeof(data));
			break;
		case 5: {
			GetScheduler().Finish();
			const auto gds = static_cast<uint32_t>(data);
			Sync::ReadGds(*m_renderer.GetBufferCache().GetGdsBuffer(),
			              static_cast<uint32_t*>(address), gds & 0xffffu, gds >> 16u);
			break;
		}
		default: EXIT("unknown release_mem data selector: %" PRIu32 "\n", data_sel);
	}

	// GuestGpu::Process's end-of-slice flush submits the work this interrupt waits on.
	if (interrupt) {
		GetScheduler().DeferPriorityOperation(
		    [&renderer = m_renderer, event_id = m_interrupt_event_id, interrupt_context_id] {
			    renderer.TriggerInterrupt(event_id, interrupt_context_id);
		    });
	}
}

void CommandProcessor::WriteBackImages() {
	// GPU-written images are copied back without holding any signal: a held signal exposes the host
	// GPU's speed. Guest accesses to them wait for the copies.
	if (m_renderer.GetTextureCache().WriteBackImages()) {
		GetScheduler().Flush();
	}
}

void CommandProcessor::TriggerEvent(uint32_t event_type, uint32_t event_index,
                                    uint64_t event_address) {
	if (graphics_debug_dump_enabled()) {
		LOGF("CommandProcessor::TriggerEvent()\n"
		     "\t event_type  = 0x%08" PRIx32 "\n"
		     "\t event_index = 0x%08" PRIx32 "\n"
		     "\t address     = 0x%016" PRIx64 "\n",
		     event_type, event_index, event_address);
	}

	const auto valid_cache_event_index = event_index == 0x00000000 || event_index == 0x00000007;
	// Partial flushes and cache writebacks only order GPU work, which the renderer's resource
	// barriers already order.
	switch (event_type) {
		// CsPartialFlush, GsPartialFlush, PsPartialFlush.
		case 0x00000007:
		case 0x0000000f:
		case 0x00000010: break;
		// CbDbDataWritebackInvalidate, CbDataWritebackInvalidate, DbDataWritebackInvalidate,
		// DbMetadataWritebackInvalidate, CbMetadataWritebackInvalidate.
		case 0x00000016:
		case 0x00000031:
		case 0x0000002a:
		case 0x0000002c:
		case 0x0000002e:
			if (!valid_cache_event_index) {
				EXIT("unknown event type: 0x%08" PRIx32 ", 0x%08" PRIx32 "\n", event_type,
				     event_index);
			}
			break;
		case 0x0000000d:
		case 0x0000000e:
		case 0x00000012:
		case 0x00000017:
		case 0x00000018:
		case 0x00000019:
		case 0x0000001a:
		case 0x0000001b:
		case 0x00000038:
		case 0x0000003a:
			LOGF("\t temporary: ignoring unsupported event_write type 0x%08" PRIx32
			     ", index 0x%08" PRIx32 "\n",
			     event_type, event_index);
			break;
		case 0x00000039: {
			if (event_index != 0x00000001 || event_address == 0 || (event_address & 0x7u) != 0) {
				EXIT("invalid occlusion-counter dump: index=0x%08" PRIx32 ", address=0x%016" PRIx64
				     "\n",
				     event_index, event_address);
			}
			if (auto& queries = m_renderer.GetOcclusionQueries(); queries.Enabled()) {
				queries.Dump(event_address);
				break;
			}
			static std::once_flag warning_once;
			std::call_once(warning_once, [] {
				std::printf("Warning: game uses occlusion queries, which are treated as always "
				            "visible without --occlusion-queries; GPU usage may be higher and FPS "
				            "may be lower.\n");
			});

			// Without host occlusion queries, publish an always-visible result. The PS5 layout
			// contains one interleaved begin/end pair per DB, and bit 63 marks a result ready.
			constexpr uint64_t ready_bit    = 1ull << 63u;
			constexpr uint64_t counter_mask = ready_bit - 1u;
			auto*              results      = reinterpret_cast<volatile uint64_t*>(event_address);
			const auto         value        = ready_bit | m_synthetic_occlusion_counter;
			for (uint32_t db = 0; db < 16u; db++) {
				results[db * 2u] = value;
			}
			m_synthetic_occlusion_counter = (m_synthetic_occlusion_counter + 1u) & counter_mask;
			break;
		}
		default:
			EXIT("unknown event type: 0x%08" PRIx32 ", 0x%08" PRIx32 "\n", event_type, event_index);
	}
}

void CommandProcessor::Flip(int handle, int index, int flip_mode, int64_t flip_arg) {
	if (graphics_debug_dump_enabled()) {
		LOGF("CommandProcessor::Flip()\n");
	}
	m_renderer.GetOcclusionQueries().Publish();

	auto& command = CurrentBuffer();
	auto  request = Sync::PrepareVideoOutFlip(command, handle, index, flip_mode, flip_arg);
	GetScheduler().DeferPriorityOperation(
	    [&renderer = m_renderer, request] { renderer.GetVideoOut().CompleteFlip(request); });
	GetScheduler().Flush();
}

void CommandProcessor::PrepareCpuFlip(uint64_t request_id) {
	auto& command = CurrentBuffer();
	m_renderer.GetVideoOut().PrepareFlip(request_id, command);
	GetScheduler().DeferPriorityOperation(
	    [this, request_id] { m_renderer.GetVideoOut().CompleteFlip(request_id); });
	GetScheduler().Flush();
}

bool GuestGpu::IsGpuThread() noexcept {
	return g_gpu_state != nullptr;
}

} // namespace Libs::Graphics
