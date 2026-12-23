#include <cassert>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <poll.h>
#include <signal.h>
#include <string>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>

#include <frg/scope_exit.hpp>

#include "testsuite.hpp"

namespace {

// Runs the test on a file in the root file system (served by libblockfs on Managarm)
// and on a file in /tmp (served by posix).
template<typename F>
void with_files(F f) {
#if defined(__managarm__)
	const char *parents[] = {"/", "/tmp/"};
#else
	const char *parents[] = {"/tmp/"};
#endif
	for(auto parent : parents) {
		auto path = std::string{parent} + "posix-tests-record-locks-XXXXXX";
		int fd = mkstemp(path.data());
		assert_errno("mkstemp", fd >= 0);
		close(fd);
		frg::scope_exit cleanup{[&] { unlink(path.c_str()); }};
		f(path.c_str());
	}
}

int open_file(const char *path, int flags = O_RDWR) {
	int fd = open(path, flags);
	assert_errno("open", fd >= 0);
	return fd;
}

struct flock make_lock(short type, off_t start, off_t length, short whence = SEEK_SET) {
	struct flock lock{};
	lock.l_type = type;
	lock.l_whence = whence;
	lock.l_start = start;
	lock.l_len = length;
	return lock;
}

// Returns zero or the error code.
int set_lock(int fd, int cmd, struct flock lock) {
	if(!fcntl(fd, cmd, &lock))
		return 0;
	return errno;
}

struct flock get_lock(int fd, int cmd, struct flock lock) {
	int ret = fcntl(fd, cmd, &lock);
	assert_errno("fcntl", !ret);
	return lock;
}

void assert_lock(const struct flock &lock, short type, off_t start, off_t length, pid_t pid) {
	assert(lock.l_type == type);
	assert(lock.l_whence == SEEK_SET);
	assert(lock.l_start == start);
	assert(lock.l_len == length);
	assert(lock.l_pid == pid);
}

template<typename F>
pid_t spawn(F f) {
	pid_t pid = fork();
	assert_errno("fork", pid >= 0);
	if(!pid) {
		f();
		_exit(0);
	}
	return pid;
}

void join(pid_t pid) {
	int status;
	assert_errno("waitpid", waitpid(pid, &status, 0) == pid);
	assert(WIFEXITED(status) && !WEXITSTATUS(status));
}

template<typename F>
void in_child(F f) {
	join(spawn(std::move(f)));
}

// Whether another process could take an exclusive lock on the range.
bool lockable_by_others(const char *path, off_t start = 0, off_t length = 0) {
	auto pid = spawn([&] {
		int fd = open_file(path);
		auto lock = get_lock(fd, F_GETLK, make_lock(F_WRLCK, start, length));
		_exit(lock.l_type == F_UNLCK ? 0 : 1);
	});
	int status;
	assert_errno("waitpid", waitpid(pid, &status, 0) == pid);
	assert(WIFEXITED(status));
	return !WEXITSTATUS(status);
}

struct Pipe {
	Pipe() {
		int ret = pipe(fds);
		assert_errno("pipe", !ret);
	}

	~Pipe() {
		close(fds[0]);
		close(fds[1]);
	}

	void signal() {
		char c = 'x';
		assert_errno("write", write(fds[1], &c, 1) == 1);
	}

	void wait() {
		char c;
		assert_errno("read", read(fds[0], &c, 1) == 1);
	}

	bool signalled_within(int ms) {
		pollfd pfd{.fd = fds[0], .events = POLLIN, .revents = 0};
		int ret = poll(&pfd, 1, ms);
		assert_errno("poll", ret >= 0);
		return ret;
	}

	int fds[2];
};

// Checks that a process that waits for a lock obtains it once release() is called (but not earlier).
template<typename F>
void check_wakeup(const char *path, short type, F release) {
	Pipe acquired;
	auto pid = spawn([&] {
		int fd = open_file(path);
		assert_errno("fcntl", !set_lock(fd, F_SETLKW, make_lock(type, 0, 0)));
		acquired.signal();
	});
	assert(!acquired.signalled_within(50));
	release();
	acquired.wait();
	join(pid);
}

} // anonymous namespace

DEFINE_TEST(record_lock_conflicts, ([] {
	with_files([] (const char *path) {
		int fd = open_file(path);
		assert(!set_lock(fd, F_SETLK, make_lock(F_WRLCK, 10, 10)));
		assert(!set_lock(fd, F_SETLK, make_lock(F_RDLCK, 30, 10)));

		auto parent = getpid();
		in_child([&] {
			int fd = open_file(path);
			assert(set_lock(fd, F_SETLK, make_lock(F_WRLCK, 0, 0)) == EAGAIN);
			assert(set_lock(fd, F_SETLK, make_lock(F_WRLCK, 19, 1)) == EAGAIN);
			assert(set_lock(fd, F_SETLK, make_lock(F_RDLCK, 0, 11)) == EAGAIN);
			assert(set_lock(fd, F_SETLK, make_lock(F_WRLCK, 39, 5)) == EAGAIN);
			assert(!set_lock(fd, F_SETLK, make_lock(F_WRLCK, 0, 10)));
			assert(!set_lock(fd, F_SETLK, make_lock(F_WRLCK, 20, 10)));
			assert(!set_lock(fd, F_SETLK, make_lock(F_RDLCK, 30, 10)));
			assert(!set_lock(fd, F_SETLK, make_lock(F_WRLCK, 40, 0)));

			assert_lock(get_lock(fd, F_GETLK, make_lock(F_RDLCK, 0, 0)), F_WRLCK, 10, 10, parent);
			assert_lock(get_lock(fd, F_GETLK, make_lock(F_WRLCK, 25, 6)), F_RDLCK, 30, 10, parent);
			assert(get_lock(fd, F_GETLK, make_lock(F_RDLCK, 30, 10)).l_type == F_UNLCK);
		});

		// Locks of the same process do not conflict, even for different files.
		int other = open_file(path);
		assert(get_lock(other, F_GETLK, make_lock(F_WRLCK, 0, 0)).l_type == F_UNLCK);
		assert(!set_lock(other, F_SETLK, make_lock(F_WRLCK, 0, 0)));
		close(other);
		close(fd);
	});
}))

DEFINE_TEST(record_lock_split_and_merge, ([] {
	with_files([] (const char *path) {
		int fd = open_file(path);
		auto parent = getpid();
		auto expect = [&] (short type, off_t from, short foundType, off_t start, off_t length) {
			in_child([&] {
				int fd = open_file(path);
				assert_lock(get_lock(fd, F_GETLK, make_lock(type, from, 0)),
						foundType, start, length, parent);
			});
		};

		assert(!set_lock(fd, F_SETLK, make_lock(F_WRLCK, 0, 100)));
		assert(!set_lock(fd, F_SETLK, make_lock(F_UNLCK, 40, 20)));
		expect(F_WRLCK, 0, F_WRLCK, 0, 40);
		expect(F_WRLCK, 40, F_WRLCK, 60, 40);

		assert(!set_lock(fd, F_SETLK, make_lock(F_RDLCK, 0, 20)));
		expect(F_WRLCK, 0, F_RDLCK, 0, 20);
		expect(F_RDLCK, 0, F_WRLCK, 20, 20);

		// Fills the gap.
		assert(!set_lock(fd, F_SETLK, make_lock(F_WRLCK, 40, 20)));
		expect(F_RDLCK, 0, F_WRLCK, 20, 80);

		assert(!set_lock(fd, F_SETLK, make_lock(F_WRLCK, 0, 0)));
		expect(F_WRLCK, 0, F_WRLCK, 0, 0);
		expect(F_WRLCK, 1000, F_WRLCK, 0, 0);

		assert(!set_lock(fd, F_SETLK, make_lock(F_UNLCK, 0, 0)));
		assert(lockable_by_others(path));
		close(fd);
	});
}))

// If a lock cannot be upgraded, the old one is retained.
DEFINE_TEST(record_lock_failed_upgrade, ([] {
	with_files([] (const char *path) {
		int fd = open_file(path);
		assert(!set_lock(fd, F_SETLK, make_lock(F_RDLCK, 0, 10)));

		Pipe locked, done;
		auto pid = spawn([&] {
			int fd = open_file(path);
			assert(!set_lock(fd, F_SETLK, make_lock(F_RDLCK, 5, 10)));
			assert(set_lock(fd, F_SETLK, make_lock(F_WRLCK, 5, 10)) == EAGAIN);
			locked.signal();
			done.wait();
		});
		locked.wait();
		assert(set_lock(fd, F_SETLK, make_lock(F_WRLCK, 0, 10)) == EAGAIN);
		assert_lock(get_lock(fd, F_GETLK, make_lock(F_WRLCK, 0, 0)), F_RDLCK, 5, 10, pid);
		done.signal();
		join(pid);

		assert(!lockable_by_others(path, 0, 10));
		assert(lockable_by_others(path, 10, 0));
		close(fd);
	});
}))

DEFINE_TEST(record_lock_release_on_close, ([] {
	with_files([] (const char *path) {
		int fd = open_file(path);

		// Closing an unrelated file description of the same file releases the locks.
		assert(!set_lock(fd, F_SETLK, make_lock(F_WRLCK, 0, 0)));
		assert(!lockable_by_others(path));
		close(open_file(path));
		assert(lockable_by_others(path));

		assert(!set_lock(fd, F_SETLK, make_lock(F_WRLCK, 0, 0)));
		close(dup(fd));
		assert(lockable_by_others(path));

		// Replacing a FD closes it.
		int other = open("/dev/null", O_RDWR);
		assert_errno("open", other >= 0);
		int replaced = dup(fd);
		assert(!set_lock(fd, F_SETLK, make_lock(F_WRLCK, 0, 0)));
		assert_errno("dup2", dup2(other, replaced) == replaced);
		assert(lockable_by_others(path));

		// dup2() has no effect if both FDs are the same.
		assert(!set_lock(fd, F_SETLK, make_lock(F_WRLCK, 0, 0)));
		assert_errno("dup2", dup2(fd, fd) == fd);
		assert(!lockable_by_others(path));

		close(other);
		close(replaced);
		close(fd);
		assert(lockable_by_others(path));
	});
}))

DEFINE_TEST(dup2_same_fd_keeps_cloexec, ([] {
	int fd = open("/dev/null", O_RDWR | O_CLOEXEC);
	assert_errno("open", fd >= 0);
	assert_errno("dup2", dup2(fd, fd) == fd);
	assert(fcntl(fd, F_GETFD) == FD_CLOEXEC);
	close(fd);
}))

DEFINE_TEST(record_lock_fork_and_exit, ([] {
	with_files([] (const char *path) {
		int fd = open_file(path);
		assert(!set_lock(fd, F_SETLK, make_lock(F_WRLCK, 0, 10)));
		in_child([&] {
			// The child does not inherit the lock.
			assert(set_lock(fd, F_SETLK, make_lock(F_WRLCK, 0, 10)) == EAGAIN);
			assert(!set_lock(fd, F_SETLK, make_lock(F_UNLCK, 0, 10)));
			assert(!set_lock(fd, F_SETLK, make_lock(F_WRLCK, 10, 10)));
			close(fd);
			fd = open_file(path);
			assert(!set_lock(fd, F_SETLK, make_lock(F_WRLCK, 20, 10)));
		});

		// The child's locks are gone but it did not affect the parent's lock.
		assert(get_lock(fd, F_GETLK, make_lock(F_WRLCK, 0, 0)).l_type == F_UNLCK);
		assert(!lockable_by_others(path));
		close(fd);
	});
}))

DEFINE_TEST(record_lock_execve, ([] {
	with_files([] (const char *path) {
		int fd = open_file(path);
		for(bool cloexec : {false, true}) {
			Pipe toChild, fromChild;
			auto pid = spawn([&] {
				int fd = open_file(path, O_RDWR | (cloexec ? O_CLOEXEC : 0));
				assert(!set_lock(fd, F_SETLK, make_lock(F_WRLCK, 0, 0)));
				dup2(toChild.fds[0], STDIN_FILENO);
				dup2(fromChild.fds[1], STDOUT_FILENO);
				close(toChild.fds[1]);
				execlp("cat", "cat", static_cast<char *>(nullptr));
				_exit(1);
			});

			// Ensures that wait() fails if the child exits.
			close(std::exchange(fromChild.fds[1], -1));

			// Once cat echoes the data, execve() is done.
			toChild.signal();
			fromChild.wait();
			auto lock = get_lock(fd, F_GETLK, make_lock(F_RDLCK, 0, 0));
			if(cloexec) {
				assert(lock.l_type == F_UNLCK);
			}else{
				assert_lock(lock, F_WRLCK, 0, 0, pid);
			}

			// cat exits on end-of-file.
			close(std::exchange(toChild.fds[1], -1));
			join(pid);
			assert(!set_lock(fd, F_SETLK, make_lock(F_WRLCK, 0, 0)));
			assert(!set_lock(fd, F_SETLK, make_lock(F_UNLCK, 0, 0)));
		}
		close(fd);
	});
}))

DEFINE_TEST(record_lock_wait, ([] {
	with_files([] (const char *path) {
		int fd = open_file(path);

		assert(!set_lock(fd, F_SETLKW, make_lock(F_WRLCK, 0, 0)));
		check_wakeup(path, F_WRLCK, [&] {
			assert(!set_lock(fd, F_SETLK, make_lock(F_UNLCK, 0, 0)));
		});

		assert(!set_lock(fd, F_SETLKW, make_lock(F_WRLCK, 0, 0)));
		check_wakeup(path, F_RDLCK, [&] {
			assert(!set_lock(fd, F_SETLK, make_lock(F_RDLCK, 0, 0)));
		});

		assert(!set_lock(fd, F_SETLKW, make_lock(F_WRLCK, 0, 0)));
		check_wakeup(path, F_WRLCK, [&] {
			close(fd);
		});

		Pipe locked;
		auto pid = spawn([&] {
			int fd = open_file(path);
			assert(!set_lock(fd, F_SETLK, make_lock(F_WRLCK, 0, 0)));
			locked.signal();
			while(true)
				pause();
		});
		locked.wait();
		check_wakeup(path, F_WRLCK, [&] {
			assert_errno("kill", !kill(pid, SIGKILL));
		});
		int status;
		assert_errno("waitpid", waitpid(pid, &status, 0) == pid);
		assert(WIFSIGNALED(status));
	});
}))

// If the FD is closed while its lock is acquired, the lock must not be leaked.
DEFINE_TEST(record_lock_close_during_wait, ([] {
	with_files([] (const char *path) {
		Pipe locked, done;
		auto pid = spawn([&] {
			int fd = open_file(path);
			assert(!set_lock(fd, F_SETLK, make_lock(F_WRLCK, 0, 0)));
			locked.signal();
			done.wait();
		});
		locked.wait();

		int fd = open_file(path);
		int result = 0;
		std::thread waiter{[&] {
			result = set_lock(fd, F_SETLKW, make_lock(F_WRLCK, 0, 0));
		}};
		// Usually, this is enough time to block. The result is the same if it is not.
		usleep(50'000);
		close(fd);
		done.signal();
		waiter.join();
		join(pid);
		assert(result == EBADF);
		assert(lockable_by_others(path));
	});
}))

DEFINE_TEST(record_lock_wait_interrupted, ([] {
	with_files([] (const char *path) {
		int fd = open_file(path);
		assert(!set_lock(fd, F_SETLK, make_lock(F_WRLCK, 0, 0)));

		in_child([&] {
			struct sigaction sa{};
			sa.sa_handler = [] (int) { };
			assert_errno("sigaction", !sigaction(SIGALRM, &sa, nullptr));
			// Repeat the signal in case that it arrives before fcntl() blocks.
			itimerval timer{.it_interval = {0, 50'000}, .it_value = {0, 50'000}};
			assert_errno("setitimer", !setitimer(ITIMER_REAL, &timer, nullptr));
			assert(set_lock(fd, F_SETLKW, make_lock(F_WRLCK, 0, 0)) == EINTR);
		});

		// Processes can be killed while they wait.
		auto pid = spawn([&] {
			set_lock(fd, F_SETLKW, make_lock(F_WRLCK, 0, 0));
			_exit(1);
		});
		usleep(50'000);
		assert_errno("kill", !kill(pid, SIGKILL));
		int status;
		assert_errno("waitpid", waitpid(pid, &status, 0) == pid);
		assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);

		assert(!set_lock(fd, F_SETLK, make_lock(F_UNLCK, 0, 0)));
		assert(lockable_by_others(path));
		close(fd);
	});
}))

DEFINE_TEST(record_lock_ranges, ([] {
	with_files([] (const char *path) {
		constexpr off_t max = std::numeric_limits<off_t>::max();
		int fd = open_file(path);
		assert_errno("ftruncate", !ftruncate(fd, 100));
		assert_errno("lseek", lseek(fd, 50, SEEK_SET) == 50);
		auto parent = getpid();
		auto expect = [&] (struct flock lock, off_t start, off_t length) {
			assert(!set_lock(fd, F_SETLK, lock));
			in_child([&] {
				int fd = open_file(path);
				assert_lock(get_lock(fd, F_GETLK, make_lock(F_WRLCK, 0, 0)),
						F_WRLCK, start, length, parent);
			});
			assert(!set_lock(fd, F_SETLK, make_lock(F_UNLCK, 0, 0)));
		};

		expect(make_lock(F_WRLCK, 5, 10, SEEK_CUR), 55, 10);
		expect(make_lock(F_WRLCK, -5, 10, SEEK_CUR), 45, 10);
		expect(make_lock(F_WRLCK, -10, 5, SEEK_END), 90, 5);
		expect(make_lock(F_WRLCK, 0, 0, SEEK_END), 100, 0);
		expect(make_lock(F_WRLCK, 20, -5), 15, 5);
		expect(make_lock(F_WRLCK, 20, -20), 0, 20);
		expect(make_lock(F_WRLCK, max, 1), max, 0);
		assert(lseek(fd, 0, SEEK_CUR) == 50);

		assert(set_lock(fd, F_SETLK, make_lock(F_WRLCK, -1, 1)) == EINVAL);
		assert(set_lock(fd, F_SETLK, make_lock(F_WRLCK, -51, 1, SEEK_CUR)) == EINVAL);
		assert(set_lock(fd, F_SETLK, make_lock(F_WRLCK, 20, -21)) == EINVAL);
		assert(set_lock(fd, F_SETLK, make_lock(F_WRLCK, max, 1, SEEK_CUR)) == EOVERFLOW);
		assert(set_lock(fd, F_SETLK, make_lock(F_WRLCK, max, 2)) == EOVERFLOW);
		assert(set_lock(fd, F_SETLK, make_lock(F_WRLCK, 0, 0, 42)) == EINVAL);
		assert(set_lock(fd, F_SETLK, make_lock(42, 0, 0)) == EINVAL);
		assert(set_lock(fd, F_GETLK, make_lock(F_UNLCK, 0, 0)) == EINVAL);

		// lockf() operates relative to the file position.
		assert_errno("lockf", !lockf(fd, F_TLOCK, 10));
		assert(lockable_by_others(path, 0, 50));
		assert(!lockable_by_others(path, 50, 10));
		assert(lockable_by_others(path, 60, 0));
		close(fd);
	});
}))

DEFINE_TEST(record_lock_access_mode, ([] {
	with_files([] (const char *path) {
		int readOnly = open_file(path, O_RDONLY);
		int writeOnly = open_file(path, O_WRONLY);
		int pathOnly = open_file(path, O_PATH);
		for(int cmd : {F_SETLK, F_SETLKW, F_OFD_SETLK, F_OFD_SETLKW}) {
			assert(set_lock(readOnly, cmd, make_lock(F_WRLCK, 0, 0)) == EBADF);
			assert(!set_lock(readOnly, cmd, make_lock(F_RDLCK, 0, 0)));
			assert(!set_lock(readOnly, cmd, make_lock(F_UNLCK, 0, 0)));
			assert(set_lock(writeOnly, cmd, make_lock(F_RDLCK, 0, 0)) == EBADF);
			assert(!set_lock(writeOnly, cmd, make_lock(F_WRLCK, 0, 0)));
			assert(!set_lock(writeOnly, cmd, make_lock(F_UNLCK, 0, 0)));
			assert(set_lock(pathOnly, cmd, make_lock(F_UNLCK, 0, 0)) == EBADF);
			assert(set_lock(-1, cmd, make_lock(F_WRLCK, 0, 0)) == EBADF);
		}
		// Querying a lock does not depend on the access mode.
		assert(!set_lock(readOnly, F_GETLK, make_lock(F_WRLCK, 0, 0)));
		assert(set_lock(pathOnly, F_GETLK, make_lock(F_WRLCK, 0, 0)) == EBADF);
		close(readOnly);
		close(writeOnly);
		close(pathOnly);
	});
}))

DEFINE_TEST(record_lock_hard_link, ([] {
	with_files([] (const char *path) {
		auto linked = std::string{path} + "-link";
		assert_errno("link", !link(path, linked.c_str()));
		int fd = open_file(path);
		assert(!set_lock(fd, F_SETLK, make_lock(F_WRLCK, 0, 0)));
		assert(!lockable_by_others(linked.c_str()));
		assert_errno("unlink", !unlink(linked.c_str()));
		assert(!lockable_by_others(path));
		close(fd);
	});
}))

// flock() and fcntl() locks do not interact.
DEFINE_TEST(record_lock_ignores_flock, ([] {
	with_files([] (const char *path) {
		int fd = open_file(path);
		assert_errno("flock", !flock(fd, LOCK_EX));
		assert(lockable_by_others(path));
		assert(!set_lock(fd, F_SETLK, make_lock(F_WRLCK, 0, 0)));
		assert_errno("flock", !flock(fd, LOCK_UN));
		assert(!lockable_by_others(path));
		close(fd);
	});
}))

// systemd serializes access to the data in a socket pair like this.
DEFINE_TEST(record_lock_socket, ([] {
	int fds[2];
	assert_errno("socketpair", !socketpair(AF_UNIX, SOCK_DGRAM, 0, fds));
	assert(!set_lock(fds[0], F_SETLK, make_lock(F_WRLCK, 0, 0)));
	in_child([&] {
		assert(set_lock(fds[0], F_SETLK, make_lock(F_WRLCK, 0, 0)) == EAGAIN);
		assert(set_lock(fds[0], F_SETLK, make_lock(F_WRLCK, 0, 0, SEEK_CUR)) == EAGAIN);
		assert(!set_lock(fds[1], F_SETLK, make_lock(F_WRLCK, 0, 0)));
	});
	assert(!set_lock(fds[0], F_SETLK, make_lock(F_UNLCK, 0, 0)));
	in_child([&] {
		assert(!set_lock(fds[0], F_SETLK, make_lock(F_WRLCK, 0, 0)));
	});
	close(fds[0]);
	close(fds[1]);
}))

DEFINE_TEST(record_lock_pipe, ([] {
	Pipe p;
	assert(set_lock(p.fds[0], F_SETLK, make_lock(F_WRLCK, 0, 0)) == EBADF);
	assert(!set_lock(p.fds[0], F_SETLK, make_lock(F_RDLCK, 0, 0)));
	assert(set_lock(p.fds[1], F_SETLK, make_lock(F_RDLCK, 0, 0)) == EBADF);
	assert(!set_lock(p.fds[1], F_SETLK, make_lock(F_WRLCK, 0, 0)));
}))

// Locks relative to the position of a device require that posix can query the position.
DEFINE_TEST(record_lock_block_device, ([] {
	int fd = open("/dev/sda", O_RDONLY);
	if(fd < 0)
		skip_test("cannot open /dev/sda");
	assert_errno("lseek", lseek(fd, 512, SEEK_SET) == 512);
	assert_errno("lseek", lseek(fd, 512, SEEK_CUR) == 1024);
	assert(!set_lock(fd, F_SETLK, make_lock(F_RDLCK, 0, 512, SEEK_CUR)));
	in_child([&] {
		int fd = open_file("/dev/sda", O_RDONLY);
		auto lock = get_lock(fd, F_GETLK, make_lock(F_WRLCK, 0, 0));
		assert(lock.l_type == F_RDLCK && lock.l_start == 1024 && lock.l_len == 512);
	});
	assert_errno("lseek", lseek(fd, 0, SEEK_END) > 0);
	close(fd);
}))

DEFINE_TEST(ofd_lock_conflicts, ([] {
	with_files([] (const char *path) {
		int a = open_file(path);
		int b = open_file(path);
		assert(!set_lock(a, F_OFD_SETLK, make_lock(F_WRLCK, 0, 10)));
		assert(set_lock(b, F_OFD_SETLK, make_lock(F_WRLCK, 0, 10)) == EAGAIN);
		assert(set_lock(b, F_OFD_SETLK, make_lock(F_RDLCK, 9, 1)) == EAGAIN);
		assert(!set_lock(b, F_OFD_SETLK, make_lock(F_WRLCK, 10, 10)));
		assert_lock(get_lock(b, F_OFD_GETLK, make_lock(F_WRLCK, 0, 0)), F_WRLCK, 0, 10, -1);
		assert_lock(get_lock(a, F_OFD_GETLK, make_lock(F_WRLCK, 0, 0)), F_WRLCK, 10, 10, -1);

		// They conflict with the locks of the process.
		assert(set_lock(a, F_SETLK, make_lock(F_WRLCK, 0, 10)) == EAGAIN);
		assert_lock(get_lock(a, F_GETLK, make_lock(F_WRLCK, 0, 0)), F_WRLCK, 0, 10, -1);
		assert(!set_lock(a, F_SETLK, make_lock(F_WRLCK, 20, 10)));
		assert(set_lock(a, F_OFD_SETLK, make_lock(F_WRLCK, 20, 10)) == EAGAIN);

		auto lock = make_lock(F_WRLCK, 0, 10);
		lock.l_pid = getpid();
		assert(set_lock(a, F_OFD_SETLK, lock) == EINVAL);
		assert(set_lock(a, F_OFD_SETLKW, lock) == EINVAL);
		assert(set_lock(a, F_OFD_GETLK, lock) == EINVAL);
		close(a);
		close(b);
	});
}))

DEFINE_TEST(ofd_lock_release, ([] {
	with_files([] (const char *path) {
		int a = open_file(path);
		int b = open_file(path);

		// The lock persists until all FDs of the file description are closed.
		assert(!set_lock(a, F_OFD_SETLK, make_lock(F_WRLCK, 0, 0)));
		int duplicate = dup(a);
		close(open_file(path));
		close(a);
		assert(set_lock(b, F_OFD_SETLK, make_lock(F_WRLCK, 0, 0)) == EAGAIN);
		assert(!set_lock(duplicate, F_OFD_SETLK, make_lock(F_WRLCK, 0, 0)));
		close(duplicate);
		assert(!set_lock(b, F_OFD_SETLK, make_lock(F_WRLCK, 0, 0)));

		// The lock is shared with child processes.
		in_child([&] {
			assert(!set_lock(b, F_OFD_SETLK, make_lock(F_WRLCK, 0, 0)));
		});
		assert(!lockable_by_others(path));
		in_child([&] {
			assert(!set_lock(b, F_OFD_SETLK, make_lock(F_UNLCK, 0, 0)));
		});
		assert(lockable_by_others(path));
		close(b);
	});
}))

// A file description that is in flight keeps its locks.
DEFINE_TEST(ofd_lock_scm_rights, ([] {
	with_files([] (const char *path) {
		int fds[2];
		assert_errno("socketpair", !socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
		int fd = open_file(path);
		assert(!set_lock(fd, F_OFD_SETLK, make_lock(F_WRLCK, 0, 0)));

		char c = 'x';
		iovec iov{.iov_base = &c, .iov_len = 1};
		alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
		msghdr msg{};
		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;
		msg.msg_control = control;
		msg.msg_controllen = sizeof(control);
		auto cmsg = CMSG_FIRSTHDR(&msg);
		cmsg->cmsg_level = SOL_SOCKET;
		cmsg->cmsg_type = SCM_RIGHTS;
		cmsg->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));
		assert_errno("sendmsg", sendmsg(fds[0], &msg, 0) == 1);
		close(fd);
		assert(!lockable_by_others(path));

		msg.msg_controllen = sizeof(control);
		assert_errno("recvmsg", recvmsg(fds[1], &msg, 0) == 1);
		cmsg = CMSG_FIRSTHDR(&msg);
		assert(cmsg && cmsg->cmsg_type == SCM_RIGHTS);
		int received;
		memcpy(&received, CMSG_DATA(cmsg), sizeof(int));
		assert(!lockable_by_others(path));
		close(received);
		assert(lockable_by_others(path));
		close(fds[0]);
		close(fds[1]);
	});
}))

DEFINE_TEST(ofd_lock_wait, ([] {
	with_files([] (const char *path) {
		int a = open_file(path);
		int b = open_file(path);
		assert(!set_lock(a, F_OFD_SETLKW, make_lock(F_WRLCK, 0, 0)));

		Pipe acquired;
		std::thread waiter{[&] {
			assert(!set_lock(b, F_OFD_SETLKW, make_lock(F_WRLCK, 0, 0)));
			acquired.signal();
		}};
		assert(!acquired.signalled_within(50));
		close(a);
		acquired.wait();
		waiter.join();

		// The waiting child inherits b, hence closing it would not release the lock.
		check_wakeup(path, F_WRLCK, [&] {
			assert(!set_lock(b, F_OFD_SETLK, make_lock(F_UNLCK, 0, 0)));
		});
		close(b);
	});
}))
