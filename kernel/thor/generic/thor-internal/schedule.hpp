#pragma once

#include <stddef.h>
#include <stdint.h>

#include <frg/list.hpp>
#include <frg/pairing_heap.hpp>
#include <frg/spinlock.hpp>
#include <thor-internal/cpu-data.hpp>
#include <thor-internal/ipl.hpp>
#include <thor-internal/arch-generic/cpu.hpp>

namespace thor {

template<typename ImageAccessor>
inline bool deferPreemption(ImageAccessor image) {
	if (image.iplState()->current < ipl::noPreemption)
		return false;
	deferToIplLowerThan(ipl::noPreemption);
	return true;
}

struct Scheduler;
struct CpuData;

enum class ScheduleType {
	none,
	idle,
	regular
};

enum class ScheduleState {
	null,
	attached,
	pending,
	active
};

// Type for system progress and unfairness.
// In units of fractional nanoseconds. We store this as a fixed point number.
using Progress = __int128;

// Number of fractional bits in Progress.
// Note that this must be <= 62 such that (1 << progressShift) is int64_t range.
constexpr int progressShift = 62;

// Convert Progress to whole nanoseconds.
inline int64_t progressToNanos(Progress p) {
	return static_cast<int64_t>(p >> progressShift);
}

struct ScheduleEntity {
	friend struct Scheduler;

	static int orderPriority(const ScheduleEntity *a, const ScheduleEntity *b);
	static bool scheduleBefore(const ScheduleEntity *a, const ScheduleEntity *b);

	// Pinned entities only ever run on the CPU that they are enqueued on.
	ScheduleEntity(ScheduleType type = ScheduleType::regular, bool pinned = false);

	ScheduleEntity(const ScheduleEntity &) = delete;

	ScheduleEntity &operator= (const ScheduleEntity &) = delete;

protected:
	~ScheduleEntity();

public:
	ScheduleType type() const {
		return type_;
	}

	[[ noreturn ]] virtual void invoke() = 0;

	// Precondition: Preemption must be safe at the call site.
	//               In particular, before the caller disables interrupts,
	//               it should be on a code path with currentIpl() < ipl::noPreemption.
	//               ipl is the IPL of that code path.
	// Precondition: !intsAreEnabled().
	virtual void handlePreemption(Ipl ipl) = 0;
	// Must only be called if the image's IPL < ipl::noPreemption.
	// Precondition: !intsAreEnabled().
	virtual void handlePreemption(IrqImageAccessor image) = 0;

	uint64_t runTime() {
		return _runTime;
	}

private:
	const ScheduleType type_;
	const bool pinned_;

	// Scheduler that the entity was last enqueued on.
	// Only changes while the entity is in state ScheduleState::attached.
	Scheduler *_scheduler;

	ScheduleState state;
	int priority;

	// Whether another CPU may run the entity while it is queued.
	// Decided whenever the entity stops running; false while it is picked or running.
	// While the entity is queued, it is protected by the mutex of the entity's scheduler.
	bool migratable_;

	frg::default_list_hook<ScheduleEntity> listHook;
	frg::pairing_heap_hook<ScheduleEntity> heapHook;

	uint64_t _refClock;
	uint64_t _runTime;

	// Scheduler::_systemProgress value at some slice T.
	// Invariant: This entity's state did not change since T.
	Progress refProgress;

	// Unfairness value at slice T.
	Progress baseUnfairness;
};

struct ScheduleGreater {
	bool operator() (const ScheduleEntity *a, const ScheduleEntity *b) {
		if(int po = ScheduleEntity::orderPriority(a, b); po)
			return po > 0;
		return !ScheduleEntity::scheduleBefore(a, b);
	}
};

struct Scheduler {
	// Note: the scheduler's methods (e.g., associate, unassociate, resume, ...)
	// may be called from any CPU, *however*, calling them on the same ScheduleEntity is
	// *not* thread-safe without additional synchronization!

	static void associate(ScheduleEntity *entity, Scheduler *scheduler);
	static void unassociate(ScheduleEntity *entity);

	// Precondition: IRQs are disabled. For threads, the thread's mutex is held,
	//               which prevents concurrent changes of the entity's scheduler.
	static void setPriority(ScheduleEntity *entity, int priority);

	// Enqueue the entity on the scheduler that it was last enqueued on.
	static void resume(ScheduleEntity *entity);
	// Enqueue the entity on target, which becomes its scheduler.
	// Precondition: the entity is in state ScheduleState::attached.
	static void resume(ScheduleEntity *entity, Scheduler *target);
	// Move the entity from the wait queue of its scheduler to target if another CPU may run it.
	// Returns false if the entity is not queued, may not run elsewhere or is already on target.
	// Precondition: IRQs are disabled and entity stays alive (e.g., since it is RCU protected).
	//               For threads, the thread's mutex is held, which prevents concurrent
	//               resume() calls from changing the entity's scheduler.
	static bool moveQueued(ScheduleEntity *entity, Scheduler *target);
	// If migratable is set, the entity may run on another CPU once it is resumed.
	static void suspendCurrent(bool migratable);

	Scheduler(CpuData *cpu_context);

	Scheduler(const Scheduler &) = delete;

	Scheduler &operator= (const Scheduler &) = delete;

private:
	Progress _liveUnfairness(const ScheduleEntity *entity);
	int64_t _liveRuntime(const ScheduleEntity *entity);

public:
	// This function *must* be called in IRQ/fault/syscall exit paths
	// if the IRQ/fault/syscall handler may have woken up threads.
	// Note that this includes timer interrupts and IPIs.
	//
	// In particular, we need to check for preemption (e.g., due to a change in priority)
	// and/or renew the schedule (e.g., if the length of the time slice has changed).
	// See Scheduler::_requestPreemptionCheck() for details.
	//
	// If this function returns true, IRQs/faults/syscalls *must* call into handlePreemption().
	bool mustCallPreemption() {
		return _mustCallPreemption;
	}

	// Force mustCallPreemption() to return true.
	// For example, this is useful to implement the preemption IRQ.
	void forcePreemptionCall() {
		_mustCallPreemption = true;
	}

	// Suppress mustCallPreemption() if a scheduling interrupt is pending.
	// This avoids unnecessary calls into checkPreemption().
	void suppressRenewalUntilInterrupt();

	void checkPreemption(IrqImageAccessor image) {
		assert(image.intsEnabled());
		if (!mustCallPreemption())
			return;
		if (deferPreemption(image))
			return;
		currentRunnable()->handlePreemption(image);
	}

	// See ScheduleEntity::handlePreemption() for the meaning of ipl.
	void checkPreemption(Ipl ipl) {
		if (!mustCallPreemption())
			return;
		currentRunnable()->handlePreemption(ipl);
	}

	void update();
	void updateState();
	void updateQueue();

private:
	void _updateState();
	void _updateQueue();

public:

	// If migratable is set, the current entity may run on another CPU once it is unscheduled.
	bool maybeReschedule(bool migratable);
	// See maybeReschedule() for migratable; it is ignored if the current entity was suspended.
	void forceReschedule(bool migratable);

	[[noreturn]] void commitReschedule();
	void renewSchedule();

	ScheduleEntity *currentRunnable();

	// Number of entities that wait for this CPU, i.e., pending ones and ones in the wait queue.
	// Other CPUs read this to look for threads to steal.
	size_t numQueued() {
		return numQueued_.load(std::memory_order_relaxed);
	}

	// Returns the entity that this CPU would run next if another CPU may run it instead.
	// The result can be outdated by the time the caller uses it; see moveQueued().
	// Precondition: IRQs are disabled.
	ScheduleEntity *peekMigratable();

private:
	void _unschedule(bool migratable);
	void _schedule();

	// Removes the entity from the wait queue if another CPU may run it.
	// On success, the entity is in state ScheduleState::attached.
	bool _takeQueued(ScheduleEntity *entity);

	// Ask the load balancer for a thread that waits for another CPU and schedule it.
	// Precondition: _scheduled is the idle task and no locks are held.
	void _steal();

private:
	// Makes the CPU of this scheduler call into checkPreemption() soon.
	void _requestPreemptionCheck();

	void _updatePreemption();

	// entity is _current or, if no entity is current yet, _scheduled.
	void _updateRunningEntity(ScheduleEntity *entity);
	void _updateWaitingEntity(ScheduleEntity *entity);

	void _updateEntityStats(ScheduleEntity *entity);

	CpuData *_cpuContext;

	// Only changed by this CPU while it holds _mutex, so other CPUs can read them under _mutex.
	ScheduleEntity *_current;
	ScheduleEntity *_scheduled = nullptr;

	// Protected by _mutex.
	frg::pairing_heap<
		ScheduleEntity,
		frg::locate_member<
			ScheduleEntity,
			frg::pairing_heap_hook<ScheduleEntity>,
			&ScheduleEntity::heapHook
		>,
		ScheduleGreater
	> _waitQueue;

	// Protected by _mutex.
	size_t _numWaiting = 0;

	// See numQueued().
	std::atomic<size_t> numQueued_{0};

	// See mustCallPreemption().
	bool _mustCallPreemption{false};

	// The last tick at which the scheduler's state (i.e. progress) was updated.
	// In our model this is the time point at which slice T started.
	uint64_t _refClock = 0;

	// Start of the current timeslice.
	uint64_t _sliceClock;

	// This variables stores sum{t = 0, ... T} w(t)/n(t).
	// This allows us to easily track u_p(T) for all waiting processes.
	// Protected by _mutex.
	Progress _systemProgress = 0;

	// ----------------------------------------------------------------------------------
	// Management of pending entities.
	// ----------------------------------------------------------------------------------

	frg::ticket_spinlock _mutex;

	// Protected by _mutex.
	frg::intrusive_list<
		ScheduleEntity,
		frg::locate_member<
			ScheduleEntity,
			frg::default_list_hook<ScheduleEntity>,
			&ScheduleEntity::listHook
		>
	> _pendingList;
};

// Similar to Scheduler::checkPreemption() but specialized for threads.
void checkThreadPreemption(Ipl ipl);
void checkThreadPreemption(FaultImageAccessor image);

extern PerCpu<Scheduler> localScheduler;

} // namespace thor
