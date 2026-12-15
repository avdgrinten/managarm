#pragma once

#include <deque>
#include <memory>
#include <optional>
#include <stdint.h>
#include <vector>

#include <async/cancellation.hpp>
#include <async/recurring-event.hpp>
#include <async/result.hpp>

#include "fence.hpp"

namespace drm_core {

// A container for fences that userspace refers to by handle (like Linux' drm_syncobj).
// Timeline syncobjs hold a set of fences per point; like in Linux' dma_fence_chain, a point is
// only signaled once all previous points are signaled as well. Binary syncobjs only use point 0.
// Like in the uAPI, point 0 selects binary semantics in findFences() (which then refers to all
// points) and submit() (which then replaces all points).
struct Syncobj {
	Syncobj() = default;

	Syncobj(const Syncobj &) = delete;
	Syncobj &operator=(const Syncobj &) = delete;

	// Removes all points (such that waits for any point block until new fences are submitted).
	void reset();

	// Replaces all points by a single point 0 that signals once all fences are signaled.
	void replaceFences(std::vector<std::shared_ptr<Fence>> fences);

	// Appends point to the timeline. Like on Linux, points that do not increase are clamped.
	// Unlike Linux, they do not start a new fence context: lookups and queries of earlier points
	// still resolve per point (Linux' results there depend on dma_fence_chain garbage collection).
	void addPoint(uint64_t point, std::vector<std::shared_ptr<Fence>> fences);

	// Replaces all points (for point 0) or appends point.
	void submit(uint64_t point, std::vector<std::shared_ptr<Fence>> fences);

	// Returns the unsignaled fences that point waits for or std::nullopt if no fence has been
	// submitted for point yet. Point 0 refers to all points.
	std::optional<std::vector<std::shared_ptr<Fence>>> findFences(uint64_t point);

	// Returns the last signaled point or, with lastSubmitted, the last point.
	uint64_t query(bool lastSubmitted);

	// Waits until a fence is submitted for point. Returns false if ct was cancelled.
	async::result<bool> waitSubmitted(uint64_t point, async::cancellation_token ct = {});

private:
	struct Entry {
		uint64_t point;
		std::vector<std::shared_ptr<Fence>> fences;

		bool isSignaled() const;
	};

	// Drops signaled entries that are followed by other entries.
	void _prune();

	std::deque<Entry> _entries;
	// The point of the last entry that _prune() dropped.
	uint64_t _prunedPoint = 0;
	async::recurring_event _submitted;
};

struct SyncobjWait {
	std::shared_ptr<Syncobj> syncobj;
	uint64_t point;
};

// Implements DRM_IOCTL_SYNCOBJ_{,TIMELINE_}WAIT: waits for all (or any) of the waits until the
// absolute deadline (in ns, like helix::getClock()). With waitAvailable, only waits until fences
// are submitted. Returns the index of the first completed wait or std::nullopt on timeout.
// Waits for points without fences block until fences are submitted (like WAIT_FOR_SUBMIT).
async::result<std::optional<uint32_t>> waitSyncobjs(std::vector<SyncobjWait> waits, bool waitAll,
		bool waitAvailable, uint64_t deadline);

} // namespace drm_core
