#include <algorithm>
#include <cassert>
#include <mutex>

#include <helix/timer.hpp>

#include "lil-wq.hpp"

namespace {

// For how long the items run before the dispatcher can handle events. Without this, nothing else
// would run as long as there are items, as resuming a coroutine takes precedence.
constexpr uint64_t maxBurst = 500'000;

} // namespace

struct LilLock {
	std::mutex mutex;
};

void LilWq::schedule(LilWork *work, uint64_t at) {
	if (at && at <= helix::getClock())
		at = 0;
	if (work->pending) {
		if (!work->at || (at && at >= work->at))
			return;
		delayed_.erase(delayed_.iterator_to(work));
	}

	work->pending = true;
	work->at = at;
	if (at) {
		delayed_.push_back(work);
		firstDeadline_ = std::min(firstDeadline_, at);
		arm(at);
	} else {
		due_.push_back(work);
		changed_.raise();
	}
}

async::detached LilWq::run() {
	// This goes on while there are no items, as whoever schedules the next one may do so before the
	// dispatcher handles events.
	uint64_t burst = 0;
	while (true) {
		while (auto work = takeDue()) {
			auto start = helix::getClock();
			// The item may be scheduled again or freed by its function.
			work->fn(work->data);
			burst += helix::getClock() - start;
			if (burst < maxBurst)
				continue;
			co_await helix::sleepFor(1);
			burst = 0;
		}
		if (firstDeadline_ != noDeadline)
			arm(firstDeadline_);
		co_await changed_.async_wait_if([&] {
			return due_.empty() && firstDeadline_ > helix::getClock();
		});
	}
}

void LilWq::arm(uint64_t at) {
	if (!timers_.empty() && *timers_.begin() <= at)
		return;
	timers_.insert(at);
	wakeUpAt(at);
}

async::detached LilWq::wakeUpAt(uint64_t at) {
	co_await helix::sleepUntil(at, {});
	timers_.erase(at);
	changed_.raise();
}

void LilWq::collectDue() {
	const auto now = helix::getClock();
	if (firstDeadline_ > now)
		return;
	firstDeadline_ = noDeadline;
	for (auto it = delayed_.begin(); it != delayed_.end();) {
		auto work = *it;
		++it;
		if (work->at > now) {
			firstDeadline_ = std::min(firstDeadline_, work->at);
			continue;
		}
		delayed_.erase(delayed_.iterator_to(work));
		work->at = 0;
		due_.push_back(work);
	}
}

LilWork *LilWq::takeDue() {
	collectDue();
	if (due_.empty())
		return nullptr;
	auto work = due_.pop_front();
	work->pending = false;
	return work;
}

LilWork *lil_create_work(LilWq *wq, void (*fn)(void *data), void *data) {
	return new LilWork{.wq = wq, .fn = fn, .data = data, .hook = {}};
}

void lil_free_work(LilWork *work) {
	assert(!work->pending);
	delete work;
}

void lil_schedule_work(LilWork *work, uint64_t at) { work->wq->schedule(work, at); }

uint64_t lil_get_time_ns() { return helix::getClock(); }

LilLock *lil_create_lock() { return new LilLock; }

void lil_free_lock(LilLock *lock) { delete lock; }

uintptr_t lil_lock(LilLock *lock) {
	lock->mutex.lock();
	return 0;
}

void lil_unlock(LilLock *lock, uintptr_t) { lock->mutex.unlock(); }
