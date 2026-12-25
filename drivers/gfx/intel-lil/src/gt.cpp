#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <print>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#include <core/process-data.hpp>
#include <frg/bitops.hpp>
#include <frg/mutex.hpp>
#include <helix/timer.hpp>
#include <lil/intel.h>

#include "gfx.hpp"
#include "gt-regs.hpp"

namespace {

// Linux polls for the identity of an interrupt for 100 us as well: xe_irq.c, gt_engine_identity()
constexpr uint64_t identityTimeout = 100'000;

// Linux: xe_hw_engine_types.h, XE_ENGINE_CLASS_OTHER, and xe_irq_regs.h, OTHER_GUC_INSTANCE
constexpr uint8_t otherClass = 4;
constexpr uint8_t gucInstance = 0;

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

async::result<GfxDevice::GttBuffer>
GfxDevice::allocateGttBuffer(size_t size, uint32_t flags, uint8_t patIndex) {
	size = frg::align_up(size, kHelPageSize);
	if (flags & kHelAllocContinuous)
		size = std::bit_ceil(size);

	HelHandle memoryHandle;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), size, flags, nullptr, &memoryHandle));
	GttBuffer buffer{.memory = helix::UniqueDescriptor{memoryHandle}};
	buffer.pages = _dmaRealm.importMemory(helix::BorrowedDescriptor{buffer.memory}, 0, size);
	co_await dmaSpace_.ensure_mapped(buffer.pages.view());

	buffer.address = gtVaAllocator_.allocate(size);
	size_t page = 0;
	dmaSpace_.for_iova_ranges_of(buffer.pages.view(), [&](uintptr_t iova, size_t length) {
		for (size_t off = 0; off < length; off += 0x1000, page += 0x1000)
			_gpu->vmem_map(_gpu, iova + off, buffer.address + page, patIndex);
	});
	co_return buffer;
}

async::result<void> GfxDevice::startGt() {
	// lil has logged why, unless this is a GPU whose GT it does not support.
	if (!_gpu->guc_firmware)
		co_return;

	if ((_gpu->gtt_size / 8) << 12 < gtVaBase + (uint64_t{1} << gtVaOrder)) {
		std::println("gfx/intel-lil: gt: the GTT is too small");
		co_return;
	}

	auto path = std::string{"/usr/lib/firmware/"} + _gpu->guc_firmware;
	auto firmware = readFile(path);
	if (firmware.empty()) {
		std::println("gfx/intel-lil: gt: cannot read the GuC's firmware {}", path);
		co_return;
	}

	LilGucBuffers buffers{};
	auto err = _gpu->guc_buffer_sizes(firmware.data(), firmware.size(), &buffers);
	if (err != LIL_SUCCESS) {
		std::println("gfx/intel-lil: gt: cannot use {}: {}", path, lilErrorName(err));
		co_return;
	}

	auto allocate = [&](LilGucBuffer &buffer,
	                    uint32_t flags = 0,
	                    uint8_t patIndex = patCoherent) -> async::result<GttBuffer> {
		auto gttBuffer = co_await allocateGttBuffer(buffer.size, flags, patIndex);
		buffer.data = gttBuffer.pages.view().data();
		buffer.address = gttBuffer.address;
		co_return gttBuffer;
	};
	gucFirmware_ = co_await allocate(buffers.firmware);
	gucAds_ = co_await allocate(buffers.ads);
	gucLog_ = co_await allocate(buffers.log);
	hwconfig_ = co_await allocate(buffers.hwconfig);
	gucFaultQueues_ = co_await allocate(
	    buffers.fault_queues, kHelAllocContinuous | kHelAllocUncached, patUncached
	);
	gucRequests_ = co_await allocate(buffers.requests);
	gucResponses_ = co_await allocate(buffers.responses);
	buffers.fault_queues_dma = dmaSpace_.iova_of(gucFaultQueues_.pages.view());
	memcpy(buffers.firmware.data, firmware.data(), firmware.size());

	err = _gpu->guc_load(_gpu, &buffers, &hwconfigSize_);
	if (err != LIL_SUCCESS) {
		std::println("gfx/intel-lil: gt: the GuC does not start: {}", lilErrorName(err));
		dumpGucLog();
		co_return;
	}

	auto bytes = [](const LilGucBuffer &buffer) {
		return std::span{static_cast<std::byte *>(buffer.data), buffer.size};
	};
	regs_ = arch::mem_space{reinterpret_cast<void *>(_gpu->mmio_start)};
	gucChannel_.emplace(
	    bytes(buffers.requests),
	    bytes(buffers.responses),
	    LIL_GUC_RING_OFFSET,
	    GucChannel::Operations{
	        .notify = [this] { regs_.store(regs::gucNotify, 0); },
	        .onBroken = [this] { failGt(); },
	    }
	);
	// From here on, failGt() may clear this at any time.
	gtUsable_ = true;
	if (!co_await setupInterrupts()) {
		gtUsable_ = false;
		co_return;
	}
	if (gtUsable_)
		std::println("gfx/intel-lil: gt: the GuC is running");
}

// Linux: xe_irq.c, xe_irq_reset() and xe_irq_postinstall(), and xe_guc.c, guc_enable_irq()
async::result<bool> GfxDevice::setupInterrupts() {
	auto info = co_await _hwDevice.getPciInfo();
	if (!info.numMsis) {
		std::println("gfx/intel-lil: gt: the GPU has no MSIs");
		co_return false;
	}

	auto scalar = [](uint32_t offset) { return arch::scalar_register<uint32_t>{offset}; };
	constexpr uint32_t all = ~uint32_t{0};

	// Only the GuC may raise interrupts, whatever the firmware has enabled or left pending.
	regs_.store(regs::topInterrupts, arch::bit_value<uint32_t>{0});
	regs_.store(regs::topInterrupts, regs_.load(regs::topInterrupts));
	for (auto offset : regs::gtInterruptEnables)
		regs_.store(scalar(offset), 0);
	for (auto offset : regs::gtInterruptMasks)
		regs_.store(scalar(offset), all);
	regs_.store(regs::displayInterrupts, 0);
	for (auto offset : regs::otherInterrupts) {
		regs_.store(scalar(offset + regs::otherInterruptMask), all);
		regs_.store(scalar(offset + regs::otherInterruptEnable), 0);
		// A second interrupt may be waiting behind the first one.
		for (int i = 0; i < 2; i++) {
			regs_.store(scalar(offset + regs::otherInterruptStatus), all);
			(void)regs_.load(scalar(offset + regs::otherInterruptStatus));
		}
	}
	regs_.store(regs::tileInterrupts, arch::bit_value<uint32_t>{all});

	regs_.store(regs::gucInterruptEnable, regs::upperUnit(regs::gucEventMessage));
	regs_.store(
	    regs::gucInterruptMask, arch::bit_value<uint32_t>{~(uint32_t{regs::gucEventMessage} << 16)}
	);

	auto irq = co_await _hwDevice.installMsi(0);
	co_await _hwDevice.enableMsi();
	handleInterrupts(std::move(irq));
	regs_.store(regs::topInterrupts, regs::top_interrupts::enable(true));
	co_return true;
}

// Linux: xe_irq.c, dg1_irq_handler()
async::detached GfxDevice::handleInterrupts(helix::UniqueDescriptor irq) {
	bool reported = false;
	uint64_t sequence = 0;
	while (true) {
		auto await = co_await helix_ng::awaitEvent(irq, sequence);
		HEL_CHECK(await.error());
		sequence = await.sequence();

		regs_.store(regs::topInterrupts, arch::bit_value<uint32_t>{0});
		auto top = regs_.load(regs::topInterrupts);
		regs_.store(regs::topInterrupts, top);
		if (top & regs::top_interrupts::tile0) {
			auto tile = regs_.load(regs::tileInterrupts);
			regs_.store(regs::tileInterrupts, tile);
			auto gt = tile & regs::tile_interrupts::gt;
			for (unsigned int bank = 0; bank < 2; bank++) {
				if (gt & (1 << bank))
					handleGtInterrupts(bank);
			}
			if (!gt && !std::exchange(reported, true))
				std::println(
				    "gfx/intel-lil: gt: unexpected interrupt {:#x}", static_cast<uint32_t>(tile)
				);
		}

		// The GPU cannot raise the next one before it is enabled again.
		HEL_CHECK(helAcknowledgeIrq(irq.getHandle(), kHelAckAcknowledge, sequence));
		regs_.store(regs::topInterrupts, regs::top_interrupts::enable(true));
	}
}

// Linux: xe_irq.c, gt_irq_handler() and gt_engine_identity()
void GfxDevice::handleGtInterrupts(unsigned int bank) {
	arch::scalar_register<uint32_t> pendingRegister{regs::gtInterrupts + 4 * bank};
	arch::scalar_register<uint32_t> selector{regs::interruptSelector + 4 * bank};
	arch::bit_register<uint32_t> identityRegister{regs::interruptIdentity + 4 * bank};

	bool gucMessage = false;
	auto pending = regs_.load(pendingRegister);
	for (auto left = pending; left; left &= left - 1) {
		auto unit = std::countr_zero(left);
		regs_.store(selector, uint32_t{1} << unit);

		auto start = helix::getClock();
		auto identity = regs_.load(identityRegister);
		while (!(identity & regs::interrupt_identity::valid)
		       && helix::getClock() - start < identityTimeout)
			identity = regs_.load(identityRegister);
		if (!(identity & regs::interrupt_identity::valid)) {
			std::println("gfx/intel-lil: gt: interrupt {} of bank {} has no identity", unit, bank);
			continue;
		}
		regs_.store(identityRegister, identity);

		if ((identity & regs::interrupt_identity::unitClass) == otherClass
		    && (identity & regs::interrupt_identity::instance) == gucInstance)
			gucMessage |= (identity & regs::interrupt_identity::events) & regs::gucEventMessage;
	}
	// The messages are only read afterwards, so that one that arrives now raises an interrupt.
	regs_.store(pendingRegister, pending);

	if (gucMessage)
		gucChannel_->receive();
}

async::detached GfxDevice::failGt() {
	std::println("gfx/intel-lil: gt: the GPU can only be used for the display from now on");
	gtUsable_ = false;

	co_await lilMutex_.async_lock();
	frg::unique_lock lilLock{frg::adopt_lock, lilMutex_};
	_gpu->guc_abandon(_gpu);
	gucChannel_->logState();
	dumpGucLog();
}

void GfxDevice::dumpGucLog() {
	// Only Intel can decode the events, so the last ones have to do.
	constexpr size_t lineSize = 8 * sizeof(uint32_t);
	constexpr size_t eventsOffset = 0x1000;
	constexpr size_t eventsSize = 0x10000;
	constexpr size_t maxDumpSize = 16 * lineSize;

	auto log = static_cast<const std::byte *>(gucLog_.pages.view().data());
	auto dump = [&](const char *name, size_t offset, size_t size) {
		for (size_t line = offset; line < offset + size; line += lineSize) {
			std::array<uint32_t, 8> d;
			memcpy(d.data(), log + line, lineSize);
			std::println(
			    "gfx/intel-lil: gt: GuC {} {:05x}: {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} "
			    "{:08x} {:08x}",
			    name,
			    line,
			    d[0],
			    d[1],
			    d[2],
			    d[3],
			    d[4],
			    d[5],
			    d[6],
			    d[7]
			);
		}
	};

	// The states of the buffers for events, crash dumps and captured registers. The fourth dword
	// is where the GuC writes the next event.
	dump("log state", 0, 4 * lineSize);
	uint32_t writeOffset;
	memcpy(&writeOffset, log + 3 * sizeof(uint32_t), sizeof(uint32_t));
	auto end = std::min(frg::align_up(size_t{writeOffset}, lineSize), eventsSize);
	auto size = std::min(end, maxDumpSize);
	dump("log event", eventsOffset + end - size, size);
}
