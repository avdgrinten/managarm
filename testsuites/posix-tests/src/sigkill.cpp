#include <assert.h>
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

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
