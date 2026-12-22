#include <cassert>
#include <cstddef>
#include <iostream>

#include <async/algorithm.hpp>
#include <core/process-data.hpp>
#include <hel.h>
#include <hel-syscalls.h>
#include <helix/ipc.hpp>
#include <helix/memory.hpp>

#include "testsuite.hpp"

DEFINE_TEST(unmapUnalignedMapping, ([] {
	HelHandle handle;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), 2 * kHelPageSize,
			0, nullptr, &handle));
	helix::UniqueDescriptor memory{handle};
	void *base;
	{
		// The logical length is one page, but the offset makes the mapping
		// occupy two pages. Destruction must release both of them.
		helix::Mapping mapping{memory, 1, kHelPageSize};
		auto bytes = static_cast<volatile char *>(mapping.get());
		bytes[0] = 1;
		bytes[kHelPageSize - 1] = 2;
		base = static_cast<char *>(mapping.get()) - 1;
	}

	void *replacement;
	HEL_CHECK(helMapMemory(handle, kHelNullHandle, base, 0, 2 * kHelPageSize,
			kHelMapFixedNoReplace | kHelMapProtRead | kHelMapProtWrite, &replacement));
	assert(replacement == base);
	HEL_CHECK(helUnmapMemory(kHelNullHandle, replacement, 2 * kHelPageSize));
}))

DEFINE_TEST(unmapUnalignedRange, ([] {
	HelHandle handle;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), 2 * kHelPageSize, 0, nullptr, &handle));
	void *window;
	HEL_CHECK(helMapMemory(handle, kHelNullHandle, nullptr, 0, 2 * kHelPageSize,
			kHelMapProtRead | kHelMapProtWrite, &window));

	auto p = reinterpret_cast<volatile std::byte *>(window);
	p[0] = static_cast<std::byte>(42);
	p[kHelPageSize] = static_cast<std::byte>(21);

	auto bytes = static_cast<char *>(window);
	assert(helUnmapMemory(kHelNullHandle, window, kHelPageSize + 0xFB) == kHelErrIllegalArgs);
	assert(helUnmapMemory(kHelNullHandle, bytes + 1, kHelPageSize) == kHelErrIllegalArgs);
	assert(helUnmapMemory(kHelNullHandle, bytes + 1, 0) == kHelErrIllegalArgs);
	assert(helUnmapMemory(kHelNullHandle, window, ~size_t(kHelPageSize - 1)) == kHelErrIllegalArgs);
	HEL_CHECK(helUnmapMemory(kHelNullHandle, window, 0));

	// The rejected requests must leave the mapping intact.
	assert(p[0] == static_cast<std::byte>(42));
	assert(p[kHelPageSize] == static_cast<std::byte>(21));

	HEL_CHECK(helUnmapMemory(kHelNullHandle, window, 2 * kHelPageSize));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, handle));
}))

DEFINE_TEST(mapWrappingRange, ([] {
	HelHandle handle;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), 2 * kHelPageSize, 0, nullptr, &handle));

	// Find two free pages: map them, then unmap them again.
	void *window;
	HEL_CHECK(helMapMemory(handle, kHelNullHandle, nullptr, 0, 2 * kHelPageSize,
			kHelMapProtRead | kHelMapProtWrite, &window));
	HEL_CHECK(helUnmapMemory(kHelNullHandle, window, 2 * kHelPageSize));

	// A slice may be longer than its memory object, so the mapping length is not bounded by it.
	size_t length = ~size_t(kHelPageSize - 1);
	HelHandle slice;
	HEL_CHECK(helCreateSliceView(handle, 0, length, 0, &slice));

	// The end of the range wraps around to the first of the two free pages.
	auto bytes = static_cast<char *>(window);
	void *pointer;
	assert(helMapMemory(slice, kHelNullHandle, bytes + kHelPageSize, 0, length,
			kHelMapFixedNoReplace | kHelMapProtRead, &pointer) == kHelErrIllegalArgs);
	assert(helMapMemory(slice, kHelNullHandle, bytes + kHelPageSize, 0, length,
			kHelMapFixed | kHelMapProtRead, &pointer) == kHelErrIllegalArgs);

	// Both pages must still be free.
	HEL_CHECK(helMapMemory(handle, kHelNullHandle, window, 0, 2 * kHelPageSize,
			kHelMapFixedNoReplace | kHelMapProtRead | kHelMapProtWrite, &pointer));
	assert(pointer == window);
	auto p = static_cast<volatile std::byte *>(pointer);
	p[0] = static_cast<std::byte>(42);
	p[kHelPageSize] = static_cast<std::byte>(21);

	HEL_CHECK(helUnmapMemory(kHelNullHandle, window, 2 * kHelPageSize));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, slice));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, handle));
}))

DEFINE_TEST(unmapPartialPfs, ([] {
	HelHandle handle;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), (3 * kHelPageSize), 0, nullptr, &handle));
	void *window;
	HEL_CHECK(helMapMemory(handle, kHelNullHandle, nullptr, 0, (3 * kHelPageSize),
			kHelMapProtRead | kHelMapProtWrite, &window));

	// Do the partial unmap.
	auto p = reinterpret_cast<std::byte *>(window);
	HEL_CHECK(helUnmapMemory(kHelNullHandle, p + kHelPageSize, kHelPageSize));

	// Touch the page to make sure that the new mappings work.
	p[0] = static_cast<std::byte>(0);
	p[(2 * kHelPageSize)] = static_cast<std::byte>(0);

	// Clean up.
	HEL_CHECK(helUnmapMemory(kHelNullHandle, p, kHelPageSize));
	HEL_CHECK(helUnmapMemory(kHelNullHandle, p + (2 * kHelPageSize), kHelPageSize));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, handle));
}))

DEFINE_TEST(unmapPartialPreserve, ([] {
	HelHandle handle;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), (3 * kHelPageSize), 0, nullptr, &handle));
	void *window;
	HEL_CHECK(helMapMemory(handle, kHelNullHandle, nullptr, 0, (3 * kHelPageSize),
			kHelMapProtRead | kHelMapProtWrite, &window));

	auto p = reinterpret_cast<std::byte *>(window);
	p[0] = static_cast<std::byte>(42);
	p[(2 * kHelPageSize)] = static_cast<std::byte>(21);

	// Do the partial unmap.
	HEL_CHECK(helUnmapMemory(kHelNullHandle, p + kHelPageSize, kHelPageSize));

	// Check that the values are preserved after partially unmapping.
	assert(p[0] == static_cast<std::byte>(42));
	assert(p[(2 * kHelPageSize)] == static_cast<std::byte>(21));

	// Clean up.
	HEL_CHECK(helUnmapMemory(kHelNullHandle, p, kHelPageSize));
	HEL_CHECK(helUnmapMemory(kHelNullHandle, p + (2 * kHelPageSize), kHelPageSize));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, handle));
}))

DEFINE_TEST(pointerPhysicalZeroMemory, ([] {
	HelHandle handle;
	HEL_CHECK(helObtainHandle(kHelObtainZeroMemory, &handle));
	void *window;
	HEL_CHECK(helMapMemory(handle, kHelNullHandle, nullptr, 0, kHelPageSize,
			kHelMapProtRead, &window));

	// The shared zero page is not mutable.
	uintptr_t physical;
	assert(helPointerPhysical(kHelNullHandle, window, &physical) == kHelErrFault);

	HEL_CHECK(helUnmapMemory(kHelNullHandle, window, kHelPageSize));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, handle));
}))

DEFINE_TEST(pointerPhysicalDoesNotPopulate, ([] {
	HelHandle handle;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), kHelPageSize, kHelAllocOnDemand,
			nullptr, &handle));
	void *window;
	HEL_CHECK(helMapMemory(handle, kHelNullHandle, nullptr, 0, kHelPageSize,
			kHelMapProtRead | kHelMapProtWrite, &window));

	uintptr_t physical;
	assert(helPointerPhysical(kHelNullHandle, window, &physical) == kHelErrFault);

	*static_cast<volatile char *>(window) = 1;
	HEL_CHECK(helPointerPhysical(kHelNullHandle, window, &physical));

	HEL_CHECK(helUnmapMemory(kHelNullHandle, window, kHelPageSize));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, handle));
}))

DEFINE_TEST(pointerPhysicalUnservedManagedMemory, ([] {
	HelHandle backing, frontal;
	HEL_CHECK(helCreateManagedMemory(core::getProcessHierarchy(), kHelPageSize, 0,
			&backing, &frontal));
	void *window;
	HEL_CHECK(helMapMemory(frontal, kHelNullHandle, nullptr, 0, kHelPageSize,
			kHelMapProtRead | kHelMapProtWrite, &window));

	// Nobody serves the backing side, so waiting for the page would never finish.
	uintptr_t physical;
	assert(helPointerPhysical(kHelNullHandle, window, &physical) == kHelErrFault);

	HEL_CHECK(helUnmapMemory(kHelNullHandle, window, kHelPageSize));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, frontal));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, backing));
}))

DEFINE_TEST(mapBeyondEnd, ([] {
	HelHandle handle;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), kHelPageSize, 0, nullptr, &handle));

	void *window;
	uint32_t flags = kHelMapProtRead | kHelMapProtWrite;
	assert(helMapMemory(handle, kHelNullHandle, nullptr, 0, 2 * kHelPageSize,
			flags, &window) == kHelErrBufferTooSmall);
	HEL_CHECK(helMapMemory(handle, kHelNullHandle, nullptr, 0, 2 * kHelPageSize,
			flags | kHelMapBeyondEnd, &window));

	auto p = static_cast<char *>(window);
	p[0] = 'x';
	assert(helLog(kHelLogSeverityInfo, p + kHelPageSize, 1) == kHelErrFault);

	// Growing the memory object makes the new pages available to existing mappings.
	auto resizeResult = async::run(helix_ng::resizeMemory(helix::BorrowedDescriptor{handle},
			2 * kHelPageSize), helix::currentDispatcher);
	HEL_CHECK(resizeResult.error());
	assert(!p[kHelPageSize]);
	p[kHelPageSize] = 'y';
	assert(p[0] == 'x');

	HEL_CHECK(helUnmapMemory(kHelNullHandle, window, 2 * kHelPageSize));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, handle));
}))

DEFINE_TEST(mapBeyondEndOfSlice, ([] {
	HelHandle handle;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), 2 * kHelPageSize, 0, nullptr, &handle));
	HelHandle slice;
	HEL_CHECK(helCreateSliceView(handle, 0, kHelPageSize, 0, &slice));

	void *window;
	assert(helMapMemory(slice, kHelNullHandle, nullptr, 0, 2 * kHelPageSize,
			kHelMapProtRead | kHelMapBeyondEnd, &window) == kHelErrIllegalArgs);

	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, slice));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, handle));
}))
