#include <async/cancellation.hpp>
#include <charconv>
#include <functional>
#include <linux/magic.h>
#include <print>
#include <shared_mutex>
#include <string.h>
#include <sstream>
#include <iomanip>

#include "cgroupfs.hpp"
#include "common.hpp"
#include "process.hpp"
#include "procfs.hpp"
#include "protocols/fs/common.hpp"
#include <core/clock.hpp>
#include <frg/mutex.hpp>
#include <helix/dispatcher-pool.hpp>

#include <bitset>
#include <sys/epoll.h>

namespace procfs {

SuperBlock procfsSuperblock;

namespace {

// Procfs metadata follows the represented process, not the process that
// created or is inspecting its procfs entries. Linux exempts 0555 process
// directories from the non-dumpable root-ownership fallback.
void setProcessOwner(FileStats &stats, ThreadGroup *group, bool directory = false) {
	auto [uid, gid] = group->procfsOwnerIds(directory && stats.mode == 0555);
	stats.uid = uid;
	stats.gid = gid;
}

FileStats directoryStats(mode_t mode, timespec createdAt, DirectoryOwner owner = {}) {
	FileStats stats{};
	stats.mode = mode;
	stats.numLinks = 2;
	stats.uid = owner.uid;
	stats.gid = owner.gid;
	stats.atimeSecs = stats.mtimeSecs = stats.ctimeSecs = createdAt.tv_sec;
	stats.atimeNanos = stats.mtimeNanos = stats.ctimeNanos = createdAt.tv_nsec;
	return stats;
}

FileStats directoryStats(ThreadGroup *group, mode_t mode, timespec createdAt) {
	auto stats = directoryStats(mode, createdAt);
	if(group)
		setProcessOwner(stats, group, true);
	return stats;
}

// Threads that exited have no open files.
std::unordered_map<int, FileDescriptor> snapshotFileTableOf(Process *process) {
	auto fileContext = process->fileContext();
	if(!fileContext)
		return {};
	return fileContext->snapshotFileTable();
}

// Leaf lock; unlinked entries are destroyed after releasing it.
std::shared_mutex treeMutex;

} // anonymous namespace

// ----------------------------------------------------------------------------
// LinkCompare implementation.
// ----------------------------------------------------------------------------

bool LinkCompare::operator() (const smarter::shared_ptr<Link, LinkRc> &a, const smarter::shared_ptr<Link, LinkRc> &b) const {
	return a->getName() < b->getName();
}

bool LinkCompare::operator() (const smarter::shared_ptr<Link, LinkRc> &link, const std::string &name) const {
	return link->getName() < name;
}

bool LinkCompare::operator() (const std::string &name, const smarter::shared_ptr<Link, LinkRc> &link) const {
	return name < link->getName();
}

// ----------------------------------------------------------------------------
// RegularFile implementation.
// ----------------------------------------------------------------------------

void RegularFile::serve(smarter::shared_ptr<RegularFile> file) {
//TODO:		assert(!file->_passthrough);

	helix::UniqueLane lane;
	std::tie(lane, file->_passthrough) = helix::createStream();
	helix::DispatcherPool::global().detach(protocols::fs::servePassthrough(std::move(lane),
			file, &File::fileOperations, file->_cancelServe));
}

RegularFile::RegularFile(std::shared_ptr<MountView> mount, smarter::shared_ptr<FsLink, LinkRc> link)
: FileWithDefaults{FileKind::unknown,  StructName::get("procfs.attr"), std::move(mount), std::move(link)},
		_cached{false}, _offset{0} { }

void RegularFile::handleClose() {
	_cancelServe.cancel();
}

async::result<frg::expected<Error, off_t>> RegularFile::seek(off_t offset, VfsSeek whence) {
	co_await _mutex.async_lock();
	frg::unique_lock lock{frg::adopt_lock, _mutex};

	// Like Linux' seq_lseek(), reject negative file positions.
	if(whence == VfsSeek::relative) {
		int64_t result;
		if(__builtin_add_overflow(static_cast<int64_t>(_offset), offset, &result) || result < 0)
			co_return Error::illegalArguments;
		_offset = result;
	} else if(whence == VfsSeek::absolute) {
		if(offset < 0)
			co_return Error::illegalArguments;
		_offset = offset;
	} else if(whence == VfsSeek::eof) {
		// TODO: Unimplemented!
		assert(whence == VfsSeek::eof);
	}

	// rewinding all the way invalidates caching; this is necessary for propagating errors like ESRCH
	if (_offset == 0)
		_cached = false;

	co_return _offset;
}

async::result<frg::expected<Error, off_t>> RegularFile::getPosition() {
	co_await _mutex.async_lock();
	frg::unique_lock lock{frg::adopt_lock, _mutex};
	co_return _offset;
}

async::result<std::expected<size_t, Error>>
RegularFile::readSome(Process *process, void *data, size_t max_length, async::cancellation_token) {
	if(!max_length)
		co_return 0;

	co_await _mutex.async_lock();
	frg::unique_lock lock{frg::adopt_lock, _mutex};

	if(!_cached) {
		auto node = static_cast<RegularNode *>(associatedLink()->getTarget().get());
		// TODO(geert): We assume this can't block (probably wrong).
		auto result = co_await node->show(process);
		if (!result)
			co_return std::unexpected{result.error()};

		_buffer = result.value();
		_cached = true;
	}

	if(_offset >= _buffer.size())
		co_return 0;
	size_t chunk = std::min(_buffer.size() - _offset, max_length);
	memcpy(data, _buffer.data() + _offset, chunk);
	_offset += chunk;
	co_return chunk;
}

async::result<frg::expected<Error, size_t>>
RegularFile::writeAll(Process *, const void *data, size_t length) {
	if(!length)
		co_return 0;

	auto node = static_cast<RegularNode *>(associatedLink()->getTarget().get());
	co_await node->store(std::string{reinterpret_cast<const char *>(data), length});
	co_return length;
}

async::result<frg::expected<Error, PollStatusResult>>
RegularFile::pollStatus(Process *) {
	co_return PollStatusResult{1, EPOLLIN | EPOLLRDNORM};
}

async::result<frg::expected<Error, PollWaitResult>>
RegularFile::pollWait(Process *, uint64_t sequence, int mask,
		async::cancellation_token cancellation) {
	(void)mask;

	if(sequence > 1)
		co_return Error::illegalArguments;

	if(sequence)
		co_await async::suspend_indefinitely(cancellation);
	co_return PollWaitResult{1, EPOLLIN | EPOLLRDNORM};
}

helix::BorrowedDescriptor RegularFile::getPassthroughLane() {
	return _passthrough;
}

// ----------------------------------------------------------------------------
// DirectoryFile implementation.
// ----------------------------------------------------------------------------

void DirectoryFile::serve(smarter::shared_ptr<DirectoryFile> file) {
//TODO:		assert(!file->_passthrough);

	helix::UniqueLane lane;
	std::tie(lane, file->_passthrough) = helix::createStream();
	helix::DispatcherPool::global().detach(protocols::fs::servePassthrough(std::move(lane),
			file, &File::fileOperations, file->_cancelServe));
}

DirectoryFile::DirectoryFile(std::shared_ptr<MountView> mount, smarter::shared_ptr<FsLink, LinkRc> link)
: FileWithDefaults{FileKind::unknown,  StructName::get("procfs.dir"), std::move(mount), std::move(link)},
		_node{static_cast<DirectoryNode *>(associatedLink()->getTarget().get())} { }

void DirectoryFile::handleClose() {
	_cancelServe.cancel();
}

async::result<std::expected<protocols::fs::ReadEntriesResult, managarm::fs::Errors>> DirectoryFile::readEntries() {
	std::lock_guard positionLock{_positionMutex};

	if(auto entry = nextDotEntry(_dots, 0, 0); entry)
		co_return *entry;

	std::string name;
	{
		std::shared_lock lock{treeMutex};
		// Continue after the last name such that concurrent insertions and removals are tolerated.
		auto it = _lastName ? _node->_entries.upper_bound(*_lastName) : _node->_entries.begin();
		if(it == _node->_entries.end())
			co_return std::unexpected(managarm::fs::Errors::END_OF_FILE);
		name = (*it)->getName();
	}
	_lastName = name;
	_numEntries++;

	co_return protocols::fs::ReadEntriesResult{
		.name = name,
		.inode = 0,
		.offset = static_cast<long>(2 + _numEntries)
	};
}

helix::BorrowedDescriptor DirectoryFile::getPassthroughLane() {
	return _passthrough;
}

// ----------------------------------------------------------------------------
// Link implementation.
// ----------------------------------------------------------------------------

Link::Link(smarter::shared_ptr<FsNode> target)
: _target{std::move(target)} { }

Link::Link(smarter::shared_ptr<FsLink, LinkRc> owner, std::string name, smarter::shared_ptr<FsNode> target)
: _owner{std::move(owner)}, _name{std::move(name)}, _target{std::move(target)} {
	assert(_owner);
	assert(!_name.empty());
}

smarter::shared_ptr<FsLink, LinkRc> Link::getParent() {
	return _owner;
}

std::string Link::getName() {
	// The root link does not have a name.
	assert(_owner);
	return _name;
}

smarter::shared_ptr<FsNode> Link::getTarget() {
	return _target;
}

void Link::unlinkSelf() {
	assert(_target->getType() == VfsType::directory);

	auto node = smarter::static_pointer_cast<DirectoryNode>(_owner->getTarget());
	auto err = node->directUnlink(_name);
	assert(err == Error::success);
}

// ----------------------------------------------------------------------------
// RegularNode implementation.
// ----------------------------------------------------------------------------

RegularNode::RegularNode() : FsNode(&procfsSuperblock, 0) {}

VfsType RegularNode::getType() {
	return VfsType::regular;
}

async::result<frg::expected<Error, FileStats>> RegularNode::getStats() {
	// TODO: Store a file creation time.
	auto now = clk::getRealtime();

	FileStats stats;
	stats.inodeNumber = 0; // FIXME
	stats.numLinks = 1;
	stats.fileSize = 4096; // Same as in Linux.
	stats.mode = 0666; // TODO: Some files can be written.
	stats.uid = 0;
	stats.gid = 0;
	stats.atimeSecs = now.tv_sec;
	stats.atimeNanos = now.tv_nsec;
	stats.mtimeSecs = now.tv_sec;
	stats.mtimeNanos = now.tv_nsec;
	stats.ctimeSecs = now.tv_sec;
	stats.ctimeNanos = now.tv_nsec;
	co_return stats;
}

async::result<frg::expected<Error, FileStats>> RegularNode::getStatsInternal(ThreadGroup *tg) {
	// TODO: Store a file creation time.
	auto now = clk::getRealtime();

	FileStats stats;
	stats.inodeNumber = 0; // FIXME
	stats.numLinks = 1;
	stats.fileSize = 4096; // Same as in Linux.
	stats.mode = 0666; // TODO: Some files can be written.
	setProcessOwner(stats, tg);
	stats.atimeSecs = now.tv_sec;
	stats.atimeNanos = now.tv_nsec;
	stats.mtimeSecs = now.tv_sec;
	stats.mtimeNanos = now.tv_nsec;
	stats.ctimeSecs = now.tv_sec;
	stats.ctimeNanos = now.tv_nsec;
	co_return stats;
}

async::result<frg::expected<Error, smarter::shared_ptr<File, FileHandle>>>
RegularNode::open(Process *, std::shared_ptr<MountView> mount, smarter::shared_ptr<FsLink, LinkRc> link,
		SemanticFlags semantic_flags) {
	if(semantic_flags & ~(semanticNonBlock | semanticRead | semanticWrite)){
		std::cout << "\e[31mposix: procfs RegularNode open() received illegal arguments:"
			<< std::bitset<32>(semantic_flags)
			<< "\nOnly semanticNonBlock (0x1), semanticRead (0x2) and semanticWrite(0x4) are allowed.\e[39m"
			<< std::endl;
		co_return Error::illegalArguments;
	}

	auto file = smarter::make_shared<RegularFile>(std::move(mount), std::move(link));
	file->setupWeakFile(file);
	RegularFile::serve(file);
	co_return File::constructHandle(std::move(file));
}

FutureMaybe<smarter::shared_ptr<FsNode>> SuperBlock::createRegular(Process *) {
	std::cout << "posix: createRegular on procfs Superblock unsupported" << std::endl;
	co_return nullptr;
}

async::result<frg::expected<Error, smarter::shared_ptr<FsLink, LinkRc>>>
SuperBlock::rename(FsLink *, FsLink *, std::string) {
	co_return Error::noSuchFile;
};

async::result<frg::expected<Error, FsStats>> SuperBlock::getFsStats() {
	FsStats stats{};
	stats.fsType = PROC_SUPER_MAGIC;
	co_return stats;
}

// ----------------------------------------------------------------------------
// DirectoryNode implementation.
// ----------------------------------------------------------------------------

smarter::shared_ptr<Link, LinkRc> DirectoryNode::createRootDirectory() {
	auto node = makeFsShared<DirectoryNode>();
	auto the_node = node.get();
	auto link = makeFsShared<Link>(std::move(node));

	auto self_link = makeFsShared<Link>(link, "self", makeFsShared<SelfLink>());
	auto self_thread_link = makeFsShared<Link>(link, "thread-self", makeFsShared<SelfThreadLink>());
	{
		std::unique_lock lock{treeMutex};
		the_node->_entries.insert(std::move(self_link));
		the_node->_entries.insert(std::move(self_thread_link));
	}

	the_node->directMkregular(link.get(), "uptime", makeFsShared<UptimeNode>());
	the_node->directMknode(link.get(), "mounts", makeFsShared<MountsLink>());

	auto sysLink = the_node->directMkdir(link.get(), "sys");
	auto sys = smarter::static_pointer_cast<DirectoryNode>(sysLink->getTarget());
	auto kernelLink = sys->directMkdir(sysLink.get(), "kernel");
	auto kernel = smarter::static_pointer_cast<DirectoryNode>(kernelLink->getTarget());
	auto randomLink = kernel->directMkdir(kernelLink.get(), "random");
	auto random = smarter::static_pointer_cast<DirectoryNode>(randomLink->getTarget());

	kernel->directMkregular(kernelLink.get(), "ostype", makeFsShared<OstypeNode>());
	kernel->directMkregular(kernelLink.get(), "osrelease", makeFsShared<OsreleaseNode>());
	kernel->directMkregular(kernelLink.get(), "arch", makeFsShared<ArchNode>());
	kernel->directMkregular(kernelLink.get(), "hostname", makeFsShared<HostnameNode>());

	random->directMkregular(randomLink.get(), "boot_id", makeFsShared<BootIdNode>());

	return link;
}

DirectoryNode::DirectoryNode(std::weak_ptr<ThreadGroup> owner)
: FsNode{&procfsSuperblock}, _owner{std::move(owner)}, _createdAt{clk::getRealtime()} { }

DirectoryNode::DirectoryNode(std::shared_ptr<const std::atomic<DirectoryOwner>> retainedOwner)
: FsNode{&procfsSuperblock}, _retainedOwner{std::move(retainedOwner)}, _createdAt{clk::getRealtime()} { }

smarter::shared_ptr<Link, LinkRc> DirectoryNode::directMkregular(FsLink *parent, std::string name,
		smarter::shared_ptr<RegularNode> regular) {
	auto link = makeFsShared<Link>(parent->sharedFromThis(), std::move(name), std::move(regular));
	directInsert(link);
	return link;
}

smarter::shared_ptr<Link, LinkRc> DirectoryNode::directMkdir(FsLink *parent, std::string name) {
	auto node = makeFsShared<DirectoryNode>(_owner);
	auto link = makeFsShared<Link>(parent->sharedFromThis(), std::move(name), std::move(node));
	directInsert(link);
	return link;
}

void DirectoryNode::directInsert(smarter::shared_ptr<Link, LinkRc> link) {
	std::unique_lock lock{treeMutex};
	assert(_entries.find(link->getName()) == _entries.end());
	_entries.insert(std::move(link));
}

smarter::shared_ptr<Link, LinkRc> DirectoryNode::directMknode(FsLink *parent, std::string name, smarter::shared_ptr<FsNode> node) {
	auto link = makeFsShared<Link>(parent->sharedFromThis(), std::move(name), std::move(node));
	directInsert(link);
	return link;
}

// The caller publishes the directory once it is complete.
smarter::shared_ptr<Link, LinkRc> DirectoryNode::createProcDirectory(FsLink *parent, Process *process) {
	auto node = makeFsShared<DirectoryNode>(process->threadGroup()->weak_from_this());
	auto proc_dir = node.get();
	auto link = makeFsShared<Link>(parent->sharedFromThis(), std::to_string(process->pid()), std::move(node));

	proc_dir->directMknode(link.get(), "exe", makeFsShared<ExeLink>(process));
	proc_dir->directMknode(link.get(), "root", makeFsShared<RootLink>(process));
	proc_dir->directMknode(link.get(), "cwd", makeFsShared<CwdLink>(process));
	proc_dir->directMknode(link.get(), "fd", makeFsShared<FdDirectoryNode>(process));
	proc_dir->directMknode(link.get(), "fdinfo", makeFsShared<FdInfoDirectoryNode>(process));
	proc_dir->directMkregular(link.get(), "maps", makeFsShared<MapNode>(process));
	proc_dir->directMkregular(link.get(), "comm", makeFsShared<CommNode>(process));
	proc_dir->directMkregular(link.get(), "stat", makeFsShared<StatNode>(process));
	proc_dir->directMkregular(link.get(), "statm", makeFsShared<StatmNode>(process));
	proc_dir->directMkregular(link.get(), "status", makeFsShared<ProcessStatusNode>(process->threadGroup()->weak_from_this()));
	proc_dir->directMkregular(
	    link.get(), "cgroup", makeFsShared<CgroupNode>(process->threadGroup()->weak_from_this())
	);
	proc_dir->directMkregular(link.get(), "mounts", makeFsShared<MountsNode>(process));
	proc_dir->directMkregular(link.get(), "mountinfo", makeFsShared<MountInfoNode>(process));

	proc_dir->directMknode(link.get(), "task",
			makeFsShared<DirectoryNode>(process->threadGroup()->procfsDirectoryOwner()));

	return link;
}

smarter::shared_ptr<Link, LinkRc> DirectoryNode::createProcTaskDirectory(FsLink *parent, Process *process) {
	auto pidProcfsLink = process->threadGroup()->procfsLink();
	// Create /proc/[pid] on demand and only publish it once /proc/[pid]/task/[tid] exists,
	// such that /proc/[pid] is never visible incomplete or without any task.
	bool publishPidDirectory = false;
	if (!pidProcfsLink) {
		pidProcfsLink = createProcDirectory(parent, process);
		process->threadGroup()->setProcfsLink(pidProcfsLink);
		publishPidDirectory = true;
	}

	auto proc_dir = static_cast<DirectoryNode *>(pidProcfsLink->getTarget().get());

	smarter::shared_ptr<Link, LinkRc> taskLink;
	{
		std::shared_lock lock{treeMutex};
		auto taskLinkIt = proc_dir->_entries.find(std::string{"task"});
		assert(taskLinkIt != proc_dir->_entries.end());
		taskLink = *taskLinkIt;
	}
	auto task_dir = static_cast<DirectoryNode *>(taskLink->getTarget().get());

	auto tid_node = makeFsShared<DirectoryNode>(process->threadGroup()->weak_from_this());
	auto tid_dir = tid_node.get();
	auto tid_link = makeFsShared<Link>(taskLink->sharedFromThis(), std::to_string(process->tid()),
			std::move(tid_node));

	tid_dir->directMkregular(tid_link.get(), "comm", makeFsShared<CommNode>(process));
	tid_dir->directMkregular(tid_link.get(), "status", makeFsShared<StatusNode>(process->weak_from_this()));

	task_dir->directInsert(tid_link);
	if(publishPidDirectory)
		directInsert(pidProcfsLink);
	return tid_link;
}

VfsType DirectoryNode::getType() {
	return VfsType::directory;
}

async::result<frg::expected<Error, smarter::shared_ptr<FsLink, LinkRc>>> DirectoryNode::link(FsLink *, std::string,
		smarter::shared_ptr<FsNode>) {
	co_return Error::noSuchFile;
}

async::result<frg::expected<Error, FileStats>> DirectoryNode::getStats() {
	auto owner = _owner.lock();
	auto stats = _retainedOwner ? directoryStats(0555, _createdAt, _retainedOwner->load(std::memory_order_relaxed))
			: directoryStats(owner.get(), 0555, _createdAt);

	std::shared_lock lock{treeMutex};
	if(_unlinked)
		stats.uid = stats.gid = 0;
	for(const auto &entry : _entries)
		if(entry->getTarget()->getType() == VfsType::directory)
			++stats.numLinks;
	co_return stats;
}

async::result<frg::expected<Error, smarter::shared_ptr<File, FileHandle>>>
DirectoryNode::open(Process *, std::shared_ptr<MountView> mount, smarter::shared_ptr<FsLink, LinkRc> link,
		SemanticFlags semantic_flags) {
	if(semantic_flags & ~(semanticNonBlock | semanticRead | semanticWrite)){
		std::cout << "\e[31mposix: procfs DirectoryNode open() received illegal arguments:"
			<< std::bitset<32>(semantic_flags)
			<< "\nOnly semanticNonBlock (0x1), semanticRead (0x2) and semanticWrite(0x4) are allowed.\e[39m"
			<< std::endl;
		co_return Error::illegalArguments;
	}

	auto file = smarter::make_shared<DirectoryFile>(std::move(mount), std::move(link));
	file->setupWeakFile(file);
	DirectoryFile::serve(file);
	co_return File::constructHandle(std::move(file));
}

async::result<frg::expected<Error, smarter::shared_ptr<FsLink, LinkRc>>> DirectoryNode::getLink(FsLink *, std::string name) {
	std::shared_lock lock{treeMutex};
	auto it = _entries.find(name);
	if(it == _entries.end())
		co_return Error::noSuchFile;
	co_return *it;
}

async::result<frg::expected<Error>> DirectoryNode::unlink(std::string name) {
	// Like on Linux, procfs entries cannot be unlinked; they disappear with their processes.
	std::shared_lock lock{treeMutex};
	auto it = _entries.find(name);
	if(it == _entries.end())
		co_return Error::noSuchFile;
	if((*it)->getTarget()->getType() == VfsType::directory)
		co_return Error::isDirectory;
	co_return Error::insufficientPermissions;
}

Error DirectoryNode::directUnlink(std::string name) {
	// Dropped after unlocking. Dropping the children breaks their owner references to the directory.
	decltype(_entries)::node_type entry;
	decltype(_entries) children;
	std::unique_lock lock{treeMutex};
	auto it = _entries.find(name);
	if (it == _entries.end())
		return Error::noSuchFile;
	auto dir = static_cast<DirectoryNode *>((*it)->getTarget().get());
	dir->_unlinked = true;
	children = std::exchange(dir->_entries, {});
	entry = _entries.extract(it);
	return Error::success;
}

LinkNode::LinkNode()
: FsNode{&procfsSuperblock} { }

async::result<frg::expected<Error, FileStats>> LinkNode::getStatsInternal(Process *proc) {
	// TODO: Store a file creation time.
	auto now = clk::getRealtime();

	FileStats stats;
	stats.inodeNumber = 0; // FIXME
	stats.numLinks = 1;
	stats.fileSize = 4096; // Same as in Linux.
	stats.mode = 0666; // TODO: Some files can be written.
	setProcessOwner(stats, proc->threadGroup());
	stats.atimeSecs = now.tv_sec;
	stats.atimeNanos = now.tv_nsec;
	stats.mtimeSecs = now.tv_sec;
	stats.mtimeNanos = now.tv_nsec;
	stats.ctimeSecs = now.tv_sec;
	stats.ctimeNanos = now.tv_nsec;
	co_return stats;
}

async::result<std::expected<std::string, Error>> UptimeNode::show(Process *) {
	auto uptime = clk::getTimeSinceBoot();
	// See man 5 proc for more details.
	// Based on the man page from Linux man-pages 6.01, updated on 2022-10-09.
	// TODO: Add time spent in the idle thread here.
	std::stringstream stream;
	stream << uptime.tv_sec << "." << std::setw(2) << std::setfill('0') << (uptime.tv_nsec / 10000000) << std::setw(1) << "0.00" << "\n";
	co_return stream.str();
}

async::result<void> UptimeNode::store(std::string) {
	// TODO: proper error reporting.
	std::cout << "posix: Can't store to a /proc/uptime file" << std::endl;
	co_return;
}

async::result<std::expected<std::string, Error>> OstypeNode::show(Process *) {
	// See man 5 proc for more details.
	// Based on the man page from Linux man-pages 6.01, updated on 2022-10-09.
	std::stringstream stream;
	stream << "Managarm\n";
	co_return stream.str();
}

async::result<void> OstypeNode::store(std::string) {
	// TODO: proper error reporting.
	std::cout << "posix: Can't store to a /proc/sys/kernel/ostype file" << std::endl;
	co_return;
}

async::result<std::expected<std::string, Error>> OsreleaseNode::show(Process *) {
	// See man 5 proc for more details.
	// Based on the man page from Linux man-pages 6.01, updated on 2022-10-09.
	// TODO: The version is a placeholder!
	std::stringstream stream;
	stream << "0.0.1\n";
	co_return stream.str();
}

async::result<void> OsreleaseNode::store(std::string) {
	// TODO: proper error reporting.
	std::cout << "posix: Can't store to a /proc/sys/kernel/osrelease file" << std::endl;
	co_return;
}

async::result<std::expected<std::string, Error>> ArchNode::show(Process *) {
	// See man 5 proc for more details.
	// Based on the man page from Linux man-pages 6.01, updated on 2022-10-09.
	std::stringstream stream;
#if defined(__x86_64__)
	stream << "x86_64\n";
#elif defined(__aarch64__)
	stream << "AArch64\n";
#elif defined(__riscv) && __riscv_xlen == 64
	stream << "riscv64";
#else
	#error "Unknown architecture"
#endif
	co_return stream.str();
}

async::result<void> ArchNode::store(std::string) {
	// TODO: proper error reporting.
	std::cout << "posix: Can't store to a /proc/sys/kernel/arch file" << std::endl;
	co_return;
}

BootIdNode::BootIdNode() {
	uint8_t uuid[16];
	size_t n = 0;
	while(n < 16) {
		size_t chunk;
		HEL_CHECK(helGetRandomBytes(uuid + n, 16 - n, &chunk));
		n += chunk;
	}

	uint32_t a = 0;
	uint16_t b = 0;
	uint16_t c = 0;
	uint8_t d[8] = { 0 };
	memcpy(&a, &uuid[0], sizeof(a));
	memcpy(&b, &uuid[4], sizeof(b));
	memcpy(&c, &uuid[6], sizeof(c));
	memcpy(&d, &uuid[8], sizeof(d));

	bootId_ = std::format(
		"{:08x}-{:04x}-{:04x}-{:02x}{:02x}-{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}",
		a, b, c, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
}

async::result<std::expected<std::string, Error>> BootIdNode::show(Process *) {
	// See man 5 proc for more details.
	// Based on the man page from Linux man-pages 6.01, updated on 2022-10-09.
	co_return bootId_ + "\n";
}

async::result<void> BootIdNode::store(std::string) {
	// TODO: proper error reporting.
	std::cout << "posix: Can't store to a /proc/sys/kernel/random/boot_id file" << std::endl;
	co_return;
}

async::result<std::expected<std::string, Error>> HostnameNode::show(Process *process) {
	// See man 5 proc for more details.
	// Based on the man page from Linux man-pages 6.01, updated on 2022-10-09.
	auto utsContext = process->utsContext();
	if(!utsContext)
		co_return std::unexpected{Error::noSuchProcess};
	co_return utsContext->getHostname() + "\n";
}

async::result<void> HostnameNode::store(std::string) {
	// TODO: proper error reporting.
	std::cout << "posix: Can't store to a /proc/sys/kernel/hostname file" << std::endl;
	co_return;
}

expected<std::string> SelfLink::readSymlink(FsLink *, Process *process) {
	co_return "/proc/" + std::to_string(process->pid());
}

async::result<frg::expected<Error, FileStats>> SelfLink::getStats() {
	FileStats stats = {};
	stats.numLinks = 1;
	stats.mode = 0777;
	co_return stats;
}

expected<std::string> SelfThreadLink::readSymlink(FsLink *, Process *process) {
	co_return "/proc/" + std::to_string(process->pid()) + "/task/" + std::to_string(process->tid());
}

async::result<frg::expected<Error, FileStats>> SelfThreadLink::getStats() {
	FileStats stats = {};
	stats.numLinks = 1;
	stats.mode = 0777;
	co_return stats;
}

ExeLink::ExeLink(Process *process)
	: _process(process->weak_from_this())
	{ }

expected<std::string> ExeLink::readSymlink(FsLink *, Process *) {
	auto p = _process.lock();
	if (!p)
		co_return Error::noSuchProcess;

	co_return p->path();
}

async::result<frg::expected<Error, FileStats>> ExeLink::getStats() {
	auto p = _process.lock();
	if (!p)
		co_return Error::noSuchProcess;

	co_return co_await getStatsInternal(p.get());
}

MapNode::MapNode(Process* process)
	: _process(process->weak_from_this())
	{ }

async::result<std::expected<std::string, Error>> MapNode::show(Process *) {
	auto p = _process.lock();
	if (!p)
		co_return std::unexpected(Error::noSuchProcess);

	// Like on Linux, threads that exited have no mappings.
	auto vmContext = p->vmContext();
	auto fsContext = p->fsContext();
	if (!vmContext || !fsContext)
		co_return std::string{};

	auto areas = co_await vmContext->snapshotAreas();
	std::stringstream stream;
	for (auto &area : areas) {
		stream << std::hex << area.baseAddress();
		stream << "-";
		stream << std::hex << area.baseAddress() + area.size();
		stream << " ";
		stream << (area.isReadable() ? "r" : "-");
		stream << (area.isWritable() ? "w" : "-");
		stream << (area.isExecutable() ? "x" : "-");
		stream << (area.isPrivate() ? "p" : "-");
		stream << " ";
		auto backingFile = area.backingFile();
		if(backingFile && backingFile->associatedMount()) {
			stream << std::setfill('0') << std::setw(8) << area.backingFileOffset();
			stream << " ";
			auto fsNode = backingFile->associatedLink()->getTarget();
			ViewPath viewPath = {backingFile->associatedMount(), backingFile->associatedLink()};
			auto fileStats = co_await fsNode->getStats();
			DeviceId deviceId{};
			if (fsNode->getType() == VfsType::charDevice || fsNode->getType() == VfsType::blockDevice)
				deviceId = fsNode->readDevice();

			stream << std::dec << std::setfill('0') << std::setw(2) << deviceId.first << ":" << deviceId.second;
			stream << " ";
			// The file system may be gone, but its files can still be mapped.
			stream << std::setw(0) << (fileStats ? fileStats.value().inodeNumber : 0);
			stream << "    ";
			stream << viewPath.getPath(fsContext->getRoot());
		} else {
			// TODO: In the case of memfd files, show the name here.
			stream << "00000000 00:00 0";
		}
		stream << "\n";
	}
	co_return stream.str();
}

async::result<void> MapNode::store(std::string) {
	// TODO: proper error reporting.
	std::cout << "posix: Can't store to a /proc/maps file" << std::endl;
	co_return;
}

async::result<frg::expected<Error, FileStats>> MapNode::getStats() {
	auto p = _process.lock();
	if (!p)
		co_return Error::noSuchProcess;

	co_return co_await getStatsInternal(p->threadGroup());
}

CommNode::CommNode(Process* process)
	: _process(process->weak_from_this())
	{ }

async::result<std::expected<std::string, Error>> CommNode::show(Process *) {
	auto p = _process.lock();
	if (!p)
		co_return std::unexpected(Error::noSuchProcess);

	// See man 5 proc for more details.
	// Based on the man page from Linux man-pages 6.01, updated on 2022-10-09.
	std::stringstream stream;
	stream << p->name() << "\n";
	co_return stream.str();
}

async::result<void> CommNode::store(std::string name) {
	auto p = _process.lock();
	if (!p)
		co_return; // TODO: Proper error reporting

	// silently truncate to TASK_COMM_LEN (16), including the null terminator
	p->setName(name.substr(0, 15));
	co_return;
}

async::result<frg::expected<Error, FileStats>> CommNode::getStats() {
	auto p = _process.lock();
	if (!p)
		co_return Error::noSuchProcess;

	co_return co_await getStatsInternal(p->threadGroup());
}

RootLink::RootLink(Process* process)
	: _process(process->weak_from_this())
	{ }

expected<std::string> RootLink::readSymlink(FsLink *, Process *) {
	auto p = _process.lock();
	if (!p)
		co_return Error::noSuchProcess;

	// Like on Linux, threads that exited have no root or working directory.
	auto fsContext = p->fsContext();
	if (!fsContext)
		co_return Error::noSuchFile;
	co_return fsContext->getRoot().getPath(fsContext->getRoot());
}

async::result<frg::expected<Error, FileStats>> RootLink::getStats() {
	auto p = _process.lock();
	if (!p)
		co_return Error::noSuchProcess;

	co_return co_await getStatsInternal(p.get());
}

StatNode::StatNode(Process *process) : _process(process->weak_from_this()) {}

async::result<std::expected<std::string, Error>> StatNode::show(Process *) {
	auto p = _process.lock();
	if (!p)
		co_return std::unexpected(Error::noSuchProcess);

	// Everything that has a value of 0 is likely not implemented yet.
	// See man 5 proc for more details.
	// Based on the man page from Linux man-pages 6.01, updated on 2022-10-09.
	std::stringstream stream;
	stream << p->pid(); // Pid
	stream << " (" << p->name() << ") "; // Name
	stream << "R "; // State
	// This avoids a crash when asking for the parent of init.
	if(auto parent = p->getParent(); parent) {
		stream << parent->pid() << " ";
	} else {
		stream << "0 ";
	}
	// The group has no process group once it was reaped.
	if(auto pg = p->pgPointer(); pg) {
		stream << pg->getHull()->getPid() << " "; // Pgrp
		stream << pg->getSession()->getSessionId() << " "; // SID
	} else {
		stream << "0 0 ";
	}
	stream << "0 "; // tty_nr
	stream << "0 "; // tpgid
	stream << "0 "; // flags
	stream << "0 "; // minflt
	stream << "0 "; // cminflt
	stream << "0 "; // majflt
	stream << "0 "; // cmajflt
	stream << p->threadGroup()->accumulatedUsage().userTime << " "; // utime
	stream << "0 "; // stime
	stream << "0 "; // cutime
	stream << "0 "; // cstime
	stream << "0 "; // priority
	stream << "0 "; // nice
	stream << "1 "; // num_threads
	stream << "0 "; // itrealvalue
	stream << "0 "; // starttime
	stream << "0 "; // vsize
	stream << "0 "; // rss
	stream << "0 "; // rsslim
	stream << "0 "; // startcode
	stream << "0 "; // endcode
	stream << "0 "; // startstack
	stream << "0 "; // kstkesp
	stream << "0 "; // kstkeip
	stream << "0 "; // signal
	stream << "0 "; // blocked
	stream << "0 "; // sigignore
	stream << "0 "; // sigcatch
	stream << "0 "; // wchan
	stream << "0 "; // nswap
	stream << "0 "; // cnswap
	stream << "0 "; // exit_signal
	stream << "0 "; // processor
	stream << "0 "; // rt_priority
	stream << "0 "; // policy
	stream << "0 "; // delayacct_blkio_ticks
	stream << "0 "; // guest_time
	stream << "0 "; // cguest_time
	stream << "0 "; // start_data
	stream << "0 "; // end_data
	stream << "0 "; // start_brk
	stream << "0 "; // arg_start
	stream << "0 "; // arg_end
	stream << "0 "; // env_start
	stream << "0 "; // env_end
	stream << "0\n"; // exitcode
	co_return stream.str();
}

async::result<void> StatNode::store(std::string) {
	// TODO: proper error reporting.
	std::println("Can't store to a /proc/stat file!");
	co_return;
}

async::result<frg::expected<Error, FileStats>> StatNode::getStats() {
	auto p = _process.lock();
	if (!p)
		co_return Error::noSuchProcess;

	co_return co_await getStatsInternal(p->threadGroup());
}

StatmNode::StatmNode(Process *process) : _process(process->weak_from_this()) {}

async::result<std::expected<std::string, Error>> StatmNode::show(Process *) {
	(void)_process;
	// All hardcoded to 0.
	// See man 5 proc for more details.
	// Based on the man page from Linux man-pages 6.01, updated on 2022-10-09.
	std::stringstream stream;
	stream << "0 "; // size
	stream << "0 "; // resident
	stream << "0 "; // shared
	stream << "0 "; // text
	stream << "0 "; // lib
	stream << "0 "; // data
	stream << "0\n"; // dt
	co_return stream.str();
}

async::result<void> StatmNode::store(std::string) {
	// TODO: proper error reporting.
	std::println("Can't store to a /proc/statm file!");
	co_return;
}

async::result<frg::expected<Error, FileStats>> StatmNode::getStats() {
	auto p = _process.lock();
	if (!p)
		co_return Error::noSuchProcess;

	co_return co_await getStatsInternal(p->threadGroup());
}

async::result<std::expected<std::string, Error>> ProcessStatusNode::show(Process *) {
	auto tg = _tg.lock();
	if (!tg)
		co_return std::unexpected{Error::noSuchProcess};

	std::string state = "R (running)";
	if(tg->notifyType() == NotifyType::terminated)
		state = "Z (zombie)";

	// Everything that has a value of N/A is not implemented yet.
	// See man 5 proc for more details.
	// Based on the man page from Linux man-pages 6.01, updated on 2022-10-09.
	std::stringstream stream;
	stream << std::format("State:\t{}\n", state);
	stream << "Tgid: " << tg->pid() << "\n"; // Thread group id, same as gid for now
	stream << "NGid: 0\n"; // NUMA Group ID, 0 if none.
	stream << "Pid: " << tg->pid() << "\n";
	// This avoids a crash when asking for the parent of init.
	if(auto parent = tg->getParent(); parent) {
		stream << "PPid: " << parent->pid() << "\n";
	} else {
		stream << "PPid: 0\n";
	}
	stream << "TracerPid: 0\n"; // We're not being traced, so 0 is fine.
	stream << "Uid: " << tg->uid() << "\n";
	stream << "Gid: " << tg->gid() << "\n";
	stream << "FDSize: " << fileTableSize << "\n";
	stream << "Groups: 0\n"; // We don't implement groups yet, so 0 is fine.
	// Namespace information, unimplemented.
	stream << "NStgid: N/A\n";
	stream << "NSpid: N/A\n";
	stream << "NSpgid: N/A\n";
	stream << "NSsid: N/A\n";
	// End namespace information.
	// VM information, not exposed yet.
	stream << "VmPeak: N/A kB\n";
	stream << "VmSize: N/A kB\n";
	stream << "VmLck: 0 kB\n"; // We don't lock memory.
	stream << "VmPin: 0 kB\n"; // We don't pin memory.
	stream << "VmHWM: N/A kB\n";
	stream << "VmRSS: N/A kB\n";
	stream << "RssAnon: N/A kB\n";
	stream << "RssFile: N/A kB\n";
	stream << "RssShmem: N/A kB\n";
	stream << "VmData: N/A kB\n";
	stream << "VmStk: N/A kB\n";
	stream << "VmExe: N/A kB\n";
	stream << "VmLib: N/A kB\n";
	stream << "VmPTE: N/A kB\n";
	stream << "VmSwap: 0 kB\n"; // We don't have swap yet.
	stream << "HugetlbPages: N/A kB\n";
	// End of VM information.
	stream << "CoreDumping: 0\n"; // We don't implement coredumps, so 0 is correct here.
	// Documentation doesn't mention THP_enabled.
	stream << "THP_enabled: N/A\n";
	stream << "Threads: 1\n"; // Number of threads in this process, hardcode to 1 for now.
	// Signal related information, we should fill this out properly eventually.
	stream << "SigQ: N/A\n";
	// Masks of pending, blocked, ignored and caught signals, zero them all.
	stream << "SigPnd: 0000000000000000\n";
	stream << "ShdPnd: 0000000000000000\n";
	stream << "SigBlk: 0000000000000000\n";
	stream << "SigIgn: 0000000000000000\n";
	stream << "SigCgt: 0000000000000000\n";
	// End of signal related information.
	// We don't implement capabilities, so 0 is good for all of them.
	stream << "CapInh: 0000000000000000\n";
	stream << "CapPrm: 0000000000000000\n";
	stream << "CapEff: 0000000000000000\n";
	stream << "CapBnd: 0000000000000000\n";
	stream << "CapAmb: 0000000000000000\n";
	// We don't implement this bit, nor seccomp, nor spectre/meltdown mitigations.
	stream << "NoNewPrivs: 0\n";
	stream << "Seccomp: 0\n";
	stream << "Seccomp_filters: 0\n";
	stream << "Speculation_Store_Bypass: thread vulnerable\n";
	stream << "SpeculationIndirectBranch: thread vulnerable\n";
	// Other stuff we don't implement yet.
	stream << "Cpus_allowed: N/A\n";
	stream << "Cpus_allowed_list: N/A\n";
	stream << "Mems_allowed: N/A\n";
	stream << "Mems_allowed_list: N/A\n";
	stream << "voluntary_ctxt_switches: N/A\n";
	stream << "nonvoluntary_ctxt_switches: N/A\n";
	co_return stream.str();
}

async::result<void> ProcessStatusNode::store(std::string) {
	// TODO: proper error reporting.
	std::println("Can't store to a /proc/status file!");
	co_return;
}

async::result<frg::expected<Error, FileStats>> ProcessStatusNode::getStats() {
	auto tg = _tg.lock();
	if (!tg)
		co_return Error::noSuchFile;

	co_return co_await getStatsInternal(tg.get());
}

async::result<std::expected<std::string, Error>> StatusNode::show(Process *) {
	auto p = _process.lock();
	if (!p)
		co_return std::unexpected{Error::noSuchProcess};

	std::string state = "R (running)";
	if(p->threadGroup()->notifyType() == NotifyType::terminated)
		state = "Z (zombie)";

	// Everything that has a value of N/A is not implemented yet.
	// See man 5 proc for more details.
	// Based on the man page from Linux man-pages 6.01, updated on 2022-10-09.
	std::stringstream stream;
	stream << "Name: " << p->name() << "\n"; // Name is hardcoded to be the last part of the path
	if (auto fsContext = p->fsContext(); fsContext)
		stream << std::format("Umask: 0{:03o}\n", fsContext->getUmask());
	stream << std::format("State:\t{}\n", state);
	stream << "Tgid: " << p->pid() << "\n"; // Thread group id, same as gid for now
	stream << "NGid: 0\n"; // NUMA Group ID, 0 if none.
	stream << "Pid: " << p->tid() << "\n";
	// This avoids a crash when asking for the parent of init.
	if(auto parent = p->getParent(); parent) {
		stream << "PPid: " << parent->pid() << "\n";
	} else {
		stream << "PPid: 0\n";
	}
	stream << "TracerPid: 0\n"; // We're not being traced, so 0 is fine.
	stream << "Uid: " << p->threadGroup()->uid() << "\n";
	stream << "Gid: " << p->threadGroup()->gid() << "\n";
	stream << "FDSize: " << fileTableSize << "\n";
	stream << "Groups: 0\n"; // We don't implement groups yet, so 0 is fine.
	// Namespace information, unimplemented.
	stream << "NStgid: N/A\n";
	stream << "NSpid: N/A\n";
	stream << "NSpgid: N/A\n";
	stream << "NSsid: N/A\n";
	// End namespace information.
	// VM information, not exposed yet.
	stream << "VmPeak: N/A kB\n";
	stream << "VmSize: N/A kB\n";
	stream << "VmLck: 0 kB\n"; // We don't lock memory.
	stream << "VmPin: 0 kB\n"; // We don't pin memory.
	stream << "VmHWM: N/A kB\n";
	stream << "VmRSS: N/A kB\n";
	stream << "RssAnon: N/A kB\n";
	stream << "RssFile: N/A kB\n";
	stream << "RssShmem: N/A kB\n";
	stream << "VmData: N/A kB\n";
	stream << "VmStk: N/A kB\n";
	stream << "VmExe: N/A kB\n";
	stream << "VmLib: N/A kB\n";
	stream << "VmPTE: N/A kB\n";
	stream << "VmSwap: 0 kB\n"; // We don't have swap yet.
	stream << "HugetlbPages: N/A kB\n";
	// End of VM information.
	stream << "CoreDumping: 0\n"; // We don't implement coredumps, so 0 is correct here.
	// Documentation doesn't mention THP_enabled.
	stream << "THP_enabled: N/A\n";
	stream << "Threads: 1\n"; // Number of threads in this process, hardcode to 1 for now.
	// Signal related information, we should fill this out properly eventually.
	stream << "SigQ: N/A\n";
	// Masks of pending, blocked, ignored and caught signals, zero them all.
	stream << "SigPnd: 0000000000000000\n";
	stream << "ShdPnd: 0000000000000000\n";
	stream << "SigBlk: 0000000000000000\n";
	stream << "SigIgn: 0000000000000000\n";
	stream << "SigCgt: 0000000000000000\n";
	// End of signal related information.
	// We don't implement capabilities, so 0 is good for all of them.
	stream << "CapInh: 0000000000000000\n";
	stream << "CapPrm: 0000000000000000\n";
	stream << "CapEff: 0000000000000000\n";
	stream << "CapBnd: 0000000000000000\n";
	stream << "CapAmb: 0000000000000000\n";
	// We don't implement this bit, nor seccomp, nor spectre/meltdown mitigations.
	stream << "NoNewPrivs: 0\n";
	stream << "Seccomp: 0\n";
	stream << "Seccomp_filters: 0\n";
	stream << "Speculation_Store_Bypass: thread vulnerable\n";
	stream << "SpeculationIndirectBranch: thread vulnerable\n";
	// Other stuff we don't implement yet.
	stream << "Cpus_allowed: N/A\n";
	stream << "Cpus_allowed_list: N/A\n";
	stream << "Mems_allowed: N/A\n";
	stream << "Mems_allowed_list: N/A\n";
	stream << "voluntary_ctxt_switches: N/A\n";
	stream << "nonvoluntary_ctxt_switches: N/A\n";
	co_return stream.str();
}

async::result<void> StatusNode::store(std::string) {
	// TODO: proper error reporting.
	std::println("Can't store to a /proc/status file!");
	co_return;
}

async::result<frg::expected<Error, FileStats>> StatusNode::getStats() {
	auto p = _process.lock();
	if (!p)
		co_return Error::noSuchFile;

	co_return co_await getStatsInternal(p->threadGroup());
}

CwdLink::CwdLink(Process *process)
	: _process(process->weak_from_this())
	{ }

expected<std::string> CwdLink::readSymlink(FsLink *, Process *) {
	auto p = _process.lock();
	if (!p)
		co_return Error::noSuchProcess;

	// Like on Linux, threads that exited have no root or working directory.
	auto fsContext = p->fsContext();
	if (!fsContext)
		co_return Error::noSuchFile;
	co_return fsContext->getWorkingDirectory().getPath(fsContext->getWorkingDirectory());
}

async::result<frg::expected<Error, FileStats>> CwdLink::getStats() {
	auto p = _process.lock();
	if (!p)
		co_return Error::noSuchProcess;

	co_return co_await getStatsInternal(p.get());
}

expected<std::string> MountsLink::readSymlink(FsLink *, Process *) {
	co_return "self/mounts";
}

async::result<frg::expected<Error, FileStats>> MountsLink::getStats() {
	FileStats stats = {};

	stats.fileSize = sizeof("self/mounts") - 1;
	stats.mode = 0777;

	co_return stats;
}

CgroupNode::CgroupNode(std::weak_ptr<ThreadGroup> group) : _group(std::move(group)) {}

async::result<std::expected<std::string, Error>> CgroupNode::show(Process *) {
	auto group = _group.lock();
	if (!group)
		co_return std::unexpected{Error::noSuchProcess};
	co_return "0::" + cgroupfs::Membership::procPath(*group) + '\n';
}

async::result<void> CgroupNode::store(std::string) {
	// TODO: proper error reporting.
	std::cout << "posix: Can't store to a /proc/cgroup file" << std::endl;
	co_return;
}

async::result<frg::expected<Error, FileStats>> CgroupNode::getStats() {
	auto group = _group.lock();
	if (!group)
		co_return Error::noSuchProcess;

	co_return co_await getStatsInternal(group.get());
}

void FdDirectoryFile::serve(smarter::shared_ptr<FdDirectoryFile> file) {
	helix::UniqueLane lane;
	std::tie(lane, file->_passthrough) = helix::createStream();
	helix::DispatcherPool::global().detach(protocols::fs::servePassthrough(std::move(lane),
			file, &File::fileOperations, file->_cancelServe));
}

FdDirectoryFile::FdDirectoryFile(std::shared_ptr<MountView> mount, smarter::shared_ptr<FsLink, LinkRc> link, Process *process)
: FileWithDefaults{FileKind::unknown,  StructName::get("procfs.fddir"), std::move(mount), std::move(link)},
		_process{process->weak_from_this()}, _fileTable{snapshotFileTableOf(process)}, _iter{_fileTable.begin()} {}

void FdDirectoryFile::handleClose() {
	_cancelServe.cancel();
}

FutureMaybe<std::expected<protocols::fs::ReadEntriesResult, managarm::fs::Errors>> FdDirectoryFile::readEntries() {
	std::lock_guard positionLock{_positionMutex};

	if(auto entry = nextDotEntry(_dots, 0, 0); entry)
		co_return *entry;

	if(_iter != _fileTable.end()) {
		auto name = std::to_string((_iter++)->first);

		co_return protocols::fs::ReadEntriesResult{
			.name = name,
			.inode = 0,
			.offset = 2 + std::distance(_fileTable.cbegin(), _iter)
		};
	}else{
		co_return std::unexpected(managarm::fs::Errors::END_OF_FILE);
	}
}

helix::BorrowedDescriptor FdDirectoryFile::getPassthroughLane() {
	return _passthrough;
}

FdDirectoryNode::FdDirectoryNode(Process *process)
: FsNode(&procfsSuperblock), _process{process->weak_from_this()}, _createdAt{clk::getRealtime()} {}

VfsType FdDirectoryNode::getType() {
	return VfsType::directory;
}

async::result<frg::expected<Error, FileStats>> FdDirectoryNode::getStats() {
	auto process = _process.lock();
	// The exit handler can still hold a reference to a reaped leader.
	if(!process || process->threadGroup()->isReaped())
		co_return Error::noSuchFile;
	auto stats = directoryStats(process->threadGroup(), 0500, _createdAt);
	if(auto fileContext = process->fileContext())
		stats.fileSize = fileContext->countOpenDescriptors();
	co_return stats;
}

async::result<frg::expected<Error, smarter::shared_ptr<File, FileHandle>>>
FdDirectoryNode::open(Process *, std::shared_ptr<MountView> mount, smarter::shared_ptr<FsLink, LinkRc> link,
		SemanticFlags semantic_flags) {
	if(semantic_flags & ~(semanticNonBlock | semanticRead | semanticWrite)){
		std::cout << "\e[31mposix: procfs FdDirectoryNode open() received illegal arguments:"
			<< std::bitset<32>(semantic_flags)
			<< "\nOnly semanticNonBlock (0x1), semanticRead (0x2) and semanticWrite(0x4) are allowed.\e[39m"
			<< std::endl;
		co_return Error::illegalArguments;
	}

	auto p = _process.lock();
	if (!p)
		co_return Error::noSuchProcess;

	auto file = smarter::make_shared<FdDirectoryFile>(std::move(mount), std::move(link), p.get());
	file->setupWeakFile(file);
	FdDirectoryFile::serve(file);
	co_return File::constructHandle(std::move(file));
}

async::result<frg::expected<Error, smarter::shared_ptr<FsLink, LinkRc>>> FdDirectoryNode::getLink(FsLink *parent, std::string name) {
	auto p = _process.lock();
	if (!p)
		co_return Error::noSuchProcess;

	for(const auto &[fdnum, fd] : snapshotFileTableOf(p.get())) {
		if(name != std::to_string(fdnum))
			continue;
		auto pointee = makeFsShared<SymlinkNode>(p.get(), fd.file->associatedMount(), fd.file->associatedLink());
		co_return makeFsShared<Link>(parent->sharedFromThis(), name, pointee);
	}
	co_return Error::noSuchFile;
}

SymlinkNode::SymlinkNode(Process* proc, std::shared_ptr<MountView> mount, smarter::weak_ptr<FsLink, LinkRc> link)
: _process{proc->weak_from_this()}, _mount{std::move(mount)}, _link{std::move(link)} { }

expected<std::string> SymlinkNode::readSymlink(FsLink *, Process *process) {
	auto link = _link.lock();
	if(!link)
		co_return Error::ioError;

	auto desc = link->getProcFsDescription();
	if(desc)
		co_return desc.value();

	auto fsContext = process ? process->fsContext() : nullptr;
	if(!fsContext)
		co_return Error::noSuchProcess;
	ViewPath viewPath = {_mount, link};
	auto path = viewPath.getPath(fsContext->getRoot());

	co_return path;
}

async::result<frg::expected<Error, FileStats>> SymlinkNode::getStats() {
	auto p = _process.lock();
	if (!p)
		co_return Error::noSuchProcess;

	FileStats stats = {};

	stats.fileSize = 64; // Same as Linux.
	stats.mode = 0777;
	setProcessOwner(stats, p->threadGroup());

	co_return stats;
}

MountsNode::MountsNode(Process* process)
	: _process(process->weak_from_this())
	{ }

async::result<std::expected<std::string, Error>> MountsNode::show(Process *proc) {
	auto fsContext = proc->fsContext();
	if(!fsContext)
		co_return std::unexpected{Error::noSuchProcess};
	auto rootPath = fsContext->getRoot();

	auto processMount = [&rootPath](std::shared_ptr<MountView> mount, bool root = false) {
		auto dev = mount->getDevice();
		auto fsType = mount->getOrigin()->getTarget()->superblock()->getFsType();

		std::string devName = [&]() {
			if(dev.second) {
				return dev.getPath(rootPath);
			} else {
				return fsType;
			}
		}();

		auto mountPath = root ? "/" :
			ViewPath{mount->getParent(), mount->getAnchor()}.getPath(rootPath);

		return std::format("{} {} {} {} 0 0\n",
			devName, mountPath, fsType, mount->isReadOnly() ? "ro" : "rw");
	};

	std::function<std::string(const std::vector<std::shared_ptr<MountView>> &)> processChildren =
		[&](auto &mounts) -> std::string {
		std::string ret;

		for(auto mount : mounts) {
			ret.append(processMount(mount));
			ret.append(processChildren(mount->mounts()));
		}

		return ret;
	};

	std::string ret = processMount(rootPath.first, true);
	ret.append(processChildren(rootPath.first->mounts()));

	co_return ret;
}

async::result<void> MountsNode::store(std::string) {
	// TODO: proper error reporting.
	std::cout << "posix: Can't store to a /proc/mounts file" << std::endl;
	co_return;
}

async::result<frg::expected<Error, FileStats>> MountsNode::getStats() {
	auto p = _process.lock();
	if (!p)
		co_return Error::noSuchProcess;

	co_return co_await getStatsInternal(p->threadGroup());
}

MountInfoNode::MountInfoNode(Process *process)
	: _process(process->shared_from_this())
	{ }

async::result<std::expected<std::string, Error>> MountInfoNode::show(Process *proc) {
	auto fsContext = proc->fsContext();
	if(!fsContext)
		co_return std::unexpected{Error::noSuchProcess};
	auto rootPath = fsContext->getRoot();

	auto processMount = [&rootPath](std::shared_ptr<MountView> mount, bool root = false) {
		auto mountId = mount->mountId();
		auto devno = mount->getOrigin()->getTarget()->superblock()->deviceNumber();
		auto parentId = mount->getParent() ? mount->getParent()->mountId() : mountId;
		auto dev = mount->getDevice();
		auto fsType = mount->getOrigin()->getTarget()->superblock()->getFsType();

		auto devName = [&]() -> std::string {
			if(dev.second) {
				return dev.getPath(rootPath);
			} else {
				return "none";
			}
		}();

		auto mountPath = root ? "/" :
			ViewPath{mount->getParent(), mount->getAnchor()}.getPath(rootPath);

		return std::format("{} {} {}:{} {} {} {} - {} {} rw\n",
			mountId, parentId, major(devno), minor(devno), "/", mountPath,
			mount->isReadOnly() ? "ro" : "rw", fsType, devName);
	};

	std::function<std::string(const std::vector<std::shared_ptr<MountView>> &)> processChildren =
		[&](auto &mounts) -> std::string {
		std::string ret;

		for(auto mount : mounts) {
			ret.append(processMount(mount));
			ret.append(processChildren(mount->mounts()));
		}

		return ret;
	};

	std::string ret = processMount(rootPath.first, true);
	ret.append(processChildren(rootPath.first->mounts()));

	co_return ret;
}

async::result<void> MountInfoNode::store(std::string) {
	// TODO: proper error reporting.
	std::cout << "posix: Can't store to a /proc/mountinfo file" << std::endl;
	co_return;
}

async::result<frg::expected<Error, FileStats>> MountInfoNode::getStats() {
	auto p = _process.lock();
	if (!p)
		co_return Error::noSuchProcess;

	co_return co_await getStatsInternal(p->threadGroup());
}

FdInfoDirectoryNode::FdInfoDirectoryNode(Process* process)
: FsNode(&procfsSuperblock), _process{process->weak_from_this()},
		_owner{process->threadGroup()->procfsDirectoryOwner()}, _createdAt{clk::getRealtime()} {}

VfsType FdInfoDirectoryNode::getType() {
	return VfsType::directory;
}

async::result<frg::expected<Error, FileStats>> FdInfoDirectoryNode::getStats() {
	co_return directoryStats(0555, _createdAt, _owner->load(std::memory_order_relaxed));
}

async::result<frg::expected<Error, smarter::shared_ptr<File, FileHandle>>>
FdInfoDirectoryNode::open(Process *, std::shared_ptr<MountView> mount, smarter::shared_ptr<FsLink, LinkRc> link,
		SemanticFlags semantic_flags) {
	if(semantic_flags & ~(semanticNonBlock | semanticRead | semanticWrite)){
		std::cout << "\e[31mposix: procfs FdInfoDirectoryNode open() received illegal arguments:"
			<< std::bitset<32>(semantic_flags)
			<< "\nOnly semanticNonBlock (0x1), semanticRead (0x2) and semanticWrite(0x4) are allowed.\e[39m"
			<< std::endl;
		co_return Error::illegalArguments;
	}

	auto p = _process.lock();
	if (!p)
		co_return Error::noSuchProcess;

	auto file = smarter::make_shared<FdInfoDirectoryFile>(std::move(mount), std::move(link), p.get());
	file->setupWeakFile(file);
	FdInfoDirectoryFile::serve(file);
	co_return File::constructHandle(std::move(file));
}

async::result<frg::expected<Error, smarter::shared_ptr<FsLink, LinkRc>>> FdInfoDirectoryNode::getLink(FsLink *parent, std::string name) {
	if(!std::all_of(name.begin(), name.end(), isdigit))
		co_return Error::noSuchFile;

	auto p = _process.lock();
	if (!p)
		co_return Error::noSuchProcess;

	int nameNum;
	auto [end, ec] = std::from_chars(name.data(), name.data() + name.size(), nameNum);
	if(ec != std::errc{} || end != name.data() + name.size())
		co_return Error::noSuchFile;
	auto fileContext = p->fileContext();
	if(!fileContext)
		co_return Error::noSuchFile;
	if(auto file = fileContext->getFile(nameNum)) {
		auto pointee = makeFsShared<FdInfoNode>(file->associatedMount(), file);
		co_return makeFsShared<Link>(parent->sharedFromThis(), name, pointee);
	}

	co_return Error::noSuchFile;
}

void FdInfoDirectoryFile::serve(smarter::shared_ptr<FdInfoDirectoryFile> file) {
	helix::UniqueLane lane;
	std::tie(lane, file->_passthrough) = helix::createStream();
	helix::DispatcherPool::global().detach(protocols::fs::servePassthrough(std::move(lane),
			file, &File::fileOperations, file->_cancelServe));
}

FdInfoDirectoryFile::FdInfoDirectoryFile(std::shared_ptr<MountView> mount, smarter::shared_ptr<FsLink, LinkRc> link, Process* process)
: FileWithDefaults{FileKind::unknown,  StructName::get("procfs.fdinfodir"), std::move(mount), std::move(link)},
		_process{process->weak_from_this()}, _fileTable{snapshotFileTableOf(process)}, _iter{_fileTable.begin()} {}

void FdInfoDirectoryFile::handleClose() {
	_cancelServe.cancel();
}

FutureMaybe<std::expected<protocols::fs::ReadEntriesResult, managarm::fs::Errors>> FdInfoDirectoryFile::readEntries() {
	std::lock_guard positionLock{_positionMutex};

	if(auto entry = nextDotEntry(_dots, 0, 0); entry)
		co_return *entry;

	if(_iter != _fileTable.end()) {
		auto name = std::to_string((_iter++)->first);

		co_return protocols::fs::ReadEntriesResult{
			.name = name,
			.inode = 0,
			.offset = 2 + std::distance(_fileTable.cbegin(), _iter)
		};
	}else{
		co_return std::unexpected(managarm::fs::Errors::END_OF_FILE);
	}
}

helix::BorrowedDescriptor FdInfoDirectoryFile::getPassthroughLane() {
	return _passthrough;
}

async::result<std::expected<std::string, Error>> FdInfoNode::show(Process *) {
	auto positionResult = co_await file_->getPosition();
	auto pos = positionResult ? positionResult.value() : 0;
	auto mountId = mountView_ ? mountView_->mountId() : 0;
	auto extraInfo = co_await file_->getFdInfo();

	co_return std::format("pos:\t{}\nmnt_id:\t{}\n{}", pos, mountId, extraInfo);
}

async::result<void> FdInfoNode::store(std::string) {
	// TODO: proper error reporting.
	std::cout << "posix: Can't store to a /proc/[pid]/fdinfo/N file" << std::endl;
	co_return;
}

} // namespace procfs

smarter::shared_ptr<FsLink, LinkRc> getProcfs() {
	static smarter::shared_ptr<FsLink, LinkRc> procfs = procfs::DirectoryNode::createRootDirectory();
	return procfs;
}
