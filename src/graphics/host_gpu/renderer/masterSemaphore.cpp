#include "graphics/host_gpu/renderer/masterSemaphore.h"

#include "common/assert.h"
#include "common/debugCounters.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/gpuWorkTrace.h"

#include <array>
#include <cinttypes>

namespace Libs::Graphics {

MasterSemaphore::MasterSemaphore(GraphicContext& graphics): m_graphics(graphics) {
	vk::SemaphoreTypeCreateInfo type_info {};
	type_info.semaphoreType = vk::SemaphoreType::eTimeline;
	type_info.initialValue  = 0;

	vk::SemaphoreCreateInfo create_info {};
	create_info.pNext = &type_info;

	const auto result = m_graphics.device.createSemaphore(&create_info, nullptr, &m_semaphore);
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess || m_semaphore == nullptr);
}

MasterSemaphore::~MasterSemaphore() {
	m_graphics.device.destroySemaphore(m_semaphore, nullptr);
}

void MasterSemaphore::Refresh() {
	uint64_t   counter = 0;
	const auto result  = m_graphics.device.getSemaphoreCounterValue(m_semaphore, &counter);
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess);

	auto known = m_gpu_tick.load(std::memory_order_acquire);
	while (known < counter &&
	       !m_gpu_tick.compare_exchange_weak(known, counter, std::memory_order_release,
	                                         std::memory_order_relaxed)) {
	}
}

void MasterSemaphore::Wait(uint64_t tick) {
	if (IsFree(tick)) {
		return;
	}
	Refresh();
	if (IsFree(tick)) {
		return;
	}

	vk::SemaphoreWaitInfo wait_info {};
	wait_info.semaphoreCount = 1;
	wait_info.pSemaphores    = &m_semaphore;
	wait_info.pValues        = &tick;

	Common::DebugCounters::ScopedTimer timer(Common::DebugCounters::Counter::GpuWaits,
	                                         Common::DebugCounters::Counter::GpuWaitNs);
	const auto result = m_graphics.device.waitSemaphores(&wait_info, UINT64_MAX);
	if (result != vk::Result::eSuccess) {
		// A device lost here is a display-driver TDR, not a validation problem: name the
		// first submission that never signaled so its work can be identified.
		std::printf("--- masterSemaphore wait failed: result=%s tick=%" PRIu64
		            " known=%" PRIu64 " ---\n",
		            vk::to_string(result).c_str(), tick, KnownGpuTick());
		std::printf("--- GPU work at first unsignaled submission (tick %" PRIu64 ") ---\n%s",
		            KnownGpuTick() + 1, GpuWorkTrace::DumpSubmission(KnownGpuTick() + 1).c_str());
		if (m_graphics.device_fault_enabled) {
			// VK_EXT_device_fault names the GPU address that faulted (an invalid buffer
			// device address or descriptor), which a TDR otherwise loses.
			std::array<VkDeviceFaultAddressInfoEXT, 8> address_infos {};
			std::array<VkDeviceFaultVendorInfoEXT, 8>  vendor_infos {};
			VkDeviceFaultCountsEXT counts {VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
			counts.addressInfoCount = static_cast<uint32_t>(address_infos.size());
			counts.vendorInfoCount  = static_cast<uint32_t>(vendor_infos.size());
			VkDeviceFaultInfoEXT fault {VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
			fault.pAddressInfos = address_infos.data();
			fault.pVendorInfos  = vendor_infos.data();
			const auto fault_info = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceFaultInfoEXT;
			if (fault_info != nullptr &&
			    fault_info(static_cast<VkDevice>(m_graphics.device), &counts, &fault) ==
			        VK_SUCCESS) {
				std::printf("--- device fault: %s addresses=%u vendors=%u ---\n",
				            fault.description, counts.addressInfoCount, counts.vendorInfoCount);
				for (uint32_t i = 0; i < counts.addressInfoCount && i < 8u; i++) {
					std::printf("  address[%u]: type=%d reported=0x%016" PRIx64
					            " precision=0x%016" PRIx64 "\n",
					            i, static_cast<int>(address_infos[i].addressType),
					            static_cast<uint64_t>(address_infos[i].reportedAddress),
					            static_cast<uint64_t>(address_infos[i].addressPrecision));
				}
				for (uint32_t i = 0; i < counts.vendorInfoCount && i < 8u; i++) {
					std::printf("  vendor[%u]: %s code=0x%016" PRIx64 " data=0x%016" PRIx64 "\n",
					            i, vendor_infos[i].description,
					            static_cast<uint64_t>(vendor_infos[i].vendorFaultCode),
					            static_cast<uint64_t>(vendor_infos[i].vendorFaultData));
				}
			}
		}
		std::fflush(stdout);
	}
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess);
	Refresh();
}

} // namespace Libs::Graphics
