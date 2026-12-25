#include <algorithm>
#include <print>
#include <span>
#include <utility>
#include <vector>

#include <frg/mutex.hpp>

#include "gfx.hpp"

// Memory that the engines access through a PAT index with compression has metadata (CCS) that says
// how it is compressed. The metadata belongs to the physical memory and only the engines can access
// it, so new buffers have that of whoever used their pages before, until the copy engine clears it.
//
// Linux v7.3: drivers/gpu/drm/xe/xe_migrate.c

namespace {

// Uncached, with compression. Linux: xe_pat.c, XE_CACHE_NONE_COMPRESSION
constexpr uint8_t patCompressed = 12;

// The address space of the copy engine: null pages, the batch and the buffer that is cleared.
constexpr uint64_t zerosAddress = uint64_t{1} << 30;
constexpr uint64_t zerosSize = uint64_t{1} << 30;
constexpr uint64_t batchAddress = uint64_t{2} << 30;
constexpr uint64_t clearAddress = uint64_t{1} << 40;

constexpr size_t batchSize = 0x4000;
// How much memory a batch can clear.
constexpr uint64_t maxClearSize = maxMetadataClearSize(batchSize - batchPrefetchSize);

} // namespace

async::result<bool> GfxDevice::setupMetadataClears() {
	auto &clears = metadataClears_;
	clears.batch = co_await createEngineBuffer(batchSize, true, nullptr);
	clears.addressSpace = co_await makeAddressSpace(false);

	std::vector<BindOperation> operations;
	operations.push_back(BindNull{.address = zerosAddress, .size = zerosSize});
	operations.push_back(
	    BindMemory{
	        .address = batchAddress,
	        .size = batchSize,
	        .bo = clears.batch,
	        .offset = 0,
	        .attributes = {.patIndex = patCoherent}
	    }
	);
	co_await clears.addressSpace->bind(std::move(operations));

	// Clients cannot use this engine. The priority is needed nevertheless: if several of their queues
	// wait for the other copy engine, the GuC does not get to a queue of the same priority here.
	clears.queue = co_await createQueue(
	    {.engine = LIL_ENGINE_COPY8,
	     .addressSpace = clears.addressSpace->forContext(),
	     .priority = QueuePriority::driver}
	);
	co_return clears.queue != nullptr;
}

// Linux: xe_migrate_clear()
async::result<bool> GfxDevice::clearMetadata(std::shared_ptr<BufferObject> bo) {
	auto &clears = metadataClears_;
	auto &queue = clears.queue->queue;
	const uint64_t size = bo->getSize();

	co_await clears.mutex.async_lock();
	frg::unique_lock lock{frg::adopt_lock, clears.mutex};

	std::vector<BindOperation> operations;
	operations.push_back(
	    BindMemory{
	        .address = clearAddress,
	        .size = size,
	        .bo = std::move(bo),
	        .offset = 0,
	        .attributes = {.patIndex = patCompressed}
	    }
	);
	co_await clears.addressSpace->bind(std::move(operations));

	bool cleared = true;
	for (uint64_t offset = 0; cleared && offset < size; offset += maxClearSize) {
		auto batch = makeMetadataClearBatch(
		    clearAddress + offset, std::min(size - offset, maxClearSize), zerosAddress
		);
		std::ranges::copy(std::as_bytes(std::span{batch}), clears.batch->bytes().begin());

		auto fence = std::make_shared<drm_core::Fence>(queue.fenceContext());
		co_await queue.submit({.batch = batchAddress}, fence);
		jobSubmitted_.raise();
		co_await fence->wait();
		cleared = !queue.banned() && !queue.failed();
	}
	if (!cleared) {
		// This is not the fault of a client.
		std::println("gfx/intel-lil: gt: the copy engine does not clear metadata");
		failGt();
	}

	// If the GT has failed, this keeps the buffer, as the engine may still access it.
	operations.clear();
	operations.push_back(Unbind{.address = clearAddress, .size = size});
	co_await clears.addressSpace->bind(std::move(operations));
	co_return cleared && gtUsable_;
}
