#ifndef EMULATOR_INCLUDE_EMULATOR_LOADER_GUESTTRANSITIONRING_H_
#define EMULATOR_INCLUDE_EMULATOR_LOADER_GUESTTRANSITIONRING_H_

#include "common/abi.h"
#include "common/common.h"

#include <array>
#include <atomic>
#include <cstdint>

namespace Loader {

// Bounded lock-free history of the two guest activities whose joint stop is the GTA VI
// loading idle transition: stores of the render heartbeat and AGC DCB/ACB enqueues. Opt-in
// (KYTY_GTA6_TRANSITION_RING). Producers do one relaxed fetch-add plus plain stores; the
// formatting happens only in the one-shot snapshot.
constexpr size_t TransitionRingCapacity = 64;

// Render heartbeat of the GTA VI progress watchdog: a native-clock (ReadTsc) timestamp.
constexpr uint64_t Gta6HeartbeatAddress = 0x000000090e0e75d0ull;
// Entry of the graphics flusher thread (the graphics DCB producer).
constexpr uint64_t Gta6FlusherThreadEntry = 0x0000000908bd10e0ull;

// The six heartbeat stores `mov qword [heartbeat], rax`, each directly behind a ReadTsc call.
struct Gta6HeartbeatSite {
	uint64_t address;
	uint32_t id;
};

constexpr std::array<Gta6HeartbeatSite, 6> Gta6HeartbeatSites {{
    {0x0000000901a1d802ull, 1},
    {0x0000000901a1da08ull, 2},
    {0x00000009021d15d1ull, 3},
    {0x00000009021d168eull, 4},
    {0x00000009021d17e8ull, 5},
    {0x00000009021d197ful, 6},
}};

enum class TransitionRingKind : uint32_t { None = 0, Heartbeat = 1, AgcDcb = 2, AgcAcb = 3 };

struct TransitionRingEntry {
	std::atomic<uint64_t> sequence {0}; // global record number, written last (release)
	uint64_t              host_ns = 0;   // host steady clock
	uint64_t              previous = 0;  // heartbeat: value before the store
	uint64_t              value = 0;     // heartbeat: stored value; AGC: guest packet pointer
	uint64_t              caller = 0;    // heartbeat: guest return address of the writer's frame
	uint64_t              work = 0;      // AGC: first guest command dword of the submission
	uint64_t              submission = 0;// AGC: enqueue sequence
	uint32_t              kind = 0;      // TransitionRingKind
	uint32_t              site = 0;      // heartbeat: writer site 1..6; AGC: submit api 1..6
	uint32_t              thread = 0;    // guest thread unique id
	uint32_t              queue = 0;     // AGC: queue id
};

// KYTY_GTA6_TRANSITION_RING
bool TransitionRingEnabled();
// KYTY_GTA6_EARLY_STOP_IDLE_S: 0 (default) keeps normal behavior.
uint32_t TransitionRingEarlyStopSeconds();
// KYTY_GTA6_PAUSE_SNAPSHOT_S: 0 (default) off; otherwise one snapshot once the heartbeat has
// not changed for that long even while the host GPU is still busy (a compile-bound pause).
uint32_t TransitionRingPauseSnapshotSeconds();
// Distinct process exit status of the early stop (KYTY_GTA6_EARLY_STOP_IDLE_S).
constexpr int TransitionEarlyStopExitStatus = 0x6a06;

void TransitionRingSetThreadIdSource(int (*source)());
void TransitionRingResetForTest();

// Thunk target: called with the guest stack in place of a heartbeat store.
void KYTY_SYSV_ABI TransitionRingRecordHeartbeat(uint32_t site, uint64_t previous, uint64_t value,
                                                 uint64_t frame_pointer);
void TransitionRingRecordAgc(TransitionRingKind kind, uint32_t api, uint32_t queue,
                             uint64_t submission, uint32_t thread, uint64_t caller,
                             uint64_t packet, uint64_t work);

// Copies the retained records oldest to newest; a record still being written is skipped.
size_t TransitionRingCopy(TransitionRingEntry* out, size_t capacity);
uint64_t TransitionRingTotal();
uint64_t TransitionRingAgcTotal();

// x86-64 thunk replacing one heartbeat store. It records (site, previous, value, caller)
// and then performs the original store with rax, preserving every GPR, the flags and xmm0-15.
constexpr size_t TransitionThunkSize = 0x118;
constexpr size_t TransitionHeartbeatStoreSize = 7; // 48 89 05 disp32
bool BuildTransitionThunk(uint64_t thunk_address, uint32_t site, uint64_t heartbeat_address,
                          uint64_t recorder, uint8_t* out, size_t out_size);
// `call rel32` plus two nops, exactly covering the seven store bytes.
bool BuildTransitionSiteCall(uint64_t site_address, uint64_t thunk_address, uint8_t* out,
                             size_t out_size);
// True when `code` is exactly the heartbeat store at `site_address`.
bool IsHeartbeatStoreAt(const uint8_t* code, uint64_t site_address, uint64_t heartbeat_address);
// Both thunks and sites must be within one rel32 of each other.
bool IsWithinCallRel32(uint64_t from, uint64_t to);

// One-shot idle-transition detector, advanced once per sampler tick.
struct TransitionIdleConfig {
	uint64_t snapshot_after_ns = 0;   // sustained idle before the one-shot snapshot
	uint64_t early_stop_after_ns = 0; // 0: never
	uint64_t pause_after_ns = 0;      // 0: never; heartbeat unchanged this long while busy
};

class TransitionIdleTracker final {
public:
	enum class Event : uint8_t { None, Snapshot, EarlyStop, Pause };

	explicit TransitionIdleTracker(TransitionIdleConfig config);

	// `busy`: any sampler counter moved since the previous tick.
	// `work_total`: AGC records ever made; the tracker arms once work exists and the
	// heartbeat has changed at least once, so a not-yet-started guest is never "idle".
	Event Update(uint64_t now_ns, bool heartbeat_valid, uint64_t heartbeat, bool busy,
	             uint64_t work_total);

	[[nodiscard]] bool     Armed() const { return m_armed; }
	[[nodiscard]] bool     Idle() const { return m_idle; }
	[[nodiscard]] bool     SnapshotFired() const { return m_snapshot_fired; }
	[[nodiscard]] bool     EarlyStopFired() const { return m_early_stop_fired; }
	[[nodiscard]] bool     PauseFired() const { return m_pause_fired; }
	[[nodiscard]] uint64_t IdleHeldNs() const { return m_idle_held_ns; }
	// Time since the heartbeat last changed (or became unreadable).
	[[nodiscard]] uint64_t QuietHeldNs() const { return m_quiet_held_ns; }

private:
	TransitionIdleConfig m_config;
	bool                 m_armed = false;
	bool                 m_seen_heartbeat_change = false;
	bool                 m_have_previous = false;
	uint64_t             m_previous_heartbeat = 0;
	bool                 m_idle = false;
	uint64_t             m_idle_since_ns = 0;
	uint64_t             m_idle_held_ns = 0;
	bool                 m_quiet = false;
	uint64_t             m_quiet_since_ns = 0;
	uint64_t             m_quiet_held_ns = 0;
	bool                 m_snapshot_fired = false;
	bool                 m_early_stop_fired = false;
	bool                 m_pause_fired = false;
};

// The snapshot emitter claims this once; later claims fail so nothing is printed twice.
bool TransitionSnapshotClaim();
void TransitionSnapshotResetForTest();

} // namespace Loader

#endif /* EMULATOR_INCLUDE_EMULATOR_LOADER_GUESTTRANSITIONRING_H_ */
