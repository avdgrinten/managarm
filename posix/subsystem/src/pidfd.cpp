#include <async/recurring-event.hpp>
#include <helix/dispatcher-pool.hpp>
#include <helix/ipc.hpp>
#include <fcntl.h>
#include <print>
#include <string.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>

#include "pidfd.hpp"
#include "process.hpp"

namespace pidfd {

void OpenFile::serve(smarter::shared_ptr<OpenFile> file) {
	helix::UniqueLane lane;
	std::tie(lane, file->passthrough_) = helix::createStream();
	helix::DispatcherPool::global().detach(protocols::fs::servePassthrough(std::move(lane),
			smarter::shared_ptr<File>{file}, &File::fileOperations, file->cancelServe_));
}

OpenFile::OpenFile(std::weak_ptr<ThreadGroup> proc, bool nonBlock)
: FileWithDefaults{FileKind::pidfd,  StructName::get("pidfd"), nullptr,
	SpecialLink::makeSpecialLink(VfsType::regular, 0777), defaultPipeLikeSeek},
	nonBlock_{nonBlock}, process_{std::move(proc)} { }

async::result<std::expected<size_t, Error>>
OpenFile::readSome(Process *, void *, size_t, async::cancellation_token) {
	co_return std::unexpected{Error::illegalArguments};
}

async::result<frg::expected<Error, PollWaitResult>>
OpenFile::pollWait(Process *, uint64_t inSeq, int pollMask,
		async::cancellation_token cancellation) {
	auto p = process_.lock();
	if(!p && (pollMask & (EPOLLIN | EPOLLRDNORM)))
		co_return PollWaitResult(1, (EPOLLIN | EPOLLRDNORM) & pollMask);
	if(!isOpen())
		co_return Error::fileClosed;

	if(inSeq > 1) {
		co_return Error::illegalArguments;
	} else if(inSeq == 1 || !(pollMask & (EPOLLIN | EPOLLRDNORM))) {
		co_await async::suspend_indefinitely(cancellation);
	} else {
		while(p->notifyType() != NotifyType::terminated) {
			if(!isOpen())
				co_return Error::fileClosed;

			if (!co_await p->awaitNotifyTypeChange(cancellation))
				break;
		}
	}

	// p is null if the process was already reaped and pollMask lacks EPOLLIN.
	co_return PollWaitResult(1, (p && p->notifyType() == NotifyType::terminated ? EPOLLIN | EPOLLRDNORM : 0) & pollMask);
}

async::result<frg::expected<Error, PollStatusResult>>
OpenFile::pollStatus(Process *) {
	auto p = process_.lock();
	if(!p)
		co_return PollStatusResult{1, EPOLLIN | EPOLLRDNORM};

	bool terminated = p->notifyType() == NotifyType::terminated;
	co_return PollStatusResult(terminated, terminated ? EPOLLIN | EPOLLRDNORM : 0);
}

async::result<std::string> OpenFile::getFdInfo() {
	auto p = process_.lock();
	if(!p)
		co_return "Pid:\t-1\n";

	int pid = p->pid();
	if(p->notifyType() == NotifyType::terminated)
		pid = -1;
	co_return std::format("Pid:\t{}\n", pid);
}

async::result<int> OpenFile::getFileFlags() {
	int flags = O_RDWR;
	if(nonBlock_)
		flags |= O_NONBLOCK;
	co_return flags;
}

async::result<void> OpenFile::setFileFlags(int flags) {
	// Like Linux, apply O_NONBLOCK even if other flags cannot be changed.
	if(flags & ~O_NONBLOCK)
		std::println("posix: setFileFlags on pidfd ignores flags {:#x}", flags & ~O_NONBLOCK);
	nonBlock_ = flags & O_NONBLOCK;
	co_return;
}

void OpenFile::handleClose() {
	cancelServe_.cancel();
	passthrough_ = {};
}

int OpenFile::pid() const {
	auto p = process_.lock();
	if(!p)
		return -1;
	return p->pid();
}

std::shared_ptr<ThreadGroup> OpenFile::threadGroup() {
	return process_.lock();
}

} // namespace pidfd

smarter::shared_ptr<File, FileHandle> createPidfdFile(std::weak_ptr<ThreadGroup> proc, bool nonBlock) {
	auto file = smarter::make_shared<pidfd::OpenFile>(proc, nonBlock);
	file->setupWeakFile(file);
	pidfd::OpenFile::serve(file);
	return File::constructHandle(std::move(file));
}

