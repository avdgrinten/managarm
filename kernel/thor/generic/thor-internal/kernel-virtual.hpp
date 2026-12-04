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
