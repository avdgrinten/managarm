#include <print>
#include <utility>

#include <frg/mutex.hpp>

#include "exec-queue.hpp"

// Linux v7.3: drivers/gpu/drm/xe/xe_guc_submit.c

namespace {

// Linux: abi/guc_actions_abi.h, enum xe_guc_action
enum class Action : uint32_t {
	schedule = 0x1000,
	setScheduling = 0x1001,
	setSchedulingDone = 0x1002,
	updatePolicies = 0x100B,
	registerContext = 0x4502,
	deregisterContext = 0x4503,
	deregisterContextDone = 0x4600,
};

// Linux: abi/guc_scheduler_abi.h
constexpr uint32_t registeredByDriver = 1u << 0;
constexpr uint32_t classOf(LilEngine engine) { return engine == LIL_ENGINE_RENDER ? 0 : 3; }
// The engine of the class, as lil numbers them for the GuC.
constexpr uint32_t instanceMask(LilEngine engine) {
	return engine == LIL_ENGINE_COPY8 ? 1u << 1 : 1u << 0;
}
// Linux: xe_guc_submit.c, xe_exec_queue_prio_to_guc[]
constexpr uint32_t gucPriority(QueuePriority priority) {
	switch (priority) {
		case QueuePriority::low:
			return 3;
		case QueuePriority::normal:
			return 2;
		case QueuePriority::driver:
			return 0;
	}
	std::unreachable();
}

// Linux: abi/guc_klvs_abi.h, GUC_CONTEXT_POLICIES_KLV_ID_*
enum class Policy : uint32_t {
	timeslice = 0x2001,
	preemptionTimeout = 0x2002,
	priority = 0x2003,
	frequency = 0x2005,
};

// The upper half of the dword before the value of a policy; the lower one is its size in dwords.
constexpr uint32_t policyKey(Policy policy) { return std::to_underlying(policy) << 16 | 1; }

// Linux: xe_hw_engine.c, hw_engine_init_early(), and Kconfig.profile
constexpr uint32_t timesliceUs = 1'000;
constexpr uint32_t preemptionTimeoutUs = 640'000;
// Linux: xe_guc_submit.c, set_min_preemption_timeout()
constexpr uint32_t minPreemptionTimeoutUs = 1;

} // namespace

ExecQueue::ExecQueue(
    GucChannel &channel, uint16_t id, EngineContext context, QueuePriority priority
)
: channel_{channel},
  id_{id},
  context_{std::move(context)},
  priority_{priority},
  fenceContext_{drm_core::allocateFenceContext(1)} {}

// Linux: register_exec_queue() and init_policies()
async::result<bool> ExecQueue::start() {
	const auto descriptor = context_.descriptor();
	const uint32_t registration[] = {
	    std::to_underlying(Action::registerContext),
	    registeredByDriver,
	    id_,
	    classOf(context_.engine()),
	    instanceMask(context_.engine()),
	    // The queue of work items, which only contexts of several engines have.
	    0,
	    0,
	    0,
	    0,
	    0,
	    static_cast<uint32_t>(descriptor),
	    static_cast<uint32_t>(descriptor >> 32),
	};
	const uint32_t policies[] = {
	    std::to_underlying(Action::updatePolicies),
	    id_,
	    policyKey(Policy::priority),
	    gucPriority(priority_),
	    policyKey(Policy::timeslice),
	    timesliceUs,
	    policyKey(Policy::preemptionTimeout),
	    preemptionTimeoutUs,
	    policyKey(Policy::frequency),
	    0,
	};
	co_return co_await channel_.send(registration) && co_await channel_.send(policies);
}

// Linux: submit_exec_queue()
async::result<void> ExecQueue::submit(Job job, std::shared_ptr<drm_core::Fence> fence) {
	co_await submitMutex_.async_lock();
	frg::unique_lock lock{frg::adopt_lock, submitMutex_};

	auto isFull = [&] { return pendingJobs_.size() >= EngineContext::maxPendingJobs && !banned_; };
	while (isFull())
		co_await changed_.async_wait_if(isFull);
	if (banned_ || failed_) {
		// The fences of earlier jobs come first, for which ban() needs the mutex.
		lock.unlock();
		co_await waitUntilIdle();
		fence->signal();
		co_return;
	}

	pendingJobs_.push_back({context_.emitJob(job), std::move(fence)});

	// The first job also gets the context scheduled.
	const uint32_t message[] = {std::to_underlying(Action::schedule), id_};
	bool sent = scheduled_ ? co_await channel_.send(message) : co_await setScheduling(true);
	if (!sent)
		fail();
}

// Linux: guc_exec_queue_timedout_job()
async::result<void> ExecQueue::ban() {
	if (std::exchange(banned_, true))
		co_return;
	changed_.raise();

	co_await submitMutex_.async_lock();
	frg::unique_lock lock{frg::adopt_lock, submitMutex_};

	if (failed_)
		co_return;
	if (scheduled_) {
		// The GuC resets the engine if the context does not let go of it.
		const uint32_t policy[] = {
		    std::to_underlying(Action::updatePolicies),
		    id_,
		    policyKey(Policy::preemptionTimeout),
		    minPreemptionTimeoutUs,
		};
		// If this fails, the GT has failed, and with it the queue.
		if (!co_await channel_.send(policy) || !co_await setScheduling(false))
			co_return;
	}
	signalAll();
}

async::result<void> ExecQueue::waitUntilIdle() {
	while (!pendingJobs_.empty())
		co_await changed_.async_wait_if([&] { return !pendingJobs_.empty(); });
}

async::result<bool> ExecQueue::stop() {
	// Without the mutex, which ban() needs.
	co_await waitUntilIdle();
	co_await submitMutex_.async_lock();
	frg::unique_lock lock{frg::adopt_lock, submitMutex_};

	if (failed_)
		co_return false;

	// Linux: disable_scheduling_deregister() and deregister_exec_queue()
	const uint32_t message[] = {std::to_underlying(Action::deregisterContext), id_};
	const uint32_t event[] = {std::to_underlying(Action::deregisterContextDone), id_};
	co_return (!scheduled_ || co_await setScheduling(false))
	    && co_await channel_.sendForEvent(message, event);
}

async::result<bool> ExecQueue::setScheduling(bool enable) {
	scheduled_ = enable;
	const uint32_t message[] = {std::to_underlying(Action::setScheduling), id_, enable};
	const uint32_t event[] = {std::to_underlying(Action::setSchedulingDone), id_, enable};
	co_return co_await channel_.sendForEvent(message, event);
}

void ExecQueue::signalCompleted() {
	while (!pendingJobs_.empty() && context_.isDone(pendingJobs_.front().number))
		signalFirst();
}

void ExecQueue::fail() {
	failed_ = true;
	signalAll();
}

void ExecQueue::signalFirst() {
	// Whoever waits for the fence may submit the next job right away.
	auto fence = std::move(pendingJobs_.front().fence);
	pendingJobs_.pop_front();
	fence->signal();
	changed_.raise();
}

void ExecQueue::signalAll() {
	while (!pendingJobs_.empty())
		signalFirst();
}

void ExecQueue::logState() const {
	std::println(
	    "gfx/intel-lil: gt: queue {} of the {} engine has {} pending jobs and is {}{}",
	    id_,
	    engineName(context_.engine()),
	    pendingJobs_.size(),
	    scheduled_ ? "scheduled" : "not scheduled",
	    banned_ ? ", but banned" : ""
	);
	context_.logState();
}
