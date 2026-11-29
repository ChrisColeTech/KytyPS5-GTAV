#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"

#include "common/logging/log.h"
#include "common/parallelFor.h"
#include "common/stringUtils.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/Serialize.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <fmt/format.h>
#include <ranges>
#include <spirv-tools/libspirv.hpp>
#include <thread>
#include <xxhash.h>
#include <zstd.h>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

// The shader store: a header, then zstd-compressed records of everything a run created first.
// Records are only appended, so a store cut short by a crash keeps every complete record.
namespace Libs::Graphics {

namespace {

using ShaderRecompiler::IR::IoAll;
using ShaderRecompiler::IR::Reader;
using ShaderRecompiler::IR::Writer;

enum class Record : uint8_t { Module, GraphicsPipeline, TessellationLayout };

constexpr size_t RestoreThreads = 4;

// Precedes each record's zstd frame.
struct Frame {
	uint32_t compressed_size = 0;
	uint32_t raw_size        = 0;
	uint64_t checksum        = 0; // XXH3 of the compressed bytes.
};

// Changes with every build, so records never meet code that encodes them differently. Zero when
// the executable cannot be found.
uint64_t BuildStamp() {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	std::array<wchar_t, 32768> name {};
	GetModuleFileNameW(nullptr, name.data(), static_cast<DWORD>(name.size()));
	const std::filesystem::path path = name.data();
#elif defined(__APPLE__)
	std::array<char, 4096> name {};
	auto size = static_cast<uint32_t>(name.size());
	_NSGetExecutablePath(name.data(), &size);
	const std::filesystem::path path = name.data();
#else
	const std::filesystem::path path = "/proc/self/exe";
#endif
	std::error_code error;
	const auto      time = std::filesystem::last_write_time(path, error).time_since_epoch().count();
	return error ? 0 : static_cast<uint64_t>(time);
}

// What every record depends on besides its own fields; empty when the build is unknown.
std::vector<uint8_t> StoreHeader(const GraphicContext& graphics) {
	constexpr uint64_t StoreMagic = 0x45524f5453594b4bull; // "KYSTORE"
	constexpr uint32_t StoreSchema = 3;
	const auto stamp = BuildStamp();
	if (stamp == 0) {
		return {};
	}
	Writer header;
	const auto& properties = graphics.GetPhysicalDeviceProperties();
	IoAll(header, StoreMagic, StoreSchema, stamp, SpirvProfile(graphics), properties.vendorID,
	      properties.deviceID, properties.driverVersion, properties.apiVersion,
	      properties.limits.maxComputeSharedMemorySize,
	      properties.limits.maxComputeWorkGroupInvocations,
	      properties.limits.maxStorageBufferRange);
	header.Raw(properties.pipelineCacheUUID, VK_UUID_SIZE);
	return std::move(header.bytes);
}

// Record fields, shared by writing and reading.
template <class S, class Key> void IoKey(S& io, Key& key) {
	auto& [stage, hash, user_data_count, static_state] = key;
	IoAll(io, stage, hash, user_data_count, static_state);
}

template <class S, class Module> void IoModule(S& io, Module& stage) {
	// The handle comes from the SPIR-V; stored programs have no function code.
	auto& [id, handle, info, specialization, function_code, rect_parameters, mesh_task, shader_hash] = stage;
	IoAll(io, id, info, specialization, rect_parameters, mesh_task, shader_hash);
}

} // namespace

void ShaderStoreWriter::Open(const std::filesystem::path& path, std::span<const uint8_t> header,
                             uint64_t kept) {
	Common::File::CreateDirectories(path.parent_path());
	if (kept == 0) {
		if (m_file.Create(path)) {
			m_file.Write(header.data(), static_cast<uint32_t>(header.size()));
		}
	} else if (m_file.Open(path, Common::File::Mode::ReadWrite)) {
		m_file.Truncate(kept);
		m_file.Seek(kept);
	}
}

ShaderStoreWriter::ShaderStoreWriter() {
	m_thread = std::jthread([this](std::stop_token stop) {
		std::unique_lock lock(m_mutex);
		// Once stop is requested the wait returns false only when the queue is empty.
		while (m_ready.wait(lock, stop, [this] { return !m_jobs.empty(); })) {
			const auto job = std::move(m_jobs.front());
			m_jobs.pop();
			lock.unlock();
			job();
			lock.lock();
		}
	});
}

void ShaderStoreWriter::Append(std::vector<uint8_t>&& record) {
	Post([this, record = std::move(record)] {
		std::vector<uint8_t> bytes(sizeof(Frame) + ZSTD_compressBound(record.size()));
		const auto size = ZSTD_compress(bytes.data() + sizeof(Frame), bytes.size() - sizeof(Frame),
		                                record.data(), record.size(), 3);
		EXIT_IF(ZSTD_isError(size));
		const Frame frame {.compressed_size = static_cast<uint32_t>(size),
		                   .raw_size        = static_cast<uint32_t>(record.size()),
		                   .checksum        = XXH3_64bits(bytes.data() + sizeof(Frame), size)};
		std::memcpy(bytes.data(), &frame, sizeof(frame));
		// A failed write leaves a partial record; the next run drops it and everything after it.
		m_file.Write(bytes.data(), static_cast<uint32_t>(sizeof(Frame) + size));
	});
}

void ShaderStoreWriter::Post(Common::UniqueFunction<void>&& job) {
	{
		std::scoped_lock lock(m_mutex);
		m_jobs.push(std::move(job));
	}
	m_ready.notify_one();
}

void PipelineCache::WarmUp(const std::filesystem::path& path) {
	if (path.empty()) {
		return;
	}
	const auto header = StoreHeader(m_graphics);
	if (header.empty()) {
		return;
	}
	const auto           start = std::chrono::steady_clock::now();
	std::vector<uint8_t> bytes;
	if (Common::File file;
	    Common::File::IsFileExisting(path) && file.Open(path, Common::File::Mode::Read)) {
		bytes.resize(file.Size());
		uint32_t read = 0;
		file.Read(bytes.data(), static_cast<uint32_t>(bytes.size()), &read);
		bytes.resize(read);
	}
	Log::WriteToConsoleAndLog(fmt::format(
	    "Shader cache: compiling shaders and pipelines from {} ({:.1f} MB) with {} threads\n",
	    Common::PathToString(path), static_cast<double>(bytes.size()) / 1'000'000.0,
	    std::min(Common::ParallelThreads(), RestoreThreads)));
	auto       records = std::span<const uint8_t>(bytes);
	const bool reusable =
	    records.size() >= header.size() && std::ranges::equal(records.first(header.size()), header);
	if (reusable) {
		records = records.subspan(header.size());
		const auto record_bytes = records.size();
		std::vector<std::span<const uint8_t>> frames;
		auto scan = records;
		while (scan.size() >= sizeof(Frame)) {
			Frame frame;
			std::memcpy(&frame, scan.data(), sizeof(frame));
			if (scan.size() - sizeof(frame) < frame.compressed_size) break;
			const auto size = sizeof(frame) + frame.compressed_size;
			const auto compressed = scan.subspan(sizeof(frame), frame.compressed_size);
			if (XXH3_64bits(compressed.data(), compressed.size()) != frame.checksum ||
			    ZSTD_getFrameContentSize(compressed.data(), compressed.size()) != frame.raw_size) break;
			frames.push_back(scan.first(size));
			scan = scan.subspan(size);
		}
		std::vector<uint8_t> valid(frames.size());
		Common::ParallelFor(frames.size(), [&](size_t index) {
			auto frame = frames[index];
			valid[index] = LoadRecord(frame) && frame.empty();
		}, RestoreThreads);
		size_t kept = 0;
		while (kept < valid.size() && valid[kept] != 0) ++kept;
		size_t kept_bytes = 0;
		for (size_t index = 0; index < kept; ++index) kept_bytes += frames[index].size();
		records = records.subspan(kept_bytes);
		if (!records.empty()) {
			Log::WriteToConsoleAndLog(fmt::format(
			    "Shader cache: damaged tail at byte {} ({} bytes discarded)\n",
			    header.size() + record_bytes - records.size(), records.size()));
		}
	}
	// A damaged record ends the store; the records before it stay.
	m_store.Open(path, header, reusable ? bytes.size() - records.size() : 0);

	const auto modules = MapModules();
	// With no usable .bin every creation is a driver compile: run them on private per-thread
	// caches (merged once below) so twelve workers compile concurrently instead of serializing
	// on the shared cache. With a loaded .bin the creations are cheap cache hits and keeping
	// them on the shared cache avoids copying the multi-megabyte blob into every worker.
	const bool parallel_warmup = !m_driver_cache_loaded;
	std::vector<Common::UniqueFunction<void>> jobs;
	jobs.reserve(m_graphics_pipelines.size() + modules.size());
	if (!m_driver_cache_loaded) {
		for (auto& node: m_graphics_pipelines) {
			jobs.emplace_back([this, &modules, &node, parallel_warmup] {
				CreateGraphicsPipeline(node.second, node.first, modules, parallel_warmup);
			});
		}
	}
	// A compute pipeline depends only on its module.
	for (const auto* module: modules | std::views::values) {
		// A loaded driver cache makes first-use compute creation cheap. Avoid thousands of eager
		// calls for stored modules the guest may not execute during this launch.
		if (m_driver_cache_loaded) break;
		if (module != nullptr && module->info.stage == ShaderType::Compute) {
			jobs.emplace_back([this, module, &pipeline = m_compute_pipelines[module->id],
			                   parallel_warmup] {
				CreatePipelineInternal(m_graphics, pipeline, *module,
				                       parallel_warmup ? WorkerPipelineCache() : m_driver_cache,
				                       !parallel_warmup);
			});
		}
	}
	Common::ParallelFor(jobs.size(), [&](size_t i) { jobs[i](); });
	if (parallel_warmup) {
		MergeWorkerPipelineCaches();
	}
	// A key with a stage missing from the store keeps no pipeline.
	if (!m_driver_cache_loaded) {
		std::erase_if(m_graphics_pipelines,
		              [](const auto& entry) { return entry.second.pipeline == nullptr; });
	}
	if (!m_graphics_pipelines.empty() || !m_compute_pipelines.empty()) {
		if (!m_driver_cache_loaded) {
			// The module store just rebuilt every pipeline and there was no usable .bin.
			// Persist that work immediately: a run that is force-killed during loading (the
			// normal end of a bring-up run) would otherwise lose all of it, and each later
			// run would pay the driver compile again.
			m_driver_cache_dirty     = false;
			m_next_driver_cache_save = std::chrono::steady_clock::now() + std::chrono::minutes {1};
			WriteDriverCache();
			if (m_driver_cache != nullptr) {
				m_driver_cache_loaded = true;
			}
		} else {
			CheckpointDriverCache();
		}
	}
	Log::WriteToConsoleAndLog(fmt::format(
	    "Shader cache: loaded {} programs, {} modules, {} pipelines in {} ms\n",
	    m_program_cache.size(), modules.size() - 1,
	    m_graphics_pipelines.size() + m_compute_pipelines.size(),
	    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
	                                                          start)
	        .count()));
}

bool PipelineCache::LoadRecord(std::span<const uint8_t>& records) {
	static std::atomic<uint64_t> record_index {0};
	const auto index = record_index.fetch_add(1, std::memory_order_relaxed);
	Frame frame;
	if (records.size() < sizeof(frame)) {
		return false;
	}
	std::memcpy(&frame, records.data(), sizeof(frame));
	if (records.size() - sizeof(frame) < frame.compressed_size) {
		return false;
	}
	const auto compressed = records.subspan(sizeof(frame), frame.compressed_size);
	if (XXH3_64bits(compressed.data(), compressed.size()) != frame.checksum ||
	    ZSTD_getFrameContentSize(compressed.data(), compressed.size()) != frame.raw_size) {
		return false;
	}
	std::vector<uint8_t> raw(frame.raw_size);
	if (ZSTD_decompress(raw.data(), raw.size(), compressed.data(), compressed.size()) != raw.size()) {
		return false;
	}
	Reader     reader {raw};
	auto       type     = Record::Module;
	const auto complete = [&] { return reader.ok && reader.bytes.empty(); };
	IoAll(reader, type);
	switch (type) {
		case Record::Module: {
			ProgramKey            key;
			std::vector<uint8_t>  plan;
			ShaderModule          module;
			std::vector<uint32_t> spirv;
			uint64_t              spirv_hash = 0;
			IoKey(reader, key);
			IoAll(reader, plan);
			IoModule(reader, module);
			IoAll(reader, spirv);
			IoAll(reader, spirv_hash);
			if (!complete()) {
				return false;
			}
			const auto loaded_hash = XXH3_64bits(spirv.data(), spirv.size() * sizeof(uint32_t));
			spvtools::SpirvTools validator(SPV_ENV_VULKAN_1_3);
			spvtools::ValidatorOptions validator_options;
			validator_options.SetAllowOffsetTextureOperand(true);
			if (spirv.empty() || loaded_hash != spirv_hash ||
			    !validator.Validate(spirv.data(), spirv.size(), validator_options)) {
				Log::WriteToConsoleAndLog(fmt::format(
				    "Shader cache: rejecting record {} module=0x{:016x} stored_hash=0x{:016x} "
				    "loaded_hash=0x{:016x}\n", index, module.id, spirv_hash, loaded_hash));
				return false;
			}
			Log::WriteToConsoleAndLog(fmt::format(
			    "Shader cache: adopting record {} module=0x{:016x} stage={} spirv_words={} "
			    "spirv_hash=0x{:016x} device={} dispatch={} pcode={} align={} thread={}\n",
			    index, module.id, static_cast<uint32_t>(module.info.stage), spirv.size(), loaded_hash,
			    fmt::ptr(static_cast<VkDevice>(m_graphics.device)),
			    fmt::ptr(reinterpret_cast<const void*>(
			        VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateShaderModule)),
			    fmt::ptr(spirv.data()), reinterpret_cast<uintptr_t>(spirv.data()) & 63u,
			    std::hash<std::thread::id>{}(std::this_thread::get_id())));
			module.module = CompileSPV(spirv, m_graphics.device);
			{
				std::scoped_lock lock(m_warmup_mutex);
				const auto [program, inserted] = m_program_cache.try_emplace(std::move(key));
				if (inserted &&
				    !ShaderRecompiler::IR::LoadResourcePlan(plan, program->second.resource_plan)) {
					m_program_cache.erase(program);
					m_graphics.device.destroyShaderModule(module.module, nullptr);
					return false;
				}
				program->second.modules.push_back(std::move(module));
			}
			break;
		}
		case Record::GraphicsPipeline: {
			GraphicsPipelineKey key;
			reader.Raw(&key, sizeof(key));
			if (!complete()) {
				return false;
			}
			// WarmUp creates the pipeline once every record is loaded.
			{
				std::scoped_lock lock(m_warmup_mutex);
				m_graphics_pipelines.try_emplace(key);
			}
			break;
		}
		case Record::TessellationLayout: {
			uint64_t                    key = 0;
			ShaderTessellationInputInfo layout;
			IoAll(reader, key, layout);
			if (!complete()) {
				return false;
			}
			{
				std::scoped_lock lock(m_warmup_mutex);
				m_tess_layouts.try_emplace(key, layout);
			}
			break;
		}
		default: return false;
	}
	records = records.subspan(sizeof(frame) + compressed.size());
	return true;
}

// Records are encoded here, since programs and modules change later.
void PipelineCache::StoreModule(const ProgramKey& key, const Program& program,
                                const ShaderModule& module, const std::vector<uint32_t>& spirv) {
	if (!m_store) {
		return;
	}
	Writer record;
	IoAll(record, Record::Module);
	IoKey(record, key);
	IoAll(record, ShaderRecompiler::IR::SaveResourcePlan(program.resource_plan));
	IoModule(record, module);
	IoAll(record, spirv);
	IoAll(record, XXH3_64bits(spirv.data(), spirv.size() * sizeof(uint32_t)));
	m_store.Append(std::move(record.bytes));
}

void PipelineCache::StorePipeline(const GraphicsPipelineKey& key) {
	if (!m_store) {
		return;
	}
	Writer record;
	IoAll(record, Record::GraphicsPipeline);
	record.Raw(&key, sizeof(key));
	m_store.Append(std::move(record.bytes));
}

void PipelineCache::StoreLayout(uint64_t key, const ShaderTessellationInputInfo& layout) {
	if (!m_store) {
		return;
	}
	Writer record;
	IoAll(record, Record::TessellationLayout, key, layout);
	m_store.Append(std::move(record.bytes));
}

PipelineCache::ModuleMap PipelineCache::MapModules() const {
	ModuleMap modules {{0, nullptr}};
	for (const auto& program: m_program_cache | std::views::values) {
		for (const auto& module: program.modules) {
			modules.emplace(module.id, &module);
		}
	}
	return modules;
}

bool PipelineCache::CreateGraphicsPipeline(Pipeline& pipeline, const GraphicsPipelineKey& key,
                                           const ModuleMap& modules, bool private_cache) {
	std::array<const ShaderModule*, 4> stages {};
	for (size_t i = 0; i < stages.size(); i++) {
		const auto found = modules.find(key.stage_ids[i]);
		if (found == modules.end()) {
			return false;
		}
		stages[i] = found->second;
	}
	CreatePipelineInternal(m_graphics, pipeline, key, stages,
	                       private_cache ? WorkerPipelineCache() : m_driver_cache, !private_cache);
	return true;
}

} // namespace Libs::Graphics
