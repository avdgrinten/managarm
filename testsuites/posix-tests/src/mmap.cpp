#include <cassert>

#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <signal.h>
#include <setjmp.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/wait.h>

#include "testsuite.hpp"

namespace {
	void *offsetBy(void *ptr, ptrdiff_t n) {
		return reinterpret_cast<void *>(
				reinterpret_cast<uintptr_t>(ptr)
					+ n);
	}

	sigjmp_buf restoreEnv;

	void signalHandler(int, siginfo_t *, void *) {
		siglongjmp(restoreEnv, 1);
	}

	bool ensureReadable(void *ptr) {
		if (sigsetjmp(restoreEnv, 1)) {
			return false;
		}

		(void)(*reinterpret_cast<volatile uint8_t *>(ptr));

		return true;
	}

	bool ensureWritable(void *ptr) {
		if (sigsetjmp(restoreEnv, 1)) {
			return false;
		}

		*reinterpret_cast<volatile uint8_t *>(ptr) = 0;

		return true;
	}

	bool ensureNotReadable(void *ptr) {
		if (sigsetjmp(restoreEnv, 1)) {
			return true;
		}

		(void)(*reinterpret_cast<volatile uint8_t *>(ptr));

		return false;
	}

	bool ensureNotWritable(void *ptr) {
		if (sigsetjmp(restoreEnv, 1)) {
			return true;
		}

		*reinterpret_cast<volatile uint8_t *>(ptr) = 0;

		return false;
	}

	template <typename Func>
	void runChecks(Func &&f) {
		pid_t pid = fork();
		assert_errno("fork", pid >= 0);

		struct sigaction sa, old_sa;
		sigemptyset(&sa.sa_mask);
		sa.sa_sigaction = signalHandler;
		sa.sa_flags = SA_SIGINFO;

		int ret = sigaction(SIGSEGV, &sa, &old_sa);
		assert_errno("sigaction", ret != -1);

		if (pid == 0) {
			f();
			exit(0);
		} else {
			int status = 0;
			while (waitpid(pid, &status, 0) == -1) {
				if (errno == EINTR) continue;
				assert_errno("waitpid", false);
			}

			if (WIFSIGNALED(status) || WEXITSTATUS(status) != 0) {
				fprintf(stderr, "Test failed on subprocess!\n");
				abort();
			}

			f();
		}

		ret = sigaction(SIGSEGV, &old_sa, nullptr);
		assert_errno("sigaction", ret != -1);
	}

	const size_t pageSize = sysconf(_SC_PAGESIZE);
} // namespace anonymous

DEFINE_TEST(mmap_fixed_replace_middle, ([] {
	void *mem = mmap(nullptr, pageSize * 3, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	assert_errno("mmap", mem != MAP_FAILED);

	void *newPtr = mmap(offsetBy(mem, pageSize), pageSize, PROT_READ, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0);
	assert_errno("mmap", newPtr != MAP_FAILED);
	assert(newPtr == offsetBy(mem, pageSize));

	runChecks([&] {
		assert(ensureReadable(mem));
		assert(ensureWritable(mem));

		assert(ensureReadable(offsetBy(mem, pageSize)));
		assert(ensureNotWritable(offsetBy(mem, pageSize)));

		assert(ensureReadable(offsetBy(mem, pageSize * 2)));
		assert(ensureWritable(offsetBy(mem, pageSize * 2)));
	});

	int ret = munmap(mem, pageSize * 3);
	assert_errno("munmap", ret != -1);

	runChecks([&] {
		assert(ensureNotReadable(mem));
		assert(ensureNotWritable(mem));

		assert(ensureNotReadable(offsetBy(mem, pageSize)));
		assert(ensureNotWritable(offsetBy(mem, pageSize)));

		assert(ensureNotReadable(offsetBy(mem, pageSize * 2)));
		assert(ensureNotWritable(offsetBy(mem, pageSize * 2)));
	});
}))

DEFINE_TEST(mmap_fixed_replace_left, ([] {
	void *mem = mmap(nullptr, pageSize * 2, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	assert_errno("mmap", mem != MAP_FAILED);

	void *newPtr = mmap(mem, pageSize, PROT_READ, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0);
	assert_errno("mmap", newPtr != MAP_FAILED);
	assert(newPtr == mem);

	runChecks([&] {
		assert(ensureReadable(mem));
		assert(ensureNotWritable(mem));

		assert(ensureReadable(offsetBy(mem, pageSize)));
		assert(ensureWritable(offsetBy(mem, pageSize)));
	});

	int ret = munmap(mem, pageSize * 2);
	assert_errno("munmap", ret != -1);

	runChecks([&] {
		assert(ensureNotReadable(mem));
		assert(ensureNotWritable(mem));

		assert(ensureNotReadable(offsetBy(mem, pageSize)));
		assert(ensureNotWritable(offsetBy(mem, pageSize)));
	});
}))

DEFINE_TEST(mmap_fixed_replace_right, ([] {
	void *mem = mmap(nullptr, pageSize * 2, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	assert_errno("mmap", mem != MAP_FAILED);

	void *newPtr = mmap(offsetBy(mem, pageSize), pageSize, PROT_READ, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0);
	assert_errno("mmap", newPtr != MAP_FAILED);
	assert(newPtr == offsetBy(mem, pageSize));

	runChecks([&] {
		assert(ensureReadable(mem));
		assert(ensureWritable(mem));

		assert(ensureReadable(offsetBy(mem, pageSize)));
		assert(ensureNotWritable(offsetBy(mem, pageSize)));
	});

	int ret = munmap(mem, pageSize * 2);
	assert_errno("munmap", ret != -1);

	runChecks([&] {
		assert(ensureNotReadable(mem));
		assert(ensureNotWritable(mem));

		assert(ensureNotReadable(offsetBy(mem, pageSize)));
		assert(ensureNotWritable(offsetBy(mem, pageSize)));
	});
}))

DEFINE_TEST(mmap_fixed_noreplace, ([] {
	void *original_addr = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	assert(original_addr != MAP_FAILED);
	void *fixed_addr = mmap(original_addr, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	assert(fixed_addr == MAP_FAILED);
	munmap(original_addr, 0x1000);
}))

DEFINE_TEST(mmap_partial_protect_middle, ([] {
	void *mem = mmap(nullptr, pageSize * 3, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	assert_errno("mmap", mem != MAP_FAILED);

	int ret = mprotect(offsetBy(mem, pageSize), pageSize, PROT_READ);
	assert_errno("mprotect", ret != -1);

	runChecks([&] {
		assert(ensureReadable(mem));
		assert(ensureWritable(mem));

		assert(ensureReadable(offsetBy(mem, pageSize)));
		assert(ensureNotWritable(offsetBy(mem, pageSize)));

		assert(ensureReadable(offsetBy(mem, pageSize * 2)));
		assert(ensureWritable(offsetBy(mem, pageSize * 2)));
	});

	ret = munmap(mem, pageSize * 3);
	assert_errno("munmap", ret != -1);

	runChecks([&] {
		assert(ensureNotReadable(mem));
		assert(ensureNotWritable(mem));

		assert(ensureNotReadable(offsetBy(mem, pageSize)));
		assert(ensureNotWritable(offsetBy(mem, pageSize)));

		assert(ensureNotReadable(offsetBy(mem, pageSize * 2)));
		assert(ensureNotWritable(offsetBy(mem, pageSize * 2)));
	});
}))

DEFINE_TEST(mmap_partial_protect_left, ([] {
	void *mem = mmap(nullptr, pageSize * 2, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	assert_errno("mmap", mem != MAP_FAILED);

	int ret = mprotect(mem, pageSize, PROT_READ);
	assert_errno("mprotect", ret != -1);

	runChecks([&] {
		assert(ensureReadable(mem));
		assert(ensureNotWritable(mem));

		assert(ensureReadable(offsetBy(mem, pageSize)));
		assert(ensureWritable(offsetBy(mem, pageSize)));
	});

	ret = munmap(mem, pageSize * 2);
	assert_errno("munmap", ret != -1);

	runChecks([&] {
		assert(ensureNotReadable(mem));
		assert(ensureNotWritable(mem));

		assert(ensureNotReadable(offsetBy(mem, pageSize)));
		assert(ensureNotWritable(offsetBy(mem, pageSize)));
	});
}))

DEFINE_TEST(mmap_partial_protect_right, ([] {
	void *mem = mmap(nullptr, pageSize * 2, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	assert_errno("mmap", mem != MAP_FAILED);

	int ret = mprotect(offsetBy(mem, pageSize), pageSize, PROT_READ);
	assert_errno("mprotect", ret != -1);

	runChecks([&] {
		assert(ensureReadable(mem));
		assert(ensureWritable(mem));

		assert(ensureReadable(offsetBy(mem, pageSize)));
		assert(ensureNotWritable(offsetBy(mem, pageSize)));
	});

	ret = munmap(mem, pageSize * 2);
	assert_errno("munmap", ret != -1);

	runChecks([&] {
		assert(ensureNotReadable(mem));
		assert(ensureNotWritable(mem));

		assert(ensureNotReadable(offsetBy(mem, pageSize)));
		assert(ensureNotWritable(offsetBy(mem, pageSize)));
	});
}))

DEFINE_TEST(mmap_partial_unmap_middle, ([] {
	void *mem = mmap(nullptr, pageSize * 3, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	assert_errno("mmap", mem != MAP_FAILED);

	int ret = munmap(offsetBy(mem, pageSize), pageSize);
	assert_errno("munmap", ret != -1);

	runChecks([&] {
		assert(ensureReadable(mem));
		assert(ensureWritable(mem));

		assert(ensureNotReadable(offsetBy(mem, pageSize)));
		assert(ensureNotWritable(offsetBy(mem, pageSize)));

		assert(ensureReadable(offsetBy(mem, pageSize * 2)));
		assert(ensureWritable(offsetBy(mem, pageSize * 2)));
	});

	ret = munmap(mem, pageSize * 3);
	assert_errno("munmap", ret != -1);

	runChecks([&] {
		assert(ensureNotReadable(mem));
		assert(ensureNotWritable(mem));

		assert(ensureNotReadable(offsetBy(mem, pageSize)));
		assert(ensureNotWritable(offsetBy(mem, pageSize)));

		assert(ensureNotReadable(offsetBy(mem, pageSize * 2)));
		assert(ensureNotWritable(offsetBy(mem, pageSize * 2)));
	});
}))

DEFINE_TEST(mmap_partial_unmap_left, ([] {
	void *mem = mmap(nullptr, pageSize * 2, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	assert_errno("mmap", mem != MAP_FAILED);

	int ret = munmap(mem, pageSize);
	assert_errno("munmap", ret != -1);

	runChecks([&] {
		assert(ensureNotReadable(mem));
		assert(ensureNotWritable(mem));

		assert(ensureReadable(offsetBy(mem, pageSize)));
		assert(ensureWritable(offsetBy(mem, pageSize)));
	});

	ret = munmap(mem, pageSize * 2);
	assert_errno("munmap", ret != -1);

	runChecks([&] {
		assert(ensureNotReadable(mem));
		assert(ensureNotWritable(mem));

		assert(ensureNotReadable(offsetBy(mem, pageSize)));
		assert(ensureNotWritable(offsetBy(mem, pageSize)));
	});
}))

DEFINE_TEST(mmap_partial_unmap_right, ([] {
	void *mem = mmap(nullptr, pageSize * 2, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	assert_errno("mmap", mem != MAP_FAILED);

	int ret = munmap(offsetBy(mem, pageSize), pageSize);
	assert_errno("munmap", ret != -1);

	runChecks([&] {
		assert(ensureReadable(mem));
		assert(ensureWritable(mem));

		assert(ensureNotReadable(offsetBy(mem, pageSize)));
		assert(ensureNotWritable(offsetBy(mem, pageSize)));
	});

	ret = munmap(mem, pageSize * 2);
	assert_errno("munmap", ret != -1);

	runChecks([&] {
		assert(ensureNotReadable(mem));
		assert(ensureNotWritable(mem));

		assert(ensureNotReadable(offsetBy(mem, pageSize)));
		assert(ensureNotWritable(offsetBy(mem, pageSize)));
	});
}))

DEFINE_TEST(mmap_unmap_range_before_first, ([] {
	void *mem = mmap(reinterpret_cast<void *>(0x100000 + pageSize * 2), pageSize,
			PROT_READ | PROT_WRITE, MAP_FIXED | MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	assert_errno("mmap", mem != MAP_FAILED);

	int ret = munmap(reinterpret_cast<void *>(0x100000 + pageSize), pageSize * 2);
	assert_errno("munmap", ret != -1);

	runChecks([&] {
		assert(ensureNotReadable(mem));
		assert(ensureNotWritable(mem));
	});
}))

DEFINE_TEST(mprotect_check_whether_split_mappings_get_protected_correctly, ([] {
	void *mem = mmap(NULL, 0x6000, PROT_READ | PROT_EXEC, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	assert_errno("mmap", mem != MAP_FAILED);
	int ret = mprotect(mem, 0x1000, PROT_READ | PROT_WRITE);
	assert_errno("mprotect", ret != -1);
	ret = mprotect(mem, 0x1000, PROT_READ | PROT_EXEC);
	assert_errno("mprotect", ret != -1);
	ret = mprotect(mem, 0x5000, PROT_READ | PROT_WRITE);
	assert_errno("mprotect", ret != -1);

	runChecks([&] {
		assert(ensureWritable(mem));
	});
}))

DEFINE_TEST(mprotect_check_whether_three_way_split_mappings_are_handled_correctly, ([] {
	void *mem = mmap(NULL, pageSize * 3, PROT_READ, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	assert_errno("mmap", mem != MAP_FAILED);
	int ret = mprotect(offsetBy(mem, pageSize), pageSize, PROT_READ | PROT_WRITE);
	assert_errno("mprotect", ret != -1);

	runChecks([&] {
		assert(ensureNotWritable(mem));
		assert(ensureWritable(offsetBy(mem, pageSize)));
		assert(ensureNotWritable(offsetBy(mem, pageSize * 2)));
	});
}))

DEFINE_TEST(mmap_prot_none, ([] {
	void *mem = mmap(nullptr, pageSize, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	assert_errno("mmap", mem != MAP_FAILED);

	runChecks([&] {
		assert(ensureNotReadable(mem));
		assert(ensureNotWritable(mem));
	});

	int ret = munmap(mem, pageSize);
	assert_errno("munmap", ret != -1);
}))

DEFINE_TEST(mprotect_prot_none, ([] {
	void *mem = mmap(nullptr, pageSize, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	assert_errno("mmap", mem != MAP_FAILED);

	// Touch the page so that it is actually present before we drop access.
	*reinterpret_cast<volatile uint8_t *>(mem) = 42;

	int ret = mprotect(mem, pageSize, PROT_NONE);
	assert_errno("mprotect", ret != -1);

	runChecks([&] {
		assert(ensureNotReadable(mem));
		assert(ensureNotWritable(mem));
	});

	// Restoring access must fault the page back in on demand.
	ret = mprotect(mem, pageSize, PROT_READ | PROT_WRITE);
	assert_errno("mprotect", ret != -1);

	runChecks([&] {
		assert(ensureReadable(mem));
		assert(ensureWritable(mem));
	});

	ret = munmap(mem, pageSize);
	assert_errno("munmap", ret != -1);
}))

// A length smaller than a page still covers one complete native page. This
// catches accidental 4 KiB rounding on targets with a larger VM granule.
DEFINE_TEST(mmap_native_page_rounding, ([] {
	for (int sharing : {MAP_PRIVATE, MAP_SHARED}) {
		auto memory = static_cast<volatile unsigned char *>(mmap(nullptr, 1,
				PROT_READ | PROT_WRITE, MAP_ANONYMOUS | sharing, -1, 0));
		assert_errno("mmap", memory != MAP_FAILED);
		assert(memory[pageSize - 1] == 0);
		memory[pageSize - 1] = 0xA5;
		void *base = const_cast<unsigned char *>(memory);
		assert_errno("mprotect", !mprotect(base, 1, PROT_READ));
		assert(memory[pageSize - 1] == 0xA5);
		assert_errno("mprotect", !mprotect(base, 1, PROT_READ | PROT_WRITE));
		memory[pageSize - 1] = 0x5A;
		assert_errno("munmap", !munmap(base, 1));
	}
}))

// Ranges that wrap around the end of the address space, before or after rounding up to pages.
DEFINE_TEST(munmap_mprotect_wrapping_range, ([] {
	auto memory = static_cast<volatile unsigned char *>(mmap(nullptr, pageSize,
			PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
	assert_errno("mmap", memory != MAP_FAILED);
	memory[0] = 0xA5;
	void *base = const_cast<unsigned char *>(memory);

	for (size_t size : {SIZE_MAX - pageSize + 1, SIZE_MAX}) {
		errno = 0;
		assert(munmap(base, size) == -1);
		assert(errno == EINVAL);

		errno = 0;
		assert(mprotect(base, size, PROT_READ) == -1);
		assert(errno == ENOMEM);
	}

	// The rejected calls must leave the mapping and its permissions intact.
	assert(memory[0] == 0xA5);
	memory[0] = 0x5A;
	assert_errno("munmap", !munmap(base, pageSize));
}))

namespace {
	volatile sig_atomic_t busCode;
	void *volatile busAddress;

	void busHandler(int, siginfo_t *si, void *) {
		busCode = si->si_code;
		busAddress = si->si_addr;
		siglongjmp(restoreEnv, 1);
	}

	bool raisesSigbus(void *ptr, bool write) {
		struct sigaction sa, old_sa;
		sigemptyset(&sa.sa_mask);
		sa.sa_sigaction = busHandler;
		sa.sa_flags = SA_SIGINFO;
		assert_errno("sigaction", !sigaction(SIGBUS, &sa, &old_sa));

		busCode = 0;
		busAddress = nullptr;
		bool succeeded = write ? ensureWritable(ptr) : ensureReadable(ptr);
		assert_errno("sigaction", !sigaction(SIGBUS, &old_sa, nullptr));
		if (succeeded)
			return false;

		assert(busCode == BUS_ADRERR);
		assert(busAddress == ptr);
		return true;
	}

	int openTestFile(size_t size) {
		char path[] = "/var/tmp/posix-tests.XXXXXX";
		int fd = mkstemp(path);
		assert_errno("mkstemp", fd != -1);
		assert_errno("unlink", !unlink(path));
		assert_errno("ftruncate", !ftruncate(fd, size));
		return fd;
	}

	int openTestMemfd(size_t size) {
		int fd = memfd_create("posix-tests", 0);
		assert_errno("memfd_create", fd != -1);
		assert_errno("ftruncate", !ftruncate(fd, size));
		return fd;
	}
} // namespace anonymous

DEFINE_TEST(mmap_beyond_eof, ([] {
	for (auto open : {openTestFile, openTestMemfd}) {
		for (int sharing : {MAP_PRIVATE, MAP_SHARED}) {
			int fd = open(100);

			void *mem = mmap(nullptr, pageSize * 2, PROT_READ | PROT_WRITE, sharing, fd, 0);
			assert_errno("mmap", mem != MAP_FAILED);
			void *beyond = offsetBy(mem, pageSize);

			assert(ensureReadable(mem));
			assert(ensureWritable(mem));
			assert(raisesSigbus(beyond, false));
			assert(raisesSigbus(beyond, true));

			// Growing the file makes the new page accessible.
			assert_errno("ftruncate", !ftruncate(fd, pageSize * 2));
			assert(ensureReadable(beyond));
			assert(ensureWritable(beyond));

			assert_errno("munmap", !munmap(mem, pageSize * 2));
			close(fd);
		}
	}
}))

DEFINE_TEST(mmap_beyond_eof_of_empty_file, ([] {
	int fd = openTestFile(0);

	void *mem = mmap(nullptr, pageSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	assert_errno("mmap", mem != MAP_FAILED);
	assert(raisesSigbus(mem, false));

	assert_errno("ftruncate", !ftruncate(fd, 1));
	assert(ensureReadable(mem));

	assert_errno("munmap", !munmap(mem, pageSize));
	close(fd);
}))

DEFINE_TEST(mmap_fork_after_truncate, ([] {
	int fd = openTestFile(pageSize * 2);

	void *mem = mmap(nullptr, pageSize * 2, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	assert_errno("mmap", mem != MAP_FAILED);
	assert(ensureWritable(offsetBy(mem, pageSize)));
	assert_errno("ftruncate", !ftruncate(fd, pageSize));

	pid_t pid = fork();
	assert_errno("fork", pid != -1);
	if (!pid) {
		assert(ensureWritable(mem));
		assert(raisesSigbus(offsetBy(mem, pageSize), false));
		_exit(0);
	}

	int status;
	assert_errno("waitpid", waitpid(pid, &status, 0) == pid);
	assert(WIFEXITED(status) && !WEXITSTATUS(status));

	assert_errno("munmap", !munmap(mem, pageSize * 2));
	close(fd);
}))

DEFINE_TEST(mremap_beyond_eof, ([] {
	int fd = openTestFile(100);

	void *mem = mmap(nullptr, pageSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	assert_errno("mmap", mem != MAP_FAILED);
	mem = mremap(mem, pageSize, pageSize * 2, MREMAP_MAYMOVE);
	assert_errno("mremap", mem != MAP_FAILED);

	assert(ensureWritable(mem));
	assert(raisesSigbus(offsetBy(mem, pageSize), false));

	assert_errno("munmap", !munmap(mem, pageSize * 2));
	close(fd);
}))

DEFINE_TEST(mmap_sigbus_default_action, ([] {
	int fd = openTestFile(0);

	pid_t pid = fork();
	assert_errno("fork", pid != -1);
	if (!pid) {
		void *mem = mmap(nullptr, pageSize, PROT_READ, MAP_SHARED, fd, 0);
		assert_errno("mmap", mem != MAP_FAILED);
		(void)*static_cast<volatile char *>(mem);
		_exit(0);
	}

	int status;
	assert_errno("waitpid", waitpid(pid, &status, 0) == pid);
	assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS);
	close(fd);
}))

DEFINE_TEST(mmap_invalid_offsets, ([] {
	int fd = openTestFile(pageSize);

	for (int sharing : {MAP_PRIVATE, MAP_SHARED}) {
		for (off_t pages : {1, 2}) {
			off_t offset = -pages * static_cast<off_t>(pageSize);
			assert(mmap(nullptr, pageSize * 2, PROT_READ, sharing, fd, offset) == MAP_FAILED);
		}
	}
	close(fd);
}))

DEFINE_TEST(mmap_unusable_hints, ([] {
	auto wrapping = reinterpret_cast<void *>(-pageSize);
	for (int sharing : {MAP_PRIVATE, MAP_SHARED}) {
		for (size_t size : {pageSize, pageSize * 2}) {
			// Without MAP_FIXED, the address is only a hint.
			void *mem = mmap(wrapping, size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | sharing, -1, 0);
			assert_errno("mmap", mem != MAP_FAILED);
			assert(ensureWritable(mem));
			assert_errno("munmap", !munmap(mem, size));

			errno = 0;
			assert(mmap(wrapping, size, PROT_READ, MAP_ANONYMOUS | MAP_FIXED | sharing, -1, 0) == MAP_FAILED);
			assert(errno == ENOMEM);
		}
	}
}))

// Privileged processes can map address zero on Linux.
#if !defined(__linux__)
DEFINE_TEST(mmap_fixed_null, ([] {
	for (int fixed : {MAP_FIXED, MAP_FIXED_NOREPLACE}) {
		errno = 0;
		assert(mmap(nullptr, pageSize, PROT_READ, MAP_ANONYMOUS | MAP_PRIVATE | fixed, -1, 0) == MAP_FAILED);
		assert(errno == EPERM);
	}
}))
#endif

DEFINE_TEST(mremap_invalid_arguments, ([] {
	int fd = openTestFile(pageSize);
	void *mem = mmap(nullptr, pageSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	assert_errno("mmap", mem != MAP_FAILED);
	*static_cast<volatile unsigned char *>(mem) = 0xA5;

	for (size_t size : {size_t{0}, SIZE_MAX}) {
		errno = 0;
		assert(mremap(mem, pageSize, size, MREMAP_MAYMOVE) == MAP_FAILED);
		assert(errno == EINVAL);
	}

	errno = 0;
	assert(mremap(offsetBy(mem, 1), pageSize, pageSize * 2, MREMAP_MAYMOVE) == MAP_FAILED);
	assert(errno == EINVAL);

	// The error depends on the version of Linux.
	assert(mremap(mem, pageSize, SIZE_MAX / 2 & ~(pageSize - 1), MREMAP_MAYMOVE) == MAP_FAILED);

	// The rejected calls must leave the mapping intact.
	assert(*static_cast<volatile unsigned char *>(mem) == 0xA5);
	assert_errno("munmap", !munmap(mem, pageSize));
	close(fd);
}))

DEFINE_TEST(mremap_fixed_mapping, ([] {
	for (int fixed : {MAP_FIXED, MAP_FIXED_NOREPLACE}) {
		int fd = openTestFile(pageSize * 2);
		void *address = mmap(nullptr, pageSize, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
		assert_errno("mmap", address != MAP_FAILED);
		if (fixed == MAP_FIXED_NOREPLACE)
			assert_errno("munmap", !munmap(address, pageSize));

		void *mem = mmap(address, pageSize, PROT_READ | PROT_WRITE, MAP_SHARED | fixed, fd, 0);
		assert_errno("mmap", mem == address);
		*static_cast<volatile unsigned char *>(mem) = 0xA5;

		mem = mremap(mem, pageSize, pageSize * 2, MREMAP_MAYMOVE);
		assert_errno("mremap", mem != MAP_FAILED);
		assert(*static_cast<volatile unsigned char *>(mem) == 0xA5);
		assert(ensureWritable(offsetBy(mem, pageSize)));

		assert_errno("munmap", !munmap(mem, pageSize * 2));
		close(fd);
	}
}))

// Managarm does not support these yet, but they must fail gracefully.
DEFINE_TEST(mremap_anonymous_and_partial, ([] {
	for (int sharing : {MAP_PRIVATE, MAP_SHARED}) {
		for (size_t offset : {size_t{0}, pageSize}) {
			void *mem = mmap(nullptr, pageSize * 2, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | sharing, -1, 0);
			assert_errno("mmap", mem != MAP_FAILED);
			auto old = static_cast<volatile unsigned char *>(offsetBy(mem, offset));
			*old = 0xA5;

			void *moved = mremap(offsetBy(mem, offset), pageSize, pageSize * 3, MREMAP_MAYMOVE);
			if (moved != MAP_FAILED) {
				assert(*static_cast<volatile unsigned char *>(moved) == 0xA5);
				assert_errno("munmap", !munmap(moved, pageSize * 3));
			} else {
				assert(*old == 0xA5);
			}
			assert_errno("munmap", !munmap(mem, pageSize * 2));
		}
	}
}))
