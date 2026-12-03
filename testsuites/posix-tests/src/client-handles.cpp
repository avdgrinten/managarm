#include <assert.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>

#include <hel.h>
#include <hel-syscalls.h>
#include <protocols/posix/data.hpp>
#include <protocols/posix/supercalls.hpp>

#include "testsuite.hpp"

// These tests check posix's file tables for clone() with only one of CLONE_VM and CLONE_FILES.

namespace {

posix::ManagarmProcessData getProcessData() {
	posix::ManagarmProcessData data;
	HEL_CHECK(helSyscall2(kHelCallSuper + posix::superGetProcessData,
			reinterpret_cast<HelWord>(&data), sizeof(posix::ManagarmProcessData)));
	return data;
}

// --------------------------------------------------------------------------------------
// Helpers for clone() without CLONE_THREAD.
// The new thread has no TLS. Hence, it must not call into libc or use a stack protector.
// --------------------------------------------------------------------------------------

#define NO_TLS __attribute__((no_stack_protector))

constexpr size_t cloneStackSize = 0x10000;
constexpr uint64_t cloneTimeoutNanos = 10'000'000'000;

int cloneProbeFd;
int cloneExpectedFd;
std::atomic<HelHandle *> cloneChildTable;
std::atomic<bool> cloneParentReady;

[[noreturn]] NO_TLS void exitClone(int code) {
	helSyscall1(kHelCallSuper + posix::superExit, code);
	__builtin_trap();
}

// helDescriptorInfo() does not report any information yet but it does resolve the handle.
NO_TLS bool cloneHandleExists(HelHandle handle) {
	HelDescriptorInfo info;
	return helDescriptorInfo(handle, &info) != kHelErrNoDescriptor;
}

NO_TLS uint64_t cloneClock() {
	uint64_t now;
	if(helGetClock(&now))
		exitClone(100);
	return now;
}

// Entry of a thread that shares the address space but has its own file table.
[[noreturn]] NO_TLS void vmCloneEntry() {
	posix::ManagarmProcessData data;
	if(helSyscall2(kHelCallSuper + posix::superGetProcessData,
			reinterpret_cast<HelWord>(&data), sizeof(posix::ManagarmProcessData)))
		exitClone(10);
	if(!data.fileTable[cloneProbeFd])
		exitClone(11);
	cloneChildTable.store(data.fileTable);

	// The parent closes the FD in its own table; this table must keep it.
	auto deadline = cloneClock() + cloneTimeoutNanos;
	while(!cloneParentReady.load()) {
		if(cloneClock() > deadline)
			exitClone(12);
	}
	if(!data.fileTable[cloneProbeFd])
		exitClone(13);

	// The universe is shared with the parent, so the handle has to be valid.
	if(!cloneHandleExists(data.fileTable[cloneProbeFd]))
		exitClone(14);

	exitClone(0);
}

// Entry of a thread that has its own (copied) address space but shares the file table.
[[noreturn]] NO_TLS void filesCloneEntry() {
	posix::ManagarmProcessData data;
	if(helSyscall2(kHelCallSuper + posix::superGetProcessData,
			reinterpret_cast<HelWord>(&data), sizeof(posix::ManagarmProcessData)))
		exitClone(10);
	if(!data.fileTable[cloneProbeFd])
		exitClone(11);
	if(!cloneHandleExists(data.fileTable[cloneProbeFd]))
		exitClone(12);

	// FDs that the parent opens have to show up in this address space, too.
	auto deadline = cloneClock() + cloneTimeoutNanos;
	while(!data.fileTable[cloneExpectedFd]) {
		if(cloneClock() > deadline)
			exitClone(13);
	}
	if(!cloneHandleExists(data.fileTable[cloneExpectedFd]))
		exitClone(14);

	exitClone(0);
}

void *allocateCloneStack() {
	void *stack = mmap(nullptr, cloneStackSize, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	assert(stack != MAP_FAILED);
	auto top = reinterpret_cast<uintptr_t>(stack) + cloneStackSize;
#if defined(__x86_64__)
	// The entry expects the stack alignment that follows a call instruction.
	top -= 8;
#endif
	return reinterpret_cast<void *>(top);
}

void rawClone(uint64_t flags, void (*entry)(), void *sp) {
	posix::superCloneArgs args{.flags = flags};
	HelWord posixError = 0;
	HelWord tid = 0;
	HEL_CHECK(helSyscall3_2(kHelCallSuper + posix::superClone,
			reinterpret_cast<HelWord>(entry), reinterpret_cast<HelWord>(sp),
			reinterpret_cast<HelWord>(&args), &posixError, &tid));
	assert(!posixError);
}

void waitForClone() {
	int status;
	pid_t pid = waitpid(-1, &status, 0);
	assert_errno("waitpid", pid > 0);
	if(!WIFEXITED(status) || WEXITSTATUS(status)) {
		fprintf(stderr, "clone child failed with status 0x%x\n", status);
		abort();
	}
}

} // anonymous namespace

DEFINE_TEST(clone_vm_without_files, ([] {
	void *sp = allocateCloneStack();
	int fd = open("/dev/null", O_RDONLY);
	assert_errno("open", fd >= 0);

	auto ownTable = getProcessData().fileTable;
	assert(ownTable[fd]);

	cloneProbeFd = fd;
	cloneChildTable.store(nullptr);
	cloneParentReady.store(false);
	rawClone(CLONE_VM, &vmCloneEntry, sp);

	// The child must not use our file table.
	while(!cloneChildTable.load())
		usleep(1000);
	assert(cloneChildTable.load() != ownTable);

	close(fd);
	assert(!ownTable[fd]);
	cloneParentReady.store(true);
	waitForClone();
}))

DEFINE_TEST(clone_files_without_vm, ([] {
	void *sp = allocateCloneStack();
	int fd = open("/dev/null", O_RDONLY);
	assert_errno("open", fd >= 0);

	// Determine the FD that the next dup() returns.
	int expectedFd = dup(fd);
	assert_errno("dup", expectedFd >= 0);
	close(expectedFd);

	cloneProbeFd = fd;
	cloneExpectedFd = expectedFd;
	rawClone(CLONE_FILES, &filesCloneEntry, sp);

	int dupFd = dup(fd);
	assert(dupFd == expectedFd);
	waitForClone();

	// The file table still works after the view of the child is gone.
	close(dupFd);
	close(fd);
	fd = open("/dev/null", O_RDONLY);
	assert_errno("open", fd >= 0);
	assert(getProcessData().fileTable[fd]);
	close(fd);
}))
