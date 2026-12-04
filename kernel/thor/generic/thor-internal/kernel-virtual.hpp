#pragma once

#include <async/algorithm.hpp>
#include <thor-internal/arch-generic/asid.hpp>
#include <thor-internal/arch-generic/paging.hpp>
#include <thor-internal/coroutine.hpp>
#include <thor-internal/kernel-heap.hpp>
#include <thor-internal/work-queue.hpp>

namespace thor {

// Shoots down a range of the kernel page space and invokes fn afterwards.
// The range must be unmapped already.
template<typename A, typename F>
void afterKernelShootdown(A allocator, VirtualAddr address, size_t size, F fn) {
	// Before the work queues exist, only the boot CPU runs; hence, no other TLB caches the range.
	if(!getCpuData()->criticalWorkQueue) {
		// The boot CPU creates its work queues before it starts the other CPUs.
		assert(!getCpuData()->cpuIndex);
		for(size_t offset = 0; offset < size; offset += kPageSize)
			invalidatePage(globalBindingId, reinterpret_cast<const void *>(address + offset));
		fn();
		return;
	}

	spawnOnWorkQueue(
		std::move(allocator),
		WorkQueue::criticalQueue().lock(),
		async::transform(
			shootdown(
				&KernelPageSpace::global(),
				address,
				size,
				WorkQueue::criticalQueue().get()
			),
			std::move(fn)
		)
	);
}

// Shoots down a range of the kernel page space and returns it to KernelVirtualMemory afterwards.
// The range must be unmapped already. fn is invoked after the shootdown completes.
template<typename A, typename F>
void shootdownAndDeallocate(A allocator, void *pointer, size_t size, F fn) {
	afterKernelShootdown(std::move(allocator), reinterpret_cast<VirtualAddr>(pointer), size,
		[pointer, size, fn = std::move(fn)] mutable {
			fn();
			KernelVirtualMemory::global().deallocate(pointer, size);
		}
	);
}

} // namespace thor
