#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <print>
#include <utility>

#include <async/cancellation.hpp>
#include <helix/timer.hpp>
#include <lil/intel.h>

#include "gfx.hpp"

namespace {

constexpr size_t pageSize = 0x1000;

// Linux: xe_gt.c, emit_wa_job() and emit_nop_job()
constexpr uint64_t batchTimeout = 1'000'000'000;

// Linux: abi/guc_actions_abi.h, enum xe_guc_action
enum class Action : uint32_t {
	contextReset = 0x1008,
	engineFailure = 0x1009,
	enableFeatures = 0x550E,
	memoryError = 0x6000,
	stateCaptured = 0x8002,
};

// Stands for the context in events that the GuC cannot attribute to one. Linux:
// abi/guc_scheduler_abi.h, GUC_ID_UNKNOWN
constexpr uint32_t unknownContext = 0xFFFF'FFFF;

// Lets the GuC switch away from contexts that wait for a semaphore only if there is another one to
// switch to. The lower half is the size of its value. Linux: abi/guc_klvs_abi.h,
// GUC_KLV_OPT_IN_FEATURE_DYNAMIC_INHIBIT_CONTEXT_SWITCH_KEY
constexpr uint32_t dynamicSwitchInhibit = 0x4003u << 16 | 0;

} // namespace

async::result<std::shared_ptr<GfxDevice::QueueAllocation>>
GfxDevice::createQueue(std::optional<ContextAddressSpace> addressSpace) {
	const auto &engine = engines_[LIL_ENGINE_RENDER];
	auto buffer =
	    co_await allocateGttBuffer(RenderContext::memorySize(engine.contextSize), 0, patCoherent);
	if (!gtUsable_) {
		co_await freeGttBuffer(std::move(buffer));
		co_return nullptr;
	}

	auto view = buffer.pages.view();
	RenderContext context{
	    {static_cast<std::byte *>(view.data()), view.size()},
	    buffer.address,
	    engine.contextSize,
	    engine.defaultContext,
	    addressSpace
	};
	auto id = queueIds_.allocate();
	auto allocation =
	    std::make_shared<QueueAllocation>(std::move(buffer), *gucChannel_, id, std::move(context));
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
		std::println(
		    "gfx/intel-lil: gt: {}",
		    fence->isSignaled() ? "the interrupt of the render engine was lost"
		                        : "the render engine does not finish a batch"
		);
		failGt();
	}
	co_return !queue.failed();
}

// Linux: xe_gt.c, xe_gt_record_default_lrcs(), and xe_guc_ads.c, guc_golden_lrc_populate()
async::result<bool> GfxDevice::recordDefaultContext() {
	std::array<LilContextRegister, LIL_MAX_CONTEXT_REGISTERS> registers;
	auto numRegisters = _gpu->context_registers(_gpu, registers.data());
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

	bool recorded = co_await saveContext(batches.address, batches.address + emptyOffset);
	co_await freeGttBuffer(std::move(batches));
	const auto &engine = engines_[LIL_ENGINE_RENDER];
	if (!recorded || !checkDefaultImage(engine.defaultContext, usedRegisters))
		co_return false;

	auto ads = static_cast<std::byte *>(gucAds_.pages.view().data());
	std::ranges::copy(engine.defaultContext, ads + engine.defaultContextOffset);
	co_return true;
}

async::result<bool> GfxDevice::saveContext(uint32_t setupBatch, uint32_t emptyBatch) {
	auto first = co_await createQueue(std::nullopt);
	if (!first || !co_await executeBatch(first->queue, setupBatch))
		co_return false;
	// The engine saves the first context when it switches to the second one.
	auto second = co_await createQueue(std::nullopt);
	if (!second || !co_await executeBatch(second->queue, emptyBatch))
		co_return false;

	auto image = first->queue.context().image();
	engines_[LIL_ENGINE_RENDER].defaultContext.assign(image.begin(), image.end());
	co_await destroyQueue(std::move(first));
	co_await destroyQueue(std::move(second));
	co_return gtUsable_;
}

// Linux: xe_guc.c, xe_guc_opt_in_features_enable()
async::result<void> GfxDevice::enableGucFeatures() {
	auto features = co_await allocateGttBuffer(pageSize, 0, patCoherent);
	memcpy(features.pages.view().data(), &dynamicSwitchInhibit, sizeof(uint32_t));
	const uint32_t message[] = {
	    std::to_underlying(Action::enableFeatures), static_cast<uint32_t>(features.address), 0, 1
	};
	// The channel logs if the GuC rejects this, which is not essential.
	co_await gucChannel_->request(message);
	co_await freeGttBuffer(std::move(features));
}

// Linux: xe_guc_ct.c, process_g2h_msg(), and the handlers in xe_guc_submit.c
bool GfxDevice::handleGucEvent(uint32_t action, std::span<const uint32_t> data) {
	switch (static_cast<Action>(action)) {
		case Action::stateCaptured:
			// The GuC has no registers to capture.
			return true;
		case Action::contextReset:
			if (data.empty())
				return false;
			std::println(
			    "gfx/intel-lil: gt: the GuC has reset the render engine because of queue {}",
			    data[0]
			);
			break;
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
			std::println(
			    "gfx/intel-lil: gt: queue {} has accessed an address that is not mapped", data[0]
			);
			break;
		case Action::engineFailure:
			if (data.size() != 3)
				return false;
			std::println(
			    "gfx/intel-lil: gt: the GuC cannot reset engine {} of class {}: {:#x}",
			    data[1],
			    data[0],
			    data[2]
			);
			break;
		default:
			return false;
	}
	failGt();
	return true;
}
