#include <thor-internal/cancel.hpp>
#include <thor-internal/cpu-data.hpp>

namespace thor {

CancelRegistry::CancelRegistry() { }

CancelGuard CancelRegistry::registerTag(uint64_t cancellationTag) {
	if (!cancellationTag)
		return {};

	// TODO: It may be possible to do this without allocations,
	//       e.g., by embedding the Node into a coroutine frame.
	//       One possibility would be using a specialized coroutine promise type
	//       that embeds the Node.

	auto node = frg::construct<CancelNode>(*kernelAlloc);
	node->tag = cancellationTag;

	{
		auto irqLock = frg::guard(&irqMutex());
		auto lock = frg::guard(&mutex_);

		tree_.insert(node);
	}

	return CancelGuard{node};
}

void CancelRegistry::unregisterTag(CancelGuard guard) {
	auto node = guard.node_;
	if (!node)
		return;
	guard.node_ = nullptr;

	{
		auto irqLock = frg::guard(&irqMutex());
		auto lock = frg::guard(&mutex_);

		tree_.remove(node);
	}

	// cancel() only accesses nodes under mutex_; hence, the node cannot be in use anymore.
	frg::destruct(*kernelAlloc, node);
}

void CancelRegistry::cancel(uint64_t cancellationTag) {
	if (!cancellationTag)
		return;

	async::deferred_cancellation deferred;
	{
		auto irqLock = frg::guard(&irqMutex());
		auto lock = frg::guard(&mutex_);

		// Find leftmost node with this tag by walking down the tree.
		CancelNode *leftmost = nullptr;
		auto current = tree_.get_root();
		while (current) {
			if (cancellationTag < current->tag) {
				current = CancelNodeTree::get_left(current);
			} else if (cancellationTag > current->tag) {
				current = CancelNodeTree::get_right(current);
			} else {
				// Found a match. Continue left to find leftmost.
				leftmost = current;
				current = CancelNodeTree::get_left(current);
			}
		}

		for (auto it = leftmost; it && it->tag == cancellationTag; it = CancelNodeTree::successor(it)) {
			if (it->cancelled)
				continue;
			it->cancelled = true;
			it->event.cancel_deferred(deferred);
		}
	}

	// Callbacks may resume coroutines that destroy their nodes, so we must not hold mutex_.
	// Nodes outlive their pending callbacks since operations only complete after their handler ran.
	deferred.invoke();
}

} // namespace thor
