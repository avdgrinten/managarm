#include <cassert>
#include <cstring>

#include <hel.h>
#include <hel-syscalls.h>

#include "testsuite.hpp"

DEFINE_TEST(laneWithoutCredentials, ([] {
	HelHandle lane1, lane2;
	HEL_CHECK(helCreateStream(&lane1, &lane2, 0));

	char creds[16];
	assert(helGetCredentials(lane1, 0, creds) == kHelErrIllegalObject);
	assert(helGetCredentials(lane2, 0, creds) == kHelErrIllegalObject);

	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, lane1));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, lane2));
}))

DEFINE_TEST(laneWithCredentials, ([] {
	HelHandle lane1, lane2;
	HEL_CHECK(helCreateStream(&lane1, &lane2, 1));

	char creds1[16], creds2[16];
	HEL_CHECK(helGetCredentials(lane1, 0, creds1));
	HEL_CHECK(helGetCredentials(lane2, 0, creds2));
	assert(!memcmp(creds1, creds2, 16));

	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, lane1));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, lane2));
}))
