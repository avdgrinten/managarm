#include <cassert>

#include <hel.h>
#include <hel-syscalls.h>

#include "testsuite.hpp"

void *const nonCanonicalPtr = reinterpret_cast<void *>(INT64_C(-16384));
void *const illegalPtr = reinterpret_cast<void *>(0xBAD'0000'BEEF);

DEFINE_TEST(nonCanonical, ([] {
	HelError ret = helLog(kHelLogSeverityInfo, static_cast<char *>(nonCanonicalPtr), 4096);
	assert(ret == kHelErrFault);
}))

DEFINE_TEST(helLog_fault, ([] {
	HelError ret = helLog(kHelLogSeverityInfo, static_cast<char *>(illegalPtr), 4096);
	assert(ret == kHelErrFault);
}))

DEFINE_TEST(helGetCredentials_fault, ([] {
	HelError ret = helGetCredentials(kHelThisThread, 0, static_cast<char *>(illegalPtr));
	assert(ret == kHelErrFault);
}))

DEFINE_TEST(helFutexWake_fault, ([] {
	// illegalPtr is unaligned, which helFutexWake() rejects before looking for a mapping.
	auto aligned = reinterpret_cast<int *>(reinterpret_cast<uintptr_t>(illegalPtr) & ~uintptr_t{3});
	HelError ret = helFutexWake(aligned, 1);
	assert(ret == kHelErrFault);
}))

DEFINE_TEST(helFutexWake_unaligned, ([] {
	int words[2] = {};
	auto unaligned = reinterpret_cast<int *>(reinterpret_cast<char *>(words) + 1);
	HelError ret = helFutexWake(unaligned, 1);
	assert(ret == kHelErrIllegalArgs);
}))
