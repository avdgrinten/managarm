#include <bit>

#include <eir-internal/arch.hpp>
#include <eir-internal/debug.hpp>
#include <eir-internal/generic.hpp>
#include <eir-internal/main.hpp>
#include <eir-internal/memory-layout.hpp>

namespace eir {

namespace {

MemoryLayout memoryLayout;
// Virtual address of the kernel's boot frame buffer.
uint64_t kernelFrameBuffer;

uint64_t earlyMmioBase;
uint64_t earlyMmioPosition;
uint64_t earlyMmioSize;

} // namespace

void reserveEarlyMmio(uint64_t nPages) {
	assert(!earlyMmioBase);
	earlyMmioSize += nPages * pageSize;
}

uint64_t allocateEarlyMmio(uint64_t nPages) {
	assert(earlyMmioBase);
	assert(earlyMmioPosition < earlyMmioSize);

	uint64_t offset = earlyMmioPosition;
	earlyMmioPosition += nPages * pageSize;
	return earlyMmioBase + offset;
}

uint64_t kernelStack;
uint64_t kernelStackSize;

namespace {

// Thor cannot handle running out of kernel virtual memory, so it must run out of RAM first.
// Thor rounds allocations up to 32 KiB while RAM-backed ones can be as small as 4 KiB.
uint64_t determineKernelVirtualSize(int s) {
	uint64_t ram = 0;
	for (size_t i = 0; i < eirMaxMemoryRegions; ++i) {
		if (regions[i].regionType == RegionType::null)
			continue;
		ram += regions[i].size;
	}
	assert(ram);

	auto size = frg::max(8 * std::bit_ceil(ram), UINT64_C(0x8000'0000));
	auto limit = UINT64_C(1) << (s - 5);
	if (size > limit)
		infoLogger() << "eir: warning: Kernel virtual memory covers only " << (limit >> 20)
		             << " MiB instead of 8x RAM (" << (ram >> 20) << " MiB)" << frg::endlog;
	return frg::min(size, limit);
}

void doDetermineMemoryLayout() {
	auto s = getKernelVirtualBits();
	auto &ml = memoryLayout;

	// First determine the sizes of various regions.
	ml.kernelVirtualSize = determineKernelVirtualSize(s);
	ml.allocLogSize = 0x1000'0000;
	kernelStackSize = 0x1'0000;

	// Start allocation at the start of the higher half.
	uint64_t nextAddress = -(UINT64_C(1) << (s - 1));

	auto assignLayout = [&](uint64_t size) {
		auto address = nextAddress;
		nextAddress += size;
		return address;
	};

	// The direct physical map takes 1/4 of the entire address space (= 1/2 of the higher half).
	ml.directPhysical = assignLayout(UINT64_C(1) << (s - 2));
	ml.kernelVirtual = assignLayout(ml.kernelVirtualSize);
	ml.allocLog = assignLayout(ml.allocLogSize);
	ml.bootstrapData = assignLayout(bootstrapDataSize);
	kernelFrameBuffer = assignLayout(0x4000'0000); // 1 GiB.
	kernelStack = assignLayout(kernelStackSize);
	if (earlyMmioSize)
		earlyMmioBase = assignLayout(earlyMmioSize);

	infoLogger() << "eir: Kernel virtual memory layout:" << frg::endlog;
	infoLogger() << "    Direct physical : 0x" << frg::hex_fmt{ml.directPhysical} << frg::endlog;
	infoLogger() << "    Kernel virtual  : 0x" << frg::hex_fmt{ml.kernelVirtual} << ", size: 0x"
	             << frg::hex_fmt{ml.kernelVirtualSize} << frg::endlog;
	infoLogger() << "    Allocation ring : 0x" << frg::hex_fmt{ml.allocLog} << frg::endlog;
	infoLogger() << "    Bootstrap data  : 0x" << frg::hex_fmt{ml.bootstrapData} << frg::endlog;
	infoLogger() << "    Kernel FB       : 0x" << frg::hex_fmt{kernelFrameBuffer} << frg::endlog;
	infoLogger() << "    Kernel stack    : 0x" << frg::hex_fmt{kernelStack} << frg::endlog;
	if (earlyMmioSize)
		infoLogger() << "    Early MMIO      : 0x" << frg::hex_fmt{earlyMmioBase} << frg::endlog;
	else
		infoLogger() << "    Early MMIO      : (not assigned)" << frg::endlog;
}

} // namespace

const MemoryLayout &getMemoryLayout() { return memoryLayout; }

uint64_t getKernelFrameBuffer() { return kernelFrameBuffer; }
uint64_t getKernelStackPtr() { return kernelStack + kernelStackSize; }

namespace {

initgraph::Task determineMemoryLayout{
    &globalInitEngine,
    "generic.determine-memory-layout",
    // The layout depends on the size of RAM.
    initgraph::Requires{getMemoryLayoutReservedStage(), getAllocationAvailableStage()},
    initgraph::Entails{getKernelMappableStage()},
    [] { doDetermineMemoryLayout(); }
};

initgraph::Task setupKernelStackHeap{
    &globalInitEngine,
    "generic.setup-kernel-stack-heap",
    initgraph::Requires{getKernelMappableStage()},
    [] {
	    // Setup the kernel stack.
	    for (address_t page = 0; page < kernelStackSize; page += pageSize)
		    mapSinglePage(kernelStack + page, allocPage(), PageFlags::write);
	    mapKasanShadow(kernelStack, kernelStackSize);
	    unpoisonKasanShadow(kernelStack, kernelStackSize);
    }
};

} // namespace

initgraph::Stage *getMemoryLayoutReservedStage() {
	static initgraph::Stage s{&globalInitEngine, "generic.memory-layout-reserved-stage"};
	return &s;
}

} // namespace eir
