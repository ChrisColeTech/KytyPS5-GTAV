#ifndef EMULATOR_INCLUDE_EMULATOR_KERNEL_EVENTFLAG_H_
#define EMULATOR_INCLUDE_EMULATOR_KERNEL_EVENTFLAG_H_

#include "common/abi.h"
#include "common/common.h"
#include "kernel/pthread.h"

namespace Libs::LibKernel::EventFlag {

class KernelEventFlagPrivate;

using KernelEventFlag = KernelEventFlagPrivate*;

// Aggregated event-flag activity for crash diagnostics: how many waits started
// on each flag, how often it was set/cleared, and how long ago the last signal
// happened (a flag whose waiters are blocked and whose last signal is old is
// the stalled one).
struct EventFlagDiagInfo {
	std::string key;
	uint64_t    waits          = 0;
	uint64_t    signals        = 0;
	uint64_t    last_signal_ms = 0; // Milliseconds since the last Set/Clear/Cancel.
	uint64_t    last_wait_ms   = 0; // Milliseconds since the last Wait entry.
	uint64_t    last_wait_caller   = 0; // Guest or emulator return address.
	uint64_t    last_signal_caller = 0; // Guest or emulator return address.
	int         last_wait_tid   = 0; // Guest thread unique id of the last waiter.
	int         last_signal_tid = 0; // Guest thread unique id of the last signaler.
};

void EventFlagDumpDiag(std::vector<EventFlagDiagInfo>& out);

int KYTY_SYSV_ABI KernelCreateEventFlag(KernelEventFlag* ef, const char* name, uint32_t attr,
                                        uint64_t init_pattern, const void* param);
int KYTY_SYSV_ABI KernelDeleteEventFlag(KernelEventFlag ef);
int KYTY_SYSV_ABI KernelWaitEventFlag(KernelEventFlag ef, uint64_t bit_pattern, uint32_t wait_mode,
                                      uint64_t* result_pat, KernelUseconds* timeout);
int KYTY_SYSV_ABI KernelPollEventFlag(KernelEventFlag ef, uint64_t bit_pattern, uint32_t wait_mode,
                                      uint64_t* result_pat);
int KYTY_SYSV_ABI KernelSetEventFlag(KernelEventFlag ef, uint64_t bit_pattern);
int KYTY_SYSV_ABI KernelClearEventFlag(KernelEventFlag ef, uint64_t bit_pattern);
int KYTY_SYSV_ABI KernelCancelEventFlag(KernelEventFlag ef, uint64_t set_pattern,
                                        int* num_wait_threads);

} // namespace Libs::LibKernel::EventFlag

#endif /* EMULATOR_INCLUDE_EMULATOR_KERNEL_EVENTFLAG_H_ */
