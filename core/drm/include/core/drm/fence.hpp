#pragma once

#include <stdint.h>

#include <async/cancellation.hpp>
#include <async/oneshot-event.hpp>
#include <async/result.hpp>

namespace drm_core {

// Allocates num consecutive fence contexts and returns the first (like Linux' dma_fence_context_alloc()).
uint64_t allocateFenceContext(uint64_t num);

// Signaled once when the work that it tracks completes (like Linux' dma_fence).
struct Fence {
	// Fences of the same context belong to work that is submitted to the same in-order timeline.
	explicit Fence(uint64_t context)
	: _context{context} { }

	Fence(const Fence &) = delete;
	Fence &operator=(const Fence &) = delete;

	uint64_t context() const {
		return _context;
	}

	bool isSignaled() const {
		return _signaled;
	}

	// The time (in ns, like helix::getClock()) at which the fence was signaled.
	uint64_t signalTimestamp() const {
		return _signalTimestamp;
	}

	void signal();

	// Returns false if the wait was cancelled.
	async::result<bool> wait(async::cancellation_token ct = {});

private:
	uint64_t _context;
	bool _signaled = false;
	uint64_t _signalTimestamp = 0;
	async::oneshot_event _event;
};

} // namespace drm_core
