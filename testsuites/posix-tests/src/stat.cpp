#include <cassert>
#include <cstdlib>
#include <errno.h>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include <frg/scope_exit.hpp>

#include "testsuite.hpp"

DEFINE_TEST(stat_pipe, ([] {
	int fds[2];
	int e = pipe(fds);
	assert(!e);

	struct stat res;
	e = fstat(fds[0], &res);
	assert(!e);
	assert(S_ISFIFO(res.st_mode));
	e = fstat(fds[1], &res);
	assert(!e);
	assert(S_ISFIFO(res.st_mode));

	close(fds[0]);
	close(fds[1]);
}))

DEFINE_TEST(create_mode_preserves_file_type, ([] {
	char scratch[] = "/tmp/posix-tests-mode-XXXXXX";
	assert(mkdtemp(scratch));
	auto file = std::string{scratch} + "/file";
	auto dir = std::string{scratch} + "/dir";
	auto fifo = std::string{scratch} + "/fifo";
	auto oldUmask = umask(0027);
	frg::scope_exit cleanup{[&] {
		umask(oldUmask);
		unlink(fifo.c_str());
		rmdir(dir.c_str());
		unlink(file.c_str());
		rmdir(scratch);
	}};

	int fd = open(file.c_str(), O_CREAT | O_EXCL | O_WRONLY, S_IFDIR | 0666);
	assert(fd >= 0);
	struct stat st;
	assert(fstat(fd, &st) == 0);
	assert((st.st_mode & (S_IFMT | 0777)) == (S_IFREG | 0640));
	close(fd);

	assert(chmod(scratch, 0700) == 0);
	assert(mkdir(dir.c_str(), S_IFREG | S_ISUID | S_ISGID | S_ISVTX | 0777) == 0);
	assert(stat(dir.c_str(), &st) == 0);
	assert((st.st_mode & (S_IFMT | 07777)) == (S_IFDIR | S_ISVTX | 0750));

	mode_t fifoMode = 0666;
#if defined(__managarm__)
	// Managarm sends mkfifo requests separately from mknod requests.
	fifoMode |= S_IFREG;
#endif
	assert(mkfifo(fifo.c_str(), fifoMode) == 0);
	assert(stat(fifo.c_str(), &st) == 0);
	assert((st.st_mode & (S_IFMT | 0777)) == (S_IFIFO | 0640));
}))

