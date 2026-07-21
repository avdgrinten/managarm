#include <thor-internal/cancel.hpp>
#include <thor-internal/cpu-data.hpp>

namespace thor {

CancelRegistry::CancelRegistry() { }

void CancelRegistry::registerNode(CancelNode *node) {
	assert(node->tag);

	auto irqLock = frg::guard(&irqMutex());
	auto lock = frg::guard(&mutex_);

	tree_.insert(node);
}

void CancelRegistry::unregisterNode(CancelNode *node) {
	auto irqLock = frg::guard(&irqMutex());
	auto lock = frg::guard(&mutex_);

	tree_.remove(node);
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
	// Nodes outlive their pending callbacks by the contract on get_cancellation_token.
	deferred.invoke();
}

} // namespace thor
