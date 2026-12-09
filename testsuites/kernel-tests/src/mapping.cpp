#include <cassert>
#include <cstddef>
#include <iostream>

#include <core/process-data.hpp>
#include <hel.h>
#include <hel-syscalls.h>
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

	// The shared zero page cannot be made mutable for DMA.
	uintptr_t physical;
	assert(helPointerPhysical(kHelNullHandle, window, &physical) == kHelErrBadPermissions);

	HEL_CHECK(helUnmapMemory(kHelNullHandle, window, kHelPageSize));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, handle));
}))
