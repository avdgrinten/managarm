#pragma once

#include <deque>
#include <memory>
#include <stdint.h>

#include <async/mutex.hpp>
#include <async/recurring-event.hpp>
#include <async/result.hpp>
#include <core/drm/fence.hpp>

#include "engine-context.hpp"
#include "guc-channel.hpp"

// The highest one is only for the driver itself.
enum class QueuePriority { low, normal, driver };

// Executes jobs one after the other on an engine, in a context that the GuC schedules.
class ExecQueue {
public:
	// The ID is the one by which the GuC knows the context.
	ExecQueue(GucChannel &channel, uint16_t id, EngineContext context, QueuePriority priority);

	uint16_t id() const { return id_; }
	const EngineContext &context() const { return context_; }

	// Makes the context known to the GuC; false if that fails.
	async::result<bool> start();

	// The fence context of the jobs, which are done in order.
	uint64_t fenceContext() const { return fenceContext_; }

	// Appends a job. The fence is signaled once the job is done, or if the queue is banned or
	// fails.
	async::result<void> submit(Job job, std::shared_ptr<drm_core::Fence> fence);

	// Takes the context away from the engine, whatever that executes, and signals the fences of all
	// jobs. The queue does not execute any jobs afterwards, but it still has to be stopped.
	async::result<void> ban();
	bool banned() const { return banned_; }

	// Waits for all jobs and makes the GuC forget the context. Once this returns true, neither the
	// GuC nor the engine access the memory of the context.
	async::result<bool> stop();

	// Signals the fences of the jobs that are done.
	void signalCompleted();

	bool hasPendingJobs() const { return !pendingJobs_.empty(); }
	// The number of the first job that is not done.
	uint32_t firstPendingJob() const { return pendingJobs_.front().number; }

	// Signals all fences, as the GT has failed. The engine may still access the context.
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

	async::result<void> waitUntilIdle();

	void signalFirst();
	void signalAll();

	GucChannel &channel_;
	const uint16_t id_;
	EngineContext context_;
	const QueuePriority priority_;
	const uint64_t fenceContext_;

	// Held while a job is submitted, to keep them in order.
	async::mutex submitMutex_;
	std::deque<PendingJob> pendingJobs_;
	// Raised when there are fewer pending jobs and when the queue is banned.
	async::recurring_event changed_;
	bool scheduled_ = false;
	bool banned_ = false;
	bool failed_ = false;
};
