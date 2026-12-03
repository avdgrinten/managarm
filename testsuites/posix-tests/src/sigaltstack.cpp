#include <assert.h>
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "testsuite.hpp"

namespace {
	jmp_buf env;
	stack_t ss, old_ss;
} // namespace anonymous

#if !defined(__linux__)

DEFINE_TEST(sigaltstack, ([] {
	if (setjmp(env)) {
		int ret = sigaltstack(&old_ss, nullptr);
		assert(ret == 0);

		operator delete(ss.ss_sp);

		return;
	}

	ss.ss_sp = operator new(SIGSTKSZ);
	ss.ss_size = SIGSTKSZ;
	ss.ss_flags = 0;

	int ret = sigaltstack(&ss, &old_ss);
	assert(ret == 0);

	struct sigaction sa;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sa.sa_sigaction = [] (int, siginfo_t *, void *) {
		longjmp(env, 1);
	};

	ret = sigaction(SIGSEGV, &sa, nullptr);
	assert(ret == 0);

#if defined(__x86_64__)
	asm volatile ("mov $0, %%rsp\n\tpush $0" ::: "memory");
#elif defined(__aarch64__)
	asm volatile ("mov sp, %0\n\tstp x0, x1, [sp, #-16]!" :: "r"(uint64_t{0}) : "memory");
#elif defined(__riscv) && __riscv_xlen == 64
	printf("Test is missing support for RISC-V\n");
	__builtin_trap();
#else
#	error Unknown architecture
#endif
}))

#endif

DEFINE_TEST(sigaltstack_eperm, ([] {
	if (setjmp(env)) {
		int ret = sigaltstack(&old_ss, nullptr);
		assert(ret == 0);

		operator delete(ss.ss_sp);

		return;
	}

	ss.ss_sp = operator new(SIGSTKSZ);
	ss.ss_size = SIGSTKSZ;
	ss.ss_flags = 0;

	int ret = sigaltstack(&ss, &old_ss);
	assert(ret == 0);

	struct sigaction sa = {};
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sa.sa_sigaction = [] (int, siginfo_t *, void *) {
		stack_t current_ss = {};
		current_ss.ss_sp = operator new(SIGSTKSZ);
		current_ss.ss_size = SIGSTKSZ;
		current_ss.ss_flags = 0;
		int ret = sigaltstack(&current_ss, nullptr);
		assert(ret == -1);
		assert(errno == EPERM);
		operator delete(current_ss.ss_sp);
		longjmp(env, 1);
	};

	ret = sigaction(SIGUSR1, &sa, nullptr);
	assert(ret == 0);

	raise(SIGUSR1);
}))

DEFINE_TEST(signal_frame_unwritable_stack, ([] {
#if defined(__managarm__)
	// posix's debugFaults parks processes killed by SIGSEGV instead of reaping them.
	skip_test("debugFaults parks the child");
#endif
	pid_t pid = fork();
	assert(pid >= 0);

	if (!pid) {
		struct sigaction sa = {};
		sigemptyset(&sa.sa_mask);
		sa.sa_flags = SA_SIGINFO;
		sa.sa_sigaction = [] (int, siginfo_t *, void *) {
			_exit(1);
		};
		if (sigaction(SIGSEGV, &sa, nullptr))
			_exit(2);

#if defined(__x86_64__)
		asm volatile ("mov $0, %%rsp\n\tpush $0" ::: "memory");
#elif defined(__aarch64__)
		asm volatile ("mov sp, %0\n\tstp x0, x1, [sp, #-16]!" :: "r"(uint64_t{0}) : "memory");
#elif defined(__riscv) && __riscv_xlen == 64
		asm volatile ("mv sp, zero\n\tsd zero, -8(sp)" ::: "memory");
#else
#	error Unknown architecture
#endif
		__builtin_unreachable();
	}

	int status;
	int ret = waitpid(pid, &status, 0);
	assert(ret == pid);
	assert(WIFSIGNALED(status));
	assert(WTERMSIG(status) == SIGSEGV);
}))

DEFINE_TEST(sigaltstack_unmapped, ([] {
#if defined(__managarm__)
	// posix's debugFaults parks processes killed by SIGSEGV instead of reaping them.
	skip_test("debugFaults parks the child");
#endif
	pid_t pid = fork();
	assert(pid >= 0);

	if (!pid) {
		sigset_t set;
		sigemptyset(&set);
		if (sigprocmask(SIG_SETMASK, &set, nullptr))
			_exit(2);

		size_t size = 0x10000;
		void *p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (p == MAP_FAILED || munmap(p, size))
			_exit(3);

		stack_t ss = {};
		ss.ss_sp = p;
		ss.ss_size = size;
		if (sigaltstack(&ss, nullptr))
			_exit(4);

		struct sigaction sa = {};
		sigemptyset(&sa.sa_mask);
		sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
		sa.sa_sigaction = [] (int, siginfo_t *, void *) {
			_exit(1);
		};
		if (sigaction(SIGUSR1, &sa, nullptr))
			_exit(5);

		raise(SIGUSR1);
		_exit(6);
	}

	int status;
	int ret = waitpid(pid, &status, 0);
	assert(ret == pid);
	assert(WIFSIGNALED(status));
	assert(WTERMSIG(status) == SIGSEGV);
}))
