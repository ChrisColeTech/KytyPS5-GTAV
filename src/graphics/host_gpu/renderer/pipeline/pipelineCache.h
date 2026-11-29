#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINECACHE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINECACHE_H_

#include "common/abi.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/file.h"
#include "common/uniqueFunction.h"
#include "graphics/host_gpu/renderer/colorRenderTarget.h"
#include "graphics/host_gpu/renderer/depthRenderTarget.h"
#include "graphics/host_gpu/renderer/renderTarget.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/rectListShader.h"
#include "graphics/shader/shader.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <queue>
#include <span>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Libs::Graphics {

struct GraphicContext;
struct ShaderParams;
class CommandBuffer;

namespace HW {
class Context;
class UserConfig;
class Shader;
} // namespace HW

namespace ShaderRecompiler {
struct CompileOptions;
struct ShaderSource;
struct TranslateResult;
} // namespace ShaderRecompiler

namespace ShaderRecompiler::IR {
class ImageHeapSource;
} // namespace ShaderRecompiler::IR

namespace ShaderRecompiler::Spirv {
struct Profile;
} // namespace ShaderRecompiler::Spirv

#pragma pack(push, 1)

struct PipelineStaticParameters {
	bool                       negative_one_to_one      = false;
	bool                       depth_clip_enable        = true;
	vk::PrimitiveTopology      topology                 = vk::PrimitiveTopology::ePointList;
	// 0 without tessellation, 3 for a rectangle list, else the input control points.
	uint32_t                   patch_control_points     = 0;
	bool                       primitive_restart_enable = false;
	uint32_t                   samples                  = 1;
	bool                       sample_shading_enable    = false;
	bool                       alpha_to_coverage_enable = false;
	uint32_t                   color_mask[RENDER_COLOR_ATTACHMENTS_MAX]           = {};
	bool                       provoking_vtx_last                                 = false;
	vk::PolygonMode            polygon_mode                                       = vk::PolygonMode::eFill;
	uint8_t                    color_srcblend[RENDER_COLOR_ATTACHMENTS_MAX]       = {};
	uint8_t                    color_comb_fcn[RENDER_COLOR_ATTACHMENTS_MAX]       = {};
	uint8_t                    color_destblend[RENDER_COLOR_ATTACHMENTS_MAX]      = {};
	uint8_t                    alpha_srcblend[RENDER_COLOR_ATTACHMENTS_MAX]       = {};
	uint8_t                    alpha_comb_fcn[RENDER_COLOR_ATTACHMENTS_MAX]       = {};
	uint8_t                    alpha_destblend[RENDER_COLOR_ATTACHMENTS_MAX]      = {};
	bool                       separate_alpha_blend[RENDER_COLOR_ATTACHMENTS_MAX] = {};
	bool                       blend_enable[RENDER_COLOR_ATTACHMENTS_MAX]         = {};
};

struct PipelineRenderingState {
	std::array<vk::Format, RENDER_COLOR_ATTACHMENTS_MAX> color_formats {};
	vk::Format                                           depth_format   = vk::Format::eUndefined;
	vk::Format                                           stencil_format = vk::Format::eUndefined;
	uint32_t                                             color_count    = 0;
};

struct PipelineVertexInputState {
	struct Binding {
		uint32_t stride   = 0;
		uint8_t  instance = 0;
	};
	struct Attribute {
		uint32_t offset  = 0;
		uint8_t  binding = 0;
		uint8_t  format  = 0; // Guest buffer format.
	};

	std::array<Binding, ShaderVertexInputInfo::RES_MAX>   bindings {};
	std::array<Attribute, ShaderVertexInputInfo::RES_MAX> attributes {};
	uint8_t                                               binding_count   = 0;
	uint8_t                                               attribute_count = 0;
};

// Everything a graphics pipeline is made of besides the stage modules its ids name. Aligned so
// that rendering.color_formats can be passed to Vulkan.
struct alignas(4) GraphicsPipelineKey {
	// VS, LS or mesh; HS; TES; PS. 0 marks an absent stage.
	std::array<uint64_t, 4>  stage_ids {};
	PipelineRenderingState   rendering;
	PipelineVertexInputState vertex_input;
	PipelineStaticParameters static_params;

	bool operator==(const GraphicsPipelineKey& other) const;
};

#pragma pack(pop)

// Keys are compared and hashed as bytes.
static_assert(std::has_unique_object_representations_v<GraphicsPipelineKey>);

// A compiled stage with what pipeline creation needs from it besides the key.
struct ShaderModule {
	uint64_t                                     id     = 0;
	vk::ShaderModule                             module = nullptr;
	ShaderRecompiler::IR::CompiledShaderInfo     info;
	ShaderRecompiler::IR::ResourceSpecialization specialization;
	std::vector<uint32_t>                        function_code;
	// Rectangle-list PS: the parameters it reads.
	std::vector<RectListParameter>               rect_parameters;
	// Indirect mesh draw: a task shader reads the records and launches the groups.
	bool                                         mesh_task = false;
	uint64_t                                     shader_hash = 0;
};

struct ShaderAttribution {
	std::atomic<uint32_t> state {0}; // queued, running, completed
	std::atomic<uint32_t> worker {UINT32_MAX};
	std::atomic<uint64_t> queue_ns {0};
	std::atomic<uint64_t> translate_ns {0};
	std::atomic<uint64_t> ir_pass_ns {0};
	std::atomic<uint64_t> emit_ns {0};
	std::atomic<uint64_t> module_ns {0};
	std::atomic<uint64_t> pipeline_ns {0};
	std::atomic<uint64_t> spirv_words {0};
	std::atomic<uint64_t> wait_ns {0};
	std::atomic<bool> logged {false};
	uint64_t program_key = 0;
	uint64_t module_key = 0;
	uint64_t specialization = 0;
	uint64_t resource_plan = 0;
	ShaderType stage = ShaderType::Unknown;
	uint32_t jump_tables = 0;
	uint32_t jump_targets = 0;
	uint32_t guarded_loads = 0;
	uint32_t selection_merges = 0;
	uint32_t phi_nodes = 0;
	bool callable = false;
	bool speculative = false;
	bool stored = false;
	bool adopted = false;
	bool wave64_single = false;
	std::string fallback;
};

struct ShaderSpeculationStats {
	uint64_t posted = 0;
	uint64_t started = 0;
	uint64_t completed = 0;
	uint64_t discarded = 0;
	uint64_t deferred = 0;
	uint64_t adopted = 0;
};

[[nodiscard]] ShaderSpeculationStats GetShaderSpeculationStats();
void ResetShaderSpeculationStats();
[[nodiscard]] bool CanAdoptSpeculativeShader(
	bool failed, bool needs_runtime, bool unstable,
	const ShaderRecompiler::IR::ResourceSpecialization& compiled,
	const ShaderRecompiler::IR::ResourceSpecialization& current);

void ShaderAttributionNotePipeline(uint64_t elapsed_ns);

// A draw's depth target and its first color_count color targets.
struct DrawTargets {
	RenderDepthInfo depth;
	RenderColorInfo colors[RENDER_COLOR_ATTACHMENTS_MAX];
	uint32_t        color_count = 0;
};

// A draw's topology and shader stages (from PipelineCache::GetGraphicsPrograms).
struct DrawRenderState {
	// Color targets the pixel program writes.
	uint32_t                             mrt_mask = 0;
	vk::PrimitiveTopology                topology = vk::PrimitiveTopology::ePointList;
	bool                                 primitive_restart_enable = false;
	bool                                 ps_active                = false;
	std::array<ShaderVertexInputInfo, 3> vertex_info;
	ShaderPixelInputInfo                 ps_input_info;
	// Input: the user-data slots a GPU-read indirect draw patches.
	ShaderIndirectOffsets                indirect_offsets;
	bool                                 indirect_draw = false;

	[[nodiscard]] std::span<const ShaderVertexInputInfo> VertexStages() const {
		return {vertex_info.data(), vertex_info[1].stage ? 3u : 1u};
	}
};

// Writes the shader store on its own thread, running jobs in the order they were posted.
class ShaderStoreWriter {
public:
	ShaderStoreWriter();
	// Keeps the first `kept` bytes of the store at `path`, or starts it over with `header`.
	void Open(const std::filesystem::path& path, std::span<const uint8_t> header, uint64_t kept);
	// Whether the store is open.
	explicit operator bool() const { return !m_file.IsInvalid(); }
	// Compresses `record` and appends it on the store thread, in call order.
	void Append(std::vector<uint8_t>&& record);
	void Post(Common::UniqueFunction<void>&& job);
	// Runs the queued jobs and stops the thread; jobs posted later never run. Safe to call again.
	void Finish() { m_thread = {}; }

private:
	friend struct PipelineCacheTestAccess;

	Common::File                             m_file;
	std::mutex                               m_mutex;
	std::condition_variable_any             m_ready;
	std::queue<Common::UniqueFunction<void>> m_jobs;
	// Declared last, so it drains the queue and joins before the rest is destroyed.
	std::jthread m_thread;
};

// Runs pipeline-creation jobs off the recording thread. The GPU thread suspends the
// submitting ring and retries it until the job's result is visible in the cache, so
// long driver compilations cannot starve flips and other queues.
class AsyncCompiler {
public:
	enum class JobKind : uint32_t { Module = 0, GraphicsPipeline = 1, ComputePipeline = 2 };
	struct JobTag {
		JobKind  kind = JobKind::Module;
		uint64_t key  = 0;
		std::shared_ptr<ShaderAttribution> attribution;
	};
	struct Snapshot {
		uint64_t posted       = 0;
		uint64_t started      = 0;
		uint64_t finished     = 0;
		uint64_t depth        = 0;
		JobKind  running_kind = JobKind::Module;
		uint64_t running_key  = 0;
		uint64_t running_ms   = 0;
		uint32_t running_worker = UINT32_MAX;
	};
	AsyncCompiler();
	~AsyncCompiler();
	KYTY_CLASS_NO_COPY(AsyncCompiler);
	uint64_t Post(Common::UniqueFunction<void>&& job, JobTag tag);
	// Runs before queued Post jobs. A graphics pipeline gates the whole frame (its ring is
	// suspended until it is created and the frame's gate releases and flip follow), so it must not
	// wait behind the loading-to-gameplay compute module storm.
	void PostPriority(Common::UniqueFunction<void>&& job, JobTag tag);
	// Advisory work posted by the enqueue-time prefetch scan. It runs only after every
	// execution-time job (Post/PostPriority), so speculation can never delay the ring's own
	// dependency. A Boost of a prefetch job (the ring later retrying that exact key) promotes
	// it to the front, turning speculation into the real dependency without re-posting.
	uint64_t PostPrefetch(Common::UniqueFunction<void>&& job, JobTag tag);
	// Moves an already-queued job to the front. A ring that keeps retrying the same draw
	// suspends again on its own job every iteration: boosting makes that exact dependency
	// run next instead of waiting behind every job posted since (the storm can bury it
	// hundreds deep). Returns false when the job already ran or is running.
	bool Boost(uint64_t job_id);
	// Drains the queued jobs and joins. Safe to call again.
	void Finish();
	// Diagnostics: how many jobs were posted/started/finished, what is running and for how
	// long, and how many are still queued.
	[[nodiscard]] Snapshot GetSnapshot();

private:
	struct QueuedJob {
		Common::UniqueFunction<void> job;
		JobTag                       tag;
		uint64_t                     id        = 0;
		uint64_t                     posted_ns = 0;
		bool                         speculative = false;
	};
	std::mutex                               m_mutex;
	std::condition_variable_any              m_ready;
	std::deque<QueuedJob>                    m_jobs;
	std::atomic<uint64_t>                    m_next_id  = 0;
	std::atomic<uint64_t>                    m_posted   = 0;
	std::atomic<uint64_t>                    m_started  = 0;
	std::atomic<uint64_t>                    m_finished = 0;
	struct RunningSlot {
		std::atomic<uint32_t> kind {0};
		std::atomic<uint64_t> key {0};
		std::atomic<uint64_t> since_ns {0};
	};
	std::array<RunningSlot, 16>               m_running;
	// Declared last, so they drain the queue and join before the rest is destroyed.
	// One thread by default; GTA VI's compile storm is throughput-bound and sets more.
	std::vector<std::jthread> m_threads;
	void WorkerRun(std::stop_token stop, uint32_t worker_id);
	uint64_t PostWith(Common::UniqueFunction<void>&& job, JobTag tag, bool priority,
	                  bool speculative);
};

// The owning renderer serializes access, including saves while the GPU is running.
class PipelineCache {
public:
	// Without a shader store path nothing is kept across runs.
	PipelineCache(GraphicContext& graphics, ShaderRecompiler::IR::ImageHeapSource* image_heap,
	              const std::filesystem::path& shader_store = {});
	~PipelineCache();
	KYTY_CLASS_NO_COPY(PipelineCache);
	// Finishes the queued writes and stops the store thread, then writes the driver cache if it
	// changed.
	void Save();
	// KYTY_PROGKEY_STATS: reports how many modules each ProgramKey accumulated, exposing
	// per-frame recompile churn (a program with dozens of modules) versus key instability
	// (many programs with one module each).
	void DumpCacheStats();

	struct Pipeline {
		vk::PipelineLayout      pipeline_layout       = nullptr;
		vk::Pipeline            pipeline              = nullptr;
		vk::DescriptorSetLayout descriptor_set_layout = nullptr;
		// The push constant range's stages, which every update names.
		vk::ShaderStageFlags    push_stages;
		bool                    uses_push_descriptors = false;
		bool                    uses_image_heap       = false;
		// Created by the enqueue-time prefetch scan, before any draw asked for this key.
		bool                    speculated            = false;
	};

	// A compute pipeline created off the GPU thread (a worker's module-compile job, or the
	// enqueue-time scan) and adopted on the GPU thread. Workers cannot touch the owner maps,
	// so the result is published here and moved in by PrepareComputePipeline.
	struct SpecCompute {
		std::atomic<bool>       done {false};
		vk::PipelineLayout      pipeline_layout       = nullptr;
		vk::Pipeline            pipeline              = nullptr;
		vk::DescriptorSetLayout descriptor_set_layout = nullptr;
		vk::ShaderStageFlags    push_stages           = {};
		bool                    uses_push_descriptors = false;
		bool                    uses_image_heap       = false;
	};

	// Reads the shaders and registers bound in `command` into the state's shader stages.
	void GetGraphicsPrograms(const CommandBuffer& command, DrawRenderState& state);
	// The same derivation as GetGraphicsPrograms, over the register state alone. Prefetch
	// replays a shadow command processor's registers through this, so the generated params,
	// ProgramKeys and specializations are identical to the executing draw's.
	void BuildGraphicsPrograms(const HW::Context& ctx, const HW::UserConfig& user_config,
	                           const HW::Shader& shaders, DrawRenderState& state);
	// Null skips the dispatch.
	const ShaderModule* GetComputeProgram(const HW::ComputeShaderInfo& regs,
	                                      ShaderComputeInputInfo&      input_info);
	// Advisory enqueue-time prefetch: derives the same params/key GetComputeProgram would
	// for this register state and posts its compile job on the speculative lane. Never
	// blocks, never suspends, and reads guest memory only to seed the same translation the
	// execution path will use. A packet whose shader/state cannot be staged is ignored.
	void PrefetchCompute(const HW::ComputeShaderInfo& regs, ShaderComputeInputInfo input_info);
	// Posts the driver pipeline creation for an already-compiled compute module. The ring then
	// finds the pipeline ready instead of halting on a several-second driver compile; several
	// such creations run in parallel. priority is false for a pipeline chained from a module
	// compile a dispatch is waiting on: it must not jump ahead of other queued module jobs.
	void SpeculateComputePipeline(const ShaderModule& module, bool priority = true);
	// Graphics counterpart: builds the draw's stages from the shadow register state and posts
	// their module compiles on the speculative lane. `indirect_offsets`/`indirect_draw` mirror
	// the draw's DrawRenderState; a state that disagrees with execution only seeds unused
	// modules, it is never adopted for a different key.
	void PrefetchGraphics(const HW::Context& ctx, const HW::UserConfig& user_config,
	                      const HW::Shader& shaders, ShaderIndirectOffsets indirect_offsets,
	                      bool indirect_draw);

	Pipeline& GetGraphicsPipeline(const CommandBuffer& command, const DrawRenderState& state,
	                              const DrawTargets& targets);
	Pipeline& GetComputePipeline(const ShaderComputeInputInfo& input_info);
	// True when the pipeline is ready in the cache. False after an asynchronous compile job
	// was posted and the submitting ring suspended on it: the ring re-executes until the
	// job finishes. Callers must skip the draw or dispatch without recording anything.
	bool PrepareGraphicsPipeline(const CommandBuffer& command, const DrawRenderState& state,
	                             const DrawTargets& targets);
	bool PrepareComputePipeline(const ShaderComputeInputInfo& input_info);

private:
	friend struct PipelineCacheTestAccess;

	struct Program {
		std::unique_ptr<ShaderRecompiler::ShaderSource> call_source;
		ShaderRecompiler::IR::ResourcePlan           resource_plan;
		ShaderRecompiler::IR::ResourceSnapshot       resources;
		ShaderRecompiler::IR::ResourceSpecialization specialization;
		std::vector<ShaderModule>                    modules;
		bool                                         skip_dispatch = false;

		[[nodiscard]] std::span<const uint32_t> FunctionCode() const;
		bool RefreshCallSource(const ShaderRecompiler::IR::SrtRuntime& runtime);
		template <bool HasCalls>
		ShaderModule* FindModule(const ShaderRecompiler::IR::SrtRuntime& runtime,
		                         ShaderRecompiler::IR::PushData::Window  push_data);
		// Matches a module against the already-materialized snapshot, without re-reading
		// guest memory: the async-module retry runs on the GPU thread, where a
		// materialization fault can deadlock the fault handler's readback path.
		[[nodiscard]] ShaderModule* FindMaterializedModule(
		    ShaderRecompiler::IR::PushData::Window push_data);
	};

	// Programs are compiled per stage with what pipeline creation needs from them besides
	// the key.
	struct PendingModule {
		std::atomic<bool> failed        = false;
		// A call source cannot translate on the worker: the GPU thread retries inline.
		std::atomic<bool> needs_runtime = false;
		std::atomic<bool> done          = false;
		// True when posted by the enqueue-time prefetch scan. Its runtime snapshot predates
		// the executing draw, so its materialized descriptors must never be bound as-is:
		// the executing ring discards it and derives its own exact job instead.
		std::atomic<bool> speculative   = false;
		std::atomic<bool> unstable      = false;
		// A compute dispatch (prefetch scan or executing ring) is waiting for this module.
		// The worker chains its driver pipeline creation as soon as the module exists, so the
		// pipeline compile overlaps the ring's retry instead of following it serially.
		std::atomic<bool> wants_compute_pipeline = false;
		// 0 = queued, 1 = running on the worker, 2 = finished (done may still be false).
		std::atomic<uint32_t> state     = 0;
		// AsyncCompiler job id, so a retry can boost this exact job to the queue front.
		std::atomic<uint64_t> job_id    = 0;
		std::shared_ptr<ShaderAttribution> attribution;
		Program           program;
	};

	struct ProgramKey {
		ShaderType            stage           = ShaderType::Unknown;
		uint64_t              hash            = 0;
		uint32_t              user_data_count = 0;
		std::vector<uint32_t> static_state;

		bool operator==(const ProgramKey&) const = default;
	};

	// Variants of one source share a bucket; ProgramKey equality compares the state.
	struct ProgramKeyHash {
		std::size_t operator()(const ProgramKey& key) const { return key.hash; }
	};

	struct GraphicsPipelineKeyHash {
		std::size_t operator()(const GraphicsPipelineKey& key) const;
	};

	using ModuleMap = std::unordered_map<uint64_t, const ShaderModule*>;

	GraphicContext&                        m_graphics;
	ShaderRecompiler::IR::ImageHeapSource* m_image_heap;
	std::unordered_map<ProgramKey, Program, ProgramKeyHash> m_program_cache;
	// Modules compiled per stage. Atomic: module compiles also run on the async compiler.
	std::array<std::atomic<uint32_t>, static_cast<size_t>(ShaderType::TessellationEvaluation) + 1>
	                                                                 m_compiled {};
	ProgramKey                             m_lookup_key;
	vk::PipelineCache             m_driver_cache = nullptr;
	std::filesystem::path         m_driver_cache_path;
	std::chrono::steady_clock::time_point m_next_driver_cache_save;
	bool                          m_driver_cache_dirty = false;
	// True when the loaded .bin supplied usable entries. WarmUp writes the cache right away
	// in the opposite case: the module store just rebuilt every pipeline, and a force-killed
	// run must still leave them for the next run.
	bool                          m_driver_cache_loaded = false;
	// Async compile workers create driver pipelines into a private cache reused across all
	// of that worker's jobs, so vkCreate*Pipelines never serializes on the shared cache.
	// Only vkMergePipelineCaches at Save() brings them together (one entry per pipeline,
	// unlike the per-job merges that grew the cache past a hundred megabytes).
	std::mutex                                             m_worker_cache_mutex;
	std::unordered_map<std::thread::id, vk::PipelineCache> m_worker_caches;
	std::unordered_map<GraphicsPipelineKey, Pipeline, GraphicsPipelineKeyHash> m_graphics_pipelines;
	std::unordered_map<uint64_t, Pipeline>                                     m_compute_pipelines;
	std::unordered_map<uint64_t, ShaderTessellationInputInfo>                  m_tess_layouts;
	// Posted compile jobs, so a retry can tell a still-running job from a fresh miss.
	std::unordered_map<GraphicsPipelineKey, std::shared_ptr<std::atomic<bool>>,
	                   GraphicsPipelineKeyHash>
	                                                             m_pending_graphics;
	std::unordered_map<uint64_t, std::shared_ptr<std::atomic<bool>>> m_pending_compute;
	// Speculative compute pipelines in flight (guarded by m_spec_compute_mutex because a
	// worker's module job posts them). m_compute_pipelines itself stays owner-thread-only.
	std::mutex                                                     m_spec_compute_mutex;
	std::unordered_map<uint64_t, std::shared_ptr<SpecCompute>>     m_spec_compute;
	std::unordered_set<uint64_t>                                   m_spec_compute_posted;
	// Posted module-compile jobs: the requesting ring suspends and retries until the
	// slot completes, so the long translation and driver module creation run off the
	// recording thread (see PendingModule).
	std::unordered_map<ProgramKey, std::shared_ptr<PendingModule>, ProgramKeyHash>
	    m_pending_modules;
	// Recording-thread probe: the last GetProgram miss was a still-pending async compile
	// (not a skip), so its callers must not report a dispatch skip.
	bool m_last_module_pending = false;
	// Set while the enqueue-time prefetch scan derives inputs on the GPU thread: a cache
	// miss posts its job on the speculative lane and returns instead of waiting inline.
	bool m_prefetching = false;
	// Records everything first created if a shader store is open, and writes the driver cache.
	ShaderStoreWriter m_store;
	// Store frames decode and validate in parallel during WarmUp; only owner-map adoption is locked.
	std::mutex m_warmup_mutex;
	// Declared last so its jobs (which reference the maps above) finish before they die.
	AsyncCompiler m_async_compiler;

	// The exact key GetGraphicsPipeline would build for this draw.
	[[nodiscard]] GraphicsPipelineKey MakeGraphicsPipelineKey(const HW::Context&      registers,
	                                                           const HW::UserConfig&  user_config,
	                                                           const DrawRenderState& state,
	                                                           const DrawTargets&     targets);
	// Enqueue-time speculation: when the shadow state already has every stage module, derive
	// the same DrawTargets formats the executing draw will resolve and post the pipeline
	// creation on the speculative lane. The executing draw later adopts it by key; a state
	// that disagrees only creates a pipeline for a key no draw asks for.
	void SpeculateGraphicsPipeline(const HW::Context& registers, const HW::UserConfig& user_config,
	                               const DrawRenderState& state);

	template <typename InputInfo>
	const ShaderModule* GetProgram(const ShaderParams& params, InputInfo& input_info,
	                               ShaderRecompiler::IR::PushData::Window& push_data);
	ShaderModule& CompileModule(Program& program, const ProgramKey& key,
	                            ShaderRecompiler::CompileOptions       options,
	                            ShaderRecompiler::TranslateResult      translated,
	                            ShaderRecompiler::IR::PushData::Window push_data);
	void InitializeDriverCache();
	// Marks the driver cache changed and, once per interval, has the store thread write it.
	void CheckpointDriverCache();
	void WriteDriverCache() const;
	// The calling async worker's persistent private driver cache (created on first use).
	vk::PipelineCache WorkerPipelineCache();
	// Called by an async job after creating a pipeline. At a bounded interval, merges this
	// worker's private cache into the shared cache so a force-killed run (the harness always
	// kills at the timeout) still persists most of its driver compiles for the next run.
	void NoteWorkerPipelineCreated();
	// Called after the async compiler is finished: merges every worker cache into the shared
	// cache and releases them. Takes DriverCacheMutex for the merge only.
	void MergeWorkerPipelineCaches();

	// pipelineSerialization.cpp
	void WarmUp(const std::filesystem::path& path);
	bool LoadRecord(std::span<const uint8_t>& records);
	void StoreModule(const ProgramKey& key, const Program& program, const ShaderModule& module,
	                 const std::vector<uint32_t>& spirv);
	void StorePipeline(const GraphicsPipelineKey& key);
	void StoreLayout(uint64_t key, const ShaderTessellationInputInfo& layout);
	// Every module by id, with id 0 naming an absent stage.
	[[nodiscard]] ModuleMap MapModules() const;
	// False when a stage id of the key is not in `modules`.
	bool CreateGraphicsPipeline(Pipeline& pipeline, const GraphicsPipelineKey& key,
	                            const ModuleMap& modules, bool private_cache);
};

// The shader store of the running title; empty unless --shader-cache is on in a Release build
// without debug dumps, which change the SPIR-V.
std::filesystem::path ShaderStorePath();
// Host capabilities that change the emitted SPIR-V.
ShaderRecompiler::Spirv::Profile SpirvProfile(const GraphicContext& graphics);

// Stages are indexed like GraphicsPipelineKey::stage_ids.
// Serializes every driver-cache use: pipeline caches are externally synchronized, and
// creations now run on the async compiler while the store thread saves the cache.
std::mutex& DriverCacheMutex();

// Count of module and pipeline compilations, watched by the stall watchdog: flips
// continuing while this stays flat means the game's loading pipeline is stalled.
[[nodiscard]] uint64_t PipelineCompileCount();
// Dispatch/draw skips recorded because a program, module or pipeline was missing (budget
// fallback, materialization or compile failure). Deep runs must keep this at zero: a skip
// leaves the GPU-visible state a pass would have produced unproduced.
[[nodiscard]] uint64_t PipelineSkipCount();
void                    PipelineNoteSkip();
enum class CorrectnessFailure : uint32_t {
	SemanticFallback,
	SpecializationCap,
	InvalidDescriptor,
	InvalidVertexBinding,
	InvalidIndirectDimensions,
	DependencyTimeout,
	Count,
};
void                   PipelineNoteCorrectnessFailure(CorrectnessFailure failure);
[[nodiscard]] uint64_t PipelineCorrectnessFailureCount(CorrectnessFailure failure);
// cache_is_shared: the caller passes the process-wide driver pipeline cache, whose host
// access Vulkan requires to be externally synchronized. An asynchronous worker instead
// passes its own scratch cache (false), so driver compilations run in parallel and one
// slow shader cannot serialize every other pipeline creation. The scratch cache is private
// to that creation and released with it (see MergeScratchPipelineCache).
void CreatePipelineInternal(GraphicContext& graphics, PipelineCache::Pipeline& pipeline,
                            const GraphicsPipelineKey&                 key,
                            const std::array<const ShaderModule*, 4>& stages,
                            vk::PipelineCache driver_cache, bool cache_is_shared = true);
void CreatePipelineInternal(GraphicContext& graphics, PipelineCache::Pipeline& pipeline,
                            const ShaderModule& module, vk::PipelineCache driver_cache,
                            bool cache_is_shared = true);

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINECACHE_H_
