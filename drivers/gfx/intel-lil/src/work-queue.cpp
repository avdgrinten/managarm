#include <utility>

#include "work-queue.hpp"

async::result<void> WorkQueue::waitForSpace() {
	while (items_.size() >= maxSize)
		co_await removed_.async_wait_if([&] { return items_.size() >= maxSize; });
}

WorkQueue::Fence WorkQueue::push(std::vector<Fence> waitFor, Work work) {
	last_ = std::make_shared<drm_core::Fence>(fenceContext_);
	auto fence = last_;
	items_.push_back({std::move(waitFor), std::move(work), fence});
	if (!std::exchange(running_, true))
		run();
	return fence;
}

WorkQueue::Fence WorkQueue::pushMarker(std::vector<Fence> waitFor) {
	return push(std::move(waitFor), [last = last_](Fence fence) -> async::result<void> {
		if (last)
			co_await last->wait();
		fence->signal();
	});
}

async::result<void> WorkQueue::drain() {
	while (!items_.empty())
		co_await removed_.async_wait_if([&] { return !items_.empty(); });
}

async::detached WorkQueue::run() {
	auto self = shared_from_this();
	while (!items_.empty()) {
		auto &item = items_.front();
		for (auto &fence : item.waitFor) {
			// Earlier work of the same queue is done first in any case.
			if (fence->context() != fenceContext_)
				co_await fence->wait();
		}
		co_await item.work(item.fence);
		items_.pop_front();
		removed_.raise();
	}
	running_ = false;
}
