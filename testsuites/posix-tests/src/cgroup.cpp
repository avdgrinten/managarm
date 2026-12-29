#include <assert.h>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <string>
#include <string_view>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>

#include <linux/magic.h>

#include "testsuite.hpp"

namespace {

constexpr char cgroupMount[] = "/sys/fs/cgroup";

void makeTestCgroup(const std::string &path) {
	struct statfs fs;
	if (geteuid() || statfs(cgroupMount, &fs) || fs.f_type != CGROUP2_SUPER_MAGIC)
		skip_test("requires root and a cgroup2 mount at /sys/fs/cgroup");
	if (mkdir(path.c_str(), 0755) == 0)
		return;
	if (errno == EROFS || errno == EACCES || errno == EPERM)
		skip_test("requires permission to create cgroups under /sys/fs/cgroup");
	assert(!"failed to create the test cgroup");
}

std::string readText(int fd) {
	std::string result;
	char buffer[64];
	while (true) {
		auto count = read(fd, buffer, sizeof(buffer));
		assert(count >= 0);
		if (!count)
			return result;
		result.append(buffer, count);
	}
}

std::string readMembership(int fd) {
	auto text = '\n' + readText(fd);
	auto start = text.find("\n0::");
	assert(start != std::string::npos);
	++start;
	auto end = text.find('\n', start);
	assert(end != std::string::npos);
	return text.substr(start, end - start + 1);
}

void reapSuccess(pid_t pid) {
	int status;
	assert(waitpid(pid, &status, 0) == pid);
	assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

void sendDescriptor(int socket, int fd) {
	char byte = 0;
	iovec payload{&byte, sizeof(byte)};
	alignas(cmsghdr) char control[CMSG_SPACE(sizeof(fd))]{};
	msghdr message{};
	message.msg_iov = &payload;
	message.msg_iovlen = 1;
	message.msg_control = control;
	message.msg_controllen = sizeof(control);
	auto header = CMSG_FIRSTHDR(&message);
	header->cmsg_level = SOL_SOCKET;
	header->cmsg_type = SCM_RIGHTS;
	header->cmsg_len = CMSG_LEN(sizeof(fd));
	std::memcpy(CMSG_DATA(header), &fd, sizeof(fd));
	assert(sendmsg(socket, &message, 0) == 1);
}

int receiveDescriptor(int socket) {
	int fd;
	char byte;
	iovec payload{&byte, sizeof(byte)};
	alignas(cmsghdr) char control[CMSG_SPACE(sizeof(fd))]{};
	msghdr message{};
	message.msg_iov = &payload;
	message.msg_iovlen = 1;
	message.msg_control = control;
	message.msg_controllen = sizeof(control);
	assert(recvmsg(socket, &message, 0) == 1);
	assert(!(message.msg_flags & MSG_CTRUNC));
	auto header = CMSG_FIRSTHDR(&message);
	assert(header && header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS);
	assert(header->cmsg_len == CMSG_LEN(sizeof(fd)));
	std::memcpy(&fd, CMSG_DATA(header), sizeof(fd));
	return fd;
}

} // namespace

DEFINE_TEST(
    cgroup_process_membership, ([] {
	    auto relative = "/posix-tests-" + std::to_string(getpid()) + ".scope";
	    auto path = std::string{cgroupMount} + relative;
	    auto procsPath = path + "/cgroup.procs";
	    makeTestCgroup(path);
	    int procs = open(procsPath.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
	    assert(procs >= 0 && readText(procs).empty());
	    assert(open(procsPath.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0644) == -1 && errno == EEXIST);
	    int readOnly = open(procsPath.c_str(), O_RDONLY | O_CLOEXEC);
	    assert(readOnly >= 0);
	    assert(write(readOnly, "0", 1) == -1 && errno == EBADF);
	    close(readOnly);
	    assert(write(procs, "0\n0", 3) == -1 && errno == EINVAL);
#ifdef __managarm__
	    // Linux stops at the NUL. Managarm validates every byte in the write.
	    assert(write(procs, "0\0", 2) == -1 && errno == EINVAL);
#endif
	    constexpr std::string_view overflow = "999999999999999999999999";
	    assert(write(procs, overflow.data(), overflow.size()) == -1 && errno == EINVAL);
	    assert(readText(procs).empty());
	    pid_t unprivileged = fork();
	    assert(unprivileged >= 0);
	    if (!unprivileged) {
		    assert(seteuid(1000) == 0);
		    assert(open(procsPath.c_str(), O_WRONLY | O_CLOEXEC) == -1 && errno == EACCES);
		    assert(write(procs, "0", 1) == 1);
		    int membership = open("/proc/self/cgroup", O_RDONLY | O_CLOEXEC);
		    assert(membership >= 0 && readMembership(membership) == "0::" + relative + '\n');
		    _exit(0);
	    }
	    reapSuccess(unprivileged);

	    int ready[2], release[2];
	    assert(pipe(ready) == 0 && pipe(release) == 0);
	    pid_t pid = fork();
	    assert(pid >= 0);
	    if (!pid) {
		    close(ready[0]);
		    close(release[1]);
		    close(procs);
		    std::thread worker{[&] {
			    pid_t tid = gettid();
			    assert(write(ready[1], &tid, sizeof(tid)) == sizeof(tid));
			    char byte;
			    assert(read(release[0], &byte, 1) == 1);
			    pid_t grandchild = fork();
			    assert(grandchild >= 0);
			    if (!grandchild) {
				    auto expected = "0::" + relative;
				    int inherited = open("/proc/self/cgroup", O_RDONLY | O_CLOEXEC);
				    assert(inherited >= 0 && readMembership(inherited) == expected + '\n');
				    execl(
				        "/bin/sh",
				        "sh",
				        "-c",
				        "while IFS= read -r line; do [ \"$line\" = \"$1\" ] && exit 0; done "
				        "</proc/self/cgroup; exit 1",
				        "sh",
				        expected.c_str(),
				        nullptr
				    );
				    _exit(127);
			    }
			    reapSuccess(grandchild);
		    }};
#ifdef __managarm__
		    // Managarm reports the live group's membership even after its leader exits.
		    worker.detach();
		    pthread_exit(nullptr);
#else
		    // Keep the leader alive so procfs reports the migrated group's placement.
		    worker.join();
		    _exit(0);
#endif
	    }
	    close(ready[1]);
	    close(release[0]);
	    pid_t tid;
	    assert(read(ready[0], &tid, sizeof(tid)) == sizeof(tid));
	    close(ready[0]);
	    assert(tid != pid);

	    auto procPath = "/proc/" + std::to_string(pid);
#ifdef __managarm__
	    // The leader deliberately exits on Managarm, so wait for its fd directory to empty.
	    auto leaderFds = procPath + "/fd";
	    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
	    while (true) {
		    struct stat st;
		    assert(stat(leaderFds.c_str(), &st) == 0);
		    if (!st.st_size)
			    break;
		    assert(std::chrono::steady_clock::now() < deadline);
		    std::this_thread::sleep_for(std::chrono::milliseconds{1});
	    }
#endif
	    assert(waitpid(pid, nullptr, WNOHANG) == 0);
	    int membership = open((procPath + "/cgroup").c_str(), O_RDONLY | O_CLOEXEC);
	    assert(membership >= 0);
	    auto initial = readMembership(membership);
	    assert(initial.starts_with("0::/") && initial != "0::" + relative + '\n');

	    auto writeTid = std::to_string(tid) + '\n';
	    assert(
	        write(procs, writeTid.data(), writeTid.size()) == static_cast<ssize_t>(writeTid.size())
	    );
	    auto member = std::to_string(pid) + '\n';
	    assert(lseek(procs, 1, SEEK_SET) == 1 && readText(procs) == member.substr(1));
	    assert(lseek(procs, 0, SEEK_SET) == 0 && readText(procs) == member);
	    assert(
	        lseek(membership, 0, SEEK_SET) == 0
	        && readMembership(membership) == "0::" + relative + '\n'
	    );
	    assert(rmdir(path.c_str()) == -1 && errno == EBUSY);

	    assert(write(release[1], "x", 1) == 1);
	    close(release[1]);
	    siginfo_t info;
	    assert(waitid(P_PID, pid, &info, WEXITED | WNOWAIT) == 0 && info.si_pid == pid);
	    assert(lseek(procs, -1, SEEK_CUR) == static_cast<off_t>(member.size()) - 1);
	    assert(readText(procs).empty());
	    assert(lseek(procs, 0, SEEK_SET) == 0 && readText(procs).empty());
#ifdef __managarm__
	    // Linux may accept a zombie PID without moving any threads.
	    auto writePid = std::to_string(pid);
	    assert(write(procs, writePid.data(), writePid.size()) == -1 && errno == ESRCH);
#endif
	    assert(rmdir(path.c_str()) == 0);
	    assert(
	        lseek(membership, 0, SEEK_SET) == 0
	        && readMembership(membership) == "0::" + relative + " (deleted)\n"
	    );
	    assert(mkdir(path.c_str(), 0755) == 0);
#ifdef __managarm__
	    // Managarm returns ENOENT here. Linux kernfs returns ENODEV for the stale fd.
	    constexpr int staleError = ENOENT;
#else
	    constexpr int staleError = ENODEV;
#endif
	    assert(write(procs, "0", 1) == -1 && errno == staleError);
	    assert(rmdir(path.c_str()) == 0);

	    close(membership);
	    close(procs);
	    reapSuccess(pid);
    })
)

DEFINE_TEST(
    cgroup_delegated_subgroup, ([] {
	    constexpr uid_t uid = 1000;
	    constexpr gid_t gid = 1000;
	    auto service = std::string{cgroupMount} + "/posix-tests-delegate-"
	                   + std::to_string(getpid()) + ".service";
	    auto subgroup = service + "/init.scope";
	    makeTestCgroup(service);
	    assert(mkdir(subgroup.c_str(), 0755) == 0);
	    auto handOff = [&](const std::string &path, mode_t mode) {
		    int fd = open(path.c_str(), O_PATH | O_CLOEXEC);
		    assert(fd >= 0);
		    assert(fchownat(fd, "", uid, gid, AT_EMPTY_PATH) == 0);
#ifdef __managarm__
		    // Require fd-based chmod on Managarm. Older Linux setups use the path fallback.
		    assert(fchmodat(fd, "", mode, AT_EMPTY_PATH) == 0);
#else
		    if (fchmodat(fd, "", mode, AT_EMPTY_PATH) == -1) {
			    // Linux kernels and libc versions predating this flag can use the path.
			    assert(errno == EINVAL || errno == EOPNOTSUPP || errno == ENOSYS);
			    assert(chmod(path.c_str(), mode) == 0);
		    }
#endif
		    struct stat st;
		    assert(fstat(fd, &st) == 0);
		    assert(st.st_uid == uid && st.st_gid == gid && (st.st_mode & 07777) == mode);
		    close(fd);
	    };
	    handOff(service, 0755);
	    handOff(service + "/cgroup.procs", 0644);
	    handOff(service + "/cgroup.subtree_control", 0644);
	    handOff(subgroup, 0755);
	    auto subgroupProcs = subgroup + "/cgroup.procs";
	    handOff(subgroupProcs, 07644);
	    auto subgroupControllers = subgroup + "/cgroup.controllers";
	    assert(chown(subgroupControllers.c_str(), uid, 0) == 0);

	    int sockets[2];
	    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
	    pid_t pid = fork();
	    assert(pid >= 0);
	    if (!pid) {
		    close(sockets[0]);
		    int attach = open(subgroupProcs.c_str(), O_WRONLY | O_CLOEXEC);
		    assert(attach >= 0 && write(attach, "0", 1) == 1);
		    auto rootControlPath = subgroup + "/cgroup.subtree_control";
		    int rootControl = open(rootControlPath.c_str(), O_WRONLY | O_CLOEXEC);
		    assert(rootControl >= 0);
		    assert(setgroups(0, nullptr) == 0 && setgid(gid) == 0 && setuid(uid) == 0);
		    assert(chmod(subgroupControllers.c_str(), 03755) == 0);
		    struct stat controllerStats;
		    assert(stat(subgroupControllers.c_str(), &controllerStats) == 0);
		    assert((controllerStats.st_mode & 07777) == 01755);
		    assert(chown(rootControlPath.c_str(), -1, -1) == 0);
		    assert(chown(rootControlPath.c_str(), uid, -1) == -1 && errno == EPERM);
		    assert(chown(rootControlPath.c_str(), -1, gid) == -1 && errno == EPERM);
		    assert(open(rootControlPath.c_str(), O_WRONLY | O_CLOEXEC) == -1 && errno == EACCES);
#ifdef __managarm__
		    // Whitespace is a valid no-op on Managarm, so it tests the existing fd's write access.
		    assert(write(rootControl, " \n", 2) == 2);
		    auto userControlPath = service + "/cgroup.subtree_control";
		    int userControl = open(userControlPath.c_str(), O_WRONLY | O_CLOEXEC);
		    assert(userControl >= 0 && fchmod(userControl, 0444) == 0);
		    assert(open(userControlPath.c_str(), O_WRONLY | O_CLOEXEC) == -1 && errno == EACCES);
		    assert(write(userControl, " \n", 2) == 2);
		    close(userControl);
#endif
		    close(rootControl);
		    assert(write(attach, "0", 1) == 1);
		    assert(fchmod(attach, 0444) == 0);
		    assert(write(attach, "0", 1) == 1);
		    assert(open(subgroupProcs.c_str(), O_WRONLY | O_CLOEXEC) == -1 && errno == EACCES);
		    assert(fchmod(attach, 0644) == 0);
		    assert(
		        fchownat(attach, "", 0, static_cast<gid_t>(-1), AT_EMPTY_PATH) == -1
		        && errno == EPERM
		    );

		    auto app = service + "/app.slice";
		    assert(mkdir(app.c_str(), 0755) == 0);
		    auto appProcsPath = app + "/cgroup.procs";
		    int appProcs = open(appProcsPath.c_str(), O_WRONLY | O_CLOEXEC);
		    assert(appProcs >= 0 && fchmod(appProcs, 0444) == 0);
		    assert(open(appProcsPath.c_str(), O_WRONLY | O_CLOEXEC) == -1 && errno == EACCES);
		    assert(write(appProcs, "0", 1) == 1);
		    assert(write(attach, "0", 1) == 1);
		    sendDescriptor(sockets[1], appProcs);
		    close(appProcs);
		    close(attach);
		    char byte;
		    assert(read(sockets[1], &byte, 1) == 1);
		    close(sockets[1]);
		    assert(rmdir(app.c_str()) == 0);
		    _exit(0);
	    }
	    close(sockets[1]);
	    int received = receiveDescriptor(sockets[0]);
	    // The privileged receiver is outside the subtree and cannot lend its authority to the
	    // opener.
	    assert(write(received, "0", 1) == -1 && errno == EACCES);
	    close(received);
	    assert(write(sockets[0], "x", 1) == 1);
	    close(sockets[0]);
	    reapSuccess(pid);
	    assert(rmdir(subgroup.c_str()) == 0);
	    assert(rmdir(service.c_str()) == 0);
    })
)

DEFINE_TEST(
    cgroup_delegation_boundary, ([] {
	    constexpr uid_t delegateUid = 1000;
	    constexpr uid_t otherUid = 1001;
	    auto boundary = std::string{cgroupMount} + "/posix-tests-boundary-"
	                    + std::to_string(getpid()) + ".slice";
	    makeTestCgroup(boundary);
#ifdef __managarm__
	    // A Linux test mount can expose a delegated subtree with different ownership.
	    struct stat root;
	    assert(stat(cgroupMount, &root) == 0);
	    assert(root.st_uid == 0 && root.st_gid == 0 && (root.st_mode & 0777) == 0755);
#endif

	    auto makeScope = [](const std::string &path, uid_t uid) {
		    assert(mkdir(path.c_str(), 0700) == 0);
		    assert(chown(path.c_str(), uid, uid) == 0);
		    assert(chmod(path.c_str(), 0755) == 0);
		    auto procs = path + "/cgroup.procs";
		    assert(chown(procs.c_str(), uid, uid) == 0);
		    return procs;
	    };
	    auto source = boundary + "/source.scope";
	    auto sibling = boundary + "/sibling.scope";
	    auto other = boundary + "/other.scope";
	    auto outside = boundary + "/outside.scope";
	    auto sourceProcs = makeScope(source, delegateUid);
	    auto siblingProcs = makeScope(sibling, delegateUid);
	    auto otherProcs = makeScope(other, otherUid);
	    auto outsideProcs = makeScope(outside, 0);

	    auto attachAsRoot = [](const std::string &path, const std::string &pid) {
		    int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
		    assert(
		        fd >= 0 && write(fd, pid.data(), pid.size()) == static_cast<ssize_t>(pid.size())
		    );
		    close(fd);
	    };
	    auto expectMembers = [](const std::string &path, const std::string &members) {
		    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
		    assert(fd >= 0 && readText(fd) == members);
		    close(fd);
	    };

	    int release[2];
	    assert(pipe(release) == 0);
	    pid_t outsider = fork();
	    assert(outsider >= 0);
	    if (!outsider) {
		    close(release[1]);
		    char byte;
		    assert(read(release[0], &byte, 1) == 0);
		    _exit(0);
	    }
	    close(release[0]);
	    auto outsiderPid = std::to_string(outsider);
	    attachAsRoot(outsideProcs, outsiderPid);

	    pid_t delegate = fork();
	    assert(delegate >= 0);
	    if (!delegate) {
		    close(release[1]);
		    attachAsRoot(sourceProcs, "0");
		    assert(setgid(delegateUid) == 0 && setuid(delegateUid) == 0);

		    // Both files are writable by the delegate. The common ancestor belongs to root.
		    int siblingFd = open(siblingProcs.c_str(), O_WRONLY | O_CLOEXEC);
		    assert(siblingFd >= 0);
		    assert(write(siblingFd, "0", 1) == -1 && errno == EACCES);
		    close(siblingFd);
		    expectMembers(sourceProcs, std::to_string(getpid()) + '\n');
		    expectMembers(siblingProcs, {});
		    assert(open(otherProcs.c_str(), O_WRONLY | O_CLOEXEC) == -1 && errno == EACCES);
		    assert(open(outsideProcs.c_str(), O_WRONLY | O_CLOEXEC) == -1 && errno == EACCES);

		    int sourceFd = open(sourceProcs.c_str(), O_WRONLY | O_CLOEXEC);
		    assert(sourceFd >= 0);
		    assert(
		        write(sourceFd, outsiderPid.data(), outsiderPid.size()) == -1 && errno == EACCES
		    );
		    close(sourceFd);
		    expectMembers(sourceProcs, std::to_string(getpid()) + '\n');
		    expectMembers(outsideProcs, outsiderPid + '\n');
		    _exit(0);
	    }
	    reapSuccess(delegate);
	    close(release[1]);
	    reapSuccess(outsider);
	    for (const auto &scope : {source, sibling, other, outside})
		    assert(rmdir(scope.c_str()) == 0);
	    assert(rmdir(boundary.c_str()) == 0);
    })
)

DEFINE_TEST(cgroup_population_events, ([] {
	            auto parent = std::string{cgroupMount} + "/posix-tests-events-"
	                          + std::to_string(getpid()) + ".slice";
	            auto first = parent + "/first.scope";
	            auto second = parent + "/second.scope";
	            makeTestCgroup(parent);
	            assert(mkdir(first.c_str(), 0755) == 0 && mkdir(second.c_str(), 0755) == 0);

	            // Keep a separate queue for each cgroup so we can check which ones were notified.
	            auto watchEvents = [](const std::string &path) {
		            int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
		            assert(fd >= 0);
		            int wd = inotify_add_watch(
		                fd, (path + "/cgroup.events").c_str(), IN_MODIFY | IN_DELETE_SELF
		            );
		            assert(wd >= 0);
		            return std::pair{fd, wd};
	            };
	            auto parentWatch = watchEvents(parent);
	            auto firstWatch = watchEvents(first);
	            auto secondWatch = watchEvents(second);

	            auto expectNotification =
	                [](std::pair<int, int> watch, uint32_t expectedMask = 0, bool more = false) {
		                auto [fd, wd] = watch;
		                char buffer[sizeof(inotify_event) + NAME_MAX + 1];
		                if (expectedMask) {
			                pollfd pollFd{fd, POLLIN, 0};
			                assert(poll(&pollFd, 1, 5000) == 1 && (pollFd.revents & POLLIN));
			                auto count =
			                    read(fd, buffer, more ? sizeof(inotify_event) : sizeof(buffer));
			                assert(count >= static_cast<ssize_t>(sizeof(inotify_event)));
			                inotify_event event;
			                std::memcpy(&event, buffer, sizeof(event));
			                assert(static_cast<size_t>(count) == sizeof(event) + event.len);
			                assert(event.wd == wd && (event.mask & expectedMask) == expectedMask);
		                }
		                if (!more)
			                assert(read(fd, buffer, sizeof(buffer)) == -1 && errno == EAGAIN);
	                };

	            int events = open((parent + "/cgroup.events").c_str(), O_RDONLY | O_CLOEXEC);
	            assert(events >= 0);
	            auto expectPopulation = [&](bool populated) {
		            assert(lseek(events, 0, SEEK_SET) == 0);
		            auto values = '\n' + readText(events);
		            assert(
		                values.find(populated ? "\npopulated 1\n" : "\npopulated 0\n")
		                != std::string::npos
		            );
#ifdef __managarm__
		            // Older Linux kernels can expose cgroup.events without a freezer field.
		            assert(values.find("\nfrozen 0\n") != std::string::npos);
#endif
	            };
	            expectPopulation(false);

	            int release[2];
	            assert(pipe(release) == 0);
	            pid_t pid = fork();
	            assert(pid >= 0);
	            if (!pid) {
		            close(release[1]);
		            char byte;
		            assert(read(release[0], &byte, 1) == 0);
		            _exit(0);
	            }
	            close(release[0]);

	            auto target = std::to_string(pid);
	            auto attach = [&](const std::string &path) {
		            int procs = open((path + "/cgroup.procs").c_str(), O_WRONLY | O_CLOEXEC);
		            assert(procs >= 0);
		            assert(
		                write(procs, target.data(), target.size())
		                == static_cast<ssize_t>(target.size())
		            );
		            close(procs);
	            };
	            attach(first);
	            expectNotification(parentWatch, IN_MODIFY);
	            expectNotification(firstWatch, IN_MODIFY);
	            expectNotification(secondWatch);
	            expectPopulation(true);

	            attach(second);
	            expectNotification(firstWatch, IN_MODIFY);
	            expectNotification(secondWatch, IN_MODIFY);
	            expectNotification(parentWatch);
	            expectPopulation(true);

	            close(release[1]);
#ifdef __managarm__
	            // Race final exit against removal and check the notifications in mutation order.
	            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
	            while (rmdir(second.c_str()) == -1) {
		            assert(errno == EBUSY && std::chrono::steady_clock::now() < deadline);
		            std::this_thread::yield();
	            }
	            expectNotification(secondWatch, IN_MODIFY, true);
	            expectNotification(secondWatch, IN_DELETE_SELF, true);
	            expectNotification(secondWatch, IN_IGNORED);
	            close(secondWatch.first);
#endif
	            reapSuccess(pid);
	            expectNotification(parentWatch, IN_MODIFY);
	            expectNotification(firstWatch);
#ifndef __managarm__
	            // Linux can send additional watch-retirement events, so consume the change before
	            // deletion.
	            expectNotification(secondWatch, IN_MODIFY);
	            assert(rmdir(second.c_str()) == 0);
	            close(secondWatch.first);
#endif
	            expectPopulation(false);

	            assert(rmdir(first.c_str()) == 0);
	            assert(rmdir(parent.c_str()) == 0);
	            for (auto watch : {parentWatch, firstWatch}) {
#ifdef __managarm__
		            expectNotification(watch, IN_DELETE_SELF, true);
		            expectNotification(watch, IN_IGNORED);
#endif
		            close(watch.first);
	            }
	            close(events);
            }))
