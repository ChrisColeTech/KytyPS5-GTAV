#include "loader/runtimeLinker.h"

#include "common/assert.h"
#include "common/common.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/fpEnv.h"
#include "common/hostException.h"
#include "common/logging/log.h"
#include "common/platform/sysDbg.h"
#include "common/profiler.h"
#include "common/singleton.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "common/timer.h"
#include "common/virtualMemory.h"
#include "graphics/host_gpu/pageManager.h"
#include "graphics/shader/recompiler/ir/passes/SrtWalker.h"
#include "kernel/eventFlag.h"
#include "kernel/fileSystem.h"
#include "kernel/memory.h"
#include "kernel/pthread.h"
#include "loader/elf.h"
#include "loader/faultDiagnostics.h"
#include "loader/gamePatch.h"
#include "loader/guestInstructionPatcher.h"
#include "loader/guestTransitionRing.h"
#include "loader/systemContent.h"
#include "loader/symbolDatabase.h"
#include "loader/x64InstructionEmulator.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fmt/format.h>
#include <magic_enum.hpp>
#include <memory>
#include <thread>
#include <vector>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#include <windows.h>
#else
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#elif KYTY_PLATFORM == KYTY_PLATFORM_LINUX
#include <asm/prctl.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
#endif
#endif

namespace Libs::LibKernel {
void SetProgName(const std::string& name);
} // namespace Libs::LibKernel

namespace Loader {

namespace {

// GTA VI (PPSA38500) runs a progress watchdog on its own thread (entry 0x90847c190) that
// fatals after 30 one-second checks of a render heartbeat without a change. A cold host
// shader or pipeline compilation can exceed that, which is an emulator property, not a guest
// defect. Widen the count while the module is still writable, matching the instructions
// inside the watchdog body only so a different eboot is untouched.
constexpr uint64_t Gta6WatchdogBegin = 0x90847c190ull;
constexpr uint64_t Gta6WatchdogEnd   = 0x90847c5a0ull;

uint32_t Gta6WatchdogTolerance() {
	static const uint32_t tolerance = [] {
		const char* text = std::getenv("KYTY_GTA6_WATCHDOG_COUNT");
		if (text != nullptr) {
			const auto value = std::strtoul(text, nullptr, 10);
			return static_cast<uint32_t>(value);
		}
		return 300u;
	}();
	return tolerance;
}

bool IsGta6() {
	static const bool gta6 = [] {
		std::string title_id;
		return SystemContentParamSfoGetString("TITLE_ID", &title_id) && title_id == "PPSA38500";
	}();
	return gta6;
}

void WidenGta6WatchdogTolerance(uint64_t segment_addr, uint64_t segment_size) {
	const auto tolerance = Gta6WatchdogTolerance();
	if (!IsGta6() || tolerance <= 0x1e) {
		return;
	}
	const auto begin = std::max(segment_addr, Gta6WatchdogBegin);
	const auto end   = std::min(segment_addr + segment_size, Gta6WatchdogEnd);
	if (begin >= end) {
		return;
	}
	// mov r13d, 0x1e / mov r15d, 0x1e: 41 BD / 41 BF followed by imm32.
	for (auto address = begin; address + 6u <= end; ++address) {
		auto* code = reinterpret_cast<uint8_t*>(address);
		if (code[0] == 0x41 && (code[1] == 0xBD || code[1] == 0xBF) && code[2] == 0x1e &&
		    code[3] == 0x00 && code[4] == 0x00 && code[5] == 0x00) {
			uint32_t value = tolerance;
			std::memcpy(code + 2, &value, sizeof(value));
			LOGF("GTA VI watchdog: progress count widened to %u at 0x%016" PRIx64 "\n", tolerance,
			     address);
		}
	}
}

// GTA VI idle-transition instrumentation (KYTY_GTA6_TRANSITION_RING): the six heartbeat stores
// `mov [heartbeat], rax` become calls to thunks that append one ring record and then perform
// the original store with rax, preserving every register and the flags. The thunks live in one
// runtime page next to the image so each site reaches its thunk with a rel32 call.
constexpr uint64_t Gta6HeartbeatThunkPageAddress = 0x0000000910000000ull;
constexpr uint64_t Gta6HeartbeatThunkPageSize    = 0x4000;

uint64_t g_gta6_heartbeat_thunk_page = 0;

bool Gta6TransitionRingActive() {
	static const bool active = [] {
		if (!IsGta6() || !TransitionRingEnabled()) {
			return false;
		}
		TransitionRingSetThreadIdSource(&Libs::LibKernel::PthreadGetCurrentUniqueId);
		return true;
	}();
	return active;
}

uint64_t Gta6HeartbeatThunkPage() {
	if (g_gta6_heartbeat_thunk_page != 0) {
		return g_gta6_heartbeat_thunk_page;
	}
	bool reachable = true;
	for (const auto& site: Gta6HeartbeatSites) {
		reachable = reachable && IsWithinCallRel32(site.address + 5, Gta6HeartbeatThunkPageAddress +
		                                                                  (site.id - 1) * TransitionThunkSize);
	}
	if (!reachable) {
		LOGF("GTA VI transition ring: thunk page 0x%016" PRIx64 " is out of rel32 range; "
		     "heartbeat sites are not instrumented\n",
		     Gta6HeartbeatThunkPageAddress);
		return 0;
	}
	const auto page = Libs::LibKernel::Memory::AllocateRuntimeMemory(
	    Gta6HeartbeatThunkPageAddress, Gta6HeartbeatThunkPageSize,
	    Common::VirtualMemory::Mode::ExecuteReadWrite, "gta6_heartbeat_thunks");
	if (page == 0) {
		LOGF("GTA VI transition ring: thunk page allocation failed; heartbeat sites are not "
		     "instrumented\n");
		return 0;
	}
	g_gta6_heartbeat_thunk_page = page;
	return page;
}

void InstallGta6HeartbeatThunks(uint64_t segment_addr, uint64_t segment_size) {
#if defined(_M_X64) || defined(__x86_64__)
	if (!Gta6TransitionRingActive()) {
		return;
	}
	for (const auto& site: Gta6HeartbeatSites) {
		if (site.address < segment_addr ||
		    site.address + TransitionHeartbeatStoreSize > segment_addr + segment_size) {
			continue;
		}
		const auto page = Gta6HeartbeatThunkPage();
		if (page == 0) {
			return;
		}
		const auto thunk = page + (site.id - 1) * TransitionThunkSize;
		auto*      code  = reinterpret_cast<uint8_t*>(site.address);
		if (!IsWithinCallRel32(site.address + 5, thunk)) {
			LOGF("GTA VI transition ring: site %u at 0x%016" PRIx64 " cannot reach thunk "
			     "0x%016" PRIx64 "; skipped\n",
			     site.id, site.address, thunk);
			continue;
		}
		if (!IsHeartbeatStoreAt(code, site.address, Gta6HeartbeatAddress)) {
			LOGF("GTA VI transition ring: site %u at 0x%016" PRIx64
			     " is not the expected heartbeat store; skipped\n",
			     site.id, site.address);
			continue;
		}
		uint8_t thunk_bytes[TransitionThunkSize] {};
		uint8_t call_bytes[TransitionHeartbeatStoreSize] {};
		if (!BuildTransitionThunk(thunk, site.id, Gta6HeartbeatAddress,
		                          reinterpret_cast<uint64_t>(&TransitionRingRecordHeartbeat),
		                          thunk_bytes, sizeof(thunk_bytes)) ||
		    !BuildTransitionSiteCall(site.address, thunk, call_bytes, sizeof(call_bytes))) {
			LOGF("GTA VI transition ring: thunk build failed for site %u; skipped\n", site.id);
			continue;
		}
		std::memcpy(reinterpret_cast<void*>(thunk), thunk_bytes, sizeof(thunk_bytes));
		Common::VirtualMemory::FlushInstructionCache(thunk, sizeof(thunk_bytes));
		std::memcpy(code, call_bytes, sizeof(call_bytes));
		LOGF("GTA VI transition ring: heartbeat site %u at 0x%016" PRIx64 " -> thunk 0x%016" PRIx64
		     "\n",
		     site.id, site.address, thunk);
	}
#endif
}

} // namespace

Program::Program() = default;

Program::~Program() = default;

static uint64_t AlignUp(uint64_t value, uint64_t alignment) {
	return alignment != 0 ? (value + alignment - 1) & ~(alignment - 1) : value;
}

using atexit_func_t = KYTY_SYSV_ABI void (*)();
using entry_func_t  = KYTY_SYSV_ABI void (*)(EntryParams* params, atexit_func_t atexit_func);
using module_ini_fini_func_t = KYTY_SYSV_ABI int (*)(size_t args, const void* argp,
                                                     module_func_t func);

enum class BindType { Unknown, Local, Global, Weak };

struct RelocationInfo {
	bool        resolved   = false;
	BindType    bind       = BindType::Unknown;
	SymbolType  type       = SymbolType::Unknown;
	uint64_t    value      = 0;
	uint64_t    vaddr      = 0;
	uint64_t    base_vaddr = 0;
	std::string name;
	std::string dbg_name;
	bool        bind_self = false;
};

struct StubbedImportRecord {
	uint32_t    index       = 0;
	uint64_t    patch_vaddr = 0;
	uint64_t    thunk_vaddr = 0;
	std::string name;
	SymbolType  type = SymbolType::Unknown;
	BindType    bind = BindType::Unknown;
	std::string program;
};

static std::vector<StubbedImportRecord> g_stubbed_imports;
static std::atomic_uint32_t             g_unresolved_stub_call_log_count {0};
static std::vector<uint64_t>            g_unresolved_stub_thunk_pages;
static uint64_t                         g_unresolved_stub_thunk_offset = 0;
static constexpr uint64_t               UNRESOLVED_STUB_PAGE_SIZE      = 4096;

static KYTY_SYSV_ABI uint64_t UnresolvedImportStub(uint64_t record_id);

static bool PatchGuestMemory64(uint64_t vaddr, uint64_t value) {
	auto* ptr     = reinterpret_cast<uint64_t*>(vaddr);
	bool  changed = (*ptr != value);
	std::memcpy(ptr, &value, sizeof(value));
	return changed;
}

static uint64_t AllocateUnresolvedImportThunk(uint64_t record_id) {
	constexpr uint64_t thunk_size = 34;

	if (g_unresolved_stub_thunk_pages.empty() ||
	    g_unresolved_stub_thunk_offset + thunk_size > UNRESOLVED_STUB_PAGE_SIZE) {
		auto page = Libs::LibKernel::Memory::AllocateRuntimeMemory(
		    0, UNRESOLVED_STUB_PAGE_SIZE, Common::VirtualMemory::Mode::ExecuteReadWrite,
		    "unresolved_import_thunk");
		EXIT_NOT_IMPLEMENTED(page == 0);
		g_unresolved_stub_thunk_pages.push_back(page);
		g_unresolved_stub_thunk_offset = 0;
	}

	auto* code = reinterpret_cast<uint8_t*>(g_unresolved_stub_thunk_pages.back() +
	                                        g_unresolved_stub_thunk_offset);
	g_unresolved_stub_thunk_offset += thunk_size;

	uint8_t bytes[thunk_size] = {
	    0x48, 0x83, 0xec, 0x08,               // sub rsp, 8
	    0x48, 0xbf, 0, 0, 0, 0, 0, 0, 0, 0, // mov rdi, record_id
	    0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, // mov rax, UnresolvedImportStub
	    0xff, 0xd0,                           // call rax
	    0x48, 0x83, 0xc4, 0x08,               // add rsp, 8
	    0x0f, 0x57, 0xc0,                     // xorps xmm0, xmm0
	    0xc3,                                 // ret
	};
	const auto target = reinterpret_cast<uint64_t>(UnresolvedImportStub);
	std::memcpy(bytes + 6, &record_id, sizeof(record_id));
	std::memcpy(bytes + 16, &target, sizeof(target));
	std::memcpy(code, bytes, sizeof(bytes));
	Common::VirtualMemory::FlushInstructionCache(reinterpret_cast<uint64_t>(code), thunk_size);
	return reinterpret_cast<uint64_t>(code);
}

static uint64_t RegisterStubbedImport(uint32_t index, const Program* program,
                                      const RelocationInfo& ri) {
	for (const auto& record: g_stubbed_imports) {
		if (record.patch_vaddr == ri.vaddr) {
			return record.thunk_vaddr;
		}
	}

	StubbedImportRecord record {};
	record.index       = index;
	record.patch_vaddr = ri.vaddr;
	record.name        = ri.name;
	record.type        = ri.type;
	record.bind        = ri.bind;
	record.program     = Common::PathToString(program->file_name);
	g_stubbed_imports.push_back(record);
	const auto record_id                     = g_stubbed_imports.size() - 1;
	const auto thunk                         = AllocateUnresolvedImportThunk(record_id);
	g_stubbed_imports[record_id].thunk_vaddr = thunk;
	return thunk;
}

static KYTY_SYSV_ABI uint64_t UnresolvedImportStub(uint64_t record_id) {
	Common::DebugCounters::Add(Common::DebugCounters::Counter::UnresolvedImportCalls);
	const auto log_index = g_unresolved_stub_call_log_count.fetch_add(1);
	if (log_index < 1024) {
		if (record_id < g_stubbed_imports.size()) {
			const auto& record = g_stubbed_imports[record_id];
			printf("Unresolved import stub called: %s\n", record.name.c_str());
			LOGF("Unresolved import stub called [%u]: patch_vaddr=0x%016" PRIx64
			     " jmprela_index=%" PRIu32 " symbol=%s type=%s bind=%s program=%s\n",
			     log_index, record.patch_vaddr, record.index, record.name.c_str(),
			     magic_enum::enum_name(record.type), magic_enum::enum_name(record.bind),
			     record.program.c_str());
		} else {
			printf("Unresolved import stub called: <bad-record>\n");
			LOGF("Unresolved import stub called [%u]: record_id=%" PRIu64 " symbol=<bad-record>\n",
			     log_index, record_id);
		}
	}
	return 0;
}

constexpr uint64_t SYSTEM_RESERVED  = 0x800000000u;
constexpr uint64_t CODE_BASE_INCR   = 0x010000000u;
constexpr uint64_t INVALID_OFFSET   = 0x040000000u;
constexpr uint64_t CODE_BASE_OFFSET = 0x100000000u;
constexpr uint64_t INVALID_MEMORY   = SYSTEM_RESERVED + INVALID_OFFSET;

static uint64_t g_desired_base_addr = SYSTEM_RESERVED + CODE_BASE_OFFSET;
static uint64_t g_invalid_memory    = 0;

static Program* g_tls_main_program = nullptr;

static KYTY_SYSV_ABI void RunEntry(uint64_t addr, EntryParams* params, atexit_func_t atexit_func,
                                   void* stack_top) {
#if defined(__x86_64__) || defined(_M_X64)
	auto* func = reinterpret_cast<entry_func_t>(addr);

	if (stack_top != nullptr) {
		const auto aligned_stack_top =
		    reinterpret_cast<uintptr_t>(stack_top) & ~static_cast<uintptr_t>(0x0f);
		const auto guest_rsp = aligned_stack_top - 2u * sizeof(uintptr_t);
		const auto guest_rbp = guest_rsp;

		auto* guest_root_frame = reinterpret_cast<uintptr_t*>(guest_rbp);
		guest_root_frame[0]    = 0;
		guest_root_frame[1]    = 0;

#if defined(__APPLE__)
		// Clang on macOS can allocate plain "r" inputs to r12/r13, which the template
		// clobbers before consuming them. Pin the inputs to registers the SysV guest
		// preserves without changing register allocation on Windows or Linux.
		register entry_func_t func_reg asm("rbx")      = func;
		register uintptr_t    guest_rsp_reg asm("r14") = guest_rsp;
		register uintptr_t    guest_rbp_reg asm("r15") = guest_rbp;
#endif

#if defined(__APPLE__)
		asm volatile(
		    "pushq %%r12\n\t"
		    "pushq %%r13\n\t"
		    "movq %%rsp, %%r12\n\t"
		    "movq %%rbp, %%r13\n\t"
		    "movq %[guest_rsp], %%rsp\n\t"
		    "movq %[guest_rbp], %%rbp\n\t"
		    "callq *%[func]\n\t"
		    "movq %%r13, %%rbp\n\t"
		    "movq %%r12, %%rsp\n\t"
		    "popq %%r13\n\t"
		    "popq %%r12\n\t"
		    :
		    : [func] "r"(func_reg), "D"(params),
		      "S"(atexit_func), [guest_rsp] "r"(guest_rsp_reg), [guest_rbp] "r"(guest_rbp_reg)
		    : "cc", "memory", "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "xmm0", "xmm1", "xmm2",
		      "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12",
		      "xmm13", "xmm14", "xmm15");
#elif KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		// Windows stack probes use the TEB stack limits during the guest stack switch.
		// bounds, which describe the host stack and are invalid while RSP is in guest memory.
		register entry_func_t func_reg asm("rbx")     = func;
		register uintptr_t    guest_rsp_reg asm("r8") = guest_rsp;
		register uintptr_t    guest_rbp_reg asm("r9") = guest_rbp;
		asm volatile("pushq %%r12\n\t"
		             "pushq %%r13\n\t"
		             "pushq %%r14\n\t"
		             "pushq %%r15\n\t"
		             "movq %%gs:0x08, %%r14\n\t"
		             "movq %%gs:0x10, %%r15\n\t"
		             "xorq %%rcx, %%rcx\n\t"
		             "movq %%rcx, %%gs:0x08\n\t"
		             "movq %%rcx, %%gs:0x10\n\t"
		             "movq %%rsp, %%r12\n\t"
		             "movq %%rbp, %%r13\n\t"
		             "movq %[guest_rsp], %%rsp\n\t"
		             "movq %[guest_rbp], %%rbp\n\t"
		             "callq *%[func]\n\t"
		             "movq %%r13, %%rbp\n\t"
		             "movq %%r12, %%rsp\n\t"
		             "movq %%r14, %%gs:0x08\n\t"
		             "movq %%r15, %%gs:0x10\n\t"
		             "popq %%r15\n\t"
		             "popq %%r14\n\t"
		             "popq %%r13\n\t"
		             "popq %%r12\n\t"
		             : [guest_rsp] "+r"(guest_rsp_reg), [guest_rbp] "+r"(guest_rbp_reg)
		             : [func] "r"(func_reg), "D"(params), "S"(atexit_func)
		             : "cc", "memory", "rax", "rcx", "rdx", "r10", "r11", "xmm0", "xmm1", "xmm2",
		               "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11",
		               "xmm12", "xmm13", "xmm14", "xmm15");
#else
		// Clobbers prevent inputs from being allocated to r12/r13.
		asm volatile("movq %%rsp, %%r12\n\t"
		             "movq %%rbp, %%r13\n\t"
		             "movq %[guest_rsp], %%rsp\n\t"
		             "movq %[guest_rbp], %%rbp\n\t"
		             "callq *%[func]\n\t"
		             "movq %%r13, %%rbp\n\t"
		             "movq %%r12, %%rsp\n\t"
		             :
		             : [func] "r"(func), "D"(params),
		               "S"(atexit_func), [guest_rsp] "r"(guest_rsp), [guest_rbp] "r"(guest_rbp)
		             : "cc", "memory", "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "r12", "r13",
		               "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8",
		               "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
#endif
		return;
	}

	uintptr_t guest_root_frame[2] = {};

#if defined(__APPLE__)
	register entry_func_t func_reg asm("rbx")      = func;
	register uintptr_t    guest_rbp_reg asm("r14") = reinterpret_cast<uintptr_t>(guest_root_frame);
#endif

#if defined(__APPLE__) || KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	asm volatile("pushq %%r12\n\t"
	             "pushq %%r13\n\t"
	             "movq %%rbp, %%r12\n\t"
	             "movq %[guest_rbp], %%rbp\n\t"
	             "callq *%[func]\n\t"
	             "movq %%r12, %%rbp\n\t"
	             "popq %%r13\n\t"
	             "popq %%r12\n\t"
	             :
#if defined(__APPLE__)
	             : [func] "r"(func_reg), "D"(params),
	               "S"(atexit_func), [guest_rbp] "r"(guest_rbp_reg)
#else
	             : [func] "r"(func), "D"(params),
	               "S"(atexit_func), [guest_rbp] "r"(guest_root_frame)
#endif
	             : "cc", "memory", "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "xmm0", "xmm1",
	               "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11",
	               "xmm12", "xmm13", "xmm14", "xmm15");
#else
	// Keep inputs out of r12.
	asm volatile("movq %%rbp, %%r12\n\t"
	             "movq %[guest_rbp], %%rbp\n\t"
	             "callq *%[func]\n\t"
	             "movq %%r12, %%rbp\n\t"
	             :
	             : [func] "r"(func), "D"(params),
	               "S"(atexit_func), [guest_rbp] "r"(guest_root_frame)
	             : "cc", "memory", "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "r12", "xmm0",
	               "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10",
	               "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
#endif
#else
	(void)stack_top;
	reinterpret_cast<entry_func_t>(addr)(params, atexit_func);
#endif
}

#if defined(KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS)
struct MainEntryStackTestState {
	bool      called = false;
	uintptr_t rsp    = 0;
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	uintptr_t teb_stack_base  = UINTPTR_MAX;
	uintptr_t teb_stack_limit = UINTPTR_MAX;
#endif
};

static KYTY_SYSV_ABI void TestMainEntryStackCallback(EntryParams* params,
                                                     atexit_func_t /*atexit_func*/) {
	auto* state = reinterpret_cast<MainEntryStackTestState*>(const_cast<char*>(params->argv[0]));
	asm volatile("pushq %%r15\n\t"
	             "pushq %%r14\n\t"
	             "popq %%r14\n\t"
	             "popq %%r15\n\t"
	             :
	             :
	             : "memory");
	asm volatile("movq %%rsp, %0" : "=r"(state->rsp) : : "memory");
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	asm volatile("movq %%gs:0x08, %0\n\t"
	             "movq %%gs:0x10, %1\n\t"
	             : "=r"(state->teb_stack_base), "=r"(state->teb_stack_limit)
	             :
	             : "memory");
#endif
	state->called = true;
}

bool TestMainEntryUsesGuestStack() {
	constexpr uint64_t stack_size = 0x10000;
	const auto         stack_base = Libs::LibKernel::Memory::AllocateRuntimeMemory(
	    0, stack_size, Common::VirtualMemory::Mode::ReadWrite, "main_entry_stack_test");
	if (stack_base == 0) {
		return false;
	}

	MainEntryStackTestState state {};
	EntryParams             params {};
	params.argv[0] = reinterpret_cast<const char*>(&state);
	std::memset(reinterpret_cast<void*>(stack_base), 0xcd, stack_size);
	auto* root_frame = reinterpret_cast<const uintptr_t*>(stack_base + stack_size) - 2;

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	uintptr_t original_teb_stack_base  = 0;
	uintptr_t original_teb_stack_limit = 0;
	asm volatile("movq %%gs:0x08, %0\n\t"
	             "movq %%gs:0x10, %1\n\t"
	             : "=r"(original_teb_stack_base), "=r"(original_teb_stack_limit)
	             :
	             : "memory");
#endif

	RunEntry(reinterpret_cast<uint64_t>(TestMainEntryStackCallback), &params, nullptr,
	         reinterpret_cast<void*>(stack_base + stack_size));

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	uintptr_t restored_teb_stack_base  = 0;
	uintptr_t restored_teb_stack_limit = 0;
	asm volatile("movq %%gs:0x08, %0\n\t"
	             "movq %%gs:0x10, %1\n\t"
	             : "=r"(restored_teb_stack_base), "=r"(restored_teb_stack_limit)
	             :
	             : "memory");
	const bool teb_ok = state.teb_stack_base == 0 && state.teb_stack_limit == 0 &&
	                    restored_teb_stack_base == original_teb_stack_base &&
	                    restored_teb_stack_limit == original_teb_stack_limit;
#else
	constexpr bool teb_ok = true;
#endif

	const bool rsp_ok  = state.rsp >= stack_base && state.rsp < stack_base + stack_size;
	const bool root_ok = root_frame[0] == 0 && root_frame[1] == 0;
	const bool freed   = Libs::LibKernel::Memory::FreeGuestMemory(stack_base, stack_size);
	return state.called && rsp_ok && root_ok && teb_ok && freed;
}

bool TestModuleRelocationUsesWritableHostMapping() {
	constexpr uint64_t page_size = 0x4000;
	constexpr uint64_t value     = 0x4b59545950415443;
	const auto         base      = Libs::LibKernel::Memory::AllocateProgramMemory(
	    0, page_size, Common::VirtualMemory::Mode::ReadWrite, "host_only_patch_test");
	if (base == 0) {
		return false;
	}
	Libs::LibKernel::Memory::SetProgramMemoryProtection(base, page_size,
	                                                    Common::VirtualMemory::Mode::Read);

	Libs::LibKernel::Memory::VirtualQueryInfo before {};
	Libs::LibKernel::Memory::VirtualQueryInfo after {};
	const bool                                before_ok =
	    Libs::LibKernel::Memory::KernelVirtualQuery(reinterpret_cast<const void*>(base), 0, &before,
	                                                sizeof(before)) == 0;
	const bool changed  = PatchGuestMemory64(base, value);
	const bool after_ok = Libs::LibKernel::Memory::KernelVirtualQuery(
	                          reinterpret_cast<const void*>(base), 0, &after, sizeof(after)) == 0;
	const bool value_ok = *reinterpret_cast<const uint64_t*>(base) == value;
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	MEMORY_BASIC_INFORMATION mbi {};
	const bool               host_mode_ok =
	    VirtualQuery(reinterpret_cast<const void*>(base), &mbi, sizeof(mbi)) != 0 &&
	    mbi.Protect == PAGE_READWRITE;
#else
	constexpr bool host_mode_ok = true;
#endif
	const bool freed = Libs::LibKernel::Memory::FreeGuestMemory(base, page_size);

	return before_ok && after_ok && changed && value_ok && host_mode_ok && freed &&
	       before.protection == after.protection;
}
#endif

static uint64_t GetAlignedSize(const Elf64_Phdr* p) {
	return (p->p_align != 0 ? (p->p_memsz + (p->p_align - 1)) & ~(p->p_align - 1) : p->p_memsz);
}

static void DbgDumpSymbols(const std::string& folder, Elf64_Sym* symbols, uint64_t size,
                           const char* names) {
	auto folder_str = Common::FixDirectorySlash(folder);

	Common::File::CreateDirectories(folder_str);

	Common::File f;
	f.Create(folder_str + "symbols.txt");

	for (auto* sym = symbols;
	     reinterpret_cast<uint8_t*>(sym) < reinterpret_cast<uint8_t*>(symbols) + size; sym++) {
		f.Printf("----\n");
		f.Printf("st_name = %" PRIu32 ", %s\n", sym->st_name, names + sym->st_name);
		f.Printf("st_info = 0x%02" PRIx8 "\n", sym->st_info);
		f.Printf("st_other = 0x%02" PRIx8 "\n", sym->st_other);
		f.Printf("st_shndx = 0x%04" PRIx16 "\n", sym->st_shndx);
		f.Printf("st_value = 0x%016" PRIx64 "\n", sym->st_value);
		f.Printf("st_size = %" PRIu64 "\n", sym->st_size);
	}

	f.Close();
}

static void DbgDumpRela(const std::string& folder, Elf64_Rela* records, uint64_t size,
                        const char* /*names*/, const char* file_name) {
	auto folder_str = Common::FixDirectorySlash(folder);

	Common::File::CreateDirectories(folder_str);

	Common::File f;
	f.Create(folder_str + file_name);

	for (auto* r = records;
	     reinterpret_cast<uint8_t*>(r) < reinterpret_cast<uint8_t*>(records) + size; r++) {
		f.Printf("----\n"
		         "r_offset = 0x%016" PRIx64 "\n"
		         "r_info = 0x%016" PRIx64 "\n"
		         "r_addend = %" PRId64 "\n",
		         r->r_offset, r->r_info, r->r_addend);
	}

	f.Close();
}

static Common::VirtualMemory::Mode GetMode(Elf64_Word flags) {
	switch (flags) {
		case PF_R: return Common::VirtualMemory::Mode::Read;
		case PF_W: return Common::VirtualMemory::Mode::Write;
		case PF_R | PF_W: return Common::VirtualMemory::Mode::ReadWrite;
		case PF_X: return Common::VirtualMemory::Mode::Execute;
		case PF_X | PF_R: return Common::VirtualMemory::Mode::ExecuteRead;
		case PF_X | PF_W: return Common::VirtualMemory::Mode::ExecuteWrite;
		case PF_X | PF_W | PF_R: return Common::VirtualMemory::Mode::ExecuteReadWrite;

		default: return Common::VirtualMemory::Mode::NoAccess;
	}
}

struct GuestStackFrame {
	GuestStackFrame* next;
	uintptr_t        return_address;
};

static bool IsReadableRange(uint64_t addr, uint64_t size);

static int WalkGuestStack(uint64_t rbp, uint64_t rsp, void** stack, int capacity) {
	constexpr uintptr_t STACK_SIZE = 1024u * 1024u;
	const uintptr_t     code_start = SYSTEM_RESERVED + CODE_BASE_OFFSET;
	const uintptr_t     stack_end  = rsp + STACK_SIZE;
	if (stack == nullptr || capacity <= 0 || rsp == 0 || rbp < rsp || stack_end < rsp ||
	    g_desired_base_addr <= code_start) {
		return 0;
	}

	auto* frame = reinterpret_cast<GuestStackFrame*>(rbp);

	int depth = 0;
	while (depth < capacity) {
		const auto frame_addr = reinterpret_cast<uintptr_t>(frame);
		if (frame_addr < rsp || frame_addr > stack_end - sizeof(GuestStackFrame) ||
		    !IsReadableRange(frame_addr, sizeof(GuestStackFrame)) ||
		    frame->return_address < code_start || frame->return_address >= g_desired_base_addr) {
			break;
		}
		stack[depth++] = reinterpret_cast<void*>(frame->return_address);
		if (reinterpret_cast<uintptr_t>(frame->next) <= frame_addr) {
			break;
		}
		frame = frame->next;
	}
	return depth;
}

// Probe diagnostic ranges without raising another fault.
static bool IsReadableRange(uint64_t addr, uint64_t size) {
	if (addr == 0 || size == 0) {
		return false;
	}

	const uint64_t end = addr + size;
	if (end < addr) {
		return false;
	}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	uint64_t current = addr;
	while (current < end) {
		MEMORY_BASIC_INFORMATION mbi {};
		if (VirtualQuery(reinterpret_cast<const void*>(current), &mbi, sizeof(mbi)) == 0 ||
		    mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
			return false;
		}
		const auto region_end = reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
		if (region_end <= current) {
			return false;
		}
		current = std::min(region_end, end);
	}
#elif defined(__APPLE__)
	// Walk the Mach regions covering the range and require read permission. The fatal
	// report dumps memory behind raw register values, and a fault inside the reporter
	// re-enters the signal handler and wedges the reporting thread.
	uint64_t current = addr;
	while (current < end) {
		mach_vm_address_t              region_addr = current;
		mach_vm_size_t                 region_size = 0;
		vm_region_basic_info_data_64_t info {};
		mach_msg_type_number_t         count       = VM_REGION_BASIC_INFO_COUNT_64;
		mach_port_t                    object_name = MACH_PORT_NULL;
		if (mach_vm_region(mach_task_self(), &region_addr, &region_size, VM_REGION_BASIC_INFO_64,
		                   reinterpret_cast<vm_region_info_t>(&info), &count,
		                   &object_name) != KERN_SUCCESS ||
		    region_addr > current || (info.protection & VM_PROT_READ) == 0) {
			return false;
		}
		current = region_addr + region_size;
	}
#elif KYTY_PLATFORM == KYTY_PLATFORM_LINUX
	const auto page_size = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
	if (page_size == 0) {
		return false;
	}

	for (uint64_t current = addr; current < end;) {
		uint8_t probe = 0;

		iovec local {&probe, sizeof(probe)};
		iovec remote {reinterpret_cast<void*>(current), sizeof(probe)};

		if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) !=
		    static_cast<ssize_t>(sizeof(probe))) {
			return false;
		}

		const uint64_t next = (current & ~(page_size - 1)) + page_size;
		if (next <= current) { // wrapped at the top of the address space
			break;
		}
		current = next;
	}
#else
	(void)end;
#endif
	return true;
}

bool KytyTryReadGuestMemory(uint64_t address, void* data, uint64_t size) {
	if (data == nullptr || size == 0 || !IsReadableRange(address, size)) {
		return false;
	}
	std::memcpy(data, reinterpret_cast<const void*>(address), size);
	return true;
}

// Stall-watchdog diagnostics (called from graphicsRun.cpp, gated there): the guest-sync
// snapshot the crash path prints, without terminating. Every live guest thread's parked
// rip and the event flag or condvar it waits, plus the global flag statistics with
// last-activity times, so a loading stall names the sync edge that went silent. Unlike
// the crash path, suspended threads are resumed.
void KytyDumpGuestSyncDiagnostics() {
	const auto current_tid = GetCurrentThreadId();
	std::vector<Libs::LibKernel::PthreadDiagInfo> threads;
	Libs::LibKernel::PthreadSnapshotDiagnostics(threads);
	std::printf("--- Guest threads at stall (%zu live, now=%llums) ---\n", threads.size(),
	            static_cast<unsigned long long>(Common::SteadyNs() / 1000000));
	for (const auto& thread: threads) {
		if (thread.os_thread_id == 0 || thread.os_thread_id == current_tid) {
			continue;
		}
#ifdef _WIN32
		HANDLE handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
		                               THREAD_QUERY_INFORMATION,
		    FALSE, static_cast<DWORD>(thread.os_thread_id));
		if (handle == nullptr) {
			continue;
		}
		if (SuspendThread(handle) == static_cast<DWORD>(-1)) {
			CloseHandle(handle);
			continue;
		}
		CONTEXT context {};
		context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
		if (GetThreadContext(handle, &context) != FALSE) {
			std::printf("  tid=%llu id=%d name=%s rip=0x%016" PRIx64 " rsp=0x%016" PRIx64,
			            static_cast<unsigned long long>(thread.os_thread_id),
			            thread.unique_id, thread.name.c_str(), context.Rip, context.Rsp);
			// A thread running guest code may be spinning on guest memory: the qwords
			// its pointer registers address tell which condition never became true.
			if (context.Rip >= 0x900000000ull && context.Rip < 0x9c0000000ull) {
				for (const auto reg: {context.R14, context.R15, context.R12, context.Rbx}) {
					if (reg >= 0x10000u && IsReadableRange(reg, 8)) {
						uint64_t word = 0;
						std::memcpy(&word, reinterpret_cast<const void*>(reg), 8);
						std::printf(" mem[0x%016" PRIx64 "]=0x%016" PRIx64, reg, word);
					}
				}
			}
			std::printf("\n");
			if (!thread.waiting_cond.empty()) {
				std::printf("    ^ waiting on condvar: %s\n", thread.waiting_cond.c_str());
			}
			if (!thread.waiting_ef.empty()) {
				std::printf("    ^ waiting on event flag: %s\n", thread.waiting_ef.c_str());
			}
			if (thread.waiting_sema != 0) {
				std::printf("    ^ waiting on sema: 0x%016" PRIx64 "\n", thread.waiting_sema);
			}
			if (thread.waiting_equeue != 0) {
				std::printf("    ^ waiting on equeue: 0x%016" PRIx64 "\n", thread.waiting_equeue);
			}
		}
		ResumeThread(handle);
		CloseHandle(handle);
#endif
	}
	std::vector<Libs::LibKernel::CondDiagInfo> conds;
	Libs::LibKernel::PthreadDumpCondDiag(conds);
	std::printf("--- Condvar diagnostics (%zu known) ---\n", conds.size());
	for (const auto& cond: conds) {
		std::printf("  waits=%-8llu signals=%-8llu name=%s\n",
		            static_cast<unsigned long long>(cond.waits),
		            static_cast<unsigned long long>(cond.signals), cond.name.c_str());
	}
	std::vector<Libs::LibKernel::EventFlag::EventFlagDiagInfo> efs;
	Libs::LibKernel::EventFlag::EventFlagDumpDiag(efs);
	std::printf("--- EventFlag diagnostics (%zu known) ---\n", efs.size());
	for (const auto& ef: efs) {
		std::printf("  waits=%-8llu signals=%-8llu last_signal=%-6llums last_wait=%-6llums"
		            " wait_caller=0x%016llx signal_caller=0x%016llx"
		            " wait_tid=%d signal_tid=%d name=%s\n",
		            static_cast<unsigned long long>(ef.waits),
		            static_cast<unsigned long long>(ef.signals),
		            static_cast<unsigned long long>(ef.last_signal_ms),
		            static_cast<unsigned long long>(ef.last_wait_ms),
		            static_cast<unsigned long long>(ef.last_wait_caller),
		            static_cast<unsigned long long>(ef.last_signal_caller),
		            ef.last_wait_tid, ef.last_signal_tid, ef.key.c_str());
	}
	std::fflush(stdout);
}

namespace {

// Native context of one guest thread, read while suspended, plus the top of its stack.
struct TransitionThreadSample {
	bool     ok = false;
	uint64_t rip = 0, rsp = 0, rbx = 0, rdi = 0, rsi = 0, rbp = 0;
	uint64_t r12 = 0, r13 = 0, r14 = 0, r15 = 0;
	uint64_t stack[64] {};
	size_t   stack_words = 0;
};

constexpr uint64_t EmulatorImageBase = 0x140000000ull;
constexpr uint64_t EmulatorImageEnd  = 0x142000000ull;
constexpr uint64_t GuestImageBase    = 0x900000000ull;
constexpr uint64_t GuestImageEnd     = 0x9c0000000ull;

bool InEmulatorImage(uint64_t address) {
	return address >= EmulatorImageBase && address < EmulatorImageEnd;
}

bool InGuestImage(uint64_t address) {
	return address >= GuestImageBase && address < GuestImageEnd;
}

TransitionThreadSample SampleTransitionThread(uint64_t os_thread_id) {
	TransitionThreadSample sample;
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	if (os_thread_id == 0 || os_thread_id == GetCurrentThreadId()) {
		return sample;
	}
	HANDLE handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
	                           FALSE, static_cast<DWORD>(os_thread_id));
	if (handle == nullptr) {
		return sample;
	}
	if (SuspendThread(handle) != static_cast<DWORD>(-1)) {
		CONTEXT context {};
		context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
		if (GetThreadContext(handle, &context) != FALSE) {
			sample.ok  = true;
			sample.rip = context.Rip;
			sample.rsp = context.Rsp;
			sample.rbx = context.Rbx;
			sample.rdi = context.Rdi;
			sample.rsi = context.Rsi;
			sample.rbp = context.Rbp;
			sample.r12 = context.R12;
			sample.r13 = context.R13;
			sample.r14 = context.R14;
			sample.r15 = context.R15;
			if (IsReadableRange(context.Rsp, sizeof(sample.stack))) {
				std::memcpy(sample.stack, reinterpret_cast<const void*>(context.Rsp),
				            sizeof(sample.stack));
				sample.stack_words = std::size(sample.stack);
			}
		}
		ResumeThread(handle);
	}
	CloseHandle(handle);
#else
	(void)os_thread_id;
#endif
	return sample;
}

// Stack words that return into the emulator image name the HLE function a thread is parked
// in; guest-image words trace the guest call chain that reached it.
void PrintTransitionSample(size_t index, const TransitionThreadSample& sample) {
	std::printf("    sample[%zu] rip=0x%016" PRIx64 "%s rsp=0x%016" PRIx64 " regs[rbx=%016" PRIx64
	            " rdi=%016" PRIx64 " rsi=%016" PRIx64 " rbp=%016" PRIx64 " r12=%016" PRIx64
	            " r13=%016" PRIx64 " r14=%016" PRIx64 " r15=%016" PRIx64 "]",
	            index, sample.rip, InGuestImage(sample.rip) ? "(guest)" : "", sample.rsp,
	            sample.rbx, sample.rdi, sample.rsi, sample.rbp, sample.r12, sample.r13, sample.r14,
	            sample.r15);
	int emu_shown = 0, guest_shown = 0;
	for (size_t w = 0; w < sample.stack_words && (emu_shown < 8 || guest_shown < 12); w++) {
		const auto word = sample.stack[w];
		if (InEmulatorImage(word) && emu_shown < 8) {
			std::printf("%s ret_emu+0x%llx", emu_shown == 0 ? " emu=[" : " ",
			            static_cast<unsigned long long>(word - EmulatorImageBase));
			emu_shown++;
		} else if (InGuestImage(word) && guest_shown < 12) {
			std::printf("%s ret_guest+0x%llx", guest_shown == 0 ? " guest=[" : " ",
			            static_cast<unsigned long long>(word - GuestImageBase));
			guest_shown++;
		}
	}
	if (emu_shown != 0) {
		std::printf("]");
	}
	if (guest_shown != 0) {
		std::printf("]");
	}
	std::printf("\n");
}

std::string DescribeAgcRecord(const TransitionRingEntry* entry) {
	if (entry == nullptr) {
		return "none";
	}
	return fmt::format("tid={} caller=0x{:016x} api={} queue={} submission={} packet=0x{:016x} "
	                   "work=0x{:016x}",
	                   entry->thread, entry->caller, entry->site, entry->queue,
	                   entry->submission, entry->value, entry->work);
}

} // namespace

// One-shot idle-transition snapshot (KYTY_GTA6_TRANSITION_RING), emitted by the GPU stall
// watchdog: the retained ring, the last heartbeat writer and AGC producers, and where their
// threads and the flusher thread are parked (three context samples each). `trigger` is
// "idle", "early-stop" or "pause" (heartbeat still while the host GPU is busy).
void KytyDumpTransitionSnapshot(uint64_t heartbeat_stopped_ns, bool heartbeat_valid,
                                uint64_t heartbeat, const char* trigger) {
	std::array<TransitionRingEntry, TransitionRingCapacity> entries {};
	const auto                    count = TransitionRingCopy(entries.data(), entries.size());
	const auto                    now = Common::SteadyNs();
	std::printf("--- GTA6 IDLE TRANSITION snapshot (trigger=%s): heartbeat_stopped_for=%" PRIu64
	            "ms heartbeat=%s0x%016" PRIx64 " ring_total=%" PRIu64 " agc_total=%" PRIu64
	            " ---\n",
	            trigger != nullptr ? trigger : "?", heartbeat_stopped_ns / 1000000ull,
	            heartbeat_valid ? "" : "unreadable/", heartbeat, TransitionRingTotal(),
	            TransitionRingAgcTotal());
	const TransitionRingEntry* last_writer = nullptr;
	const TransitionRingEntry* last_dcb    = nullptr;
	const TransitionRingEntry* last_acb    = nullptr;
	for (size_t i = 0; i < count; i++) {
		const auto& entry = entries[i];
		const auto  age = (now - entry.host_ns) / 1000000ull;
		if (entry.kind == static_cast<uint32_t>(TransitionRingKind::Heartbeat)) {
			std::printf("  ring[%zu] seq=%" PRIu64 " HB site=%u tid=%u caller=0x%016" PRIx64
			            " prev=0x%016" PRIx64 " value=0x%016" PRIx64 " age=%" PRIu64 "ms\n",
			            i, entry.sequence.load(), entry.site, entry.thread, entry.caller,
			            entry.previous, entry.value, age);
			last_writer = &entry;
		} else {
			std::printf("  ring[%zu] seq=%" PRIu64 " %s api=%u queue=%u submission=%" PRIu64
			            " tid=%u caller=0x%016" PRIx64 " packet=0x%016" PRIx64 " work=0x%016" PRIx64
			            " age=%" PRIu64 "ms\n",
			            i, entry.sequence.load(),
			            entry.kind == static_cast<uint32_t>(TransitionRingKind::AgcDcb) ? "DCB"
			                                                                          : "ACB",
			            entry.site, entry.queue, entry.submission, entry.thread, entry.caller,
			            entry.value, entry.work, age);
			if (entry.kind == static_cast<uint32_t>(TransitionRingKind::AgcDcb)) {
				last_dcb = &entry;
			} else {
				last_acb = &entry;
			}
		}
	}
	std::printf("  last_writer=%s\n",
	            last_writer != nullptr
	                ? fmt::format("site={} tid={} caller=0x{:016x} value=0x{:016x}", last_writer->site,
	                              last_writer->thread, last_writer->caller, last_writer->value)
	                      .c_str()
	                : "none");
	std::printf("  last_dcb=%s\n", DescribeAgcRecord(last_dcb).c_str());
	std::printf("  last_acb=%s\n", DescribeAgcRecord(last_acb).c_str());

	std::vector<Libs::LibKernel::PthreadDiagInfo> threads;
	Libs::LibKernel::PthreadSnapshotDiagnostics(threads);
	uint32_t flusher_id = 0;
	for (const auto& thread: threads) {
		if (thread.entry == Gta6FlusherThreadEntry) {
			flusher_id = static_cast<uint32_t>(thread.unique_id);
		}
	}
	std::printf("  flusher_thread=%s\n",
	            flusher_id != 0
	                ? fmt::format("id={} entry=0x{:016x}", flusher_id, Gta6FlusherThreadEntry)
	                      .c_str()
	                : "not found");

	std::vector<uint32_t> focus;
	const uint32_t        candidates[] = {
        last_writer != nullptr ? last_writer->thread : 0u, last_dcb != nullptr ? last_dcb->thread : 0u,
        last_acb != nullptr ? last_acb->thread : 0u, flusher_id};
	for (const auto id: candidates) {
		if (id != 0 && std::find(focus.begin(), focus.end(), id) == focus.end()) {
			focus.push_back(id);
		}
	}
	for (const auto id: focus) {
		const auto it = std::find_if(threads.begin(), threads.end(), [id](const auto& thread) {
			return static_cast<uint32_t>(thread.unique_id) == id;
		});
		if (it == threads.end()) {
			std::printf("  thread id=%u: no live guest record\n", id);
			continue;
		}
		std::printf("  thread id=%d os_tid=%" PRIu64 " entry=0x%016" PRIx64
		            " name=%s wait: ef=\"%s\" cond=\"%s\" sema=0x%016" PRIx64 " equeue=0x%016" PRIx64
		            "\n",
		            it->unique_id, it->os_thread_id, it->entry, it->name.c_str(),
		            it->waiting_ef.c_str(), it->waiting_cond.c_str(), it->waiting_sema,
		            it->waiting_equeue);
		int      host_samples = 0, guest_samples = 0, taken = 0;
		uint64_t first_rip = 0;
		bool     same_rip = true;
		for (int k = 0; k < 3; k++) {
			const auto sample = SampleTransitionThread(it->os_thread_id);
			if (!sample.ok) {
				std::printf("    sample[%d] (context unavailable)\n", k);
				continue;
			}
			PrintTransitionSample(static_cast<size_t>(k), sample);
			taken++;
			if (taken == 1) {
				first_rip = sample.rip;
			}
			same_rip = same_rip && sample.rip == first_rip;
			host_samples += InEmulatorImage(sample.rip) ? 1 : 0;
			guest_samples += InGuestImage(sample.rip) ? 1 : 0;
			if (k < 2) {
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
		}
		const char* verdict = taken == 0 ? "unknown"
		                          : !same_rip ? "moving (rip changes between samples)"
		                                      : host_samples == taken
		                                  ? "parked in host HLE code (identical host rip)"
		                                  : guest_samples == taken
		                                        ? "spinning in guest code (identical guest rip)"
		                                        : "stationary outside both images";
		std::printf("    verdict: %s\n", verdict);
	}
	std::printf("--- GTA6 IDLE TRANSITION snapshot end ---\n");
	std::fflush(stdout);
	KytyDumpGuestSyncDiagnostics();
}

bool KytyExceptionHandler(const Common::HostException::ExceptionInfo& exception_info) {
	const auto* info = &exception_info;

	if (info->type == Common::HostException::ExceptionType::IllegalInstruction &&
	    Loader::X64InstructionEmulator::TryEmulate(info->native_context)) {
		Common::DebugCounters::Add(Common::DebugCounters::Counter::EmulatedInstructions);
		return true;
	}

	if (info->type == Common::HostException::ExceptionType::AccessViolation) {
		using CoreAccess = Common::HostException::AccessViolationType;
		using GpuAccess  = Libs::Graphics::PageFaultAccess;
		GpuAccess access;
		switch (info->access_violation_type) {
			case CoreAccess::Read: access = GpuAccess::Read; break;
			case CoreAccess::Write: access = GpuAccess::Write; break;
			case CoreAccess::Execute: access = GpuAccess::Execute; break;
			case CoreAccess::Unknown: return false;
		}
		if (const auto length = Libs::Graphics::ShaderRecompiler::IR::SrtWalkerLoadLength(
		        info->exception_address)) {
			// The backing serves an SRT walker load, so false sharing with GPU-written bytes
			// needs no readback. Otherwise the load retries once its fault is handled, or
			// reads zero.
			uint32_t value = 0;
			if (!Libs::LibKernel::Memory::TryReadBufferBacking(info->r10, &value, sizeof(value)) &&
			    Libs::LibKernel::Memory::HandleGpuFault(access, info->access_violation_vaddr)) {
				Common::DebugCounters::Add(Common::DebugCounters::Counter::GpuFaults);
				return true;
			}
			Loader::X64InstructionEmulator::CompleteLoad(info->native_context, length, value);
			return true;
		}
		if (Libs::LibKernel::Memory::HandleGpuFault(access, info->access_violation_vaddr)) {
			Common::DebugCounters::Add(Common::DebugCounters::Counter::GpuFaults);
			return true;
		}
	}
	// Report whatever guest context can be read safely before terminating: which guest thread
	// faulted, the register file, the faulting code bytes and the top of its stack.
	{
		char thread_name[64] = "(host thread)";
		if (auto self = Libs::LibKernel::PthreadSelfOrNull(); self != nullptr) {
			if (Libs::LibKernel::PthreadGetname(self, thread_name) != 0) {
				std::snprintf(thread_name, sizeof(thread_name), "(unnamed guest thread)");
			}
		}
		std::printf("--- Guest fault context ---\n");
		std::printf("thread: %s\n", thread_name);
		std::printf("rax=%016" PRIx64 " rbx=%016" PRIx64 " rcx=%016" PRIx64 " rdx=%016" PRIx64 "\n"
		            "rsi=%016" PRIx64 " rdi=%016" PRIx64 " rbp=%016" PRIx64 " rsp=%016" PRIx64 "\n"
		            "r8 =%016" PRIx64 " r9 =%016" PRIx64 " r10=%016" PRIx64 " r11=%016" PRIx64 "\n"
		            "r12=%016" PRIx64 " r13=%016" PRIx64 " r14=%016" PRIx64 " r15=%016" PRIx64 "\n",
		            info->rax, info->rbx, info->rcx, info->rdx, info->rsi, info->rdi, info->rbp,
		            info->rsp, info->r8, info->r9, info->r10, info->r11, info->r12, info->r13,
		            info->r14, info->r15);
		if (IsReadableRange(info->exception_address - 256, 512)) {
			const auto* code = reinterpret_cast<const uint8_t*>(info->exception_address - 256);
			std::printf("code (pc-256 .. pc+256, fault at byte 256):");
			for (int i = 0; i < 512; i++) {
				std::printf("%s%02x", (i % 16 == 0) ? "\n " : " ", code[i]);
			}
			std::printf("\n");
		}
		uint64_t stack[64] {};
		const auto stack_words = FaultDiagnostics::CaptureStackWords(
		    info->rsp, std::span<uint64_t>(stack), IsReadableRange);
		std::printf("GTA6 Test 01: readable stack words=%zu/64\n", stack_words);
		if (stack_words != 0) {
			std::printf("stack (first word may be the immediate caller's return address):");
			for (size_t i = 0; i < stack_words; i++) {
				std::printf("%s %016" PRIx64, (i % 4 == 0) ? "\n " : "", stack[i]);
			}
			std::printf("\n");
		}
		// Decode direct calls whose return address is on the stack: E8 rel32 at ret-5.
		for (size_t i = 0; i < stack_words; ++i) {
			const auto ret = stack[i];
			if (ret < 0x10000u || !IsReadableRange(ret - 16, 32)) {
				continue;
			}
			const auto* code = reinterpret_cast<const uint8_t*>(ret);
			if (code[-5] == 0xE8u) {
				int32_t rel = 0;
				std::memcpy(&rel, code - 4, sizeof(rel));
				const auto target = ret + rel;
				std::printf("GTA6 Test 01: stack+%zu ret=0x%016" PRIx64
				            " call=0x%016" PRIx64 "%s\n",
				            i, ret, target,
				            target == info->exception_address ? " <-- FAULT PC (direct call)" : "");
			} else if (ret > 0x800000000ull && i < 4) {
				// Likely a return address reached via an indirect call: dump the deciding code.
				const auto* site = reinterpret_cast<const uint8_t*>(ret - 96);
				std::printf("GTA6 Test 01: stack+%zu ret=0x%016" PRIx64
				            " code (ret-96 .. ret+32):",
				            i, ret);
				for (int b = 0; b < 128; b++) {
					std::printf("%s%02x", (b % 16 == 0) ? "\n " : " ", site[b]);
				}
				std::printf("\n");
			}
		}
		void* frames[20] {};
		const int depth = WalkGuestStack(info->rbp, info->rsp, frames, 20);
		std::printf("guest frame-pointer trace: %d frame(s)\n", depth);
		for (int i = 0; i < depth; ++i) {
			std::printf("  #%d 0x%016" PRIx64 "\n", i,
			            reinterpret_cast<uint64_t>(frames[i]));
		}
		std::fflush(stdout);
	}
	{
		// Dump the guest code image so writer sites of watchdog globals can be found
		// offline (RIP-relative stores are scanned against the dump).
		constexpr uint64_t dump_base = 0x900000000ull;
		constexpr uint64_t dump_size = 0x20000000ull; // 512 MB
		FILE* dump                 = nullptr;
		fopen_s(&dump, "_Dump_guest_image.bin", "wb");
		if (dump != nullptr) {
			constexpr size_t    chunk = 0x10000;
			std::vector<uint8_t> buffer(chunk);
			uint64_t written = 0;
			for (uint64_t offset = 0; offset < dump_size; offset += chunk) {
				const auto* src = reinterpret_cast<const uint8_t*>(dump_base + offset);
				if (!IsReadableRange(reinterpret_cast<uint64_t>(src), chunk)) {
					break;
				}
				std::memcpy(buffer.data(), src, chunk);
				if (fwrite(buffer.data(), 1, chunk, dump) != chunk) {
					break;
				}
				written += chunk;
			}
			fclose(dump);
			std::printf("GTA6 Test 01: guest image dump: 0x%llx bytes from 0x%llx\n",
			            static_cast<unsigned long long>(written),
			            static_cast<unsigned long long>(dump_base));
		}
	}
	// Snapshot every live guest thread: where each one is parked explains what the
	// faulting thread was waiting for.
	std::vector<Libs::LibKernel::PthreadDiagInfo> threads;
		Libs::LibKernel::PthreadSnapshotDiagnostics(threads);
		const auto current_tid = GetCurrentThreadId();
		std::printf("--- Guest threads at fault (%zu live) ---\n", threads.size());
		for (const auto& thread: threads) {
			if (thread.os_thread_id == 0 || thread.os_thread_id == current_tid) {
				continue;
			}
			HANDLE handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
			                               THREAD_QUERY_INFORMATION,
			    FALSE, static_cast<DWORD>(thread.os_thread_id));
			if (handle == nullptr) {
				std::printf("  tid=%llu id=%d name=%s entry=0x%016" PRIx64
				            " (context unavailable)\n",
				    static_cast<unsigned long long>(thread.os_thread_id), thread.unique_id,
				    thread.name.c_str(), thread.entry);
				continue;
			}
			if (SuspendThread(handle) == static_cast<DWORD>(-1)) {
				std::printf("  tid=%llu id=%d name=%s (suspend failed)\n",
				    static_cast<unsigned long long>(thread.os_thread_id), thread.unique_id,
				    thread.name.c_str());
				CloseHandle(handle);
				continue;
			}
			CONTEXT context {};
			context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
			if (GetThreadContext(handle, &context) == FALSE) {
				std::printf("  tid=%llu id=%d name=%s (context read failed)\n",
				    static_cast<unsigned long long>(thread.os_thread_id), thread.unique_id,
				    thread.name.c_str());
				CloseHandle(handle);
				continue;
			}
		std::printf("  tid=%llu id=%d name=%s rip=0x%016" PRIx64 " rsp=0x%016" PRIx64,
		    static_cast<unsigned long long>(thread.os_thread_id), thread.unique_id,
		    thread.name.c_str(), context.Rip, context.Rsp);
		std::printf(" regs[rbx=%016" PRIx64 " rdi=%016" PRIx64 " rsi=%016" PRIx64
		            " r12=%016" PRIx64 " r13=%016" PRIx64 " r14=%016" PRIx64
		            " r15=%016" PRIx64 "]",
		    context.Rbx, context.Rdi, context.Rsi, context.R12, context.R13, context.R14,
		    context.R15);
		// A thread running guest code may be spinning on guest memory: the qwords its
		// pointer registers address tell which condition never became true.
		if (context.Rip >= 0x900000000ull && context.Rip < 0x9c0000000ull) {
			for (const auto reg : {context.R14, context.R15, context.R12, context.Rbx}) {
				if (reg >= 0x10000u && IsReadableRange(reg, 8)) {
					uint64_t word = 0;
					std::memcpy(&word, reinterpret_cast<const void*>(reg), 8);
					std::printf(" mem[0x%016" PRIx64 "]=0x%016" PRIx64, reg, word);
				}
			}
		}
			uint64_t stack_words[64] {};
			if (IsReadableRange(context.Rsp, sizeof(stack_words))) {
				std::memcpy(stack_words, reinterpret_cast<const void*>(context.Rsp),
				            sizeof(stack_words));
				std::printf(" stack=[%016" PRIx64 " %016" PRIx64 " %016" PRIx64 " %016" PRIx64 "]",
				    stack_words[0], stack_words[1], stack_words[2], stack_words[3]);
				// Deeper stack words that return into the emulator image identify the
				// HLE function each thread is parked inside; guest-image words trace
				// the guest call chain that reached it.
				int emu_shown = 0, guest_shown = 0;
				for (size_t w = 0; w < 64 && (emu_shown < 6 || guest_shown < 10); w++) {
					if (stack_words[w] >= 0x140000000ull && stack_words[w] < 0x142000000ull &&
					    emu_shown < 6) {
						std::printf("%s ret_emu+0x%llx", emu_shown == 0 ? " emu=[" : " ",
						            static_cast<unsigned long long>(stack_words[w] - 0x140000000ull));
						emu_shown++;
					} else if (stack_words[w] >= 0x900000000ull && stack_words[w] < 0x9c0000000ull &&
					           guest_shown < 10) {
						std::printf("%s ret_guest+0x%llx",
						            guest_shown == 0 ? " guest=[" : " ",
						            static_cast<unsigned long long>(stack_words[w] - 0x900000000ull));
						guest_shown++;
					}
				}
				if (emu_shown != 0) std::printf("]");
				if (guest_shown != 0) std::printf("]");
			}
		std::printf("\n");
		if (!thread.waiting_cond.empty()) {
			std::printf("    ^ waiting on condvar: %s\n", thread.waiting_cond.c_str());
		}
			if (!thread.waiting_ef.empty()) {
				std::printf("    ^ waiting on event flag: %s\n", thread.waiting_ef.c_str());
			}
			if (thread.waiting_sema != 0) {
				std::printf("    ^ waiting on sema: 0x%016" PRIx64 "\n", thread.waiting_sema);
			}
			if (thread.waiting_equeue != 0) {
				std::printf("    ^ waiting on equeue: 0x%016" PRIx64 "\n", thread.waiting_equeue);
			}
			// The process is about to terminate; leaving the thread suspended is fine.
		CloseHandle(handle);
		}
		std::vector<Libs::LibKernel::CondDiagInfo> conds;
		Libs::LibKernel::PthreadDumpCondDiag(conds);
		std::printf("--- Condvar diagnostics (%zu known) ---\n", conds.size());
		for (const auto& cond: conds) {
			std::printf("  waits=%-8llu signals=%-8llu name=%s\n",
			    static_cast<unsigned long long>(cond.waits),
			    static_cast<unsigned long long>(cond.signals), cond.name.c_str());
		}
		std::vector<Libs::LibKernel::EventFlag::EventFlagDiagInfo> efs;
		Libs::LibKernel::EventFlag::EventFlagDumpDiag(efs);
		std::printf("--- EventFlag diagnostics (%zu known) ---\n", efs.size());
		for (const auto& ef: efs) {
			std::printf("  waits=%-8llu signals=%-8llu last_signal=%-6llums last_wait=%-6llums"
			            " wait_caller=0x%016llx signal_caller=0x%016llx"
			            " wait_tid=%d signal_tid=%d name=%s\n",
			    static_cast<unsigned long long>(ef.waits),
			    static_cast<unsigned long long>(ef.signals),
			    static_cast<unsigned long long>(ef.last_signal_ms),
			    static_cast<unsigned long long>(ef.last_wait_ms),
			    static_cast<unsigned long long>(ef.last_wait_caller),
			    static_cast<unsigned long long>(ef.last_signal_caller),
			    ef.last_wait_tid, ef.last_signal_tid, ef.key.c_str());
		}
		std::fflush(stdout);
		EXIT("Unhandled host exception: type=%u code=%u pc=0x%016" PRIx64
		     " access=%u address=0x%016" PRIx64 "\n",
		     static_cast<unsigned>(info->type), info->native_code, info->exception_address,
		     static_cast<unsigned>(info->access_violation_type), info->access_violation_vaddr);
}

static void EncodeId64(uint16_t in_id, std::string* out_id) {
	static const char* str = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
	if (in_id < 0x40u) {
		*out_id += str[in_id];
	} else {
		if (in_id < 0x1000u) {
			*out_id += str[static_cast<uint16_t>(in_id >> 6u) & 0x3fu];
			*out_id += str[in_id & 0x3fu];
		} else {
			*out_id += str[static_cast<uint16_t>(in_id >> 12u) & 0x3fu];
			*out_id += str[static_cast<uint16_t>(in_id >> 6u) & 0x3fu];
			*out_id += str[in_id & 0x3fu];
		}
	}
}

template <class T>
static void GetDynDataOs(Elf64* elf, T* out, Elf64_Sxword tag) {
	if (const auto* dyn = elf->GetDynValue(tag); dyn != nullptr) {
		*out = elf->GetDynamicData<T>(dyn->d_un.d_ptr);
	}
}

template <class T>
static void GetDynData(Elf64* elf, uint64_t base_vaddr, T* out, Elf64_Sxword tag) {
	if (const auto* dyn = elf->GetDynValue(tag); dyn != nullptr) {
		*out = reinterpret_cast<T>(base_vaddr + dyn->d_un.d_ptr);
	}
}

template <class T>
static void GetDynValue(Elf64* elf, T* out, Elf64_Sxword tag) {
	if (const auto* dyn = elf->GetDynValue(tag); dyn != nullptr) {
		*out = dyn->d_un.d_val;
	}
}

template <class T>
static void GetDynValues(Elf64* elf, T* out, Elf64_Sxword tag) {
	for (const auto* dyn: elf->GetDynList(tag)) {
		out->push_back(dyn->d_un.d_val);
	}
}

template <class T>
static void GetDynPtr(Elf64* elf, T* out, Elf64_Sxword tag) {
	if (const auto* dyn = elf->GetDynValue(tag); dyn != nullptr) {
		*out = dyn->d_un.d_ptr;
	}
}

static void KYTY_SYSV_ABI ProgramExitHandler() {
	Common::Singleton<RuntimeLinker>::Instance()->StopAllModules();

	LOGF("exit!!!\n");
}

template <class T>
static void GetDynModules(Elf64* elf, T* out, const char* names, Elf64_Sxword tag) {
	std::vector<uint64_t> needed_modules;
	GetDynValues(elf, &needed_modules, tag);
	for (auto need: needed_modules) {
		ModuleId id {};
		EncodeId64(static_cast<uint16_t>((need >> 48u) & 0xffffu), &id.id);
		id.name = names + (need & 0xffffffff);
		out->push_back(id);
	}
}

template <class T>
static void GetDynLibs(Elf64* elf, T* out, const char* names, Elf64_Sxword tag) {
	std::vector<uint64_t> needed_modules;
	GetDynValues(elf, &needed_modules, tag);
	for (auto need: needed_modules) {
		LibraryId id {};
		EncodeId64(static_cast<uint16_t>((need >> 48u) & 0xffffu), &id.id);
		id.name = names + (need & 0xffffffff);
		out->push_back(id);
	}
}

static RelocationInfo GetRelocationInfo(Elf64_Rela* r, Program* program) {
	KYTY_PROFILER_FUNCTION();

	RelocationInfo ret;
	// SymbolRecord   sr {};

	auto         type    = r->GetType();
	auto         symbol  = r->GetSymbol();
	Elf64_Sxword addend  = r->r_addend;
	auto*        symbols = program->dynamic_info->symbol_table;
	auto*        names   = program->dynamic_info->str_table;
	ret.base_vaddr       = program->base_vaddr;
	ret.vaddr            = ret.base_vaddr + r->r_offset;
	ret.bind_self        = false;

	switch (type) {
		case R_X86_64_GLOB_DAT:
		case R_X86_64_JUMP_SLOT: addend = 0; [[fallthrough]];
		case R_X86_64_64: {
			auto         sym          = symbols[symbol];
			auto         bind         = sym.GetBind();
			auto         sym_type     = sym.GetType();
			uint64_t     symbol_vaddr = 0;
			SymbolRecord sr {};
			switch (sym_type) {
				case STT_NOTYPE: ret.type = SymbolType::NoType; break;
				case STT_FUNC: ret.type = SymbolType::Func; break;
				case STT_OBJECT: ret.type = SymbolType::Object; break;
				default: EXIT("unknown symbol type: %d\n", (int)sym_type);
			}
			switch (bind) {
				case STB_LOCAL:
					symbol_vaddr = ret.base_vaddr + sym.st_value;
					ret.bind     = BindType::Local;
					break;
				case STB_GLOBAL: ret.bind = BindType::Global; [[fallthrough]];
				case STB_WEAK: {
					ret.bind = (ret.bind == BindType::Unknown ? BindType::Weak : ret.bind);
					ret.name = names + sym.st_name;
					program->rt->Resolve(ret.name, ret.type, program, &sr, &ret.bind_self);
					symbol_vaddr = sr.vaddr;
				} break;
				default: EXIT("unknown bind: %d\n", (int)bind);
			}
			ret.resolved = (symbol_vaddr != 0);
			ret.value    = (ret.resolved ? symbol_vaddr + addend : 0);
			ret.name     = sr.name;
			ret.dbg_name = sr.dbg_name;
		} break;
		case R_X86_64_RELATIVE:
			ret.value    = ret.base_vaddr + addend;
			ret.resolved = true;
			break;
		case R_X86_64_DTPMOD64:
			ret.value    = reinterpret_cast<uint64_t>(program);
			ret.resolved = true;
			ret.type     = SymbolType::TlsModule;
			ret.bind     = BindType::Local;
			ret.dbg_name = Common::PathToString(program->file_name);
			break;
		default: EXIT("unknown type: %d\n", (int)type);
	}

	return ret;
}

static bool RelocateRecord(uint32_t index, Elf64_Rela* r, Program* program, bool jmprela_table) {
	KYTY_PROFILER_FUNCTION();

	const auto ri      = GetRelocationInfo(r, program);
	auto       value   = ri.value;
	bool       stubbed = false;
	if (!ri.resolved) {
		const bool weak = ri.bind == BindType::Weak || !program->fail_if_global_not_resolved;
		if (!weak) {
			LOGF("Stubbed: %s\n",
			     fmt::format("[{:016x}] <- {:016x}, {}, {}, {}, {}", ri.vaddr, ri.value, ri.name,
			                 magic_enum::enum_name(ri.type), magic_enum::enum_name(ri.bind),
			                 ri.dbg_name).c_str());
		}
		if (ri.type == SymbolType::Object) {
			value = g_invalid_memory;
		} else {
			value   = RegisterStubbedImport(index, program, ri);
			stubbed = true;
		}
	}

	const bool patched = PatchGuestMemory64(ri.vaddr, value);
	if (patched && stubbed) {
		LOGF("Relocate: unresolved %s import patched to stub [%u] [%016" PRIx64 "] <- %016" PRIx64
		     ", %s, %s, %s, %s\n",
		     jmprela_table ? "PLT" : "non-PLT", index, ri.vaddr, value, ri.name.c_str(),
		     magic_enum::enum_name(ri.type), magic_enum::enum_name(ri.bind),
		     Common::PathToString(program->file_name).c_str());
	}

	if (program->dbg_print_reloc && patched && !ri.bind_self &&
	    (ri.bind == BindType::Global || ri.bind == BindType::Weak ||
	     ri.type == SymbolType::TlsModule)) {
		LOGF("Relocate: %s\n",
		     fmt::format("[{:016x}] <- {:016x}, {}, {}, {}, {}", ri.vaddr, ri.value, ri.name,
		                 magic_enum::enum_name(ri.type), magic_enum::enum_name(ri.bind),
		                 ri.dbg_name).c_str());
	}
	return ri.resolved;
}

static void ForEachRelocation(Program* program, auto&& func) {
	const auto& info = *program->dynamic_info;
	for (uint32_t i = 0; i < info.rela_table_total_size / sizeof(Elf64_Rela); ++i) {
		func(info.rela_table + i, i, false);
	}
	for (uint32_t i = 0; i < info.jmprela_table_size / sizeof(Elf64_Rela); ++i) {
		func(info.jmprela_table + i, i, true);
	}
}

// Guest code reads its TCB from fs:[0], which the host owns, so PatchGuestCode rewrites those reads
// to gs:[TcbGsOffset()]. On Linux the gs base is the TCB, whose first qword points to itself;
// Windows (TEB TLS slots) and macOS (TSD slots) hold the TCB in a host slot at that offset.
struct TlsBlock {
	uint8_t* ptr  = nullptr;
	uint64_t size = 0;
};

struct Tcb {
	Tcb*                   self;
	std::vector<TlsBlock>* dtv; // indexed by ThreadLocalStorage::index
};

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
// Allocated before main: host libraries loaded later can use up the slots at a fixed TEB offset.
static const DWORD g_tcb_slot = TlsAlloc();

static uint32_t TcbGsOffset() {
	return 0x1480 + 8 * g_tcb_slot;
}

void RuntimeLinker::SetThreadTcb(void* tcb) {
	EXIT_IF(g_tcb_slot >= 64); // later slots are not at a fixed TEB offset
	EXIT_IF(TlsSetValue(g_tcb_slot, tcb) == 0);
}
#elif defined(__APPLE__)
static pthread_key_t TcbKey() {
	static const pthread_key_t key = [] {
		pthread_key_t k {};
		EXIT_IF(pthread_key_create(&k, nullptr) != 0);
		return k;
	}();
	return key;
}

static uint32_t TcbGsOffset() {
	return 8 * TcbKey();
}

void RuntimeLinker::SetThreadTcb(void* tcb) {
	EXIT_IF(pthread_setspecific(TcbKey(), tcb) != 0);
}
#else
static uint32_t TcbGsOffset() {
	return 0;
}

void RuntimeLinker::SetThreadTcb(void* tcb) {
	EXIT_IF(syscall(SYS_arch_prctl, ARCH_SET_GS, tcb) != 0);
}
#endif

void* RuntimeLinker::GetThreadTcb() {
	void* tcb = nullptr;
	asm volatile("movq %%gs:(%1), %0" : "=r"(tcb) : "r"(static_cast<uint64_t>(TcbGsOffset())));
	return tcb;
}

static TlsBlock AllocateTlsBlock(const ThreadLocalStorage& tls, uint64_t size) {
	auto* ptr = reinterpret_cast<uint8_t*>(Libs::LibKernel::Memory::AllocateRuntimeMemory(
	    0, size, Common::VirtualMemory::Mode::ReadWrite, "thread_local_storage"));
	EXIT_IF(ptr == nullptr);
	std::memcpy(ptr, reinterpret_cast<const void*>(tls.image_vaddr), tls.init_size);
	std::memset(ptr + tls.init_size, 0, size - tls.init_size);
	return {ptr, size};
}

void RuntimeLinker::CreateThreadTls() {
	constexpr uint64_t TCB_SIZE = 0x40;

	const auto tls =
	    g_tls_main_program != nullptr ? g_tls_main_program->tls : ThreadLocalStorage {};
	const auto block = AllocateTlsBlock(tls, tls.image_size + TCB_SIZE);
	auto*      tcb   = reinterpret_cast<Tcb*>(block.ptr + tls.image_size);
	tcb->self        = tcb;
	tcb->dtv         = new std::vector<TlsBlock> {block};
	SetThreadTcb(tcb);
}

void RuntimeLinker::DeleteThreadTls() {
	auto* dtv = static_cast<Tcb*>(GetThreadTcb())->dtv;
	for (const auto& block: *dtv) {
		EXIT_IF(block.ptr != nullptr && !Libs::LibKernel::Memory::FreeGuestMemory(
		                                    reinterpret_cast<uint64_t>(block.ptr), block.size));
	}
	delete dtv;
}

uint8_t* RuntimeLinker::TlsGetAddr(Program* program) {
	auto&      dtv   = *static_cast<Tcb*>(GetThreadTcb())->dtv;
	const auto index = program->tls.index;
	if (index >= dtv.size()) {
		dtv.resize(index + 1);
	}
	if (dtv[index].ptr == nullptr) {
		dtv[index] = AllocateTlsBlock(program->tls, program->tls.image_size);
	}
	return dtv[index].ptr;
}

void RuntimeLinker::PatchGuestCode(uint64_t address, uint64_t size) {
	if (size >= 12) {
		// Replace guest stack-canary/errno stores through fs:[0x28] with nops.
		// Windows x64 cannot host guest FS directly, and an unpatched shared-library access faults
		// at address 0x28.
		const uint8_t fs_store_pattern[8] = {0x64, 0xc7, 0x04, 0x25, 0x28, 0x00, 0x00, 0x00};
		auto*         start_ptr           = reinterpret_cast<uint8_t*>(address);
		auto*         end_ptr             = start_ptr + size - 12;

		for (auto* ptr = start_ptr; ptr <= end_ptr; ptr++) {
			if (memcmp(ptr, fs_store_pattern, sizeof(fs_store_pattern)) == 0) {
				LOGF("Patch fs:[0x28] store at addr: [%016" PRIx64 "]\n",
				     reinterpret_cast<uint64_t>(ptr));
				if (ptr + 16 < start_ptr + size && ptr[12] == 0xcd && ptr[13] == 0x45 &&
				    ptr[14] == 0x90 && ptr[15] == 0x0f && ptr[16] == 0x0b) {
					ptr[0] = 0x5d; // pop rbp
					ptr[1] = 0xc3; // ret
					std::memset(ptr + 2, 0x90, 15);
				} else {
					std::memset(ptr, 0x90, 12);
				}
			}
		}
	}

	// mov r64, qword ptr fs:[0] -> mov r64, qword ptr gs:[TcbGsOffset()]
	const uint32_t offset  = TcbGsOffset();
	auto*          end_ptr = reinterpret_cast<uint8_t*>(address + size);
	for (auto* ptr = reinterpret_cast<uint8_t*>(address); ptr + 9 <= end_ptr; ptr++) {
		if (ptr[0] == 0x64 && (ptr[1] & 0xfbu) == 0x48 && ptr[2] == 0x8b &&
		    (ptr[3] & 0xc7u) == 0x04 && ptr[4] == 0x25 &&
		    (ptr[5] | ptr[6] | ptr[7] | ptr[8]) == 0) {
			ptr[0] = 0x65;
			std::memcpy(ptr + 5, &offset, sizeof(offset));
			ptr += 8;
		}
	}
}

uint64_t RuntimeLinker::GetEntry() {
	// EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	for (const auto* p: m_programs) {
		if (p->elf != nullptr && !p->elf->IsShared()) {
			return p->elf->GetEntry() + p->base_vaddr;
		}
	}
	return 0;
}

uint64_t RuntimeLinker::GetProcParam() {
	// EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	for (const auto* p: m_programs) {
		if (p->elf != nullptr && !p->elf->IsShared()) {
			return p->proc_param_vaddr;
		}
	}
	return 0;
}

void RuntimeLinker::DbgDump(const std::string& folder) {
	KYTY_PROFILER_FUNCTION();

	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	for (const auto* p: m_programs) {
		auto folder_str = Common::FixDirectorySlash(folder);
		folder_str += Common::FilenameWithoutDirectory(Common::PathToGenericString(p->file_name));

		EXIT_IF(p->elf == nullptr);

		p->elf->DbgDump(folder_str);

		if (p->dynamic_info != nullptr) {
			EXIT_NOT_IMPLEMENTED(p->dynamic_info->symbol_table_entry_size != 0 &&
			                     p->dynamic_info->symbol_table_entry_size != sizeof(Elf64_Sym));
			EXIT_NOT_IMPLEMENTED(p->dynamic_info->rela_table_entry_size != 0 &&
			                     p->dynamic_info->rela_table_entry_size != sizeof(Elf64_Rela));
			// EXIT_NOT_IMPLEMENTED(p->dynamic_info->jmprela_table == nullptr);
			// EXIT_NOT_IMPLEMENTED(p->dynamic_info->rela_table == nullptr);
			// EXIT_NOT_IMPLEMENTED(p->dynamic_info->symbol_table == nullptr);

			if (p->dynamic_info->symbol_table != nullptr) {
				DbgDumpSymbols(folder_str, p->dynamic_info->symbol_table,
				               p->dynamic_info->symbol_table_total_size,
				               p->dynamic_info->str_table);
			}
			if (p->dynamic_info->jmprela_table != nullptr) {
				DbgDumpRela(folder_str, p->dynamic_info->jmprela_table,
				            p->dynamic_info->jmprela_table_size, p->dynamic_info->str_table,
				            "jmprela_table.txt");
			}
			if (p->dynamic_info->rela_table != nullptr) {
				DbgDumpRela(folder_str, p->dynamic_info->rela_table,
				            p->dynamic_info->rela_table_total_size, p->dynamic_info->str_table,
				            "rela_table.txt");
			}
		}

		if (p->export_symbols != nullptr) {
			p->export_symbols->DbgDump(folder_str, "export_symbols.txt");
		}
		if (p->import_symbols != nullptr) {
			p->import_symbols->DbgDump(folder_str, "import_symbols.txt");
		}
	}
}

void RuntimeLinker::RelocateAll() {
	// EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	for (auto* p: m_programs) {
		Relocate(p);
	}
}

void RuntimeLinker::RelocateProgram(Program* program) {
	Common::LockGuard lock(m_mutex);

	EXIT_IF(program == nullptr);
	EXIT_IF(std::find(m_programs.begin(), m_programs.end(), program) == m_programs.end());

	RelocateAll();
	if (!GamePatch::ApplyPending(program)) {
		EXIT("Failed to apply pending game cheat\n");
	}
}

void RuntimeLinker::UnloadProgram(Program* program) {
	// EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	auto it = std::find(m_programs.begin(), m_programs.end(), program);
	EXIT_IF(it == m_programs.end());
	m_programs.erase(it);

	for (auto* importer: m_programs) {
		const auto& info = *importer->dynamic_info;
		const auto rela_count =
		    static_cast<uint32_t>(info.rela_table_total_size / sizeof(Elf64_Rela));
		ForEachRelocation(importer, [&](Elf64_Rela* r, uint32_t index, bool jmprela) {
			const auto bit_index = (jmprela ? rela_count : 0) + index;
			auto&      bits      = importer->rela_bits[bit_index >> 3u];
			const auto mask      = 1u << (bit_index & 7u);
			const auto type      = r->GetType();
			if ((bits & mask) == 0 || (type != R_X86_64_64 && type != R_X86_64_GLOB_DAT &&
			                           type != R_X86_64_JUMP_SLOT)) {
				return;
			}
			const auto& symbol = info.symbol_table[r->GetSymbol()];
			if (symbol.GetBind() != STB_GLOBAL && symbol.GetBind() != STB_WEAK) {
				return;
			}
			const auto value =
			    *reinterpret_cast<const uint64_t*>(importer->base_vaddr + r->r_offset);
			const auto address = value - (type == R_X86_64_64 ? r->r_addend : 0);
			if (address < program->base_vaddr ||
			    address >= program->base_vaddr + program->mapped_size) {
				return;
			}
			SymbolType symbol_type;
			switch (symbol.GetType()) {
				case STT_NOTYPE: symbol_type = SymbolType::NoType; break;
				case STT_FUNC: symbol_type = SymbolType::Func; break;
				case STT_OBJECT: symbol_type = SymbolType::Object; break;
				default: return;
			}
			const std::string name = info.str_table + symbol.st_name;
			if (program->export_symbols->FindByNid(name.substr(0, name.find('#')), symbol_type,
			                                       address) != nullptr) {
				bits &= ~mask;
				if (RelocateRecord(index, r, importer, jmprela)) {
					bits |= mask;
				}
			}
		});
	}
	DeleteProgram(program);
}

RuntimeLinker::RuntimeLinker(): m_symbols(std::make_unique<SymbolDatabase>()) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
}

RuntimeLinker::~RuntimeLinker() {
	Clear();
}

Program* RuntimeLinker::LoadProgram(const std::filesystem::path& elf_name) {
	KYTY_PROFILER_FUNCTION();

	Common::LockGuard lock(m_mutex);

	static int32_t id_seq = 0;

	LOGF("Loading: %s\n", Common::PathToString(elf_name).c_str());

	auto  program_owner = std::make_unique<Program>();
	auto* program       = program_owner.get();

	program->rt        = this;
	program->file_name = elf_name;
	program->unique_id = ++id_seq;

	program->elf = std::make_unique<Elf64>();
	program->elf->Open(elf_name);

	if (program->elf->IsValid()) {
		LoadProgramToMemory(program);
		ParseProgramDynamicInfo(program);
		CreateSymbolDatabase(program);
	} else {
		EXIT("elf is not valid: %s\n", Common::PathToString(elf_name).c_str());
	}

	m_programs.push_back(program_owner.release());

	if (!program->elf->IsShared()) {
		program->fail_if_global_not_resolved = false;
		Libs::LibKernel::SetProgName(elf_name.filename().string());
	}

	if (Common::ToLower(Common::DirectoryWithoutFilename(Common::PathToGenericString(elf_name)))
	        .ends_with("_module/")) {
		program->fail_if_global_not_resolved = false;
	}

	return program;
}

void RuntimeLinker::SaveMainProgram(const std::filesystem::path& elf_name) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	for (const auto* p: m_programs) {
		EXIT_IF(p->elf == nullptr);

		if (!p->elf->IsShared()) {
			p->elf->Save(elf_name);
			break;
		}
	}
}

void RuntimeLinker::SaveProgram(Program* program, const std::filesystem::path& elf_name) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	if (auto it = std::find(m_programs.begin(), m_programs.end(), program);
	    it != m_programs.end()) {
		EXIT_IF((*it)->elf == nullptr);

		(*it)->elf->Save(elf_name);
	} else {
		EXIT("program not found");
	}
}

void RuntimeLinker::Execute(const std::filesystem::path& game_patch) {
	KYTY_PROFILER_THREAD("Thread_Main");

	Libs::LibKernel::PthreadInitSelfForMainThread();
	auto* main_stack_top = Libs::LibKernel::PthreadCreateMainGuestStack();

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	// Guest code has no Windows stack probes and may jump over the guard page. Module
	// initializers execute on the host stack too, so grow it before calling any guest code.
	size_t expanded_size = 0;
	while (expanded_size < static_cast<size_t>(768) * 1024) {
		const auto stack = SysStackUsage();
		*reinterpret_cast<uint32_t*>(stack.guard_addr) = 0;
		expanded_size += stack.guard_size;
	}
#endif

	// The runtime automatically loads libc; other PRXs are requested by the application.
	const auto libc_path = Libs::LibKernel::FileSystem::GetRealFilename("/app0/sce_module/libc.prx");
	auto* libc = Common::File::IsFileExisting(libc_path) ? LoadProgram(libc_path) : nullptr;
	RelocateAll();

	if (!game_patch.empty()) {
		if (!GamePatch::Apply(game_patch, m_programs.empty() ? nullptr : m_programs.front(),
		                      m_programs)) {
			EXIT("Failed to apply game cheat\n");
		}
	}
	CreateThreadTls();
	Common::WriteFpEnv(Common::GuestFpEnv);
	if (libc != nullptr && libc->dynamic_info->init_vaddr != 0) {
		StartModule(libc, 0, nullptr, nullptr);
	}

	LOGF_COLOR(Log::Color::BrightYellow, "---\n--- Execute: %s\n---\n", "Main");

	if (auto entry = GetEntry(); entry != 0) {
		const auto& arguments = Config::GetGuestArguments();
		const auto params_size = offsetof(EntryParams, argv) +
		                         (arguments.size() + 2) * sizeof(const char*);
		auto* params = reinterpret_cast<EntryParams*>(
		    (reinterpret_cast<uintptr_t>(main_stack_top) - params_size - 0x100u) &
		    ~static_cast<uintptr_t>(0x0f));
		std::memset(params, 0, params_size);
		for (const auto& argument: arguments) {
			params->argv[params->argc++] = argument.c_str();
		}

		LOGF("stack_addr = %" PRIx64 "\n", reinterpret_cast<uint64_t>(params));

		RunEntry(entry, params, ProgramExitHandler,
		         reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(params) - 0x1000u));
	}
}

void RuntimeLinker::Clear() {
	// EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);
	GamePatch::Clear();

	for (auto* p: m_programs) {
		DeleteProgram(p);
	}
	m_programs.clear();
	for (const auto page: g_unresolved_stub_thunk_pages) {
		EXIT_IF(!Libs::LibKernel::Memory::FreeGuestMemory(page, UNRESOLVED_STUB_PAGE_SIZE));
	}
	g_unresolved_stub_thunk_pages.clear();
	g_unresolved_stub_thunk_offset = 0;
	g_stubbed_imports.clear();
	g_unresolved_stub_call_log_count.store(0);
	if (g_gta6_heartbeat_thunk_page != 0) {
		EXIT_IF(!Libs::LibKernel::Memory::FreeGuestMemory(g_gta6_heartbeat_thunk_page,
		                                                  Gta6HeartbeatThunkPageSize));
		g_gta6_heartbeat_thunk_page = 0;
	}
	if (g_invalid_memory != 0) {
		EXIT_IF(!Libs::LibKernel::Memory::FreeGuestMemory(g_invalid_memory, 4096));
		g_invalid_memory = 0;
	}
	g_tls_main_program  = nullptr;
	g_desired_base_addr = SYSTEM_RESERVED + CODE_BASE_OFFSET;
	m_symbols.reset();
}

void RuntimeLinker::Resolve(const std::string& name, SymbolType type, Program* program,
                            SymbolRecord* out_info, bool* bind_self) {
	KYTY_PROFILER_FUNCTION();

	Common::LockGuard lock(m_mutex);

	EXIT_IF(out_info == nullptr);

	auto ids = Common::Split(name, '#');

	if (bind_self != nullptr) {
		*bind_self = false;
	}

	*out_info = {.name = name};
	if (ids.size() != 3) {
		return;
	}

	// The PS5 binds an import by NID, library name and module name.
	const LibraryId* l = FindLibrary(*program, ids.at(1));
	const ModuleId*  m = FindModule(*program, ids.at(2));
	EXIT_IF(l == nullptr || m == nullptr);

	auto find = [&](const SymbolResolve& key) {
		if (const auto* rec = m_symbols->Find(key); rec != nullptr) {
			*out_info = *rec;
			return true;
		}
		for (auto* p: m_programs) {
			if (const auto* rec = p->export_symbols->Find(key); rec != nullptr) {
				*out_info = *rec;
				if (bind_self != nullptr) {
					*bind_self = (p == program);
				}
				return true;
			}
		}
		return false;
	};

	const SymbolResolve sr {ids.at(0), l->name, m->name, type};
	// libc exports the LibcInternal functions under the same NIDs; it serves a LibcInternal import
	// nothing else exports.
	if (find(sr) || (l->name == "libSceLibcInternal" && find({sr.name, "libc", "libc", type}))) {
		return;
	}
	out_info->name = SymbolDatabase::GenerateName(sr);
}

uint64_t RuntimeLinker::ReadFromElf(Program* program, uint64_t vaddr) {
	EXIT_IF(program == nullptr);
	EXIT_IF(program->base_vaddr == 0 || program->base_size == 0);
	EXIT_IF(program->elf == nullptr);

	uint64_t ret = 0;

	const auto* ehdr = program->elf->GetEhdr();
	const auto* phdr = program->elf->GetPhdr();

	EXIT_IF(phdr == nullptr || ehdr == nullptr);

	for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
		if (phdr[i].p_memsz != 0 && (phdr[i].p_type == PT_LOAD || phdr[i].p_type == PT_OS_RELRO)) {
			uint64_t segment_addr      = phdr[i].p_vaddr + program->base_vaddr;
			uint64_t segment_file_size = phdr[i].p_filesz;

			if (vaddr >= segment_addr && vaddr < segment_addr + segment_file_size) {
				program->elf->LoadSegment(reinterpret_cast<uint64_t>(&ret),
				                          phdr[i].p_offset + vaddr - segment_addr, sizeof(ret));
				break;
			}
		}
	}

	return ret;
}

Program* RuntimeLinker::FindProgramById(int32_t id) {
	Common::LockGuard lock(m_mutex);

	// Id 0 is reserved for main program
	if (id == 0 && !m_programs.empty()) {
		return m_programs.front();
	}

	for (auto* p: m_programs) {
		if (p->unique_id == id) {
			return p;
		}
	}

	return nullptr;
}

std::vector<int32_t> RuntimeLinker::GetProgramIds() {
	Common::LockGuard    lock(m_mutex);
	std::vector<int32_t> ids(m_programs.size());
	std::ranges::transform(m_programs, ids.begin(), &Program::unique_id);
	return ids;
}

Program* RuntimeLinker::FindProgramByFileName(const std::filesystem::path& elf_name) {
	Common::LockGuard lock(m_mutex);

	auto fixed_name = Common::FixFilenameSlash(Common::PathToGenericString(elf_name));
	for (auto* p: m_programs) {
		if (Common::EqualNoCase(Common::FixFilenameSlash(Common::PathToGenericString(p->file_name)),
		                        fixed_name)) {
			return p;
		}
	}

	return nullptr;
}

Program* RuntimeLinker::FindProgramByAddr(uint64_t vaddr) {
	Common::LockGuard lock(m_mutex);

	for (auto* p: m_programs) {
		const auto* ehdr = p->elf->GetEhdr();
		const auto* phdr = p->elf->GetPhdr();

		EXIT_IF(phdr == nullptr || ehdr == nullptr);

		for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
			if (phdr[i].p_memsz != 0 &&
			    (phdr[i].p_type == PT_LOAD || phdr[i].p_type == PT_OS_RELRO)) {
				uint64_t segment_addr = phdr[i].p_vaddr + p->base_vaddr;
				uint64_t segment_size = GetAlignedSize(phdr + i);

				if (vaddr >= segment_addr && vaddr < segment_addr + segment_size) {
					return p;
				}
			}
		}
	}

	return nullptr;
}

void RuntimeLinker::StackTrace(uint64_t frame_ptr, uint64_t stack_ptr) {
	void* stack[20];
	int   depth = WalkGuestStack(frame_ptr, stack_ptr, stack, static_cast<int>(std::size(stack)));

	LOGF("Stack trace [thread = %d]:\n", Common::Thread::GetThreadIdUnique());

	for (int i = 0; i < depth; i++) {
		auto  vaddr = reinterpret_cast<uint64_t>(stack[i]);
		auto* p     = FindProgramByAddr(vaddr);
		LOGF("[%d] %016" PRIx64 ", off=%016" PRIx64 ", %s\n", i, vaddr,
		     (p == nullptr ? 0 : vaddr - p->base_vaddr),
		     (p == nullptr
		          ? "???"
		          : Common::FilenameWithoutDirectory(Common::PathToGenericString(p->file_name))
		                .c_str()));
	}
}

void RuntimeLinker::StopAllModules() {
	Common::LockGuard lock(m_mutex);

	for (auto* p: m_programs) {
		if (p->elf->IsShared() && p->dynamic_info->fini_vaddr != 0) {
			StopModule(p, 0, nullptr, nullptr);
		}
	}
}

int RuntimeLinker::StartModule(Program* program, size_t args, const void* argp,
                               module_func_t func) {
	EXIT_IF(program == nullptr);
	EXIT_IF(program->dynamic_info == nullptr);
	EXIT_IF(program->elf == nullptr);
	EXIT_IF(!program->elf->IsShared());

	EXIT_IF(std::find(m_programs.begin(), m_programs.end(), program) == m_programs.end());

	LOGF_COLOR(Log::Color::BrightYellow, "---\n--- Start module: %s\n---\n",
	           Common::PathToString(program->file_name).c_str());

	return reinterpret_cast<module_ini_fini_func_t>(program->dynamic_info->init_vaddr +
	                                                program->base_vaddr)(args, argp, func);
}

int RuntimeLinker::StopModule(Program* program, size_t args, const void* argp, module_func_t func) {
	EXIT_IF(program == nullptr);
	EXIT_IF(program->dynamic_info == nullptr);
	EXIT_IF(program->elf == nullptr);
	EXIT_IF(!program->elf->IsShared());

	EXIT_IF(std::find(m_programs.begin(), m_programs.end(), program) == m_programs.end());

	LOGF_COLOR(Log::Color::BrightYellow, "---\n--- Stop module: %s\n---\n",
	           Common::PathToString(program->file_name).c_str());

	int result = reinterpret_cast<module_ini_fini_func_t>(program->dynamic_info->fini_vaddr +
	                                                      program->base_vaddr)(args, argp, func);

	Libs::LibKernel::PthreadDeleteStaticObjects(program);

	return result;
}

constexpr uint64_t GUEST_PAGE_SIZE = 0x4000;

static uint64_t CalcBaseSize(const Elf64_Ehdr* ehdr, const Elf64_Phdr* phdr) {
	uint64_t base_size = 0;
	for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
		if (phdr[i].p_memsz != 0 && (phdr[i].p_type == PT_LOAD || phdr[i].p_type == PT_OS_RELRO)) {
			uint64_t last_addr = phdr[i].p_vaddr + GetAlignedSize(phdr + i);
			if (last_addr > base_size) {
				base_size = last_addr;
			}
		}
	}
	return base_size;
}

// A module's E, R and RW LOAD segments use flexible memory in 16 KiB pages; GNU_RELRO adds none
// since it lies inside an RW LOAD.
uint64_t CalcFlexibleMemorySize(const Elf64_Phdr* phdr, Elf64_Half phnum) {
	uint64_t size = 0;
	for (Elf64_Half i = 0; i < phnum; i++) {
		const auto flags = phdr[i].p_flags;
		if (phdr[i].p_type == PT_LOAD &&
		    (flags == PF_X || flags == PF_R || flags == (PF_R | PF_W))) {
			size += AlignUp(phdr[i].p_memsz, GUEST_PAGE_SIZE);
		}
	}
	return size;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
void RuntimeLinker::LoadProgramToMemory(Program* program) {
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(program == nullptr || program->base_vaddr != 0 || program->base_size != 0 ||
	        program->elf == nullptr);

	// static uint64_t desired_base_addr = DESIRED_BASE_ADDR;

	bool is_shared   = program->elf->IsShared();
	bool is_next_gen = program->elf->IsNextGen();

	EXIT_NOT_IMPLEMENTED(!is_shared && !is_next_gen);

	const auto* ehdr = program->elf->GetEhdr();
	const auto* phdr = program->elf->GetPhdr();

	EXIT_IF(phdr == nullptr || ehdr == nullptr);

	program->base_size = CalcBaseSize(ehdr, phdr);
	EXIT_IF(program->base_size > UINT64_MAX - (GUEST_PAGE_SIZE - 1));
	program->base_size_aligned = AlignUp(program->base_size, GUEST_PAGE_SIZE);

	program->mapped_size   = program->base_size_aligned;
	const bool emulate_amd = Config::AmdCpuEnabled();
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	const bool protect_memory_faults = Config::RedZoneProtectionEnabled();
#else
	const bool protect_memory_faults = false;
#endif
	const uint64_t tsc_multiplier =
	    Config::GuestTscEnabled() ? Libs::LibKernel::KernelGuestTscMultiplier() : 0;
	const bool patch_guest_instructions =
	    protect_memory_faults || emulate_amd || tsc_multiplier != 0;

	constexpr uint64_t INSTRUCTION_TRAMPOLINE_SIZE = 8u * 1024u * 1024u;
	if (patch_guest_instructions) {
		EXIT_IF(INSTRUCTION_TRAMPOLINE_SIZE > UINT64_MAX - program->mapped_size);
		program->mapped_size += INSTRUCTION_TRAMPOLINE_SIZE;
	}

	program->base_vaddr = Libs::LibKernel::Memory::AllocateProgramMemory(
	    g_desired_base_addr, program->mapped_size, Common::VirtualMemory::Mode::ExecuteReadWrite,
	    Common::PathToString(program->file_name.filename()).c_str());
	EXIT_IF(program->base_vaddr == 0);
	program->flexible_size = CalcFlexibleMemorySize(phdr, ehdr->e_phnum);
	Libs::LibKernel::Memory::ChargeFlexibleMemory(program->flexible_size);

	if (patch_guest_instructions) {
		const auto trampoline_addr           = program->base_vaddr + program->base_size_aligned;
		program->instruction_trampoline_size = INSTRUCTION_TRAMPOLINE_SIZE;
		RegisterGuestInstructionPatchModule(
		    reinterpret_cast<void*>(program->base_vaddr), program->base_size_aligned,
		    reinterpret_cast<void*>(trampoline_addr), program->instruction_trampoline_size);
	}

	g_desired_base_addr += CODE_BASE_INCR * (1 + program->mapped_size / CODE_BASE_INCR);

	EXIT_IF(program->base_size_aligned < program->base_size);
	LOGF("base_vaddr             = 0x%016" PRIx64 "\n"
	     "base_size              = 0x%016" PRIx64 "\n"
	     "base_size_aligned      = 0x%016" PRIx64 "\n"
	     "mapped_size            = 0x%016" PRIx64 "\n",
	     program->base_vaddr, program->base_size, program->base_size_aligned, program->mapped_size);

	if (!Common::HostException::InstallHandler(KytyExceptionHandler)) {
		EXIT("Failed to install the required vectored exception handler\n");
	}

	std::vector<std::pair<uint64_t, uint64_t>> executable_segments;
	uint64_t                                   eh_frame_header_addr = 0;
	uint64_t                                   eh_frame_header_size = 0;

	for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
		if (phdr[i].p_memsz != 0 && (phdr[i].p_type == PT_LOAD || phdr[i].p_type == PT_OS_RELRO)) {
			uint64_t segment_addr        = phdr[i].p_vaddr + program->base_vaddr;
			uint64_t segment_file_size   = phdr[i].p_filesz;
			uint64_t segment_memory_size = GetAlignedSize(phdr + i);
			auto     mode                = GetMode(phdr[i].p_flags);

			LOGF("[%d] addr        = 0x%016" PRIx64 "\n"
			     "[%d] file_size   = %" PRIu64 "\n"
			     "[%d] memory_size = %" PRIu64 "\n"
			     "[%d] mode        = %s\n",
			     i, segment_addr, i, segment_file_size, i, segment_memory_size, i,
			     magic_enum::enum_name(mode));

			program->elf->LoadSegment(segment_addr, phdr[i].p_offset, segment_file_size);

			bool skip_protect = (phdr[i].p_type == PT_LOAD && is_next_gen &&
			                     mode == Common::VirtualMemory::Mode::NoAccess);

			if (Common::VirtualMemory::IsExecute(mode)) {
				PatchGuestCode(segment_addr, segment_memory_size);
				WidenGta6WatchdogTolerance(segment_addr, segment_memory_size);
				InstallGta6HeartbeatThunks(segment_addr, segment_memory_size);
				executable_segments.emplace_back(segment_addr, segment_file_size);
			}

			if (!skip_protect) {
				Libs::LibKernel::Memory::SetProgramMemoryProtection(segment_addr,
				                                                    segment_memory_size, mode);

				if (Common::VirtualMemory::IsExecute(mode)) {
					Common::VirtualMemory::FlushInstructionCache(segment_addr, segment_memory_size);
				}
			}
		}

		if (phdr[i].p_type == PT_TLS) {
			EXIT_IF(phdr[i].p_vaddr >= program->base_size);

			program->tls.image_vaddr = phdr[i].p_vaddr + program->base_vaddr;
			program->tls.init_size   = std::min(phdr[i].p_filesz, GetAlignedSize(phdr + i));
			program->tls.image_size  = GetAlignedSize(phdr + i);
			program->tls.index       = is_shared ? static_cast<uint32_t>(program->unique_id) : 0;

			LOGF("tls addr = 0x%016" PRIx64 "\n"
			     "tls init   = %" PRIu64 "\n"
			     "tls size   = %" PRIu64 "\n",
			     program->tls.image_vaddr, program->tls.init_size, program->tls.image_size);
		}

		if (phdr[i].p_type == PT_OS_PROCPARAM) {
			EXIT_IF(program->proc_param_vaddr != 0);
			EXIT_IF(phdr[i].p_vaddr >= program->base_size);

			program->proc_param_vaddr = phdr[i].p_vaddr + program->base_vaddr;
		}

		if (patch_guest_instructions && phdr[i].p_type == PT_GNU_EH_FRAME) {
			eh_frame_header_addr = phdr[i].p_vaddr + program->base_vaddr;
			eh_frame_header_size = phdr[i].p_memsz;
		}
	}

	if (patch_guest_instructions) {
		std::vector<uintptr_t> function_starts;
		const bool             have_function_starts =
		    DecodeEhFrameFunctionStarts(eh_frame_header_addr, eh_frame_header_size,
		                                &function_starts) &&
		    !function_starts.empty();
		const auto module_name = Common::PathToString(program->file_name.filename());
		if (!have_function_starts) {
			Log::WriteToConsoleAndLog(fmt::format(
			    "Guest instruction patches: {} not applied (function boundaries unavailable)\n",
			    module_name));
		}
		GuestInstructionPatchResult totals {};
		for (const auto& [segment_addr, segment_size]: executable_segments) {
			const auto result = PatchGuestInstructions(
			    segment_addr, segment_size, function_starts, protect_memory_faults, emulate_amd,
			    GetGuestInstructionHostFeatures(), tsc_multiplier);
			totals.reciprocal_sqrt += result.reciprocal_sqrt;
			totals.extrq += result.extrq;
			totals.insertq += result.insertq;
			totals.rdpid += result.rdpid;
			totals.clwb += result.clwb;
			totals.clzero += result.clzero;
			totals.rdtsc += result.rdtsc;
			if (protect_memory_faults) {
				LOGF("Windows guest red-zone patching: %s, functions=%" PRIu64 ", red_zone=%" PRIu64
				     ", memory=%" PRIu64 ", patched=%" PRIu64 ", short=%" PRIu64 ", stack=%" PRIu64
				     ", control=%" PRIu64 ", unrelocatable=%" PRIu64 "\n",
				     module_name.c_str(),
				     result.function_count, result.red_zone_function_count,
				     result.memory_instruction_count, result.patched_memory_instruction_count,
				     result.short_memory_instruction_count,
				     result.stack_dependent_memory_instruction_count,
				     result.control_flow_memory_instruction_count,
				     result.unrelocatable_memory_instruction_count);
			}
		}
		if (totals.rdtsc.found != 0) {
			Log::WriteToConsoleAndLog(
			    fmt::format("Guest TSC: {} (RDTSC/RDTSCP: native={}, skipped={})\n", module_name,
			                totals.rdtsc.native, totals.rdtsc.Skipped()));
		}
		if (emulate_amd && have_function_starts) {
			InstructionPatchCounts combined {};
			std::string            details;
			for (const auto& [name, counts]: {std::pair {"VRSQRTPS", totals.reciprocal_sqrt},
			                                  {"EXTRQ", totals.extrq},
			                                  {"INSERTQ", totals.insertq},
			                                  {"RDPID", totals.rdpid},
			                                  {"CLWB", totals.clwb},
			                                  {"CLZERO", totals.clzero}}) {
				combined += counts;
				if (!details.empty()) details += "; ";
				details += fmt::format("{}: native={}, trapped={}, skipped={}", name, counts.native,
				                       counts.trapped, counts.Skipped());
			}
			const auto  found   = combined.found;
			const auto  skipped = combined.Skipped();
			const char* status  = found == 0         ? "no matching instructions"
			                      : skipped == found ? "not patched"
			                      : skipped != 0     ? "partially patched"
			                                         : "patched";
			Log::WriteToConsoleAndLog(
			    fmt::format("AMD CPU compatibility: {} {} ({})\n", module_name, status, details));
		}
	}

	if (!is_shared) {
		g_tls_main_program = program;
	}

	LOGF("entry = 0x%016" PRIx64 "\n", program->elf->GetEntry() + program->base_vaddr);
}

void RuntimeLinker::DeleteProgram(Program* p) {
	auto program = std::unique_ptr<Program>(p);
	if (g_tls_main_program == program.get()) {
		g_tls_main_program = nullptr;
	}
	for (auto& record: g_stubbed_imports) {
		if (record.patch_vaddr >= program->base_vaddr &&
		    record.patch_vaddr < program->base_vaddr + program->mapped_size) {
			record.patch_vaddr = 0;
		}
	}

	if (program->base_vaddr != 0 || program->mapped_size != 0) {
		EXIT_IF(program->base_vaddr == 0 || program->mapped_size == 0);
		if (program->instruction_trampoline_size != 0) {
			UnregisterGuestInstructionPatchModule(reinterpret_cast<void*>(program->base_vaddr));
		}
		EXIT_IF(
		    !Libs::LibKernel::Memory::FreeGuestMemory(program->base_vaddr, program->mapped_size));
		Libs::LibKernel::Memory::ReleaseFlexibleMemory(program->flexible_size);
	}
}

void RuntimeLinker::ParseProgramDynamicInfo(Program* program) {
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(program == nullptr);
	EXIT_IF(program->elf == nullptr);
	EXIT_IF(program->dynamic_info != nullptr);

	program->dynamic_info = std::make_unique<DynamicInfo>();

	auto* elf = program->elf.get();

	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_HASH) && elf->HasDynValue(DT_HASH));
	GetDynDataOs(elf, &program->dynamic_info->hash_table, DT_OS_HASH);
	GetDynData(elf, program->base_vaddr, &program->dynamic_info->hash_table, DT_HASH);
	GetDynValue(elf, &program->dynamic_info->hash_table_size, DT_OS_HASHSZ);

	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_STRTAB) && elf->HasDynValue(DT_STRTAB));
	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_STRSZ) && elf->HasDynValue(DT_STRSZ));
	GetDynDataOs(elf, &program->dynamic_info->str_table, DT_OS_STRTAB);
	GetDynData(elf, program->base_vaddr, &program->dynamic_info->str_table, DT_STRTAB);
	GetDynValue(elf, &program->dynamic_info->str_table_size, DT_OS_STRSZ);
	GetDynValue(elf, &program->dynamic_info->str_table_size, DT_STRSZ);

	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_SYMTAB) && elf->HasDynValue(DT_SYMTAB));
	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_SYMENT) && elf->HasDynValue(DT_SYMENT));
	GetDynDataOs(elf, &program->dynamic_info->symbol_table, DT_OS_SYMTAB);
	GetDynData(elf, program->base_vaddr, &program->dynamic_info->symbol_table, DT_SYMTAB);
	GetDynValue(elf, &program->dynamic_info->symbol_table_total_size, DT_OS_SYMTABSZ);
	GetDynValue(elf, &program->dynamic_info->symbol_table_entry_size, DT_OS_SYMENT);
	GetDynValue(elf, &program->dynamic_info->symbol_table_entry_size, DT_SYMENT);

	GetDynPtr(elf, &program->dynamic_info->init_vaddr, DT_INIT);
	GetDynPtr(elf, &program->dynamic_info->fini_vaddr, DT_FINI);
	GetDynPtr(elf, &program->dynamic_info->init_array_vaddr, DT_INIT_ARRAY);
	GetDynPtr(elf, &program->dynamic_info->fini_array_vaddr, DT_FINI_ARRAY);
	GetDynPtr(elf, &program->dynamic_info->preinit_array_vaddr, DT_PREINIT_ARRAY);
	GetDynValue(elf, &program->dynamic_info->init_array_size, DT_INIT_ARRAYSZ);
	GetDynValue(elf, &program->dynamic_info->fini_array_size, DT_FINI_ARRAYSZ);
	GetDynValue(elf, &program->dynamic_info->preinit_array_size, DT_PREINIT_ARRAYSZ);

	Elf64_Sxword jmprel_type = 0;
	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_PLTREL) && elf->HasDynValue(DT_PLTREL));
	GetDynValue(elf, &jmprel_type, DT_OS_PLTREL);
	GetDynValue(elf, &jmprel_type, DT_PLTREL);

	EXIT_NOT_IMPLEMENTED(jmprel_type != DT_RELA);
	if (jmprel_type == DT_RELA) {
		EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_JMPREL) && elf->HasDynValue(DT_JMPREL));
		EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_PLTRELSZ) && elf->HasDynValue(DT_PLTRELSZ));
		GetDynDataOs(elf, &program->dynamic_info->jmprela_table, DT_OS_JMPREL);
		GetDynData(elf, program->base_vaddr, &program->dynamic_info->jmprela_table, DT_JMPREL);
		GetDynValue(elf, &program->dynamic_info->jmprela_table_size, DT_OS_PLTRELSZ);
		GetDynValue(elf, &program->dynamic_info->jmprela_table_size, DT_PLTRELSZ);
	}

	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_RELA) && elf->HasDynValue(DT_RELA));
	GetDynDataOs(elf, &program->dynamic_info->rela_table, DT_OS_RELA);
	GetDynData(elf, program->base_vaddr, &program->dynamic_info->rela_table, DT_RELA);
	GetDynValue(elf, &program->dynamic_info->rela_table_total_size, DT_OS_RELASZ);
	GetDynValue(elf, &program->dynamic_info->rela_table_total_size, DT_RELASZ);
	GetDynValue(elf, &program->dynamic_info->rela_table_entry_size, DT_OS_RELAENT);
	GetDynValue(elf, &program->dynamic_info->rela_table_entry_size, DT_RELAENT);
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->rela_table_total_size % sizeof(Elf64_Rela) != 0 ||
	                     program->dynamic_info->jmprela_table_size % sizeof(Elf64_Rela) != 0);
	const auto rela_count = program->dynamic_info->rela_table_total_size / sizeof(Elf64_Rela);
	const auto jmprela_count = program->dynamic_info->jmprela_table_size / sizeof(Elf64_Rela);
	program->rela_bits.resize((rela_count + jmprela_count + 7u) / 8u);

	GetDynValue(elf, &program->dynamic_info->relative_count, DT_RELACOUNT);

	GetDynValue(elf, &program->dynamic_info->debug, DT_DEBUG);
	GetDynValue(elf, &program->dynamic_info->flags, DT_FLAGS);
	GetDynValue(elf, &program->dynamic_info->textrel, DT_TEXTREL);

	EXIT_NOT_IMPLEMENTED(program->dynamic_info->debug != 0);
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->textrel != 0);

	uint64_t so_name = 0;
	GetDynValue(elf, &so_name, DT_SONAME);
	program->dynamic_info->so_name = program->dynamic_info->str_table + so_name;

	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_NEEDED_MODULE) &&
	                     elf->HasDynValue(DT_OS_NEEDED_MODULE_1));
	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_MODULE_INFO) &&
	                     elf->HasDynValue(DT_OS_MODULE_INFO_1));
	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_IMPORT_LIB) &&
	                     elf->HasDynValue(DT_OS_IMPORT_LIB_1));
	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_EXPORT_LIB) &&
	                     elf->HasDynValue(DT_OS_EXPORT_LIB_1));
	GetDynModules(elf, &program->dynamic_info->import_modules, program->dynamic_info->str_table,
	              DT_OS_NEEDED_MODULE);
	GetDynModules(elf, &program->dynamic_info->import_modules, program->dynamic_info->str_table,
	              DT_OS_NEEDED_MODULE_1);
	GetDynModules(elf, &program->dynamic_info->export_modules, program->dynamic_info->str_table,
	              DT_OS_MODULE_INFO);
	GetDynModules(elf, &program->dynamic_info->export_modules, program->dynamic_info->str_table,
	              DT_OS_MODULE_INFO_1);
	GetDynLibs(elf, &program->dynamic_info->import_libs, program->dynamic_info->str_table,
	           DT_OS_IMPORT_LIB);
	GetDynLibs(elf, &program->dynamic_info->import_libs, program->dynamic_info->str_table,
	           DT_OS_IMPORT_LIB_1);
	GetDynLibs(elf, &program->dynamic_info->export_libs, program->dynamic_info->str_table,
	           DT_OS_EXPORT_LIB);
	GetDynLibs(elf, &program->dynamic_info->export_libs, program->dynamic_info->str_table,
	           DT_OS_EXPORT_LIB_1);
}

void RuntimeLinker::Relocate(Program* program) {
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(program == nullptr);

	if (g_invalid_memory == 0) {
		g_invalid_memory = Libs::LibKernel::Memory::AllocateRuntimeMemory(
		    INVALID_MEMORY, 4096, Common::VirtualMemory::Mode::NoAccess, "invalid_memory", true);
		EXIT_NOT_IMPLEMENTED(g_invalid_memory == 0);
	}

	LOGF_COLOR(Log::Color::White, "--- Relocate program: %s ---\n",
	           Common::PathToString(program->file_name).c_str());

	EXIT_NOT_IMPLEMENTED(program->dynamic_info->symbol_table_entry_size != sizeof(Elf64_Sym));
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->rela_table_entry_size != sizeof(Elf64_Rela));
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->jmprela_table == nullptr);
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->rela_table == nullptr);
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->symbol_table == nullptr);

	const auto rela_count = static_cast<uint32_t>(
	    program->dynamic_info->rela_table_total_size / sizeof(Elf64_Rela));

	ForEachRelocation(program, [&](Elf64_Rela* r, uint32_t index, bool jmprela) {
		const auto bit_index = (jmprela ? rela_count : 0) + index;
		if ((program->rela_bits[bit_index >> 3u] & (1u << (bit_index & 7u))) == 0 &&
		    RelocateRecord(index, r, program, jmprela)) {
			program->rela_bits[bit_index >> 3u] |= 1u << (bit_index & 7u);
		}
	});
}

const ModuleId* RuntimeLinker::FindModule(const Program& program, const std::string& id) {
	const auto& import_modules = program.dynamic_info->import_modules;

	if (auto it = std::find_if(import_modules.begin(), import_modules.end(),
	                           [&id](const auto& module) { return module.id == id; });
	    it != import_modules.end()) {
		return &(*it);
	}

	const auto& export_modules = program.dynamic_info->export_modules;

	if (auto it = std::find_if(export_modules.begin(), export_modules.end(),
	                           [&id](const auto& module) { return module.id == id; });
	    it != export_modules.end()) {
		return &(*it);
	}

	return nullptr;
}

const LibraryId* RuntimeLinker::FindLibrary(const Program& program, const std::string& id) {
	const auto& import_libs = program.dynamic_info->import_libs;

	if (auto it = std::find_if(import_libs.begin(), import_libs.end(),
	                           [&id](const auto& lib) { return lib.id == id; });
	    it != import_libs.end()) {
		return &(*it);
	}

	const auto& export_libs = program.dynamic_info->export_libs;

	if (auto it = std::find_if(export_libs.begin(), export_libs.end(),
	                           [&id](const auto& lib) { return lib.id == id; });
	    it != export_libs.end()) {
		return &(*it);
	}

	return nullptr;
}

void RuntimeLinker::CreateSymbolDatabase(Program* program) {
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(program == nullptr);
	EXIT_IF(program->export_symbols != nullptr);
	EXIT_IF(program->import_symbols != nullptr);

	program->export_symbols = std::make_unique<SymbolDatabase>();
	program->import_symbols = std::make_unique<SymbolDatabase>();

	auto syms = [](Program* program, SymbolDatabase* symbols, bool is_export) {
		if (program->dynamic_info->symbol_table == nullptr ||
		    program->dynamic_info->str_table == nullptr) {
			return;
		}

		for (auto* sym = program->dynamic_info->symbol_table;
		     reinterpret_cast<uint8_t*>(sym) <
		     reinterpret_cast<uint8_t*>(program->dynamic_info->symbol_table) +
		         program->dynamic_info->symbol_table_total_size;
		     sym++) {
			std::string id   = std::string(program->dynamic_info->str_table + sym->st_name);
			auto        bind = sym->GetBind();
			auto        type = sym->GetType();
			auto        ids  = Common::Split(id, '#');

			if (ids.size() == 3) {
				const auto* l = FindLibrary(*program, ids.at(1));
				const auto* m = FindModule(*program, ids.at(2));

				if (l != nullptr && m != nullptr && (bind == STB_GLOBAL || bind == STB_WEAK) &&
				    (type == STT_FUNC || type == STT_OBJECT || type == STT_NOTYPE) &&
				    is_export == (sym->st_value != 0)) {
					SymbolResolve sr {};
					sr.name    = ids.at(0);
					sr.library = l->name;
					sr.module  = m->name;
					switch (type) {
						case STT_NOTYPE: sr.type = SymbolType::NoType; break;
						case STT_FUNC: sr.type = SymbolType::Func; break;
						case STT_OBJECT: sr.type = SymbolType::Object; break;
						default: sr.type = SymbolType::Unknown; break;
					}
					symbols->Add(sr, (is_export ? sym->st_value + program->base_vaddr : 0));
				}
			}
		}
	};

	syms(program, program->export_symbols.get(), true);
	syms(program, program->import_symbols.get(), false);
}

void RuntimeLinker::SetApplicationHeapApi(void* const api[10]) {
	Common::LockGuard lock(m_mutex);

	if (api == nullptr || api[0] == nullptr || api[1] == nullptr) {
		m_application_heap_malloc         = nullptr;
		m_application_heap_free           = nullptr;
		m_application_heap_posix_memalign = nullptr;
		return;
	}

	m_application_heap_malloc = reinterpret_cast<application_heap_malloc_func_t>(api[0]);
	m_application_heap_free   = reinterpret_cast<application_heap_free_func_t>(api[1]);
	m_application_heap_posix_memalign =
	    reinterpret_cast<application_heap_posix_memalign_func_t>(api[6]);
}

void* RuntimeLinker::ApplicationHeapMemalign(uint64_t alignment, uint64_t size) {
	Common::LockGuard lock(m_mutex);

	if (m_application_heap_posix_memalign != nullptr) {
		void* ptr = nullptr;
		return m_application_heap_posix_memalign(&ptr, alignment, size) == 0 ? ptr : nullptr;
	}

	return nullptr;
}

void* RuntimeLinker::ApplicationHeapMalloc(uint64_t size) {
	Common::LockGuard lock(m_mutex);

	return m_application_heap_malloc != nullptr ? m_application_heap_malloc(size) : nullptr;
}

} // namespace Loader
