#pragma once

#include <deque>
#include <memory>
#include <stdint.h>

#include <async/mutex.hpp>
#include <async/result.hpp>
#include <core/drm/fence.hpp>

#include "guc-channel.hpp"
#include "render-context.hpp"

// Executes jobs one after the other on the render engine, in a context that the GuC schedules.
class ExecQueue {
public:
	// The ID is the one by which the GuC knows the context.
	ExecQueue(GucChannel &channel, uint16_t id, RenderContext context);

	uint16_t id() const { return id_; }
	const RenderContext &context() const { return context_; }

	// Makes the context known to the GuC; false if that fails.
	async::result<bool> start();

	// The fence context of the jobs, which are done in order.
	uint64_t fenceContext() const { return fenceContext_; }

	// Appends a job that executes the batch at that address in the GTT. The fence is signaled once
	// the job is done, or if the queue fails.
	async::result<void> submit(uint32_t batch, std::shared_ptr<drm_core::Fence> fence);

	// Waits for all jobs and makes the GuC forget the context. Once this returns true, neither the
	// GuC nor the engine access the memory of the context.
	async::result<bool> stop();

	// Signals the fences of the jobs that are done.
	void signalCompleted();

	// Signals all fences, as the jobs do not get done anymore.
	void fail();
	bool failed() const { return failed_; }

	void logState() const;

private:
	struct PendingJob {
		uint32_t number;
		std::shared_ptr<drm_core::Fence> fence;
	};

	// Lets the GuC schedule the context or not.
	async::result<bool> setScheduling(bool enable);

	void signalFirst();

	GucChannel &channel_;
	const uint16_t id_;
	RenderContext context_;
	const uint64_t fenceContext_;

	// Held while a job is submitted, to keep them in order.
	async::mutex submitMutex_;
	std::deque<PendingJob> pendingJobs_;
	bool scheduled_ = false;
	bool failed_ = false;
};
