#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <atomic>
#include <new>

#include "testsuite.hpp"

namespace {

// Reaps the child if it terminates within the given time.
bool tryReap(pid_t pid, int millis, int *status) {
	for(int i = 0; i < millis; i++) {
		pid_t waited = waitpid(pid, status, WNOHANG);
		assert(waited >= 0);
		if(waited == pid)
			return true;
		usleep(1000);
	}
	return false;
}

// Reaps a child that is expected to terminate within 10 s.
int reapWithTimeout(pid_t pid) {
	int status = 0;
	if(!tryReap(pid, 10000, &status))
		assert(!"child did not terminate within 10 s");
	return status;
}

void expectKilled(pid_t pid, int signo = SIGKILL) {
	int status = reapWithTimeout(pid);
	assert(WIFSIGNALED(status));
	assert(WTERMSIG(status) == signo);
}

double secondsSince(const timespec &start) {
	timespec now;
	int ret = clock_gettime(CLOCK_MONOTONIC, &now);
	assert(!ret);
	return (now.tv_sec - start.tv_sec) + (now.tv_nsec - start.tv_nsec) / 1e9;
}

// Never returns to the caller's image: the shell keeps replacing itself by a shell that runs
// the same script.
[[noreturn]] void execForever() {
	const char *script = "exec /bin/sh -c \"$0\" \"$0\"";
	execl("/bin/sh", "sh", "-c", script, script, static_cast<char *>(nullptr));
	_exit(127);
}

void *execSleep(void *) {
	execlp("sleep", "sleep", "10", static_cast<char *>(nullptr));
	_exit(127);
}

// Some of these calls receive the reply of the server in several messages.
void *requestForever(void *) {
	while(true) {
		char buffer[256];
		gid_t groups[64];
		(void)ttyname_r(STDIN_FILENO, buffer, sizeof(buffer));
		(void)getgroups(64, groups);
		(void)getcwd(buffer, sizeof(buffer));
	}
}

// The signal must terminate a child that is in execve() nearly all the time.
void killDuringExecve(int signo) {
	for(int i = 0; i < 40; i++) {
		pid_t pid = fork();
		assert(pid >= 0);
		if(!pid) {
			// Earlier tests may leave signals blocked.
			sigset_t empty;
			sigemptyset(&empty);
			sigprocmask(SIG_SETMASK, &empty, nullptr);
			execForever();
		}

		// Hit a different stage of some execve() in each iteration.
		usleep(i * 500);
		int ret = kill(pid, signo);
		assert(!ret);
		expectKilled(pid, signo);
	}
}

// Forks a child that runs body() and then pauses forever.
// Returns once the child is about to call body().
template<typename F>
pid_t forkRunning(F body) {
	int fds[2];
	int ret = pipe(fds);
	assert(!ret);

	pid_t pid = fork();
	assert(pid >= 0);
	if(!pid) {
		close(fds[0]);
		// Earlier tests may leave signals blocked.
		sigset_t empty;
		sigemptyset(&empty);
		sigprocmask(SIG_SETMASK, &empty, nullptr);
		char c = 0;
		(void)write(fds[1], &c, 1);
		close(fds[1]);
		body();
		while(true)
			pause();
	}
	close(fds[1]);

	char c;
	ssize_t n = read(fds[0], &c, 1);
	assert(n == 1);
	close(fds[0]);
	return pid;
}

// Shared with the children of sigkill_of_stopped_process_runs_no_user_code.
std::atomic<uint64_t> *counters;

void *countForever(void *arg) {
	auto counter = &counters[reinterpret_cast<uintptr_t>(arg)];
	while(true)
		counter->fetch_add(1, std::memory_order_relaxed);
	return nullptr;
}

void *pauseForever(void *) {
	while(true)
		pause();
	return nullptr;
}

// Init must still reap orphans after a signal that it ignores.
void expectInitReapsOrphans() {
#if defined(__managarm__)
	int fds[2];
	int ret = pipe(fds);
	assert(!ret);

	pid_t pid = fork();
	assert(pid >= 0);
	if(!pid) {
		pid_t parent = getpid();
		pid_t orphan = fork();
		assert(orphan >= 0);
		if(!orphan) {
			// Exit as a child of init.
			while(getppid() == parent)
				usleep(1000);
			_exit(0);
		}
		ssize_t n = write(fds[1], &orphan, sizeof(orphan));
		assert(n == sizeof(orphan));
		_exit(0);
	}
	close(fds[1]);

	pid_t orphan;
	ssize_t n = read(fds[0], &orphan, sizeof(orphan));
	assert(n == sizeof(orphan));
	close(fds[0]);
	int status = reapWithTimeout(pid);
	assert(WIFEXITED(status));

	for(int i = 0; i < 10000; i++) {
		if(kill(orphan, 0) && errno == ESRCH)
			return;
		usleep(1000);
	}
	assert(!"init did not reap an orphan within 10 s");
#endif
}

} // namespace anonymous

DEFINE_TEST(sigkill_races_execve, ([] {
	killDuringExecve(SIGKILL);
}))

DEFINE_TEST(sigterm_races_execve, ([] {
	killDuringExecve(SIGTERM);
}))

DEFINE_TEST(exit_races_execve_of_sibling_thread, ([] {
	// Where execve() terminates the other threads (as on Linux), it can beat the exit.
	// Stop after a few such iterations, each of them waits for the timeout.
	int execWins = 0;
	for(int i = 0; i < 120 && execWins < 3; i++) {
		pid_t pid = fork();
		assert(pid >= 0);
		if(!pid) {
			pthread_t thread;
			int ret = pthread_create(&thread, nullptr, execSleep, nullptr);
			assert(!ret);

			// Sweep the delay in small steps to exit at each stage of the execve().
			timespec start;
			ret = clock_gettime(CLOCK_MONOTONIC, &start);
			assert(!ret);
			while(secondsSince(start) < (i % 60) * 50e-6)
				;
			_exit(42);
		}

		int status = 0;
		if(tryReap(pid, 1000, &status)) {
			assert(WIFEXITED(status));
			assert(WEXITSTATUS(status) == 42);
			continue;
		}

		// Only the new image is left. If the exit had come first, the kill would not replace
		// its status.
		int ret = kill(pid, SIGKILL);
		assert(!ret);
		expectKilled(pid);
		execWins++;
	}
}))

DEFINE_TEST(exit_races_requests_of_sibling_thread, ([] {
	for(int i = 0; i < 100; i++) {
		pid_t pid = fork();
		assert(pid >= 0);
		if(!pid) {
			pthread_t thread;
			int ret = pthread_create(&thread, nullptr, &requestForever, nullptr);
			assert(!ret);

			// Hit a different stage of some request in each iteration.
			usleep(1000 + i * 10);
			_exit(42);
		}

		int status = reapWithTimeout(pid);
		assert(WIFEXITED(status));
		assert(WEXITSTATUS(status) == 42);
	}
}))

DEFINE_TEST(sigkill_during_blocking_connect, ([] {
	sockaddr_un addr{};
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "/tmp/posix-tests-sigkill-%d.sock",
			static_cast<int>(getpid()));
	unlink(addr.sun_path);

	pid_t pid = forkRunning([&] {
		int server = socket(AF_UNIX, SOCK_STREAM, 0);
		assert(server >= 0);
		int ret = bind(server, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
		assert(!ret);
		ret = listen(server, 1);
		assert(!ret);

		// Nobody accepts connections. Hence, connect() blocks forever once the backlog is full.
		while(true) {
			int client = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
			assert(client >= 0);
			ret = connect(client, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
			close(client);
			if(ret)
				break;
		}
		int client = socket(AF_UNIX, SOCK_STREAM, 0);
		assert(client >= 0);
		(void)connect(client, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
	});

	// Give the child time to fill the backlog and to block.
	usleep(2'000'000);
	int ret = kill(pid, SIGKILL);
	assert(!ret);
	expectKilled(pid);
	unlink(addr.sun_path);
}))

DEFINE_TEST(sigkill_during_sigwait, ([] {
	pid_t pid = forkRunning([] {
		sigset_t set;
		sigemptyset(&set);
		sigaddset(&set, SIGUSR1);
		int ret = sigprocmask(SIG_BLOCK, &set, nullptr);
		assert(!ret);

		int signo;
		(void)sigwait(&set, &signo);
	});

	// Give the child time to block.
	usleep(100'000);
	int ret = kill(pid, SIGKILL);
	assert(!ret);
	expectKilled(pid);
}))

DEFINE_TEST(sigkill_of_stopped_process_runs_no_user_code, ([] {
	constexpr uintptr_t numThreads = 4;
	void *window = mmap(nullptr, 0x1000, PROT_READ | PROT_WRITE,
			MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	assert(window != MAP_FAILED);
	counters = new (window) std::atomic<uint64_t>[numThreads]{};

	pid_t pid = fork();
	assert(pid >= 0);
	if(!pid) {
		for(uintptr_t i = 1; i < numThreads; i++) {
			pthread_t thread;
			int ret = pthread_create(&thread, nullptr, countForever, reinterpret_cast<void *>(i));
			assert(!ret);
		}
		countForever(nullptr);
		_exit(127);
	}

	// Wait until all threads run.
	for(uintptr_t i = 0; i < numThreads; i++) {
		for(int j = 0; !counters[i].load(std::memory_order_relaxed); j++) {
			assert(j < 10000);
			usleep(1000);
		}
	}

	int ret = kill(pid, SIGSTOP);
	assert(!ret);
	int status = 0;
	pid_t waited = waitpid(pid, &status, WUNTRACED);
	assert(waited == pid);
	assert(WIFSTOPPED(status));

	uint64_t stopped[numThreads];
	for(uintptr_t i = 0; i < numThreads; i++)
		stopped[i] = counters[i].load(std::memory_order_relaxed);

	ret = kill(pid, SIGKILL);
	assert(!ret);
	expectKilled(pid);

	// SIGKILL must not continue the threads.
	for(uintptr_t i = 0; i < numThreads; i++)
		assert(counters[i].load(std::memory_order_relaxed) == stopped[i]);

	counters = nullptr;
	ret = munmap(window, 0x1000);
	assert(!ret);
}))

DEFINE_TEST(sigkill_of_zombie_keeps_exit_status, ([] {
	pid_t pid = fork();
	assert(pid >= 0);
	if(!pid)
		_exit(7);

	// Wait for the child to exit without reaping it.
	siginfo_t info = {};
	int ret = waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOWAIT);
	assert(!ret);

	ret = kill(pid, SIGKILL);
	assert(!ret);

	int status = reapWithTimeout(pid);
	assert(WIFEXITED(status));
	assert(WEXITSTATUS(status) == 7);
}))

DEFINE_TEST(sigkill_to_self_does_not_return, ([] {
	pid_t pid = fork();
	assert(pid >= 0);
	if(!pid) {
		kill(getpid(), SIGKILL);
		_exit(0);
	}
	expectKilled(pid);
}))

DEFINE_TEST(sigkill_to_thread_kills_process, ([] {
	pid_t pid = fork();
	assert(pid >= 0);
	if(!pid) {
		pthread_t thread;
		int ret = pthread_create(&thread, nullptr, pauseForever, nullptr);
		assert(!ret);
		pthread_kill(thread, SIGKILL);
		pauseForever(nullptr);
	}
	expectKilled(pid);
}))

// Note that this takes the system down if init is not protected from SIGKILL.
DEFINE_TEST(sigkill_to_init_is_ignored, ([] {
	if(kill(1, 0))
		skip_test("not allowed to signal init");

	int ret = kill(1, SIGKILL);
	assert(!ret);
	ret = kill(1, 0);
	assert(!ret);

	expectInitReapsOrphans();
}))

// Note that this stops init for good if it is not protected from SIGSTOP.
DEFINE_TEST(sigstop_to_init_is_ignored, ([] {
	if(kill(1, 0))
		skip_test("not allowed to signal init");

	int ret = kill(1, SIGSTOP);
	assert(!ret);
	expectInitReapsOrphans();
}))
