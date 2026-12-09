#pragma once

#include <stdint.h>

#include <assert.h>
#include <async/cancellation.hpp>
#include <frg/rbtree.hpp>
#include <frg/spinlock.hpp>

namespace thor {

// Private helper struct for CancelRegistry.
// Nodes are embedded into cancellable coroutine frames; see cancellable_coroutine_promise.
struct CancelNode {
	uint64_t tag;
	bool cancelled = false;
	async::cancellation_event event;
	frg::rbtree_hook treeNode;
};

struct CancelNodeLess {
	bool operator() (const CancelNode &a, const CancelNode &b) {
		return a.tag < b.tag;
	}
};

using CancelNodeTree = frg::rbtree<CancelNode, &CancelNode::treeNode, CancelNodeLess>;

// Maps cancellation tags to in-flight operations (for kHelSubmitCancel).
struct CancelRegistry {
public:
	CancelRegistry();

	CancelRegistry(const CancelRegistry &) = delete;

	CancelRegistry &operator= (const CancelRegistry &) = delete;

	void registerNode(CancelNode *node);

	// Once unregisterNode() returns, cancel() cannot access the node anymore.
	void unregisterNode(CancelNode *node);

	// cancel() only accesses nodes under mutex_; it invokes cancellation callbacks after dropping it.
	// cancel() must not be called with spinlocks held since it invokes cancellation callbacks.
	void cancel(uint64_t cancellationTag);

private:
	frg::ticket_spinlock mutex_;

	CancelNodeTree tree_;
};

} // namespace thor
