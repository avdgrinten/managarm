#include <cassert>
#include <cstddef>

#include <async/result.hpp>
#include <helix/ipc.hpp>

#include <core/process-data.hpp>
#include <hel.h>
#include <hel-syscalls.h>

#include "testsuite.hpp"

namespace {

// helLog() reads user memory through the kernel and reports kHelErrFault on inaccessible
// pages, letting us probe access without faulting the test itself.

async::result<void> testProtectProtNone() {
	HelHandle handle;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), kHelPageSize, 0, nullptr, &handle));
	void *window;
	HEL_CHECK(helMapMemory(handle, kHelNullHandle, nullptr, 0, kHelPageSize,
			kHelMapProtRead | kHelMapProtWrite, &window));

	// Touch the page so that it is actually present before we drop access.
	auto p = reinterpret_cast<volatile std::byte *>(window);
	p[0] = static_cast<std::byte>(42);
	assert(p[0] == static_cast<std::byte>(42));

	// Drop all access; the previously present page must become inaccessible.
	helix::ProtectMemory dropProtect;
	auto &&dropSubmit = helix::submitProtectMemory(helix::BorrowedDescriptor{kHelNullHandle},
			&dropProtect, window, kHelPageSize, 0, helix::Dispatcher::global());
	co_await dropSubmit.async_wait();
	HEL_CHECK(dropProtect.error());

	assert(helLog(kHelLogSeverityInfo, static_cast<char *>(window), kHelPageSize) == kHelErrFault);

	// Restoring access faults the page back in on demand.
	helix::ProtectMemory restoreProtect;
	auto &&restoreSubmit = helix::submitProtectMemory(helix::BorrowedDescriptor{kHelNullHandle},
			&restoreProtect, window, kHelPageSize, kHelMapProtRead | kHelMapProtWrite,
			helix::Dispatcher::global());
	co_await restoreSubmit.async_wait();
	HEL_CHECK(restoreProtect.error());

	p[0] = static_cast<std::byte>(43);
	assert(p[0] == static_cast<std::byte>(43));

	HEL_CHECK(helUnmapMemory(kHelNullHandle, window, kHelPageSize));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, handle));
}

async::result<HelError> protectRange(void *pointer, size_t length, uint32_t flags) {
	helix::ProtectMemory protect;
	auto &&submit = helix::submitProtectMemory(helix::BorrowedDescriptor{kHelNullHandle},
			&protect, pointer, length, flags, helix::Dispatcher::global());
	co_await submit.async_wait();
	co_return protect.error();
}

async::result<void> testProtectUnalignedRange() {
	HelHandle handle;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), 2 * kHelPageSize, 0, nullptr, &handle));
	void *window;
	HEL_CHECK(helMapMemory(handle, kHelNullHandle, nullptr, 0, 2 * kHelPageSize,
			kHelMapProtRead | kHelMapProtWrite, &window));

	auto p = reinterpret_cast<volatile std::byte *>(window);
	p[0] = static_cast<std::byte>(42);
	p[kHelPageSize] = static_cast<std::byte>(21);

	auto bytes = static_cast<char *>(window);
	assert(co_await protectRange(window, kHelPageSize + 0xFB, kHelMapProtRead)
			== kHelErrIllegalArgs);
	assert(co_await protectRange(bytes + 1, kHelPageSize, kHelMapProtRead)
			== kHelErrIllegalArgs);
	assert(co_await protectRange(bytes + 1, 0, kHelMapProtRead) == kHelErrIllegalArgs);
	assert(co_await protectRange(window, ~size_t(kHelPageSize - 1), kHelMapProtRead)
			== kHelErrIllegalArgs);
	HEL_CHECK(co_await protectRange(window, 0, kHelMapProtRead));

	// The rejected requests must not have touched the mapping or its permissions.
	p[0] = static_cast<std::byte>(43);
	p[kHelPageSize] = static_cast<std::byte>(22);
	assert(p[0] == static_cast<std::byte>(43));
	assert(p[kHelPageSize] == static_cast<std::byte>(22));

	HEL_CHECK(helUnmapMemory(kHelNullHandle, window, 2 * kHelPageSize));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, handle));
}

} // anonymous namespace

DEFINE_TEST(mapProtNone, ([] {
	HelHandle handle;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), kHelPageSize, 0, nullptr, &handle));
	void *window;
	HEL_CHECK(helMapMemory(handle, kHelNullHandle, nullptr, 0, kHelPageSize, 0, &window));

	// A mapping without any access permits no access at all.
	assert(helLog(kHelLogSeverityInfo, static_cast<char *>(window), kHelPageSize) == kHelErrFault);

	HEL_CHECK(helUnmapMemory(kHelNullHandle, window, kHelPageSize));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, handle));
}))

DEFINE_TEST(protectProtNone, ([] {
	async::run(testProtectProtNone(), helix::currentDispatcher);
}))

DEFINE_TEST(protectUnalignedRange, ([] {
	async::run(testProtectUnalignedRange(), helix::currentDispatcher);
}))
