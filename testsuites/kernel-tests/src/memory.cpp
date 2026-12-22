#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstring>
#include <thread>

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

namespace {

async::result<void> fillPage(helix::BorrowedDescriptor memory, uintptr_t offset, char c) {
	char buffer[0x1000];
	memset(buffer, c, 0x1000);
	auto result = co_await helix_ng::writeMemory(memory, offset, 0x1000, buffer);
	HEL_CHECK(result.error());
}

async::result<void> expectPage(helix::BorrowedDescriptor memory, uintptr_t offset, char c) {
	char buffer[0x1000]{};
	auto result = co_await helix_ng::readMemory(memory, offset, 0x1000, buffer);
	HEL_CHECK(result.error());
	for(size_t i = 0; i < 0x1000; i++)
		assert(buffer[i] == c);
}

async::result<void> expectFault(helix::BorrowedDescriptor memory, uintptr_t offset) {
	char buffer[0x1000];
	auto result = co_await helix_ng::readMemory(memory, offset, 0x1000, buffer);
	assert(result.error() == kHelErrFault);
	(void)result;
}

async::result<HelError> remove(helix::BorrowedDescriptor indirect, uintptr_t offset, size_t size) {
	auto result = co_await helix_ng::removeMemoryIndirection(indirect, offset, size);
	co_return result.error();
}

async::result<void> testIndirectMemory() {
	HelHandle firstHandle, secondHandle, indirectHandle, backingHandle, frontalHandle;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), 0x2000, 0, nullptr, &firstHandle));
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), 0x2000, 0, nullptr, &secondHandle));
	HEL_CHECK(helCreateIndirectMemory(0x10000, &indirectHandle));
	HEL_CHECK(helCreateManagedMemory(core::getProcessHierarchy(), 0x1000, 0,
			&backingHandle, &frontalHandle));
	helix::UniqueDescriptor first{firstHandle};
	helix::UniqueDescriptor second{secondHandle};
	helix::UniqueDescriptor indirect{indirectHandle};
	helix::UniqueDescriptor backing{backingHandle};
	helix::UniqueDescriptor frontal{frontalHandle};

	co_await fillPage(first, 0, 'a');
	co_await fillPage(first, 0x1000, 'b');
	co_await fillPage(second, 0, 'c');
	co_await fillPage(second, 0x1000, 'd');

	// Adjacent indirections at offsets that are not aligned to their sizes.
	HEL_CHECK(co_await installIndirection(indirect, 0x1000, first, 0, 0x2000));
	HEL_CHECK(co_await installIndirection(indirect, 0x3000, second, 0x1000, 0x1000));
	co_await expectPage(indirect, 0x1000, 'a');
	co_await expectPage(indirect, 0x2000, 'b');
	co_await expectPage(indirect, 0x3000, 'd');
	co_await expectFault(indirect, 0);
	co_await expectFault(indirect, 0x4000);

	// Writes through the indirection reach the target memory.
	co_await fillPage(indirect, 0x3000, 'e');
	co_await expectPage(second, 0x1000, 'e');

	assert(co_await installIndirection(indirect, 0x2000, second, 0, 0x2000) == kHelErrAlreadyExists);
	assert(co_await installIndirection(indirect, 0x4800, second, 0, 0x1000) == kHelErrIllegalArgs);
	assert(co_await installIndirection(indirect, 0x4000, second, 0, 0) == kHelErrIllegalArgs);
	assert(co_await installIndirection(indirect, 0xF000, second, 0, 0x2000) == kHelErrOutOfBounds);
	assert(co_await installIndirection(indirect, 0x4000, second, 0x1000, 0x2000) == kHelErrOutOfBounds);
	HEL_CHECK(co_await installIndirection(indirect, 0x4000, frontal, 0, 0x1000));
	assert(co_await remove(indirect, 0x1000, 0x1000) == kHelErrIllegalArgs);

	// Slices delegate to their memory and bound the indirection by their size.
	HelHandle sliceHandle;
	HEL_CHECK(helCreateSliceView(firstHandle, 0x1000, 0x1000, 0, &sliceHandle));
	helix::UniqueDescriptor slice{sliceHandle};
	assert(co_await installIndirection(indirect, 0x5000, slice, 0, 0x2000) == kHelErrOutOfBounds);
	HEL_CHECK(co_await installIndirection(indirect, 0x5000, slice, 0, 0x1000));
	co_await expectPage(indirect, 0x5000, 'b');

	// Removal unmaps the indirection: after reinstalling, the mapping sees the new memory.
	helix::Mapping mapping{indirect, 0x1000, 0x2000, kHelMapProtRead | kHelMapProtWrite};
	auto window = static_cast<volatile char *>(mapping.get());
	assert(window[0] == 'a');
	HEL_CHECK(co_await remove(indirect, 0x1000, 0x2000));
	co_await expectFault(indirect, 0x1000);
	HEL_CHECK(co_await installIndirection(indirect, 0x1000, second, 0, 0x2000));
	assert(window[0] == 'c');
	assert(window[0x1000] == 'e');

	// Evictions of the target reach the mapping: materializing a copy breaks the shared page.
	HelHandle cowHandle;
	HEL_CHECK(helCopyOnWrite(core::getProcessHierarchy(), kHelNullHandle, firstHandle,
			0, 0x1000, &cowHandle));
	helix::UniqueDescriptor cow{cowHandle};
	HEL_CHECK(co_await installIndirection(indirect, 0x6000, cow, 0, 0x1000));
	helix::Mapping cowMapping{indirect, 0x6000, 0x1000, kHelMapProtRead};
	auto cowWindow = static_cast<volatile char *>(cowMapping.get());
	assert(cowWindow[0] == 'a');
	co_await fillPage(cow, 0, 'f');
	assert(cowWindow[0] == 'f');
	co_await expectPage(first, 0, 'a');

	// Dropping the handles destroys the indirect memory while indirections are installed.
}

} // anonymous namespace

DEFINE_TEST(indirectMemory, ([] {
	async::run(testIndirectMemory(), helix::currentDispatcher);
}))

namespace {

async::result<void> testCopyOnWriteInvalidateAndResize() {
	uint32_t flags = kHelMapProtRead | kHelMapProtWrite;
	auto flat = [] (helix::Mapping &mapping) { return static_cast<volatile char *>(mapping.get()); };

	HelHandle sourceHandle;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), 3 * kHelPageSize, 0, nullptr, &sourceHandle));
	helix::UniqueDescriptor source{sourceHandle};
	{
		helix::Mapping mapping{source, 0, 3 * kHelPageSize};
		for(size_t i = 0; i < 3; i++)
			flat(mapping)[i * kHelPageSize] = 'a' + i;
	}

	HelHandle parentHandle;
	HEL_CHECK(helCopyOnWrite(core::getProcessHierarchy(), kHelNullHandle, source.getHandle(),
			0, 2 * kHelPageSize, &parentHandle));
	helix::UniqueDescriptor parent{parentHandle};
	helix::Mapping parentMapping{parent, 0, 3 * kHelPageSize, flags | kHelMapBeyondEnd};
	auto parentWindow = flat(parentMapping);
	parentWindow[0] = 'x';
	parentWindow[kHelPageSize] = 'x';

	auto forkResult = co_await helix_ng::forkMemory(
			helix::BorrowedDescriptor{core::getProcessHierarchy()}, parent);
	HEL_CHECK(forkResult.error());
	auto child = forkResult.descriptor();
	helix::Mapping childMapping{child, 0, 2 * kHelPageSize, flags};
	auto childWindow = flat(childMapping);
	childWindow[0] = 'y';

	auto invalidate = [] (helix::BorrowedDescriptor memory, uintptr_t offset, size_t size,
			uint32_t flags = kHelInvalidateNoWriteback) -> async::result<HelError> {
		auto result = co_await helix_ng::invalidateMemory(memory, offset, size, flags);
		co_return result.error();
	};
	assert(co_await invalidate(child, 0, kHelPageSize, 0) == kHelErrIllegalArgs);
	assert(co_await invalidate(child, 0, 3 * kHelPageSize) == kHelErrBufferTooSmall);

	// Discard a page that the child owns.
	HEL_CHECK(co_await invalidate(child, 0, kHelPageSize));
	assert(childWindow[0] == 'a');
	assert(childWindow[kHelPageSize] == 'x');
	assert(parentWindow[0] == 'x');

	// Discard a page that is shared due to the fork.
	HEL_CHECK(co_await invalidate(parent, kHelPageSize, kHelPageSize));
	assert(parentWindow[kHelPageSize] == 'b');
	assert(childWindow[kHelPageSize] == 'x');
	parentWindow[kHelPageSize] = 'z';
	assert(parentWindow[kHelPageSize] == 'z');

	{
		helix::LockMemoryView lockMemory;
		auto &&submit = helix::submitLockMemoryView(parent, &lockMemory, 0, kHelPageSize,
				helix::Dispatcher::global());
		co_await submit.async_wait();
		HEL_CHECK(lockMemory.error());
		auto lock = lockMemory.descriptor();
		assert(co_await invalidate(parent, 0, 2 * kHelPageSize) == kHelErrIllegalState);
		assert(parentWindow[0] == 'x');
	}
	HEL_CHECK(co_await invalidate(parent, 0, 2 * kHelPageSize));
	assert(parentWindow[0] == 'a');
	assert(parentWindow[kHelPageSize] == 'b');

	// Growing exposes more of the source.
	parentWindow[0] = 'x';
	auto growResult = co_await helix_ng::resizeMemory(parent, 3 * kHelPageSize);
	HEL_CHECK(growResult.error());
	assert(parentWindow[0] == 'x');
	assert(parentWindow[2 * kHelPageSize] == 'c');
	parentWindow[2 * kHelPageSize] = 'w';
	assert(parentWindow[2 * kHelPageSize] == 'w');

	auto shrinkResult = co_await helix_ng::resizeMemory(parent, kHelPageSize);
	assert(shrinkResult.error() == kHelErrIllegalArgs);
}

} // anonymous namespace

DEFINE_TEST(copyOnWriteInvalidateAndResize, ([] {
	async::run(testCopyOnWriteInvalidateAndResize(), helix::currentDispatcher);
}))

namespace {

// Uses more pages than the kernel discards at once.
async::result<void> testCopyOnWriteInvalidateMany() {
	constexpr size_t numPages = 1200;
	constexpr size_t lockedPage = 700;

	HelHandle sourceHandle;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), numPages * kHelPageSize, 0, nullptr, &sourceHandle));
	helix::UniqueDescriptor source{sourceHandle};
	HelHandle parentHandle;
	HEL_CHECK(helCopyOnWrite(core::getProcessHierarchy(), kHelNullHandle, source.getHandle(),
			0, numPages * kHelPageSize, &parentHandle));
	helix::UniqueDescriptor parent{parentHandle};
	helix::Mapping parentMapping{parent, 0, numPages * kHelPageSize};
	auto parentWindow = static_cast<volatile char *>(parentMapping.get());
	for(size_t i = 0; i < numPages; i++)
		parentWindow[i * kHelPageSize] = 'x';

	auto forkResult = co_await helix_ng::forkMemory(
			helix::BorrowedDescriptor{core::getProcessHierarchy()}, parent);
	HEL_CHECK(forkResult.error());
	auto child = forkResult.descriptor();
	helix::Mapping childMapping{child, 0, numPages * kHelPageSize};
	auto childWindow = static_cast<volatile char *>(childMapping.get());

	// Mix pages that are owned by the parent with pages that are shared.
	for(size_t i = 0; i < numPages; i += 3)
		parentWindow[i * kHelPageSize] = 'x';

	{
		helix::LockMemoryView lockMemory;
		auto &&submit = helix::submitLockMemoryView(parent, &lockMemory,
				lockedPage * kHelPageSize, kHelPageSize, helix::Dispatcher::global());
		co_await submit.async_wait();
		HEL_CHECK(lockMemory.error());
		auto lock = lockMemory.descriptor();

		auto result = co_await helix_ng::invalidateMemory(parent, 0, numPages * kHelPageSize,
				kHelInvalidateNoWriteback);
		assert(result.error() == kHelErrIllegalState);
		for(size_t i = 0; i < numPages; i++)
			assert(parentWindow[i * kHelPageSize] == (i < lockedPage ? 0 : 'x'));
	}

	auto result = co_await helix_ng::invalidateMemory(parent, 0, numPages * kHelPageSize,
			kHelInvalidateNoWriteback);
	HEL_CHECK(result.error());
	for(size_t i = 0; i < numPages; i++) {
		assert(!parentWindow[i * kHelPageSize]);
		assert(childWindow[i * kHelPageSize] == 'x');
	}
}

} // anonymous namespace

DEFINE_TEST(copyOnWriteInvalidateMany, ([] {
	async::run(testCopyOnWriteInvalidateMany(), helix::currentDispatcher);
}))

// Discards pages while another thread faults them in.
DEFINE_TEST(copyOnWriteInvalidateRace, ([] {
	constexpr size_t numPages = 16;

	HelHandle sourceHandle;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), numPages * kHelPageSize, 0, nullptr, &sourceHandle));
	helix::UniqueDescriptor source{sourceHandle};
	HelHandle copyHandle;
	HEL_CHECK(helCopyOnWrite(core::getProcessHierarchy(), kHelNullHandle, source.getHandle(),
			0, numPages * kHelPageSize, &copyHandle));
	helix::UniqueDescriptor copy{copyHandle};
	helix::Mapping mapping{copy, 0, numPages * kHelPageSize};
	auto window = static_cast<volatile char *>(mapping.get());

	std::atomic<bool> stop{false};
	std::thread writer{[&] {
		while(!stop.load(std::memory_order_relaxed)) {
			for(size_t i = 0; i < numPages; i++) {
				window[i * kHelPageSize] = 'x';
				auto value = window[i * kHelPageSize];
				assert(!value || value == 'x');
			}
		}
	}};
	for(int i = 0; i < 2000; i++) {
		auto result = async::run(helix_ng::invalidateMemory(copy, 0, numPages * kHelPageSize,
				kHelInvalidateNoWriteback), helix::currentDispatcher);
		HEL_CHECK(result.error());
	}
	stop.store(true, std::memory_order_relaxed);
	writer.join();

	auto result = async::run(helix_ng::invalidateMemory(copy, 0, numPages * kHelPageSize,
			kHelInvalidateNoWriteback), helix::currentDispatcher);
	HEL_CHECK(result.error());
	for(size_t i = 0; i < numPages; i++)
		assert(!window[i * kHelPageSize]);
}))

// Writes to memory through an address space while the memory is unmapped.
DEFINE_TEST(writeMemoryUnmapRace, ([] {
	HelHandle sourceHandle;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), kHelPageSize, 0, nullptr, &sourceHandle));
	helix::UniqueDescriptor source{sourceHandle};
	HelHandle copyHandle;
	HEL_CHECK(helCopyOnWrite(core::getProcessHierarchy(), kHelNullHandle, source.getHandle(),
			0, kHelPageSize, &copyHandle));
	helix::UniqueDescriptor copy{copyHandle};

	// Use a separate address space since the test process maps memory concurrently.
	HelHandle spaceHandle;
	HEL_CHECK(helCreateSpace(&spaceHandle));
	helix::UniqueDescriptor space{spaceHandle};
	auto address = reinterpret_cast<void *>(uintptr_t{0x1000'0000});

	std::atomic<bool> stop{false};
	std::atomic<size_t> numWritten{0};
	std::thread writer{[&] {
		std::byte buffer[kHelPageSize];
		memset(buffer, 0xA5, kHelPageSize);
		while(!stop.load(std::memory_order_relaxed)) {
			auto result = async::run(helix_ng::writeMemory(space,
					reinterpret_cast<uintptr_t>(address), kHelPageSize, buffer),
					helix::currentDispatcher);
			if(result.error() == kHelErrNone) {
				numWritten.fetch_add(1, std::memory_order_relaxed);
			}else{
				assert(result.error() == kHelErrFault);
			}
		}
	}};

	helix::Mapping observer{copy, 0, kHelPageSize};
	auto window = static_cast<volatile char *>(observer.get());
	for(int i = 0; i < 2000; i++) {
		auto numBefore = numWritten.load(std::memory_order_relaxed);
		void *pointer;
		HEL_CHECK(helMapMemory(copy.getHandle(), space.getHandle(), address, 0, kHelPageSize,
				kHelMapProtRead | kHelMapProtWrite | kHelMapFixed, &pointer));
		// Unmap while the writer is likely to start its next write.
		while(numWritten.load(std::memory_order_relaxed) == numBefore)
			std::this_thread::yield();
		HEL_CHECK(helUnmapMemory(space.getHandle(), address, kHelPageSize));

		// The memory must not change after it was unmapped.
		auto result = async::run(helix_ng::invalidateMemory(copy, 0, kHelPageSize,
				kHelInvalidateNoWriteback), helix::currentDispatcher);
		HEL_CHECK(result.error());
		for(int j = 0; j < 100; j++) {
			for(size_t k = 0; k < kHelPageSize; k += 128)
				assert(!window[k]);
		}
	}
	stop.store(true, std::memory_order_relaxed);
	writer.join();
}))
