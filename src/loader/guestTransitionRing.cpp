#include "loader/guestTransitionRing.h"

#include "common/timer.h"

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#include <windows.h>
#endif

namespace Loader {

namespace {

struct RingState {
	std::atomic<uint64_t> index {0};
	std::atomic<uint64_t> agc_total {0};
	std::atomic<bool>     snapshot_claimed {false};
	int (*thread_id_source)() = nullptr;
	std::array<TransitionRingEntry, TransitionRingCapacity> entries {};
};

RingState g_ring;

constexpr uint32_t ParseSeconds(const char* name) {
	const char* text = std::getenv(name);
	if (text == nullptr) {
		return 0;
	}
	const auto value = std::strtoul(text, nullptr, 10);
	return static_cast<uint32_t>(std::min<uint64_t>(value, 3600u));
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
bool IsReadable(uint64_t address, uint64_t size) {
	uint64_t current = address;
	const uint64_t end = address + size;
	if (end < address) {
		return false;
	}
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
		current = std::min<uint64_t>(region_end, end);
	}
	return true;
}
#else
bool IsReadable(uint64_t /*address*/, uint64_t /*size*/) {
	return false;
}
#endif

// The guest return address of the frame that owns the heartbeat store ([rbp+8]); every
// writer function establishes rbp in its prologue. Zero when rbp is not a guest frame.
uint64_t FrameReturnAddress(uint64_t frame_pointer) {
	if (frame_pointer < 0x1000u || !IsReadable(frame_pointer + 8, 8)) {
		return 0;
	}
	uint64_t caller = 0;
	std::memcpy(&caller, reinterpret_cast<const void*>(frame_pointer + 8), sizeof(caller));
	return caller >= 0x900000000ull && caller < 0x9c0000000ull ? caller : 0;
}

void Put32(uint8_t* out, size_t offset, uint32_t value) {
	std::memcpy(out + offset, &value, sizeof(value));
}

} // namespace

bool TransitionRingEnabled() {
	static const bool enabled = std::getenv("KYTY_GTA6_TRANSITION_RING") != nullptr;
	return enabled;
}

uint32_t TransitionRingEarlyStopSeconds() {
	static const uint32_t seconds = ParseSeconds("KYTY_GTA6_EARLY_STOP_IDLE_S");
	return seconds;
}

uint32_t TransitionRingPauseSnapshotSeconds() {
	static const uint32_t seconds = ParseSeconds("KYTY_GTA6_PAUSE_SNAPSHOT_S");
	return seconds;
}

void TransitionRingSetThreadIdSource(int (*source)()) {
	g_ring.thread_id_source = source;
}

void TransitionRingResetForTest() {
	g_ring.index.store(0, std::memory_order_relaxed);
	g_ring.agc_total.store(0, std::memory_order_relaxed);
	g_ring.snapshot_claimed.store(false, std::memory_order_relaxed);
	for (auto& entry: g_ring.entries) {
		entry.sequence.store(0, std::memory_order_relaxed);
	}
}

void KYTY_SYSV_ABI TransitionRingRecordHeartbeat(uint32_t site, uint64_t previous, uint64_t value,
                                                 uint64_t frame_pointer) {
	const auto index = g_ring.index.fetch_add(1, std::memory_order_relaxed);
	const auto now = Common::SteadyNs();
	const auto caller = FrameReturnAddress(frame_pointer);
	const auto thread =
	    g_ring.thread_id_source != nullptr ? static_cast<uint32_t>(g_ring.thread_id_source()) : 0u;
	auto& entry = g_ring.entries[index & (TransitionRingCapacity - 1)];
	entry.host_ns = now;
	entry.previous = previous;
	entry.value = value;
	entry.caller = caller;
	entry.work = 0;
	entry.submission = 0;
	entry.kind = static_cast<uint32_t>(TransitionRingKind::Heartbeat);
	entry.site = site;
	entry.thread = thread;
	entry.queue = 0;
	entry.sequence.store(index + 1, std::memory_order_release);
}

void TransitionRingRecordAgc(TransitionRingKind kind, uint32_t api, uint32_t queue,
                             uint64_t submission, uint32_t thread, uint64_t caller,
                             uint64_t packet, uint64_t work) {
	const auto index = g_ring.index.fetch_add(1, std::memory_order_relaxed);
	g_ring.agc_total.fetch_add(1, std::memory_order_relaxed);
	auto& entry = g_ring.entries[index & (TransitionRingCapacity - 1)];
	entry.host_ns = Common::SteadyNs();
	entry.previous = 0;
	entry.value = packet;
	entry.caller = caller;
	entry.work = work;
	entry.submission = submission;
	entry.kind = static_cast<uint32_t>(kind);
	entry.site = api;
	entry.thread = thread;
	entry.queue = queue;
	entry.sequence.store(index + 1, std::memory_order_release);
}

size_t TransitionRingCopy(TransitionRingEntry* out, size_t capacity) {
	if (out == nullptr || capacity == 0) {
		return 0;
	}
	const auto total = g_ring.index.load(std::memory_order_acquire);
	const auto first = total > TransitionRingCapacity ? total - TransitionRingCapacity : 0;
	size_t count = 0;
	for (uint64_t i = first; i < total && count < capacity; i++) {
		auto& entry = g_ring.entries[i & (TransitionRingCapacity - 1)];
		if (entry.sequence.load(std::memory_order_acquire) != i + 1) {
			continue;
		}
		auto& dst = out[count++];
		dst.sequence.store(i + 1, std::memory_order_relaxed);
		dst.host_ns = entry.host_ns;
		dst.previous = entry.previous;
		dst.value = entry.value;
		dst.caller = entry.caller;
		dst.work = entry.work;
		dst.submission = entry.submission;
		dst.kind = entry.kind;
		dst.site = entry.site;
		dst.thread = entry.thread;
		dst.queue = entry.queue;
	}
	return count;
}

uint64_t TransitionRingTotal() {
	return g_ring.index.load(std::memory_order_acquire);
}

uint64_t TransitionRingAgcTotal() {
	return g_ring.agc_total.load(std::memory_order_acquire);
}

bool IsWithinCallRel32(uint64_t from, uint64_t to) {
	const auto distance = static_cast<int64_t>(to) - static_cast<int64_t>(from);
	return distance >= INT32_MIN && distance <= INT32_MAX;
}

bool IsHeartbeatStoreAt(const uint8_t* code, uint64_t site_address, uint64_t heartbeat_address) {
	if (code == nullptr || code[0] != 0x48 || code[1] != 0x89 || code[2] != 0x05) {
		return false;
	}
	int32_t displacement = 0;
	std::memcpy(&displacement, code + 3, sizeof(displacement));
	return static_cast<uint64_t>(static_cast<int64_t>(site_address) +
	                             static_cast<int64_t>(TransitionHeartbeatStoreSize) + displacement) ==
	       heartbeat_address;
}

bool BuildTransitionSiteCall(uint64_t site_address, uint64_t thunk_address, uint8_t* out,
                             size_t out_size) {
	if (out == nullptr || out_size < TransitionHeartbeatStoreSize ||
	    !IsWithinCallRel32(site_address + 5, thunk_address)) {
		return false;
	}
	out[0] = 0xe8; // call rel32
	Put32(out, 1, static_cast<uint32_t>(static_cast<int32_t>(
	                  static_cast<int64_t>(thunk_address) - static_cast<int64_t>(site_address + 5))));
	out[5] = 0x90;
	out[6] = 0x90;
	return true;
}

bool BuildTransitionThunk(uint64_t thunk_address, uint32_t site, uint64_t heartbeat_address,
                          uint64_t recorder, uint8_t* out, size_t out_size) {
	if (out == nullptr || out_size < TransitionThunkSize || recorder == 0) {
		return false;
	}
	// Emitted with recorded marks so the rip-relative fields cannot drift. Layout:
	//   push rax/rcx/rdx/rsi/rdi/r8-r11; pushfq; r11 = rsp; align rsp; 0x120 frame holding
	//   the saved rsp at +0x100; save xmm0-15; edi = site, rsi = [heartbeat] (previous),
	//   rdx = rax (new), rcx = rbp; call [slot] (SysV recorder); restore xmm0-15;
	//   rsp = [rsp+0x100]; popfq; pop; the original `mov qword [heartbeat], rax`; ret;
	//   8-byte recorder slot.
	// The recorder is called with the SysV ABI like every HLE import, so it may clobber any
	// caller-saved register and xmm register; the thunk therefore saves the low 128 bits of
	// xmm0-15 and keeps the saved stack pointer in its own frame, not in a register.
	uint8_t  code[TransitionThunkSize] {};
	size_t   size = 0;
	uint32_t marks[8] {};
	int      mark_count = 0;
	const auto emit = [&](std::initializer_list<uint8_t> bytes) {
		for (const auto byte: bytes) {
			code[size++] = byte;
		}
	};
	const auto mark = [&] {
		marks[mark_count++] = static_cast<uint32_t>(size);
	};
	const auto save_restore_xmm = [&](uint8_t opcode) {
		emit({0x49, 0x89, 0xe2}); // mov r10, rsp
		for (uint8_t i = 0; i < 8; i++) {
			emit({0x41, 0x0f, opcode, static_cast<uint8_t>(0x42 | (i << 3)),
			      static_cast<uint8_t>(0x10 * i)});
		}
		emit({0x49, 0x81, 0xc2, 0x80, 0x00, 0x00, 0x00}); // add r10, 0x80
		for (uint8_t i = 0; i < 8; i++) {
			emit({0x45, 0x0f, opcode, static_cast<uint8_t>(0x42 | (i << 3)),
			      static_cast<uint8_t>(0x10 * i)});
		}
	};

	emit({0x50, 0x51, 0x52, 0x56, 0x57});                         // push rax, rcx, rdx, rsi, rdi
	emit({0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53});       // push r8, r9, r10, r11
	emit({0x9c});                                                 // pushfq
	emit({0x49, 0x89, 0xe3});                                     // mov r11, rsp
	emit({0x48, 0x83, 0xe4, 0xf0});                               // and rsp, -16
	emit({0x48, 0x81, 0xec, 0x20, 0x01, 0x00, 0x00});             // sub rsp, 0x120
	emit({0x4c, 0x89, 0x9c, 0x24, 0x00, 0x01, 0x00, 0x00});       // mov [rsp+0x100], r11
	save_restore_xmm(0x11);                                       // movups [r10+d], xmm
	emit({0xbf});                                                 // mov edi, site
	mark();
	emit({0, 0, 0, 0});
	emit({0x48, 0x8b, 0x35});                                     // mov rsi, [heartbeat]
	mark();
	emit({0, 0, 0, 0});
	mark();
	emit({0x48, 0x89, 0xc2});                                     // mov rdx, rax
	emit({0x48, 0x89, 0xe9});                                     // mov rcx, rbp
	emit({0xff, 0x15});                                           // call qword ptr [rip + slot]
	mark();
	emit({0, 0, 0, 0});
	mark();
	save_restore_xmm(0x10);                                       // movups xmm, [r10+d]
	emit({0x48, 0x8b, 0xa4, 0x24, 0x00, 0x01, 0x00, 0x00});       // mov rsp, [rsp+0x100]
	emit({0x9d});                                                 // popfq
	emit({0x41, 0x5b, 0x41, 0x5a, 0x41, 0x59, 0x41, 0x58});       // pop r11, r10, r9, r8
	emit({0x5f, 0x5e, 0x5a, 0x59, 0x58});                         // pop rdi, rsi, rdx, rcx, rax
	emit({0x48, 0x89, 0x05});                                     // mov qword ptr [heartbeat], rax
	mark();
	emit({0, 0, 0, 0});
	mark();
	emit({0xc3});                                                 // ret
	while (size % 8 != 0) {
		emit({0x90});
	}
	mark(); // recorder slot
	emit({0, 0, 0, 0, 0, 0, 0, 0});
	if (size != TransitionThunkSize) {
		return false;
	}

	const auto site_imm = marks[0];
	const auto previous_disp = marks[1];
	const auto previous_rip = marks[2];
	const auto call_disp = marks[3];
	const auto call_rip = marks[4];
	const auto store_disp = marks[5];
	const auto store_rip = marks[6];
	const auto slot = marks[7];
	if (!IsWithinCallRel32(thunk_address + previous_rip, heartbeat_address) ||
	    !IsWithinCallRel32(thunk_address + store_rip, heartbeat_address)) {
		return false;
	}
	Put32(code, site_imm, site);
	Put32(code, previous_disp, static_cast<uint32_t>(static_cast<int32_t>(
	                                static_cast<int64_t>(heartbeat_address) -
	                                static_cast<int64_t>(thunk_address + previous_rip))));
	Put32(code, call_disp, slot - call_rip);
	Put32(code, store_disp, static_cast<uint32_t>(static_cast<int32_t>(
	                             static_cast<int64_t>(heartbeat_address) -
	                             static_cast<int64_t>(thunk_address + store_rip))));
	std::memcpy(code + slot, &recorder, sizeof(recorder));
	std::memcpy(out, code, sizeof(code));
	return true;
}

TransitionIdleTracker::TransitionIdleTracker(TransitionIdleConfig config): m_config(config) {
}

TransitionIdleTracker::Event TransitionIdleTracker::Update(uint64_t now_ns, bool heartbeat_valid,
                                                           uint64_t heartbeat, bool busy,
                                                           uint64_t work_total) {
	const bool changed = heartbeat_valid && m_have_previous && heartbeat != m_previous_heartbeat;
	m_seen_heartbeat_change = m_seen_heartbeat_change || changed;
	m_armed = m_armed || (work_total > 0 && m_seen_heartbeat_change);
	m_have_previous = heartbeat_valid;
	m_previous_heartbeat = heartbeat;

	// Quiet hold: the heartbeat has not changed, whatever the host GPU is doing.
	if (!heartbeat_valid || changed) {
		m_quiet = false;
		m_quiet_held_ns = 0;
	} else {
		if (!m_quiet) {
			m_quiet = true;
			m_quiet_since_ns = now_ns;
		}
		m_quiet_held_ns = now_ns - m_quiet_since_ns;
	}

	if (!m_armed || !heartbeat_valid || changed || busy) {
		m_idle = false;
		m_idle_held_ns = 0;
	} else {
		if (!m_idle) {
			m_idle = true;
			m_idle_since_ns = now_ns;
		}
		m_idle_held_ns = now_ns - m_idle_since_ns;
		if (m_config.early_stop_after_ns != 0 && !m_early_stop_fired &&
		    m_idle_held_ns >= m_config.early_stop_after_ns) {
			m_early_stop_fired = true;
			m_snapshot_fired = true;
			m_pause_fired = true;
			return Event::EarlyStop;
		}
		if (m_config.snapshot_after_ns != 0 && !m_snapshot_fired &&
		    m_idle_held_ns >= m_config.snapshot_after_ns) {
			m_snapshot_fired = true;
			m_pause_fired = true;
			return Event::Snapshot;
		}
	}
	// The idle events win; otherwise a long quiet hold is reported once while the GPU is busy.
	if (m_armed && m_quiet && m_config.pause_after_ns != 0 && !m_pause_fired &&
	    m_quiet_held_ns >= m_config.pause_after_ns) {
		m_pause_fired = true;
		return Event::Pause;
	}
	return Event::None;
}

bool TransitionSnapshotClaim() {
	bool expected = false;
	return g_ring.snapshot_claimed.compare_exchange_strong(expected, true,
	                                                       std::memory_order_relaxed);
}

void TransitionSnapshotResetForTest() {
	g_ring.snapshot_claimed.store(false, std::memory_order_relaxed);
}

} // namespace Loader
