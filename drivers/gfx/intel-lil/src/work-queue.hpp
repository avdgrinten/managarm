#pragma once

#include <deque>
#include <functional>
#include <memory>
#include <stdint.h>
#include <vector>

#include <async/recurring-event.hpp>
#include <async/result.hpp>
#include <core/drm/fence.hpp>

// Does work in order, each piece once the fences signal that it has to wait for.
class WorkQueue : public std::enable_shared_from_this<WorkQueue> {
public:
	using Fence = std::shared_ptr<drm_core::Fence>;
	// Returns once the next piece can start. The fence has to be signaled when the work is done,
	// which may be later, but not before the fences of earlier pieces.
	using Work = std::function<async::result<void>(Fence fence)>;

	// All fences of the queue have that context.
	explicit WorkQueue(uint64_t fenceContext) : fenceContext_{fenceContext} {}

	// Waits until clients may add more work.
	async::result<void> waitForSpace();

	// Returns the fence that signals when the work is done.
	Fence push(std::vector<Fence> waitFor, Work work);
	// Returns a fence that signals once all earlier work is done, and those fences.
	Fence pushMarker(std::vector<Fence> waitFor);

	// Waits until all work has been started and returned.
	async::result<void> drain();

private:
	static constexpr size_t maxSize = 1024;

	struct Item {
		std::vector<Fence> waitFor;
		Work work;
		Fence fence;
	};

	async::detached run();

	const uint64_t fenceContext_;
	std::deque<Item> items_;
	Fence last_;
	bool running_ = false;
	// Raised when an item is removed.
	async::recurring_event removed_;
};
