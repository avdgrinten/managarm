#include <atomic>
#include <cassert>
#include <vector>

#include <async/result.hpp>
#include <core/process-data.hpp>
#include <hel.h>
#include <hel-syscalls.h>
#include <helix/ipc.hpp>

#include "testsuite.hpp"

// Fills a universe such that the kernel has to extend its handle table up to the limit.
DEFINE_TEST(exhaustHandleSlots, ([] {
	HelHandle event;
	HEL_CHECK(helCreateOneshotEvent(&event));

	// A separate universe is filled such that later tests can still obtain handles.
	HelHandle universe;
	HEL_CHECK(helCreateUniverse(&universe));

	std::vector<HelHandle> handles;
	while(true) {
		HelHandle handle;
		auto error = helTransferDescriptor(event, universe,
				kHelTransferDescriptorOut, kHelRightsMax, kHelRightNull, &handle);
		if(error == kHelErrNoHandleSlots)
			break;
		HEL_CHECK(error);
		handles.push_back(handle);
	}
	assert(!handles.empty());

	// Transferring a descriptor back looks it up in the filled universe.
	auto checkLookup = [&] (HelHandle handle) {
		HelHandle local;
		HEL_CHECK(helTransferDescriptor(handle, universe,
				kHelTransferDescriptorIn, kHelRightsMax, kHelRightNull, &local));
		HEL_CHECK(helCloseDescriptor(kHelThisUniverse, local));
	};
	for(size_t i = 0; i < handles.size(); i += 1000)
		checkLookup(handles[i]);
	checkLookup(handles.back());

	for(auto handle : handles)
		HEL_CHECK(helCloseDescriptor(universe, handle));
	assert(helCloseDescriptor(universe, handles.back()) == kHelErrNoDescriptor);

	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, universe));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, event));
}))

namespace {

helix::UniqueDescriptor createUniverse() {
	HelHandle handle;
	HEL_CHECK(helCreateUniverse(&handle));
	return helix::UniqueDescriptor{handle};
}

// Entry point of threads that run until they are terminated.
// Such a thread has no TCB, so this function must not access thread-local storage.
[[gnu::no_stack_protector, noreturn]] void yieldForever() {
	while(true)
		helYield();
}

alignas(16) char yieldStack[0x4000];

// On x86_64, functions expect that their caller pushed a return address.
#if defined(__x86_64__)
constexpr size_t yieldStackBias = 8;
#else
constexpr size_t yieldStackBias = 0;
#endif

std::atomic<bool> deadUniverseClosed;
std::atomic<HelError> deadUniverseError{kHelErrNone};

// Like yieldForever(), this function must not access thread-local storage.
[[gnu::no_stack_protector, noreturn]] void attachInDeadUniverse() {
	while(!deadUniverseClosed.load(std::memory_order_acquire))
		helYield();
	HelHandle lane1, lane2;
	deadUniverseError.store(helCreateStream(&lane1, &lane2, 0), std::memory_order_release);
	while(true)
		helYield();
}

alignas(16) char deadUniverseStack[0x4000];

async::result<void> testUniverseClosesItsDescriptors() {
	auto universe = createUniverse();

	HelHandle rawThread;
	HEL_CHECK(helCreateThread(core::getProcessHierarchy(), universe.getHandle(), kHelNullHandle,
			reinterpret_cast<void *>(&yieldForever),
			yieldStack + sizeof(yieldStack) - yieldStackBias, 0, &rawThread));
	helix::UniqueDescriptor thread{rawThread};

	// A thread does not keep its own universe open, so the universe may hold the thread.
	HelHandle remoteThread;
	HEL_CHECK(helTransferDescriptor(thread.getHandle(), universe.getHandle(),
			kHelTransferDescriptorOut, kHelRightsMax, 0, &remoteThread));

	helix::Observe observe;
	auto &&submit = helix::submitObserve(thread, &observe, helix::Dispatcher::global());
	// The kernel only resolves the thread handle when it processes the submission.
	// Submissions are processed in order, so the handle can be closed once the nop completes.
	co_await helix_ng::asyncNop();

	// From now on, only the descriptor in the universe keeps the thread running.
	thread = helix::UniqueDescriptor{};
	// Closing the universe closes that descriptor and thus terminates the thread.
	universe = helix::UniqueDescriptor{};

	co_await submit.async_wait();
	assert(observe.error() == kHelErrThreadTerminated);
}

} // anonymous namespace

DEFINE_TEST(universeIntoItself, ([] {
	auto universe = createUniverse();

	HelHandle remote;
	assert(helTransferDescriptor(universe.getHandle(), universe.getHandle(),
			kHelTransferDescriptorOut, kHelRightsMax, 0, &remote) == kHelErrRankViolation);
}))

DEFINE_TEST(universeIntoSibling, ([] {
	auto universe1 = createUniverse();
	auto universe2 = createUniverse();

	// Both universes have the same depth.
	HelHandle remote;
	assert(helTransferDescriptor(universe1.getHandle(), universe2.getHandle(),
			kHelTransferDescriptorOut, kHelRightsMax, 0, &remote) == kHelErrRankViolation);
	assert(helTransferDescriptor(universe2.getHandle(), universe1.getHandle(),
			kHelTransferDescriptorOut, kHelRightsMax, 0, &remote) == kHelErrRankViolation);
}))

DEFINE_TEST(universeIntoCreator, ([] {
	auto universe = createUniverse();

	// The universe of this thread has a lower depth than the new universe.
	HelHandle rawDuplicate;
	HEL_CHECK(helTransferDescriptor(universe.getHandle(), kHelThisUniverse,
			kHelTransferDescriptorOut, kHelRightsMax, 0, &rawDuplicate));
	helix::UniqueDescriptor duplicate{rawDuplicate};

	// The duplicate keeps the universe open.
	universe = helix::UniqueDescriptor{};

	HelHandle lane1, lane2;
	HEL_CHECK(helCreateStream(&lane1, &lane2, 0));
	HelHandle remote;
	HEL_CHECK(helTransferDescriptor(lane1, duplicate.getHandle(),
			kHelTransferDescriptorOut, kHelRightsMax, 0, &remote));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, lane1));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, lane2));
}))

DEFINE_TEST(universeClosesItsDescriptors, ([] {
	async::run(testUniverseClosesItsDescriptors(), helix::currentDispatcher);
}))

DEFINE_TEST(universeDeadForItsThreads, ([] {
	auto universe = createUniverse();

	HelHandle rawThread;
	HEL_CHECK(helCreateThread(core::getProcessHierarchy(), universe.getHandle(), kHelNullHandle,
			reinterpret_cast<void *>(&attachInDeadUniverse),
			deadUniverseStack + sizeof(deadUniverseStack) - yieldStackBias, 0, &rawThread));
	helix::UniqueDescriptor thread{rawThread};

	// The thread does not keep its universe open.
	universe = helix::UniqueDescriptor{};
	deadUniverseClosed.store(true, std::memory_order_release);

	HelError error;
	while((error = deadUniverseError.load(std::memory_order_acquire)) == kHelErrNone)
		helYield();
	assert(error == kHelErrDeadUniverse);
}))
