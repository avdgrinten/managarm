#include <cassert>
#include <cstddef>

#include <hel.h>
#include <hel-syscalls.h>

#include "testsuite.hpp"

DEFINE_TEST(queueElementHeaderCountsTowardsChunk, ([] {
	// Each async nop element takes sizeof(HelElement) + 8 = 24 bytes, so only two fit into 56 bytes.
	HelQueueParameters params {
		.flags = 0,
		.numChunks = 2,
		.chunkSize = 56,
		.numSqChunks = 0,
	};
	HelHandle queueHandle;
	HEL_CHECK(helCreateQueue(&params, &queueHandle));

	auto chunksOffset = (sizeof(HelQueue) + 63) & ~size_t(63);
	auto reservedPerChunk = (sizeof(HelChunk) + params.chunkSize + 63) & ~size_t(63);

	void *mapping;
	HEL_CHECK(helMapMemory(queueHandle, kHelNullHandle, nullptr,
			0, kHelPageSize, kHelMapProtRead | kHelMapProtWrite, &mapping));
	auto queue = reinterpret_cast<HelQueue *>(mapping);
	auto chunk = [&] (int idx) {
		return reinterpret_cast<HelChunk *>(
				reinterpret_cast<std::byte *>(mapping) + chunksOffset + idx * reservedPerChunk);
	};

	// Supply chunk 0 followed by chunk 1.
	__atomic_store_n(&chunk(0)->next, 1 | kHelNextPresent, __ATOMIC_RELEASE);
	__atomic_store_n(&queue->cqFirst, 0 | kHelNextPresent, __ATOMIC_RELEASE);
	__atomic_fetch_or(&queue->kernelNotify, kHelKernelNotifySupplyCqChunks, __ATOMIC_RELEASE);
	HEL_CHECK(helDriveQueue(queueHandle, 0, 0));

	for(int i = 0; i < 3; ++i)
		HEL_CHECK(helSubmitAsyncNop(queueHandle, i));

	while(true) {
		__atomic_fetch_and(&queue->userNotify, ~kHelUserNotifyCqProgress, __ATOMIC_ACQUIRE);
		auto progress = __atomic_load_n(&chunk(1)->progressFutex, __ATOMIC_ACQUIRE);
		if((progress & kHelProgressMask) == 24)
			break;
		assert(!(__atomic_load_n(&queue->userNotify, __ATOMIC_ACQUIRE) & kHelUserNotifyError));
		auto firstProgress = __atomic_load_n(&chunk(0)->progressFutex, __ATOMIC_ACQUIRE);
		assert((firstProgress & kHelProgressMask) <= params.chunkSize);
		HEL_CHECK(helDriveQueue(queueHandle, kHelDriveWait, 0));
	}

	auto firstProgress = __atomic_load_n(&chunk(0)->progressFutex, __ATOMIC_ACQUIRE);
	assert((firstProgress & kHelProgressMask) == 48);
	assert(firstProgress & kHelProgressDone);

	HEL_CHECK(helUnmapMemory(kHelNullHandle, mapping, kHelPageSize));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, queueHandle));
}))
