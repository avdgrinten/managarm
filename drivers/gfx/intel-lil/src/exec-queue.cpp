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
constexpr uint32_t renderClass = 0;
constexpr uint32_t firstInstance = 1u << 0;
constexpr uint32_t normalPriority = 2;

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

} // namespace

ExecQueue::ExecQueue(GucChannel &channel, uint16_t id, RenderContext context)
: channel_{channel},
  id_{id},
  context_{std::move(context)},
  fenceContext_{drm_core::allocateFenceContext(1)} {}

// Linux: register_exec_queue() and init_policies()
async::result<bool> ExecQueue::start() {
	const auto descriptor = context_.descriptor();
	const uint32_t registration[] = {
	    std::to_underlying(Action::registerContext),
	    registeredByDriver,
	    id_,
	    renderClass,
	    firstInstance,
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
	    normalPriority,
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
async::result<std::shared_ptr<drm_core::Fence>> ExecQueue::submit(uint32_t batch) {
	co_await submitMutex_.async_lock();
	frg::unique_lock lock{frg::adopt_lock, submitMutex_};

	while (pendingJobs_.size() >= RenderContext::maxPendingJobs) {
		auto oldest = pendingJobs_.front().fence;
		co_await oldest->wait();
	}
	if (failed_)
		co_return nullptr;

	auto fence = std::make_shared<drm_core::Fence>(fenceContext_);
	pendingJobs_.push_back({context_.emitJob(batch), fence});

	// The first job also gets the context scheduled.
	const uint32_t message[] = {std::to_underlying(Action::schedule), id_};
	bool sent = scheduled_ ? co_await channel_.send(message) : co_await setScheduling(true);
	if (!sent)
		fail();
	co_return fence;
}

async::result<bool> ExecQueue::stop() {
	co_await submitMutex_.async_lock();
	frg::unique_lock lock{frg::adopt_lock, submitMutex_};

	while (!pendingJobs_.empty()) {
		auto last = pendingJobs_.back().fence;
		co_await last->wait();
	}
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
	while (!pendingJobs_.empty())
		signalFirst();
}

void ExecQueue::signalFirst() {
	// Whoever waits for the fence may submit the next job right away.
	auto fence = std::move(pendingJobs_.front().fence);
	pendingJobs_.pop_front();
	fence->signal();
}

void ExecQueue::logState() const {
	std::println(
	    "gfx/intel-lil: gt: queue {} has {} pending jobs and is {}",
	    id_,
	    pendingJobs_.size(),
	    scheduled_ ? "scheduled" : "not scheduled"
	);
	context_.logState();
}
