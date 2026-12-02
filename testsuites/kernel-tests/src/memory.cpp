#include <cassert>
#include <cstddef>

#include <async/algorithm.hpp>
#include <async/result.hpp>
#include <core/process-data.hpp>
#include <helix/ipc.hpp>
#include <helix/memory.hpp>

#include "testsuite.hpp"

namespace {

// Processes an exact number of notifications.
async::result<void> handleManageRequests(helix::BorrowedDescriptor backingMemory, int count) {
	std::byte buffer[kHelPageSize]{};

	for(int i = 0; i < count; i++) {
		helix::ManageMemory manage;
		auto submit = helix::submitManageMemory(backingMemory, &manage,
				helix::Dispatcher::global());
		co_await submit.async_wait();
		HEL_CHECK(manage.error());
		if(manage.type() == kHelManageInitialize) {
			auto result = co_await helix_ng::writeMemory(backingMemory, manage.offset(), kHelPageSize, buffer);
			HEL_CHECK(result.error());
			HEL_CHECK(helUpdateMemory(backingMemory.getHandle(), kHelManageInitialize,
					manage.offset(), manage.length()));
		} else {
			assert(manage.type() == kHelManageWriteback);
			HEL_CHECK(helUpdateMemory(backingMemory.getHandle(), kHelManageWriteback,
					manage.offset(), manage.length()));
		}
	}
}

async::result<void> testWritebackFence() {
	constexpr size_t memorySize = size_t{1} << 40;
	constexpr size_t pageOffset = memorySize / 2;
	HelHandle backingHandle, frontalHandle;
	HEL_CHECK(helCreateManagedMemory(core::getProcessHierarchy(), memorySize, 0,
			&backingHandle, &frontalHandle));
	helix::UniqueDescriptor backingMemory{backingHandle};
	helix::UniqueDescriptor frontalMemory{frontalHandle};

	// An entirely absent range must not scan every possible page.
	auto emptyFence = co_await helix_ng::writebackFence(backingMemory, 0, memorySize);
	HEL_CHECK(emptyFence.error());

	// Pin an initialized page so mapped stores need no synchronous page service.
	helix::LockMemoryView lockMemory;
	co_await async::when_all(
		handleManageRequests(backingMemory, 1),
		async::lambda([&]() -> async::result<void> {
			auto submit = helix::submitLockMemoryView(frontalMemory, &lockMemory,
					pageOffset, kHelPageSize, helix::Dispatcher::global());
			co_await submit.async_wait();
			HEL_CHECK(lockMemory.error());
		})()
	);
	auto lock = lockMemory.descriptor();
	helix::Mapping first{frontalMemory, pageOffset, kHelPageSize, kHelMapProtRead | kHelMapProtWrite};
	helix::Mapping second{frontalMemory, pageOffset, kHelPageSize, kHelMapProtRead | kHelMapProtWrite};

	// No writeMemory() or synchronizeSpace(): only the mapping's PTE is dirty.
	// Repeat through another alias to check that the fence collects all mappings
	// and that stores after the first shootdown are picked up again.
	for(auto mapping : {first.get(), second.get()}) {
		auto expected = mapping == first.get() ? std::byte{42} : std::byte{43};
		*static_cast<volatile std::byte *>(mapping) = expected;
		bool writtenBack = false;
		co_await async::when_all(
			async::lambda([&]() -> async::result<void> {
				helix::ManageMemory manage;
				auto submit = helix::submitManageMemory(backingMemory, &manage,
						helix::Dispatcher::global());
				co_await submit.async_wait();
				HEL_CHECK(manage.error());
				assert(manage.type() == kHelManageWriteback);
				assert(manage.offset() == pageOffset && manage.length() == kHelPageSize);
				std::byte data;
				auto read = co_await helix_ng::readMemory(backingMemory, pageOffset, 1, &data);
				HEL_CHECK(read.error());
				assert(data == expected);
				writtenBack = true;
				HEL_CHECK(helUpdateMemory(backingMemory.getHandle(), kHelManageWriteback,
						manage.offset(), manage.length()));
			})(),
			async::lambda([&]() -> async::result<void> {
				auto result = co_await helix_ng::writebackFence(backingMemory, 0, memorySize);
				HEL_CHECK(result.error());
				assert(writtenBack);
			})()
		);
	}

	// The existing page at the exclusive end must be outside this empty range.
	auto prefixFence = co_await helix_ng::writebackFence(backingMemory, 0, pageOffset);
	HEL_CHECK(prefixFence.error());

	// A clean range needs no further writeback notification.
	auto result = co_await helix_ng::writebackFence(backingMemory, 0, memorySize);
	HEL_CHECK(result.error());
}

} // anonymous namespace

DEFINE_TEST(writebackFence, ([] {
	async::run(testWritebackFence(), helix::currentDispatcher);
}))

namespace {

async::result<void> testInvalidateRange() {
	HelHandle backingHandle, frontalHandle;
	HEL_CHECK(helCreateManagedMemory(core::getProcessHierarchy(), kHelPageSize, 0, &backingHandle, &frontalHandle));
	helix::UniqueDescriptor backingMemory{backingHandle};
	helix::UniqueDescriptor frontalMemory{frontalHandle};

	std::byte buffer[kHelPageSize]{};

	// Trigger initialization, then writeback.
	co_await async::when_all(
		handleManageRequests(backingMemory, 2),
		async::lambda([&]() -> async::result<void> {
			auto result = co_await helix_ng::writeMemory(frontalMemory, 0, kHelPageSize, buffer);
			HEL_CHECK(result.error());
			co_return;
		})()
	);

	auto invalidateResult = co_await helix_ng::invalidateMemory(backingMemory, 0, kHelPageSize);
	HEL_CHECK(invalidateResult.error());

	// A subsequent write to the frontal memory must trigger initialization again.
	co_await async::when_all(
		handleManageRequests(backingMemory, 2),
		async::lambda([&]() -> async::result<void> {
			auto result = co_await helix_ng::writeMemory(frontalMemory, 0, kHelPageSize, buffer);
			HEL_CHECK(result.error());
			co_return;
		})()
	);
}

} // anonymous namespace

DEFINE_TEST(invalidateRange, ([] {
	async::run(testInvalidateRange(), helix::currentDispatcher);
}))

namespace {

// Handles a single writeback request for the first page and checks the data that is written back.
async::result<void> expectWriteback(helix::BorrowedDescriptor backingMemory, std::byte expected) {
	helix::ManageMemory manage;
	auto submit = helix::submitManageMemory(backingMemory, &manage,
			helix::Dispatcher::global());
	co_await submit.async_wait();
	HEL_CHECK(manage.error());
	assert(manage.type() == kHelManageWriteback);
	assert(manage.offset() == 0 && manage.length() == kHelPageSize);
	std::byte data;
	auto read = co_await helix_ng::readMemory(backingMemory, 0, 1, &data);
	HEL_CHECK(read.error());
	assert(data == expected);
	HEL_CHECK(helUpdateMemory(backingMemory.getHandle(), kHelManageWriteback,
			manage.offset(), manage.length()));
}

async::result<void> lockFirstPage(helix::BorrowedDescriptor memory, helix::LockMemoryView *lockMemory) {
	auto submit = helix::submitLockMemoryView(memory, lockMemory,
			0, kHelPageSize, helix::Dispatcher::global());
	co_await submit.async_wait();
	HEL_CHECK(lockMemory->error());
}

// helGetCredentials() writes user memory through the kernel and reports kHelErrFault if the
// store faults, letting us probe write access without faulting the test itself.
HelError probeWrite(void *pointer) {
	return helGetCredentials(kHelThisThread, 0, static_cast<char *>(pointer));
}

async::result<void> testWriteProtectMemory() {
	HelHandle backingHandle, frontalHandle;
	HEL_CHECK(helCreateManagedMemory(core::getProcessHierarchy(), 2 * kHelPageSize, 0,
			&backingHandle, &frontalHandle));
	helix::UniqueDescriptor backingMemory{backingHandle};
	helix::UniqueDescriptor frontalMemory{frontalHandle};

	// Only the backing view can change the write protection.
	auto frontalProtect = co_await helix_ng::writeProtectMemory(frontalMemory, 0);
	assert(frontalProtect.error() == kHelErrUnsupportedOperation);

	// Pin the initialized first page so that faults on it need no page service.
	helix::LockMemoryView lockMemory;
	co_await async::when_all(
		handleManageRequests(backingMemory, 1),
		lockFirstPage(frontalMemory, &lockMemory)
	);
	auto lock = lockMemory.descriptor();

	// The first mapping has a writable (and dirty) PTE when the write protection is established,
	// the second mapping has no PTE at all.
	helix::Mapping first{frontalMemory, 0, kHelPageSize, kHelMapProtRead | kHelMapProtWrite};
	helix::Mapping second{frontalMemory, 0, kHelPageSize, kHelMapProtRead | kHelMapProtWrite};
	auto p = static_cast<volatile std::byte *>(first.get());
	p[0] = std::byte{42};

	auto protect = co_await helix_ng::writeProtectMemory(backingMemory, 0);
	HEL_CHECK(protect.error());

	// Reads still work, both through the mappings and through the view.
	assert(p[0] == std::byte{42});
	std::byte data{};
	auto read = co_await helix_ng::readMemory(frontalMemory, 0, 1, &data);
	HEL_CHECK(read.error());
	assert(data == std::byte{42});

	// Writes are refused, both through the mappings and through the view.
	assert(probeWrite(first.get()) == kHelErrFault);
	assert(probeWrite(second.get()) == kHelErrFault);
	std::byte value{43};
	auto write = co_await helix_ng::writeMemory(frontalMemory, 0, 1, &value);
	assert(write.error() == kHelErrBadPermissions);
	assert(p[0] == std::byte{42});

	// Private copies of the write-protected memory stay writable.
	{
		HelHandle copyHandle;
		HEL_CHECK(helCopyOnWrite(core::getProcessHierarchy(), kHelNullHandle,
				frontalMemory.getHandle(), 0, kHelPageSize, &copyHandle));
		helix::UniqueDescriptor copyMemory{copyHandle};
		helix::Mapping copy{copyMemory, 0, kHelPageSize, kHelMapProtRead | kHelMapProtWrite};
		auto q = static_cast<volatile std::byte *>(copy.get());
		assert(q[0] == std::byte{42});
		q[0] = std::byte{43};
		assert(q[0] == std::byte{43});
		assert(p[0] == std::byte{42});
	}

	// Locking does not require mutable pages.
	helix::LockMemoryView protectedLockMemory;
	co_await lockFirstPage(frontalMemory, &protectedLockMemory);
	auto protectedLock = protectedLockMemory.descriptor();

	// Establishing the write protection must have collected the dirty PTE.
	co_await async::when_all(
		expectWriteback(backingMemory, std::byte{42}),
		async::lambda([&]() -> async::result<void> {
			auto result = co_await helix_ng::writebackFence(backingMemory, 0, 2 * kHelPageSize);
			HEL_CHECK(result.error());
		})()
	);

	// The backing view stays writable such that pages can still be initialized.
	co_await async::when_all(
		handleManageRequests(backingMemory, 1),
		async::lambda([&]() -> async::result<void> {
			auto result = co_await helix_ng::readMemory(frontalMemory, kHelPageSize, 1, &data);
			HEL_CHECK(result.error());
		})()
	);

	// None of the accesses above dirtied a page: this would wait for a writeback request.
	auto cleanFence = co_await helix_ng::writebackFence(backingMemory, 0, 2 * kHelPageSize);
	HEL_CHECK(cleanFence.error());

	// Lifting the write protection lets the existing mappings fault in writable pages again.
	auto lift = co_await helix_ng::writeProtectMemory(backingMemory, kHelWriteProtectLift);
	HEL_CHECK(lift.error());
	p[0] = std::byte{44};
	assert(p[0] == std::byte{44});

	co_await async::when_all(
		expectWriteback(backingMemory, std::byte{44}),
		async::lambda([&]() -> async::result<void> {
			auto result = co_await helix_ng::writebackFence(backingMemory, 0, 2 * kHelPageSize);
			HEL_CHECK(result.error());
		})()
	);

	// Writes through the view work again as well.
	value = std::byte{45};
	auto liftedWrite = co_await helix_ng::writeMemory(frontalMemory, 0, 1, &value);
	HEL_CHECK(liftedWrite.error());
	assert(p[0] == std::byte{45});

	co_await async::when_all(
		expectWriteback(backingMemory, std::byte{45}),
		async::lambda([&]() -> async::result<void> {
			auto result = co_await helix_ng::writebackFence(backingMemory, 0, 2 * kHelPageSize);
			HEL_CHECK(result.error());
		})()
	);
}

} // anonymous namespace

DEFINE_TEST(writeProtectMemory, ([] {
	async::run(testWriteProtectMemory(), helix::currentDispatcher);
}))
