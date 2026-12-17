#pragma once

#include <assert.h>
#include <expected>
#include <frg/sharded_slab.hpp>
#include <frg/slab.hpp>
#include <frg/spinlock.hpp>
#include <frg/manual_box.hpp>
#include <physical-buddy.hpp>
#include <thor-internal/arch/stack.hpp>
#include <thor-internal/arch-generic/paging-consts.hpp>
#include <thor-internal/cpu-data.hpp>
#include <thor-internal/error.hpp>
#include <thor-internal/ipl.hpp>

namespace thor {

struct PageMagazine;

struct IrqSpinlock {
	constexpr IrqSpinlock() = default;

	void lock() {
		irqMutex().lock();
		_spinlock.lock();
	}

	void unlock() {
		_spinlock.unlock();
		irqMutex().unlock();
	}

private:
	frg::ticket_spinlock _spinlock;
};

struct KernelVirtualMemory {
	using Mutex = frg::ticket_spinlock;
public:
	// Sizes and alignments of allocations are rounded up to the granule. A granule is the range
	// that one page of KASAN shadow covers, so allocations never share shadow pages.
	static constexpr size_t granule = size_t{kPageSize} << 3;

	static KernelVirtualMemory &global();

	// TODO: make this private
	KernelVirtualMemory();

	KernelVirtualMemory(const KernelVirtualMemory &other) = delete;
	
	KernelVirtualMemory &operator= (const KernelVirtualMemory &other) = delete;

	// Number of pages that an allocation of the given length takes from the magazine
	// that is passed to tryAllocate(). These pages back the KASAN shadow of the allocation;
	// hence, this is zero unless KASAN is enabled.
	static size_t numShadowPages(size_t length);

	// Fails with Error::noMemory if no suitable range is free.
	// The magazine must contain numShadowPages(length) pages.
	std::expected<void *, Error> tryAllocate(size_t length, size_t align, PageMagazine &magazine);

	// Like tryAllocate() above but allocates the pages itself (and blocks for them if possible).
	std::expected<void *, Error> tryAllocate(size_t length, size_t align = kPageSize);

	// Like tryAllocate() but panics on failure. Only for boot-time code and code that cannot fail.
	void *allocate(size_t length, size_t align, PageMagazine &magazine);
	void *allocate(size_t length);
	void *allocate(size_t length, size_t align);

	// The range must be unmapped and shot down.
	void deallocate(void *pointer, size_t length);

private:
	// Returns the range to the tree of holes.
	void release_(void *pointer, size_t size);

	Mutex mutex_;
};

struct MemoryController;

class HeapSlabPolicy {
public:
	static constexpr size_t pagesize = kPageSize;
	void *map(size_t length) {
		return map(length, kPageSize);
	}
	void *map(size_t length, size_t align);
	void unmap(void *ptr, size_t length);

	bool enable_trace() {
#ifdef KERNEL_LOG_ALLOCATIONS
		return true;
#else
		return false;
#endif // KERNEL_LOG_ALLOCATIONS
	}

	template <typename F>
	void walk_stack(F functor) {
		walkThisStack(functor);
	}

	void unpoison(void *pointer, size_t size);
	void unpoison_expand(void *pointer, size_t size);
	void poison(void *pointer, size_t size);

	void output_trace(void *buffer, size_t size);

	uint32_t shard_id() const {
		return shard;
	}

	// Controller that is charged for the pages that the pool maps (or null for the kernel).
	MemoryController *account = nullptr;
	// Index of the CPU that uses the pool. Pools of a CPU are never used concurrently.
	uint32_t shard = 0;
};

static_assert(frg::sharded_slab::aligned_map_policy<HeapSlabPolicy>);
static_assert(frg::sharded_slab::sharded_policy<HeapSlabPolicy>);
static_assert(frg::slab::has_poisoning_support<HeapSlabPolicy>);
#ifdef KERNEL_LOG_ALLOCATIONS
static_assert(frg::slab::has_trace_support<HeapSlabPolicy>);
#endif

extern PerCpu<frg::sharded_slab_pool<HeapSlabPolicy>> heapSlabPool;
// We use this variable to check for reentrancy (i.e., for error checking).
extern PerCpu<std::atomic<bool>> inSlabPool;

struct CoreSlabPolicy {
	static constexpr size_t pagesize = kPageSize;
	static constexpr size_t sb_size = kPageSize;
	static constexpr size_t slabsize = kPageSize;

	uintptr_t map(size_t size, size_t align);
	void unmap(uintptr_t address, size_t size);
};

using CoreAllocator = frg::slab_allocator<CoreSlabPolicy, IrqSpinlock>;

// TODO: we do not really want to return a mutable reference here,
//       but frg::construct requires it for now.
CoreAllocator &getCoreAllocator();

// Slow path of heap allocations after the pool failed: refills the current context's magazine.
// Returns false if the pool failed without wanting pages, i.e., if retrying is pointless.
bool refillHeapMagazine();
// Slow path of heap allocations that fail instead of refilling: forgets the pages that the pool wanted.
void abandonHeapMagazineRefill();

[[noreturn]] void panicHeapAllocationFailed(size_t size);

struct Allocator {
	// Objects up to this size are served from slab chunks; their allocate() never fails.
	// Larger objects get their own kernel virtual memory, which can be exhausted.
	static constexpr size_t maxInfallibleSize
			= frg::slab_policy_traits<HeapSlabPolicy>::max_bucket_size;

	struct Guard : IplGuard<ipl::noSchedule> {
		Guard() {
			auto cpu = getCpuData();
			assert(!inSlabPool.get(cpu).load(std::memory_order_relaxed));
			inSlabPool.get(cpu).store(true, std::memory_order_relaxed);
		}

		~Guard() {
			auto cpu = getCpuData();
			assert(inSlabPool.get(cpu).load(std::memory_order_relaxed));
			inSlabPool.get(cpu).store(false, std::memory_order_relaxed);
		}
	};

	// Panics if the allocation fails, which only happens for sizes above maxInfallibleSize.
	void *allocate(size_t size) const {
		{
			Guard guard;
			auto &pool = heapSlabPool.get();
			if(auto p = pool.allocate(size); p) [[likely]]
				return p;
		}
		auto p = refillAndAllocate_(size);
		if(!p) [[unlikely]]
			panicHeapAllocationFailed(size);
		return p;
	}

	// Unlike allocate(), this does not block for the pages of the heap.
	// Returns null if they are not available right away (without an ExecutorContext, it panics instead).
	void *try_allocate(size_t size) const {
		Guard guard;
		auto &pool = heapSlabPool.get();
		auto p = pool.allocate(size);
		if(!p) [[unlikely]]
			abandonHeapMagazineRefill();
		return p;
	}

	void deallocate(void *p, size_t size) const {
		(void)size;
		Guard guard;
		auto &pool = heapSlabPool.get();
		pool.deallocate(p);
	}

	void free(void *p) const {
		Guard guard;
		auto &pool = heapSlabPool.get();
		pool.deallocate(p);
	}

private:
	// Slow path of allocate() if the pool needs a refill. Returns null on failure.
	void *refillAndAllocate_(size_t size) const;
};

// TODO: KernelAlloc the kernelAlloc global should be removed in favor of the Allocator class.
using KernelAlloc = Allocator;

extern constinit frg::manual_box<KernelAlloc> kernelAlloc;

} // namespace thor
