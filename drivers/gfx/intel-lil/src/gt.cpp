#include <bit>
#include <print>
#include <string>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#include <core/memory-info.hpp>
#include <core/process-data.hpp>
#include <frg/bitops.hpp>
#include <lil/intel.h>

#include "gfx.hpp"

namespace {

constexpr uint32_t pciDeviceOffset = 0x02;
constexpr uint32_t pciRevisionOffset = 0x08;

constexpr size_t pageTableSize = 0x1000;
// How many page tables to allocate at once, at least.
constexpr size_t minNewPageTables = 16;

// Empty if the file cannot be read.
std::vector<std::byte> readFile(const std::string &path) {
	constexpr size_t blockSize = 0x10000;

	int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return {};

	std::vector<std::byte> contents;
	size_t size = 0;
	ssize_t progress;
	do {
		contents.resize(size + blockSize);
		progress = read(fd, contents.data() + size, blockSize);
		if (progress > 0)
			size += progress;
	} while (progress > 0);
	close(fd);

	contents.resize(progress < 0 ? 0 : size);
	return contents;
}

} // namespace

LilMemory GfxDevice::GtMemory::forLil() const {
	return {.cpu = pages.view().data(), .runs = runs.data(), .num_runs = runs.size()};
}

async::result<GfxDevice::GtMemory> GfxDevice::allocateGtMemory(size_t size, uint32_t flags) {
	size = frg::align_up(size, kHelPageSize);
	if (flags & kHelAllocContinuous)
		size = std::bit_ceil(size);

	HelHandle memoryHandle;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), size, flags, nullptr, &memoryHandle));
	GtMemory memory{.memory = helix::UniqueDescriptor{memoryHandle}, .pages = {}, .runs = {}};
	memory.pages = _dmaRealm.importMemory(helix::BorrowedDescriptor{memory.memory}, 0, size);
	co_await dmaSpace_.ensure_mapped(memory.pages.view());
	memory.runs = dmaRunsOf(memory.pages.view());
	co_return memory;
}

std::vector<LilDmaRun> GfxDevice::dmaRunsOf(arch::dma_buffer_view view) {
	std::vector<LilDmaRun> runs;
	dmaSpace_.for_iova_ranges_of(view, [&](uintptr_t address, size_t length) {
		runs.push_back({.address = address, .size = length});
	});
	return runs;
}

async::result<void> GfxDevice::addPageTables(size_t count) {
	auto memory = co_await allocateGtMemory(
	    std::max(count, minNewPageTables) * pageTableSize, kHelAllocWriteCombine
	);
	auto lilMemory = memory.forLil();
	auto err = _gpu->gt_functions->add_tables(gt_, &lilMemory);
	assert(err == LIL_SUCCESS);
	pageTables_.push_back(std::move(memory));
}

async::result<void> GfxDevice::startGt() {
	// lil has logged why, unless this is a GPU whose GT it does not support.
	auto functions = _gpu->gt_functions;
	if (!functions)
		co_return;

	auto info = co_await _hwDevice.getPciInfo();
	if (!info.numMsis) {
		std::println("gfx/intel-lil: gt: the GPU has no MSIs");
		co_return;
	}

	functions->info(_gpu, &gtInfo_);
	auto path = std::string{"/usr/lib/firmware/"} + _gpu->guc_firmware;
	auto firmware = readFile(path);
	if (firmware.empty()) {
		std::println("gfx/intel-lil: gt: cannot read the GuC's firmware {}", path);
		co_return;
	}

	LilGtMemorySizes sizes;
	auto err = functions->memory_sizes(_gpu, firmware.data(), firmware.size(), &sizes);
	if (err != LIL_SUCCESS) {
		std::println("gfx/intel-lil: gt: cannot use {}: {}", path, lilErrorName(err));
		co_return;
	}
	contextSizes_ = std::to_array(sizes.context);

	gtMemory_ = co_await allocateGtMemory(sizes.coherent, 0);
	gtFaultQueues_ =
	    co_await allocateGtMemory(sizes.fault_queues, kHelAllocContinuous | kHelAllocUncached);
	LilGtOptions options{
	    .coherent = gtMemory_.forLil(),
	    .fault_queues = gtFaultQueues_.forLil(),
	    .firmware = firmware.data(),
	    .firmware_size = firmware.size(),
	    .scratch_page = gttScratchPhys_,
	    .failed = {
	        .fn = [](void *self, LilError) { static_cast<GfxDevice *>(self)->gtUsable_ = false; },
	        .data = this,
	    },
	};
	err = functions->create(_gpu, &gtWq_, &options, &gt_);
	if (err == LIL_SUCCESS)
		err = functions->load(gt_);
	if (err != LIL_SUCCESS) {
		std::println("gfx/intel-lil: gt: the GuC does not start: {}", lilErrorName(err));
		co_return;
	}

	auto irq = co_await _hwDevice.installMsi(0);
	co_await _hwDevice.enableMsi();
	handleInterrupts(std::move(irq));
	functions->rearm_interrupt(gt_);

	co_await addPageTables(sizes.page_tables);
	LilOperation start;
	functions->start(gt_, start.callback());
	err = co_await start.wait();
	if (err == LIL_SUCCESS)
		gtUsable_ = true;
	else
		std::println("gfx/intel-lil: gt: the GT does not start: {}", lilErrorName(err));

	pciDevice_ = co_await _hwDevice.loadPciSpace(pciDeviceOffset, 2);
	pciRevision_ = co_await _hwDevice.loadPciSpace(pciRevisionOffset, 1);
	maxClientMemory_ = (co_await core::getMemoryInformation()).totalMemory / 2;
	syncobjSupport = true;
}

async::detached GfxDevice::handleInterrupts(helix::UniqueDescriptor irq) {
	uint64_t sequence = 0;
	while (true) {
		auto await = co_await helix_ng::awaitEvent(irq, sequence);
		HEL_CHECK(await.error());
		sequence = await.sequence();

		_gpu->gt_functions->handle_interrupt(gt_);
		// The GPU cannot raise the next one before it is enabled again.
		HEL_CHECK(helAcknowledgeIrq(irq.getHandle(), kHelAckAcknowledge, sequence));
		_gpu->gt_functions->rearm_interrupt(gt_);
	}
}

// See lil's src/panther_lake/gt-clears.cpp for what this is about.
async::result<bool> GfxDevice::clearMetadata(std::shared_ptr<BufferObject> bo) {
	auto runs = bo->memoryRuns(0, bo->getSize());
	LilBindOp op{};
	op.kind = LIL_BIND_MEMORY;
	op.size = bo->getSize();
	const auto numTables = _gpu->gt_functions->tables_for(&op, 1);

	LilOperation clear;
	LilError err;
	while (
	    (err = _gpu->gt_functions->clear_metadata(gt_, runs.data(), runs.size(), clear.callback()))
	    == LIL_NO_RESOURCES)
		co_await addPageTables(numTables);
	if (err == LIL_SUCCESS) {
		err = co_await clear.wait();
		// The engine may still access the buffer.
		if (err != LIL_SUCCESS)
			leakedClientBuffers_.push_back(std::move(bo));
	}
	co_return checkGt(err) == LIL_SUCCESS;
}
