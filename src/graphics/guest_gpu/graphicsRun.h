#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICSRUN_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICSRUN_H_

#include "common/abi.h"
#include "common/common.h"
#include "common/threads.h"
#include "common/uniqueFunction.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <semaphore>
#include <span>
#include <thread>
#include <unordered_map>
#include <vector>

namespace Libs::Graphics {

class RenderContext;

// Suspends the PM4 ring executing on the calling thread (see graphicsRun.cpp); false
// when no ring is executing there.
bool SuspendCurrentPm4();
// True while that ring belongs to an async compute queue (no flip of its own).
bool CurrentPm4IsAsyncCompute();

class GuestGpu final {
public:
	struct SubmitProvenance {
		uint64_t caller = 0;
		uint64_t packet = 0;
		uint32_t guest_thread = 0;
		uint32_t api = 0;
	};

	explicit GuestGpu(RenderContext& renderer);
	~GuestGpu();
	KYTY_CLASS_NO_COPY(GuestGpu);

	void               Shutdown();
	[[nodiscard]] bool IsStopping();
	void               SendCommand(Common::UniqueFunction<void>&& command);
	void               SendCommandSync(Common::UniqueFunction<void>&& command);

	// Submitted command memory is borrowed and must remain valid until GPU execution completes.
	void Submit(std::span<const uint32_t> commands);
	void Submit(std::span<const uint32_t> commands, SubmitProvenance provenance);
	void SubmitCompute(uint32_t queue, std::span<const uint32_t> commands);
	void SubmitCompute(uint32_t queue, std::span<const uint32_t> commands,
	                   SubmitProvenance provenance);
	void SubmitFlipPreparation(uint64_t request_id);
	// Insert an ordered graphics drain; only a previous suspend point can block the caller.
	void SuspendPoint();
	// Wait for guest command processing, including all compute queues (not native GPU completion).
	void              WaitForIdle();
	[[nodiscard]] int GetFrameNum() const;

	[[nodiscard]] static bool IsGpuThread() noexcept;

	// Stall-watchdog diagnostics: queue sizes and blocked fronts; empty when the lock is held.
	[[nodiscard]] std::string StallQueuesString();
	// True while any guest submission, host command or flip preparation is pending or executing.
	[[nodiscard]] bool HasQueuedWork();
	// Stall-watchdog diagnostics (KYTY_STALL_TOPOLOGY): each queued submission's
	// suspension point (live packet, waited label, current value) and the label
	// releases every queued submission carries, so a cross-pipe frame-batch
	// deadlock names its cycle. Empty when the queue lock is held.
	[[nodiscard]] std::string StallTopologyString();

private:
	static constexpr uint32_t ComputePipeCount     = 7;
	static constexpr uint32_t QueuesPerComputePipe = 8;
	static constexpr uint32_t ComputeQueueCount    = ComputePipeCount * QueuesPerComputePipe;
	static constexpr uint32_t ComputeQueueBase     = 0x20;
	static constexpr uint32_t QueueCount           = 1 + ComputeQueueCount;

	enum class SubmissionType { Commands, FlipPreparation, SuspendPoint };

	struct Submission {
		SubmissionType            type     = SubmissionType::Commands;
		uint32_t                  queue_id = 0;
		// Unique per enqueue: the async wait budget is per submission, so a long frame
		// that spends time executing does not count against it.
		uint64_t                  sequence = 0;
		std::span<const uint32_t> commands;
		Pm4Execution              execution;
		bool                      blocked         = false;
		// False while an out-of-order (head-of-line-unblocked) pick is in flight: a
		// suspended pick requeues behind the still-blocked front, not before it.
		bool                      rear_front      = true;
		uint64_t                  flip_request_id = 0;
		SubmitProvenance          provenance;
		// KYTY_STALL_TOPOLOGY: FNV-1a of the submitted dwords at enqueue, so a stall
		// dump can name a chain the guest rewrote (jump/rewind patches, a new frame)
		// while the borrowed (live) span sat queued.
		uint64_t                  hash_enqueue    = 0;
	};

	enum class LedgerState : uint8_t { Queued, Selected, Suspended, Requeued, Completed, Drained };
	struct LedgerSpan {
		const uint32_t*       base = nullptr;
		uint32_t              size = 0;
		bool                  indirect = false;
		uint64_t              hash = 0;
		std::vector<uint32_t> initial;
	};
	struct LedgerWait {
		uint64_t address = 0;
		uint64_t value = 0;
		uint64_t reference = 0;
		uint64_t mask = 0;
		uint64_t tick = 0;
		uint32_t width = 0;
		uint32_t function = 0;
		uint32_t span = 0;
		uint32_t offset = 0;
	};
	struct LedgerWrite {
		uint64_t address = 0;
		uint64_t value = 0;
		uint64_t sequence = 0;
		uint64_t tick = 0;
		uint32_t queue_id = 0;
		uint32_t width = 0;
		uint32_t span = 0;
		uint32_t offset = 0;
		bool release = false;
	};
	struct LedgerSubmission {
		uint64_t sequence = 0;
		uint32_t queue_id = 0;
		SubmissionType type = SubmissionType::Commands;
		LedgerState state = LedgerState::Queued;
		Pm4SuspendReason reason = Pm4SuspendReason::None;
		uint64_t tick = 0;
		SubmitProvenance provenance;
		std::vector<LedgerSpan> spans;
		std::deque<LedgerWait> waits;
	};

	void LedgerEnqueue(const Submission& submission);
	void LedgerStateChange(uint64_t sequence, LedgerState state,
	                       Pm4SuspendReason reason = Pm4SuspendReason::None);
	void LedgerEnterSpan(std::span<const uint32_t> commands, bool indirect);
	void LedgerObserveWait(uint64_t address, uint64_t value, uint64_t reference,
	                       uint64_t mask, uint32_t width, uint32_t function);
	void LedgerObserveWrite(uint64_t address, uint64_t value, uint32_t width, bool release,
	                        uint64_t sequence = 0, uint32_t queue_id = UINT32_MAX);
	[[nodiscard]] std::string LedgerString();

	void              Enqueue(Submission submission);
	void              ProcessCommands();
	bool              Process(Submission& submission);
	static void       ThreadRun(void* data);
	// Speculative compile prefetch: a copy of each enqueued command span is walked on the
	// GPU thread through a per-queue shadow processor, posting compile jobs for the
	// dispatches it will reach. The ring itself is untouched; speculation is advisory.
	struct PrefetchRequest {
		uint32_t              queue_id = 0;
		bool                  reset    = false;
		std::vector<uint32_t> commands;
	};
	void RunPrefetch();
	// Applies a blocked front's pending base assignments (index, indirect-arguments) to
	// its queue's CP: an out-of-order pick behind that front needs the same bases it
	// would see after the front completes. The assignments are idempotent.
	static void       ApplyPendingBasePackets(CommandProcessor& cp, const Submission& front);
	CommandProcessor& GetProcessor(uint32_t queue_id);

	RenderContext&                                 m_renderer;
	Common::Mutex                                  m_queue_mutex;
	std::mutex                                     m_shutdown_mutex;
	Common::CondVar                                m_work_available;
	Common::CondVar                                m_idle;
	std::array<std::deque<Submission>, QueueCount> m_queues;
	// Flip preparations are control-plane submissions that never suspend, so they must
	// not wait behind a blocked (cross-pipe-waiting or compile-storming) gfx front:
	// a starved flip makes the game's main thread exhaust its flip-event patience.
	std::deque<Submission>                         m_flip_preps;
	std::deque<Common::UniqueFunction<void>>       m_commands;
	std::atomic_uint32_t                           m_pending_commands {0};
	// Filled at enqueue (guest threads) under m_queue_mutex, drained by RunPrefetch on the
	// GPU thread. Spans are copied because the submitted ring memory is guest-owned and
	// can be rewritten while the submission is queued.
	std::deque<PrefetchRequest>                    m_prefetch_requests;
	std::array<std::unique_ptr<CommandProcessor>, QueueCount> m_prefetch_cp;
	// Request sizes/queue depth are bounded so speculation cannot grow without bound.
	uint64_t                                       m_prefetch_pending_dw = 0;
	uint32_t                                       m_next_queue        = 0;
	uint32_t                                       m_submission_count  = 0;
	bool                                           m_processing        = false;
	bool                                           m_accepting         = true;
	bool                                           m_stopping          = false;
	bool                                           m_shutdown_complete = false;
	std::binary_semaphore                          m_suspend_point_ready {1};
	std::mutex                                     m_ledger_mutex;
	std::deque<LedgerSubmission>                   m_ledger;
	std::unordered_map<uint64_t, std::deque<LedgerWrite>> m_ledger_writes;
	uint64_t                                       m_ledger_tick = 0;

	std::unique_ptr<CommandProcessor>                                m_gfx_cp;
	std::array<std::unique_ptr<CommandProcessor>, ComputeQueueCount> m_compute_cp;

	std::atomic_int m_done_num = 0;
	std::jthread    m_thread;
	std::jthread    m_watchdog;

	friend class CommandProcessor;
};
} // namespace Libs::Graphics

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICSRUN_H_ */
