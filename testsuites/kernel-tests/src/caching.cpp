#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

#include <async/algorithm.hpp>
#include <async/result.hpp>
#include <core/process-data.hpp>
#include <hel.h>
#include <hel-syscalls.h>
#include <helix/ipc.hpp>
#include <helix/memory.hpp>

#include "testsuite.hpp"

namespace {

constexpr uint32_t cachingFlags[] = {kHelAllocUncached, kHelAllocWriteCombine};

// Returns a null descriptor if the CPU does not support the memory type.
helix::UniqueDescriptor allocate(size_t size, uint32_t flags) {
	HelHandle handle;
	auto error = helAllocateMemory(core::getProcessHierarchy(), size, flags, nullptr, &handle);
	if(error == kHelErrNoHardwareSupport)
		return {};
	HEL_CHECK(error);
	return helix::UniqueDescriptor{handle};
}

uint64_t *words(helix::Mapping &mapping) {
	return static_cast<uint64_t *>(mapping.get());
}

void checkZero(helix::Mapping &mapping, size_t size) {
	for(size_t i = 0; i < size / sizeof(uint64_t); i += 8)
		assert(!words(mapping)[i]);
}

void fill(helix::Mapping &mapping, size_t size) {
	for(size_t i = 0; i < size / sizeof(uint64_t); i += 8)
		words(mapping)[i] = ~uint64_t{i};
}

void checkFilled(helix::Mapping &mapping, size_t size) {
	for(size_t i = 0; i < size / sizeof(uint64_t); i += 8)
		assert(words(mapping)[i] == ~uint64_t{i});
}

async::result<void> testKernelAccess(helix::BorrowedDescriptor memory, helix::Mapping &mapping) {
	uint64_t value = 0x0123456789ABCDEF;
	auto write = co_await helix_ng::writeMemory(memory, kHelPageSize, sizeof(value), &value);
	// Not all architectures support kernel accesses to these memory types.
	if(write.error() == kHelErrIllegalObject)
		co_return;
	HEL_CHECK(write.error());
	assert(words(mapping)[kHelPageSize / sizeof(uint64_t)] == value);

	words(mapping)[0] = 42;
	uint64_t readBack = 0;
	auto read = co_await helix_ng::readMemory(memory, 0, sizeof(readBack), &readBack);
	HEL_CHECK(read.error());
	assert(readBack == 42);
}

} // namespace

DEFINE_TEST(cachingFlagsAreExclusive, ([] {
	HelHandle handle;
	assert(helAllocateMemory(core::getProcessHierarchy(), kHelPageSize,
			kHelAllocUncached | kHelAllocWriteCombine, nullptr, &handle) == kHelErrIllegalArgs);
}))

DEFINE_TEST(uncachedMemory, ([] {
	constexpr size_t size = 4 * kHelPageSize;
	for(auto flags : cachingFlags) {
		for(uint32_t extraFlags : {uint32_t{0}, uint32_t{kHelAllocContinuous}}) {
			auto memory = allocate(size, flags | extraFlags);
			if(!memory)
				continue;
			helix::Mapping first{memory, 0, size};
			helix::Mapping second{memory, 0, size};
			checkZero(first, size);
			fill(first, size);
			checkFilled(second, size);
			async::run(testKernelAccess(memory, second), helix::currentDispatcher);
		}
	}
}))

// Pages have to return to write-back cached use without losing writes or exposing old contents.
DEFINE_TEST(recycleUncachedMemory, ([] {
	std::vector<std::thread> threads;
	for(int i = 0; i < 4; i++)
		threads.emplace_back([] {
			for(int k = 0; k < 50; k++) {
				// Cover shootdowns of single pages as well as shootdowns of the entire TLB.
				for(size_t size : {size_t{kHelPageSize}, size_t{128 * kHelPageSize}}) {
					for(uint32_t flags : {uint32_t{kHelAllocUncached},
							uint32_t{kHelAllocWriteCombine}, uint32_t{0}}) {
						auto memory = allocate(size, flags | kHelAllocContinuous);
						if(!memory)
							continue;
						helix::Mapping mapping{memory, 0, size};
						checkZero(mapping, size);
						fill(mapping, size);
						checkFilled(mapping, size);
					}
				}
			}
		});
	for(auto &thread : threads)
		thread.join();
}))

// Threads that lose the race to allocate a page have to return their page.
DEFINE_TEST(touchUncachedMemoryConcurrently, ([] {
	constexpr size_t numPages = 64;
	constexpr size_t numThreads = 4;
	for(auto flags : cachingFlags) {
		auto memory = allocate(numPages * kHelPageSize, flags);
		if(!memory)
			continue;
		helix::Mapping mapping{memory, 0, numPages * kHelPageSize};
		std::vector<std::thread> threads;
		for(size_t i = 0; i < numThreads; i++)
			threads.emplace_back([&, i] {
				for(size_t pg = 0; pg < numPages; pg++)
					words(mapping)[pg * kHelPageSize / sizeof(uint64_t) + i] = pg + i + 1;
			});
		for(auto &thread : threads)
			thread.join();
		for(size_t pg = 0; pg < numPages; pg++)
			for(size_t i = 0; i < numThreads; i++)
				assert(words(mapping)[pg * kHelPageSize / sizeof(uint64_t) + i] == pg + i + 1);
	}
}))
