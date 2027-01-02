#include <frg/safe_int.hpp>
#include <helix/timer.hpp>

#include "clocks.hpp"
#include "interval-timer.hpp"

namespace {

uint64_t add_sat(uint64_t x, uint64_t y) {
	uint64_t r;
	if (!(frg::safe_int{x} + frg::safe_int{y}).into(r))
		return UINT64_MAX;
	return r;
}

}

namespace posix {

// Static function that arms the timer and keeps it alive until expiration or cancellation.
async::detached IntervalTimer::arm(std::shared_ptr<IntervalTimer> timer) {
	if(!timer->initial_ && !timer->interval_)
		co_return;

	while(true) {
		if(!(co_await timer->awaitExpiration_()))
			co_return;

		if(!timer->interval_) {
			timer->raise(1);
			co_return timer->expired();
		}

		uint64_t expiration = timer->nextExpiration_;
		uint64_t now = getClockNanos(timer->clock_);
		uint64_t expirations = 1;
		if(now > expiration)
			expirations += (now - expiration) / timer->interval_;
		timer->nextExpiration_ = add_sat(expiration, expirations * timer->interval_);
		timer->raise(expirations);
	}
}

async::result<bool> IntervalTimer::awaitExpiration_() {
	if(clock_ == CLOCK_REALTIME)
		co_return co_await sleepUntilRealtime(nextExpiration_, cancelEvt_);
	co_return co_await helix::sleepUntil(nextExpiration_, cancelEvt_);
}

void IntervalTimer::getTime(uint64_t &initial, uint64_t &interval) {
	auto now = getClockNanos(clock_);
	uint64_t nextExpiration = nextExpiration_;

	if(nextExpiration > now)
		initial = nextExpiration - now;
	else
		initial = 1;

	interval = interval_;
}

} // namespace posix
