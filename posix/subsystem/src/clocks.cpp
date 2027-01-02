#include <assert.h>
#include <async/algorithm.hpp>
#include <async/recurring-event.hpp>
#include <atomic>
#include <core/clock.hpp>
#include <frg/safe_int.hpp>
#include <hel.h>
#include <helix/clock.hpp>
#include <helix/timer.hpp>
#include <print>

#include "clocks.hpp"

namespace posix {

namespace {

// Incremented after CLOCK_REALTIME was set.
std::atomic<uint64_t> realtimeSetSeq;
async::recurring_event realtimeSetBell;

} // anonymous namespace

uint64_t convertToNanos(const timespec &ts, bool relative) {
	auto nanosSafe = frg::safe_int{static_cast<uint64_t>(ts.tv_sec)} * frg::safe_int<uint64_t>{1'000'000'000}
			+ frg::safe_int{static_cast<uint64_t>(ts.tv_nsec)};
	uint64_t nanos;
	if (!nanosSafe.into(nanos))
		nanos = UINT64_MAX;

	if(relative) {
		auto now = helix::getClock();
		uint64_t r;
		if(!(frg::safe_int{now} + frg::safe_int{nanos}).into(r))
			return UINT64_MAX;
		return r;
	}
	return nanos;
}

uint64_t getClockNanos(clockid_t clock) {
	if(clock == CLOCK_REALTIME)
		return clk::getRealtimeNanos();
	assert(clock == CLOCK_MONOTONIC);
	return helix::getClock();
}

async::result<bool> sleepUntilRealtime(uint64_t nanos, async::cancellation_token ct) {
	while(true) {
		// Load this before reading the clock, such that we do not miss changes of the clock.
		auto seq = realtimeSetSeq.load(std::memory_order_acquire);

		auto now = getClockNanos(CLOCK_REALTIME);
		// Go through the kernel even if the time has passed. Otherwise, timers with tiny intervals never yield.
		if(now >= nanos)
			co_return co_await helix::sleepUntil(0, ct);

		uint64_t deadline;
		if(!(frg::safe_int{helix::getClock()} + frg::safe_int{nanos - now}).into(deadline))
			deadline = UINT64_MAX;

		co_await async::race_and_cancel(
			async::lambda([&](async::cancellation_token c) -> async::result<void> {
				co_await helix::sleepUntil(deadline, c);
			}),
			async::lambda([&](async::cancellation_token c) -> async::result<void> {
				(void)(co_await realtimeSetBell.async_wait_if([&] {
					return realtimeSetSeq.load(std::memory_order_acquire) == seq;
				}, c));
			}),
			async::lambda([&](async::cancellation_token c) -> async::result<void> {
				co_await async::suspend_indefinitely(c, ct);
			})
		);
		if(ct.is_cancellation_requested())
			co_return false;
	}
}

void notifyRealtimeSet() {
	realtimeSetSeq.fetch_add(1, std::memory_order_acq_rel);
	realtimeSetBell.raise();
}

} // namespace posix
