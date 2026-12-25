#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <format>
#include <print>
#include <string>
#include <utility>
#include <vector>

#include <async/cancellation.hpp>
#include <frg/mutex.hpp>
#include <helix/timer.hpp>
#include <lil/intel.h>

#include "gfx.hpp"

namespace {

constexpr size_t pageSize = 0x1000;

// Linux: xe_gt.c, emit_wa_job() and emit_nop_job()
constexpr uint64_t batchTimeout = 1'000'000'000;

// For how long the engine may execute a job of a client. Linux: xe_hw_engine.c,
// hw_engine_init_early()
constexpr uint64_t jobTimeoutSeconds = 5;
constexpr uint64_t watchInterval = 1'000'000'000;
// How often in a row nothing may happen.
constexpr unsigned int maxStalls = 5;

// Linux: abi/guc_actions_abi.h, enum xe_guc_action
enum class Action : uint32_t {
	contextReset = 0x1008,
	engineFailure = 0x1009,
	enableFeatures = 0x550E,
	memoryError = 0x6000,
	pageFault = 0x6002,
	pageFaultResponse = 0x6003,
	stateCaptured = 0x8002,
};

// Stands for the context in events that the GuC cannot attribute to one. Linux:
// abi/guc_scheduler_abi.h, GUC_ID_UNKNOWN
constexpr uint32_t unknownContext = 0xFFFF'FFFF;

// The GuC does not know what kind of memory error it was. Linux: abi/guc_actions_abi.h,
// XE_GUC_CAT_ERR_TYPE_INVALID
constexpr uint32_t unknownMemoryError = 0xDEAD'BEEF;

// How often page faults of an address space are logged.
constexpr uint64_t faultLogInterval = 1'000'000'000;

// The features have no values. Linux: abi/guc_klvs_abi.h, GUC_KLV_OPT_IN_FEATURE_*_KEY
constexpr uint32_t featureKey(uint32_t feature) { return feature << 16 | 0; }

// Lets the GuC tell the type of memory errors.
constexpr uint32_t memoryErrorTypes = featureKey(0x4001);

// Lets the GuC switch away from contexts that wait for a semaphore only if there is another one to
// switch to.
constexpr uint32_t dynamicSwitchInhibit = featureKey(0x4003);

} // namespace

async::result<std::shared_ptr<GfxDevice::QueueAllocation>>
GfxDevice::createQueue(QueueOptions options) {
	const auto &engine = engines_[options.engine];
	auto buffer =
	    co_await allocateGttBuffer(EngineContext::memorySize(engine.contextSize), 0, patCoherent);
	if (!gtUsable_) {
		co_await freeGttBuffer(std::move(buffer));
		co_return nullptr;
	}

	auto view = buffer.pages.view();
	EngineContext context{
	    options.engine,
	    {static_cast<std::byte *>(view.data()), view.size()},
	    buffer.address,
	    engine.contextSize,
	    engine.defaultContext,
	    options.addressSpace,
	    options.disableStateCachePerfFix
	};
	auto id = queueIds_.allocate();
	auto allocation = std::make_shared<QueueAllocation>(
	    std::move(buffer), *gucChannel_, id, std::move(context), options.priority
	);
	queues_.emplace(id, allocation);
	if (!co_await allocation->queue.start())
		co_return nullptr;
	co_return allocation;
}

async::result<void> GfxDevice::destroyQueue(std::shared_ptr<QueueAllocation> allocation) {
	// If the GT has failed, the queue stays, as the engine may still access its memory.
	if (!co_await allocation->queue.stop())
		co_return;
	auto id = allocation->queue.id();
	queues_.erase(id);
	queueIds_.free(id);
	co_await freeGttBuffer(std::move(allocation->buffer));
}

async::detached GfxDevice::banQueue(std::shared_ptr<QueueAllocation> allocation) {
	co_await allocation->queue.ban();
}

async::result<std::optional<uint64_t>> GfxDevice::runtimeOf(const ExecQueue &queue) {
	const auto &context = queue.context();
	if (auto runtime = context.savedRuntime())
		co_return runtime;

	co_await lilMutex_.async_lock();
	frg::unique_lock lilLock{frg::adopt_lock, lilMutex_};
	// The memory of the context only exists for sure as long as there are pending jobs, and both
	// the mutex and lil let others run.
	if (!queue.hasPendingJobs())
		co_return std::nullopt;
	LilEngineClocks clocks;
	if (!_gpu->engine_clocks(_gpu, context.engine(), &clocks)) {
		if (++numClockFailures_ >= maxStalls)
			failGt();
		co_return std::nullopt;
	}
	numClockFailures_ = 0;
	if (!queue.hasPendingJobs())
		co_return std::nullopt;
	// The engine may have switched to another context before its clock was read.
	if (auto runtime = context.savedRuntime())
		co_return runtime;
	co_return clocks.context_runtime;
}

async::detached GfxDevice::watchQueues() {
	auto isIdle = [&] {
		return std::ranges::none_of(queues_, [](const auto &entry) {
			return entry.second->queue.hasPendingJobs();
		});
	};
	while (gtUsable_) {
		while (isIdle())
			co_await jobSubmitted_.async_wait_if(isIdle);
		co_await helix::sleepFor(watchInterval);
		co_await checkQueues();
	}
}

// Linux: xe_guc_submit.c, check_timeout(). A context that does not run may have to wait for
// others, so it only counts as stuck if nothing else runs on its engine either.
async::result<void> GfxDevice::checkQueues() {
	const int64_t timeout = jobTimeoutSeconds * gtInfo_.timestamp_frequency;

	std::array<bool, LIL_NUM_ENGINES> progress{};
	std::vector<std::shared_ptr<QueueAllocation>> stalled;
	auto progressOf = [&](const QueueAllocation &allocation) -> bool & {
		return progress[allocation.queue.context().engine()];
	};
	auto ban = [&](const std::shared_ptr<QueueAllocation> &allocation, const char *reason) {
		std::println(
		    "gfx/intel-lil: gt: queue {} is banned, as {}", allocation->queue.id(), reason
		);
		allocation->queue.logState();
		banQueue(allocation);
		progressOf(*allocation) = true;
	};

	auto queues = queues_;
	for (auto &[id, allocation] : queues) {
		auto &queue = allocation->queue;
		if (!queue.hasPendingJobs())
			continue;
		if (queue.banned()) {
			progressOf(*allocation) = true;
			continue;
		}
		auto runtime = co_await runtimeOf(queue);
		if (!runtime)
			continue;
		// Neither a lost interrupt nor what happened meanwhile is a reason to ban the queue.
		queue.signalCompleted();
		if (!queue.hasPendingJobs() || queue.banned()) {
			progressOf(*allocation) = true;
			continue;
		}

		auto job = queue.firstPendingJob();
		if (job != allocation->watchedJob)
			allocation->firstRuntime = *runtime;
		if (job != allocation->watchedJob || *runtime != allocation->watchedRuntime) {
			allocation->watchedJob = job;
			allocation->watchedRuntime = *runtime;
			allocation->numStalls = 0;
			progressOf(*allocation) = true;
		} else {
			allocation->numStalls++;
			stalled.push_back(allocation);
		}

		// A context may also hang before its job starts. The result is negative if the job has
		// started after the runtime was read.
		auto start = queue.context().hasStarted(job)
		                 ? queue.context().runtimeAtStart()
		                 : static_cast<uint32_t>(allocation->firstRuntime);
		if (static_cast<int32_t>(static_cast<uint32_t>(*runtime) - start) >= timeout)
			ban(allocation, "its job runs for too long");
	}

	// The queues may have changed while the others were checked.
	std::erase_if(stalled, [](const auto &allocation) {
		const auto &queue = allocation->queue;
		return !queue.hasPendingJobs() || queue.banned()
		       || queue.firstPendingJob() != allocation->watchedJob;
	});
	// Those that wait for their turn are the least likely ones to be the reason.
	std::ranges::stable_partition(stalled, [](const auto &allocation) {
		return allocation->queue.context().hasStarted(allocation->watchedJob);
	});
	for (auto &allocation : stalled) {
		if (progressOf(*allocation))
			allocation->numStalls = 0;
		else if (allocation->numStalls >= maxStalls)
			ban(allocation, "neither its job nor any other one makes progress");
	}
}

async::result<bool> GfxDevice::executeBatch(ExecQueue &queue, uint32_t batch) {
	auto fence = std::make_shared<drm_core::Fence>(queue.fenceContext());
	co_await queue.submit({.batch = batch}, fence);

	{
		async::cancellation_event cancelWait;
		helix::TimeoutCancellation timer{batchTimeout, cancelWait};
		co_await fence->wait(cancelWait);
		co_await timer.retire();
	}
	if (!fence->isSignaled()) {
		queue.signalCompleted();
		auto name = engineName(queue.context().engine());
		if (fence->isSignaled())
			std::println("gfx/intel-lil: gt: the interrupt of the {} engine was lost", name);
		else
			std::println("gfx/intel-lil: gt: the {} engine does not finish a batch", name);
		failGt();
	}
	co_return !queue.banned() && !queue.failed();
}

// Linux: xe_gt.c, xe_gt_record_default_lrcs(), and xe_guc_ads.c, guc_golden_lrc_populate()
async::result<bool> GfxDevice::recordDefaultContext(LilEngine engine) {
	std::array<LilContextRegister, LIL_MAX_CONTEXT_REGISTERS> registers;
	// Contexts of the copy engine have none that the driver has to set.
	auto numRegisters =
	    engine == LIL_ENGINE_RENDER ? _gpu->context_registers(_gpu, registers.data()) : 0;
	auto usedRegisters = std::span{registers}.first(numRegisters);
	auto setup = makeSetupBatch(usedRegisters);
	auto empty = makeSetupBatch({});

	// One batch after the other, each with the space that the engine reads ahead.
	constexpr size_t emptyOffset = pageSize / 2;
	static_assert(emptyOffset + sizeof(uint32_t) + batchPrefetchSize <= pageSize);
	assert(std::span{setup}.size_bytes() + batchPrefetchSize <= emptyOffset);
	auto batches = co_await allocateGttBuffer(pageSize, 0, patCoherent);
	auto data = static_cast<std::byte *>(batches.pages.view().data());
	std::ranges::copy(std::as_bytes(std::span{setup}), data);
	std::ranges::copy(std::as_bytes(std::span{empty}), data + emptyOffset);

	bool recorded = co_await saveContext(engine, batches.address, batches.address + emptyOffset);
	co_await freeGttBuffer(std::move(batches));
	const auto &state = engines_[engine];
	if (!recorded || !checkDefaultImage(engine, state.defaultContext, usedRegisters))
		co_return false;

	auto ads = static_cast<std::byte *>(gucAds_.pages.view().data());
	std::ranges::copy(state.defaultContext, ads + state.defaultContextOffset);
	// All engines of a class start with the same one.
	if (engine == LIL_ENGINE_COPY0)
		engines_[LIL_ENGINE_COPY8].defaultContext = state.defaultContext;
	co_return true;
}

async::result<bool>
GfxDevice::saveContext(LilEngine engine, uint32_t setupBatch, uint32_t emptyBatch) {
	auto first = co_await createQueue({.engine = engine});
	if (!first || !co_await executeBatch(first->queue, setupBatch))
		co_return false;
	// The engine saves the first context when it switches to the second one.
	auto second = co_await createQueue({.engine = engine});
	if (!second || !co_await executeBatch(second->queue, emptyBatch))
		co_return false;

	// An error that the GuC has reported afterwards makes the image useless.
	if (first->queue.banned())
		co_return false;

	auto image = first->queue.context().image();
	engines_[engine].defaultContext.assign(image.begin(), image.end());
	co_await destroyQueue(std::move(first));
	co_await destroyQueue(std::move(second));
	co_return gtUsable_;
}

// Linux: xe_guc.c, xe_guc_opt_in_features_enable()
async::result<void> GfxDevice::enableGucFeatures() {
	auto features = co_await allocateGttBuffer(pageSize, 0, patCoherent);
	const uint32_t keys[] = {memoryErrorTypes, dynamicSwitchInhibit};
	memcpy(features.pages.view().data(), keys, sizeof(keys));
	const uint32_t message[] = {
	    std::to_underlying(Action::enableFeatures),
	    static_cast<uint32_t>(features.address),
	    0,
	    std::size(keys),
	};
	// The channel logs if the GuC rejects this, which is not essential.
	co_await gucChannel_->request(message);
	co_await freeGttBuffer(std::move(features));
}

// The engine waits for the response. As the fault is not resolved, it reports a memory error then,
// which bans the queue.
async::detached GfxDevice::handlePageFault(PageFault fault) {
	const auto now = helix::getClock();
	// Many threads may fault at once. Prefetches may touch any address.
	if (!fault.isPrefetch()
	    && (fault.addressSpace() != loggedFaultSpace_
	        || now - loggedFaultTime_ >= faultLogInterval)) {
		loggedFaultSpace_ = fault.addressSpace();
		loggedFaultTime_ = now;
		std::println(
		    "gfx/intel-lil: gt: page fault: {} {:#x} in address space {}",
		    fault.isAtomic()  ? "atomic access to"
		    : fault.isWrite() ? "write to"
		                      : "read of",
		    fault.address(),
		    fault.addressSpace()
		);
	}

	const auto response = fault.rejection();
	const uint32_t message[] = {
	    std::to_underlying(Action::pageFaultResponse), response[0], response[1]
	};
	co_await gucChannel_->send(message);
}

// Linux: xe_guc_ct.c, process_g2h_msg(), and the handlers in xe_guc_submit.c
bool GfxDevice::handleGucEvent(uint32_t action, std::span<const uint32_t> data) {
	// Bans the queue because of which the GuC has sent the event.
	auto banAffected = [&](const std::string &reason) {
		auto it = queues_.find(data[0]);
		if (it == queues_.end())
			return false;
		// ban() itself also makes the GuC reset the engine.
		auto allocation = it->second;
		if (!allocation->queue.banned()) {
			std::println("gfx/intel-lil: gt: queue {} is banned, as {}", data[0], reason);
			allocation->queue.logState();
			banQueue(std::move(allocation));
		}
		return true;
	};

	switch (static_cast<Action>(action)) {
		case Action::stateCaptured:
			// The GuC has no registers to capture.
			return true;
		case Action::contextReset:
			if (data.empty())
				return false;
			return banAffected("the GuC has reset its engine because of it");
		case Action::memoryError:
			if (data.empty())
				return false;
			if (data[0] == unknownContext) {
				// Linux does not reset anything either.
				std::println(
				    "gfx/intel-lil: gt: something has accessed an address that is not mapped"
				);
				return true;
			}
			if (data.size() < 2 || data[1] == unknownMemoryError)
				return banAffected("it has accessed an address that is not mapped");
			return banAffected(
			    std::format(
			        "it has accessed an address that is not mapped (error type {:#x})", data[1]
			    )
			);
		case Action::pageFault:
			if (data.size() != PageFault::numDwords)
				return false;
			handlePageFault(PageFault{data.first<PageFault::numDwords>()});
			return true;
		case Action::engineFailure:
			if (data.size() != 3)
				return false;
			std::println(
			    "gfx/intel-lil: gt: the GuC cannot reset engine {} of class {}: {:#x}",
			    data[1],
			    data[0],
			    data[2]
			);
			failGt();
			return true;
		default:
			return false;
	}
}
