#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <print>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#include <core/process-data.hpp>
#include <frg/bitops.hpp>
#include <lil/intel.h>

#include "gfx.hpp"

namespace {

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
	buffers.fault_queues_dma = dmaSpace_.iova_of(gucFaultQueues_.pages.view());
	memcpy(buffers.firmware.data, firmware.data(), firmware.size());

	err = _gpu->guc_load(_gpu, &buffers, &hwconfigSize_);
	if (err != LIL_SUCCESS) {
		std::println("gfx/intel-lil: gt: the GuC does not start: {}", lilErrorName(err));
		dumpGucLog();
		co_return;
	}
	std::println("gfx/intel-lil: gt: the GuC is running");
	gtUsable_ = true;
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
