#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <print>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#include <core/memory-info.hpp>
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

constexpr uint32_t pciDeviceOffset = 0x02;
constexpr uint32_t pciRevisionOffset = 0x08;

// Linux: xe_hw_engine_types.h, enum xe_engine_class, and xe_irq_regs.h, OTHER_GUC_INSTANCE
constexpr uint8_t renderClass = 0;
constexpr uint8_t copyClass = 3;
constexpr uint8_t otherClass = 4;
constexpr uint8_t gucInstance = 0;

// Invalidation of the TLB through the GuC. Linux: abi/guc_actions_abi.h
namespace tlb {

constexpr uint32_t invalidate = 0x7000;
constexpr uint32_t invalidateDone = 0x7001;

// What to invalidate. The bits from 8 on are 0, so that the GuC waits for the accesses that use the
// old entries.
constexpr uint32_t ofRange = 1;
constexpr uint32_t ofGuc = 3;
constexpr uint32_t flushCaches = 1u << 31;

} // namespace tlb

// Frequency control (SLPC) of the GuC. Linux: abi/guc_actions_slpc_abi.h
namespace slpc {

constexpr uint32_t action = 0x3003;

enum class Event : uint8_t {
	reset = 0,
	queryTaskState = 5,
	setParameter = 6,
};

enum class Parameter : uint32_t {
	enableDcc = 4,
	disableDcc = 5,
	minFrequency = 6,
	maxFrequency = 7,
	strategies = 26,
	powerProfile = 27,
};

// The second dword of a request, which has two more.
constexpr uint32_t argument(Event event) { return uint32_t{std::to_underlying(event)} << 8 | 2; }

constexpr uint32_t optimizeForCompute = 1u << 0;
constexpr uint32_t baseProfile = 0;

enum class State : uint32_t {
	running = 3,
};

struct SharedData {
	uint32_t size;
	State state;
	uint32_t displayData;
	uint32_t reserved0[29];
	uint32_t taskStatus;
	// Bytes with the maximal and the minimal frequency, in 50/3 MHz, and two for another domain.
	uint32_t frequencies;
	uint32_t reserved1[2014];
};
static_assert(offsetof(SharedData, taskStatus) == 128 && sizeof(SharedData) == 8192);

// Linux: xe_guc_pc.c, SLPC_RESET_EXTENDED_TIMEOUT_MS
constexpr uint64_t startTimeout = 1'000'000'000;
constexpr uint64_t startPollInterval = 1'000'000;

unsigned int toMhz(uint8_t ratio) { return (ratio * 50 + 1) / 3; }

} // namespace slpc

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
	if (gucChannel_)
		co_await invalidateGtt();
	co_return buffer;
}

// Linux: xe_ggtt.c, xe_ggtt_invalidate(), and xe_guc_tlb_inval.c, send_tlb_inval_ggtt()
async::result<bool> GfxDevice::invalidateGtt() {
	// Without a read, the GuC may still see the old entries on Lunar Lake.
	(void)regs_.load(regs::vfCapabilities);
	co_return co_await invalidateTlb(tlb::ofGuc, {});
}

async::result<bool> GfxDevice::invalidateTlb(uint32_t what, std::span<const uint32_t> range) {
	// 0 is not a valid number.
	if (!++lastInvalidation_)
		++lastInvalidation_;
	const uint32_t number = lastInvalidation_;
	std::vector<uint32_t> message{tlb::invalidate, number, what | tlb::flushCaches};
	message.insert(message.end(), range.begin(), range.end());
	const uint32_t event[] = {tlb::invalidateDone, number};
	co_return co_await gucChannel_->sendForEvent(message, event);
}

// Linux: xe_guc_tlb_inval.c, send_tlb_inval_ppgtt() and normalize_invalidation_range()
async::result<bool>
GfxDevice::invalidateAddressSpace(uint32_t id, uint64_t start, uint64_t end) {
	if (!gtUsable_)
		co_return false;

	// The GuC takes ranges of 2^n pages that are aligned to their size, but none between 2 MiB and
	// 16 MiB.
	constexpr unsigned int pageShift = 12;
	unsigned int shift = pageShift;
	while ((start >> shift) != ((end - 1) >> shift))
		shift++;
	if (shift >= 21)
		shift = std::max(shift, 24u);
	start = start >> shift << shift;

	const uint32_t range[] = {
	    id, static_cast<uint32_t>(start), static_cast<uint32_t>(start >> 32), shift - pageShift
	};
	co_return co_await invalidateTlb(tlb::ofRange, range);
}

async::result<void> GfxDevice::freeGttBuffer(GttBuffer buffer) {
	// After a failure, nothing tells whether the buffer is still in use.
	if (!gtUsable_) {
		leakedBuffers_.push_back(std::move(buffer));
		co_return;
	}

	auto size = buffer.pages.view().size();
	for (size_t page = 0; page < size; page += 0x1000)
		_gpu->vmem_map(_gpu, gttScratchPhys_, buffer.address + page, patCoherent);
	if (!co_await invalidateGtt()) {
		leakedBuffers_.push_back(std::move(buffer));
		co_return;
	}
	gtVaAllocator_.free(buffer.address, size);
}

async::result<void> GfxDevice::startGt() {
	// lil has logged why, unless this is a GPU whose GT it does not support.
	if (!_gpu->guc_firmware)
		co_return;

	if ((_gpu->gtt_size / 8) << 12 < gtVaBase + (uint64_t{1} << gtVaOrder)) {
		std::println("gfx/intel-lil: gt: the GTT is too small");
		co_return;
	}

	_gpu->gt_info(_gpu, &gtInfo_);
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
	for (size_t i = 0; i < LIL_NUM_ENGINES; i++) {
		engines_[i].status = co_await allocate(buffers.engine_status[i]);
		engines_[i].contextSize = buffers.context_size[i];
		engines_[i].defaultContextOffset = buffers.default_context_offset[i];
	}
	submissionVersion_ = {
	    buffers.submission_major, buffers.submission_minor, buffers.submission_patch
	};
	buffers.fault_queues_dma = dmaSpace_.iova_of(gucFaultQueues_.pages.view());
	// guc_load() also makes the GuC notice new GTT entries, so this one is already mapped as well.
	frequencyData_ = co_await allocateGttBuffer(sizeof(slpc::SharedData), 0, patCoherent);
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
	        .onEvent = [this](auto action, auto data) { return handleGucEvent(action, data); },
	    }
	);
	// From here on, failGt() may clear this at any time.
	gtUsable_ = true;
	bool working = co_await setupInterrupts() && co_await recordDefaultContext(LIL_ENGINE_RENDER)
	               && co_await recordDefaultContext(LIL_ENGINE_COPY0);
	if (working) {
		co_await enableGucFeatures();
		working = co_await startFrequencyControl()
		          && (!gtInfo_.compression || co_await setupMetadataClears());
	}
	if (!working)
		failGt();
	if (gtUsable_)
		std::println("gfx/intel-lil: gt: the GuC is running");

	pciDevice_ = co_await _hwDevice.loadPciSpace(pciDeviceOffset, 2);
	pciRevision_ = co_await _hwDevice.loadPciSpace(pciRevisionOffset, 1);
	maxClientMemory_ = (co_await core::getMemoryInformation()).totalMemory / 2;
	syncobjSupport = true;
	watchQueues();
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

	// Only the units below may raise interrupts, whatever the firmware has enabled or left pending.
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

	// Linux: xe_irq.c, xe_irq_enable_hwe()
	regs_.store(
	    regs::engineInterruptEnable,
	    regs::upperUnit(regs::engineEventUser) | regs::lowerUnit(regs::engineEventUser)
	);
	for (auto mask : {regs::renderInterruptMask, regs::copyInterruptMask})
		regs_.store(mask, arch::bit_value<uint32_t>{~(uint32_t{regs::engineEventUser} << 16)});
	// Linux does not distinguish the units of this one.
	regs_.store(
	    regs::copy8InterruptMask,
	    arch::bit_value<uint32_t>{
	        ~(uint32_t{regs::engineEventUser} << 16 | uint32_t{regs::engineEventUser})
	    }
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
	bool jobsDone = false;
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

		auto unitClass = identity & regs::interrupt_identity::unitClass;
		auto instance = identity & regs::interrupt_identity::instance;
		auto events = identity & regs::interrupt_identity::events;
		if (unitClass == otherClass && instance == gucInstance)
			gucMessage |= events & regs::gucEventMessage;
		if (unitClass == renderClass || unitClass == copyClass)
			jobsDone |= events & regs::engineEventUser;
	}
	// The messages and the progress of the jobs are only read afterwards, so that whatever happens
	// now raises an interrupt.
	regs_.store(pendingRegister, pending);

	if (jobsDone) {
		// This wakes up others, which may create and destroy queues.
		auto queues = queues_;
		for (auto &[id, allocation] : queues)
			allocation->queue.signalCompleted();
	}
	if (gucMessage)
		gucChannel_->receive();
}

// Linux: xe_guc_pc.c, xe_guc_pc_start()
async::result<bool> GfxDevice::startFrequencyControl() {
	auto shared = static_cast<slpc::SharedData *>(frequencyData_.pages.view().data());
	shared->size = sizeof(slpc::SharedData);

	auto send = [&](slpc::Event event, uint32_t first, uint32_t second) -> async::result<bool> {
		std::array<uint32_t, 4> message{slpc::action, slpc::argument(event), first, second};
		co_return (co_await gucChannel_->request(message)).has_value();
	};
	// The channel logs what the GuC rejects; none of the parameters is essential.
	auto setParameter = [&](slpc::Parameter parameter, uint32_t value) -> async::result<void> {
		co_await send(slpc::Event::setParameter, std::to_underlying(parameter), value);
	};

	if (!co_await send(slpc::Event::reset, frequencyData_.address, 0))
		co_return false;
	std::atomic_ref state{shared->state};
	uint64_t waited = 0;
	while (state.load() != slpc::State::running) {
		if (waited >= slpc::startTimeout) {
			std::println(
			    "gfx/intel-lil: gt: frequency control does not start (state {})",
			    std::to_underlying(state.load())
			);
			co_return false;
		}
		co_await helix::sleepFor(slpc::startPollInterval);
		waited += slpc::startPollInterval;
	}

	// Linux: pc_modify_defaults()
	co_await setParameter(slpc::Parameter::enableDcc, 0);
	co_await setParameter(slpc::Parameter::disableDcc, 1);

	// The GuC's own limits may only be reachable by overclocking. Linux: pc_adjust_freq_bounds()
	if (!co_await send(slpc::Event::queryTaskState, frequencyData_.address, 0))
		co_return false;
	auto limits = std::atomic_ref{shared->frequencies}.load();
	auto maxFrequency = slpc::toMhz(limits & 0xFF);
	auto minFrequency = slpc::toMhz((limits >> 8) & 0xFF);
	LilGtFrequencies hardware;
	_gpu->gt_frequencies(_gpu, &hardware);
	if (maxFrequency > hardware.highest) {
		maxFrequency = hardware.highest;
		co_await setParameter(slpc::Parameter::maxFrequency, hardware.highest);
	}
	if (minFrequency > hardware.highest) {
		minFrequency = hardware.highest;
		co_await setParameter(slpc::Parameter::minFrequency, hardware.highest);
	}

	co_await setParameter(slpc::Parameter::strategies, slpc::optimizeForCompute);
	co_await setParameter(slpc::Parameter::powerProfile, slpc::baseProfile);

	std::println(
	    "gfx/intel-lil: gt: frequency control is running, from {} MHz to {} MHz, tasks {:#x}",
	    minFrequency,
	    maxFrequency,
	    std::atomic_ref{shared->taskStatus}.load()
	);
	co_return true;
}

async::result<void> GfxDevice::logFrequency() {
	auto shared = static_cast<slpc::SharedData *>(frequencyData_.pages.view().data());
	const uint32_t query[] = {
	    slpc::action, slpc::argument(slpc::Event::queryTaskState), frequencyData_.address, 0
	};
	if (!co_await gucChannel_->request(query))
		co_return;

	LilGtFrequencies f;
	_gpu->gt_frequencies(_gpu, &f);
	std::println(
	    "gfx/intel-lil: gt: running at {} MHz of {} MHz, from {} MHz to {} MHz, tasks {:#x}",
	    f.actual,
	    f.requested,
	    f.lowest,
	    f.highest,
	    std::atomic_ref{shared->taskStatus}.load()
	);
}

void GfxDevice::failGt() {
	if (!std::exchange(gtUsable_, false))
		return;
	std::println("gfx/intel-lil: gt: the GPU can only be used for the display from now on");

	auto queues = queues_;
	for (auto &[id, allocation] : queues)
		allocation->queue.logState();
	for (auto &[id, allocation] : queues)
		allocation->queue.fail();
	abandonGt();
}

async::detached GfxDevice::abandonGt() {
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
