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

async::result<HelError> installIndirection(helix::BorrowedDescriptor indirect, uintptr_t offset,
		helix::BorrowedDescriptor memory, uintptr_t memoryOffset, size_t size) {
	auto result = co_await helix_ng::installMemoryIndirection(indirect, offset,
			memory, memoryOffset, size);
	co_return result.error();
}

async::result<void> testIndirectionRejectsIndirectTargets() {
	HelHandle indirectHandle;
	HEL_CHECK(helCreateIndirectMemory(2 * kHelPageSize, &indirectHandle));
	helix::UniqueDescriptor indirect{indirectHandle};

	HelHandle memoryHandle;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), kHelPageSize, 0, nullptr, &memoryHandle));
	helix::UniqueDescriptor memory{memoryHandle};
	HEL_CHECK(co_await installIndirection(indirect, 0, memory, 0, kHelPageSize));

	// Any of these would let lookups through the indirection recurse back into the indirect object.
	auto err = co_await installIndirection(indirect, kHelPageSize, indirect, 0, kHelPageSize);
	assert(err == kHelErrIllegalArgs);

	HelHandle sliceHandle;
	HEL_CHECK(helCreateSliceView(indirect.getHandle(), 0, kHelPageSize, 0, &sliceHandle));
	helix::UniqueDescriptor slice{sliceHandle};
	err = co_await installIndirection(indirect, kHelPageSize, slice, 0, kHelPageSize);
	assert(err == kHelErrIllegalArgs);

	HelHandle cowHandle;
	HEL_CHECK(helCopyOnWrite(core::getProcessHierarchy(), kHelNullHandle, indirect.getHandle(),
			0, kHelPageSize, &cowHandle));
	helix::UniqueDescriptor cow{cowHandle};
	err = co_await installIndirection(indirect, kHelPageSize, cow, 0, kHelPageSize);
	assert(err == kHelErrIllegalArgs);

	// A copy-on-write view of ordinary memory is still a valid target.
	HelHandle plainCowHandle;
	HEL_CHECK(helCopyOnWrite(core::getProcessHierarchy(), kHelNullHandle, memory.getHandle(),
			0, kHelPageSize, &plainCowHandle));
	helix::UniqueDescriptor plainCow{plainCowHandle};
	HEL_CHECK(co_await installIndirection(indirect, kHelPageSize, plainCow, 0, kHelPageSize));
}

async::result<void> testIndirectionRejectsBadRanges() {
	HelHandle indirectHandle;
	HEL_CHECK(helCreateIndirectMemory(4 * kHelPageSize, &indirectHandle));
	helix::UniqueDescriptor indirect{indirectHandle};

	HelHandle memoryHandle;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), 4 * kHelPageSize, 0, nullptr, &memoryHandle));
	helix::UniqueDescriptor memory{memoryHandle};

	auto err = co_await installIndirection(indirect, 0, memory, 0xFF, kHelPageSize);
	assert(err == kHelErrIllegalArgs);
	err = co_await installIndirection(indirect, 0, memory, 0, kHelPageSize + 1);
	assert(err == kHelErrIllegalArgs);
	err = co_await installIndirection(indirect, 0, memory, -kHelPageSize, 2 * kHelPageSize);
	assert(err == kHelErrOutOfBounds);
	err = co_await installIndirection(indirect, 0, memory, 0, 5 * kHelPageSize);
	assert(err == kHelErrOutOfBounds);
	err = co_await installIndirection(indirect, 0, memory, kHelPageSize, 4 * kHelPageSize);
	assert(err == kHelErrOutOfBounds);
	HEL_CHECK(co_await installIndirection(indirect, 0, memory, kHelPageSize, 3 * kHelPageSize));

	// A slice must not give the indirection access to the view beyond the slice.
	HelHandle sliceHandle;
	HEL_CHECK(helCreateSliceView(memory.getHandle(), kHelPageSize, kHelPageSize, 0, &sliceHandle));
	helix::UniqueDescriptor slice{sliceHandle};
	err = co_await installIndirection(indirect, 3 * kHelPageSize, slice, 0, 2 * kHelPageSize);
	assert(err == kHelErrOutOfBounds);
	err = co_await installIndirection(indirect, 3 * kHelPageSize, slice,
			-2 * kHelPageSize, kHelPageSize);
	assert(err == kHelErrOutOfBounds);
	HEL_CHECK(co_await installIndirection(indirect, 3 * kHelPageSize, slice, 0, kHelPageSize));
}

} // anonymous namespace

DEFINE_TEST(indirectionRejectsIndirectTargets, ([] {
	async::run(testIndirectionRejectsIndirectTargets(), helix::currentDispatcher);
}))

DEFINE_TEST(indirectionRejectsBadRanges, ([] {
	async::run(testIndirectionRejectsBadRanges(), helix::currentDispatcher);
}))
