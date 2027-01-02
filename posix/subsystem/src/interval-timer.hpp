#pragma once

#include <async/cancellation.hpp>
#include <helix/timer.hpp>
#include <atomic>
#include <memory>
#include <stdint.h>

namespace posix {

struct IntervalTimer {
	IntervalTimer(uint64_t initial, uint64_t interval)
		: initial_(initial), interval_(interval), nextExpiration_(initial) {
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
	uint64_t initial_ = 0;
	uint64_t interval_ = 0;
	// Set at construction and advanced by arm(); read by getTime().
	std::atomic<uint64_t> nextExpiration_ = 0;

private:
	async::cancellation_event cancelEvt_;
};

} // namespace posix
