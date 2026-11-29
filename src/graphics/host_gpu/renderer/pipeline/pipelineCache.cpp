#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"

#include "common/assert.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/threads.h"
#include "graphics/guest_gpu/gpu_format.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/host_gpu/renderer/debug.h"
#include "graphics/host_gpu/renderer/image/imageView.h"
#include "graphics/host_gpu/renderer/image/textureCommon.h"
#include "graphics/host_gpu/renderer/pipeline/blendMapping.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/Tessellation.h"
#include "graphics/shader/recompiler/ir/Serialize.h"
#include "graphics/shader/shaderCompiler.h"
#include "kernel/memory.h"
#include "loader/systemContent.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fmt/format.h>
#include <limits>
#include <mutex>
#include <ranges>
#include <span>
#include <string>
#include <unordered_set>
#include <spirv-tools/libspirv.hpp>
#include <thread>
#include <utility>
#include <vector>
#include <xxhash.h>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

// graphicsRun.cpp: suspends the PM4 ring executing on the calling thread.
namespace Libs::Graphics {
bool SuspendCurrentPm4();
// graphicsRun.cpp: the ring has waited past its async-compile budget, so the draw or
// dispatch is skipped for this frame (its compile job keeps running) and the frame's
// tail (gate releases and flip) executes.
bool Pm4AsyncBudgetExhausted();
// graphicsRun.cpp: the ring is on an async compute queue, which has no flip to finish.
bool CurrentPm4IsAsyncCompute();
// graphicsRun.cpp: withdraws the suspension requested by SuspendCurrentPm4.
void CancelCurrentPm4Suspend();
} // namespace Libs::Graphics

namespace Libs::Graphics {

// One pipeline cache exists per process; every user locks this.
std::mutex& DriverCacheMutex() {
	static std::mutex mutex;
	return mutex;
}

// A private pipeline cache for one asynchronous creation, so vkCreate*Pipelines does not
// touch the process-wide cache (whose host access must be serialized) and several driver
// shader compilations can run at once.
vk::PipelineCache CreateScratchPipelineCache(GraphicContext& graphics) {
	vk::PipelineCacheCreateInfo info {};
	vk::PipelineCache           cache {};
	if (graphics.device.createPipelineCache(&info, nullptr, &cache) != vk::Result::eSuccess) {
		return {};
	}
	return cache;
}

// The calling worker's cache: created on first use and kept for every later job on that
// thread. PipelineCache::Save merges them into the shared cache, so a warm run reuses the
// driver's SASS instead of paying the multi-second compile again. Keeping the caches apart
// while workers run is what lets the driver compile several shaders concurrently.
vk::PipelineCache PipelineCache::WorkerPipelineCache() {
	const auto      id = std::this_thread::get_id();
	std::scoped_lock lock(m_worker_cache_mutex);
	if (const auto found = m_worker_caches.find(id); found != m_worker_caches.end()) {
		return found->second;
	}
	const auto cache = CreateScratchPipelineCache(m_graphics);
	m_worker_caches.emplace(id, cache);
	return cache;
}

void PipelineCache::MergeWorkerPipelineCaches() {
	std::vector<vk::PipelineCache> caches;
	{
		std::scoped_lock lock(m_worker_cache_mutex);
		for (const auto& cache: m_worker_caches | std::views::values) {
			if (cache != nullptr) {
				caches.push_back(cache);
			}
		}
	}
	if (m_driver_cache != nullptr && !caches.empty()) {
		// The shared cache is read by the store thread and by main-thread creations; the
		// async compiler has finished (see Save), so this is the only other user.
		const std::scoped_lock lock(DriverCacheMutex());
		const auto result = m_graphics.device.mergePipelineCaches(
		    m_driver_cache, static_cast<uint32_t>(caches.size()), caches.data());
		LOGF("Vulkan pipeline cache: merged %zu worker caches (%s)\n", caches.size(),
		     vk::to_string(result).c_str());
		m_driver_cache_dirty = true;
	}
	std::scoped_lock lock(m_worker_cache_mutex);
	for (const auto& cache: m_worker_caches | std::views::values) {
		if (cache != nullptr) {
			m_graphics.device.destroyPipelineCache(cache, nullptr);
		}
	}
	m_worker_caches.clear();
}

namespace {
thread_local bool     t_worker_cache_dirty    = false;
thread_local uint64_t t_worker_cache_merge_ns = 0;
// Bounded so the storm's compilations are persisted on the harness's minute cadence without
// putting a merge on the shared lock for every pipeline.
constexpr uint64_t WorkerCacheMergeIntervalNs = 10'000'000'000ull;

bool WorkerCacheCheckpointEnabled() {
	static const bool enabled = [] {
		const char* text = std::getenv("KYTY_WORKER_CACHE_CHECKPOINT");
		return text == nullptr || std::strcmp(text, "0") != 0;
	}();
	return enabled;
}
} // namespace

void PipelineCache::NoteWorkerPipelineCreated() {
	t_worker_cache_dirty = true;
	if (!WorkerCacheCheckpointEnabled()) {
		return;
	}
	const auto now = static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(
	        std::chrono::steady_clock::now().time_since_epoch())
	        .count());
	if (t_worker_cache_merge_ns != 0 && now - t_worker_cache_merge_ns < WorkerCacheMergeIntervalNs) {
		return;
	}
	t_worker_cache_merge_ns = now;
	t_worker_cache_dirty    = false;
	vk::PipelineCache mine  = nullptr;
	{
		std::scoped_lock lock(m_worker_cache_mutex);
		if (const auto found = m_worker_caches.find(std::this_thread::get_id());
		    found != m_worker_caches.end()) {
			mine = found->second;
		}
	}
	if (mine != nullptr && m_driver_cache != nullptr) {
		// This thread owns the cache and is between jobs; the shared cache only needs its
		// own lock. vkMergePipelineCaches deduplicates by pipeline, so repeating a merge
		// does not grow the data beyond the unique compiled pipelines.
		{
			const std::scoped_lock lock(DriverCacheMutex());
			(void)m_graphics.device.mergePipelineCaches(m_driver_cache, 1, &mine);
		}
		CheckpointDriverCache();
	}
}

namespace {
std::atomic<uint64_t> g_compile_count {0};
std::atomic<uint64_t> g_dispatch_skips {0};
std::atomic<uint64_t> g_correctness_failures[static_cast<size_t>(CorrectnessFailure::Count)] {};
std::atomic<uint64_t> g_speculation_posted {0};
std::atomic<uint64_t> g_speculation_started {0};
std::atomic<uint64_t> g_speculation_completed {0};
std::atomic<uint64_t> g_speculation_discarded {0};
std::atomic<uint64_t> g_speculation_deferred {0};
std::atomic<uint64_t> g_speculation_adopted {0};
}

ShaderSpeculationStats GetShaderSpeculationStats() {
	return {.posted = g_speculation_posted.load(std::memory_order_relaxed),
	        .started = g_speculation_started.load(std::memory_order_relaxed),
	        .completed = g_speculation_completed.load(std::memory_order_relaxed),
	        .discarded = g_speculation_discarded.load(std::memory_order_relaxed),
	        .deferred = g_speculation_deferred.load(std::memory_order_relaxed),
	        .adopted = g_speculation_adopted.load(std::memory_order_relaxed)};
}

void ResetShaderSpeculationStats() {
	g_speculation_posted.store(0, std::memory_order_relaxed);
	g_speculation_started.store(0, std::memory_order_relaxed);
	g_speculation_completed.store(0, std::memory_order_relaxed);
	g_speculation_discarded.store(0, std::memory_order_relaxed);
	g_speculation_deferred.store(0, std::memory_order_relaxed);
	g_speculation_adopted.store(0, std::memory_order_relaxed);
}

bool CanAdoptSpeculativeShader(
    bool failed, bool needs_runtime, bool unstable,
    const ShaderRecompiler::IR::ResourceSpecialization& compiled,
    const ShaderRecompiler::IR::ResourceSpecialization& current) {
	return !failed && !needs_runtime && !unstable && compiled == current;
}

uint64_t PipelineCompileCount() {
	return g_compile_count.load(std::memory_order_relaxed);
}

uint64_t PipelineSkipCount() {
	return g_dispatch_skips.load(std::memory_order_relaxed);
}

void PipelineNoteSkip() {
	g_dispatch_skips.fetch_add(1, std::memory_order_relaxed);
}

void PipelineNoteCorrectnessFailure(CorrectnessFailure failure) {
	g_correctness_failures[static_cast<size_t>(failure)].fetch_add(1, std::memory_order_relaxed);
}

uint64_t PipelineCorrectnessFailureCount(CorrectnessFailure failure) {
	auto count = g_correctness_failures[static_cast<size_t>(failure)].load(std::memory_order_relaxed);
	if (failure == CorrectnessFailure::InvalidDescriptor) {
		count += ShaderRecompiler::IR::InvalidDescriptorCount();
	} else if (failure == CorrectnessFailure::SemanticFallback) {
		count += ShaderRecompiler::IR::SemanticFallbackCount();
	}
	return count;
}

} // namespace Libs::Graphics

namespace Libs::Graphics {

namespace {

constexpr auto DriverCacheSaveInterval = std::chrono::minutes {1};

uint64_t SteadyNowNs() {
	return static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(
	        std::chrono::steady_clock::now().time_since_epoch())
	    .count());
}

std::shared_ptr<ShaderAttribution> FindAttribution(const std::atomic<bool>& done);
void LogAttribution(const std::shared_ptr<ShaderAttribution>& value);
extern thread_local std::shared_ptr<ShaderAttribution> t_shader_attribution;

// Ceiling for the inline dependency wait below, in milliseconds (KYTY_ASYNC_INLINE_MS,
// 0 disables the wait). The wait keeps a budget-expired draw/dispatch from executing
// with its module or pipeline missing: the producer's GPU-visible writes then never
// happen, and a later pass walks the stale or cyclic data (the f372... compute TDR).
// It is bounded only so a job that is somehow wedged cannot hang the ring outright.
uint64_t AsyncInlineWaitNs() {
	static const uint64_t ns = [] {
		const char* text = std::getenv("KYTY_ASYNC_INLINE_MS");
		// Large first-use pipelines restored from the shader store can still miss the driver
		// cache. Keep the exact dependency blocked, with a margin below GTA VI's 300 s watchdog.
		const auto  ms   = text != nullptr ? std::strtoull(text, nullptr, 10) : 240000ull;
		return ms * 1000000ull;
	}();
	return ns;
}

// Waits for one already-posted dependency on the ring's own thread once the per-submission
// async budget has expired. The job is execution-time work a worker will pick up (callers
// boost it first), and worker-side guest reads deliberately bypass the GPU dirty-readback
// path, so waiting here cannot need this thread to make progress. False when the bounded
// wait expires (the caller then falls back to the old skip, with a loud log).
bool AwaitDependencyDone(const std::atomic<bool>& done, uint64_t hash, const char* kind) {
	const auto wait_begin  = SteadyNowNs();
	const auto attribution = FindAttribution(done);
	const auto cap_ns = AsyncInlineWaitNs();
	if (cap_ns == 0) {
		return done.load(std::memory_order_acquire);
	}
	const auto deadline = SteadyNowNs() + cap_ns;
	while (!done.load(std::memory_order_acquire)) {
		if (SteadyNowNs() >= deadline) {
			PipelineNoteCorrectnessFailure(CorrectnessFailure::DependencyTimeout);
			static std::atomic<uint32_t> logged {0};
			if (logged.fetch_add(1, std::memory_order_relaxed) < 64) {
				LOGF("!!! async %s wait exceeded inline budget: id=0x%016llx; the frame is "
				     "advancing without it (KYTY_ASYNC_INLINE_MS)\n",
				     kind, static_cast<unsigned long long>(hash));
			}
			static const bool allow_skip = std::getenv("KYTY_ALLOW_DEPENDENCY_TIMEOUT_SKIP") != nullptr;
			if (!allow_skip) {
				EXIT("async %s dependency timed out: id=0x%016llx\n", kind,
				     static_cast<unsigned long long>(hash));
			}
			return false;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	if (attribution) {
		attribution->wait_ns.fetch_add(SteadyNowNs() - wait_begin, std::memory_order_relaxed);
		LogAttribution(attribution);
	}
	return true;
}

// KYTY_WAVE64_SINGLE=0 keeps the original two-halved wave64 emulation. Default on: a wave64
// compute shader with no wave-wide cross-lane operation is emitted as one 32-lane program,
// which halves the SPIR-V and the driver compile time. The emitter re-checks the compiled
// ShaderInfo and keeps the two-lane path for any shader that observes the full wave.
bool Wave64SingleLaneRequested() {
	static const bool enabled = [] {
		const char* text = std::getenv("KYTY_WAVE64_SINGLE");
		return text == nullptr || std::strcmp(text, "0") != 0;
	}();
	return enabled;
}

// KYTY_NO_PIPELINE_CACHE_SAVE: writes a multi-hundred-MB vkGetPipelineCacheData, which
// serializes against pipeline creation on the async compiler and can hold the driver for
// seconds. In-run pipeline caching is unaffected; only cross-run persistence is skipped.
bool DriverCacheSaveEnabled() {
	static const bool enabled = std::getenv("KYTY_NO_PIPELINE_CACHE_SAVE") == nullptr;
	return enabled;
}

uint8_t RemapSourceAlphaFactor(uint8_t factor) {
	switch (static_cast<Prospero::BlendFactor>(factor)) {
		case Prospero::BlendFactor::kSrcAlpha:
			return static_cast<uint8_t>(Prospero::BlendFactor::kSrc1Alpha);
		case Prospero::BlendFactor::kOneMinusSrcAlpha:
			return static_cast<uint8_t>(Prospero::BlendFactor::kOneMinusSrc1Alpha);
		default: return factor;
	}
}

vk::PolygonMode ResolvePolygonMode(const HW::ModeControl& mode, bool cull_front, bool cull_back) {
	// PA_SU_SC_MODE_CNTL.POLY_MODE disables both per-face modes when it is zero.
	if (mode.poly_mode == 0) {
		return vk::PolygonMode::eFill;
	}
	EXIT_NOT_IMPLEMENTED(mode.poly_mode != 1);
	if (cull_front && cull_back) {
		return vk::PolygonMode::eFill;
	}
	if (!cull_front && !cull_back && mode.polymode_front_ptype != mode.polymode_back_ptype) {
		EXIT("Pipeline: different polygon modes for two visible faces are unsupported\n");
	}
	// Vulkan has one polygon mode. A culled face does not constrain that mode.
	const auto polygon_mode = cull_front ? mode.polymode_back_ptype : mode.polymode_front_ptype;
	switch (polygon_mode) {
		case 0: return vk::PolygonMode::ePoint;
		case 1: return vk::PolygonMode::eLine;
		case 2: return vk::PolygonMode::eFill;
		default: EXIT("Pipeline: invalid polygon mode %u\n", polygon_mode);
	}
}

std::string DriverCacheSignature(const vk::PhysicalDeviceProperties& properties) {
	constexpr char hex[] = "0123456789abcdef";
	std::string    uuid(VK_UUID_SIZE * 2, '0');
	for (size_t i = 0; i < VK_UUID_SIZE; i++) {
		uuid[i * 2]     = hex[properties.pipelineCacheUUID[i] >> 4u];
		uuid[i * 2 + 1] = hex[properties.pipelineCacheUUID[i] & 0xfu];
	}
	// Driver cache entries already distinguish shader code and pipeline state across builds.
	return fmt::format("KytyPC2:{:08x}:{:08x}:{:08x}:{}\n",
	                   properties.vendorID, properties.deviceID, properties.driverVersion, uuid);
}

std::string PipelineCacheTitleId() {
	std::string title_id;
	if ((!Loader::SystemContentParamSfoGetString("TITLE_ID", &title_id) || title_id.empty()) &&
	    (!Loader::SystemContentParamSfoGetString("CONTENT_ID", &title_id) || title_id.empty())) {
		return {};
	}
	if (!std::ranges::all_of(title_id, [](unsigned char c) {
		    return std::isalnum(c) != 0 || c == '-' || c == '_';
	    })) {
		return {};
	}
	return title_id;
}

template <typename... Args>
void PipelineCacheLog(fmt::format_string<Args...> format, Args&&... args) {
	auto message = fmt::format(format, std::forward<Args>(args)...);
	message += '\n';
	Log::WriteToConsoleAndLog(message);
}

// KYTY_FLIP_TRACE: logs the async pipeline lifecycle (post/pending/done) with the
// cache-node identity, so a ring that suspends on a pending pipeline can be matched
// against the job that would release it.
static bool PipelineTraceEnabled() {
	static const bool enabled = std::getenv("KYTY_FLIP_TRACE") != nullptr;
	return enabled;
}

static void PipelineTracePost(const char* kind, const void* node) {
	if (!PipelineTraceEnabled()) {
		return;
	}
	static std::atomic<uint32_t> logged {0};
	if (logged.fetch_add(1, std::memory_order_relaxed) >= 4096) {
		return;
	}
	LOGF("\tFLIPT pipeline post: kind=%s node=%p\n", kind, node);
}

static void PipelineTracePending(const char* kind, const void* node) {
	if (!PipelineTraceEnabled()) {
		return;
	}
	static std::atomic<uint32_t> logged {0};
	if (logged.fetch_add(1, std::memory_order_relaxed) >= 4096) {
		return;
	}
	LOGF("\tFLIPT pipeline pending-suspend: kind=%s node=%p\n", kind, node);
}

static void PipelineTraceDone(const char* kind, const void* node, bool ok) {
	if (!PipelineTraceEnabled()) {
		return;
	}
	static std::atomic<uint32_t> logged {0};
	if (logged.fetch_add(1, std::memory_order_relaxed) >= 4096) {
		return;
	}
	LOGF("\tFLIPT pipeline done: kind=%s node=%p ok=%d\n", kind, node, static_cast<int>(ok));
}

static void PipelineTraceRun(const char* kind, const void* node) {
	if (!PipelineTraceEnabled()) {
		return;
	}
	static std::atomic<uint32_t> logged {0};
	if (logged.fetch_add(1, std::memory_order_relaxed) >= 4096) {
		return;
	}
	LOGF("\tFLIPT pipeline run: kind=%s node=%p\n", kind, node);
}

static void PipelineTraceMutex(const char* where, uint64_t elapsed_ms) {
	if (!PipelineTraceEnabled()) {
		return;
	}
	static std::atomic<uint32_t> logged {0};
	if (logged.fetch_add(1, std::memory_order_relaxed) >= 4096) {
		return;
	}
	LOGF("\tFLIPT driver-cache mutex: %s elapsed_ms=%llu\n", where,
	     static_cast<unsigned long long>(elapsed_ms));
}

static void PipelineTraceModule(const char* what, uint64_t hash, int detail = -1) {
	if (!PipelineTraceEnabled()) {
		return;
	}
	static std::atomic<uint32_t> logged {0};
	if (logged.fetch_add(1, std::memory_order_relaxed) >= 4096) {
		return;
	}
	LOGF("\tFLIPT module %s: hash=0x%016llx detail=%d\n", what,
	     static_cast<unsigned long long>(hash), detail);
}

// KYTY_STALL_TOPOLOGY: a suspended ring re-executes its whole draw every retry, so a raw
// per-retry log would flood. These helpers rate-limit to one line per second while still
// naming the ring's pending job, the worker's queue depth and what the worker is running.
static bool AsyncWaitTraceEnabled() {
	static const bool enabled = std::getenv("KYTY_STALL_TOPOLOGY") != nullptr;
	return enabled;
}

static uint64_t AsyncTraceNowNs() {
	return SteadyNowNs();
}

static bool AsyncTraceDue() {
	static std::atomic<uint64_t> next_ns {0};
	constexpr uint64_t           interval_ns = 1000000000ull;
	const auto                   now         = AsyncTraceNowNs();
	auto                         next        = next_ns.load(std::memory_order_relaxed);
	if (now < next) {
		return false;
	}
	return next_ns.compare_exchange_strong(next, now + interval_ns, std::memory_order_relaxed);
}

static const char* AsyncKindName(uint32_t kind) {
	switch (static_cast<AsyncCompiler::JobKind>(kind)) {
		case AsyncCompiler::JobKind::Module: return "module";
		case AsyncCompiler::JobKind::GraphicsPipeline: return "graphics";
		case AsyncCompiler::JobKind::ComputePipeline: return "compute";
	}
	return "?";
}

static const char* AsyncSlotStateName(uint32_t state) {
	switch (state) {
		case 0: return "queued";
		case 1: return "running";
		case 2: return "finished";
		default: return "?";
	}
}

// KYTY_PROGKEY_STATS: names the first field that differs between two specializations, so a
// per-frame recompile churn shows whether it is a descriptor-derived field (numeric class,
// dimension, swizzle) or a mapping offset that should be stable.
static std::string SpecDiff(const ShaderRecompiler::IR::ResourceSpecialization& a,
                            const ShaderRecompiler::IR::ResourceSpecialization& b) {
	if (a.buffers.size() != b.buffers.size())
		return fmt::format("buffers.size {}!={}", a.buffers.size(), b.buffers.size());
	for (size_t i = 0; i < a.buffers.size(); i++) {
		const auto& x = a.buffers[i];
		const auto& y = b.buffers[i];
		if (x == y) continue;
		if (x.packed_stride != y.packed_stride)
			return fmt::format("buffer[{}].packed_stride {:#x}!={:#x}", i, x.packed_stride, y.packed_stride);
		if (x.descriptor_format != y.descriptor_format)
			return fmt::format("buffer[{}].format {}!={}", i, static_cast<int>(x.descriptor_format),
			                   static_cast<int>(y.descriptor_format));
		if (x.descriptor_swizzle != y.descriptor_swizzle)
			return fmt::format("buffer[{}].swizzle {:#x}!={:#x}", i, x.descriptor_swizzle, y.descriptor_swizzle);
		if (x.zero_stride_oob != y.zero_stride_oob)
			return fmt::format("buffer[{}].zero_stride_oob", i);
		if (x.scalar_empty != y.scalar_empty)
			return fmt::format("buffer[{}].scalar_empty", i);
		if (x.indirect_root != y.indirect_root)
			return fmt::format("buffer[{}].indirect_root {}!={}", i, x.indirect_root, y.indirect_root);
		if (x.indirect_mapping_offset != y.indirect_mapping_offset)
			return fmt::format("buffer[{}].mapping_offset {}!={}", i, x.indirect_mapping_offset,
			                   y.indirect_mapping_offset);
		if (x.indirect_search_iterations != y.indirect_search_iterations)
			return fmt::format("buffer[{}].search_iterations {}!={}", i,
			                   x.indirect_search_iterations, y.indirect_search_iterations);
	}
	if (a.images.size() != b.images.size())
		return fmt::format("images.size {}!={}", a.images.size(), b.images.size());
	for (size_t i = 0; i < a.images.size(); i++) {
		const auto& x = a.images[i];
		const auto& y = b.images[i];
		if (x == y) continue;
		if (x.numeric_class != y.numeric_class)
			return fmt::format("image[{}].numeric_class {}!={}", i, static_cast<int>(x.numeric_class),
			                   static_cast<int>(y.numeric_class));
		if (x.dimension != y.dimension)
			return fmt::format("image[{}].dimension {}!={}", i, static_cast<int>(x.dimension),
			                   static_cast<int>(y.dimension));
		if (x.mip_count != y.mip_count)
			return fmt::format("image[{}].mip_count {}!={}", i, x.mip_count, y.mip_count);
		if (x.conversion_format != y.conversion_format)
			return fmt::format("image[{}].conversion_format", i);
		if (x.shader_swizzle != y.shader_swizzle)
			return fmt::format("image[{}].shader_swizzle", i);
		if (x.srgb_decode != y.srgb_decode) return fmt::format("image[{}].srgb_decode", i);
		if (x.indirect_root != y.indirect_root)
			return fmt::format("image[{}].indirect_root {}!={}", i, x.indirect_root, y.indirect_root);
		if (x.indirect_mapping_offset != y.indirect_mapping_offset)
			return fmt::format("image[{}].mapping_offset {}!={}", i, x.indirect_mapping_offset,
			                   y.indirect_mapping_offset);
		if (x.indirect_search_iterations != y.indirect_search_iterations)
			return fmt::format("image[{}].search_iterations {}!={}", i,
			                   x.indirect_search_iterations, y.indirect_search_iterations);
		if (x.cube != y.cube || x.skip_degamma != y.skip_degamma || x.fmask != y.fmask ||
		    x.heap != y.heap)
			return fmt::format("image[{}].flags", i);
	}
	if (a.samplers.size() != b.samplers.size())
		return fmt::format("samplers.size {}!={}", a.samplers.size(), b.samplers.size());
	for (size_t i = 0; i < a.samplers.size(); i++) {
		const auto& x = a.samplers[i];
		const auto& y = b.samplers[i];
		if (x == y) continue;
		if (x.indirect_root != y.indirect_root) return fmt::format("sampler[{}].indirect_root", i);
		if (x.indirect_mapping_offset != y.indirect_mapping_offset)
			return fmt::format("sampler[{}].mapping_offset", i);
		if (x.indirect_search_iterations != y.indirect_search_iterations)
			return fmt::format("sampler[{}].search_iterations", i);
		return fmt::format("sampler[{}].?", i);
	}
	return "equal";
}

static std::string SpecFingerprint(const ShaderRecompiler::IR::ResourceSpecialization& s) {
	std::string out;
	for (size_t i = 0; i < s.buffers.size(); i++) {
		const auto& b = s.buffers[i];
		out += fmt::format(" b{}[s={:x},f={},w={:x},oob={},se={},ir={:x},mo={},it={}]", i,
		                   b.packed_stride, static_cast<int>(b.descriptor_format),
		                   b.descriptor_swizzle, b.zero_stride_oob, b.scalar_empty,
		                   b.indirect_root, b.indirect_mapping_offset, b.indirect_search_iterations);
	}
	for (size_t i = 0; i < s.images.size(); i++) {
		const auto& m = s.images[i];
		out += fmt::format(" i{}[nc={},d={},mip={},cf={},sw={:x},srgb={},ir={:x},mo={},it={},"
		                   "cube={},sd={},fm={},h={}]",
		                   i, static_cast<int>(m.numeric_class), static_cast<int>(m.dimension),
		                   m.mip_count, static_cast<int>(m.conversion_format), m.shader_swizzle,
		                   static_cast<int>(m.srgb_decode), m.indirect_root, m.indirect_mapping_offset,
		                   m.indirect_search_iterations, m.cube, m.skip_degamma, m.fmask, m.heap);
	}
	for (size_t i = 0; i < s.samplers.size(); i++) {
		const auto& p = s.samplers[i];
		out += fmt::format(" p{}[ir={:x},mo={},it={}]", i, p.indirect_root,
		                   p.indirect_mapping_offset, p.indirect_search_iterations);
	}
	return out;
}

static void AsyncTraceSkip(const char* what, uint64_t id) {
	if (!AsyncWaitTraceEnabled()) {
		return;
	}
	static std::atomic<uint32_t> logged {0};
	if (logged.fetch_add(1, std::memory_order_relaxed) >= 4096) {
		return;
	}
	LOGF("\tFLIPT async skip: %s id=0x%016llx\n", what,
	     static_cast<unsigned long long>(id));
}

bool StableSpeculationEnabled() {
	static const bool enabled = [] {
		const auto* value = std::getenv("KYTY_STABLE_SPECULATION");
		return value == nullptr || std::strcmp(value, "0") != 0;
	}();
	return enabled;
}

struct ShaderReadProvenance {
	bool unstable = false;
	uint64_t generation = 0;
	std::vector<std::pair<uint64_t, uint64_t>> unstable_ranges;
};

bool ReadShaderGuestMemory(void* userdata, uint64_t address, std::span<uint32_t> values) {
	// Scalar and unformatted buffer dependencies use the same backing as native raw loads.
	// Image synchronization belongs to formatted buffer bindings, not these reads.
	if (userdata != nullptr && StableSpeculationEnabled()) {
		auto& provenance = *static_cast<ShaderReadProvenance*>(userdata);
		uint64_t generation = 0;
		if (Libs::LibKernel::Memory::MayBeGpuWritten(address, values.size_bytes(), &generation)) {
			provenance.unstable = true;
			provenance.generation = std::max(provenance.generation, generation);
			provenance.unstable_ranges.emplace_back(address, values.size_bytes());
		}
	}
	return !values.empty() &&
	       Libs::LibKernel::Memory::TryReadBufferBacking(address, values.data(), values.size_bytes());
}

void DumpShader(std::span<const uint32_t> words, const std::string& name) {
	if (!Config::GraphicsDebugDumpEnabled()) {
		return;
	}
	const auto path = Config::GetShaderLogFolder() / name;
	Common::File::CreateDirectories(path.parent_path());
	Common::File file(path);
	if (file.IsInvalid()) {
		const auto path_text = Common::PathToString(path);
		LOGF_COLOR(Log::Color::BrightRed, "Can't create file: %s\n", path_text.c_str());
		return;
	}
	file.Write(words.data(), words.size_bytes());
}

void ValidateShaderSpirv(const char* stage, uint64_t shader_hash,
                         const std::vector<uint32_t>& spirv, bool maintenance8_enabled) {
	if (!Config::ShaderValidationEnabled()) {
		return;
	}
	spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_3);
	std::string          messages;
	tools.SetMessageConsumer([&messages](spv_message_level_t, const char*,
	                                     const spv_position_t& position, const char* message) {
		messages += fmt::format("{}: {} ({}) {}\n", static_cast<int>(position.line),
		                        static_cast<int>(position.column), static_cast<int>(position.index),
		                        message);
	});
	spvtools::ValidatorOptions validator_options;
	validator_options.SetAllowOffsetTextureOperand(maintenance8_enabled);
	if (tools.Validate(spirv.data(), spirv.size(), validator_options)) {
		return;
	}
	spvtools::SpirvTools disassembler(SPV_ENV_VULKAN_1_2);
	std::string          text;
	disassembler.Disassemble(spirv, &text,
	                         static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_NO_HEADER) |
	                             static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_FRIENDLY_NAMES) |
	                             static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_COMMENT) |
	                             static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_INDENT) |
	                             static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_COLOR));
	LOGF("%s\n", text.c_str());
	EXIT("ShaderRecompiler %s SPIR-V validation failed hash=0x%016" PRIx64 ":\n%s", stage,
	     shader_hash, messages.c_str());
}

} // namespace

AsyncCompiler::AsyncCompiler() {
	// The compile storm is throughput-bound: one driver/pipeline job can hold the only
	// worker for seconds while thousands of module translations queue behind it. GTA VI
	// explicitly opts into more workers; the default stays single-threaded so unrelated
	// titles keep their previous timing. Driver-cache access is still serialized by
	// DriverCacheMutex inside pipeline creation, and the store thread serializes writes.
	uint32_t workers = 1;
	if (const auto* text = std::getenv("KYTY_ASYNC_WORKERS"); text != nullptr) {
		const auto value = std::strtoul(text, nullptr, 10);
		if (value >= 1 && value <= 16) {
			workers = static_cast<uint32_t>(value);
		}
	}
	for (uint32_t i = 0; i < workers; i++) {
		m_threads.emplace_back([this, i](std::stop_token stop) { WorkerRun(stop, i); });
	}
}

namespace {

thread_local std::shared_ptr<ShaderAttribution> t_shader_attribution;

bool ShaderAttributionEnabled() {
	static const bool enabled = std::getenv("KYTY_SHADER_ATTRIBUTION") != nullptr;
	return enabled;
}

uint64_t ShaderAttributionMinNs() {
	static const uint64_t value = [] {
		const auto* text = std::getenv("KYTY_SHADER_ATTRIBUTION_MS");
		return (text != nullptr ? std::strtoull(text, nullptr, 10) : 100ull) * 1000000ull;
	}();
	return value;
}

std::mutex g_attribution_mutex;
std::unordered_map<const std::atomic<bool>*, std::weak_ptr<ShaderAttribution>> g_attributions;

void RegisterAttribution(const std::atomic<bool>& done,
	                     const std::shared_ptr<ShaderAttribution>& attribution) {
	if (!attribution) return;
	std::scoped_lock lock(g_attribution_mutex);
	g_attributions[&done] = attribution;
}

std::shared_ptr<ShaderAttribution> FindAttribution(const std::atomic<bool>& done) {
	std::scoped_lock lock(g_attribution_mutex);
	const auto found = g_attributions.find(&done);
	return found != g_attributions.end() ? found->second.lock() : nullptr;
}

uint64_t SpecializationIdentity(const ShaderRecompiler::IR::ResourceSpecialization& value) {
	ShaderRecompiler::IR::Writer writer;
	ShaderRecompiler::IR::IoAll(writer, value);
	return XXH3_64bits(writer.bytes.data(), writer.bytes.size());
}

void LogAttribution(const std::shared_ptr<ShaderAttribution>& value) {
	if (!value || value->logged.exchange(true, std::memory_order_relaxed)) return;
	const auto total = value->queue_ns.load() + value->translate_ns.load() +
	                   value->ir_pass_ns.load() + value->emit_ns.load() +
	                   value->module_ns.load() + value->pipeline_ns.load();
	if (total < ShaderAttributionMinNs() && value->wait_ns.load() < ShaderAttributionMinNs()) return;
	static std::atomic<uint32_t> lines {0};
	const auto line = lines.fetch_add(1, std::memory_order_relaxed);
	if (line >= 4096) return;
	std::printf("SHADER_ATTR key=0x%016llx module=0x%016llx spec=0x%016llx plan=0x%016llx "
	     "stage=%s worker=%u state=completed speculative=%u required=%u queue_ms=%llu "
	     "translate_ms=%llu ir_ms=%llu emit_ms=%llu module_ms=%llu pipeline_ms=%llu "
	     "wait_ms=%llu total_ms=%llu words=%llu callable=%u jump_tables=%u jump_targets=%u "
	     "jump_fallback=\"%s\" guarded_loads=%u guard_eligibility=diagnostic_only "
	     "selection_merges=%u phi=%u wave64=%s store=%s adopted=%u\n",
	     static_cast<unsigned long long>(value->program_key),
	     static_cast<unsigned long long>(value->module_key),
	     static_cast<unsigned long long>(value->specialization),
	     static_cast<unsigned long long>(value->resource_plan), ShaderRecompiler::StageName(value->stage),
	     value->worker.load(), value->speculative, !value->speculative,
	     static_cast<unsigned long long>(value->queue_ns.load() / 1000000ull),
	     static_cast<unsigned long long>(value->translate_ns.load() / 1000000ull),
	     static_cast<unsigned long long>(value->ir_pass_ns.load() / 1000000ull),
	     static_cast<unsigned long long>(value->emit_ns.load() / 1000000ull),
	     static_cast<unsigned long long>(value->module_ns.load() / 1000000ull),
	     static_cast<unsigned long long>(value->pipeline_ns.load() / 1000000ull),
	     static_cast<unsigned long long>(value->wait_ns.load() / 1000000ull),
	     static_cast<unsigned long long>(total / 1000000ull),
	     static_cast<unsigned long long>(value->spirv_words.load()), value->callable,
	     value->jump_tables, value->jump_targets, value->fallback.c_str(), value->guarded_loads,
	     value->selection_merges, value->phi_nodes,
	     value->wave64_single ? "single-half" : "normal",
	     value->stored ? "queued" : (value->callable ? "excluded-callable" : "none"), value->adopted);
	std::fflush(stdout);
	if ((line & 127u) == 127u) {
		const auto speculation = GetShaderSpeculationStats();
		std::printf("SHADER_SPEC posted=%llu started=%llu completed=%llu discarded=%llu "
		            "deferred=%llu adopted=%llu\n",
		            static_cast<unsigned long long>(speculation.posted),
		            static_cast<unsigned long long>(speculation.started),
		            static_cast<unsigned long long>(speculation.completed),
		            static_cast<unsigned long long>(speculation.discarded),
		            static_cast<unsigned long long>(speculation.deferred),
		            static_cast<unsigned long long>(speculation.adopted));
		std::fflush(stdout);
	}
}

} // namespace

void ShaderAttributionNotePipeline(uint64_t elapsed_ns) {
	if (t_shader_attribution) {
		t_shader_attribution->pipeline_ns.fetch_add(elapsed_ns, std::memory_order_relaxed);
	}
}

void AsyncCompiler::WorkerRun(std::stop_token stop, uint32_t worker_id) {
	EXIT_IF(worker_id >= m_running.size());
	auto& running = m_running[worker_id];
	std::unique_lock lock(m_mutex);
	// Once stop is requested the wait returns false only when the queue is empty.
	while (m_ready.wait(lock, stop, [this] { return !m_jobs.empty(); })) {
		auto job = std::move(m_jobs.front());
		m_jobs.pop_front();
		running.kind.store(static_cast<uint32_t>(job.tag.kind), std::memory_order_relaxed);
		running.key.store(job.tag.key, std::memory_order_relaxed);
		const auto started_ns = SteadyNowNs();
		running.since_ns.store(started_ns, std::memory_order_release);
		if (job.tag.attribution) {
			job.tag.attribution->worker.store(worker_id, std::memory_order_relaxed);
			job.tag.attribution->queue_ns.store(
			    started_ns > job.posted_ns ? started_ns - job.posted_ns : 0,
			    std::memory_order_relaxed);
			job.tag.attribution->state.store(1, std::memory_order_release);
		}
		m_started.fetch_add(1, std::memory_order_relaxed);
		lock.unlock();
		t_shader_attribution = job.tag.attribution;
		job.job();
		t_shader_attribution.reset();
		lock.lock();
		const auto elapsed_ns = SteadyNowNs() - started_ns;
		if (AsyncWaitTraceEnabled() && elapsed_ns >= 2000000000ull) {
			LOGF("\tFLIPT async long: kind=%s key=0x%016llx wait_ms=%llu run_ms=%llu\n",
			     AsyncKindName(static_cast<uint32_t>(job.tag.kind)),
			     static_cast<unsigned long long>(job.tag.key),
			     static_cast<unsigned long long>(
			         job.posted_ns != 0 && started_ns > job.posted_ns
			             ? (started_ns - job.posted_ns) / 1000000ull
			             : 0),
			     static_cast<unsigned long long>(elapsed_ns / 1000000ull));
		}
		m_finished.fetch_add(1, std::memory_order_relaxed);
		if (job.tag.attribution) {
			job.tag.attribution->state.store(2, std::memory_order_release);
			job.tag.attribution->wait_ns.store(
			    job.posted_ns != 0 ? SteadyNowNs() - job.posted_ns : elapsed_ns,
			    std::memory_order_relaxed);
			LogAttribution(job.tag.attribution);
		}
		running.since_ns.store(0, std::memory_order_release);
		running.key.store(0, std::memory_order_relaxed);
	}
}

AsyncCompiler::~AsyncCompiler() {
	Finish();
}

uint64_t AsyncCompiler::PostWith(Common::UniqueFunction<void>&& job, JobTag tag, bool priority,
                                 bool speculative) {
	m_posted.fetch_add(1, std::memory_order_relaxed);
	const auto id = m_next_id.fetch_add(1, std::memory_order_relaxed) + 1;
	{
		std::scoped_lock lock(m_mutex);
		QueuedJob queued {.job = std::move(job), .tag = tag, .id = id, .posted_ns = SteadyNowNs(),
		                  .speculative = speculative};
		if (priority) {
			m_jobs.push_front(std::move(queued));
		} else if (speculative) {
			m_jobs.push_back(std::move(queued));
		} else {
			// Execution-time work always outranks speculation. Keep the insertion stable
			// among execution jobs, ahead of every queued prefetch job.
			auto at = std::find_if(m_jobs.begin(), m_jobs.end(),
			                       [](const QueuedJob& entry) { return entry.speculative; });
			m_jobs.insert(at, std::move(queued));
		}
	}
	m_ready.notify_one();
	return id;
}

uint64_t AsyncCompiler::Post(Common::UniqueFunction<void>&& job, JobTag tag) {
	return PostWith(std::move(job), tag, false, false);
}

void AsyncCompiler::PostPriority(Common::UniqueFunction<void>&& job, JobTag tag) {
	(void)PostWith(std::move(job), tag, true, false);
}

uint64_t AsyncCompiler::PostPrefetch(Common::UniqueFunction<void>&& job, JobTag tag) {
	return PostWith(std::move(job), tag, false, true);
}

bool AsyncCompiler::Boost(uint64_t job_id) {
	if (job_id == 0) {
		return false;
	}
	bool moved = false;
	{
		std::scoped_lock lock(m_mutex);
		const auto it = std::find_if(m_jobs.begin(), m_jobs.end(),
		                             [job_id](const QueuedJob& job) { return job.id == job_id; });
		if (it != m_jobs.end()) {
			if (it != m_jobs.begin()) {
				QueuedJob job = std::move(*it);
				m_jobs.erase(it);
				// Promotion also clears the speculative mark: this is now the ring's dependency.
				job.speculative = false;
				m_jobs.push_front(std::move(job));
				moved = true;
			}
		}
	}
	if (moved) {
		m_ready.notify_one();
	}
	return moved;
}

AsyncCompiler::Snapshot AsyncCompiler::GetSnapshot() {
	Snapshot snapshot;
	{
		std::scoped_lock lock(m_mutex);
		snapshot.depth = m_jobs.size();
	}
	snapshot.posted   = m_posted.load(std::memory_order_relaxed);
	snapshot.started  = m_started.load(std::memory_order_relaxed);
	snapshot.finished = m_finished.load(std::memory_order_relaxed);
	const auto now = SteadyNowNs();
	for (uint32_t worker = 0; worker < m_running.size(); ++worker) {
		const auto since_ns = m_running[worker].since_ns.load(std::memory_order_acquire);
		if (since_ns == 0) continue;
		const auto running_ms = now > since_ns ? (now - since_ns) / 1'000'000ull : 0;
		if (snapshot.running_worker == UINT32_MAX || running_ms > snapshot.running_ms) {
			snapshot.running_worker = worker;
			snapshot.running_ms = running_ms;
			snapshot.running_kind =
			    static_cast<JobKind>(m_running[worker].kind.load(std::memory_order_relaxed));
			snapshot.running_key = m_running[worker].key.load(std::memory_order_relaxed);
		}
	}
	return snapshot;
}

void AsyncCompiler::Finish() {
	m_ready.notify_all();
	for (auto& thread: m_threads) {
		thread = {};
	}
	m_threads.clear();
}

ShaderRecompiler::Spirv::Profile SpirvProfile(const GraphicContext& graphics) {
	// AMD GPUs (vendor 0x1002) run NMin/NMax as v_min/v_max, which give the guest's NaN and
	// signed-zero results; GLSL.std.450 alone does not order -0 below +0.
	return {.maintenance8           = graphics.maintenance8_enabled,
	        .native_float_min_max   = graphics.physical_device_properties.vendorID == 0x1002u,
	        .device_clock_period_ps = graphics.device_clock_period_ps,
	        .robust_buffer_access   = graphics.robust_buffer_access_enabled,
	        .r8_srgb_views          = graphics.r8_srgb_views,
	        .r8g8_srgb_views        = graphics.r8g8_srgb_views,
	        .relaxed_float          = Config::RelaxedShaderFloatEnabled(),
	        .ray_query              = graphics.ray_query_enabled};
}

std::filesystem::path ShaderStorePath() {
	if (KYTY_BUILD != KYTY_BUILD_RELEASE || !Config::ShaderCacheEnabled() ||
	    Config::GraphicsDebugDumpEnabled() || std::getenv("KYTY_NO_SHADER_STORE") != nullptr) {
		return {};
	}
	const auto title_id = PipelineCacheTitleId();
	if (title_id.empty()) {
		return {};
	}
	return std::filesystem::path("_PipelineCache") / (title_id + ".shaders");
}

bool GraphicsPipelineKey::operator==(const GraphicsPipelineKey& other) const {
	return std::memcmp(this, &other, sizeof(*this)) == 0;
}

std::size_t PipelineCache::GraphicsPipelineKeyHash::operator()(const GraphicsPipelineKey& key) const {
	return XXH3_64bits(&key, sizeof(key));
}

std::span<const uint32_t> PipelineCache::Program::FunctionCode() const {
	return call_source
	    ? std::span<const uint32_t>(call_source->linked->code).subspan(call_source->code.size())
	    : std::span<const uint32_t>{};
}

bool PipelineCache::Program::RefreshCallSource(const ShaderRecompiler::IR::SrtRuntime& runtime) {
	const auto revision = call_source->revision;
	ShaderRecompiler::RefreshShaderSource(*call_source, runtime);
	resource_plan.source_reads = call_source->reads;
	return revision != call_source->revision;
}

template <bool HasCalls>
ShaderModule* PipelineCache::Program::FindModule(const ShaderRecompiler::IR::SrtRuntime& runtime,
                                                 ShaderRecompiler::IR::PushData::Window push_data) {
	if (!ShaderRecompiler::IR::MaterializeResources(resource_plan, runtime, resources,
	                                                specialization)) {
		PipelineCacheLog("!!! SHADER DISPATCH SKIP (resource materialization failed); rendering "
		                 "is incomplete");
		PipelineNoteSkip();
		skip_dispatch = true;
		return nullptr;
	}
	// A finite cap is a correctness diagnostic, never permission to bind incompatible SPIR-V.
	// Zero means unlimited and is the default correctness configuration.
	static const size_t callable_variant_cap = [] {
		const char* text = std::getenv("KYTY_CALLABLE_VARIANTS");
		return text != nullptr ? static_cast<size_t>(std::strtoull(text, nullptr, 10)) : size_t {0};
	}();
	static const size_t program_variant_cap = [] {
		const char* text = std::getenv("KYTY_SPEC_VARIANTS");
		return text != nullptr ? static_cast<size_t>(std::strtoull(text, nullptr, 10)) : size_t {0};
	}();
	const auto  current_fc = [&] {
		if constexpr (HasCalls) {
			return FunctionCode();
		} else {
			return std::span<const uint32_t> {};
		}
	}();
	size_t      same    = 0;
	ShaderModule* fallback = nullptr;
	for (auto& candidate: modules) {
		const auto& layout = candidate.info.bindings;
		if (layout.push_data_start_dword !=
		    push_data.StartFor(layout.ShaderDataDwords(), candidate.info.stage)) {
			continue;
		}
		if constexpr (HasCalls) {
			if (!std::ranges::equal(candidate.function_code, current_fc)) continue;
		}
		same++;
		if (fallback == nullptr) fallback = &candidate;
		if (candidate.specialization == specialization) {
			return &candidate;
		}
	}
	const size_t variant_cap = HasCalls ? callable_variant_cap : program_variant_cap;
	if (variant_cap != 0 && fallback != nullptr && same >= variant_cap) {
		PipelineNoteCorrectnessFailure(CorrectnessFailure::SpecializationCap);
		static const bool progkey_stats = std::getenv("KYTY_PROGKEY_STATS") != nullptr;
		if (progkey_stats) {
			static std::atomic<uint32_t> logged {0};
			if (logged.fetch_add(1, std::memory_order_relaxed) < 64) {
				std::fprintf(stderr,
				             "FindModule<%d> variant-cap i=%zu same=%zu cap=%zu diff=%s\n",
				             HasCalls ? 1 : 0,
				             static_cast<size_t>(fallback - modules.data()), same, variant_cap,
				             SpecDiff(fallback->specialization, specialization).c_str());
			}
		}
		EXIT("shader specialization cap reached without an exact match: calls=%d same=%zu cap=%zu diff=%s\n",
		     HasCalls ? 1 : 0, same, variant_cap,
		     SpecDiff(fallback->specialization, specialization).c_str());
	}
	if constexpr (HasCalls) {
		static const bool progkey_stats = std::getenv("KYTY_PROGKEY_STATS") != nullptr;
		if (progkey_stats && !modules.empty()) {
			static std::atomic<uint32_t> logged {0};
			if (logged.fetch_add(1, std::memory_order_relaxed) < 48) {
				const auto fc = FunctionCode();
				const auto cur_hash = XXH3_64bits(fc.data(), fc.size_bytes());
				for (size_t i = 0; i < modules.size() && i < 4; i++) {
					auto& m = modules[i];
					const auto fn_hash =
					    XXH3_64bits(m.function_code.data(), m.function_code.size() * sizeof(uint32_t));
					std::fprintf(stderr,
					             "FindModule<true> miss i=%zu win_eq=%d spec_eq=%d fc_eq=%d "
					             "fc_hash=0x%016llx mn_hash=0x%016llx fc_n=%zu mn=%zu diff=%s\n",
					             i,
					             m.info.bindings.push_data_start_dword ==
					                 push_data.StartFor(m.info.bindings.ShaderDataDwords(),
					                                    m.info.stage),
					             m.specialization == specialization,
					             std::ranges::equal(m.function_code, fc), cur_hash, fn_hash,
					             fc.size(), m.function_code.size(),
					             SpecDiff(m.specialization, specialization).c_str());
				}
			}
		}
	}
	return nullptr;
}

ShaderModule* PipelineCache::Program::FindMaterializedModule(
    ShaderRecompiler::IR::PushData::Window push_data) {
	for (auto& candidate: modules) {
		const auto& layout = candidate.info.bindings;
		if (layout.push_data_start_dword !=
		        push_data.StartFor(layout.ShaderDataDwords(), candidate.info.stage) ||
		    candidate.specialization != specialization) {
			continue;
		}
		return &candidate;
	}
	return nullptr;
}

ShaderModule& PipelineCache::CompileModule(Program& program, const ProgramKey& key,
                                           ShaderRecompiler::CompileOptions       options,
                                           ShaderRecompiler::TranslateResult      translated,
                                           ShaderRecompiler::IR::PushData::Window push_data) {
	// The same inputs give the same module id across runs.
	const auto function_code = program.FunctionCode();
	static const bool progkey_stats = std::getenv("KYTY_PROGKEY_STATS") != nullptr;
	if (progkey_stats &&
	    (key.hash == 0xa2c2ef490b824ac3ull || key.hash == 0xd53e1aa139f3cbe3ull ||
	     key.hash == 0x5dec0a37aba3958cull)) {
		static std::mutex                             dump_mutex;
		static std::unordered_map<uint64_t, uint32_t> dump_seen;
		std::scoped_lock                              dump_lock(dump_mutex);
		if (dump_seen[key.hash]++ < 24) {
			std::string addrs;
			if (program.call_source != nullptr) {
				for (const auto& call: program.call_source->calls) {
					addrs += fmt::format(" {:#x}", call.address);
				}
			}
			std::string raw;
			for (size_t bi = 0; bi < program.resources.buffers.size() && bi < 6; bi++) {
				const auto& d = program.resources.buffers[bi].dwords;
				raw += fmt::format(" r{}[{:08x} {:08x} {:08x} {:08x} n={}]", bi, d[0], d[1], d[2],
				                   d[3], program.resources.buffers[bi].dword_count);
			}
			std::fprintf(stderr,
			             "SPECDUMP hash=0x%016llx modules=%zu fc_hash=0x%016llx fc_n=%zu "
			             "has_calls=%d addr=%s%s%s\n",
			             static_cast<unsigned long long>(key.hash), program.modules.size(),
			             static_cast<unsigned long long>(
			                 XXH3_64bits(function_code.data(), function_code.size_bytes())),
			             function_code.size(), program.call_source != nullptr ? 1 : 0, addrs.c_str(),
			             SpecFingerprint(program.specialization).c_str(), raw.c_str());
		}
	}
	// Item A: content dedupe. FindModule is supposed to have returned an existing module whose
	// (function_code, specialization, push data window) match, but a call-source program can
	// miss it; never append a byte-identical duplicate (each one is a multi-second driver
	// compile). This check uses the same fields as FindModule, so a hit here also proves the
	// earlier search's comparison diverged.
	for (auto& candidate: program.modules) {
		const auto& layout = candidate.info.bindings;
		if (layout.push_data_start_dword !=
		        push_data.StartFor(layout.ShaderDataDwords(), candidate.info.stage) ||
		    candidate.specialization != program.specialization ||
		    candidate.function_code.size() != function_code.size() ||
		    !std::ranges::equal(candidate.function_code, function_code)) {
			continue;
		}
		if (progkey_stats) {
			static std::atomic<uint32_t> logged {0};
			if (logged.fetch_add(1, std::memory_order_relaxed) < 256) {
				PipelineCacheLog("PROGKEY exact-dup: hash=0x{:016x} modules={} fc_hash=0x{:016x} "
				     "fc_n={} id=0x{:016x}",
				     static_cast<unsigned long long>(key.hash), program.modules.size(),
				     static_cast<unsigned long long>(
				         XXH3_64bits(function_code.data(), function_code.size_bytes())),
				     function_code.size(), static_cast<unsigned long long>(candidate.id));
			}
		}
		return candidate;
	}
	g_compile_count.fetch_add(1, std::memory_order_relaxed);
	Common::DebugCounters::ScopedTimer timer(Common::DebugCounters::Counter::ShadersCompiled,
	                                         Common::DebugCounters::Counter::ShaderCompileNs,
	                                         Common::DebugCounters::Peak::ShaderCompileNs);
	const auto profile = SpirvProfile(m_graphics);
	options.profile    = &profile;
	const auto compile_begin = SteadyNowNs();
	auto result = ShaderRecompiler::CompileProgram(std::move(translated), options,
	                                               program.specialization, push_data);
	if (t_shader_attribution) {
		t_shader_attribution->emit_ns.store(result.emit_ns, std::memory_order_relaxed);
		t_shader_attribution->ir_pass_ns.store(
		    SteadyNowNs() - compile_begin - result.emit_ns, std::memory_order_relaxed);
		t_shader_attribution->spirv_words.store(result.spirv.size(), std::memory_order_relaxed);
		t_shader_attribution->specialization = SpecializationIdentity(program.specialization);
		t_shader_attribution->jump_tables = result.diagnostics.jump_tables;
		t_shader_attribution->jump_targets = result.diagnostics.jump_targets;
		t_shader_attribution->guarded_loads = result.diagnostics.guarded_loads;
		t_shader_attribution->callable = result.diagnostics.callable;
		t_shader_attribution->fallback = result.diagnostics.jump_fallback;
		t_shader_attribution->selection_merges = result.selection_merges;
		t_shader_attribution->phi_nodes = result.phi_nodes;
	}
	auto info = std::move(result.program).TakeCompiledInfo();
	if (const auto* workgroup = ShaderWorkgroupInput(key.stage, options.input_info)) {
		info.subgroup_size = std::min(info.wave_size, workgroup->host_subgroup_size);
	}

	if (progkey_stats && program.call_source != nullptr) {
		static std::atomic<uint32_t> logged {0};
		if (logged.fetch_add(1, std::memory_order_relaxed) < 4000) {
			std::string addrs;
			for (const auto& call: program.call_source->calls) {
				addrs += fmt::format(" {:#x}", call.address);
			}
			LOGF("PROGKEY call-compile: hash=0x%016llx modules=%zu fc_hash=0x%016llx fc_n=%zu "
			     "addr=%s\n",
			     static_cast<unsigned long long>(key.hash), program.modules.size(),
			     static_cast<unsigned long long>(XXH3_64bits(function_code.data(),
			                                                 function_code.size_bytes())),
			     function_code.size(), addrs.c_str());
		}
		// Crash-resilient churn summary: unique call signatures per shader on the way to any
		// wall. If unique == compiles, the game is walking genuine callable content; if unique
		// stays flat while compiles climb, the same target recompiles (a loop).
		struct ChurnStats {
			std::mutex                                                         mutex;
			std::unordered_map<uint64_t, std::unordered_set<uint64_t>>         signatures;
			std::unordered_map<uint64_t, uint32_t>                             compiles;
			uint32_t                                                           total = 0;
		};
		static ChurnStats churn;
		std::scoped_lock  lock(churn.mutex);
		uint64_t          signature = XXH3_64bits(function_code.data(), function_code.size_bytes());
		for (const auto& call: program.call_source->calls) {
			signature = XXH3_64bits(&call.address, sizeof(call.address)) ^ (signature * 0x9e3779b97f4a7c15ull);
		}
		churn.compiles[key.hash]++;
		churn.signatures[key.hash].insert(signature);
		churn.total++;
		if (churn.total % 200 == 0) {
			for (const auto& [hash, compiles]: churn.compiles) {
				if (compiles < 32) continue;
				PipelineCacheLog("PROGKEY churn: hash=0x{:016x} compiles={} unique_signatures={}",
				     static_cast<unsigned long long>(hash), compiles,
				     churn.signatures[hash].size());
			}
		}
	}
	ShaderRecompiler::IR::Writer inputs;
	ShaderRecompiler::IR::IoAll(inputs, key.stage, key.hash, key.user_data_count, key.static_state,
	                            info.bindings.push_data_start_dword, program.specialization);
	inputs.Raw(function_code.data(), function_code.size_bytes()); // Last, so it needs no size.
	const auto id = XXH3_64bits(inputs.bytes.data(), inputs.bytes.size());
	if (progkey_stats && program.call_source != nullptr) {
		// Compiles versus byte-distinct modules (the id covers specialization and function
		// code). unique_ids == compiles means every compile was genuine content; a gap means
		// the same module was appended again.
		struct IdStats {
			std::mutex                                                     mutex;
			std::unordered_map<uint64_t, std::unordered_set<uint64_t>>     ids;
			std::unordered_map<uint64_t, uint32_t>                         compiles;
		};
		static IdStats    id_stats;
		std::scoped_lock  lock(id_stats.mutex);
		auto&             ids = id_stats.ids[key.hash];
		ids.insert(id);
		const auto compiles = ++id_stats.compiles[key.hash];
		if (compiles % 40 == 0) {
			PipelineCacheLog("PROGKEY ids: hash=0x{:016x} compiles={} unique_ids={} modules={}",
			     static_cast<unsigned long long>(key.hash), compiles, ids.size(),
			     program.modules.size());
		}
	}

	const auto* stage = ShaderRecompiler::StageName(key.stage);
	DumpShader(result.spirv, fmt::format("{}_{:016x}_{:016x}.spv", stage, key.hash, id));
	ValidateShaderSpirv(stage, key.hash, result.spirv, profile.maintenance8);
	if (id == 0x3224965707ca2154ull && std::getenv("KYTY_SHADER_MODULE_DUPLICATE") != nullptr) {
		const auto spirv_hash =
		    XXH3_64bits(result.spirv.data(), result.spirv.size() * sizeof(uint32_t));
		LOGF("Shader module duplicate probe: id=0x%016llx words=%zu hash=0x%016llx "
		     "device=%p dispatch=%p pcode=%p align=%zu thread=%zu\n",
		     static_cast<unsigned long long>(id), result.spirv.size(),
		     static_cast<unsigned long long>(spirv_hash),
		     static_cast<void*>(static_cast<VkDevice>(m_graphics.device)),
		     reinterpret_cast<void*>(VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateShaderModule),
		     static_cast<const void*>(result.spirv.data()),
		     reinterpret_cast<uintptr_t>(result.spirv.data()) & 63u,
		     std::hash<std::thread::id>{}(std::this_thread::get_id()));
		const auto duplicate = CompileSPV(result.spirv, m_graphics.device);
		m_graphics.device.destroyShaderModule(duplicate, nullptr);
	}
	const auto module_begin = SteadyNowNs();
	auto& module = program.modules.emplace_back(ShaderModule {
	    .id             = id,
	    .module         = CompileSPV(result.spirv, m_graphics.device),
	    .info           = std::move(info),
	    .specialization = program.specialization,
	    .function_code  = {function_code.begin(), function_code.end()},
	    .shader_hash    = key.hash,
	});
	if (t_shader_attribution) {
		t_shader_attribution->module_ns.store(SteadyNowNs() - module_begin, std::memory_order_relaxed);
		t_shader_attribution->module_key = id;
		t_shader_attribution->stored = program.call_source == nullptr;
	}
	m_compiled[static_cast<size_t>(key.stage)]++;
	// KYTY_SHADER_ID_LOG maps a GPU-work-trace program id back to the guest shader and stage.
	static const bool shader_id_log = std::getenv("KYTY_SHADER_ID_LOG") != nullptr;
	if (shader_id_log) {
		LOGF("Shader module: id=0x%016" PRIx64 " stage=%s shader=0x%016" PRIx64 " user_data=%u\n",
		     id, stage, key.hash, key.user_data_count);
	}
	// Guest geometry shaders are compiled through the host mesh stage.
	std::printf("Shaders: VS %u | PS %u | CS %u | GS %u | LS %u | HS %u | TES %u\n",
	            m_compiled[static_cast<size_t>(ShaderType::Vertex)].load(),
	            m_compiled[static_cast<size_t>(ShaderType::Pixel)].load(),
	            m_compiled[static_cast<size_t>(ShaderType::Compute)].load(),
	            m_compiled[static_cast<size_t>(ShaderType::Mesh)].load(),
	            m_compiled[static_cast<size_t>(ShaderType::Local)].load(),
	            m_compiled[static_cast<size_t>(ShaderType::TessellationControl)].load(),
	            m_compiled[static_cast<size_t>(ShaderType::TessellationEvaluation)].load());
	// The inputs of these come from the stage's static key.
	if (key.stage == ShaderType::Pixel &&
	    options.input_info.pixel->parameter_mode == ShaderPixelParameterMode::Rectangle) {
		module.rect_parameters = RectListParameters(*options.input_info.pixel, module.info);
	} else if (key.stage == ShaderType::Mesh) {
		module.mesh_task = options.input_info.vertex->indirect_draw;
	}
	// Callable modules are not stored yet: reusing one on a warm run needs rebuilding the live
	// call source (whose user-data query can abort on some shaders, see ShaderCalls.cpp), which
	// is unsafe until that path is fixed. They are recompiled once per run instead.
	if (program.call_source == nullptr) {
		StoreModule(key, program, module, result.spirv);
	}
	return module;
}

template <typename InputInfo>
const ShaderModule* PipelineCache::GetProgram(const ShaderParams& params, InputInfo& input_info,
                                              ShaderRecompiler::IR::PushData::Window& push_data) {
	m_last_module_pending = false;
	const auto user_data = std::span(params.user_data).first(params.user_data_count);
	ShaderReadProvenance speculative_reads;
	ShaderRecompiler::IR::SrtRuntime runtime {
	    .user_data                  = user_data,
	    .shader_base                = params.Base(),
	    .userdata                   = m_prefetching ? &speculative_reads : nullptr,
	    .read_specialization_memory = ReadShaderGuestMemory,
	    .image_heap                 = m_image_heap,
	};
	ShaderRecompiler::CompileOptions options {.wave_size = input_info.wave_size};
	if constexpr (std::is_same_v<InputInfo, ShaderVertexInputInfo>) {
		options.stage            = input_info.logical_stage;
		options.input_info.vertex = &input_info;
		options.user_data_base   = 8;
		if (options.stage == ShaderType::Mesh ||
		    options.stage == ShaderType::TessellationControl) {
			options.user_data_base = 0;
		}
		if (options.stage == ShaderType::Mesh) {
			options.wave_size = input_info.mesh.wave_size;
		}
	} else if constexpr (std::is_same_v<InputInfo, ShaderPixelInputInfo>) {
		options.stage            = ShaderType::Pixel;
		options.input_info.pixel = &input_info;
	} else {
		static_assert(std::is_same_v<InputInfo, ShaderComputeInputInfo>);
		options.stage              = ShaderType::Compute;
		options.input_info.compute = &input_info;
		runtime.workgroup_counts   = input_info.workgroup_counts;
		runtime.indirect_args_address = input_info.indirect_args_address;
	}
	m_lookup_key.stage           = options.stage;
	m_lookup_key.hash            = params.hash;
	m_lookup_key.user_data_count = params.user_data_count;
	BuildStageStaticKey(input_info, m_lookup_key.static_state);
	auto entry = m_program_cache.find(m_lookup_key);
	const auto bind = [&](const ShaderModule& module) {
		input_info.stage = {.module = &module, .resources = &entry->second.resources};
		module.info.bindings.AdvancePushData(push_data, module.info.stage);
		return &module;
	};
	bool source_changed = false;
	if (entry != m_program_cache.end()) {
		auto& cached = entry->second;
		if (cached.skip_dispatch) return nullptr;
		ShaderModule* module = nullptr;
		if (cached.call_source) {
			source_changed = cached.RefreshCallSource(runtime);
			if (!source_changed) module = cached.FindModule<true>(runtime, push_data);
		} else {
			module = cached.FindModule<false>(runtime, push_data);
		}
		if (module != nullptr) {
			PipelineTraceModule("fast-bind", m_lookup_key.hash);
			return bind(*module);
		}
		if (m_prefetching && speculative_reads.unstable) {
			g_speculation_deferred.fetch_add(1, std::memory_order_relaxed);
			return nullptr;
		}
		if (cached.skip_dispatch) return nullptr;
		PipelineTraceModule("fast-miss", m_lookup_key.hash,
		                   static_cast<int>(source_changed));
		static const bool progkey_stats = std::getenv("KYTY_PROGKEY_STATS") != nullptr;
		if (progkey_stats && !cached.modules.empty()) {
			static std::mutex                                         diff_mutex;
			static std::unordered_map<uint64_t, uint32_t>             diff_seen;
			std::scoped_lock                                          lock(diff_mutex);
			auto& count = diff_seen[m_lookup_key.hash];
			if (count < 3) {
				count++;
				PipelineCacheLog(
				    "PROGKEY fast-miss diff: hash=0x{:016x} modules={} source_changed={} {}",
				    m_lookup_key.hash, cached.modules.size(), source_changed,
				    SpecDiff(cached.modules.front().specialization, cached.specialization));
			}
		}
	}

	options.shader_hash     = params.hash;
	options.user_data       = user_data;
	options.back_code       = params.back_code;
	options.dump_ir         = Config::GetShaderLogDirection() != Config::LogDirection::Silent;
	options.emit_debug_info = Config::GraphicsDebugDumpEnabled();

	// The first compile of a plain (call-less) program is long: the translation builds
	// the IR and the SPIR-V emission and driver module creation follow. Run it on the
	// async compiler and suspend the requesting ring, like pipeline creation: a ring that
	// waits inline starves flips and every other queue for the storm's duration. The
	// retry re-executes this draw with the same inputs, so the snapshot below is exact.
	// Debug dumps change the SPIR-V and disable the store, so they keep the inline path.
	// A call source decodes against the live runtime; the job flags it back for inline.
	// EXPERIMENT (KYTY_ASYNC_MODULE, default off): the suspended ring drains without
	// re-executing on some draws, losing the lap's tail (no flip, game diag-fatal ~60 s).
	// Gated off until the retry-drain is fixed; see the run log analysis notes.
	static const bool async_module_enabled = std::getenv("KYTY_ASYNC_MODULE") != nullptr;
	const auto pending_module = m_pending_modules.find(m_lookup_key);
	if (!async_module_enabled && !m_prefetching) {
		// Nothing: falls through to the inline compile.
	} else if (entry == m_program_cache.end() && pending_module != m_pending_modules.end()) {
		if (m_prefetching) {
			// The same compile is already queued (possibly by an earlier prefetch sweep or
			// the execution path): nothing to speculate, and never wait on this thread.
			m_last_module_pending = true;
			return nullptr;
		}
		if (pending_module->second->speculative.load(std::memory_order_acquire)) {
			// A prefetch job's resource snapshot predates this draw. Validate its
			// specialization against this draw's freshly materialized one: when they match,
			// the module code is reusable and binding re-materializes current resources; when
			// they differ (or the job needed the live runtime), discard it. Never bind the
			// prefetch's materialized addresses directly: doing so made the GPU read memory
			// the draw never selected (observed as a device lost).
			auto slot_ptr = pending_module->second;
			auto& slot    = *slot_ptr;
			if (!slot.done.load(std::memory_order_acquire)) {
				if (!StableSpeculationEnabled()) {
					m_pending_modules.erase(pending_module);
					PipelineTraceModule("prefetch-discard-pending", m_lookup_key.hash);
					return GetProgram(params, input_info, push_data);
				}
				// Keep one owner for this ProgramKey. Posting an execution duplicate while the
				// speculative snapshot was still running created both duplicate modules and a
				// stale speculative pipeline storm. Wait for validation, then adopt or replace it.
				m_async_compiler.Boost(slot.job_id.load(std::memory_order_acquire));
				if (SuspendCurrentPm4()) {
					m_last_module_pending = true;
					return nullptr;
				}
				while (!slot.done.load(std::memory_order_acquire)) {
					std::this_thread::sleep_for(std::chrono::milliseconds(2));
				}
			}
			const bool usable = !slot.failed.load(std::memory_order_acquire) &&
			                    !slot.needs_runtime.load(std::memory_order_acquire) &&
			                    !slot.unstable.load(std::memory_order_acquire);
			bool specialization_matches = false;
			if (usable) {
				ShaderRecompiler::IR::ResourceSnapshot       validation_resources;
				ShaderRecompiler::IR::ResourceSpecialization validation_specialization;
				specialization_matches = ShaderRecompiler::IR::MaterializeResources(
				    slot.program.resource_plan, runtime, validation_resources,
				    validation_specialization) &&
				    CanAdoptSpeculativeShader(false, false, false, slot.program.specialization,
				                              validation_specialization);
			}
			m_pending_modules.erase(pending_module);
			if (specialization_matches) {
				auto inserted = m_program_cache.emplace(m_lookup_key, std::move(slot.program));
				EXIT_IF(!inserted.second);
				PipelineTraceModule("prefetch-adopt", m_lookup_key.hash);
				g_speculation_adopted.fetch_add(1, std::memory_order_relaxed);
			} else {
				PipelineTraceModule("prefetch-discard", m_lookup_key.hash);
				g_speculation_discarded.fetch_add(1, std::memory_order_relaxed);
			}
			return GetProgram(params, input_info, push_data);
		}
		// The erase below drops the map's reference: the job's closure released its own
		// copy when it returned, so keep the module alive here or the moved program reads
		// freed memory (an empty module list, and the retry falls back to a GPU-thread
		// compile of every async module).
		auto slot_ptr  = pending_module->second;
		auto& slot     = *slot_ptr;
		if (!slot.done.load(std::memory_order_acquire)) {
			if (SuspendCurrentPm4()) {
				if (slot.state.load(std::memory_order_acquire) == 0 &&
				    m_async_compiler.Boost(slot.job_id.load(std::memory_order_acquire))) {
					static std::atomic<uint32_t> boosts {0};
					if (boosts.fetch_add(1, std::memory_order_relaxed) < 256) {
						AsyncTraceSkip("module-boost", m_lookup_key.hash);
					}
				}
				if (Pm4AsyncBudgetExhausted()) {
					if (CurrentPm4IsAsyncCompute()) {
						// An async compute submission has no flip to finish: keep it
						// suspended and retried, so the graphics queue keeps presenting
						// while the module and pipeline compile.
						AsyncTraceSkip("module-async-suspend", m_lookup_key.hash);
						m_last_module_pending = true;
						return nullptr;
					}
					// Old path: cancel and run the dispatch with no module (a skip). The
					// producer then never runs and later passes read stale data. Wait for
					// this exact job instead; fall through to the retry below.
					CancelCurrentPm4Suspend();
					m_async_compiler.Boost(slot.job_id.load(std::memory_order_acquire));
					AsyncTraceSkip("module-inline-wait", m_lookup_key.hash);
					if (!AwaitDependencyDone(slot.done, m_lookup_key.hash, "module")) {
						PipelineNoteSkip();
						AsyncTraceSkip("module-wait", m_lookup_key.hash);
						m_last_module_pending = true;
						return nullptr;
					}
				}
				PipelineTraceModule("pending-suspend", m_lookup_key.hash);
				if (AsyncWaitTraceEnabled() && AsyncTraceDue()) {
					const auto snapshot = m_async_compiler.GetSnapshot();
					LOGF("\tFLIPT module wait: hash=0x%016llx state=%s async"
					     " posted=%llu started=%llu finished=%llu depth=%llu"
					     " worker=%u running=%s/0x%016llx for=%llums\n",
					     static_cast<unsigned long long>(m_lookup_key.hash),
					     AsyncSlotStateName(slot.state.load(std::memory_order_acquire)),
					     static_cast<unsigned long long>(snapshot.posted),
					     static_cast<unsigned long long>(snapshot.started),
					     static_cast<unsigned long long>(snapshot.finished),
					     static_cast<unsigned long long>(snapshot.depth),
					     snapshot.running_worker,
					     AsyncKindName(static_cast<uint32_t>(snapshot.running_kind)),
					     static_cast<unsigned long long>(snapshot.running_key),
					     static_cast<unsigned long long>(snapshot.running_ms));
				}
				m_last_module_pending = true;
				return nullptr; // Retry this draw once the job completes.
			}
			// No ring to suspend (start-up paths): wait for the running job instead.
			while (!slot.done.load(std::memory_order_acquire)) {
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
		}
		const bool failed         = slot.failed.load(std::memory_order_acquire);
		const bool needs_runtime  = slot.needs_runtime.load(std::memory_order_acquire);
		PipelineTraceModule("retry", m_lookup_key.hash,
		                   static_cast<int>(failed) | (static_cast<int>(needs_runtime) << 1));
		m_pending_modules.erase(pending_module);
		if (failed) {
			PipelineNoteSkip();
		m_program_cache.emplace(m_lookup_key, Program {.skip_dispatch = true});
			return nullptr;
		}
		if (!needs_runtime) {
			// The job materialized the resources with this draw's runtime snapshot and
			// compiled its module. Insert the program: the cache paths above then serve
			// it, and a draw whose specialization differs compiles its variant inline.
			// The retry matches the job's module without re-materializing: a guest read
			// on the GPU thread can fault into the readback path and deadlock the ring.
			auto inserted = m_program_cache.emplace(m_lookup_key, std::move(slot.program));
			EXIT_IF(!inserted.second);
			entry = inserted.first;
			auto& cached = entry->second;
			if (auto* module = cached.FindMaterializedModule(push_data)) {
				PipelineTraceModule("retry-bind", m_lookup_key.hash);
				return bind(*module);
			}
			if (PipelineTraceEnabled()) {
				LOGF("\tFLIPT module retry-miss: hash=0x%016llx modules=%zu spec_eq=%d"
				     " window=(%u..%u)\n",
				     static_cast<unsigned long long>(m_lookup_key.hash),
				     cached.modules.size(),
				     cached.modules.empty()
				         ? -1
				         : static_cast<int>(cached.modules.back().specialization ==
				                            cached.specialization),
				     push_data.begin, push_data.end);
				for (size_t i = 0; i < cached.modules.size() && i < 4; i++) {
					const auto& candidate = cached.modules[i];
					LOGF("\tFLIPT module retry-candidate: hash=0x%016llx idx=%zu"
					     " start=%u live_start=%u dwords=%u stage=%d\n",
					     static_cast<unsigned long long>(m_lookup_key.hash), i,
					     candidate.info.bindings.push_data_start_dword,
					     push_data.StartFor(candidate.info.bindings.ShaderDataDwords(),
					                        candidate.info.stage),
					     candidate.info.bindings.ShaderDataDwords(),
					     static_cast<int>(candidate.info.stage));
				}
			}
			PipelineTraceModule("retry-miss", m_lookup_key.hash);
			// else: fall through to the inline compile below.
		}
		// else: fall through to the inline compile below.
	} else if (entry == m_program_cache.end() && !options.emit_debug_info) {
		// Prefetch never suspends a ring (there is none): it only seeds the cache and,
		// when it wins the race, spares the executing ring the compile. The inputs are a
		// snapshot of the same draw's runtime, so the compiled module is byte-identical.
		const bool prefetch = m_prefetching;
		if (prefetch || SuspendCurrentPm4()) {
			// Snapshot the compile inputs: the retry re-executes this draw unchanged. The
			// runtime's guest reads run at the same logical time they would inline, just on
			// the worker: the ring has suspended on this draw, not moved past it.
			const auto key = m_lookup_key;
			auto code      = std::vector<uint32_t>(params.code.begin(), params.code.end());
			auto back_code = std::vector<uint32_t>(params.back_code.begin(),
			                                       params.back_code.end());
			auto data      = std::vector<uint32_t>(user_data.begin(), user_data.end());
			auto job_runtime = runtime;
			job_runtime.user_data = data;
			// Snapshot the input info: options points at the caller's stack, which the
			// worker cannot touch. The copy outlives the job inside its closure.
			auto job_input = input_info;
			auto job_options = options;
			job_options.user_data = data;
			job_options.back_code = back_code;
			if constexpr (std::is_same_v<InputInfo, ShaderVertexInputInfo>) {
				job_options.input_info.vertex = &job_input;
			} else if constexpr (std::is_same_v<InputInfo, ShaderPixelInputInfo>) {
				job_options.input_info.pixel = &job_input;
			} else {
				job_options.input_info.compute = &job_input;
			}
			auto slot = std::make_shared<PendingModule>();
			slot->speculative.store(prefetch, std::memory_order_relaxed);
			if (ShaderAttributionEnabled()) {
				slot->attribution = std::make_shared<ShaderAttribution>();
				slot->attribution->program_key = key.hash;
				slot->attribution->stage = key.stage;
				slot->attribution->speculative = prefetch;
				if constexpr (std::is_same_v<InputInfo, ShaderComputeInputInfo>) {
					slot->attribution->wave64_single = job_input.wave64_single_lane;
				}
				RegisterAttribution(slot->done, slot->attribution);
			}
			slot->wants_compute_pipeline.store(
			    key.stage == ShaderType::Compute && (!prefetch || !StableSpeculationEnabled()),
			    std::memory_order_relaxed);
			m_pending_modules.emplace(key, slot);
			if (prefetch) g_speculation_posted.fetch_add(1, std::memory_order_relaxed);
			PipelineTraceModule("post", key.hash);
			if (AsyncWaitTraceEnabled()) {
				static std::atomic<uint32_t> posted {0};
				if (posted.fetch_add(1, std::memory_order_relaxed) < 4096) {
					const auto snapshot = m_async_compiler.GetSnapshot();
					LOGF("\tFLIPT module post: hash=0x%016llx prefetch=%d depth=%llu"
					     " worker=%u running=%s/0x%016llx for=%llums\n",
					     static_cast<unsigned long long>(key.hash), prefetch ? 1 : 0,
					     static_cast<unsigned long long>(snapshot.depth),
					     snapshot.running_worker,
					     AsyncKindName(static_cast<uint32_t>(snapshot.running_kind)),
					     static_cast<unsigned long long>(snapshot.running_key),
					     static_cast<unsigned long long>(snapshot.running_ms));
				}
			}
			Common::UniqueFunction<void> job = [this, slot, key, code = std::move(code),
			                       back_code = std::move(back_code), data = std::move(data),
			                       job_runtime, job_input, options = job_options,
			                       push_data = push_data]() mutable {
				PipelineTraceModule("run", key.hash);
				if (slot->speculative.load(std::memory_order_relaxed)) {
					g_speculation_started.fetch_add(1, std::memory_order_relaxed);
				}
				slot->state.store(1, std::memory_order_release);
				options.user_data = data;
				options.back_code = back_code;
				job_runtime.user_data = data;
				ShaderReadProvenance job_provenance;
				job_runtime.userdata = slot->speculative.load(std::memory_order_relaxed)
				                           ? &job_provenance : nullptr;
				if constexpr (std::is_same_v<InputInfo, ShaderVertexInputInfo>) {
					options.input_info.vertex = &job_input;
				} else if constexpr (std::is_same_v<InputInfo, ShaderPixelInputInfo>) {
					options.input_info.pixel = &job_input;
				} else {
					options.input_info.compute = &job_input;
				}
				const auto profile = SpirvProfile(m_graphics);
				options.profile    = &profile;
				try {
					auto source = ShaderRecompiler::PrepareShaderSource(code, options);
					if (source.unsupported_call_pc != UINT32_MAX) {
						PipelineCacheLog(
						    "!!! TEMPORARY COMPUTE DISPATCH SKIP !!! shader=0x{:016x} "
						    "pc=0x{:08x} reason=unsupported GPU-selected callable target; "
						    "rendering is incomplete",
						    key.hash, source.unsupported_call_pc);
						slot->failed.store(true, std::memory_order_release);
					} else if (!source.calls.empty()) {
						if (slot->attribution) slot->attribution->callable = true;
						// The calls' targets need the live runtime: retry inline.
						slot->needs_runtime.store(true, std::memory_order_release);
					} else {
						const auto translate_begin = SteadyNowNs();
						auto translated = ShaderRecompiler::TranslateProgram(source.decoded, options);
						if (slot->attribution) slot->attribution->translate_ns.store(
						    SteadyNowNs() - translate_begin, std::memory_order_relaxed);
						slot->program.resource_plan =
						    ShaderRecompiler::IR::ExtractResourcePlan(translated.program);
						if (slot->attribution) {
							const auto bytes = ShaderRecompiler::IR::SaveResourcePlan(slot->program.resource_plan);
							slot->attribution->resource_plan = XXH3_64bits(bytes.data(), bytes.size());
						}
						if (!ShaderRecompiler::IR::MaterializeResources(
						        slot->program.resource_plan, job_runtime, slot->program.resources,
						        slot->program.specialization)) {
							PipelineCacheLog(
							    "!!! SHADER DISPATCH SKIP (resource materialization failed) "
							    "shader=0x{:016x}; rendering is incomplete",
							    key.hash);
							slot->failed.store(true, std::memory_order_release);
						} else if (job_provenance.unstable) {
							slot->unstable.store(true, std::memory_order_release);
							g_speculation_deferred.fetch_add(1, std::memory_order_relaxed);
						} else {
							auto& module = CompileModule(slot->program, key, options,
							                              std::move(translated), push_data);
							if (slot->wants_compute_pipeline.load(std::memory_order_relaxed)) {
								// Chain the driver pipeline now: the ring retries this dispatch for the
								// module and would otherwise wait for the pipeline serially after that.
								SpeculateComputePipeline(module, false);
							}
						}
					}
			} catch (const std::exception& e) {
				PipelineCacheLog(
				    "!!! SHADER DISPATCH SKIP (resource tracking failed) shader=0x{:016x}: {}",
				    key.hash, e.what());
				slot->failed.store(true, std::memory_order_release);
			}
			PipelineTraceModule("done", key.hash,
			                   static_cast<int>(slot->failed.load(std::memory_order_acquire)) |
				                   (static_cast<int>(
				                        slot->needs_runtime.load(std::memory_order_acquire))
				                    << 1));
			if (PipelineTraceEnabled()) {
				LOGF("\tFLIPT module done-size: hash=0x%016llx modules=%zu\n",
				     static_cast<unsigned long long>(key.hash), slot->program.modules.size());
			}
			if (slot->speculative.load(std::memory_order_relaxed)) {
				g_speculation_completed.fetch_add(1, std::memory_order_relaxed);
			}
			slot->state.store(2, std::memory_order_release);
			slot->done.store(true, std::memory_order_release);
		};
			const auto tag = AsyncCompiler::JobTag {.kind = AsyncCompiler::JobKind::Module,
			                                             .key = key.hash,
			                                             .attribution = slot->attribution};
			slot->job_id.store(prefetch ? m_async_compiler.PostPrefetch(std::move(job), tag)
			                            : m_async_compiler.Post(std::move(job), tag),
			                   std::memory_order_release);
			m_last_module_pending = true;
			if (!prefetch && Pm4AsyncBudgetExhausted()) {
				if (CurrentPm4IsAsyncCompute()) {
					AsyncTraceSkip("module-post-async-suspend", key.hash);
					m_async_compiler.Boost(slot->job_id.load(std::memory_order_acquire));
					return nullptr;
				}
				// Same rule as module-wait: wait for the job this packet posted and retry
				// the walk with its result, rather than executing without its module.
				CancelCurrentPm4Suspend();
				m_async_compiler.Boost(slot->job_id.load(std::memory_order_acquire));
				AsyncTraceSkip("module-post-inline-wait", key.hash);
				if (!AwaitDependencyDone(slot->done, key.hash, "module")) {
					PipelineNoteSkip();
					AsyncTraceSkip("module-post", key.hash);
					return nullptr;
				}
				return GetProgram(params, input_info, push_data);
			}
			return nullptr;
		}
		// No ring to suspend (start-up paths): compile inline below.
	}
	ShaderRecompiler::ShaderSource source;
	if (entry == m_program_cache.end()) {
		DumpShader(params.code, fmt::format("original/{}_{:016x}.bin",
		                                    ShaderRecompiler::StageName(options.stage), params.hash));
		source = ShaderRecompiler::PrepareShaderSource(params.code, options);
		if (source.unsupported_call_pc != UINT32_MAX) {
			PipelineCacheLog("!!! TEMPORARY COMPUTE DISPATCH SKIP !!! shader=0x{:016x} pc=0x{:08x} "
			                 "reason=unsupported GPU-selected callable target; rendering is incomplete",
			                 params.hash, source.unsupported_call_pc);
			PipelineNoteSkip();
		m_program_cache.emplace(m_lookup_key, Program {.skip_dispatch = true});
			return nullptr;
		}
	}
	auto* current = entry == m_program_cache.end() ? &source : entry->second.call_source.get();
	ShaderRecompiler::TranslateResult translated;
	bool tracking_failed = false;
	try {
		if (current != nullptr) {
			if (!current->calls.empty()) {
				if (entry == m_program_cache.end()) ShaderRecompiler::RefreshShaderSource(*current, runtime);
				translated = ShaderRecompiler::TranslateProgram(current->linked->decoded, options);
				translated.program.source_reads = current->reads;
			} else {
				translated = ShaderRecompiler::TranslateProgram(current->decoded, options);
			}
		} else {
			translated = ShaderRecompiler::TranslateProgram(params.code, options);
		}
	} catch (const std::exception& e) {
		PipelineCacheLog("!!! SHADER DISPATCH SKIP (resource tracking failed) shader=0x{:016x}: {}",
		    params.hash, e.what());
		tracking_failed = true;
	}
	if (tracking_failed) {
		if (entry == m_program_cache.end()) {
			PipelineNoteSkip();
		m_program_cache.emplace(m_lookup_key, Program {.skip_dispatch = true});
		} else {
			entry->second.skip_dispatch = true;
		}
		PipelineNoteSkip();
		return nullptr;
	}
	if (entry == m_program_cache.end()) {
		auto retained = !source.calls.empty()
		                    ? std::make_unique<ShaderRecompiler::ShaderSource>(std::move(source))
		                    : nullptr;
		entry = m_program_cache.emplace(m_lookup_key, Program {
		    .call_source   = std::move(retained),
		    .resource_plan = ShaderRecompiler::IR::ExtractResourcePlan(translated.program),
		}).first;
		auto& program = entry->second;
		if (!ShaderRecompiler::IR::MaterializeResources(program.resource_plan, runtime,
		                                                program.resources,
		                                                program.specialization)) {
			PipelineCacheLog("!!! SHADER DISPATCH SKIP (resource materialization failed) "
			                 "shader=0x{:016x}; rendering is incomplete",
			    params.hash);
			program.skip_dispatch = true;
			return nullptr;
		}
	} else if (source_changed) {
		entry->second.resource_plan = ShaderRecompiler::IR::ExtractResourcePlan(translated.program);
		if (const auto* module = entry->second.FindModule<true>(runtime, push_data)) {
			return bind(*module);
		}
		if (entry->second.skip_dispatch) {
			PipelineNoteSkip();
			return nullptr;
		}
		static const bool progkey_stats = std::getenv("KYTY_PROGKEY_STATS") != nullptr;
		if (progkey_stats) {
			auto& prog = entry->second;
			const auto fc = prog.FunctionCode();
			const auto fc_hash = XXH3_64bits(fc.data(), fc.size_bytes());
			uint32_t matches = 0;
			uint32_t window_mismatch = 0;
			for (const auto& m: prog.modules) {
				if (m.info.bindings.push_data_start_dword !=
				    push_data.StartFor(m.info.bindings.ShaderDataDwords(), m.info.stage)) {
					window_mismatch++;
					continue;
				}
				if (std::ranges::equal(m.function_code, fc) &&
				    m.specialization == prog.specialization) {
					matches++;
				}
			}
			static std::mutex                             miss_mutex;
			static std::unordered_map<uint64_t, uint32_t> miss_seen;
			std::scoped_lock                              lock(miss_mutex);
			auto& count = miss_seen[m_lookup_key.hash];
			if (count < 4) {
				count++;
				std::string module_hashes;
				for (size_t mi = 0; mi < prog.modules.size() && mi < 4; mi++) {
					const auto& mfc = prog.modules[mi].function_code;
					module_hashes += fmt::format(" [{}:h=0x{:016x} n={} spec_eq={}]", mi,
					    XXH3_64bits(mfc.data(), mfc.size() * sizeof(uint32_t)), mfc.size(),
					    prog.modules[mi].specialization == prog.specialization);
				}
				std::string addresses;
				if (prog.call_source) {
					for (size_t ci = 0; ci < prog.call_source->calls.size(); ci++) {
						addresses += fmt::format(" {:#x}", prog.call_source->calls[ci].address);
					}
				}
				PipelineCacheLog(
				    "PROGKEY call-miss: hash=0x{:016x} modules={} fc_hash=0x{:016x} fc_n={} "
				    "matching={} window_mismatch={} spec_equal={} addr={}{}",
				    m_lookup_key.hash, prog.modules.size(), fc_hash, fc.size(), matches,
				    window_mismatch,
				    !prog.modules.empty() && prog.modules.front().specialization == prog.specialization,
				    addresses, module_hashes);
			}
		}
	}
	return bind(CompileModule(entry->second, entry->first, options, std::move(translated),
	                          push_data));
}

PipelineCache::PipelineCache(GraphicContext&                         graphics,
                             ShaderRecompiler::IR::ImageHeapSource* image_heap,
                             const std::filesystem::path&           shader_store)
    : m_graphics(graphics), m_image_heap(image_heap),
      m_next_driver_cache_save(std::chrono::steady_clock::now() + DriverCacheSaveInterval) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
	InitializeDriverCache();
	WarmUp(shader_store);
}

PipelineCache::~PipelineCache() {
	// Finish the posted pipeline jobs before saving: their records belong in the store.
	m_async_compiler.Finish();
	Save();
	auto destroy = [this](const auto& pipelines) {
		for (const auto& pipeline: pipelines | std::views::values) {
			m_graphics.device.destroyPipeline(pipeline.pipeline, nullptr);
			m_graphics.device.destroyPipelineLayout(pipeline.pipeline_layout, nullptr);
			m_graphics.device.destroyDescriptorSetLayout(pipeline.descriptor_set_layout, nullptr);
		}
	};
	destroy(m_graphics_pipelines);
	destroy(m_compute_pipelines);
	for (const auto& program: m_program_cache | std::views::values) {
		for (const auto& module: program.modules) {
			m_graphics.device.destroyShaderModule(module.module, nullptr);
		}
	}
	m_graphics.device.destroyPipelineCache(m_driver_cache, nullptr);
}

void PipelineCache::InitializeDriverCache() {
	const auto title_id = PipelineCacheTitleId();
	if (title_id.empty()) {
		return;
	}
	if (KYTY_BUILD != KYTY_BUILD_RELEASE) {
		PipelineCacheLog("Vulkan pipeline cache: disabled (non-Release build)");
		return;
	}
	m_driver_cache_path     = std::filesystem::path("_PipelineCache") / (title_id + ".bin");
	const auto path         = Common::PathToString(m_driver_cache_path);
	const bool cache_exists = Common::File::IsFileExisting(m_driver_cache_path);
	if (cache_exists) {
		PipelineCacheLog("Vulkan pipeline cache: loading {}", path);
	} else {
		PipelineCacheLog("Vulkan pipeline cache: initializing {}", path);
	}
	std::vector<uint8_t> initial_data;
	if (cache_exists) {
		Common::File file(m_driver_cache_path, Common::File::Mode::Read);
		const auto   file_size = file.IsInvalid() ? 0 : file.Size();
		const auto   signature = DriverCacheSignature(m_graphics.GetPhysicalDeviceProperties());
		if (file_size >= signature.size() + sizeof(uint64_t) &&
		    file_size <= std::numeric_limits<uint32_t>::max()) {
			std::string cached_signature(signature.size(), '\0');
			uint64_t    payload_hash = 0;
			initial_data.resize(file_size - signature.size() - sizeof(payload_hash));
			uint32_t signature_read = 0;
			uint32_t hash_read      = 0;
			uint32_t payload_read   = 0;
			file.Read(cached_signature.data(), static_cast<uint32_t>(cached_signature.size()),
			          &signature_read);
			file.Read(&payload_hash, sizeof(payload_hash), &hash_read);
			file.Read(initial_data.data(), static_cast<uint32_t>(initial_data.size()),
			          &payload_read);
			file.Close();
			if (signature_read != cached_signature.size() || hash_read != sizeof(payload_hash) ||
			    payload_read != initial_data.size() || cached_signature != signature ||
			    XXH3_64bits(initial_data.data(), initial_data.size()) != payload_hash) {
				initial_data.clear();
				PipelineCacheLog(
				    "Vulkan pipeline cache: invalidating {} (driver or data mismatch)",
				    path);
			}
		} else {
			file.Close();
			PipelineCacheLog("Vulkan pipeline cache: invalidating {} (invalid file size)", path);
		}
	}

	vk::PipelineCacheCreateInfo create {};
	create.initialDataSize = initial_data.size();
	create.pInitialData    = initial_data.empty() ? nullptr : initial_data.data();
	auto result = m_graphics.device.createPipelineCache(&create, nullptr, &m_driver_cache);
	if (result != vk::Result::eSuccess && !initial_data.empty()) {
		PipelineCacheLog("Vulkan pipeline cache: driver rejected {} ({}); starting empty", path,
		                 vk::to_string(result));
		initial_data.clear();
		create.initialDataSize = 0;
		create.pInitialData    = nullptr;
		result = m_graphics.device.createPipelineCache(&create, nullptr, &m_driver_cache);
	}
	if (result != vk::Result::eSuccess) {
		PipelineCacheLog("Vulkan pipeline cache: disabled ({})", vk::to_string(result));
		m_driver_cache = nullptr;
		return;
	}
	if (!initial_data.empty()) {
		m_driver_cache_loaded = true;
		PipelineCacheLog("Vulkan pipeline cache: loaded {:.2f} MB from {}",
		                 static_cast<double>(initial_data.size()) / 1'000'000.0, path);
	} else {
		PipelineCacheLog("Vulkan pipeline cache: initialized empty");
	}
}

void PipelineCache::CheckpointDriverCache() {
	if (m_driver_cache == nullptr || !DriverCacheSaveEnabled()) {
		return;
	}
	// Compile jobs now run on several workers; creation itself is serialized by
	// DriverCacheMutex, so guard the dirty/next-save bookkeeping with the same lock.
	const std::scoped_lock lock(DriverCacheMutex());
	m_driver_cache_dirty = true;
	if (const auto now = std::chrono::steady_clock::now(); now >= m_next_driver_cache_save) {
		m_driver_cache_dirty     = false;
		m_next_driver_cache_save = now + DriverCacheSaveInterval;
		// Vulkan requires host access to the cache to be externally synchronized: a
		// vkGetPipelineCacheData here serializes against a pipeline creation on the async
		// compiler, and a 250 MB cache serialization can hold the driver for many seconds.
		// CreatePipelineInternal takes DriverCacheMutex, so the two cannot overlap.
		m_store.Post([this] { WriteDriverCache(); });
	}
}

void PipelineCache::Save() {
	m_store.Finish();
	// The async compiler is finished by the caller (see ~PipelineCache): every pipeline a
	// worker created lives in its private cache until here, then becomes part of the .bin.
	MergeWorkerPipelineCaches();
	DumpCacheStats();
	if (m_driver_cache_dirty) {
		m_driver_cache_dirty = false;
		WriteDriverCache();
	}
}

void PipelineCache::DumpCacheStats() {
	static const bool enabled = std::getenv("KYTY_PROGKEY_STATS") != nullptr;
	if (!enabled) {
		return;
	}
	static std::atomic<uint32_t> printed {0};
	if (printed.fetch_add(1, std::memory_order_relaxed) >= 4) {
		return;
	}
	struct Entry {
		const ProgramKey* key;
		const Program*    program;
		size_t            distinct_specializations;
	};
	std::vector<Entry> entries;
	size_t             total_modules = 0;
	for (const auto& [key, program]: m_program_cache) {
		std::vector<ShaderRecompiler::IR::ResourceSpecialization> distinct;
		for (const auto& module: program.modules) {
			if (std::ranges::find(distinct, module.specialization) == distinct.end()) {
				distinct.push_back(module.specialization);
			}
		}
		total_modules += program.modules.size();
		entries.push_back({&key, &program, distinct.size()});
	}
	std::ranges::sort(entries, [](const Entry& a, const Entry& b) {
		return a.program->modules.size() > b.program->modules.size();
	});
	PipelineCacheLog("PROGKEY stats: programs={} modules={} (top by module count)",
	                 m_program_cache.size(), total_modules);
	const auto speculation = GetShaderSpeculationStats();
	PipelineCacheLog("SHADER_SPEC posted={} started={} completed={} discarded={} deferred={} adopted={}",
	                 speculation.posted, speculation.started, speculation.completed,
	                 speculation.discarded, speculation.deferred, speculation.adopted);
	for (size_t i = 0; i < entries.size() && i < 20; i++) {
		const auto& entry = entries[i];
		const auto& spec  = entry.program->specialization;
		PipelineCacheLog(
		    "PROGKEY top: hash=0x{:016x} stage={} modules={} distinct_spec={} "
		    "last_spec(b={} i={} s={}) skip={}",
		    entry.key->hash, static_cast<int>(entry.key->stage), entry.program->modules.size(),
		    entry.distinct_specializations, spec.buffers.size(), spec.images.size(),
		    spec.samplers.size(), entry.program->skip_dispatch);
	}
}

void PipelineCache::WriteDriverCache() const {
	if (m_driver_cache == nullptr) {
		return;
	}
	const auto           write_start = std::chrono::steady_clock::now();
	size_t               size = 0;
	vk::Result           result;
	std::vector<uint8_t> payload;
	{
		const auto mutex_start = std::chrono::steady_clock::now();
		std::scoped_lock lock(DriverCacheMutex());
		PipelineTraceMutex("write enter",
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - mutex_start).count());
		for (uint32_t attempt = 0; attempt < 3; attempt++) {
			size   = 0;
			result = m_graphics.device.getPipelineCacheData(m_driver_cache, &size, nullptr);
			if (result != vk::Result::eSuccess || size == 0 ||
			    size > std::numeric_limits<uint32_t>::max()) {
				break;
			}
			payload.resize(size);
			result = m_graphics.device.getPipelineCacheData(m_driver_cache, &size, payload.data());
			if (result != vk::Result::eIncomplete) {
				break;
			}
		}
		PipelineTraceMutex("write exit",
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - mutex_start).count());
	}
	const auto serialize_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
	                              std::chrono::steady_clock::now() - write_start)
	                              .count();
	if (result != vk::Result::eSuccess || size == 0 ||
	    size > std::numeric_limits<uint32_t>::max()) {
		PipelineCacheLog("Vulkan pipeline cache: save failed ({}, {:.2f} MB)",
		                 vk::to_string(result), static_cast<double>(size) / 1'000'000.0);
		return;
	}
	payload.resize(size);
	auto       prefix       = DriverCacheSignature(m_graphics.GetPhysicalDeviceProperties());
	const auto payload_hash = XXH3_64bits(payload.data(), payload.size());
	prefix.append(reinterpret_cast<const char*>(&payload_hash), sizeof(payload_hash));
	if (!Common::File::CreateDirectories(m_driver_cache_path.parent_path())) {
		PipelineCacheLog("Vulkan pipeline cache: failed to create cache directory");
		return;
	}
	auto temp_path = m_driver_cache_path;
	temp_path += ".tmp";
	Common::File file;
	uint32_t     prefix_written  = 0;
	uint32_t     payload_written = 0;
	if (file.Create(temp_path)) {
		file.Write(prefix.data(), static_cast<uint32_t>(prefix.size()), &prefix_written);
		file.Write(payload.data(), static_cast<uint32_t>(payload.size()), &payload_written);
	}
	const bool flushed = !file.IsInvalid() && file.Flush();
	file.Close();
	const bool written = prefix_written == prefix.size() && payload_written == payload.size() && flushed;
	std::error_code error;
	if (written) {
		#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		const auto source = temp_path.wstring();
		const auto destination = m_driver_cache_path.wstring();
		const bool exists = std::filesystem::exists(m_driver_cache_path, error);
		error.clear();
		const BOOL replaced = exists
		    ? ReplaceFileW(destination.c_str(), source.c_str(), nullptr,
		                   REPLACEFILE_WRITE_THROUGH, nullptr, nullptr)
		    : MoveFileExW(source.c_str(), destination.c_str(),
		                  MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
		if (replaced == FALSE) error = std::error_code(GetLastError(), std::system_category());
		#else
		std::filesystem::rename(temp_path, m_driver_cache_path, error);
		#endif
	}
	if (!written || error) {
		PipelineCacheLog("Vulkan pipeline cache: failed to write {}",
		                 Common::PathToString(m_driver_cache_path));
		return;
	}
	PipelineCacheLog("Vulkan pipeline cache: saved {:.2f} MB to {}",
	                 static_cast<double>(payload.size()) / 1'000'000.0,
	                 Common::PathToString(m_driver_cache_path));
	if (AsyncWaitTraceEnabled()) {
		LOGF("\tFLIPT driver-cache write: bytes=%zu serialize_ms=%lld\n", payload.size(),
		     static_cast<long long>(serialize_ms));
	}
}

void PipelineCache::GetGraphicsPrograms(const CommandBuffer& command, DrawRenderState& state) {
	BuildGraphicsPrograms(command.GetRegisters(), command.GetUserConfig(), command.GetShaders(),
	                      state);
}

// The recording and prefetch paths share this derivation: the shadow command processor replays
// the same state packets, so its register state produces the same params, keys and
// specializations as the executing draw.
void PipelineCache::BuildGraphicsPrograms(const HW::Context& context,
                                          const HW::UserConfig& user_config,
                                          const HW::Shader& shaders, DrawRenderState& state) {
	const auto& sh                = context.GetShaderRegisters();
	const auto& vertex_regs       = shaders.GetVs();
	const auto& pixel_regs        = shaders.GetPs();
	auto&       vertex_info       = state.vertex_info;
	auto&       pixel_info        = state.ps_input_info;
	const bool  object_primitive_id = context.HasObjectPrimitiveIdOutput();
	const auto  write_mask          = context.GetRenderTargetMask() & sh.m_cbShaderMask;
	uint32_t    color_output_mask   = object_primitive_id ? 1u << 7u : 0;
	for (uint32_t index = 0; index < RENDER_COLOR_ATTACHMENTS_MAX; index++) {
		const auto slot = ShaderPixelExportTarget(sh.m_cbShaderMask, index);
		if (slot >= RENDER_COLOR_ATTACHMENTS_MAX) {
			break;
		}
		if (sh.target_output_mode[index] != 0 && render_target_mask_slot(write_mask, slot) != 0) {
			color_output_mask |= 1u << slot;
		}
	}
	const auto& db = sh.db_shader_control;
	// Without color outputs, a pixel shader still runs for its depth or coverage side effects.
	const bool pixel_active =
	    pixel_regs.ps_regs.data_addr != 0 &&
	    (color_output_mask != 0 || db.shader_kill_enable || db.shader_z_export_enable ||
	     db.shader_mask_export_enable || db.shader_dual_export_enable ||
	     db.shader_execute_on_noop || sh.AlphaToMask());
	state.ps_active = pixel_active;
	const bool tess_active = user_config.GetPrimType() == Prospero::PrimitiveType::kPatch;
	std::array<ShaderParams, 3> vertex_params;
	if (tess_active) {
		// Guest geometry shaders run as host mesh shaders, which cannot follow tessellation.
		if ((context.GetShaderStages() & 0x20u) != 0) {
			static std::atomic_bool warned = false;
			if (!warned.exchange(true, std::memory_order_relaxed)) {
				Log::WriteToConsoleAndLog(
				    "Warning: dropping tessellation draws with a geometry shader.\n");
			}
			return;
		}
		vertex_params = PrepareTessellationPrograms(vertex_regs, context, vertex_info);
		// Reflection decodes both programs; the key also covers the VGT fields in tess.
		const uint64_t layout_key[] = {vertex_params[0].hash, vertex_params[1].hash,
		                               uint64_t {sh.m_vgtLsHsConfig & 0xfff00u} << 32u |
		                                   sh.m_vgtTfParam};
		const auto [layout, inserted] = m_tess_layouts.try_emplace(
		    XXH3_64bits(layout_key, sizeof(layout_key)), vertex_info[0].tess);
		if (inserted) {
			ShaderRecompiler::AnalyzeTessellationPrograms(vertex_params[0].code,
			                                              vertex_params[1].code, layout->second);
			StoreLayout(layout->first, layout->second);
		}
		for (auto& stage: vertex_info) {
			stage.tess = layout->second;
		}
	} else {
		vertex_params[0] = PrepareProgram(vertex_regs, context, user_config, vertex_info[0]);
	}
	const bool mesh_active = vertex_info[0].logical_stage == ShaderType::Mesh;
	if (!tess_active && !mesh_active) {
		vertex_info[0].indirect_offsets = state.indirect_offsets;
		vertex_info[0].indirect_draw    = state.indirect_draw;
	}
	if (object_primitive_id) {
		// PA_CL_OBJPRIM_ID_CNTL = 2: VGT_OBJECT_ID plus the pipelined 32-bit primitive ID.
		EXIT_NOT_IMPLEMENTED(sh.m_paClObjprimIdCntl != 2u || !pixel_active ||
		                     (sh.m_vgtDrawPayloadCntl & 8u) == 0 ||
		                     (!mesh_active && user_config.GetPrimType() != Prospero::PrimitiveType::kTriList));
		const auto& target = context.GetRenderTarget(7);
		EXIT_NOT_IMPLEMENTED(Prospero::ResolveRenderTargetFormat(target.info.format,
		                                                       target.info.channel_type)
		                         .buffer_format != Prospero::BufferFormat::k32UInt);
	}
	if (mesh_active) {
		EXIT_NOT_IMPLEMENTED(!m_graphics.mesh_shader_enabled);
		auto& mesh              = vertex_info[0].mesh;
		mesh.output_primitive_id = object_primitive_id;
		mesh.host_subgroup_size = m_graphics.subgroup_size;
		const auto& limits      = m_graphics.mesh_shader_properties;
		const auto  logical_threads =
		    mesh.threads_num[0] * mesh.threads_num[1] * mesh.threads_num[2];
		const auto host_threads = ((logical_threads + mesh.wave_size - 1u) / mesh.wave_size) *
		                          std::min(mesh.host_subgroup_size, mesh.wave_size);
		if (host_threads > limits.maxMeshWorkGroupInvocations ||
		    host_threads > limits.maxMeshWorkGroupSize[0] ||
		    mesh.max_vertices > limits.maxMeshOutputVertices ||
		    mesh.max_primitives > limits.maxMeshOutputPrimitives ||
		    mesh.lds_size_dwords * sizeof(uint32_t) > limits.maxMeshSharedMemorySize) {
			static std::atomic_bool warned = false;
			if (!warned.exchange(true, std::memory_order_relaxed)) {
				Log::WriteToConsoleAndLog(fmt::format(
				    "Warning: dropping mesh draws the host does not support (shader 0x{:016x}).\n",
				    vertex_params[0].hash));
			}
			return;
		}
		// A task shader launches each record's groups and passes its draw parameters in a
		// payload beside the LDS, the allocation pair and the Layer array; without room for
		// it, the CPU reads the records.
		if (state.indirect_draw &&
		    (mesh.lds_size_dwords + 2u + mesh.max_vertices +
		     ShaderRecompiler::IR::PushData::MeshTaskPayloadDwordCount) * sizeof(uint32_t) <=
		        limits.maxMeshPayloadAndSharedMemorySize) {
			vertex_info[0].indirect_offsets = state.indirect_offsets;
			vertex_info[0].indirect_draw    = true;
		}
	}
	ShaderParams pixel_params;
	if (pixel_active) {
		std::array<Prospero::ColorComponentMapping, RENDER_COLOR_ATTACHMENTS_MAX>
		    target_export_mapping {};
		for (uint32_t slot = 0; slot < RENDER_COLOR_ATTACHMENTS_MAX; slot++) {
			const auto& rt = context.GetRenderTarget(slot);
			if ((color_output_mask & (1u << slot)) != 0 && rt.base.addr != 0) {
				target_export_mapping[slot] =
				    TextureGetRenderTargetFormat(m_graphics, rt.info.format, rt.info.channel_type,
				                                 rt.info.channel_order)
				        .export_mapping;
			}
		}
		pixel_params      = PrepareProgram(pixel_regs, sh, target_export_mapping, pixel_info);
		pixel_info.object_primitive_id = object_primitive_id;
		for (uint32_t export_index = 0; export_index < 8u; export_index++) {
			const auto slot = ShaderPixelExportTarget(pixel_info.target_shader_mask, export_index);
			if (slot >= 8u || pixel_info.target_output_mode[export_index] == 0u) continue;
			const auto& rt = context.GetRenderTarget(slot);
			const auto target_mask = render_target_mask_slot(context.GetRenderTargetMask(), slot);
			if (rt.base.addr == 0 || target_mask == 0u) continue;
			if (rt.info.channel_type == Prospero::ChannelType::kUInt) {
				pixel_info.target_uint_mask |= 1u << export_index;
			} else if (rt.info.channel_type == Prospero::ChannelType::kSInt) {
				pixel_info.target_sint_mask |= 1u << export_index;
			}
			const auto format = Prospero::ResolveRenderTargetFormat(rt.info.format, rt.info.channel_type);
			if (format.buffer_format != Prospero::BufferFormat::k11_11_10UNorm) continue;
			const auto mapping = pixel_info.target_export_mapping[export_index];
			const auto shader_mask = render_target_mask_slot(pixel_info.target_shader_mask, slot);
			const bool blend = context.GetBlendControl(slot).enable && !rt.info.blend_bypass;
			if (blend || (mapping.ApplyMask(target_mask) & 7u) != 7u ||
			    (mapping.ApplyMask(shader_mask) & 7u) != 7u ||
			    pixel_info.target_output_mode[export_index] != 9u) {
				EXIT("unsupported packed UNorm render-target export: slot=%u export=%u mode=%u "
				     "target_mask=0x%x shader_mask=0x%x mapping=0x%02x blend=%u\n",
				     slot, export_index, pixel_info.target_output_mode[export_index], target_mask,
				     shader_mask, mapping.packed, static_cast<uint32_t>(blend));
			}
			pixel_info.target_packed_unorm_mask |= 1u << export_index;
			pixel_info.target_round_mode |= static_cast<uint8_t>(rt.info.round_mode) << export_index;
		}
		if (!mesh_active && !tess_active && Prospero::IsRectList(user_config.GetPrimType())) {
			pixel_info.parameter_mode = ShaderPixelParameterMode::Rectangle;
		} else if (context.GetModeControl().provoking_vtx_last) {
			pixel_info.parameter_mode = ShaderPixelParameterMode::LastVertex;
		} else {
			pixel_info.parameter_mode = ShaderPixelParameterMode::FirstVertex;
		}
		const auto& blend = context.GetBlendControl(0);
		pixel_info.dual_source_blending =
		    blend.enable && !context.GetRenderTarget(0).info.blend_bypass &&
		    (BlendFactorIsDualSource(blend.color_srcblend) ||
		     BlendFactorIsDualSource(blend.color_destblend) ||
		     (blend.separate_alpha_blend && (BlendFactorIsDualSource(blend.alpha_srcblend) ||
		                                     BlendFactorIsDualSource(blend.alpha_destblend))));
		if (pixel_info.dual_source_blending) {
			// MRT1 supplies the second blend source for target 0; blended targets are not integer.
			pixel_info.target_output_mode[1]    = pixel_info.target_output_mode[0];
			pixel_info.target_export_mapping[1] = pixel_info.target_export_mapping[0];
			pixel_info.target_uint_mask &= ~2u;
			pixel_info.target_sint_mask &= ~2u;
		} else if (blend.enable && !context.GetRenderTarget(0).info.blend_bypass &&
		           pixel_info.target_output_mode[0] != 0 && pixel_info.target_output_mode[0] != 7 &&
		           std::all_of(std::begin(pixel_info.target_output_mode) + 1,
		                       std::end(pixel_info.target_output_mode),
		                       [](uint8_t mode) { return mode == 0; })) {
			switch (ClassifyBlendMapping(blend, pixel_info.target_export_mapping[0])) {
				case BlendMappingSupport::SourceAlpha:
					pixel_info.alpha_blend_source = ShaderAlphaBlendSource::SourceAlpha;
					break;
				case BlendMappingSupport::SourceAlphaOne:
					pixel_info.alpha_blend_source = ShaderAlphaBlendSource::SourceAlphaOne;
					break;
				case BlendMappingSupport::SourceAlphaZero:
					pixel_info.alpha_blend_source = ShaderAlphaBlendSource::SourceAlphaZero;
					break;
				default: break;
			}
			if (pixel_info.alpha_blend_source != ShaderAlphaBlendSource::None) {
				pixel_info.dual_source_blending     = true;
				pixel_info.target_output_mode[1]    = pixel_info.target_output_mode[0];
				pixel_info.target_export_mapping[1] = {};
			}
		}
	}
	auto&       last_stage   = vertex_info[tess_active ? 2u : 0u];
	const auto& clip_control = context.GetClipControl();
	if (clip_control.clip_disable) {
		const auto& viewport = context.GetScreenViewport().viewports[0];
		const auto& limits   = m_graphics.GetPhysicalDeviceProperties().limits;
		auto&       clip     = last_stage.clip_space;
		clip.scale[0]        = viewport.xscale;
		clip.scale[1]        = viewport.yscale;
		clip.offset[0]       = viewport.xoffset;
		clip.offset[1]       = viewport.yoffset;
		clip.half_extent[0] =
		    static_cast<float>(std::min(limits.maxViewportDimensions[0], 16384u)) * 0.5f;
		clip.half_extent[1] =
		    static_cast<float>(std::min(limits.maxViewportDimensions[1], 16384u)) * 0.5f;
		clip.enabled = true;
	} else if (clip_control.user_clip_planes != 0) {
		// CLIP_DISABLE also disables user planes. How they combine with shader clip and cull
		// distances is unverified; draw push constants only reach VS/mesh and PS, and the
		// generated RECTLIST stages do not forward clip distances.
		EXIT_NOT_IMPLEMENTED((last_stage.pa_cl_vs_out_cntl & 0xffffu) != 0 || tess_active ||
		                     Prospero::IsRectList(user_config.GetPrimType()));
		last_stage.user_clip_planes = clip_control.user_clip_planes;
	}
	auto push_data = ShaderRecompiler::IR::PushData::GraphicsWindow(
	    mesh_active, object_primitive_id, last_stage.user_clip_planes);
	if (pixel_active) {
		const auto* pixel_module = GetProgram(pixel_params, pixel_info, push_data);
		if (pixel_module == nullptr) {
			// A skipped pixel shader skips the whole draw; callers check the vertex module.
			// A still-pending async compile only suspends the ring for a retry.
			state.vertex_info[0].stage.module = nullptr;
			if (!m_last_module_pending) {
				PipelineCacheLog(
				    "!!! SHADER DISPATCH SKIP (pixel shader unavailable) shader=0x{:016x}; "
				    "rendering is incomplete",
				    pixel_params.hash);
			}
			return;
		}
		for (const auto& output: pixel_module->info.info.outputs) {
			if (output.kind == ShaderRecompiler::IR::StageOutputKind::Mrt ||
			    output.kind == ShaderRecompiler::IR::StageOutputKind::ObjectPrimitiveId) {
				state.mrt_mask |= 1u << output.location;
			}
		}
		state.mrt_mask &= color_output_mask;
	}
	for (uint32_t i = 0; i < (tess_active ? 3u : 1u); i++) {
		GetProgram(vertex_params[i], vertex_info[i], push_data);
	}
}

const ShaderModule* PipelineCache::GetComputeProgram(const HW::ComputeShaderInfo& regs,
                                                     ShaderComputeInputInfo&      input_info) {
	const auto& limits            = m_graphics.GetPhysicalDeviceProperties().limits;
	// GTA6 experiment: RDNA4 drivers may report wave64 support while the hardware only honors
	// 32-lane subgroups, producing wrong results for wave64 compute. Run wave64 as two lanes.
	input_info.host_subgroup_size = 32u;
	const auto        params      = PrepareProgram(regs, input_info);
	const auto        threads =
	    input_info.threads_num[0] * input_info.threads_num[1] * input_info.threads_num[2];
	if (input_info.wave_size == 64u && threads > limits.maxComputeWorkGroupInvocations &&
	    m_graphics.compute_subgroup_size_control_enabled && m_graphics.min_subgroup_size <= 32u) {
		input_info.host_subgroup_size = 32u;
	}
	input_info.wave64_single_lane =
	    Wave64SingleLaneRequested() && input_info.wave_size == 64u && threads != 0 &&
	    threads <= limits.maxComputeWorkGroupInvocations;
	input_info.lds_storage = input_info.lds_size_dwords * 4u > limits.maxComputeSharedMemorySize;
	ShaderRecompiler::IR::PushData::Window push_data;
	const auto* module = GetProgram(params, input_info, push_data);
	// HW_ID2 reads are translated with the graphics compute queue's values.
	EXIT_NOT_IMPLEMENTED(module != nullptr && input_info.async_compute &&
	                     module->info.info.reads_queue_id);
	return module;
}

void PipelineCache::PrefetchCompute(const HW::ComputeShaderInfo& regs,
                                    ShaderComputeInputInfo      input_info) {
	// No shader, or debug dumps that change the emitted SPIR-V and disable the store:
	// the execution path owns those cases. Speculation stays out of them.
	if (regs.cs_regs.data_addr == 0 || Config::GraphicsDebugDumpEnabled()) {
		return;
	}
	// The exact derivation GetComputeProgram performs, so the ProgramKey, shader hash and
	// specialization are identical and a prefetched module is a cache hit at execution.
	const auto& limits            = m_graphics.GetPhysicalDeviceProperties().limits;
	input_info.host_subgroup_size = 32u;
	const auto params = PrepareProgram(regs, input_info);
	const auto threads =
	    input_info.threads_num[0] * input_info.threads_num[1] * input_info.threads_num[2];
	if (input_info.wave_size == 64u && threads > limits.maxComputeWorkGroupInvocations &&
	    m_graphics.compute_subgroup_size_control_enabled && m_graphics.min_subgroup_size <= 32u) {
		input_info.host_subgroup_size = 32u;
	}
	input_info.wave64_single_lane =
	    Wave64SingleLaneRequested() && input_info.wave_size == 64u && threads != 0 &&
	    threads <= limits.maxComputeWorkGroupInvocations;
	input_info.lds_storage = input_info.lds_size_dwords * 4u > limits.maxComputeSharedMemorySize;
	ShaderRecompiler::IR::PushData::Window push_data;
	m_prefetching = true;
	const auto* module = GetProgram(params, input_info, push_data);
	m_prefetching = false;
	if (module != nullptr && !StableSpeculationEnabled()) {
		SpeculateComputePipeline(*module);
	}
}

void PipelineCache::SpeculateComputePipeline(const ShaderModule& module, bool priority) {
	const auto module_id = module.id;
	std::shared_ptr<SpecCompute> spec;
	{
		std::scoped_lock lock(m_spec_compute_mutex);
		if (!m_spec_compute_posted.insert(module_id).second) {
			return;
		}
		spec = std::make_shared<SpecCompute>();
		m_spec_compute.emplace(module_id, spec);
	}
	auto attribution = ShaderAttributionEnabled() ? std::make_shared<ShaderAttribution>() : nullptr;
	if (attribution) {
		attribution->program_key = module.shader_hash;
		attribution->module_key = module.id;
		attribution->stage = module.info.stage;
		attribution->speculative = priority;
		RegisterAttribution(spec->done, attribution);
	}
	ShaderModule snapshot = module;
	PipelineTracePost("compute-spec", nullptr);
	Common::UniqueFunction<void> job =
	    [graphics = &m_graphics, module = std::move(snapshot), spec, this]() mutable {
		    PipelineTraceRun("compute-spec", nullptr);
		    Pipeline result;
		    CreatePipelineInternal(*graphics, result, module, WorkerPipelineCache(), false);
		    NoteWorkerPipelineCreated();
		    CheckpointDriverCache();
		    spec->pipeline_layout       = result.pipeline_layout;
		    spec->pipeline              = result.pipeline;
		    spec->descriptor_set_layout = result.descriptor_set_layout;
		    spec->push_stages           = result.push_stages;
		    spec->uses_push_descriptors = result.uses_push_descriptors;
		    spec->uses_image_heap       = result.uses_image_heap;
		    PipelineTraceDone("compute-spec", &result, result.pipeline != vk::Pipeline {nullptr});
		    g_compile_count.fetch_add(1, std::memory_order_relaxed);
		    spec->done.store(true, std::memory_order_release);
	    };
	const auto tag = AsyncCompiler::JobTag {.kind = AsyncCompiler::JobKind::ComputePipeline,
	                                         .key = module_id, .attribution = attribution};
	if (priority) {
		// Enqueue-time speculation: the scan is ahead of the ring, so run it first.
		m_async_compiler.PostPriority(std::move(job), tag);
	} else {
		// A dispatch waiting on this module chained the pipeline. Execution work stays ahead
		// of speculation, but a priority post here would jump ahead of the queued *module*
		// compiles the ring is also waiting for (the blanket-chaining regression).
		m_async_compiler.Post(std::move(job), tag);
	}
}

void PipelineCache::PrefetchGraphics(const HW::Context& context, const HW::UserConfig& user_config,
                                     const HW::Shader& shaders,
                                     ShaderIndirectOffsets indirect_offsets,
                                     bool                indirect_draw) {
	// Debug dumps change the emitted SPIR-V and disable the store; the execution path owns them.
	if (Config::GraphicsDebugDumpEnabled()) {
		return;
	}
	// A/B escape hatch: KYTY_PREFETCH_GRAPHICS=0 keeps compute prefetch but leaves draws to
	// their executing compile. Default is on.
	static const bool graphics_prefetch_disabled = [] {
		const char* env = std::getenv("KYTY_PREFETCH_GRAPHICS");
		return env != nullptr && env[0] == '0';
	}();
	if (graphics_prefetch_disabled) {
		return;
	}
	// The exact DrawRenderState the drawing entry points build, so GetProgram sees the same
	// ProgramKey and specialization. Speculative modules are only ever served to a matching
	// key, never adopted for a different one.
	DrawRenderState state {.indirect_offsets = indirect_offsets, .indirect_draw = indirect_draw};
	m_prefetching = true;
	BuildGraphicsPrograms(context, user_config, shaders, state);
	SpeculateGraphicsPipeline(context, user_config, state);
	m_prefetching = false;
}

// The enqueue-time half of graphics pipeline creation. The shadow processor has already
// replayed the state packets of this draw, so its registers name the same attachments the
// executing draw will resolve; synthesizing their formats needs no image identity. When the
// stage modules are already compiled, posting the creation now lets the driver work while the
// ring continues instead of stalling the GPU thread on the draw that first needs it.
void PipelineCache::SpeculateGraphicsPipeline(const HW::Context&     registers,
                                              const HW::UserConfig& user_config,
                                              const DrawRenderState& state) {
	static const bool stats_enabled = std::getenv("KYTY_PREFETCH_STATS") != nullptr;
	static std::atomic<uint64_t> spec_calls {0}, spec_no_modules {0}, spec_no_targets {0},
	    spec_known {0}, spec_posted {0};
	const auto call = spec_calls.fetch_add(1, std::memory_order_relaxed);
	const auto report = [&] {
		if (stats_enabled && (call & 63u) == 63u) {
			LOGF("\tFLIPT graphics-spec calls=%llu no_modules=%llu no_targets=%llu known=%llu "
			     "posted=%llu\n",
			     static_cast<unsigned long long>(call + 1),
			     static_cast<unsigned long long>(spec_no_modules.load(std::memory_order_relaxed)),
			     static_cast<unsigned long long>(spec_no_targets.load(std::memory_order_relaxed)),
			     static_cast<unsigned long long>(spec_known.load(std::memory_order_relaxed)),
			     static_cast<unsigned long long>(spec_posted.load(std::memory_order_relaxed)));
		}
	};
	bool modules_ready = true;
	for (const auto& vertex: state.VertexStages()) {
		if (vertex.stage.module == nullptr) {
			modules_ready = false;
		}
	}
	if (state.ps_active && state.ps_input_info.stage.module == nullptr) {
		modules_ready = false;
	}
	if (!modules_ready) {
		spec_no_modules.fetch_add(1, std::memory_order_relaxed);
		report();
		return;
	}
	DrawTargets targets {};
	targets.color_count =
	    SynthesizeColorTargets(m_graphics, registers, state.mrt_mask, targets.colors);
	const bool with_depth = SynthesizeDepthTarget(m_graphics, registers, targets.depth);
	// The recording path drops attachments whose sample count differs from the raster's; do the
	// same so the keys agree. A mismatch against the executing draw only wastes this creation.
	auto       colors = std::span {targets.colors, targets.color_count};
	const auto pass_samples =
	    with_depth ? targets.depth.desc.info.samples
	               : (targets.color_count != 0 ? targets.colors[0].desc.info.samples : 0u);
	if (std::ranges::any_of(colors, [&](const RenderColorInfo& color) {
		    return color.desc.info.samples != pass_samples;
	    })) {
		const auto raster  = render_sample_count(registers.GetAaConfig().msaa_num_samples);
		const auto dropped = std::ranges::remove_if(colors, [&](const RenderColorInfo& color) {
			return color.desc.info.samples != raster;
		});
		targets.color_count -= static_cast<uint32_t>(dropped.size());
		if (with_depth && targets.depth.desc.info.samples != raster) {
			targets.depth = {};
		}
	}
	if (targets.color_count == 0 && !targets.depth.image_id && !state.ps_active) {
		spec_no_targets.fetch_add(1, std::memory_order_relaxed);
		report();
		return;
	}
	const auto key = MakeGraphicsPipelineKey(registers, user_config, state, targets);
	auto [iter, inserted] = m_graphics_pipelines.try_emplace(key);
	auto& pipeline        = iter->second;
	if (!inserted) {
		spec_known.fetch_add(1, std::memory_order_relaxed);
		report();
		return;
	}
	pipeline.speculated = true;
	// Snapshot the stages like the executing post does: another queue may grow the module
	// vectors while the job runs.
	const auto  vertex_info   = state.VertexStages();
	const auto& ps_input_info = state.ps_input_info;
	std::array<ShaderModule, 4> stages {};
	for (uint32_t i = 0; i < vertex_info.size(); i++) {
		stages[i] = *vertex_info[i].stage.module;
	}
	if (state.ps_active) {
		stages[3] = *ps_input_info.stage.module;
	}
	auto done = std::make_shared<std::atomic<bool>>(false);
	auto attribution = ShaderAttributionEnabled() ? std::make_shared<ShaderAttribution>() : nullptr;
	if (attribution) {
		attribution->module_key = XXH3_64bits(&key, sizeof(key));
		attribution->program_key = stages[0].shader_hash;
		attribution->stage = stages[0].info.stage;
		attribution->speculative = true;
		RegisterAttribution(*done, attribution);
	}
	m_pending_graphics.emplace(key, done);
	PipelineTracePost("graphics-spec", &pipeline);
	spec_posted.fetch_add(1, std::memory_order_relaxed);
	report();
	m_async_compiler.PostPrefetch(
	    [graphics = &m_graphics, key, stages,
	     node = &pipeline, this, done]() mutable {
		    std::array<const ShaderModule*, 4> stage_ptrs {};
		    for (uint32_t i = 0; i < stage_ptrs.size(); i++) {
			    stage_ptrs[i] = stages[i].module != nullptr ? &stages[i] : nullptr;
		    }
		    PipelineTraceRun("graphics-spec", node);
		    CreatePipelineInternal(*graphics, *node, key, stage_ptrs, WorkerPipelineCache(), false);
		    NoteWorkerPipelineCreated();
		    StorePipeline(key);
		    CheckpointDriverCache();
		    PipelineTraceDone("graphics-spec", node, node->pipeline != vk::Pipeline {nullptr});
		    g_compile_count.fetch_add(1, std::memory_order_relaxed);
		    done->store(true, std::memory_order_release);
	    },
	    AsyncCompiler::JobTag {.kind = AsyncCompiler::JobKind::GraphicsPipeline, .key = 0,
	                           .attribution = attribution});
}

GraphicsPipelineKey PipelineCache::MakeGraphicsPipelineKey(const HW::Context&     registers,
                                                            const HW::UserConfig& user_config,
                                                            const DrawRenderState& state,
                                                            const DrawTargets&     targets) {
	const auto* colors        = targets.colors;
	const auto& depth         = targets.depth;
	const auto  vertex_info   = state.VertexStages();
	const auto& ps_input_info = state.ps_input_info;
	const auto& vs_input_info = vertex_info.front();

	const bool ps_active    = state.ps_active;
	const bool tessellation = vertex_info.size() == 3;
	std::array<const ShaderModule*, 4> stages {};
	for (uint32_t i = 0; i < vertex_info.size(); i++) {
		stages[i] = vertex_info[i].stage.module;
	}
	if (ps_active) {
		stages[3] = ps_input_info.stage.module;
	}
	const bool mesh        = stages[0]->info.stage == ShaderType::Mesh;
	const auto color_count = targets.color_count;

	const auto&       ctx = registers;

	const HW::ModeControl& mc = ctx.GetModeControl();

	GraphicsPipelineKey key {};
	for (uint32_t i = 0; i < stages.size(); i++) {
		if (stages[i] != nullptr) {
			key.stage_ids[i] = stages[i]->id;
		}
	}
	auto&    static_params      = key.static_params;
	auto&    rendering          = key.rendering;
	uint32_t attachment_samples = 0;
	for (uint32_t i = 0; i < color_count; i++) {
		const auto slot = colors[i].target_slot;
		EXIT_IF(slot >= RENDER_COLOR_ATTACHMENTS_MAX);
		rendering.color_count = std::max(rendering.color_count, slot + 1);
		EXIT_IF(!colors[i].image_id || colors[i].desc.view_info.format == vk::Format::eUndefined);
		static_params.color_mask[slot] = colors[i].export_mapping.ApplyMask(
		    render_target_mask_slot(ctx.GetRenderTargetMask(), colors[i].target_slot));
		if (colors[i].desc.info.guest_format == Prospero::BufferFormat::k11_11_10UNorm) {
			static_params.color_mask[slot] = 1u;
		}
		rendering.color_formats[slot] = colors[i].desc.view_info.format;
		if (attachment_samples == 0) {
			attachment_samples = colors[i].desc.info.samples;
		} else if (attachment_samples != colors[i].desc.info.samples) {
			EXIT("mixed color attachment sample counts are unsupported: %u and %u\n",
			     attachment_samples, colors[i].desc.info.samples);
		}
		const auto& rt                        = ctx.GetRenderTarget(colors[i].target_slot);
		const auto& bc                        = ctx.GetBlendControl(colors[i].target_slot);
		auto alpha_source = ShaderAlphaBlendSource::None;
		if (slot == 0 && ps_active) {
			alpha_source = ps_input_info.alpha_blend_source;
		}
		static_params.blend_enable[slot] = bc.enable && !rt.info.blend_bypass;
		if (static_params.blend_enable[slot] && alpha_source == ShaderAlphaBlendSource::None &&
		    ClassifyBlendMapping(bc, colors[i].export_mapping) != BlendMappingSupport::Direct) {
			static_params.blend_enable[slot] = false;
			static std::atomic_bool warned = false;
			if (!warned.exchange(true, std::memory_order_relaxed)) {
				Log::WriteToConsoleAndLog(fmt::format(
				    "Warning: blending disabled for unsupported color mapping "
				    "(slot={} mapping=0x{:02x} color={}/{} alpha={}/{} separate={}).\n",
				    slot, colors[i].export_mapping.packed, bc.color_srcblend, bc.color_destblend,
				    bc.alpha_srcblend, bc.alpha_destblend, bc.separate_alpha_blend ? 1 : 0));
			}
		}
		if (static_params.blend_enable[slot]) {
			auto blend = bc;
			switch (alpha_source) {
				case ShaderAlphaBlendSource::SourceAlpha:
					blend.color_srcblend  = RemapSourceAlphaFactor(blend.color_srcblend);
					blend.color_destblend = RemapSourceAlphaFactor(blend.color_destblend);
					blend.separate_alpha_blend = false;
					break;
				case ShaderAlphaBlendSource::SourceAlphaOne:
				case ShaderAlphaBlendSource::SourceAlphaZero:
					// The second source carries the mapped source factor; its alpha stays logical Sa.
					blend.color_srcblend = static_cast<uint8_t>(Prospero::BlendFactor::kSrc1Color);
					blend.color_destblend =
					    static_cast<uint8_t>(Prospero::BlendFactor::kOneMinusSrc1Alpha);
					blend.separate_alpha_blend = false;
					break;
				case ShaderAlphaBlendSource::None: break;
			}
			static_params.color_srcblend[slot]       = blend.color_srcblend;
			static_params.color_comb_fcn[slot]       = blend.color_comb_fcn;
			static_params.color_destblend[slot]      = blend.color_destblend;
			static_params.separate_alpha_blend[slot] = blend.separate_alpha_blend;
			if (blend.separate_alpha_blend) {
				static_params.alpha_srcblend[slot]  = blend.alpha_srcblend;
				static_params.alpha_comb_fcn[slot]  = blend.alpha_comb_fcn;
				static_params.alpha_destblend[slot] = blend.alpha_destblend;
			}
		}
	}
	const bool with_depth =
	    depth.desc.view_info.format != vk::Format::eUndefined && static_cast<bool>(depth.image_id);
	if (with_depth) {
		const auto aspects       = depth.desc.view_info.aspect;
		rendering.depth_format   = aspects & vk::ImageAspectFlagBits::eDepth
		                               ? depth.desc.view_info.format
		                               : vk::Format::eUndefined;
		rendering.stencil_format = aspects & vk::ImageAspectFlagBits::eStencil
		                               ? depth.desc.view_info.format
		                               : vk::Format::eUndefined;
		if (attachment_samples == 0) {
			attachment_samples = depth.desc.info.samples;
		} else if (attachment_samples != depth.desc.info.samples) {
			EXIT("mixed color/depth sample counts are unsupported: %u and %u\n", attachment_samples,
			     depth.desc.info.samples);
		}
	}
	if (color_count == 0 && !with_depth) {
		attachment_samples = render_sample_count(ctx.GetAaConfig().msaa_num_samples);
		EXIT_IF(!static_cast<bool>(
		    m_graphics.GetPhysicalDeviceProperties().limits.framebufferNoAttachmentsSampleCounts &
		    vulkan_sample_count(attachment_samples)));
	}
	EXIT_IF(attachment_samples == 0 ||
	        vulkan_sample_count(attachment_samples) == vk::SampleCountFlagBits {});

	const auto& clip_control               = ctx.GetClipControl();
	static_params.negative_one_to_one      = !clip_control.dx_clip_space;
	static_params.depth_clip_enable        = clip_control.IsZClipEnabled();
	static_params.topology                 = state.topology;
	static_params.primitive_restart_enable = state.primitive_restart_enable;
	static_params.samples                  = attachment_samples;
	static_params.sample_shading_enable =
	    ps_active && attachment_samples > 1 && ps_input_info.ps_sample_shading;
	static_params.alpha_to_coverage_enable = ps_active && ctx.GetShaderRegisters().AlphaToMask();
	const bool rect_list = Prospero::IsRectList(user_config.GetPrimType());
	static_params.provoking_vtx_last = mc.provoking_vtx_last;
	static_params.polygon_mode =
	    ResolvePolygonMode(mc, !rect_list && mc.cull_front, !rect_list && mc.cull_back);
	if (tessellation) {
		static_params.patch_control_points = vs_input_info.tess.input_control_points;
	} else if (!mesh && static_params.topology == vk::PrimitiveTopology::ePatchList) {
		// Rectangle lists expand through generated tessellation stages.
		static_params.patch_control_points = 3;
	}

	if (!mesh) {
		EXIT_IF(vs_input_info.buffers_num < 0 ||
		        vs_input_info.buffers_num > ShaderVertexInputInfo::RES_MAX ||
		        vs_input_info.resources_num < 0 ||
		        vs_input_info.resources_num > ShaderVertexInputInfo::RES_MAX);
		key.vertex_input.binding_count   = static_cast<uint8_t>(vs_input_info.buffers_num);
		key.vertex_input.attribute_count = static_cast<uint8_t>(vs_input_info.resources_num);
		for (int binding = 0; binding < vs_input_info.buffers_num; binding++) {
			const auto& buffer = vs_input_info.buffers[binding];
			key.vertex_input.bindings[binding] = {.stride   = buffer.stride,
			                                      .instance = buffer.fetch_index != 0};
		}
		for (int attribute = 0; attribute < vs_input_info.resources_num; attribute++) {
			const auto binding = vs_input_info.resources_dst[attribute].buffer_index;
			EXIT_IF(binding < 0 || binding >= vs_input_info.buffers_num);
			key.vertex_input.attributes[attribute] = {
			    .offset = static_cast<uint32_t>(vs_input_info.resources[attribute].Base48() -
			                                    vs_input_info.buffers[binding].addr),
			    .binding = static_cast<uint8_t>(binding),
			    .format  = vs_input_info.resources[attribute].RawFormat(),
			};
		}
	}

	return key;
}

PipelineCache::Pipeline& PipelineCache::GetGraphicsPipeline(const CommandBuffer&   command,
                                                            const DrawRenderState& state,
                                                            const DrawTargets&     targets) {
	KYTY_PROFILER_BLOCK("PipelineCache::CreatePipeline(Gfx)", profiler::colors::DeepOrangeA200);
	const auto key = MakeGraphicsPipelineKey(command.GetRegisters(), command.GetUserConfig(), state,
	                                         targets);
	auto [iter, inserted] = m_graphics_pipelines.try_emplace(key);
	auto& pipeline        = iter->second;
	if (!inserted) {
		return pipeline;
	}

	const auto  vertex_info   = state.VertexStages();
	const auto& ps_input_info = state.ps_input_info;
	std::array<const ShaderModule*, 4> stages {};
	for (uint32_t i = 0; i < vertex_info.size(); i++) {
		stages[i] = vertex_info[i].stage.module;
	}
	if (state.ps_active) {
		stages[3] = ps_input_info.stage.module;
	}

	if (graphics_debug_dump_enabled()) {
		ShaderDbgDumpInputInfo(vertex_info.front());
		if (state.ps_active) {
			ShaderDbgDumpInputInfo(ps_input_info);
		}
	}

	{
		Common::DebugCounters::ScopedTimer timer(Common::DebugCounters::Counter::PipelinesCreated,
		                                         Common::DebugCounters::Counter::PipelineCreateNs,
		                                         Common::DebugCounters::Peak::PipelineCreateNs);
		CreatePipelineInternal(m_graphics, pipeline, key, stages, m_driver_cache);
	}
	StorePipeline(key);
	CheckpointDriverCache();

	return pipeline;
}

// A pipeline the recording thread can use right away, or a posted compile job the submitting
// ring suspends on. The job fills the pipeline node directly: the recording thread reads it
// only after the job's completion flag, so the map stays owned by the recording thread.
bool PipelineCache::PrepareGraphicsPipeline(const CommandBuffer&   command,
                                            const DrawRenderState& state,
                                            const DrawTargets&     targets) {
	const auto key =
	    MakeGraphicsPipelineKey(command.GetRegisters(), command.GetUserConfig(), state, targets);
	auto [iter, inserted] = m_graphics_pipelines.try_emplace(key);
	auto& pipeline        = iter->second;
	if (!inserted) {
		const auto pending = m_pending_graphics.find(key);
		if (pending == m_pending_graphics.end()) {
			if (pipeline.pipeline != nullptr) {
				return true;
			}
			// A loaded shader store retains its graphics keys but creates their driver
			// pipelines on first use, just like stored compute modules.
		} else if (!pending->second->load(std::memory_order_acquire)) {
			if (SuspendCurrentPm4()) {
				if (Pm4AsyncBudgetExhausted()) {
					CancelCurrentPm4Suspend();
					AsyncTraceSkip("graphics-inline-wait", 0);
					if (!AwaitDependencyDone(*pending->second, 0, "graphics pipeline")) {
						PipelineNoteSkip();
						AsyncTraceSkip("graphics-wait", 0);
						return false;
					}
				}
				PipelineTracePending("graphics", &pipeline);
				if (AsyncWaitTraceEnabled() && AsyncTraceDue()) {
					const auto snapshot = m_async_compiler.GetSnapshot();
					LOGF("\tFLIPT graphics-pipeline wait: node=%p async"
					     " posted=%llu started=%llu finished=%llu depth=%llu"
					     " worker=%u running=%s/0x%016llx for=%llums\n",
					     static_cast<const void*>(&pipeline),
					     static_cast<unsigned long long>(snapshot.posted),
					     static_cast<unsigned long long>(snapshot.started),
					     static_cast<unsigned long long>(snapshot.finished),
					     static_cast<unsigned long long>(snapshot.depth),
					     snapshot.running_worker,
					     AsyncKindName(static_cast<uint32_t>(snapshot.running_kind)),
					     static_cast<unsigned long long>(snapshot.running_key),
					     static_cast<unsigned long long>(snapshot.running_ms));
				}
				return false;
			}
			// No ring to suspend: wait for the running job instead of skipping the draw.
			while (!pending->second->load(std::memory_order_acquire)) {
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
		}
		if (pending != m_pending_graphics.end() && pipeline.speculated) {
			pipeline.speculated = false;
			PipelineTracePost("graphics-adopt", &pipeline);
			static std::atomic<uint64_t> adopted {0};
			if (std::getenv("KYTY_PREFETCH_STATS") != nullptr &&
			    (adopted.fetch_add(1, std::memory_order_relaxed) & 15u) == 15u) {
				LOGF("\tFLIPT graphics-spec adopted=%llu\n",
				     static_cast<unsigned long long>(adopted.load(std::memory_order_relaxed)));
			}
		}
		if (pending != m_pending_graphics.end()) {
			m_pending_graphics.erase(pending);
			return true;
		}
	}
	const bool store_pipeline = inserted;

	// Snapshot the stages: another queue's module creation may reallocate the programs'
	// module vectors while the job runs.
	const auto  vertex_info   = state.VertexStages();
	const auto& ps_input_info = state.ps_input_info;
	std::array<ShaderModule, 4> stages {};
	for (uint32_t i = 0; i < vertex_info.size(); i++) {
		if (vertex_info[i].stage.module != nullptr) {
			stages[i] = *vertex_info[i].stage.module;
		}
	}
	if (state.ps_active && ps_input_info.stage.module != nullptr) {
		stages[3] = *ps_input_info.stage.module;
	}

	if (!SuspendCurrentPm4()) {
		// No ring to suspend (start-up paths): compile inline as before.
		std::array<const ShaderModule*, 4> stage_ptrs {};
		for (uint32_t i = 0; i < stage_ptrs.size(); i++) {
			stage_ptrs[i] = stages[i].module != nullptr ? &stages[i] : nullptr;
		}
		{
			Common::DebugCounters::ScopedTimer timer(
			    Common::DebugCounters::Counter::PipelinesCreated,
			    Common::DebugCounters::Counter::PipelineCreateNs,
			    Common::DebugCounters::Peak::PipelineCreateNs);
			CreatePipelineInternal(m_graphics, pipeline, key, stage_ptrs, m_driver_cache);
		}
		if (store_pipeline) StorePipeline(key);
		CheckpointDriverCache();
		return true;
	}

	auto done = std::make_shared<std::atomic<bool>>(false);
	auto attribution = ShaderAttributionEnabled() ? std::make_shared<ShaderAttribution>() : nullptr;
	if (attribution) {
		attribution->module_key = XXH3_64bits(&key, sizeof(key));
		attribution->program_key = stages[0].shader_hash;
		attribution->stage = stages[0].info.stage;
		RegisterAttribution(*done, attribution);
	}
	m_pending_graphics.emplace(key, done);
	PipelineTracePost("graphics", &pipeline);
	if (AsyncWaitTraceEnabled()) {
		static std::atomic<uint32_t> posted {0};
		if (posted.fetch_add(1, std::memory_order_relaxed) < 4096) {
			const auto snapshot = m_async_compiler.GetSnapshot();
			LOGF("\tFLIPT graphics-pipeline post: node=%p depth=%llu worker=%u running=%s/0x%016llx"
			     " for=%llums\n",
			     static_cast<const void*>(&pipeline),
			     static_cast<unsigned long long>(snapshot.depth),
			     snapshot.running_worker,
			     AsyncKindName(static_cast<uint32_t>(snapshot.running_kind)),
			     static_cast<unsigned long long>(snapshot.running_key),
			     static_cast<unsigned long long>(snapshot.running_ms));
		}
	}
	m_async_compiler.PostPriority([graphics = &m_graphics, key, stages,
	                       node = &pipeline, this, done, store_pipeline]() mutable {
		std::array<const ShaderModule*, 4> stage_ptrs {};
		for (uint32_t i = 0; i < stage_ptrs.size(); i++) {
			stage_ptrs[i] = stages[i].module != nullptr ? &stages[i] : nullptr;
		}
		PipelineTraceRun("graphics", node);
		CreatePipelineInternal(*graphics, *node, key, stage_ptrs, WorkerPipelineCache(), false);
		NoteWorkerPipelineCreated();
		if (store_pipeline) StorePipeline(key);
		CheckpointDriverCache();
		PipelineTraceDone("graphics", node, node->pipeline != vk::Pipeline {nullptr});
		g_compile_count.fetch_add(1, std::memory_order_relaxed);
		done->store(true, std::memory_order_release);
	}, AsyncCompiler::JobTag {.kind = AsyncCompiler::JobKind::GraphicsPipeline, .key = 0,
	                          .attribution = attribution});
	if (Pm4AsyncBudgetExhausted()) {
		CancelCurrentPm4Suspend();
		AsyncTraceSkip("graphics-post-inline-wait", 0);
		if (!AwaitDependencyDone(*done, 0, "graphics pipeline")) {
			PipelineNoteSkip();
			AsyncTraceSkip("graphics-post", 0);
			return false;
		}
		m_pending_graphics.erase(key);
		return pipeline.pipeline != nullptr;
	}
	return false;
}

bool PipelineCache::PrepareComputePipeline(const ShaderComputeInputInfo& input_info) {
	const auto& module = *input_info.stage.module;
	std::shared_ptr<SpecCompute> spec;
	{
		std::scoped_lock lock(m_spec_compute_mutex);
		const auto       found = m_spec_compute.find(module.id);
		if (found != m_spec_compute.end()) {
			spec = found->second;
		}
	}
	if (spec) {
		if (!spec->done.load(std::memory_order_acquire)) {
			if (SuspendCurrentPm4()) {
				if (Pm4AsyncBudgetExhausted()) {
					if (CurrentPm4IsAsyncCompute()) {
						AsyncTraceSkip("compute-spec-async-suspend", module.id);
						return false;
					}
					CancelCurrentPm4Suspend();
					AsyncTraceSkip("compute-spec-inline-wait", module.id);
					if (!AwaitDependencyDone(spec->done, module.id, "compute pipeline")) {
						PipelineNoteSkip();
						AsyncTraceSkip("compute-wait", module.id);
						return false;
					}
				} else {
					return false;
				}
			} else {
				while (!spec->done.load(std::memory_order_acquire)) {
					std::this_thread::sleep_for(std::chrono::milliseconds(2));
				}
			}
		}
		{
			std::scoped_lock lock(m_spec_compute_mutex);
			m_spec_compute.erase(module.id);
			if (spec->pipeline == nullptr) {
				// The worker's creation failed: forget the attempt so a later frame can
				// retry through the normal path instead of skipping forever.
				m_spec_compute_posted.erase(module.id);
				spec = nullptr;
			}
		}
		if (spec) {
			auto& pipeline = m_compute_pipelines.try_emplace(module.id).first->second;
			pipeline.pipeline_layout       = spec->pipeline_layout;
			pipeline.pipeline              = spec->pipeline;
			pipeline.descriptor_set_layout = spec->descriptor_set_layout;
			pipeline.push_stages           = spec->push_stages;
			pipeline.uses_push_descriptors = spec->uses_push_descriptors;
			pipeline.uses_image_heap       = spec->uses_image_heap;
			pipeline.speculated            = true;
			return true;
		}
	}
	auto [iter, inserted] = m_compute_pipelines.try_emplace(module.id);
	auto& pipeline       = iter->second;
	if (!inserted) {
		const auto pending = m_pending_compute.find(module.id);
		if (pending == m_pending_compute.end()) {
			return pipeline.pipeline != nullptr;
		}
		if (!pending->second->load(std::memory_order_acquire)) {
			if (SuspendCurrentPm4()) {
				if (Pm4AsyncBudgetExhausted()) {
					if (CurrentPm4IsAsyncCompute()) {
						AsyncTraceSkip("compute-async-suspend", module.id);
						return false;
					}
					CancelCurrentPm4Suspend();
					AsyncTraceSkip("compute-inline-wait", module.id);
					if (!AwaitDependencyDone(*pending->second, module.id, "compute pipeline")) {
						PipelineNoteSkip();
						AsyncTraceSkip("compute-wait", module.id);
						return false;
					}
				}
				PipelineTracePending("compute", &pipeline);
				if (AsyncWaitTraceEnabled() && AsyncTraceDue()) {
					const auto snapshot = m_async_compiler.GetSnapshot();
					LOGF("\tFLIPT compute-pipeline wait: id=0x%016llx node=%p async"
					     " posted=%llu started=%llu finished=%llu depth=%llu"
					     " worker=%u running=%s/0x%016llx for=%llums\n",
					     static_cast<unsigned long long>(module.id),
					     static_cast<const void*>(&pipeline),
					     static_cast<unsigned long long>(snapshot.posted),
					     static_cast<unsigned long long>(snapshot.started),
					     static_cast<unsigned long long>(snapshot.finished),
					     static_cast<unsigned long long>(snapshot.depth),
					     snapshot.running_worker,
					     AsyncKindName(static_cast<uint32_t>(snapshot.running_kind)),
					     static_cast<unsigned long long>(snapshot.running_key),
					     static_cast<unsigned long long>(snapshot.running_ms));
				}
				return false;
			}
			while (!pending->second->load(std::memory_order_acquire)) {
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
		}
		m_pending_compute.erase(pending);
		return true;
	}

	ShaderModule snapshot = module;
	if (!SuspendCurrentPm4()) {
		{
			Common::DebugCounters::ScopedTimer timer(
			    Common::DebugCounters::Counter::PipelinesCreated,
			    Common::DebugCounters::Counter::PipelineCreateNs,
			    Common::DebugCounters::Peak::PipelineCreateNs);
			CreatePipelineInternal(m_graphics, pipeline, snapshot, m_driver_cache);
		}
		CheckpointDriverCache();
		return true;
	}

	auto done = std::make_shared<std::atomic<bool>>(false);
	auto attribution = ShaderAttributionEnabled() ? std::make_shared<ShaderAttribution>() : nullptr;
	if (attribution) {
		attribution->program_key = module.shader_hash;
		attribution->module_key = module.id;
		attribution->stage = module.info.stage;
		RegisterAttribution(*done, attribution);
	}
	m_pending_compute.emplace(module.id, done);
	PipelineTracePost("compute", &pipeline);
	if (AsyncWaitTraceEnabled()) {
		static std::atomic<uint32_t> posted {0};
		if (posted.fetch_add(1, std::memory_order_relaxed) < 4096) {
			const auto snapshot = m_async_compiler.GetSnapshot();
			LOGF("\tFLIPT compute-pipeline post: id=0x%016llx depth=%llu"
			     " worker=%u running=%s/0x%016llx for=%llums\n",
			     static_cast<unsigned long long>(module.id),
			     static_cast<unsigned long long>(snapshot.depth),
			     snapshot.running_worker,
			     AsyncKindName(static_cast<uint32_t>(snapshot.running_kind)),
			     static_cast<unsigned long long>(snapshot.running_key),
			     static_cast<unsigned long long>(snapshot.running_ms));
		}
	}
	m_async_compiler.PostPriority([graphics = &m_graphics,
	                       module = std::move(snapshot), node = &pipeline, this,
	                       done]() mutable {
		PipelineTraceRun("compute", node);
		CreatePipelineInternal(*graphics, *node, module, WorkerPipelineCache(), false);
		NoteWorkerPipelineCreated();
		CheckpointDriverCache();
		PipelineTraceDone("compute", node, node->pipeline != vk::Pipeline {nullptr});
		g_compile_count.fetch_add(1, std::memory_order_relaxed);
		done->store(true, std::memory_order_release);
	}, AsyncCompiler::JobTag {.kind = AsyncCompiler::JobKind::ComputePipeline, .key = module.id,
	                          .attribution = attribution});
	if (Pm4AsyncBudgetExhausted()) {
		if (CurrentPm4IsAsyncCompute()) {
			AsyncTraceSkip("compute-post-async-suspend", module.id);
			return false;
		}
		CancelCurrentPm4Suspend();
		AsyncTraceSkip("compute-post-inline-wait", module.id);
		if (!AwaitDependencyDone(*done, module.id, "compute pipeline")) {
			PipelineNoteSkip();
			AsyncTraceSkip("compute-post", module.id);
			return false;
		}
		m_pending_compute.erase(module.id);
		return pipeline.pipeline != nullptr;
	}
	return false;
}

PipelineCache::Pipeline& PipelineCache::GetComputePipeline(const ShaderComputeInputInfo& input_info) {
	KYTY_PROFILER_BLOCK("PipelineCache::CreatePipeline(Compute)", profiler::colors::RedA100);

	const auto& module = *input_info.stage.module;

	auto [iter, inserted] = m_compute_pipelines.try_emplace(module.id);
	auto& pipeline        = iter->second;
	if (!inserted) {
		return pipeline;
	}

	if (graphics_debug_dump_enabled()) {
		ShaderDbgDumpInputInfo(input_info);
	}

	{
		Common::DebugCounters::ScopedTimer timer(Common::DebugCounters::Counter::PipelinesCreated,
		                                         Common::DebugCounters::Counter::PipelineCreateNs,
		                                         Common::DebugCounters::Peak::PipelineCreateNs);
		CreatePipelineInternal(m_graphics, pipeline, module, m_driver_cache);
	}
	CheckpointDriverCache();

	return pipeline;
}
} // namespace Libs::Graphics
