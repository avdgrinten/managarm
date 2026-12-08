#include <cassert>
#include <vector>

#include <hel.h>
#include <hel-syscalls.h>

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
