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

// Forks a child that calls setup() and then pauses forever.
// Returns after setup() returned in the child.
template<typename F>
pid_t forkPausing(F setup) {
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
