#include "graphics/shader/recompiler/backend/spirv/SpirvEmitter.h"

#include "common/assert.h"
#include "common/logging/log.h"
#include "graphics/shader/recompiler/backend/spirv/spirvEmitterInternal.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"

#include <cstdio>
#include <cstdlib>

namespace Libs::Graphics::ShaderRecompiler::Spirv {

namespace {

[[noreturn]] void Fail(const IR::Program& program, const char* reason) {
	EXIT("SPIR-V validation failed: hash=0x%016" PRIx64 " stage=%u reason=%s\n",
	     program.shader_hash, static_cast<unsigned>(program.stage), reason);
	std::abort();
}

// True when the program observes a result across the whole guest wave, so the two-halved
// wave64 emulation is required. A subgroup mask/vote/shuffle/reduction, a read of the wave
// lane id, or a DPP/DS swizzle does; plain per-lane work (including ordinary LDS and
// workgroup barriers) does not, because every guest lane maps to one host invocation.
bool ProgramNeedsWave64(const IR::Program& program) {
	const auto& info = program.info;
	return info.subgroup_barrier || info.subgroup_ballot || info.subgroup_vote ||
	       info.subgroup_shuffle || info.subgroup_arithmetic ||
	       info.subgroup_local_invocation_id || info.uses_swizzle;
}

} // namespace

std::vector<uint32_t> EmitProgram(IR::Program& program, ShaderStageInputInfo input_info,
                                  IR::PushData::Window push_data, const Profile& profile,
                                  bool emit_debug_info) {
	using namespace Emitter;

	if (!program.srt_plan_complete || !program.resource_tracking_complete ||
	    !program.shader_info_complete) {
		Fail(program, "SPIR-V emitter requires a fully planned native shader program");
	}
	IR::ValidateProgram(program);
	program.bindings = {};
	EmitterState state(program, input_info, profile);
	state.push_data = push_data;
	if (emit_debug_info) {
		char name[64];
		std::snprintf(name, sizeof(name), "rdna2-%016" PRIx64 "-block-byte-pc-plus-one",
		              program.shader_hash);
		state.debug_source = state.builder.AddString(name);
		state.builder.EnableNames();
	}
	const auto* workgroup = ShaderWorkgroupInput(program.stage, input_info);
	// A request for a single lane is advisory: the ShaderInfo above has the final say, so a
	// caller that mispredicts only costs the smaller program, never correctness.
	const bool single_lane =
	    workgroup != nullptr && workgroup->wave64_single_lane && !ProgramNeedsWave64(program);
	state.lane_count =
	    workgroup != nullptr && program.wave_size == 64u && workgroup->host_subgroup_size == 32u &&
	            !single_lane
	        ? 2u
	        : 1u;
	DefineModule(state);
	EmitProgram(state);
	state.builder.AddEntryPoint(ExecutionModelForStage(state.program.stage), state.main_func,
	                            "main", state.interface_variables);

	auto spirv = state.builder.Build();
	static const bool wave_stats = std::getenv("KYTY_WAVE64_STATS") != nullptr;
	if (wave_stats && workgroup != nullptr && program.wave_size == 64u) {
		LOGF("WAVE64LANE: hash=0x%016" PRIx64 " stage=%u host_subgroup=%u lane_count=%u"
		     " cross_lane=%d words=%zu\n",
		     program.shader_hash, static_cast<unsigned>(program.stage),
		     workgroup->host_subgroup_size, state.lane_count,
		     static_cast<int>(ProgramNeedsWave64(program)), spirv.size());
	}
	return spirv;
}

} // namespace Libs::Graphics::ShaderRecompiler::Spirv
