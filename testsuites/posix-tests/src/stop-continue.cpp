#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "testsuite.hpp"

namespace {

int handlerFd = -1;

void writeByteHandler(int) {
	char c = 0;
	(void)write(handlerFd, &c, 1);
}

// Forks a child that calls setup(), then body() and then pauses forever.
// Returns after setup() returned in the child.
template<typename F, typename G>
pid_t forkRunning(F setup, G body) {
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
		setup();
		char c = 0;
		(void)write(fds[1], &c, 1);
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

template<typename F>
pid_t forkPausing(F setup) {
	return forkRunning(setup, [] {});
}

void killAndReap(pid_t pid) {
	int ret = kill(pid, SIGKILL);
	assert(!ret);

	int status = 0;
	pid_t waited = waitpid(pid, &status, 0);
	assert(waited == pid);
	assert(WIFSIGNALED(status));
	assert(WTERMSIG(status) == SIGKILL);
}

void expectStopped(pid_t pid, int signo) {
	int status = 0;
	pid_t waited = waitpid(pid, &status, WUNTRACED);
	assert(waited == pid);
	assert(WIFSTOPPED(status));
	assert(WSTOPSIG(status) == signo);
}

// Like expectStopped() but fails if the child does not stop within 10 s.
void expectStoppedInTime(pid_t pid, int signo) {
	for(int i = 0; i < 10000; i++) {
		int status = 0;
		pid_t waited = waitpid(pid, &status, WUNTRACED | WNOHANG);
		assert(waited >= 0);
		if(waited == pid) {
			assert(WIFSTOPPED(status));
			assert(WSTOPSIG(status) == signo);
			return;
		}
		usleep(1000);
	}
	assert(!"child did not stop within 10 s");
}

void expectContinued(pid_t pid) {
	int status = 0;
	pid_t waited = waitpid(pid, &status, WCONTINUED);
	assert(waited == pid);
	assert(WIFCONTINUED(status));
}

// Waits for a byte that the child writes from writeByteHandler().
void expectByte(int fd) {
	pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
	int ret = poll(&pfd, 1, 10000);
	assert(ret == 1);

	char c;
	ssize_t n = read(fd, &c, 1);
	assert(n == 1);
}

// Expects that the child does not write to the pipe for a while.
void expectNoByte(int fd) {
	pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
	int ret = poll(&pfd, 1, 100);
	assert(!ret);
}

// Never returns to the caller's image: the shell keeps replacing itself by a shell that runs
// the same script.
[[noreturn]] void execForever() {
	const char *script = "exec /bin/sh -c \"$0\" \"$0\"";
	execl("/bin/sh", "sh", "-c", script, script, static_cast<char *>(nullptr));
	_exit(127);
}

void *pauseForever(void *) {
	while(true)
		pause();
	return nullptr;
}

// Blocks SIGCHLD and discards instances that earlier tests left pending.
void blockAndDrainSigchld(sigset_t *former) {
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGCHLD);
	int ret = sigprocmask(SIG_BLOCK, &set, former);
	assert(!ret);

	timespec zero{};
	while(sigtimedwait(&set, nullptr, &zero) == SIGCHLD)
		;
}

bool fetchSigchld(siginfo_t *info, time_t seconds) {
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGCHLD);

	timespec timeout{.tv_sec = seconds, .tv_nsec = 0};
	memset(info, 0, sizeof(siginfo_t));
	return sigtimedwait(&set, info, &timeout) == SIGCHLD;
}

} // namespace anonymous

DEFINE_TEST(sigstop_sigcont, ([] {
	pid_t pid = forkPausing([] {});

	int ret = kill(pid, SIGSTOP);
	assert(!ret);
	expectStopped(pid, SIGSTOP);

	ret = kill(pid, SIGCONT);
	assert(!ret);
	expectContinued(pid);

	killAndReap(pid);
}))

DEFINE_TEST(sigkill_while_stopped, ([] {
	pid_t pid = forkPausing([] {});

	int ret = kill(pid, SIGSTOP);
	assert(!ret);
	expectStopped(pid, SIGSTOP);

	killAndReap(pid);
}))

DEFINE_TEST(sigtstp_default_stops, ([] {
	// SIGTSTP does not stop members of orphaned process groups, so give the child its own group.
	pid_t pid = forkPausing([] {
		int ret = setpgid(0, 0);
		assert(!ret);
	});

	int ret = kill(pid, SIGTSTP);
	assert(!ret);
	expectStopped(pid, SIGTSTP);

	ret = kill(pid, SIGCONT);
	assert(!ret);
	expectContinued(pid);

	killAndReap(pid);
}))

DEFINE_TEST(sigtstp_handler_does_not_stop, ([] {
	int fds[2];
	int ret = pipe(fds);
	assert(!ret);

	pid_t pid = forkPausing([&] {
		handlerFd = fds[1];
		struct sigaction sa{};
		sa.sa_handler = writeByteHandler;
		int ret = sigaction(SIGTSTP, &sa, nullptr);
		assert(!ret);
	});

	ret = kill(pid, SIGTSTP);
	assert(!ret);
	expectByte(fds[0]);

	int status = 0;
	pid_t waited = waitpid(pid, &status, WUNTRACED | WNOHANG);
	assert(!waited);

	killAndReap(pid);
	close(fds[0]);
	close(fds[1]);
}))

DEFINE_TEST(sigcont_handler_runs_after_continue, ([] {
	int fds[2];
	int ret = pipe(fds);
	assert(!ret);

	pid_t pid = forkPausing([&] {
		handlerFd = fds[1];
		struct sigaction sa{};
		sa.sa_handler = writeByteHandler;
		int ret = sigaction(SIGCONT, &sa, nullptr);
		assert(!ret);
	});

	ret = kill(pid, SIGSTOP);
	assert(!ret);
	expectStopped(pid, SIGSTOP);

	ret = kill(pid, SIGCONT);
	assert(!ret);
	expectContinued(pid);
	expectByte(fds[0]);

	killAndReap(pid);
	close(fds[0]);
	close(fds[1]);
}))

DEFINE_TEST(sigcont_default_while_running, ([] {
	int fds[2];
	int ret = pipe(fds);
	assert(!ret);

	pid_t pid = forkPausing([&] {
		handlerFd = fds[1];
		struct sigaction sa{};
		sa.sa_handler = writeByteHandler;
		int ret = sigaction(SIGUSR1, &sa, nullptr);
		assert(!ret);
	});

	// SIGCONT neither terminates a running process nor makes it report a continue.
	ret = kill(pid, SIGCONT);
	assert(!ret);
	ret = kill(pid, SIGUSR1);
	assert(!ret);
	expectByte(fds[0]);

	int status = 0;
	pid_t waited = waitpid(pid, &status, WCONTINUED | WNOHANG);
	assert(!waited);

	killAndReap(pid);
	close(fds[0]);
	close(fds[1]);
}))

DEFINE_TEST(sigcont_cancels_pending_sigstop, ([] {
	int fds[2];
	int ret = pipe(fds);
	assert(!ret);

	pid_t pid = forkPausing([&] {
		handlerFd = fds[1];
		struct sigaction sa{};
		sa.sa_handler = writeByteHandler;
		int ret = sigaction(SIGUSR1, &sa, nullptr);
		assert(!ret);
	});

	// Whether or not the child already stopped, it has to run after the SIGCONT.
	ret = kill(pid, SIGSTOP);
	assert(!ret);
	ret = kill(pid, SIGCONT);
	assert(!ret);
	ret = kill(pid, SIGUSR1);
	assert(!ret);
	expectByte(fds[0]);

	killAndReap(pid);
	close(fds[0]);
	close(fds[1]);
}))

DEFINE_TEST(waitid_stopped_continued, ([] {
	pid_t pid = forkPausing([] {});

	int ret = kill(pid, SIGSTOP);
	assert(!ret);

	// WNOWAIT leaves the stop to be reported again.
	for(int flags : {WSTOPPED | WNOWAIT, WSTOPPED}) {
		siginfo_t info = {};
		ret = waitid(P_PID, (id_t)pid, &info, flags);
		assert(!ret);
		assert(info.si_signo == SIGCHLD);
		assert(info.si_pid == pid);
		assert(info.si_code == CLD_STOPPED);
		assert(info.si_status == SIGSTOP);
	}

	siginfo_t info = {};
	ret = waitid(P_PID, (id_t)pid, &info, WSTOPPED | WNOHANG);
	assert(!ret);
	assert(!info.si_pid);

	ret = kill(pid, SIGCONT);
	assert(!ret);

	info = {};
	ret = waitid(P_PID, (id_t)pid, &info, WCONTINUED);
	assert(!ret);
	assert(info.si_signo == SIGCHLD);
	assert(info.si_pid == pid);
	assert(info.si_code == CLD_CONTINUED);
	assert(info.si_status == SIGCONT);

	killAndReap(pid);
}))

DEFINE_TEST(sigchld_on_stop_and_continue, ([] {
	sigset_t former;
	blockAndDrainSigchld(&former);

	pid_t pid = forkPausing([] {});

	int ret = kill(pid, SIGSTOP);
	assert(!ret);
	expectStopped(pid, SIGSTOP);

	siginfo_t info;
	bool fetched = fetchSigchld(&info, 10);
	assert(fetched);
	assert(info.si_pid == pid);
	assert(info.si_code == CLD_STOPPED);
	assert(info.si_status == SIGSTOP);

	ret = kill(pid, SIGCONT);
	assert(!ret);
	expectContinued(pid);

	fetched = fetchSigchld(&info, 10);
	assert(fetched);
	assert(info.si_pid == pid);
	assert(info.si_code == CLD_CONTINUED);
	assert(info.si_status == SIGCONT);

	// Do not leave the SIGCHLD of the termination pending.
	killAndReap(pid);
	fetched = fetchSigchld(&info, 10);
	assert(fetched);
	assert(info.si_pid == pid);

	ret = sigprocmask(SIG_SETMASK, &former, nullptr);
	assert(!ret);
}))

DEFINE_TEST(sigchld_nocldstop, ([] {
	sigset_t former;
	blockAndDrainSigchld(&former);

	struct sigaction sa{};
	struct sigaction formerSa;
	sa.sa_handler = SIG_DFL;
	sa.sa_flags = SA_NOCLDSTOP;
	int ret = sigaction(SIGCHLD, &sa, &formerSa);
	assert(!ret);

	struct sigaction current;
	ret = sigaction(SIGCHLD, nullptr, &current);
	assert(!ret);
	assert(current.sa_flags & SA_NOCLDSTOP);

	pid_t pid = forkPausing([] {});

	// The stop and the continue are still reported by wait().
	ret = kill(pid, SIGSTOP);
	assert(!ret);
	expectStopped(pid, SIGSTOP);

	ret = kill(pid, SIGCONT);
	assert(!ret);
	expectContinued(pid);

	// Neither state change generated SIGCHLD.
	siginfo_t info;
	bool fetched = fetchSigchld(&info, 0);
	assert(!fetched);

	// Do not leave the SIGCHLD of the termination pending.
	killAndReap(pid);
	fetched = fetchSigchld(&info, 10);
	assert(fetched);
	assert(info.si_pid == pid);

	ret = sigaction(SIGCHLD, &formerSa, nullptr);
	assert(!ret);
	ret = sigprocmask(SIG_SETMASK, &former, nullptr);
	assert(!ret);
}))

DEFINE_TEST(sigstop_multithreaded, ([] {
	// One thread of the child blocks in pause() while another one sleeps in a loop.
	pid_t pid = forkPausing([] {
		pthread_t thread;
		int ret = pthread_create(&thread, nullptr, [](void *) -> void * {
			while(true)
				usleep(1000);
			return nullptr;
		}, nullptr);
		assert(!ret);
	});

	for(int i = 0; i < 3; i++) {
		int ret = kill(pid, SIGSTOP);
		assert(!ret);
		expectStopped(pid, SIGSTOP);

		ret = kill(pid, SIGCONT);
		assert(!ret);
		expectContinued(pid);
	}

	killAndReap(pid);
}))

DEFINE_TEST(sigkill_sigstop_cannot_be_caught_or_blocked, ([] {
	for(int signo : {SIGKILL, SIGSTOP}) {
		struct sigaction sa{};
		sa.sa_handler = SIG_IGN;
		errno = 0;
		int ret = sigaction(signo, &sa, nullptr);
		assert(ret == -1);
		assert(errno == EINVAL);

		struct sigaction current;
		ret = sigaction(signo, nullptr, &current);
		assert(!ret);
		assert(current.sa_handler == SIG_DFL);
	}

	sigset_t set;
	sigset_t former;
	sigemptyset(&set);
	sigaddset(&set, SIGKILL);
	sigaddset(&set, SIGSTOP);
	int ret = sigprocmask(SIG_BLOCK, &set, &former);
	assert(!ret);

	sigset_t current;
	ret = sigprocmask(SIG_BLOCK, nullptr, &current);
	assert(!ret);
	assert(!sigismember(&current, SIGKILL));
	assert(!sigismember(&current, SIGSTOP));

	ret = sigprocmask(SIG_SETMASK, &former, nullptr);
	assert(!ret);
}))

DEFINE_TEST(sigstop_during_sigwait, ([] {
	int fds[2];
	int ret = pipe(fds);
	assert(!ret);

	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);

	pid_t pid = forkRunning([&] {
		int ret = sigprocmask(SIG_BLOCK, &set, nullptr);
		assert(!ret);
	}, [&] {
		int signo;
		int ret = sigwait(&set, &signo);
		assert(!ret);
		assert(signo == SIGUSR1);
		char c = 0;
		(void)write(fds[1], &c, 1);
	});

	// Give the child time to block.
	usleep(100'000);
	ret = kill(pid, SIGSTOP);
	assert(!ret);
	expectStoppedInTime(pid, SIGSTOP);

	// The signal that the child waits for does not let it run while it is stopped.
	ret = kill(pid, SIGUSR1);
	assert(!ret);
	expectNoByte(fds[0]);

	ret = kill(pid, SIGCONT);
	assert(!ret);
	expectContinued(pid);
	expectByte(fds[0]);

	killAndReap(pid);
	close(fds[0]);
	close(fds[1]);
}))

DEFINE_TEST(sigstop_delays_handler_until_sigcont, ([] {
	int fds[2];
	int ret = pipe(fds);
	assert(!ret);

	pid_t pid = forkPausing([&] {
		handlerFd = fds[1];
		struct sigaction sa{};
		sa.sa_handler = writeByteHandler;
		int ret = sigaction(SIGUSR1, &sa, nullptr);
		assert(!ret);
	});

	// Give the child time to block in pause().
	usleep(100'000);
	ret = kill(pid, SIGSTOP);
	assert(!ret);
	expectStoppedInTime(pid, SIGSTOP);

	ret = kill(pid, SIGUSR1);
	assert(!ret);
	expectNoByte(fds[0]);

	ret = kill(pid, SIGCONT);
	assert(!ret);
	expectContinued(pid);
	expectByte(fds[0]);

	killAndReap(pid);
	close(fds[0]);
	close(fds[1]);
}))

DEFINE_TEST(sigstop_to_self_stops_before_returning, ([] {
	int fds[2];
	int ret = pipe(fds);
	assert(!ret);

	pid_t pid = forkRunning([] {}, [&] {
		raise(SIGSTOP);
		char c = 0;
		(void)write(fds[1], &c, 1);
	});

	expectStoppedInTime(pid, SIGSTOP);
	expectNoByte(fds[0]);

	ret = kill(pid, SIGCONT);
	assert(!ret);
	expectContinued(pid);
	expectByte(fds[0]);

	killAndReap(pid);
	close(fds[0]);
	close(fds[1]);
}))

DEFINE_TEST(sigstop_to_thread_stops_process, ([] {
	pid_t pid = forkRunning([] {}, [] {
		pthread_t thread;
		int ret = pthread_create(&thread, nullptr, pauseForever, nullptr);
		assert(!ret);
		ret = pthread_kill(thread, SIGSTOP);
		assert(!ret);
	});

	expectStoppedInTime(pid, SIGSTOP);

	int ret = kill(pid, SIGCONT);
	assert(!ret);
	expectContinued(pid);

	killAndReap(pid);
}))

DEFINE_TEST(sigstop_races_execve, ([] {
	pid_t pid = fork();
	assert(pid >= 0);
	if(!pid) {
		// Earlier tests may leave signals blocked.
		sigset_t empty;
		sigemptyset(&empty);
		sigprocmask(SIG_SETMASK, &empty, nullptr);
		execForever();
	}

	// The stop must not get lost in an execve(), which the child is in nearly all the time.
	for(int i = 0; i < 40; i++) {
		// Hit a different stage of some execve() in each iteration.
		usleep(i * 500);
		int ret = kill(pid, SIGSTOP);
		assert(!ret);
		expectStoppedInTime(pid, SIGSTOP);

		ret = kill(pid, SIGCONT);
		assert(!ret);
		expectContinued(pid);
	}

	killAndReap(pid);
}))

DEFINE_TEST(sigcont_races_sigstop, ([] {
	int fds[2];
	int ret = pipe(fds);
	assert(!ret);

	// The second thread keeps the stop from completing at once.
	pid_t pid = forkPausing([&] {
		handlerFd = fds[1];
		struct sigaction sa{};
		sa.sa_handler = writeByteHandler;
		int ret = sigaction(SIGUSR1, &sa, nullptr);
		assert(!ret);

		pthread_t thread;
		ret = pthread_create(&thread, nullptr, [](void *) -> void * {
			while(true)
				usleep(1000);
			return nullptr;
		}, nullptr);
		assert(!ret);
	});

	for(int i = 0; i < 20; i++) {
		ret = kill(pid, SIGSTOP);
		assert(!ret);
		ret = kill(pid, SIGCONT);
		assert(!ret);

		// Whether or not all threads stopped before the SIGCONT, the child runs afterwards
		// and no stop is left to be reported.
		ret = kill(pid, SIGUSR1);
		assert(!ret);
		expectByte(fds[0]);

		int status = 0;
		pid_t waited = waitpid(pid, &status, WUNTRACED | WNOHANG);
		assert(!waited);
	}

	// A later stop is reported as usual.
	ret = kill(pid, SIGSTOP);
	assert(!ret);
	expectStoppedInTime(pid, SIGSTOP);

	ret = kill(pid, SIGCONT);
	assert(!ret);
	expectContinued(pid);

	killAndReap(pid);
	close(fds[0]);
	close(fds[1]);
}))

DEFINE_TEST(sigstop_while_stopped_keeps_first_stop_signal, ([] {
	int fds[2];
	int ret = pipe(fds);
	assert(!ret);

	// SIGTSTP does not stop members of orphaned process groups, so give the child its own group.
	pid_t pid = forkPausing([&] {
		int ret = setpgid(0, 0);
		assert(!ret);

		handlerFd = fds[1];
		struct sigaction sa{};
		sa.sa_handler = writeByteHandler;
		ret = sigaction(SIGUSR1, &sa, nullptr);
		assert(!ret);
	});

	ret = kill(pid, SIGTSTP);
	assert(!ret);

	// WNOWAIT leaves the stop to be reported again.
	siginfo_t info = {};
	for(int i = 0; i < 10000; i++) {
		info = {};
		ret = waitid(P_PID, static_cast<id_t>(pid), &info, WSTOPPED | WNOWAIT | WNOHANG);
		assert(!ret);
		if(info.si_pid)
			break;
		usleep(1000);
	}
	assert(info.si_pid == pid);
	assert(info.si_code == CLD_STOPPED);
	assert(info.si_status == SIGTSTP);

	ret = kill(pid, SIGSTOP);
	assert(!ret);

	info = {};
	ret = waitid(P_PID, static_cast<id_t>(pid), &info, WSTOPPED | WNOHANG);
	assert(!ret);
	assert(info.si_pid == pid);
	assert(info.si_code == CLD_STOPPED);
	assert(info.si_status == SIGTSTP);

	info = {};
	ret = waitid(P_PID, static_cast<id_t>(pid), &info, WSTOPPED | WNOHANG);
	assert(!ret);
	assert(!info.si_pid);

	// The SIGSTOP does not stop the child again once it is continued.
	ret = kill(pid, SIGCONT);
	assert(!ret);
	expectContinued(pid);

	ret = kill(pid, SIGUSR1);
	assert(!ret);
	expectByte(fds[0]);

	int status = 0;
	pid_t waited = waitpid(pid, &status, WUNTRACED | WNOHANG);
	assert(!waited);

	killAndReap(pid);
	close(fds[0]);
	close(fds[1]);
}))
