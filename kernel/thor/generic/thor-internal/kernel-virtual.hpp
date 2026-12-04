#pragma once

#include <async/algorithm.hpp>
#include <thor-internal/arch-generic/asid.hpp>
#include <thor-internal/arch-generic/paging.hpp>
#include <thor-internal/coroutine.hpp>
#include <thor-internal/kernel-heap.hpp>
#include <thor-internal/work-queue.hpp>

namespace thor {

// Shoots down a range of the kernel page space and returns it to KernelVirtualMemory afterwards.
// The range must be unmapped already. fn is invoked after the shootdown completes.
template<typename A, typename F>
void shootdownAndDeallocate(A allocator, void *pointer, size_t size, F fn) {
	// Before the work queues exist, only the boot CPU runs; hence, no other TLB caches the range.
	if(!getCpuData()->criticalWorkQueue) {
		// The boot CPU creates its work queues before it starts the other CPUs.
		assert(!getCpuData()->cpuIndex);
		for(size_t offset = 0; offset < size; offset += kPageSize)
			invalidatePage(globalBindingId, reinterpret_cast<const char *>(pointer) + offset);
		fn();
		KernelVirtualMemory::global().deallocate(pointer, size);
		return;
	}

	spawnOnWorkQueue(
		std::move(allocator),
		WorkQueue::criticalQueue().lock(),
		async::transform(
			shootdown(
				&KernelPageSpace::global(),
				reinterpret_cast<VirtualAddr>(pointer),
				size,
				WorkQueue::criticalQueue().get()
			),
			[pointer, size, fn = std::move(fn)] mutable {
				fn();
				KernelVirtualMemory::global().deallocate(pointer, size);
			}
		)
	);
}

} // namespace thor
