#include "loader/guestTransitionRing.h"

#include "common/virtualMemory.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(_M_X64) || defined(__x86_64__)
#include <windows.h>

#include <xbyak/xbyak.h>

using namespace Xbyak;
using namespace Xbyak::util;

namespace {

using namespace Loader;

LONG CALLBACK PrintFault(PEXCEPTION_POINTERS info) {
	const auto* c = info->ContextRecord;
	std::printf("host exception 0x%08lx at rip=0x%llx accessing 0x%llx rsp=0x%llx rbp=0x%llx "
	            "rax=0x%llx rcx=0x%llx rdx=0x%llx r8=0x%llx r9=0x%llx r10=0x%llx r11=0x%llx\n",
	            info->ExceptionRecord->ExceptionCode,
	            static_cast<unsigned long long>(c->Rip),
	            static_cast<unsigned long long>(info->ExceptionRecord->ExceptionInformation[1]),
	            static_cast<unsigned long long>(c->Rsp),
	            static_cast<unsigned long long>(c->Rbp),
	            static_cast<unsigned long long>(c->Rax),
	            static_cast<unsigned long long>(c->Rcx),
	            static_cast<unsigned long long>(c->Rdx),
	            static_cast<unsigned long long>(c->R8),
	            static_cast<unsigned long long>(c->R9),
	            static_cast<unsigned long long>(c->R10),
	            static_cast<unsigned long long>(c->R11));
	std::fflush(stdout);
	return EXCEPTION_CONTINUE_SEARCH;
}

void Check(bool value, const char* text) {
	if (!value) {
		std::fflush(stdout);
		std::fprintf(stderr, "GuestTransitionRingTests: failed: %s\n", text);
		std::abort();
	}
}

// One executable page inside the guest image range, so the recorder accepts the fake writer
// frame's return address exactly as it does for the real guest.
constexpr uint64_t kPageAddress      = 0x0000000900010000ull;
constexpr uint64_t kPageSize         = 0x10000;
constexpr uint64_t kHeartbeatAddress = kPageAddress + 0x100;
constexpr uint64_t kCodeAddress      = kPageAddress + 0x1000;
constexpr uint64_t kCodeSize         = 0x1000;
constexpr uint64_t kThunkAddress     = kPageAddress + 0x3000;
constexpr uint64_t kHeartbeatValue   = 0x0002b8e20fe8c805ull;
constexpr uint64_t kPriorHeartbeat   = 0x0002b8e10fe8c805ull;
constexpr uint64_t kMarker           = 0x4d41524b45523121ull;
constexpr uint32_t kStubThreadId     = 77;
// CF | PF | ZF | SF | IF | DF | OF: the flags the driver sets and expects back (AF is
// undefined after XOR).
constexpr uint64_t kFlagMask = 0xec5;
constexpr uint64_t kFlagExpect = 0x245;

struct Results {
	uint64_t rax, rcx, rdx, rbx, rsi, rdi, rbp, r12, r13, r14, r15;
	uint64_t r8, r9, r10, r11;
	uint64_t flags;
	uint64_t xmm[16];
	uint64_t marker;
};

int StubThreadId() noexcept {
	return static_cast<int>(kStubThreadId);
}

// A fake heartbeat writer and a driver that calls it with known register, flag and xmm
// patterns and records everything afterwards.
struct Driver {
	CodeGenerator gen;
	size_t   site_offset     = 0;
	size_t   driver_offset   = 0;
	uint64_t site_address    = 0;
	uint64_t caller_address  = 0;
	uint64_t driver_address  = 0;

	Driver(): gen(kCodeSize, reinterpret_cast<void*>(kCodeAddress)) {}

	void Build() {
		Label fake;
		gen.L(fake);
		gen.push(rbp);
		gen.mov(rbp, rsp);
		gen.mov(rax, kHeartbeatValue);
		site_offset = gen.getSize();
		const uint8_t original_store[7] = {0x48, 0x89, 0x05, 0, 0, 0, 0};
		gen.db(original_store, sizeof(original_store));
		gen.pop(rbp);
		gen.ret();

		// void driver(void (*fake)(), Results* out): Win64 rcx = fake, rdx = out.
		driver_offset = gen.getSize();
		gen.push(rbx);
		gen.push(rsi);
		gen.push(rdi);
		gen.push(r12);
		gen.push(r13);
		gen.push(r14);
		gen.push(r15);
		gen.push(rbp);
		gen.sub(rsp, 0x28);
		gen.mov(rdi, rdx);
		gen.xor_(eax, eax);
		gen.stc();
		for (int k = 0; k < 16; k++) {
			gen.mov(rax, 0x5a5a000000000000ull + static_cast<uint64_t>(k));
			gen.movq(Xmm(k), rax);
		}
		gen.mov(rax, kHeartbeatValue);
		gen.mov(rcx, 0x1111111111111111ull);
		gen.mov(rdx, 0x2222222222222222ull);
		gen.mov(r8, 0x3333333333333333ull);
		gen.mov(r9, 0x4444444444444444ull);
		gen.mov(r10, 0x5555555555555555ull);
		gen.mov(r11, 0x6666666666666666ull);
		gen.mov(rsi, 0x7777777777777777ull);
		gen.mov(rbx, 0x8888888888888888ull);
		gen.mov(rbp, 0x9999999999999999ull);
		gen.mov(r12, 0x1212121212121212ull);
		gen.mov(r13, 0x1313131313131313ull);
		gen.mov(r14, 0x1414141414141414ull);
		gen.mov(r15, 0x1515151515151515ull);
		gen.call(fake);
		caller_address = kCodeAddress + gen.getSize();
		const auto store = [&](const Reg64& reg, size_t offset) {
			gen.mov(qword[rdi + offset], reg);
		};
		store(rax, offsetof(Results, rax));
		store(rcx, offsetof(Results, rcx));
		store(rdx, offsetof(Results, rdx));
		store(rbx, offsetof(Results, rbx));
		store(rsi, offsetof(Results, rsi));
		store(rdi, offsetof(Results, rdi));
		store(rbp, offsetof(Results, rbp));
		store(r12, offsetof(Results, r12));
		store(r13, offsetof(Results, r13));
		store(r14, offsetof(Results, r14));
		store(r15, offsetof(Results, r15));
		store(r8, offsetof(Results, r8));
		store(r9, offsetof(Results, r9));
		store(r10, offsetof(Results, r10));
		store(r11, offsetof(Results, r11));
		gen.pushfq();
		gen.pop(rax);
		store(rax, offsetof(Results, flags));
		for (int k = 0; k < 16; k++) {
			gen.movq(rax, Xmm(k));
			gen.mov(qword[rdi + offsetof(Results, xmm) + 8 * static_cast<size_t>(k)], rax);
		}
		gen.mov(rax, kMarker);
		store(rax, offsetof(Results, marker));
		gen.add(rsp, 0x28);
		gen.pop(rbp);
		gen.pop(r15);
		gen.pop(r14);
		gen.pop(r13);
		gen.pop(r12);
		gen.pop(rdi);
		gen.pop(rsi);
		gen.pop(rbx);
		gen.ret();
		gen.ready();
		Common::VirtualMemory::FlushInstructionCache(kCodeAddress, gen.getSize());
		site_address   = kCodeAddress + site_offset;
		driver_address = kCodeAddress + driver_offset;
	}

	void Run(Results* results) const {
		using DriverFn = void (*)(void (*)(), Results*);
		const auto fake = reinterpret_cast<void (*)()>(kCodeAddress);
		std::memset(results, 0, sizeof(*results));
		reinterpret_cast<DriverFn>(driver_address)(fake, results);
	}
};

void CheckResults(const Results& results, const char* text) {
	Check(results.marker == kMarker, text);
	Check(results.rax == kHeartbeatValue, text);
	Check(results.rcx == 0x1111111111111111ull, text);
	Check(results.rdx == 0x2222222222222222ull, text);
	Check(results.rbx == 0x8888888888888888ull, text);
	Check(results.rsi == 0x7777777777777777ull, text);
	Check(results.rdi == reinterpret_cast<uint64_t>(&results), text);
	Check(results.rbp == 0x9999999999999999ull, text);
	Check(results.r12 == 0x1212121212121212ull, text);
	Check(results.r13 == 0x1313131313131313ull, text);
	Check(results.r14 == 0x1414141414141414ull, text);
	Check(results.r15 == 0x1515151515151515ull, text);
	Check(results.r8 == 0x3333333333333333ull, text);
	Check(results.r9 == 0x4444444444444444ull, text);
	Check(results.r10 == 0x5555555555555555ull, text);
	Check(results.r11 == 0x6666666666666666ull, text);
	Check((results.flags & kFlagMask) == kFlagExpect, text);
	for (int k = 0; k < 16; k++) {
		Check(results.xmm[k] == 0x5a5a000000000000ull + static_cast<uint64_t>(k), text);
	}
}

void WriteOriginalStore(uint64_t site_address) {
	uint8_t store[7] = {0x48, 0x89, 0x05, 0, 0, 0, 0};
	const int32_t displacement = static_cast<int32_t>(static_cast<int64_t>(kHeartbeatAddress) -
	                                                  static_cast<int64_t>(site_address + 7));
	std::memcpy(store + 3, &displacement, sizeof(displacement));
	std::memcpy(reinterpret_cast<void*>(site_address), store, sizeof(store));
	Common::VirtualMemory::FlushInstructionCache(site_address, sizeof(store));
}

void TestEachThunkedStore() {
	Check(Common::VirtualMemory::AllocFixed(kPageAddress, kPageSize,
	                                        Common::VirtualMemory::Mode::ExecuteReadWrite),
	      "test page allocates inside the guest image range");
	std::memset(reinterpret_cast<void*>(kPageAddress), 0, kPageSize);
	auto*      heartbeat = reinterpret_cast<uint64_t*>(kHeartbeatAddress);
	Driver     driver;
	driver.Build();
	TransitionRingSetThreadIdSource(&StubThreadId);
	std::array<TransitionRingEntry, TransitionRingCapacity> entries {};

	// Unpatched baseline: the plain store leaves every register, the flags and xmm intact.
	*heartbeat = kPriorHeartbeat;
	WriteOriginalStore(driver.site_address);
	Check(IsHeartbeatStoreAt(reinterpret_cast<uint8_t*>(driver.site_address), driver.site_address,
	                         kHeartbeatAddress),
	      "the fake site is a heartbeat store");
	const auto baseline_total = TransitionRingTotal();
	Results results {};
	driver.Run(&results);
	CheckResults(results, "unpatched store preserves registers, flags and xmm");
	Check(*heartbeat == kHeartbeatValue, "unpatched store writes the heartbeat");
	Check(TransitionRingTotal() == baseline_total, "unpatched store records nothing");

	for (const auto& site: Gta6HeartbeatSites) {
		WriteOriginalStore(driver.site_address);
		*heartbeat = kPriorHeartbeat;
		uint8_t thunk_bytes[TransitionThunkSize] {};
		uint8_t call_bytes[TransitionHeartbeatStoreSize] {};
		const auto thunk = kThunkAddress + (site.id - 1) * TransitionThunkSize;
		Check(BuildTransitionThunk(thunk, site.id, kHeartbeatAddress,
		                           reinterpret_cast<uint64_t>(&TransitionRingRecordHeartbeat),
		                           thunk_bytes, sizeof(thunk_bytes)),
		      "thunk builds");
		Check(!BuildTransitionThunk(thunk, site.id, kHeartbeatAddress,
		                            reinterpret_cast<uint64_t>(&TransitionRingRecordHeartbeat),
		                            thunk_bytes, TransitionThunkSize - 1),
		      "thunk refuses a short buffer");
		std::memcpy(reinterpret_cast<void*>(thunk), thunk_bytes, sizeof(thunk_bytes));
		Common::VirtualMemory::FlushInstructionCache(thunk, sizeof(thunk_bytes));
		Check(BuildTransitionSiteCall(driver.site_address, thunk, call_bytes, sizeof(call_bytes)),
		      "site call builds");
		Check(!BuildTransitionSiteCall(driver.site_address,
		                               driver.site_address + 0x80000000ull + 0x1000ull, call_bytes,
		                               sizeof(call_bytes)),
		      "site call refuses a thunk beyond rel32");
		std::memcpy(reinterpret_cast<void*>(driver.site_address), call_bytes, sizeof(call_bytes));
		Common::VirtualMemory::FlushInstructionCache(driver.site_address, sizeof(call_bytes));
		Check(!IsHeartbeatStoreAt(reinterpret_cast<uint8_t*>(driver.site_address),
		                          driver.site_address, kHeartbeatAddress),
		      "the patched site is no longer the plain store");

		const auto total_before = TransitionRingTotal();
		driver.Run(&results);
		CheckResults(results, "thunked store preserves registers, flags and xmm");
		Check(*heartbeat == kHeartbeatValue, "thunked store replays the original store");
		Check(TransitionRingTotal() == total_before + 1, "exactly one record per thunked store");
		const auto count = TransitionRingCopy(entries.data(), entries.size());
		Check(count >= 1, "ring holds the record");
		const auto& last = entries[count - 1];
		Check(last.sequence.load() == total_before + 1, "record sequence follows the ring index");
		Check(last.kind == static_cast<uint32_t>(TransitionRingKind::Heartbeat), "record kind");
		Check(last.site == site.id, "record site id");
		Check(last.thread == kStubThreadId, "record thread id");
		Check(last.caller == driver.caller_address, "record caller is the writer frame's return");
		Check(last.previous == kPriorHeartbeat, "record previous heartbeat value");
		Check(last.value == kHeartbeatValue, "record new heartbeat value");
		Check(last.host_ns != 0, "record host timestamp");
		std::printf("site %u at 0x%016llx: thunk 0x%016llx preserved registers, flags and xmm; "
		            "heartbeat 0x%016llx stored; record caller 0x%016llx\n",
		            site.id, static_cast<unsigned long long>(site.address),
		            static_cast<unsigned long long>(thunk),
		            static_cast<unsigned long long>(*heartbeat),
		            static_cast<unsigned long long>(last.caller));
	}

	// The real image sites are exactly the documented stores and all reach the thunk page.
	for (const auto& site: Gta6HeartbeatSites) {
		Check(IsWithinCallRel32(site.address + 5, 0x910000000ull), "site reaches the thunk page");
	}
	Check(Common::VirtualMemory::Free(kPageAddress, kPageSize), "test page frees");
}

void TestRingIsBounded() {
	constexpr uint64_t kRecords = 1000;
	std::array<TransitionRingEntry, TransitionRingCapacity> entries {};
	for (uint64_t i = 0; i < kRecords; i++) {
		TransitionRingRecordAgc(i % 2 == 0 ? TransitionRingKind::AgcDcb : TransitionRingKind::AgcAcb,
		                        1 + static_cast<uint32_t>(i % 6), 0x20u + static_cast<uint32_t>(i),
		                        i, 19, 0x9000b4916ull + i, 0x100000000ull + i, 0x101000000ull + i);
	}
	const auto total = TransitionRingTotal();
	const auto count = TransitionRingCopy(entries.data(), entries.size());
	Check(count == TransitionRingCapacity, "ring retains exactly its capacity");
	for (size_t i = 0; i < count; i++) {
		const auto& entry = entries[i];
		const auto expected = total - TransitionRingCapacity + i;
		Check(entry.sequence.load() == expected + 1, "retained records are the newest, ordered");
		Check(entry.submission == expected - (total - kRecords), "record carries its submission");
		Check(entry.thread == 19, "AGC record carries the guest thread");
		Check(entry.caller == 0x9000b4916ull + entry.submission, "AGC record carries the caller");
		Check(entry.work == 0x101000000ull + entry.submission, "AGC record carries the work pointer");
	}
	Check(TransitionRingAgcTotal() == kRecords, "AGC records are counted");
	Check(TransitionRingCopy(entries.data(), 8) == 8, "copy honours a smaller capacity");
	Check(TransitionRingCopy(nullptr, 8) == 0, "copy rejects a null buffer");
}

constexpr uint64_t kSec = 1000000000ull;
using Event = TransitionIdleTracker::Event;

void TestIdleTracker() {
	TransitionSnapshotResetForTest();
	TransitionIdleTracker tracker({6 * kSec, 20 * kSec});
	uint64_t t = 0;
	Check(tracker.Update(t, true, 0, false, 0) == Event::None, "not armed before any work");
	t += 2 * kSec;
	Check(tracker.Update(t, true, 0, false, 5) == Event::None, "not armed before a change");
	Check(!tracker.Armed(), "tracker disarmed");
	t += 2 * kSec;
	Check(tracker.Update(t, true, 100, true, 5) == Event::None, "busy tick is not idle");
	t += 2 * kSec;
	Check(tracker.Update(t, true, 100, false, 5) == Event::None, "idle hold starts silently");
	Check(tracker.Idle() && tracker.IdleHeldNs() == 0, "hold starts at zero");
	t += 4 * kSec;
	Check(tracker.Update(t, true, 100, false, 5) == Event::None, "four seconds held is short");
	t += 2 * kSec;
	Check(tracker.Update(t, true, 100, false, 5) == Event::Snapshot, "snapshot at six seconds");
	Check(tracker.SnapshotFired(), "snapshot fired");
	Check(TransitionSnapshotClaim(), "first snapshot claim succeeds");
	Check(!TransitionSnapshotClaim(), "second snapshot claim fails");
	for (int i = 0; i < 6; i++) {
		t += 2 * kSec;
		Check(tracker.Update(t, true, 100, false, 5) == Event::None, "snapshot never repeats");
	}
	t += 2 * kSec;
	Check(tracker.Update(t, true, 100, false, 5) == Event::EarlyStop, "early stop at twenty seconds");
	Check(tracker.EarlyStopFired(), "early stop fired");
	t += 2 * kSec;
	Check(tracker.Update(t, true, 100, false, 5) == Event::None, "early stop never repeats");

	TransitionIdleTracker reset({6 * kSec, 0});
	t = 0;
	reset.Update(t, true, 0, false, 1);
	t = 2 * kSec;
	reset.Update(t, true, 1, false, 1);
	t = 4 * kSec;
	reset.Update(t, true, 1, false, 1);
	t = 8 * kSec;
	Check(reset.Update(t, true, 1, false, 1) == Event::None, "hold in progress");
	t = 10 * kSec;
	Check(reset.Update(t, true, 2, false, 1) == Event::None, "heartbeat change ends the hold");
	Check(!reset.Idle(), "hold ended");
	t = 12 * kSec;
	reset.Update(t, true, 2, false, 1);
	t = 16 * kSec;
	Check(reset.Update(t, true, 2, false, 1) == Event::None, "restarted hold is short");
	t = 18 * kSec;
	Check(reset.Update(t, true, 2, false, 1) == Event::Snapshot, "restarted hold reaches threshold");
	Check(!reset.EarlyStopFired(), "no early stop without a threshold");

	TransitionIdleTracker busy({6 * kSec, 0});
	t = 0;
	busy.Update(t, true, 0, false, 1);
	t = 2 * kSec;
	busy.Update(t, true, 1, true, 1);
	t = 4 * kSec;
	busy.Update(t, true, 1, false, 1);
	t = 8 * kSec;
	busy.Update(t, true, 1, false, 1);
	t = 10 * kSec;
	Check(busy.Update(t, true, 1, true, 1) == Event::None, "busy tick ends the hold");
	t = 12 * kSec;
	busy.Update(t, true, 1, false, 1);
	t = 16 * kSec;
	Check(busy.Update(t, true, 1, false, 1) == Event::None, "hold after busy is short");
	t = 18 * kSec;
	Check(busy.Update(t, true, 1, false, 1) == Event::Snapshot, "hold after busy reaches threshold");

	TransitionIdleTracker unreadable({6 * kSec, 0});
	t = 0;
	unreadable.Update(t, true, 0, false, 1);
	t = 2 * kSec;
	unreadable.Update(t, true, 1, false, 1);
	t = 4 * kSec;
	unreadable.Update(t, true, 1, false, 1);
	t = 8 * kSec;
	Check(unreadable.Update(t, false, 1, false, 1) == Event::None, "unreadable heartbeat is not idle");
	Check(!unreadable.Idle(), "unreadable heartbeat ends the hold");

	TransitionIdleTracker step4({20 * kSec, 20 * kSec});
	t = 0;
	step4.Update(t, true, 0, false, 1);
	t = 2 * kSec;
	step4.Update(t, true, 1, false, 1);
	t = 4 * kSec;
	step4.Update(t, true, 1, false, 1);
	for (int i = 0; i < 9; i++) {
		t += 2 * kSec;
		Check(step4.Update(t, true, 1, false, 1) == Event::None, "no event before the threshold");
	}
	t += 2 * kSec;
	Check(step4.Update(t, true, 1, false, 1) == Event::EarlyStop, "single early-stop event");
	Check(step4.SnapshotFired() && step4.EarlyStopFired(), "early stop implies the snapshot");
	t += 2 * kSec;
	Check(step4.Update(t, true, 1, false, 1) == Event::None, "no event after the early stop");
	TransitionSnapshotResetForTest();
	Check(TransitionSnapshotClaim() && !TransitionSnapshotClaim(), "snapshot claims exactly once");

	// A quiet hold while the host GPU stays busy: one Pause event, never an idle event.
	TransitionIdleTracker pausing({6 * kSec, 0, 20 * kSec});
	t = 0;
	pausing.Update(t, true, 0, false, 1);
	t = 2 * kSec;
	pausing.Update(t, true, 1, true, 1);
	t = 4 * kSec;
	Check(pausing.Update(t, true, 1, true, 1) == Event::None, "busy tick is not a pause yet");
	Check(pausing.QuietHeldNs() == 0 && !pausing.Idle(), "quiet hold starts at zero while busy");
	for (int i = 0; i < 9; i++) {
		t += 2 * kSec;
		Check(pausing.Update(t, true, 1, true, 1) == Event::None, "no pause before its threshold");
	}
	Check(pausing.QuietHeldNs() == 18 * kSec, "quiet hold counts while busy");
	t += 2 * kSec;
	Check(pausing.Update(t, true, 1, true, 1) == Event::Pause, "pause at its threshold");
	Check(pausing.PauseFired() && !pausing.Idle() && !pausing.SnapshotFired(),
	      "pause is not an idle snapshot");
	t += 2 * kSec;
	Check(pausing.Update(t, true, 1, true, 1) == Event::None, "pause never repeats");
	t += 2 * kSec;
	Check(pausing.Update(t, true, 2, true, 1) == Event::None, "heartbeat change is not a pause");
	Check(pausing.QuietHeldNs() == 0, "heartbeat change resets the quiet hold");

	// The idle event wins when both thresholds fall on the same tick.
	TransitionIdleTracker both({20 * kSec, 0, 20 * kSec});
	t = 0;
	both.Update(t, true, 0, false, 1);
	t = 2 * kSec;
	both.Update(t, true, 1, true, 1);
	t = 4 * kSec;
	both.Update(t, true, 1, false, 1);
	for (int i = 0; i < 9; i++) {
		t += 2 * kSec;
		Check(both.Update(t, true, 1, false, 1) == Event::None, "no event before the threshold");
	}
	t += 2 * kSec;
	Check(both.Update(t, true, 1, false, 1) == Event::Snapshot, "idle snapshot outranks the pause");
	t += 2 * kSec;
	Check(both.Update(t, true, 1, false, 1) == Event::None, "nothing follows the idle snapshot");
}

} // namespace

int main() {
#if defined(_M_X64) || defined(__x86_64__)
	AddVectoredExceptionHandler(1, PrintFault);
#endif
	TransitionRingResetForTest();
	TestEachThunkedStore();
	TestRingIsBounded();
	TestIdleTracker();
	std::printf("GuestTransitionRingTests: passed\n");
	return 0;
}

#else

int main() {
	std::printf("GuestTransitionRingTests: skipped (x86-64 only)\n");
	return 0;
}

#endif
