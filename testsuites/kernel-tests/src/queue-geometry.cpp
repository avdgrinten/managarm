#include <cassert>
#include <cstddef>
#include <cstdint>

#include <hel.h>
#include <hel-syscalls.h>

#include "testsuite.hpp"

namespace {

HelError tryCreateQueue(unsigned int numChunks, size_t chunkSize, unsigned int numSqChunks) {
	HelQueueParameters params {
		.flags = 0,
		.numChunks = numChunks,
		.chunkSize = chunkSize,
		.numSqChunks = numSqChunks,
	};
	HelHandle handle;
	auto error = helCreateQueue(&params, &handle);
	if(error == kHelErrNone)
		HEL_CHECK(helCloseDescriptor(kHelThisUniverse, handle));
	return error;
}

} // anonymous namespace

DEFINE_TEST(queueGeometryValid, ([] {
	assert(tryCreateQueue(16, 4096, 0) == kHelErrNone);
	assert(tryCreateQueue(16, 4096, 2) == kHelErrNone);
	assert(tryCreateQueue(0, 4096, 1) == kHelErrNone);
}))

DEFINE_TEST(queueGeometryChunkCountWraps, ([] {
	assert(tryCreateQueue(0xFFFFFFFC, 4096, 4) == kHelErrIllegalArgs);
	assert(tryCreateQueue(0xFFFFFFFF, 4096, 2) == kHelErrIllegalArgs);
	assert(tryCreateQueue(2, 4096, 0xFFFFFFFF) == kHelErrIllegalArgs);
}))

DEFINE_TEST(queueGeometryChunkSizeTooLarge, ([] {
	assert(tryCreateQueue(1, kHelProgressMask + 1, 0) == kHelErrIllegalArgs);
	assert(tryCreateQueue(1, SIZE_MAX - 32, 0) == kHelErrIllegalArgs);
	assert(tryCreateQueue(4, size_t(1) << 62, 0) == kHelErrIllegalArgs);
}))

DEFINE_TEST(queueGeometryChunkSizeTooSmall, ([] {
	// Each chunk has to fit a HelSimpleResult element.
	auto minChunkSize = sizeof(HelElement) + sizeof(HelSimpleResult);
	assert(tryCreateQueue(1, 0, 0) == kHelErrIllegalArgs);
	assert(tryCreateQueue(1, minChunkSize - 1, 1) == kHelErrIllegalArgs);
	assert(tryCreateQueue(1, minChunkSize, 1) == kHelErrNone);
}))

DEFINE_TEST(queueGeometryTotalSizeTooLarge, ([] {
	assert(tryCreateQueue(kHelNextPresent, 4096, 0) == kHelErrIllegalArgs);
	assert(tryCreateQueue(1 << 20, 4096, 0) == kHelErrIllegalArgs);
}))

DEFINE_TEST(queueGeometrySizeLimitBoundary, ([] {
	// 64 + 4032 * 4160 bytes fit into 16 MiB, 64 + 4033 * 4160 bytes do not.
	assert(tryCreateQueue(4032, 4096, 0) == kHelErrNone);
	assert(tryCreateQueue(4033, 4096, 0) == kHelErrIllegalArgs);
}))
