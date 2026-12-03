#include <assert.h>
#include <chrono>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <pthread.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#include "testsuite.hpp"

namespace {

void check_fd_directory_stat(bool keepWorker) {
	int ready[2];
	assert(pipe(ready) == 0);

	pid_t pid = fork();
	assert(pid >= 0);
	if(!pid) {
		char byte;
		assert(read(ready[0], &byte, 1) == 1);
		close(ready[1]);
		if(!keepWorker)
			_exit(0);

		std::thread{[fd = ready[0]] {
			char release;
			assert(read(fd, &release, 1) == 1);
		}}.detach();
		pthread_exit(nullptr);
	}
	close(ready[0]);

	char path[64];
	snprintf(path, sizeof(path), "/proc/%d/fd", pid);
	int fd = open(path, O_RDONLY | O_DIRECTORY);
	assert(fd >= 0);

	struct stat st;
	assert(fstat(fd, &st) == 0 && st.st_size > 0);
	// A procfs snapshot can keep the child's pipe writer alive past close().
	assert(write(ready[1], "x", 1) == 1);
	if(keepWorker) {
		auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
		while(true) {
			assert(stat(path, &st) == 0);
			if(st.st_size == 0)
				break;
			assert(std::chrono::steady_clock::now() < deadline);
			std::this_thread::sleep_for(std::chrono::milliseconds{1});
		}
		assert(waitpid(pid, nullptr, WNOHANG) == 0);
	} else {
		close(ready[1]);
		siginfo_t info;
		assert(waitid(P_PID, pid, &info, WEXITED | WNOWAIT) == 0);
		assert(info.si_pid == pid);
	}

	assert(fstat(fd, &st) == 0);
	assert(S_ISDIR(st.st_mode) && st.st_size == 0);
	assert(stat(path, &st) == 0);
	assert(S_ISDIR(st.st_mode) && st.st_size == 0);

	if(keepWorker) {
		assert(write(ready[1], "x", 1) == 1);
		close(ready[1]);
	}
	int status;
	assert(waitpid(pid, &status, 0) == pid);
	assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

	assert(fstat(fd, &st) == -1 && errno == ENOENT);
	close(fd);
}

} // namespace

DEFINE_TEST(procfs_fd_directory_stat_after_exit, ([] {
	check_fd_directory_stat(false);
}))

DEFINE_TEST(procfs_fd_directory_stat_after_leader_exit, ([] {
	check_fd_directory_stat(true);
}))

DEFINE_TEST(procfs_directory_owner_after_reap, ([] {
	const auto uid = geteuid() ? geteuid() : 1000;
	const auto gid = geteuid() ? getegid() : 1000;
	int ready[2], release[2];
	assert(pipe(ready) == 0 && pipe(release) == 0);

	pid_t pid = fork();
	assert(pid >= 0);
	if(!pid) {
		close(ready[0]);
		close(release[1]);
		char changed = setegid(gid) == 0 && seteuid(uid) == 0;
		assert(write(ready[1], &changed, 1) == 1);
		if(changed) {
			char byte;
			assert(read(release[0], &byte, 1) == 1);
		}
		_exit(0);
	}
	close(ready[1]);
	close(release[0]);

	char changed;
	assert(read(ready[0], &changed, 1) == 1);
	close(ready[0]);
	int task = -1, fdinfo = -1;
	if(changed) {
		auto base = "/proc/" + std::to_string(pid);
		task = open((base + "/task").c_str(), O_RDONLY | O_DIRECTORY);
		fdinfo = open((base + "/fdinfo").c_str(), O_RDONLY | O_DIRECTORY);
		assert(task >= 0 && fdinfo >= 0);
		assert(write(release[1], "x", 1) == 1);
	}
	close(release[1]);

	int status;
	assert(waitpid(pid, &status, 0) == pid);
	assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	if(!changed)
		skip_test("requires permission to set the child's effective IDs");

	for(int fd : {task, fdinfo}) {
		struct stat st;
		assert(fstat(fd, &st) == 0);
		assert(S_ISDIR(st.st_mode));
		assert(st.st_uid == uid && st.st_gid == gid);
		close(fd);
	}
}))

DEFINE_TEST(procfs_status_after_wait, ([] {
	pid_t pid = fork();
	assert(pid >= 0);

	if(!pid) {
		_exit(0);
	}

	char path[64];
	snprintf(path, sizeof(path), "/proc/%d/status", pid);
	int fd = open(path, O_RDONLY);
	assert(fd >= 0);

	char task_path[64];
	snprintf(task_path, sizeof(task_path), "/proc/%d/task/%d/status", pid, pid);
	int task_fd = open(task_path, O_RDONLY);
	assert(task_fd >= 0);

	siginfo_t dummy;
	int ret = waitid(P_PID, pid, &dummy, WEXITED | WNOWAIT);
	assert(ret == 0);

	char buf[64];
	lseek(fd, 0, SEEK_SET);
	ret = read(fd, buf, sizeof(buf) - 1);
	assert(ret > 0);
	lseek(fd, 0, SEEK_SET);

	std::ifstream pid_stream{path};

	bool found_zombie_state = false;
	for (std::string line; std::getline(pid_stream, line); ) {
		if (line.starts_with("State:")) {
			found_zombie_state = true;
			assert(line == "State:\tZ (zombie)");
			break;
		}
	}
	assert(found_zombie_state);

	// Same check for the task status file.
	lseek(task_fd, 0, SEEK_SET);
	ret = read(task_fd, buf, sizeof(buf) - 1);
	assert(ret > 0);
	lseek(task_fd, 0, SEEK_SET);

	std::ifstream tid_stream{task_path};
	found_zombie_state = false;
	for (std::string line; std::getline(tid_stream, line); ) {
		if (line.starts_with("State:")) {
			found_zombie_state = true;
			assert(line == "State:\tZ (zombie)");
			break;
		}
	}
	assert(found_zombie_state);

	int status;
	ret = waitpid(pid, &status, 0);
	assert(ret == pid);

	ret = read(fd, buf, sizeof(buf));
	assert(ret == -1);
	assert(errno == ESRCH);

	ret = read(task_fd, buf, sizeof(buf));
	assert(ret == -1);
	assert(errno == ESRCH);

	close(fd);
	close(task_fd);

	fd = open(path, O_RDONLY);
	assert(fd == -1);
	assert(errno == ENOENT);

	task_fd = open(task_path, O_RDONLY);
	assert(task_fd == -1);
	assert(errno == ENOENT);
}))

static void *thread_main(void *) {
	sleep(1);

	char task_path[64];
	snprintf(task_path, sizeof(task_path), "/proc/%d/task", getpid());
	std::filesystem::path task_dir{task_path};
	assert(std::filesystem::exists(task_dir));
	assert(std::filesystem::is_directory(task_dir));
	fprintf(stderr, "\t%s exists\n", task_path);

	snprintf(task_path, sizeof(task_path), "/proc/%d/task/%d", getpid(), getpid());
	std::filesystem::path main_thread_path{task_path};
	assert(std::filesystem::exists(main_thread_path));
	assert(std::filesystem::is_directory(main_thread_path));
	fprintf(stderr, "\t%s exists\n", task_path);

	snprintf(task_path, sizeof(task_path), "/proc/%d/task/%d", getpid(), gettid());
	std::filesystem::path thread_path{task_path};
	assert(std::filesystem::exists(thread_path));
	assert(std::filesystem::is_directory(thread_path));
	fprintf(stderr, "\t%s exists\n", task_path);

	pthread_exit(nullptr);
}

DEFINE_TEST(procfs_multithread_zombie, ([] {
	pid_t pid = fork();
	assert(pid >= 0);

	if(!pid) {
		pthread_t thread;
		int ret = pthread_create(&thread, nullptr, &thread_main, nullptr);
		assert(ret == 0);

		pthread_exit(nullptr);
	}

	siginfo_t dummy;
	int ret = waitid(P_PID, pid, &dummy, WEXITED | WNOWAIT);
	assert(ret == 0);

	char path[64];
	snprintf(path, sizeof(path), "/proc/%d/status", pid);
	std::ifstream stream{path};
	assert(stream.good());

	bool found_zombie_state = false;
	for (std::string line; std::getline(stream, line); ) {
		if (line.starts_with("State:")) {
			found_zombie_state = true;
			assert(line == "State:\tZ (zombie)");
			break;
		}
	}
	assert(found_zombie_state);

	char task_path[64];
	snprintf(task_path, sizeof(task_path), "/proc/%d/task/%d/status", pid, pid);
	std::ifstream task_stream{task_path};
	assert(task_stream.good());

	found_zombie_state = false;
	for (std::string line; std::getline(task_stream, line); ) {
		if (line.starts_with("State:")) {
			found_zombie_state = true;
			assert(line == "State:\tZ (zombie)");
			break;
		}
	}
	assert(found_zombie_state);

	int status;
	ret = waitpid(pid, &status, 0);
	assert(ret == pid);
}))
