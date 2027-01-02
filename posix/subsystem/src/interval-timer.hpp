#pragma once

#include <async/cancellation.hpp>
#include <async/result.hpp>
#include <helix/timer.hpp>
#include <atomic>
#include <memory>
#include <stdint.h>
#include <time.h>

namespace posix {

struct IntervalTimer {
	// The initial expiration is an absolute time of the given clock.
	IntervalTimer(clockid_t clock, uint64_t initial, uint64_t interval)
		: clock_(clock), initial_(initial), interval_(interval), nextExpiration_(initial) {
	}

	virtual ~IntervalTimer() {}

	// Static function that arms the timer and keeps it alive until expiration or cancellation.
	static async::detached arm(std::shared_ptr<IntervalTimer> timer);

	void getTime(uint64_t &initial, uint64_t &interval);

	void cancel() {
		cancelEvt_.cancel();
	}

	// Called when the timer expires. The argument is the number of expirations since the last call;
	// it is greater than one if intervals were missed.
	virtual void raise(uint64_t expirations) = 0;

	// Called after final timer expiration.
	virtual void expired() = 0;

protected:
	// Either CLOCK_MONOTONIC or CLOCK_REALTIME.
	clockid_t clock_;
	uint64_t initial_ = 0;
	uint64_t interval_ = 0;
	// Set at construction and advanced by arm(); read by getTime().
	std::atomic<uint64_t> nextExpiration_ = 0;

private:
	// Returns false if the timer was cancelled.
	async::result<bool> awaitExpiration_();

	async::cancellation_event cancelEvt_;
};

} // namespace posix
