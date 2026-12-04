#include <thor-internal/arch-generic/paging.hpp>
#include <thor-internal/debug.hpp>
#include <thor-internal/kernel-heap.hpp>
#include <thor-internal/kernel-stack.hpp>
#include <thor-internal/kernel-virtual.hpp>
#include <thor-internal/physical.hpp>

namespace thor {

namespace {

constexpr size_t guardedSize = UniqueKernelStack::kSize + kPageSize;

// The lowest page of the range stays unmapped and acts as a guard page.
void mapStackPages(void *pointer, PageMagazine &magazine) {
	for(size_t offset = 0; offset < UniqueKernelStack::kSize; offset += kPageSize) {
		KernelPageSpace::global().mapSingle4k(
				reinterpret_cast<VirtualAddr>(pointer) + guardedSize
						- UniqueKernelStack::kSize + offset,
				magazine.pages.pop(), page_access::write, CachingMode::null);
	}
}

} // namespace

std::expected<UniqueKernelStack, Error> UniqueKernelStack::make() {
	// Allocate the pages first: we block for them but not for kernel virtual memory.
	PageMagazine magazine;
	magazine.wanted = kSize / kPageSize;
	if(auto e = magazine.refill(); !e)
		return std::unexpected{e.error()};

	auto pointer = KernelVirtualMemory::global().tryAllocate(guardedSize);
	if(!pointer)
		return std::unexpected{pointer.error()};

	mapStackPages(*pointer, magazine);
	return UniqueKernelStack(reinterpret_cast<char *>(*pointer) + guardedSize);
}

UniqueKernelStack UniqueKernelStack::makeInfallible() {
	PageMagazine magazine;
	magazine.wanted = kSize / kPageSize;
	magazine.refillInfallible();

	auto pointer = KernelVirtualMemory::global().allocate(guardedSize);

	mapStackPages(pointer, magazine);
	return UniqueKernelStack(reinterpret_cast<char *>(pointer) + guardedSize);
}

UniqueKernelStack::~UniqueKernelStack() {
	if(!_base)
		return;

	auto address = reinterpret_cast<uintptr_t>(_base - guardedSize);

	PageChain pages;
	for(size_t offset = 0; offset < kSize; offset += kPageSize)
		pages.push(KernelPageSpace::global().unmapSingle4k(
				address + guardedSize - kSize + offset));

	shootdownAndDeallocate(*kernelAlloc, reinterpret_cast<void *>(address), guardedSize,
		[pages = std::move(pages)] mutable {
			while(!pages.empty())
				physicalAllocator->free(pages.pop(), kPageSize);
		}
	);
}

} //namespace thor
