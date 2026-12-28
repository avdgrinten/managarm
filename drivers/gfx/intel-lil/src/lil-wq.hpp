#pragma once

#include <set>
#include <stdint.h>

#include <async/oneshot-event.hpp>
#include <async/recurring-event.hpp>
#include <async/result.hpp>
#include <frg/list.hpp>
#include <lil/imports.h>

// The work queues that lil runs on, see lil_create_work().

struct LilWork {
	LilWq *const wq;
	void (*const fn)(void *data);
	void *const data;

	bool pending = false;
	// Only for those that are delayed; 0 for the others.
	uint64_t at = 0;
	frg::default_list_hook<LilWork> hook;
};

struct LilWq {
	LilWq() { run(); }

	LilWq(const LilWq &) = delete;
	LilWq &operator=(const LilWq &) = delete;

	void schedule(LilWork *work, uint64_t at);

private:
	using List = frg::intrusive_list<
	    LilWork,
	    frg::locate_member<LilWork, frg::default_list_hook<LilWork>, &LilWork::hook>>;

	static constexpr uint64_t noDeadline = ~uint64_t{0};

	async::detached run();
	// Makes run() look at the delayed items at that time.
	void arm(uint64_t at);
	async::detached wakeUpAt(uint64_t at);

	// Moves the items whose time has come to due_.
	void collectDue();
	// Removes the next item that is due; null if there is none.
	LilWork *takeDue();

	// In the order in which they are supposed to run.
	List due_;
	List delayed_;
	uint64_t firstDeadline_ = noDeadline;
	// The times for which there are timers. Timers are not cancelled, as that would have to wait
	// for the kernel each time that an item is scheduled; waking up too early does no harm.
	std::set<uint64_t> timers_;
	async::recurring_event changed_;
};

// An operation of lil that a coroutine waits for. It has to exist until the operation is done.
struct LilOperation {
	LilOperation() = default;
	LilOperation(const LilOperation &) = delete;
	LilOperation &operator=(const LilOperation &) = delete;

	LilCallback callback() {
		auto fn = [](void *data, LilError status) {
			auto self = static_cast<LilOperation *>(data);
			self->status_ = status;
			self->done_.raise();
		};
		return {.fn = fn, .data = this};
	}

	async::result<LilError> wait() {
		co_await done_.wait();
		co_return status_;
	}

private:
	async::oneshot_event done_;
	LilError status_ = LIL_SUCCESS;
};
