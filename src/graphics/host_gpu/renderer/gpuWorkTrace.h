#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_GPUWORKTRACE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_GPUWORKTRACE_H_

// GPU work ring for hang forensics. A Vulkan device lost that is really a display-driver
// TDR leaves no validation message; the only evidence is which command buffer never
// completed. The recording thread appends a compact record per dispatch/draw and per
// queue submission (a boundary marker carrying the timeline tick). When a timeline wait
// fails, DumpSubmission names the work of the first unsignaled submission.
//
// Disabled unless KYTY_GPU_WORK_TRACE is set, so normal runs pay nothing.

#include "common/common.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fmt/format.h>
#include <mutex>
#include <string>
#include <vector>

namespace Libs::Graphics::GpuWorkTrace {

enum class Kind : uint32_t {
	Submission       = 1, // a = queue id, tick = x
	Dispatch         = 2, // key = program id, x/y/z = groups
	DispatchIndirect = 3,
	Draw             = 4, // key = vs id, a = topology, x = ps id, y = counts
	DrawIndirect     = 5,
	Meta             = 6,
};

struct Record {
	uint64_t seq      = 0;
	uint64_t stamp_ns = 0;
	uint32_t kind     = 0;
	uint32_t a        = 0;
	uint64_t key      = 0;
	uint64_t x        = 0;
	uint64_t y        = 0;
	uint64_t z        = 0;
};

inline constexpr size_t Capacity = 8192;
inline std::array<Record, Capacity> g_records {};
inline std::atomic<uint64_t>        g_seq {0};
inline std::mutex                   g_mutex;

inline bool Enabled() {
	static const bool enabled = std::getenv("KYTY_GPU_WORK_TRACE") != nullptr;
	return enabled;
}

inline uint64_t NowNs() {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
	    std::chrono::steady_clock::now().time_since_epoch()).count());
}

inline void Add(uint32_t kind, uint32_t a, uint64_t key, uint64_t x = 0, uint64_t y = 0,
                uint64_t z = 0) {
	if (!Enabled()) {
		return;
	}
	const auto seq = g_seq.fetch_add(1, std::memory_order_relaxed);
	std::lock_guard lock(g_mutex);
	g_records[seq % Capacity] = Record {.seq = seq, .stamp_ns = NowNs(), .kind = kind,
	                                   .a = a, .key = key, .x = x, .y = y, .z = z};
}

inline const char* KindName(uint32_t kind) {
	switch (static_cast<Kind>(kind)) {
		case Kind::Submission: return "SUBMIT";
		case Kind::Dispatch: return "DISPATCH";
		case Kind::DispatchIndirect: return "DISPATCH_INDIRECT";
		case Kind::Draw: return "DRAW";
		case Kind::DrawIndirect: return "DRAW_INDIRECT";
		case Kind::Meta: return "META";
	}
	return "?";
}

inline const char* TopologyName(uint32_t topology) {
	switch (topology) {
		case 0: return "point";
		case 1: return "line";
		case 2: return "line_strip";
		case 3: return "triangle";
		case 4: return "triangle_strip";
		case 5: return "patch";
		default: return "?";
	}
}

// Copies the live ring in sequence order.
inline std::vector<Record> Snapshot() {
	std::vector<Record> out;
	const auto          end   = g_seq.load(std::memory_order_acquire);
	const auto          begin = end > Capacity ? end - Capacity : 0;
	std::lock_guard     lock(g_mutex);
	out.reserve(static_cast<size_t>(end - begin));
	for (uint64_t seq = begin; seq < end; seq++) {
		const auto& record = g_records[seq % Capacity];
		if (record.seq == seq) {
			out.push_back(record);
		}
	}
	return out;
}

// The work recorded for timeline tick `tick`: records after the marker of tick-1 up to and
// including the marker of `tick`. Falls back to the ring tail when tick has not been
// recorded (the GPU thread is ahead of or behind the failure point).
inline std::string DumpSubmission(uint64_t tick, size_t max_records = 192) {
	const auto records = Snapshot();
	if (records.empty()) {
		return "no records";
	}
	size_t begin = records.size() > max_records ? records.size() - max_records : 0;
	bool   found = false;
	for (size_t i = 0; i < records.size(); i++) {
		if (records[i].kind == static_cast<uint32_t>(Kind::Submission) &&
		    records[i].x == tick) {
			begin = i;
			found = true;
			break;
		}
	}
	if (found) {
		// Walk back to the previous submission marker: those are this tick's work items.
		while (begin > 0) {
			begin--;
			if (records[begin].kind == static_cast<uint32_t>(Kind::Submission)) {
				begin++;
				break;
			}
		}
	}
	std::string out;
	uint64_t    first_ns = records[begin].stamp_ns;
	size_t      count    = 0;
	for (size_t i = begin; i < records.size() && count < max_records; i++, count++) {
		const auto& r = records[i];
		const auto  ms = (r.stamp_ns - first_ns) / 1000000ull;
		if (r.kind == static_cast<uint32_t>(Kind::Submission)) {
			out += fmt::format("  +{}ms SUBMIT queue={} tick={}\n", ms, r.a, r.x);
		} else if (r.kind == static_cast<uint32_t>(Kind::Dispatch) ||
		           r.kind == static_cast<uint32_t>(Kind::DispatchIndirect)) {
			out += fmt::format("  +{}ms {} program=0x{:016x} groups={}x{}x{}\n", ms,
			                   KindName(r.kind), r.key, r.x, r.y, r.z);
		} else if (r.kind == static_cast<uint32_t>(Kind::Draw) ||
		           r.kind == static_cast<uint32_t>(Kind::DrawIndirect)) {
			out += fmt::format("  +{}ms {} vs=0x{:016x} ps=0x{:016x} topo={} counts=0x{:016x}\n",
			                   ms, KindName(r.kind), r.key, r.x,
			                   TopologyName(r.a), r.y);
		} else {
			out += fmt::format("  +{}ms {} a={} key=0x{:016x}\n", ms, KindName(r.kind), r.a,
			                   r.key);
		}
	}
	if (!found) {
		out += fmt::format("  (tick {} not found in ring; ring holds {} records)\n", tick,
		                   records.size());
	}
	return out;
}

} // namespace Libs::Graphics::GpuWorkTrace

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_GPUWORKTRACE_H_
