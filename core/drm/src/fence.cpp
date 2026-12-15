#include <assert.h>
#include <atomic>

#include <helix/clock.hpp>

#include "core/drm/fence.hpp"

uint64_t drm_core::allocateFenceContext(uint64_t num) {
	static std::atomic<uint64_t> nextContext{1};
	return nextContext.fetch_add(num, std::memory_order_relaxed);
}

void drm_core::Fence::signal() {
	assert(!_signaled);
	_signaled = true;
	_signalTimestamp = helix::getClock();
	_event.raise();
}

async::result<bool> drm_core::Fence::wait(async::cancellation_token ct) {
	if(_signaled)
		co_return true;
	co_return co_await _event.wait(ct);
}
