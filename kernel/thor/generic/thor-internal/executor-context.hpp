#pragma once

#include <thor-internal/arch/asm.h>
#include <thor-internal/physical.hpp>
#include <thor-internal/rcu-base.hpp>

namespace thor {

struct UserAccessRegion;
struct WorkQueue;

// Note: This struct is accessed from assembly.
// Do not change the field offsets!
struct AssemblyExecutorContext {
	// Armed by the user-access routines while they touch user memory.
	UserAccessRegion *uar{nullptr};
};

static_assert(offsetof(AssemblyExecutorContext, uar) == THOR_EXECUTOR_CONTEXT_UAR);

// This class uniquely identifies a thread or fiber.
// RCU protected such that we can reference this from mutex implementations,
// WorkQueue or similar with worrying about lifetimes.
struct ExecutorContext : AssemblyExecutorContext, RcuCallable {
	static ExecutorContext *create(MemoryController *account);

	// Destroy this ExecutorContext after RCU grace period.
	static void retire(ExecutorContext *ctx);

	ExecutorContext();

	ExecutorContext(const ExecutorContext &) = delete;

	ExecutorContext &operator= (const ExecutorContext &) = delete;

	// Used by AdaptiveMutex to test if the context is still active (i.e., running on any CPU).
	std::atomic<bool> active{false};
	WorkQueue *exceptionalWq{nullptr};
	PageMagazine heapMagazine;
	// Pages on top of the class floor that allocations which this context blocks for leave free.
	size_t memoryFloor{0};
	// Whether allocations may block this context to wait for memory (see canBlockForMemory()).
	bool mayBlockForMemory{false};
};

} // namespace thor
