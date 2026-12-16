#include <algorithm>
#include <charconv>
#include <deque>
#include <linux/magic.h>
#include <shared_mutex>
#include <string.h>
#include <sys/stat.h>
#include <vector>

#include <frg/mutex.hpp>
#include <core/clock.hpp>
#include <helix/dispatcher-pool.hpp>
#include "common.hpp"
#include "cgroupfs.hpp"
#include "process.hpp"

#include <bitset>

namespace cgroupfs {

SuperBlock cgroupfsSuperblock;

namespace {

// Leaf lock; unlinked entries are destroyed after releasing it.
std::shared_mutex treeMutex;

struct Notification {
	smarter::shared_ptr<FsNode> node;
	uint32_t event;
};

// Queue under treeMutex to preserve mutation order. A single drainer invokes observers unlocked.
std::deque<Notification> pendingNotifications;
bool drainingNotifications = false;

bool belongsToGroup(const protocols::fs::CreationCredentials &credentials, gid_t gid) {
	return credentials.gid == gid
	       || std::ranges::find(credentials.supplementaryGroups, gid)
	              != credentials.supplementaryGroups.end();
}

Error changeMode(Process &process, const CreationOwnership &owner, mode_t &mode, int requested) {
	auto credentials = process.threadGroup()->creationCredentials();
	std::unique_lock lock{treeMutex};
	if (credentials.uid != 0 && credentials.uid != owner.uid)
		return Error::insufficientPermissions;
	mode = requested & 07777;
	if ((mode & S_ISGID) && credentials.uid != 0 && !belongsToGroup(credentials, owner.gid))
		mode &= ~S_ISGID;
	return Error::success;
}

std::expected<void, Error> changeOwner(
    Process &process, CreationOwnership &owner, std::optional<uid_t> uid, std::optional<gid_t> gid
) {
	auto credentials = process.threadGroup()->creationCredentials();
	std::unique_lock lock{treeMutex};
	if (credentials.uid != 0) {
		if (uid && (credentials.uid != owner.uid || *uid != owner.uid))
			return std::unexpected{Error::insufficientPermissions};
		if (gid && (credentials.uid != owner.uid
		            || (*gid != owner.gid && !belongsToGroup(credentials, *gid))))
			return std::unexpected{Error::insufficientPermissions};
	}
	if (uid)
		owner.uid = *uid;
	if (gid)
		owner.gid = *gid;
	return {};
}

DirectoryNode &directoryOf(FsLink &link) {
	return *static_cast<DirectoryNode *>(link.getTarget().get());
}

std::vector<FsLink *> ancestorsOf(FsLink &link) {
	// Each directory link keeps its parent alive.
	std::vector<FsLink *> ancestors;
	for (auto current = &link; current; current = current->getParent().get())
		ancestors.push_back(current);
	return ancestors;
}

FsLink &commonAncestor(FsLink &source, FsLink &destination) {
	auto from = ancestorsOf(source);
	auto to = ancestorsOf(destination);
	FsLink *ancestor = nullptr;
	while (!from.empty() && !to.empty() && from.back() == to.back()) {
		ancestor = from.back();
		from.pop_back();
		to.pop_back();
	}
	assert(ancestor);
	return *ancestor;
}

} // anonymous namespace

void Membership::enrollLocked(ThreadGroup &group, smarter::shared_ptr<FsLink, LinkRc> link) {
	assert(!group.cgroupLink_);
	auto &directory = directoryOf(*link);
	assert(!directory._dead);
	bool inserted = directory.members_.insert(group.pid()).second;
	assert(inserted);
	(void)inserted;
	// Fork inherits an already populated cgroup, and PID 1 starts at the root.
	for (auto current = link.get(); current; current = current->getParent().get()) {
		auto &ancestor = directoryOf(*current);
		assert(ancestor.subtreeMembers_ || !ancestor.eventsNode_);
		++ancestor.subtreeMembers_;
	}
	group.cgroupLink_ = std::move(link);
}

void Membership::enterRoot(ThreadGroup &group, smarter::shared_ptr<FsLink, LinkRc> root) {
	std::unique_lock lock{treeMutex};
	enrollLocked(group, std::move(root));
}

void Membership::inherit(ThreadGroup &group, const ThreadGroup &parent) {
	std::unique_lock lock{treeMutex};
	assert(parent.cgroupLink_);
	enrollLocked(group, parent.cgroupLink_);
}

void Membership::leave(ThreadGroup &group) {
	std::unique_lock lock{treeMutex};
	assert(group.cgroupLink_);
	auto removed = directoryOf(*group.cgroupLink_).members_.erase(group.pid());
	assert(removed == 1);
	(void)removed;
	updatePopulationLocked(*group.cgroupLink_, nullptr, false);
}

void Membership::updatePopulationLocked(FsLink &start, FsLink *stop, bool entering) {
	for (auto current = &start; current != stop; current = current->getParent().get()) {
		auto &directory = directoryOf(*current);
		bool wasPopulated = directory.subtreeMembers_ != 0;
		if (entering) {
			++directory.subtreeMembers_;
		} else {
			assert(directory.subtreeMembers_);
			--directory.subtreeMembers_;
		}
		if (wasPopulated != (directory.subtreeMembers_ != 0) && directory.eventsNode_)
			pendingNotifications.push_back({directory.eventsNode_, FsObserver::modifyEvent});
	}
}

void Membership::drainNotifications() {
	std::unique_lock lock{treeMutex};
	if (drainingNotifications)
		return;
	drainingNotifications = true;
	while (!pendingNotifications.empty()) {
		auto notification = std::move(pendingNotifications.front());
		pendingNotifications.pop_front();
		lock.unlock();
		notification.node->notifyObservers(notification.event, {}, 0);
		notification.node = nullptr;
		lock.lock();
	}
	drainingNotifications = false;
}

std::string Membership::procPath(const ThreadGroup &group) {
	std::shared_lock lock{treeMutex};
	assert(group.cgroupLink_);
	auto ancestors = ancestorsOf(*group.cgroupLink_);
	ancestors.pop_back();
	std::string path;
	for (auto it = ancestors.rbegin(); it != ancestors.rend(); ++it) {
		path += '/';
		path += (*it)->getName();
	}
	if (path.empty())
		path = "/";
	if (directoryOf(*group.cgroupLink_)._dead)
		path += " (deleted)";
	return path;
}

Error Membership::move(
    FsLink &procsLink,
    Process &writer,
    pid_t pid,
    const protocols::fs::CreationCredentials &openerCredentials
) {
	std::shared_ptr<ThreadGroup> targetGroup;
	std::shared_ptr<Process> targetThread;
	auto destination = procsLink.getParent();
	std::shared_lock graphLock{processGraphMutex};
	if (pid == 0) {
		targetGroup = writer.threadGroup()->shared_from_this();
	} else {
		targetGroup = ThreadGroup::findThreadGroup(pid);
		if (!targetGroup) {
			targetThread = Process::findProcess(pid);
			if (!targetThread)
				return Error::noSuchProcess;

			targetGroup = targetThread->threadGroup()->shared_from_this();
			if (std::ranges::find(targetGroup->threads_, targetThread)
			    == targetGroup->threads_.end())
				return Error::noSuchProcess;
		}
	}
	if (targetGroup->threads_.empty()
	    || !std::holds_alternative<std::monostate>(targetGroup->_state))
		return Error::noSuchProcess;

	std::unique_lock treeLock{treeMutex};
	auto &to = directoryOf(*destination);
	if (to._dead)
		return Error::noSuchFile;
	assert(targetGroup->cgroupLink_);
	auto &source = *targetGroup->cgroupLink_;
	auto &ancestorLink = commonAncestor(source, *destination);
	auto &ancestor = directoryOf(ancestorLink);
	auto entry = ancestor._entries.find(std::string{"cgroup.procs"});
	assert(entry != ancestor._entries.end());
	if (!static_cast<ProcsNode *>((*entry)->getTarget().get())->writableByLocked(openerCredentials))
		return Error::accessDenied;
	if (&source == destination.get())
		return Error::success;

	auto member = directoryOf(source).members_.extract(targetGroup->pid());
	assert(member);
	auto result = to.members_.insert(std::move(member));
	assert(result.inserted);
	// A move changes population only along the two paths below the common ancestor.
	updatePopulationLocked(source, &ancestorLink, false);
	updatePopulationLocked(*destination, &ancestorLink, true);
	targetGroup->cgroupLink_ = std::move(destination);
	treeLock.unlock();
	graphLock.unlock();
	drainNotifications();
	return Error::success;
}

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

RegularFile::RegularFile(
    std::shared_ptr<MountView> mount,
    smarter::shared_ptr<FsLink, LinkRc> link,
    std::optional<protocols::fs::CreationCredentials> openerCredentials
)
: FileWithDefaults{FileKind::unknown, StructName::get("cgroupfs.file"), std::move(mount), std::move(link)},
  openerCredentials_{std::move(openerCredentials)},
  _cached{false},
  _offset{0} {}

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
	_cached = false;
	co_return _offset;
}

async::result<frg::expected<Error, off_t>> RegularFile::getPosition() {
	co_await _mutex.async_lock();
	frg::unique_lock lock{frg::adopt_lock, _mutex};
	co_return _offset;
}

async::result<std::expected<size_t, Error>>
RegularFile::readSome(Process *, void *data, size_t max_length, async::cancellation_token) {
	if (!(accessMode() & semanticRead))
		co_return std::unexpected{Error::badFileDescriptor};
	if(!max_length)
		co_return 0;

	co_await _mutex.async_lock();
	frg::unique_lock lock{frg::adopt_lock, _mutex};

	if(!_cached) {
		auto link = associatedLink();
		auto node = static_cast<RegularNode *>(link->getTarget().get());
		_buffer = node->show(*link);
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
RegularFile::writeAll(Process *process, const void *data, size_t length) {
	if (!isOpenedForWriting())
		co_return Error::badFileDescriptor;
	if(!length)
		co_return 0;
	if (!process)
		co_return Error::badProcessCredentials;

	auto link = associatedLink();
	auto node = static_cast<RegularNode *>(link->getTarget().get());
	auto error = node->store(*this, *process, {static_cast<const char *>(data), length});
	if (error != Error::success)
		co_return error;
	co_return length;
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
: FileWithDefaults{FileKind::unknown,  StructName::get("cgroupfs.dir"), std::move(mount), std::move(link)},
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

// ----------------------------------------------------------------------------
// RegularNode implementation.
// ----------------------------------------------------------------------------

RegularNode::RegularNode(mode_t mode, DefaultOps defaultOps)
: FsNode{&cgroupfsSuperblock, defaultOps},
  mode_{mode} {}

VfsType RegularNode::getType() {
	return VfsType::regular;
}

async::result<frg::expected<Error, FileStats>> RegularNode::getStats() {
	// TODO: Store a file creation time.
	auto now = clk::getRealtime();

    // TODO CGROUPFS: FIX!
	FileStats stats;
	stats.inodeNumber = 0; // FIXME
	stats.numLinks = 1;
	stats.fileSize = 4096; // Same as in Linux.
	{
		std::shared_lock lock{treeMutex};
		stats.mode = mode_;
		stats.uid = owner_.uid;
		stats.gid = owner_.gid;
	}
	stats.atimeSecs = now.tv_sec;
	stats.atimeNanos = now.tv_nsec;
	stats.mtimeSecs = now.tv_sec;
	stats.mtimeNanos = now.tv_nsec;
	stats.ctimeSecs = now.tv_sec;
	stats.ctimeNanos = now.tv_nsec;
	co_return stats;
}

async::result<Error> RegularNode::chmodForCaller(Process &process, int mode) {
	co_return changeMode(process, owner_, mode_, mode);
}

async::result<std::expected<void, Error>>
RegularNode::chownForCaller(Process &process, std::optional<uid_t> uid, std::optional<gid_t> gid) {
	co_return changeOwner(process, owner_, uid, gid);
}

bool RegularNode::writableByLocked(const protocols::fs::CreationCredentials &credentials) const {
	if (credentials.uid == 0)
		return true;
	if (credentials.uid == owner_.uid)
		return mode_ & S_IWUSR;
	if (belongsToGroup(credentials, owner_.gid))
		return mode_ & S_IWGRP;
	return mode_ & S_IWOTH;
}

async::result<frg::expected<Error, smarter::shared_ptr<File, FileHandle>>> RegularNode::open(
    Process *process,
    std::shared_ptr<MountView> mount,
    smarter::shared_ptr<FsLink, LinkRc> link,
    SemanticFlags semantic_flags
) {
	if(semantic_flags & ~(semanticNonBlock | semanticRead | semanticWrite)){
		std::cout << "\e[31mposix: cgroupfs RegularNode open() received illegal arguments:"
			<< std::bitset<32>(semantic_flags)
			<< "\nOnly semanticNonBlock (0x1), semanticRead (0x2) and semanticWrite(0x4) are allowed.\e[39m"
			<< std::endl;
		co_return Error::illegalArguments;
	}

	std::optional<protocols::fs::CreationCredentials> openerCredentials;
	if (semantic_flags & semanticWrite) {
		if (!acceptsWrites())
			co_return Error::accessDenied;
		if (!process)
			co_return Error::badProcessCredentials;
		auto credentials = process->threadGroup()->creationCredentials();
		auto directory = link->getParent();
		std::shared_lock lock{treeMutex};
		if (directoryOf(*directory)._dead)
			co_return Error::noSuchFile;
		if (!writableByLocked(credentials))
			co_return Error::accessDenied;
		if (usesOpenerCredentials())
			openerCredentials = std::move(credentials);
	}

	auto file = smarter::make_shared<RegularFile>(
	    std::move(mount), std::move(link), std::move(openerCredentials)
	);
	file->setupWeakFile(file);
	RegularFile::serve(file);
	co_return File::constructHandle(std::move(file));
}

FutureMaybe<smarter::shared_ptr<FsNode>> SuperBlock::createRegular(Process *) {
	std::cout << "posix: createRegular on cgroupfs Superblock unsupported" << std::endl;
	co_return nullptr;
}

async::result<frg::expected<Error, smarter::shared_ptr<FsLink, LinkRc>>>
SuperBlock::rename(FsLink *, FsLink *, std::string) {
	co_return Error::noSuchFile;
};

async::result<frg::expected<Error, FsStats>> SuperBlock::getFsStats() {
	FsStats stats{};
	stats.fsType = CGROUP2_SUPER_MAGIC;
	co_return stats;
}

// ----------------------------------------------------------------------------
// DirectoryNode implementation.
// ----------------------------------------------------------------------------

smarter::shared_ptr<Link, LinkRc> DirectoryNode::createRootDirectory() {
	auto node = makeFsShared<DirectoryNode>();
	auto the_node = node.get();
	auto link = makeFsShared<Link>(std::move(node));

	the_node->createCgroupFiles(link.get());

	return link;
}

DirectoryNode::DirectoryNode(CreationOwnership owner, mode_t mode)
: FsNode{&cgroupfsSuperblock}, owner_{owner}, mode_{mode} { }

smarter::shared_ptr<Link, LinkRc> DirectoryNode::directMkregular(FsLink *parent, std::string name,
		smarter::shared_ptr<RegularNode> regular) {
	regular->initializeOwner(owner_);
	auto link = makeFsShared<Link>(parent->sharedFromThis(), name, std::move(regular));
	std::unique_lock lock{treeMutex};
	assert(_entries.find(name) == _entries.end());
	_entries.insert(link);
	return link;
}

async::result<std::variant<Error, smarter::shared_ptr<FsLink, LinkRc>>> DirectoryNode::mkdir(FsLink *parent, Process *process, std::string name, mode_t mode) {
	// Cgroup directories and control files use creator IDs, without parent
	// set-group-ID inheritance.
	auto owner = creationOwnership(process);
	auto umask = process ? process->fsContext()->getUmask() : 0;
	mode &= ~umask;
	auto link = createCgroupDirectory(parent, std::move(name), owner, mode);
	if(!link)
		co_return link.error();
	co_return smarter::shared_ptr<FsLink, LinkRc>{std::move(*link)};
}

smarter::shared_ptr<Link, LinkRc> DirectoryNode::directMknode(FsLink *parent, std::string name, smarter::shared_ptr<FsNode> node) {
	auto link = makeFsShared<Link>(parent->sharedFromThis(), name, std::move(node));
	std::unique_lock lock{treeMutex};
	assert(_entries.find(name) == _entries.end());
	_entries.insert(link);
	return link;
}

VfsType DirectoryNode::getType() {
	return VfsType::directory;
}

async::result<frg::expected<Error, smarter::shared_ptr<FsLink, LinkRc>>> DirectoryNode::link(FsLink *, std::string,
		smarter::shared_ptr<FsNode>) {
	co_return Error::noSuchFile;
}

async::result<frg::expected<Error, FileStats>> DirectoryNode::getStats() {
	auto now = clk::getRealtime();

	FileStats stats;
	stats.inodeNumber = 0; // FIXME
	stats.numLinks = 1;
	stats.fileSize = 0; // Same as in Linux.
	{
		std::shared_lock lock{treeMutex};
		stats.mode = mode_;
		stats.uid = owner_.uid;
		stats.gid = owner_.gid;
	}
	// TODO: Verify the times are correct and fix them
	stats.atimeSecs = now.tv_sec;
	stats.atimeNanos = now.tv_nsec;
	stats.mtimeSecs = now.tv_sec;
	stats.mtimeNanos = now.tv_nsec;
	stats.ctimeSecs = now.tv_sec;
	stats.ctimeNanos = now.tv_nsec;
	co_return stats;
}

async::result<Error> DirectoryNode::chmodForCaller(Process &process, int mode) {
	co_return changeMode(process, owner_, mode_, mode);
}

async::result<std::expected<void, Error>> DirectoryNode::chownForCaller(
    Process &process, std::optional<uid_t> uid, std::optional<gid_t> gid
) {
	co_return changeOwner(process, owner_, uid, gid);
}

async::result<frg::expected<Error, smarter::shared_ptr<File, FileHandle>>>
DirectoryNode::open(Process *, std::shared_ptr<MountView> mount, smarter::shared_ptr<FsLink, LinkRc> link,
		SemanticFlags semantic_flags) {
	if(semantic_flags & ~(semanticNonBlock | semanticRead | semanticWrite)){
		std::cout << "\e[31mposix: cgroup DirectoryNode open() received illegal arguments:"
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
	smarter::shared_ptr<Link, LinkRc> link;
	{
		std::shared_lock lock{treeMutex};
		auto it = _entries.find(name);
		if(it == _entries.end())
			co_return Error::noSuchFile;
		link = *it;
	}
	co_return link;
}

async::result<std::expected<smarter::shared_ptr<FsLink, LinkRc>, Error>>
DirectoryNode::getLinkOrCreate(
    FsLink *parent, Process *, std::string name, mode_t, bool exclusive, mode_t
) {
	auto existing = co_await getLink(parent, std::move(name));
	if (!existing)
		co_return std::unexpected{Error::accessDenied};
	if (exclusive)
		co_return std::unexpected{Error::alreadyExists};
	co_return std::move(existing.value());
}

async::result<frg::expected<Error>> DirectoryNode::unlink(std::string name) {
	std::shared_lock lock{treeMutex};
	auto it = _entries.find(name);
	if (it == _entries.end())
		co_return Error::noSuchFile;
	if ((*it)->getTarget()->getType() == VfsType::directory)
		co_return Error::isDirectory;
	co_return Error::insufficientPermissions;
}

async::result<frg::expected<Error>> DirectoryNode::rmdir(std::string name) {
	// Dropped after unlocking. Dropping the files breaks their owner references to the directory.
	decltype(_entries)::node_type entry;
	decltype(_entries) files;
	{
		std::unique_lock lock{treeMutex};
		auto it = _entries.find(name);
		if(it == _entries.end())
			co_return Error::noSuchFile;
		auto target = (*it)->getTarget();
		if(target->getType() != VfsType::directory)
			co_return Error::notDirectory;

		auto cgroup_dir = static_cast<DirectoryNode *>(target.get());
		if (!cgroup_dir->members_.empty())
			co_return Error::busy;
		for(auto &child : cgroup_dir->_entries) {
			if(child->getTarget()->getType() == VfsType::directory)
				co_return Error::busy;
		}

		assert(!cgroup_dir->subtreeMembers_);
		if (cgroup_dir->eventsNode_) {
			pendingNotifications.push_back(
			    {std::move(cgroup_dir->eventsNode_), FsObserver::deleteSelfEvent}
			);
		}
		files = std::move(cgroup_dir->_entries);
		cgroup_dir->_dead = true;
		entry = _entries.extract(it);
	}
	Membership::drainNotifications();
	co_return frg::expected<Error>{};
}

std::expected<smarter::shared_ptr<Link, LinkRc>, Error> DirectoryNode::createCgroupDirectory(FsLink *parent, std::string name, CreationOwnership owner, mode_t mode) {
	auto node = makeFsShared<DirectoryNode>(owner, mode);
	auto cgroup_dir = node.get();
	auto link = makeFsShared<Link>(parent->sharedFromThis(), name, std::move(node));

	// Populate the directory before it becomes visible, such that concurrent mkdir()s cannot
	// take the names of its files.
	cgroup_dir->createCgroupFiles(link.get());

	// The files keep the link alive, hence a directory that loses the race is torn down.
	// They are dropped after unlocking.
	decltype(_entries) orphans;
	std::unique_lock lock{treeMutex};
	if(_dead) {
		orphans = std::move(cgroup_dir->_entries);
		return std::unexpected{Error::noSuchFile};
	}
	if(_entries.find(name) != _entries.end()) {
		orphans = std::move(cgroup_dir->_entries);
		return std::unexpected{Error::alreadyExists};
	}
	_entries.insert(link);
	return link;
}

void DirectoryNode::createCgroupFiles(FsLink *parent) {
	this->directMkregular(parent, "cgroup.procs", makeFsShared<ProcsNode>());
	this->directMkregular(parent, "cgroup.controllers", makeFsShared<ControllersNode>());
	this->directMkregular(parent, "cgroup.subtree_control", makeFsShared<SubtreeControlNode>());
	if (parent->getParent()) {
		auto events = makeFsShared<EventsNode>();
		eventsNode_ = events;
		this->directMkregular(parent, "cgroup.events", std::move(events));
	}
}

std::string ProcsNode::show(FsLink &link) {
	auto parent = link.getParent();
	std::vector<pid_t> members;
	{
		std::shared_lock lock{treeMutex};
		const auto &live = directoryOf(*parent).members_;
		members.assign(live.begin(), live.end());
	}
	std::string output;
	for (auto pid : members) {
		output += std::to_string(pid);
		output += '\n';
	}
	return output;
}

Error ProcsNode::store(RegularFile &file, Process &writer, std::string_view buffer) {
	constexpr std::string_view whitespace = " \t\n\r\f\v";
	auto first = buffer.find_first_not_of(whitespace);
	if (first == std::string_view::npos)
		return Error::illegalArguments;
	buffer = buffer.substr(first, buffer.find_last_not_of(whitespace) - first + 1);
	if (buffer.front() < '0' || buffer.front() > '9')
		return Error::illegalArguments;

	pid_t pid;
	auto begin = buffer.data();
	auto end = begin + buffer.size();
	auto result = std::from_chars(begin, end, pid);
	if (result.ec != std::errc{} || result.ptr != end)
		return Error::illegalArguments;
	assert(file.openerCredentials_);
	return Membership::move(*file.associatedLink(), writer, pid, *file.openerCredentials_);
}

std::string ControllersNode::show(FsLink &) { return {}; }

Error ControllersNode::store(RegularFile &, Process &, std::string_view) {
	return Error::accessDenied;
}

std::string SubtreeControlNode::show(FsLink &) { return {}; }

Error SubtreeControlNode::store(RegularFile &file, Process &, std::string_view buffer) {
	auto parent = file.associatedLink()->getParent();
	std::shared_lock lock{treeMutex};
	if (directoryOf(*parent)._dead)
		return Error::noSuchFile;
	if (buffer.find_first_not_of(" \t\n\r\f\v") != std::string_view::npos)
		return Error::illegalArguments;
	return Error::success;
}

std::string EventsNode::show(FsLink &link) {
	auto parent = link.getParent();
	std::shared_lock lock{treeMutex};
	return directoryOf(*parent).subtreeMembers_ ? "populated 1\nfrozen 0\n"
	                                            : "populated 0\nfrozen 0\n";
}

Error EventsNode::store(RegularFile &, Process &, std::string_view) { return Error::accessDenied; }

LinkNode::LinkNode()
: FsNode{&cgroupfsSuperblock} { }

} // namespace cgroupfs

smarter::shared_ptr<FsLink, LinkRc> getCgroupfs() {
	static smarter::shared_ptr<FsLink, LinkRc> cgroupfs = cgroupfs::DirectoryNode::createRootDirectory();
	return cgroupfs;
}
