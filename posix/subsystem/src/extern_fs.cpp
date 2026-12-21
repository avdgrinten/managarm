#include <async/cancellation.hpp>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <vector>

#include <bragi/helpers-std.hpp>
#include <frg/list.hpp>
#include <frg/std_compat.hpp>
#include <protocols/fs/client.hpp>
#include "common.hpp"
#include "extern_fs.hpp"
#include "process.hpp"
#include "fs.bragi.hpp"

#include <bitset>

namespace extern_fs {

namespace {

struct Node;
struct DirectoryNode;
struct Superblock;

// Bounds the number of reclaimable (directory, name) entries that the name cache keeps alive.
constexpr size_t nameCacheCapacity = 8192;
// Number of hash buckets; a power of two, sized for a load factor of one at capacity.
constexpr size_t nameCacheBuckets = 8192;

size_t nameCacheHash(FsNode *dir, const std::string &name) {
	return std::hash<std::string>{}(name)
			^ (reinterpret_cast<uintptr_t>(dir) * size_t{0x9e3779b97f4a7c15});
}

// If a namecache is enabled for a superblock, links double as namecache entries.
struct Link final : FsLink {
public:
	smarter::shared_ptr<FsLink, LinkRc> getParent() override;

	async::result<frg::expected<Error>> obstruct() override;
	async::result<frg::expected<Error>> unobstruct() override;

	// Whether this link was obstructed by a mount; cached path walks must not descend past it.
	bool isObstructed() {
		return _obstructed.load(std::memory_order_acquire);
	}

	smarter::shared_ptr<FsNode> getTarget() override {
		return _target;
	}

	// A negative link records that a name is known to be absent, so it has no target.
	// Such links only ever exist as name cache entries.
	bool isNegative() {
		return !_target;
	}

	// Callers must hold the superblock mutex.
	// Returns the previous owner, which must be dropped after releasing the mutex.
	smarter::shared_ptr<FsLink, LinkRc> renameTo(smarter::shared_ptr<FsLink, LinkRc> owner, std::string name) {
		assert(_owner); // The root link is never renamed.
		assert(!_cacheHashHook.in_list); // The name is the name cache key.
		_name = std::move(name);
		return std::exchange(_owner, std::move(owner));
	}

	std::string getName() override;

	std::pair<smarter::shared_ptr<FsLink, LinkRc>, std::string> getParentAndName() override;

	// Same as getParentNode() but avoids refcount churn.
	// Callers must hold the superblock mutex, unless the link is being destructed.
	FsNode *ownerNode() {
		return static_cast<Link *>(_owner.get())->_target.get();
	}

	// Constructs the root link of the mount, which has neither an owner nor a name.
	Link(Superblock *sb, smarter::shared_ptr<FsNode> target)
	: _sb{sb}, _target{std::move(target)} { }

	// Constructs a negative link.
	Link(Superblock *sb, smarter::shared_ptr<FsLink, LinkRc> owner, std::string name)
	: _sb{sb}, _owner{std::move(owner)}, _name{std::move(name)} {
		assert(_owner);
	}

	Link(Superblock *sb, smarter::shared_ptr<FsLink, LinkRc> owner, std::string name,
			smarter::shared_ptr<FsNode> target)
	: _sb{sb}, _owner{std::move(owner)}, _name{std::move(name)}, _target{std::move(target)} {
		assert(_owner);
	}

	~Link();

private:
	template<typename Request>
	async::result<frg::expected<Error>> sendObstruction();

	friend struct Superblock;
	friend struct DirectoryNode;

	Superblock *_sb;
	// Protected by the superblock mutex; they are the link's name cache key.
	smarter::shared_ptr<FsLink, LinkRc> _owner;
	std::string _name;
	smarter::shared_ptr<FsNode> _target;
	std::atomic<bool> _obstructed = false;

	// Serial of the last rename applied to this link, so that renames whose responses
	// are processed out of order do not leave the link with an older name.
	// Protected by the superblock mutex.
	uint64_t _renameSerial = 0;

	// Name cache state, protected by the superblock mutex.
	size_t _cacheHash = 0;
	// Hook for the name cache's hash table chain.
	frg::default_list_hook<Link> _cacheHashHook;
	frg::default_list_hook<Link> _cacheOwnerHook;
};

// Keeps the meta object of a link alive (but not the link itself), e.g., such that the link
// can be handed to the reclaimer once the superblock is done with it.
struct PendingReclaim {
	explicit PendingReclaim(LinkMetaObjectBase *meta)
	: _meta{meta} {
		_meta->weak_ctr().increment();
	}

	PendingReclaim(const PendingReclaim &) = delete;

	PendingReclaim(PendingReclaim &&other)
	: _meta{std::exchange(other._meta, nullptr)} { }

	PendingReclaim &operator=(const PendingReclaim &) = delete;

	~PendingReclaim() {
		if(_meta)
			LinkRc{_meta}.decrement_weak();
	}

	LinkMetaObjectBase *meta() {
		return _meta;
	}

private:
	LinkMetaObjectBase *_meta;
};

// Links that the name cache evicted. The reclaimer is only called once the superblock
// is done manipulating the name cache, see Superblock::reclaimEvicted().
using EvictionList = std::vector<PendingReclaim>;

struct Superblock final : FsSuperblock, LinkReclaimer {
	Superblock(helix::UniqueLane lane, std::shared_ptr<UnixDevice> device, uint64_t mountCaps,
			std::string fsType);
	async::result<Error> synchronize(protocols::fs::SynchronizeFlags flags) override;

	FutureMaybe<smarter::shared_ptr<FsNode>> createRegular(Process *process) override;

	async::result<frg::expected<Error, smarter::shared_ptr<FsLink, LinkRc>>>
			rename(FsLink *source, FsLink *directory, std::string name) override;
	async::result<frg::expected<Error, FsStats>> getFsStats() override;

	std::string getFsType() override {
		return fsType_;
	}

	async::result<bool> inactive() override;

	dev_t deviceNumber() override {
		if(!device_)
			return makedev(0, deviceMinor_);
		auto id = device_->getId();
		return makedev(id.first, id.second);
	}

	smarter::shared_ptr<FsLink, LinkRc> internalizeRoot(uint64_t id, helix::UniqueLane lane);
	smarter::shared_ptr<FsLink, LinkRc> internalizeStructural(FsLink *parent, std::string name,
			uint64_t id, helix::UniqueLane lane);
	smarter::shared_ptr<Node> internalizeDirectory(uint64_t id, helix::UniqueLane lane);
	smarter::shared_ptr<Node> internalizePeripheralNode(int64_t type, int id, helix::UniqueLane lane);
	smarter::shared_ptr<FsLink, LinkRc> internalizeLink(FsLink *parent, std::string name,
			smarter::shared_ptr<Node> target);

	// Called from destructors. The entry may already belong to a newer object with the same key.
	void forgetStructural(uint64_t id);
	void forgetPeripheralNode(uint64_t id);
	void forgetLink(uint64_t ownerId, const std::string &name, uint64_t targetId);

	// Name caching is only sound if the server cannot change the namespace behind our back.
	bool nameCacheEnabled() {
		return _mountCaps & managarm::fs::MountCaps::MC_CLIENT_EXCLUSIVE_NAMESPACE;
	}

	bool traverseLinksSupported() {
		return _mountCaps & managarm::fs::MountCaps::MC_TRAVERSE_LINKS;
	}

	// Reclaimer that keeps unreferenced links of this mount alive, or null without a name cache.
	LinkReclaimer *linkReclaimer() {
		return nameCacheEnabled() ? this : nullptr;
	}

	// Protects the intern tables, the name cache and the mutable state of links and directories.
	// Lock order: LinkReclaimer::_mutex -> this mutex, since the reclaimer calls onReclaim().
	// Hence, nothing may call into the reclaimer or drop a link reference while holding this
	// mutex (dropping a reference may enlist the link). Evicted links are collected in an
	// EvictionList and handed to the reclaimer after unlocking. Nothing suspends under it.
	std::mutex &mutex() {
		return _mutex;
	}

	// Returns std::nullopt on a miss and a null pointer for a negative entry.
	std::optional<smarter::shared_ptr<FsLink, LinkRc>> nameCacheLookup(DirectoryNode *dir,
			const std::string &name);
	// Caches the result of a lookup that the server stamped with serial (see fs.bragi).
	// Passing nullptr for link creates a negative cache entry.
	void nameCacheInsert(DirectoryNode *dir, FsLink *parent, const std::string &name,
			Link *link, uint64_t serial);

	// Brackets a mutation of a directory entry.
	// Until endMutation(), lookups of the name bypass the cache and are not cached,
	// since the server may already have applied the mutation.
	void beginMutation(DirectoryNode *dir, const std::string &name);
	// Counterpart of beginMutation(). Always invalidates the cached link.
	void endMutation(DirectoryNode *dir, const std::string &name);
	// Counterpart of beginMutation(). Invalidates the cached link unless the server reports serial zero.
	void endMutation(DirectoryNode *dir, const std::string &name, uint64_t serial);

	using NameCacheOwnerList = frg::intrusive_list<Link,
			frg::locate_member<Link, frg::default_list_hook<Link>, &Link::_cacheOwnerHook>>;


	// Called once the server reports that it removed the directory with the given inode.
	// There may still be negative links cached for this directory; retireDirectory() removes them.
	void retireDirectory(uint64_t inode);

private:
	using NameCacheBucket = frg::intrusive_list<Link,
			frg::locate_member<Link, frg::default_list_hook<Link>, &Link::_cacheHashHook>>;

	void onReclaim(LinkMetaObjectBase *meta) override;

	// The following functions must be called with the mutex held.
	void popMutation(DirectoryNode *dir, const std::string &name);
	void endMutation(DirectoryNode *dir, const std::string &name, EvictionList &evicted);
	void endMutation(DirectoryNode *dir, const std::string &name, uint64_t serial,
			EvictionList &evicted);
	Link *nameCacheFind(FsNode *dir, const std::string &name, size_t hash);
	void nameCacheUnhash(Link *link);
	void nameCacheEvict(Link *link, EvictionList &evicted);
	void nameCachePurge(DirectoryNode *dir, EvictionList &evicted);

	// Hands evicted links to the reclaimer. Must be called without holding the mutex.
	void reclaimEvicted(EvictionList &evicted);

	std::mutex _mutex;

	helix::UniqueLane _lane;
	std::map<uint64_t, smarter::weak_ptr<DirectoryNode>> _activeStructural;
	std::map<uint64_t, smarter::weak_ptr<Node>> _activePeripheralNodes;
	std::map<std::tuple<uint64_t, std::string, uint64_t>, smarter::weak_ptr<FsLink, LinkRc>> _activeLinks;

	uint64_t _mountCaps;
	std::vector<NameCacheBucket> _nameCacheBuckets;

	std::shared_ptr<UnixDevice> device_;
	std::string fsType_;
	unsigned int deviceMinor_ = 0;
};

// Marks a directory entry as being mutated by an in-flight request, see Superblock::beginMutation().
struct PendingMutation {
	PendingMutation(Superblock *sb, DirectoryNode *dir, std::string name)
	: _sb{sb}, _dir{dir}, _name{std::move(name)} {
		_sb->beginMutation(_dir, _name);
	}

	PendingMutation(const PendingMutation &) = delete;
	PendingMutation &operator=(const PendingMutation &) = delete;

	// A mutation that is never completed did not produce a response at all, so the server
	// may have applied it and the cached entry has to go.
	~PendingMutation() {
		if(_dir)
			_sb->endMutation(_dir, _name);
	}

	// Mirrors the serial that the server reported, or zero if it did not mutate the directory.
	void complete(uint64_t serial) {
		_sb->endMutation(_dir, _name, serial);
		_dir = nullptr;
	}

	// Disarms the guard once the caller completed the mutation itself.
	void release() {
		_dir = nullptr;
	}

private:
	Superblock *_sb;
	DirectoryNode *_dir;
	std::string _name;
};

struct Node : FsNode {
	async::result<frg::expected<Error, FileStats>> getStats() override {
		managarm::fs::CntRequest req;
		req.set_req_type(managarm::fs::CntReqType::NODE_GET_STATS);

		auto [offer, send_req, recv_resp] = co_await helix_ng::exchangeMsgs(
			getLane(),
			helix_ng::offer(
				helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
				helix_ng::recvInline()
			)
		);
		if(auto e = checkServerIpc({offer.error(), send_req.error(), recv_resp.error()}); !e)
			co_return e.error() | toPosixError;

		managarm::fs::SvrResponse resp;
		if(!resp.ParseFromArray(recv_resp.data(), recv_resp.length()))
			co_return Error::ioError;
		recv_resp.reset();
		if(resp.error() != managarm::fs::Errors::SUCCESS)
			co_return resp.error() | toPosixError;

		FileStats stats{};
		stats.inodeNumber = getInode(); // TODO: Move this out of FileStats.
		stats.fileSize = resp.file_size();
		stats.numLinks = resp.num_links();
		stats.mode = resp.mode();
		stats.uid = resp.uid();
		stats.gid = resp.gid();
		stats.atimeSecs = resp.atime_secs();
		stats.atimeNanos = resp.atime_nanos();
		stats.mtimeSecs = resp.mtime_secs();
		stats.mtimeNanos = resp.mtime_nanos();
		stats.ctimeSecs = resp.ctime_secs();
		stats.ctimeNanos = resp.ctime_nanos();

		co_return stats;
	}

	async::result<Error> chmod(int mode) override {
		managarm::fs::CntRequest req;
		req.set_req_type(managarm::fs::CntReqType::NODE_CHMOD);
		req.set_mode(mode);

		auto ser = req.SerializeAsString();
		auto [offer, send_req, recv_resp] = co_await helix_ng::exchangeMsgs(
			getLane(),
			helix_ng::offer(
				helix_ng::sendBuffer(ser.data(), ser.size()),
				helix_ng::recvInline()
			)
		);
		if(auto e = checkServerIpc({offer.error(), send_req.error(), recv_resp.error()}); !e)
			co_return e.error() | toPosixError;

		managarm::fs::SvrResponse resp;
		if(!resp.ParseFromArray(recv_resp.data(), recv_resp.length()))
			co_return Error::ioError;
		recv_resp.reset();
		if(resp.error() != managarm::fs::Errors::SUCCESS)
			co_return resp.error() | toPosixError;

		co_return Error::success;
	}

	async::result<std::expected<void, Error>> chown(std::optional<uid_t> uid, std::optional<gid_t> gid) override {
		managarm::fs::ChownRequest req;
		req.set_uid(uid.value_or(~0U));
		req.set_gid(gid.value_or(~0U));

		auto ser = req.SerializeAsString();
		auto [offer, send_req, recv_resp] = co_await helix_ng::exchangeMsgs(
			getLane(),
			helix_ng::offer(
				helix_ng::sendBuffer(ser.data(), ser.size()),
				helix_ng::recvInline()
			)
		);
		if(auto e = checkServerIpc({offer.error(), send_req.error(), recv_resp.error()}); !e)
			co_return std::unexpected{e.error() | toPosixError};

		managarm::fs::ChownResponse resp;
		if(!resp.ParseFromArray(recv_resp.data(), recv_resp.length()))
			co_return std::unexpected{Error::ioError};
		recv_resp.reset();
		if(resp.error() != managarm::fs::Errors::SUCCESS)
			co_return std::unexpected{resp.error() | toPosixError};

		co_return {};
	}

	async::result<Error> utimensat(std::optional<timespec> atime, std::optional<timespec> mtime,
			timespec ctime) override {
		managarm::fs::UtimensatRequest req;
		if(atime) {
			req.set_atime_sec(atime->tv_sec);
			req.set_atime_nsec(atime->tv_nsec);
			req.set_atime_update(true);
		}

		if(mtime) {
			req.set_mtime_sec(mtime->tv_sec);
			req.set_mtime_nsec(mtime->tv_nsec);
			req.set_mtime_update(true);
		}

		req.set_ctime_sec(ctime.tv_sec);
		req.set_ctime_nsec(ctime.tv_nsec);

		auto ser = req.SerializeAsString();
		auto [offer, send_req, recv_resp] = co_await helix_ng::exchangeMsgs(
			getLane(),
			helix_ng::offer(
				helix_ng::sendBuffer(ser.data(), ser.size()),
				helix_ng::recvInline()
			)
		);
		if(auto e = checkServerIpc({offer.error(), send_req.error(), recv_resp.error()}); !e)
			co_return e.error() | toPosixError;

		managarm::fs::SvrResponse resp;
		if(!resp.ParseFromArray(recv_resp.data(), recv_resp.length()))
			co_return Error::ioError;
		recv_resp.reset();
		if(resp.error() != managarm::fs::Errors::SUCCESS)
			co_return resp.error() | toPosixError;

		co_return Error::success;
	}


public:
	Node(uint64_t inode, helix::UniqueLane lane, Superblock *sb)
	: FsNode{sb}, _sb{sb}, _inode{inode}, _lane{std::move(lane)} { }

protected:
	~Node() = default;

	Superblock *_sb;

public:
	uint64_t getInode() {
		return _inode;
	}

	helix::BorrowedLane getLane() {
		return _lane;
	}

private:
	uint64_t _inode;
	helix::UniqueLane _lane;
};

struct OpenFile final : File {
private:
	async::result<frg::expected<Error, off_t>> seek(off_t offset, VfsSeek whence) override {
		std::expected<int64_t, protocols::fs::Error> result;
		if(whence == VfsSeek::absolute) {
			result = co_await _file.seekAbsolute(offset);
		} else if(whence == VfsSeek::relative) {
			result = co_await _file.seekRelative(offset);
		} else if(whence == VfsSeek::eof) {
			result = co_await _file.seekEof(offset);
		} else {
			co_return Error::illegalArguments;
		}
		if(!result)
			co_return result.error() | toPosixError;
		co_return result.value();
	}

	async::result<frg::expected<Error, size_t>>
	writeAll(Process *, const void *data, size_t length) override {
		auto res = co_await _file.writeSome(data, length);
		if(!res)
			co_return res.error() | toPosixError;
		co_return res.value();
	}

	// TODO: Ensure that the process is null? Pass credentials of the thread in the request?
	async::result<std::expected<size_t, Error>>
	readSome(Process *, void *data, size_t max_length, async::cancellation_token ce) override {
		auto res = co_await _file.readSome(data, max_length, ce);
		co_return res.transform_error(toPosixError);
	}

	async::result<frg::expected<Error, PollWaitResult>>
	pollWait(Process *, uint64_t sequence, int mask,
			async::cancellation_token cancellation) override {
		(void)mask;

		if(sequence > 1)
			co_return Error::illegalArguments;

		if(sequence)
			co_await async::suspend_indefinitely(cancellation);
		co_return PollWaitResult{1, EPOLLIN | EPOLLOUT | EPOLLRDNORM | EPOLLWRNORM};
	}

	async::result<frg::expected<Error, PollStatusResult>>
	pollStatus(Process *) override {
		co_return PollStatusResult{1, EPOLLIN | EPOLLOUT | EPOLLRDNORM | EPOLLWRNORM};
	}

	FutureMaybe<std::expected<helix::UniqueDescriptor, Error>> accessMemory() override {
		auto memory = co_await _file.accessMemory();
		co_return std::move(memory).transform_error(toPosixError);
	}

	async::result<Error> synchronize(protocols::fs::SynchronizeFlags flags) override {
		co_return (co_await protocols::fs::synchronize(_file.getLane(), flags)) | toPosixError;
	}

	helix::BorrowedDescriptor getPassthroughLane() override {
		return _file.getLane();
	}

public:
	OpenFile(helix::UniqueLane control, helix::UniqueLane lane,
			std::shared_ptr<MountView> mount, smarter::shared_ptr<FsLink, LinkRc> link)
	: File{FileKind::unknown, StructName::get("externfs.file"), std::move(mount), std::move(link)},
			_control{std::move(control)}, _file{std::move(lane)} { }

	~OpenFile() override {
		// It's not necessary to do any cleanup here.
	}

	void handleClose() override {
		// Close the control lane to inform the server that we closed the file.
		_control = helix::UniqueLane{};
	}

	async::result<frg::expected<protocols::fs::Error>> truncate(size_t size) override {
		managarm::fs::TruncateRequest req;
		req.set_size(size);

		auto [offer, send_req, recv_resp]
				= co_await helix_ng::exchangeMsgs(getPassthroughLane(),
			helix_ng::offer(
				helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
				helix_ng::recvInline()
			)
		);
		if(auto e = checkServerIpc({offer.error(), send_req.error(), recv_resp.error()}); !e)
			co_return e.error() | protocols::fs::toFsProtoError;

		managarm::fs::SvrResponse resp;
		if(!resp.ParseFromArray(recv_resp.data(), recv_resp.length()))
			co_return protocols::fs::Error::ioError;
		recv_resp.reset();
		if(resp.error() != managarm::fs::Errors::SUCCESS)
			co_return resp.error() | protocols::fs::toFsProtoError;
		co_return {};
	}

private:
	helix::UniqueLane _control;
	protocols::fs::File _file;
};

struct RegularNode final : Node {
private:
	VfsType getType() override {
		return VfsType::regular;
	}

	async::result<frg::expected<Error, smarter::shared_ptr<File, FileHandle>>>
	open(Process *, std::shared_ptr<MountView> mount, smarter::shared_ptr<FsLink, LinkRc> link,
			SemanticFlags semantic_flags) override {
		// Regular files do not support O_NONBLOCK.
		semantic_flags &= ~semanticNonBlock;

		if(semantic_flags & ~(semanticRead | semanticWrite | semanticAppend)){
			std::cout << "\e[31mposix: extern_fs OpenFile open() received illegal arguments:"
				<< std::bitset<32>(semantic_flags)
				<< "\nOnly semanticRead (0x2), semanticWrite (0x4) and semanticAppend (0x8) are allowed.\e[39m"
				<< std::endl;
			co_return Error::illegalArguments;
		}

		managarm::fs::NodeOpenRequest req;
		req.set_append((semantic_flags & semanticAppend) != 0);
		req.set_write((semantic_flags & semanticWrite) != 0);
		req.set_read((semantic_flags & semanticRead) != 0);

		auto [offer, send_req, recv_resp, pull_ctrl, pull_passthrough] = co_await helix_ng::exchangeMsgs(
			getLane(),
			helix_ng::offer(
				helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
				helix_ng::recvInline(),
				helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage),
				helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage)
			)
		);
		if(auto e = checkServerIpc({offer.error(), send_req.error(), recv_resp.error()}); !e)
			co_return e.error() | toPosixError;

		auto resp = bragi::parse_head_only<managarm::fs::NodeOpenResponse>(recv_resp);
		recv_resp.reset();
		if(!resp)
			co_return Error::ioError;
		// The lanes are only pushed if the open succeeded.
		if(resp->error() != managarm::fs::Errors::SUCCESS)
			co_return resp->error() | toPosixError;

		if(auto e = checkServerIpc({pull_ctrl.error(), pull_passthrough.error()}); !e)
			co_return e.error() | toPosixError;

		auto file = smarter::make_shared<OpenFile>(pull_ctrl.descriptor(),
				pull_passthrough.descriptor(), std::move(mount), std::move(link));
		file->setupWeakFile(file);
		co_return File::constructHandle(std::move(file));
	}

	async::result<std::expected<void, Error>> swapon() override {
		return swaponExternal(getLane());
	}

public:
	RegularNode(Superblock *sb, uint64_t inode, helix::UniqueLane lane)
	: Node{inode, std::move(lane), sb} { }

	~RegularNode() {
		_sb->forgetPeripheralNode(getInode());
	}
};

struct SymlinkNode final : Node {
private:
	VfsType getType() override {
		return VfsType::symlink;
	}

	expected<std::string> readSymlink(FsLink *, Process *) override {
		{
			std::lock_guard lock{_sb->mutex()};
			if(_cachedTarget)
				co_return *_cachedTarget;
		}

		managarm::fs::ReadSymlinkRequest req;

		auto [offer, send_req, recv_resp] = co_await helix_ng::exchangeMsgs(
			getLane(),
			helix_ng::offer(
				helix_ng::want_lane,
				helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
				helix_ng::recvInline()
			)
		);
		if(auto e = checkServerIpc({offer.error(), send_req.error(), recv_resp.error()}); !e)
			co_return e.error() | toPosixError;
		auto conversation = offer.descriptor();

		auto preamble = bragi::read_preamble(recv_resp);
		if(preamble.error()
				|| preamble.id() != bragi::message_id<managarm::fs::ReadSymlinkResponse>) {
			recv_resp.reset();
			std::cout << "posix: error decoding preamble" << std::endl;
			auto [dismiss] = co_await helix_ng::exchangeMsgs(
				conversation, helix_ng::dismiss());
			(void)checkServerIpc(dismiss.error());
			co_return Error::ioError;
		}

		std::vector<uint8_t> tail(preamble.tail_size());
		auto [recv_tail] = co_await helix_ng::exchangeMsgs(
			conversation,
			helix_ng::recvBuffer(tail.data(), tail.size())
		);
		if(auto e = checkServerIpc(recv_tail.error()); !e)
			co_return e.error() | toPosixError;

		auto resp = bragi::parse_head_tail<managarm::fs::ReadSymlinkResponse>(recv_resp, tail);
		recv_resp.reset();
		if(!resp) {
			std::cout << "posix: error decoding ReadSymlinkResponse" << std::endl;
			co_return Error::ioError;
		}
		if(resp->error() != managarm::fs::Errors::SUCCESS)
			co_return resp->error() | toPosixError;

		std::string target = std::move(resp->target());
		// On client-exclusive mounts, symlink contents cannot change:
		// there is no way to rewrite a symlink in place, and replacing it creates a new inode.
		if(_sb->nameCacheEnabled()) {
			std::lock_guard lock{_sb->mutex()};
			_cachedTarget = target;
		}
		co_return target;
	}

public:
	SymlinkNode(Superblock *sb, uint64_t inode, helix::UniqueLane lane)
	: Node{inode, std::move(lane), sb} { }

	~SymlinkNode() {
		_sb->forgetPeripheralNode(getInode());
	}

private:
	// Protected by the superblock mutex.
	std::optional<std::string> _cachedTarget;
};

smarter::shared_ptr<FsLink, LinkRc> Link::getParent() {
	std::lock_guard lock{_sb->mutex()};
	return _owner;
}

std::string Link::getName() {
	std::lock_guard lock{_sb->mutex()};
	assert(_owner);
	return _name;
}

std::pair<smarter::shared_ptr<FsLink, LinkRc>, std::string> Link::getParentAndName() {
	std::lock_guard lock{_sb->mutex()};
	return {_owner, _name};
}

template<typename Request>
async::result<frg::expected<Error>> Link::sendObstruction() {
	Request req;
	smarter::shared_ptr<FsLink, LinkRc> owner;
	{
		std::lock_guard lock{_sb->mutex()};
		assert(_owner);
		req.set_link_name(_name);
		owner = _owner;
	}

	// The owner keeps the directory node, and hence its lane, alive across the request.
	auto lane = static_cast<Node *>(owner->getTarget().get())->getLane();

	auto [offer, send_req, send_tail, recv_resp] = co_await helix_ng::exchangeMsgs(
		lane,
		helix_ng::offer(
			helix_ng::sendBragiHeadTail(req, frg::stl_allocator{}),
			helix_ng::recvInline()
		)
	);
	if(auto e = checkServerIpc({offer.error(), send_req.error(), send_tail.error(),
			recv_resp.error()}); !e)
		co_return e.error() | toPosixError;

	managarm::fs::SvrResponse resp;
	if(!resp.ParseFromArray(recv_resp.data(), recv_resp.length()))
		co_return Error::ioError;
	recv_resp.reset();
	if(resp.error() != managarm::fs::Errors::SUCCESS)
		co_return resp.error() | toPosixError;

	co_return frg::success_tag{};
}

async::result<frg::expected<Error>> Link::obstruct() {
	// Obstructions only stop server-side traversals, which posix does not use without the cap.
	if(!_sb->traverseLinksSupported())
		co_return Error::illegalOperationTarget;

	FRG_CO_TRY(co_await sendObstruction<managarm::fs::ObstructLinkRequest>());
	_obstructed.store(true, std::memory_order_release);

	co_return frg::success_tag{};
}

async::result<frg::expected<Error>> Link::unobstruct() {
	if(!_sb->traverseLinksSupported())
		co_return Error::illegalOperationTarget;

	FRG_CO_TRY(co_await sendObstruction<managarm::fs::UnobstructLinkRequest>());
	_obstructed.store(false, std::memory_order_release);

	co_return frg::success_tag{};
}

Link::~Link() {
	assert(!_cacheHashHook.in_list);
	// Neither the root link nor negative links are interned.
	if(_owner && _target)
		_sb->forgetLink(static_cast<Node *>(ownerNode())->getInode(),
				_name, static_cast<Node *>(_target.get())->getInode());
}

struct DirectoryNode final : Node {
private:
	VfsType getType() override {
		return VfsType::directory;
	}


	bool hasTraverseLinks() override {
		return _sb->traverseLinksSupported();
	}

	async::result<std::expected<smarter::shared_ptr<FsLink, LinkRc>, Error>>
	getLinkOrCreate(FsLink *parent, Process *process, std::string name, mode_t mode,
			bool exclusive, mode_t umask) override {
		assert(this->getType() == VfsType::directory);

		// The filesystem derives inheritance from its locked parent inode.
		auto credentials = process ? process->threadGroup()->creationCredentials()
				: protocols::fs::CreationCredentials{0, 0, {}};

		managarm::fs::GetLinkOrCreateRequest req;
		req.set_mode(mode);
		req.set_umask(umask);
		req.set_exclusive(exclusive);
		req.set_name(name);
		req.set_uid(credentials.uid);
		req.set_gid(credentials.gid);
		for(auto group : credentials.supplementaryGroups)
			req.add_groups(group);
		PendingMutation pending{_sb, this, name};

		auto [offer, send_head, send_tail, recv_resp, pull_node] = co_await helix_ng::exchangeMsgs(
			getLane(),
			helix_ng::offer(
				helix_ng::sendBragiHeadTail(req, frg::stl_allocator{}),
				helix_ng::recvInline(),
				helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage)
			)
		);
		if(auto e = checkServerIpc({offer.error(), send_head.error(), send_tail.error(),
				recv_resp.error()}); !e)
			co_return std::unexpected{e.error() | toPosixError};

		managarm::fs::GetLinkOrCreateResponse resp;
		if(!resp.ParseFromArray(recv_resp.data(), recv_resp.length()))
			co_return std::unexpected{Error::ioError};
		recv_resp.reset();
		if(resp.error() == managarm::fs::Errors::SUCCESS) {
			if(auto e = checkServerIpc(pull_node.error()); !e)
				co_return std::unexpected{e.error() | toPosixError};

			smarter::shared_ptr<FsLink, LinkRc> result;
			if (resp.file_type() == managarm::fs::FileType::DIRECTORY) {
				result = _sb->internalizeStructural(parent, name,
						resp.id(), pull_node.descriptor());
			}else{
				auto child = _sb->internalizePeripheralNode(resp.file_type(), resp.id(),
						pull_node.descriptor());
				result = _sb->internalizeLink(parent, name, std::move(child));
			}
			pending.complete(resp.serial());
			cacheLink(parent, name, result.get(), resp.serial());
			co_return result;
		} else {
			pending.complete(resp.serial());
			co_return std::unexpected{resp.error() | toPosixError};
		}
	}

	async::result<frg::expected<Error, std::pair<smarter::shared_ptr<FsLink, LinkRc>, size_t>>>
	traverseLinks(FsLink *parent, std::deque<std::string> path) override {
		// Resolve as many leading components as possible from the name cache.
		size_t consumed = 0;
		bool cacheMiss = false;
		smarter::shared_ptr<FsLink, LinkRc> lastLink;
		auto dirLink = parent->sharedFromThis();
		auto dir = smarter::static_pointer_cast<DirectoryNode>(sharedFromThis());
		while(!path.empty()) {
			const auto &name = path.front();
			if(name == "." || name == "..")
				break; // PathResolver handles these itself once we return.
			auto cached = dir->lookupCache(name);
			if(!cached) {
				cacheMiss = true;
				break;
			}
			// Negative entry: mirror the server-side walk, where any missing
			// component fails the entire traversal.
			if(!*cached)
				co_return Error::noSuchFile;
			lastLink = std::move(*cached);
			path.pop_front();
			++consumed;
			if(path.empty())
				break;
			// Mirror the server-side walk: stop at obstructions (mount points) and
			// at symlinks, fail on other non-directories.
			if(static_cast<Link *>(lastLink.get())->isObstructed())
				break;
			auto type = lastLink->getTarget()->getType();
			if(type == VfsType::symlink)
				break;
			if(type != VfsType::directory)
				co_return Error::notDirectory;
			dirLink = lastLink;
			dir = smarter::static_pointer_cast<DirectoryNode>(lastLink->getTarget());
		}

		if(consumed && !cacheMiss)
			co_return std::make_pair(std::move(lastLink), consumed);

		auto remote = FRG_CO_TRY(co_await dir->remoteTraverseLinks(dirLink.get(), std::move(path)));
		co_return std::make_pair(std::move(remote.first), consumed + remote.second);
	}

	async::result<frg::expected<Error, std::pair<smarter::shared_ptr<FsLink, LinkRc>, size_t>>>
	remoteTraverseLinks(FsLink *parent, std::deque<std::string> path) {
		managarm::fs::NodeTraverseLinksRequest req;
		for (auto &i : path)
			req.add_path_segments(i);

		auto [offer, send_head, send_tail, recv_resp] = co_await helix_ng::exchangeMsgs(
			getLane(),
			helix_ng::offer(
				helix_ng::want_lane,
				helix_ng::sendBragiHeadTail(req, frg::stl_allocator{}),
				helix_ng::recvInline()
			)
		);

		if(auto e = checkServerIpc(offer.error()); !e)
			co_return e.error() | toPosixError;
		auto conversation = offer.descriptor();
		if(auto e = checkServerIpc({send_head.error(), send_tail.error(), recv_resp.error()}); !e)
			co_return e.error() | toPosixError;

		auto preamble = bragi::read_preamble(recv_resp);
		if (preamble.error()) {
			recv_resp.reset();
			std::cout << "posix: error decoding preamble" << std::endl;
			auto [dismiss] = co_await helix_ng::exchangeMsgs(
				conversation, helix_ng::dismiss());
			(void)checkServerIpc(dismiss.error());
			co_return Error::ioError;
		}

		managarm::fs::NodeTraverseLinksResponse resp;
		if(!resp.ParseFromArray(recv_resp.data(), recv_resp.length()))
			co_return Error::ioError;
		recv_resp.reset();

		std::vector<uint8_t> tail(preamble.tail_size());
		auto [recv_tail, pull_desc] = co_await helix_ng::exchangeMsgs(
			conversation,
			helix_ng::recvBuffer(tail.data(), tail.size()),
			// TODO: We can just use the conversation lane instead.
			helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage)
		);
		if(auto e = checkServerIpc(recv_tail.error()); !e)
			co_return e.error() | toPosixError;

		bragi::limited_reader reader{tail.data(), tail.size()};
		if(!resp.decode_tail(reader)) {
			std::cout << "posix: error decoding tail" << std::endl;
			co_return Error::ioError;
		}

		if(resp.error() != managarm::fs::Errors::SUCCESS) {
			// Only a single-component traversal identifies which name is absent.
			if(resp.error() == managarm::fs::Errors::FILE_NOT_FOUND && path.size() == 1)
				cacheLink(parent, path.front(), nullptr, resp.serial());
			co_return resp.error() | toPosixError;
		}

		if(auto e = checkServerIpc(pull_desc.error()); !e)
			co_return e.error() | toPosixError;
		helix::UniqueLane pull_lane = pull_desc.descriptor();

		if(!resp.links_traversed() || resp.links_traversed() > path.size()
				|| resp.ids().empty() || resp.ids().size() > path.size()
				|| resp.serials().size() != resp.ids().size()) {
			std::cout << "posix: malformed NodeTraverseLinksResponse" << std::endl;
			co_return Error::ioError;
		}

		// The reply only reports inodes, so we cannot immediately tell which link they correspond to.
		// We replay the resolution rules to associate each link with the proper parent.
		smarter::shared_ptr<FsLink, LinkRc> link = nullptr;
		std::vector<smarter::shared_ptr<FsLink, LinkRc>> dirStack{parent->sharedFromThis()};
		for (size_t i = 0; i < resp.ids().size(); i++) {
			auto [pull_node] = co_await helix_ng::exchangeMsgs(
				pull_lane,
				helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage)
			);

			if(auto e = checkServerIpc(pull_node.error()); !e)
				co_return e.error() | toPosixError;

			bool last = i == resp.ids().size() - 1;

			if (path[i] == ".") {
				link = dirStack.back();
				continue;
			}else if (path[i] == "..") {
				if(dirStack.size() <= 1) // The server does not ascend past parent.
					co_return Error::ioError;
				dirStack.pop_back();
				link = dirStack.back();
				continue;
			}

			if (!last || resp.file_type() == managarm::fs::FileType::DIRECTORY) {
				link = _sb->internalizeStructural(dirStack.back().get(), path[i],
						resp.ids()[i], pull_node.descriptor());
			}else{
				auto child = _sb->internalizePeripheralNode(resp.file_type(), resp.ids()[i],
						pull_node.descriptor());
				link = _sb->internalizeLink(dirStack.back().get(), path[i], std::move(child));
			}
			static_cast<DirectoryNode *>(dirStack.back()->getTarget().get())
					->cacheLink(dirStack.back().get(), path[i], link.get(), resp.serials()[i]);

			if (!last)
				dirStack.push_back(link);
		}

		co_return std::make_pair(link, resp.links_traversed());
	}

	async::result<std::variant<Error, smarter::shared_ptr<FsLink, LinkRc>>>
	mkdir(FsLink *parent, Process *proc, std::string name, mode_t mode) override {
		auto fsContext = proc ? proc->fsContext() : nullptr;
		auto umask = fsContext ? fsContext->getUmask() : 0;

		auto owner = creationOwnership(proc);

		managarm::fs::MkdirRequest req;
		req.set_path(name);
		req.set_mode(mode & ~umask);
		req.set_uid(owner.uid);
		req.set_gid(owner.gid);
		PendingMutation pending{_sb, this, name};

		auto [offer, sendReq, sendTail, recvResp, pullNode] = co_await helix_ng::exchangeMsgs(
			getLane(),
			helix_ng::offer(
				helix_ng::sendBragiHeadTail(req, frg::stl_allocator{}),
				helix_ng::recvInline(),
				helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage)
			)
		);
		if(auto e = checkServerIpc({offer.error(), sendReq.error(), sendTail.error(),
				recvResp.error()}); !e)
			co_return e.error() | toPosixError;

		managarm::fs::SvrResponse resp;
		if(!resp.ParseFromArray(recvResp.data(), recvResp.length()))
			co_return Error::ioError;
		recvResp.reset();
		if(resp.error() == managarm::fs::Errors::SUCCESS) {
			if(auto e = checkServerIpc(pullNode.error()); !e)
				co_return e.error() | toPosixError;

			auto result = _sb->internalizeStructural(parent, name,
					resp.id(), pullNode.descriptor());
			pending.complete(resp.serial());
			cacheLink(parent, name, result.get(), resp.serial());
			co_return result;
		} else {
			pending.complete(resp.serial());
			co_return resp.error() | toPosixError;
		}
	}

	async::result<std::variant<Error, smarter::shared_ptr<FsLink, LinkRc>>>
	symlink(FsLink *parent, Process *process, std::string name, std::string path) override {
		auto owner = creationOwnership(process);

		managarm::fs::CntRequest req;
		req.set_req_type(managarm::fs::CntReqType::NODE_SYMLINK);
		req.set_name_length(name.size());
		req.set_target_length(path.size());
		req.set_uid(owner.uid);
		req.set_gid(owner.gid);
		PendingMutation pending{_sb, this, name};

		auto ser = req.SerializeAsString();
		auto [offer, sendReq, sendName, sendTarget, recvResp, pullNode]
			= co_await helix_ng::exchangeMsgs(getLane(),
			helix_ng::offer(
				helix_ng::sendBuffer(ser.data(), ser.size()),
				helix_ng::sendBuffer(name.data(), name.size()),
				helix_ng::sendBuffer(path.data(), path.size()),
				helix_ng::recvInline(),
				helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage)
			)
		);
		if(auto e = checkServerIpc({offer.error(), sendReq.error(), sendName.error(),
				sendTarget.error(), recvResp.error()}); !e)
			co_return e.error() | toPosixError;

		managarm::fs::SvrResponse resp;
		if(!resp.ParseFromArray(recvResp.data(), recvResp.length()))
			co_return Error::ioError;
		recvResp.reset();
		if(resp.error() == managarm::fs::Errors::SUCCESS) {
			if(auto e = checkServerIpc(pullNode.error()); !e)
				co_return e.error() | toPosixError;

			auto child = _sb->internalizePeripheralNode(managarm::fs::FileType::SYMLINK,
					resp.id(), pullNode.descriptor());
			auto result = _sb->internalizeLink(parent, name, std::move(child));
			pending.complete(resp.serial());
			cacheLink(parent, name, result.get(), resp.serial());
			co_return result;
		} else {
			pending.complete(resp.serial());
			co_return resp.error() | toPosixError;
		}
	}

	async::result<frg::expected<Error, smarter::shared_ptr<FsLink, LinkRc>>>
			getLink(FsLink *parent, std::string name) override {
		if(auto cached = lookupCache(name)) {
			if(!*cached)
				co_return Error::noSuchFile;
			co_return std::move(*cached);
		}

		managarm::fs::GetLinkRequest req;
		req.set_path(name);

		auto [offer, send_req, send_tail, recv_resp, pull_node] = co_await helix_ng::exchangeMsgs(
			getLane(),
			helix_ng::offer(
				helix_ng::sendBragiHeadTail(req, frg::stl_allocator{}),
				helix_ng::recvInline(),
				helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage)
			)
		);
		if(auto e = checkServerIpc({offer.error(), send_req.error(), send_tail.error(),
				recv_resp.error()}); !e)
			co_return e.error() | toPosixError;

		managarm::fs::SvrResponse resp;
		if(!resp.ParseFromArray(recv_resp.data(), recv_resp.length()))
			co_return Error::ioError;
		recv_resp.reset();
		if(resp.error() == managarm::fs::Errors::SUCCESS) {
			if(auto e = checkServerIpc(pull_node.error()); !e)
				co_return e.error() | toPosixError;

			smarter::shared_ptr<FsLink, LinkRc> result;
			if(resp.file_type() == managarm::fs::FileType::DIRECTORY) {
				result = _sb->internalizeStructural(parent, name,
						resp.id(), pull_node.descriptor());
			}else{
				auto child = _sb->internalizePeripheralNode(resp.file_type(), resp.id(),
						pull_node.descriptor());
				result = _sb->internalizeLink(parent, name, std::move(child));
			}
			cacheLink(parent, name, result.get(), resp.serial());
			co_return result;
		}else{
			if(resp.error() == managarm::fs::Errors::FILE_NOT_FOUND)
				cacheLink(parent, name, nullptr, resp.serial());
			co_return resp.error() | toPosixError;
		}
	}

	async::result<frg::expected<Error, smarter::shared_ptr<FsLink, LinkRc>>> link(FsLink *parent, std::string name,
			smarter::shared_ptr<FsNode> target) override {
		managarm::fs::LinkRequest req;
		req.set_path(name);
		req.set_fd(static_cast<Node *>(target.get())->getInode());
		PendingMutation pending{_sb, this, name};

		auto [offer, send_req, send_tail, recv_resp, pull_node] = co_await helix_ng::exchangeMsgs(
			getLane(),
			helix_ng::offer(
				helix_ng::sendBragiHeadTail(req, frg::stl_allocator{}),
				helix_ng::recvInline(),
				helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage)
			)
		);
		if(auto e = checkServerIpc({offer.error(), send_req.error(), send_tail.error(),
				recv_resp.error()}); !e)
			co_return e.error() | toPosixError;

		managarm::fs::SvrResponse resp;
		if(!resp.ParseFromArray(recv_resp.data(), recv_resp.length()))
			co_return Error::ioError;
		recv_resp.reset();
		if(resp.error() == managarm::fs::Errors::SUCCESS) {
			if(auto e = checkServerIpc(pull_node.error()); !e)
				co_return e.error() | toPosixError;

			smarter::shared_ptr<FsLink, LinkRc> result;
			if(resp.file_type() == managarm::fs::FileType::DIRECTORY) {
				result = _sb->internalizeStructural(parent, name,
						resp.id(), pull_node.descriptor());
			}else{
				auto child = _sb->internalizePeripheralNode(resp.file_type(), resp.id(),
						pull_node.descriptor());
				result = _sb->internalizeLink(parent, name, std::move(child));
			}
			pending.complete(resp.serial());
			cacheLink(parent, name, result.get(), resp.serial());
			co_return result;
		}else{
			pending.complete(resp.serial());
			co_return resp.error() | toPosixError;
		}
	}

	async::result<frg::expected<Error>> unlink(std::string name) override {
		managarm::fs::UnlinkRequest req;
		req.set_path(name);
		PendingMutation pending{_sb, this, name};

		auto [offer, send_req, send_tail, recv_resp] = co_await helix_ng::exchangeMsgs(
			getLane(),
			helix_ng::offer(
				helix_ng::sendBragiHeadTail(req, frg::stl_allocator{}),
				helix_ng::recvInline()
			)
		);
		if(auto e = checkServerIpc({offer.error(), send_req.error(), send_tail.error(),
				recv_resp.error()}); !e)
			co_return e.error() | toPosixError;

		managarm::fs::SvrResponse resp;
		if(!resp.ParseFromArray(recv_resp.data(), recv_resp.length()))
			co_return Error::ioError;
		recv_resp.reset();
		pending.complete(resp.serial());
		if(resp.error() != managarm::fs::Errors::SUCCESS)
			co_return resp.error() | toPosixError;

		co_return {};
	}

	async::result<frg::expected<Error>> rmdir(std::string name) override {
		managarm::fs::RmdirRequest req;
		req.set_path(name);
		PendingMutation pending{_sb, this, name};

		auto [offer, send_req, send_tail, recv_resp] = co_await helix_ng::exchangeMsgs(
			getLane(),
			helix_ng::offer(
				helix_ng::sendBragiHeadTail(req, frg::stl_allocator{}),
				helix_ng::recvInline()
			)
		);
		if(auto e = checkServerIpc({offer.error(), send_req.error(), send_tail.error(),
				recv_resp.error()}); !e)
			co_return e.error() | toPosixError;

		managarm::fs::SvrResponse resp;
		if(!resp.ParseFromArray(recv_resp.data(), recv_resp.length()))
			co_return Error::ioError;
		recv_resp.reset();

		pending.complete(resp.serial());
		if(resp.error() != managarm::fs::Errors::SUCCESS)
			co_return resp.error() | toPosixError;

		_sb->retireDirectory(resp.id());
		co_return {};
	}

	async::result<frg::expected<Error, smarter::shared_ptr<File, FileHandle>>>
	open(Process *, std::shared_ptr<MountView> mount, smarter::shared_ptr<FsLink, LinkRc> link,
			SemanticFlags semantic_flags) override {
		// Regular files do not support O_NONBLOCK.
		semantic_flags &= ~semanticNonBlock;

		if(semantic_flags & ~(semanticRead | semanticWrite | semanticAppend)){
			std::cout << "\e[31mposix: extern_fs DirectoryNode open() received illegal arguments:"
				<< std::bitset<32>(semantic_flags)
				<< "\nOnly semanticRead (0x2), semanticWrite (0x4) and semanticAppend (0x8) are allowed.\e[39m"
				<< std::endl;
			co_return Error::illegalArguments;
		}

		managarm::fs::NodeOpenRequest req;
		req.set_append((semantic_flags & semanticAppend) != 0);
		req.set_write((semantic_flags & semanticWrite) != 0);
		req.set_read((semantic_flags & semanticRead) != 0);

		auto [offer, send_req, recv_resp, pull_ctrl, pull_passthrough] = co_await helix_ng::exchangeMsgs(
			getLane(),
			helix_ng::offer(
				helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
				helix_ng::recvInline(),
				helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage),
				helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage)
			)
		);
		if(auto e = checkServerIpc({offer.error(), send_req.error(), recv_resp.error()}); !e)
			co_return e.error() | toPosixError;

		auto resp = bragi::parse_head_only<managarm::fs::NodeOpenResponse>(recv_resp);
		recv_resp.reset();
		if(!resp)
			co_return Error::ioError;
		// The lanes are only pushed if the open succeeded.
		if(resp->error() != managarm::fs::Errors::SUCCESS)
			co_return resp->error() | toPosixError;

		if(auto e = checkServerIpc({pull_ctrl.error(), pull_passthrough.error()}); !e)
			co_return e.error() | toPosixError;

		auto file = smarter::make_shared<OpenFile>(pull_ctrl.descriptor(),
				pull_passthrough.descriptor(), std::move(mount), std::move(link));
		file->setupWeakFile(file);
		co_return File::constructHandle(std::move(file));
	}

public:
	std::optional<smarter::shared_ptr<FsLink, LinkRc>> lookupCache(const std::string &name) {
		return _sb->nameCacheLookup(this, name);
	}

	// Callers must hold the superblock mutex.
	bool hasPendingMutation(const std::string &name) {
		return std::find(_pendingMutations.begin(), _pendingMutations.end(), name)
				!= _pendingMutations.end();
	}

	// Caches the result of a lookup that the server stamped with serial (see fs.bragi).
	// Passing nullptr for link creates a negative cache entry.
	void cacheLink(FsLink *parent, const std::string &name, FsLink *link, uint64_t serial) {
		if(!_sb->nameCacheEnabled())
			return;
		// PathResolver never resolves these through the cache.
		if(name == "." || name == "..")
			return;
		_sb->nameCacheInsert(this, parent, name, static_cast<Link *>(link), serial);
	}

	// Records that a mutation of this directory with the given serial completed.
	// Callers must hold the superblock mutex.
	void observeMutation(uint64_t serial) {
		_mutationSerial = std::max(_mutationSerial, serial);
	}

	DirectoryNode(Superblock *sb, uint64_t inode, helix::UniqueLane lane)
	: Node{inode, std::move(lane), sb} { }

	~DirectoryNode() {
		assert(_cacheEntries.empty());
		assert(_pendingMutations.empty());
		_sb->forgetStructural(getInode());
	}

private:
	friend struct Superblock;

	// All of the following are protected by the superblock mutex.

	// Entries that a directory owns, so that they can be dropped when the directory itself is removed.
	Superblock::NameCacheOwnerList _cacheEntries;
	// Set once the server removed the directory, see Superblock::retireDirectory().
	bool _removed = false;
	// Highest serial of a mutation of this directory that we have mirrored into the cache.
	// Lookups stamped with an older serial may have observed the state before it.
	uint64_t _mutationSerial = 0;
	// Holds names of link that in-flight mutations of this directory may be changing.
	// Lookups of them bypass the cache.
	std::vector<std::string> _pendingMutations;
};

Superblock::Superblock(helix::UniqueLane lane, std::shared_ptr<UnixDevice> device,
		uint64_t mountCaps, std::string fsType)
: LinkReclaimer{nameCacheCapacity}, _lane{std::move(lane)}, _mountCaps{mountCaps},
		device_{device}, fsType_{std::move(fsType)} {
	if(nameCacheEnabled())
		_nameCacheBuckets.resize(nameCacheBuckets);
	if(!device_)
		deviceMinor_ = allocateUnnamedDeviceId();
}

async::result<bool> Superblock::inactive() {
	// TODO: this is to prevent sysfs from being destroyed.
	// In the future, as part of bind mount work, this would be better implemented as a permanent hold for sysfs.
	if(!device_)
		co_return false;

	setCapacity(0);

	bool empty;
	{
		std::lock_guard lock{_mutex};
		empty = _activeStructural.empty() && _activePeripheralNodes.empty() && _activeLinks.empty();
	}
	if(!empty) {
		std::cout << "posix: Failed to inactive a " << fsType_ << " superblock. Please open a bug report." << std::endl;
		setCapacity(nameCacheCapacity);
		co_return false;
	}

	managarm::fs::UnmountRequest req;

	auto [offer, sendReq, recvResp] = co_await helix_ng::exchangeMsgs(_lane,
		helix_ng::offer(
			helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
			helix_ng::recvInline())
	);
	if(!checkServerIpc({offer.error(), sendReq.error(), recvResp.error()})) {
		std::cout << "posix: IPC failure while unmounting " << fsType_ << " superblock" << std::endl;
		co_return true;
	}

	auto resp = bragi::parse_head_only<managarm::fs::UnmountResponse>(recvResp);
	recvResp.reset();
	if(!resp || resp->error() != managarm::fs::Errors::SUCCESS)
		std::cout << "posix: Failed to unmount " << fsType_ << " superblock" << std::endl;

	co_return true;
}

async::result<Error> Superblock::synchronize(protocols::fs::SynchronizeFlags flags) {
	auto e = co_await protocols::fs::synchronize(_lane, flags);
	// Like FsSuperblock::synchronize(), file systems without a sync operation have nothing to flush.
	if(e == protocols::fs::Error::notSupported)
		co_return Error::success;
	co_return e | toPosixError;
}

FutureMaybe<smarter::shared_ptr<FsNode>> Superblock::createRegular(Process *process) {
	auto owner = creationOwnership(process);
	managarm::fs::CntRequest req;
	req.set_req_type(managarm::fs::CntReqType::SB_CREATE_REGULAR);
	req.set_uid(owner.uid);
	req.set_gid(owner.gid);

	auto [offer, send_req, recv_resp, pull_node] = co_await helix_ng::exchangeMsgs(
		_lane,
		helix_ng::offer(
			helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
			helix_ng::recvInline(),
			helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage)
		)
	);
	// Servers that do not implement SB_CREATE_REGULAR dismiss the request.
	if(!checkServerIpc({offer.error(), send_req.error(), recv_resp.error()}))
		co_return nullptr;

	managarm::fs::SvrResponse resp;
	if(!resp.ParseFromArray(recv_resp.data(), recv_resp.length()))
		co_return nullptr;
	recv_resp.reset();
	if(resp.error() == managarm::fs::Errors::SUCCESS) {
		if(!checkServerIpc(pull_node.error()))
			co_return nullptr;

		co_return internalizePeripheralNode(resp.file_type(), resp.id(),
				pull_node.descriptor());
	}else{
		co_return nullptr;
	}
}

async::result<frg::expected<Error, smarter::shared_ptr<FsLink, LinkRc>>>
		Superblock::rename(FsLink *source, FsLink *directory, std::string name) {
	if(directory->getTarget()->getType() != VfsType::directory)
		co_return Error::notDirectory;

	managarm::fs::RenameRequest req;
	Link *slink = static_cast<Link *>(source);
	// Read the name and the owner in one hold such that they belong to the same rename.
	std::string oldName;
	smarter::shared_ptr<FsLink, LinkRc> sourceOwner;
	{
		std::lock_guard lock{_mutex};
		oldName = slink->_name;
		sourceOwner = slink->_owner;
	}
	// Hold the directories: a concurrent rename of the same link may drop its owner.
	auto source_node = smarter::static_pointer_cast<DirectoryNode>(sourceOwner->getTarget());
	auto target_node = smarter::static_pointer_cast<DirectoryNode>(directory->getTarget());
	smarter::shared_ptr<Node> shared_node = smarter::static_pointer_cast<Node>(source->getTarget());
	req.set_inode_source(source_node->getInode());
	req.set_inode_target(target_node->getInode());
	req.set_old_name(oldName);
	req.set_new_name(name);
	PendingMutation sourcePending{this, source_node.get(), oldName};
	PendingMutation targetPending{this, target_node.get(), name};

	auto [offer, send_head, send_tail, recv_resp] = co_await helix_ng::exchangeMsgs(
		_lane,
		helix_ng::offer(
			helix_ng::sendBragiHeadTail(req, frg::stl_allocator{}),
			helix_ng::recvInline()
		)
	);

	if(auto e = checkServerIpc({offer.error(), send_head.error(), send_tail.error(),
			recv_resp.error()}); !e) {
		// Servers that do not implement renames dismiss the request.
		if(e.error() == ServerIpcError::notSupported) {
			sourcePending.complete(0);
			targetPending.complete(0);
			co_return Error::insufficientPermissions;
		}
		co_return e.error() | toPosixError;
	}

	managarm::fs::SvrResponse resp;
	if(!resp.ParseFromArray(recv_resp.data(), recv_resp.length()))
		co_return Error::ioError;
	recv_resp.reset();

	auto sourceRef = source->sharedFromThis();
	auto directoryRef = directory->sharedFromThis();
	// Dropped after releasing the mutex.
	smarter::shared_ptr<FsLink, LinkRc> oldOwner;
	EvictionList evicted;
	{
		std::lock_guard lock{_mutex};
		// Complete the pending mutations before slink->renameTo()
		// such that the old name does not persist in the cache. Mirroring the rename in the same
		// critical section prevents lookups that complete after the pending mutations end from
		// interning and caching a second link under the new name.
		endMutation(source_node.get(), oldName, resp.serial(), evicted);
		endMutation(target_node.get(), name, resp.serial(), evicted);
		sourcePending.release();
		targetPending.release();

		// Skip the rename if a later one of the same link was mirrored before this one.
		// A rename of a name onto another name of the same inode (serial zero) changes nothing.
		if(resp.error() == managarm::fs::Errors::SUCCESS && resp.serial()
				&& resp.serial() > slink->_renameSerial) {
			// A rename that was mirrored since we read oldName may have moved the link (in that case,
			// the server renamed whatever was at oldName by then). Hence, erase the link's current
			// key, and unhash it since renameTo() must not change the key of a hashed link.
			_activeLinks.erase({static_cast<Node *>(slink->ownerNode())->getInode(), slink->_name,
					shared_node->getInode()});
			if(slink->_cacheHashHook.in_list)
				nameCacheEvict(slink, evicted);
			oldOwner = slink->renameTo(std::move(directoryRef), name);
			_activeLinks[{target_node->getInode(), name, shared_node->getInode()}] = sourceRef;
			slink->_renameSerial = resp.serial();
		}
	}
	reclaimEvicted(evicted);

	if(resp.error() != managarm::fs::Errors::SUCCESS)
		co_return resp.error() | toPosixError;
	if(!resp.serial())
		co_return sourceRef;

	if(resp.id() && resp.file_type() == managarm::fs::FileType::DIRECTORY)
		retireDirectory(resp.id());
	co_return sourceRef;
}

smarter::shared_ptr<FsLink, LinkRc> Superblock::internalizeRoot(uint64_t id, helix::UniqueLane lane) {
	return makeReclaimableLink<Link>(linkReclaimer(), this, internalizeDirectory(id, std::move(lane)));
}

smarter::shared_ptr<Node> Superblock::internalizeDirectory(uint64_t id, helix::UniqueLane lane) {
	std::lock_guard lock{_mutex};
	auto entry = &_activeStructural[id];
	if(auto intern = entry->lock(); intern)
		return intern;

	auto node = makeFsShared<DirectoryNode>(this, id, std::move(lane));
	*entry = node;
	return node;
}

smarter::shared_ptr<FsLink, LinkRc> Superblock::internalizeStructural(FsLink *parent,
		std::string name, uint64_t id, helix::UniqueLane lane) {
	return internalizeLink(parent, std::move(name),
			internalizeDirectory(id, std::move(lane)));
}

smarter::shared_ptr<Node> Superblock::internalizePeripheralNode(int64_t type,
		int id, helix::UniqueLane lane) {
	std::lock_guard lock{_mutex};
	auto entry = &_activePeripheralNodes[id];
	auto intern = entry->lock();
	if(intern)
		return intern;

	smarter::shared_ptr<Node> node;
	switch(type) {
	case managarm::fs::FileType::REGULAR:
		node = makeFsShared<RegularNode>(this, id, std::move(lane));
		break;
	case managarm::fs::FileType::SYMLINK:
		node = makeFsShared<SymlinkNode>(this, id, std::move(lane));
		break;
	default:
		throw std::runtime_error("extern_fs: Unexpected file type");
	}
	*entry = node;
	return node;
}

smarter::shared_ptr<FsLink, LinkRc> Superblock::internalizeLink(FsLink *parent,
		std::string name, smarter::shared_ptr<Node> target) {
	auto parentInode = static_cast<Node *>(parent->getTarget().get())->getInode();
	auto parentRef = parent->sharedFromThis();
	std::lock_guard lock{_mutex};
	auto entry = &_activeLinks[{parentInode, name, target->getInode()}];
	if(auto intern = entry->lock(); intern)
		return intern;

	auto link = makeReclaimableLink<Link>(linkReclaimer(), this, std::move(parentRef),
			std::move(name), std::move(target));
	*entry = link;
	return link;
}

// The forget*() functions drop the references that they take after releasing the mutex.

void Superblock::forgetStructural(uint64_t id) {
	smarter::shared_ptr<DirectoryNode> intern;
	std::lock_guard lock{_mutex};
	auto it = _activeStructural.find(id);
	if(it == _activeStructural.end())
		return;
	intern = it->second.lock();
	if(!intern)
		_activeStructural.erase(it);
}

void Superblock::forgetPeripheralNode(uint64_t id) {
	smarter::shared_ptr<Node> intern;
	std::lock_guard lock{_mutex};
	auto it = _activePeripheralNodes.find(id);
	if(it == _activePeripheralNodes.end())
		return;
	intern = it->second.lock();
	if(!intern)
		_activePeripheralNodes.erase(it);
}

void Superblock::forgetLink(uint64_t ownerId, const std::string &name, uint64_t targetId) {
	smarter::shared_ptr<FsLink, LinkRc> intern;
	std::lock_guard lock{_mutex};
	auto it = _activeLinks.find({ownerId, name, targetId});
	if(it == _activeLinks.end())
		return;
	intern = it->second.lock();
	if(!intern)
		_activeLinks.erase(it);
}

Link *Superblock::nameCacheFind(FsNode *dir, const std::string &name, size_t hash) {
	if(_nameCacheBuckets.empty())
		return nullptr;
	auto &bucket = _nameCacheBuckets[hash & (nameCacheBuckets - 1)];
	for(auto it = bucket.begin(); it != bucket.end(); ++it) {
		Link *link = *it;
		if(link->_cacheHash == hash && link->ownerNode() == dir && link->_name == name)
			return link;
	}
	return nullptr;
}

std::optional<smarter::shared_ptr<FsLink, LinkRc>> Superblock::nameCacheLookup(DirectoryNode *dir,
		const std::string &name) {
	smarter::shared_ptr<FsLink, LinkRc> ref;
	// Negative hits only need the meta object for touch(): a strong reference would re-enlist
	// a negative link that is evicted concurrently, although it can never be found again.
	std::optional<PendingReclaim> negative;
	{
		std::lock_guard lock{_mutex};
		// The server may already have applied an in-flight mutation of the name.
		if(dir->hasPendingMutation(name))
			return std::nullopt;
		auto link = nameCacheFind(dir, name, nameCacheHash(dir, name));
		if(!link)
			return std::nullopt;
		// A hashed link has no references between the reclaimer's CAS in tryReclaim() and
		// onReclaim(). Report a miss for such a positive link: the refetch interns a fresh link.
		auto self = link->selfPtr();
		if(link->isNegative()) {
			negative.emplace(self.policy().meta());
		}else{
			if(!self.policy().try_increment())
				return std::nullopt;
			ref = smarter::shared_ptr<FsLink, LinkRc>{smarter::adopt_rc, self.get(), self.policy()};
		}
	}
	if(negative) {
		touch(negative->meta());
		return smarter::shared_ptr<FsLink, LinkRc>{};
	}
	touch(ref.policy().meta());
	return ref;
}

void Superblock::nameCacheInsert(DirectoryNode *dir, FsLink *parent, const std::string &name,
		Link *link, uint64_t serial) {
	assert(!_nameCacheBuckets.empty());
	// The hash and the owner list below are keyed by dir, while lookups and unhashing use ownerNode().
	assert(static_cast<Link *>(parent)->_target.get() == dir);
	// Dropped after releasing the mutex.
	smarter::shared_ptr<Link, LinkRc> negative;
	EvictionList evicted;
	bool present_already = false;
	{
		std::lock_guard lock{_mutex};
		// A lookup that raced the removal of this directory must not revive it.
		if(dir->_removed)
			return;
		// The lookup observed a state older than a mutation that we already mirrored.
		if(serial < dir->_mutationSerial)
			return;
		// The lookup might predate a mutation that the server already applied.
		if(dir->hasPendingMutation(name))
			return;
		// Only create negative links that are actually cached: an unhashed one would linger
		// in the reclaimer's LRU. Creating a link does not call into the reclaimer.
		if(!link) {
			negative = makeReclaimableLink<Link>(linkReclaimer(), this, parent->sharedFromThis(), name);
			link = negative.get();
		}
		// Links are interned under, and renamed in place to, the owner and name they are
		// resolved through; a link that was renamed since then no longer belongs to this entry.
		if(link->_owner.get() != parent || link->_name != name)
			return;

		auto hash = nameCacheHash(dir, name);
		if(auto present = nameCacheFind(dir, name, hash)) {
			if(present == link) {
				present_already = true;
			}else{
				// The name was re-created and now refers to a different link.
				nameCacheEvict(present, evicted);
			}
		}
		if(!present_already) {
			// The link stays alive on its own: the reclaimer holds a reference from construction on.
			link->_cacheHash = hash;
			_nameCacheBuckets[hash & (nameCacheBuckets - 1)].push_front(link);
			// Let the containing directory remember the link such that we can purge it on rmdir().
			dir->_cacheEntries.push_front(link);
		}
	}

	// The caller holds a reference to the link.
	if(present_already)
		touch(link->selfPtr().policy().meta());
	reclaimEvicted(evicted);
}

void Superblock::beginMutation(DirectoryNode *dir, const std::string &name) {
	std::lock_guard lock{_mutex};
	dir->_pendingMutations.push_back(name);
}

void Superblock::popMutation(DirectoryNode *dir, const std::string &name) {
	auto &pending = dir->_pendingMutations;
	auto it = std::find(pending.begin(), pending.end(), name);
	assert(it != pending.end());
	pending.erase(it);
}

void Superblock::endMutation(DirectoryNode *dir, const std::string &name, EvictionList &evicted) {
	popMutation(dir, name);
	if(auto link = nameCacheFind(dir, name, nameCacheHash(dir, name)))
		nameCacheEvict(link, evicted);
}

void Superblock::endMutation(DirectoryNode *dir, const std::string &name) {
	EvictionList evicted;
	{
		std::lock_guard lock{_mutex};
		endMutation(dir, name, evicted);
	}
	reclaimEvicted(evicted);
}

void Superblock::endMutation(DirectoryNode *dir, const std::string &name, uint64_t serial,
		EvictionList &evicted) {
	// The server did not mutate the directory, hence the cached entry is still valid.
	if(!serial) {
		popMutation(dir, name);
		return;
	}
	endMutation(dir, name, evicted);
	dir->observeMutation(serial);
}

void Superblock::endMutation(DirectoryNode *dir, const std::string &name, uint64_t serial) {
	EvictionList evicted;
	{
		std::lock_guard lock{_mutex};
		endMutation(dir, name, serial, evicted);
	}
	reclaimEvicted(evicted);
}

void Superblock::nameCacheUnhash(Link *link) {
	auto &bucket = _nameCacheBuckets[link->_cacheHash & (nameCacheBuckets - 1)];
	bucket.erase(bucket.iterator_to(link));
	auto &owned = static_cast<DirectoryNode *>(link->ownerNode())->_cacheEntries;
	owned.erase(owned.iterator_to(link));
}

// Drops an entry from the cache: it cannot be found by name anymore, hence it is only worth
// keeping around while something else still references it.
void Superblock::nameCacheEvict(Link *link, EvictionList &evicted) {
	nameCacheUnhash(link);
	evicted.emplace_back(link->selfPtr().policy().meta());
}

void Superblock::reclaimEvicted(EvictionList &evicted) {
	for(auto &pending : evicted)
		reclaim(pending.meta());
	evicted.clear();
}

void Superblock::onReclaim(LinkMetaObjectBase *meta) {
	std::lock_guard lock{_mutex};
	auto link = static_cast<LinkMetaObject<Link> *>(meta)->get();
	// Entries reference the link of the directory that owns them; hence they are never owned
	// by a link that is being reclaimed. The directory itself may have other links.
	if(link->_target && link->_target->getType() == VfsType::directory) {
		for(auto entry : static_cast<DirectoryNode *>(link->_target.get())->_cacheEntries)
			assert(entry->_owner.get() != link);
	}
	if(link->_cacheHashHook.in_list)
		nameCacheUnhash(link);
}

void Superblock::nameCachePurge(DirectoryNode *dir, EvictionList &evicted) {
	while(!dir->_cacheEntries.empty())
		nameCacheEvict(dir->_cacheEntries.front(), evicted);
}

void Superblock::retireDirectory(uint64_t inode) {
	// There is nothing to drop for a directory that we never interned.
	// The reference that pins the directory is only dropped after releasing the mutex.
	smarter::shared_ptr<DirectoryNode> dir;
	EvictionList evicted;
	{
		std::lock_guard lock{_mutex};
		if(auto it = _activeStructural.find(inode); it != _activeStructural.end())
			dir = it->second.lock();
		if(dir) {
			dir->_removed = true;
			nameCachePurge(dir.get(), evicted);
		}
	}
	reclaimEvicted(evicted);
}

async::result<frg::expected<Error, FsStats>> Superblock::getFsStats() {
	managarm::fs::GetFsStatsRequest req;

	auto [offer, send_req, recv_resp] = co_await helix_ng::exchangeMsgs(
		_lane,
		helix_ng::offer(
			helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
			helix_ng::recvInline()
		)
	);
	if(auto e = checkServerIpc({offer.error(), send_req.error(), recv_resp.error()}); !e)
		co_return e.error() | toPosixError;

	managarm::fs::GetFsStatsResponse resp;
	if(!resp.ParseFromArray(recv_resp.data(), recv_resp.length()))
		co_return Error::ioError;
	recv_resp.reset();

	if(resp.error() != managarm::fs::Errors::SUCCESS)
		co_return resp.error() | toPosixError;

	FsStats stats{};
	stats.fsType = resp.fs_type();
	stats.blockSize = resp.block_size();
	stats.fragmentSize = resp.fragment_size();
	stats.numBlocks = resp.num_blocks();
	stats.blocksFree = resp.blocks_free();
	stats.blocksFreeUser = resp.blocks_free_user();
	stats.numInodes = resp.num_inodes();
	stats.inodesFree = resp.inodes_free();
	stats.inodesFreeUser = resp.inodes_free_user();
	stats.maxNameLength = resp.max_name_length();
	stats.fsid[0] = resp.fsid0();
	stats.fsid[1] = resp.fsid1();
	stats.flags = resp.flags();

	co_return stats;
}

} // anonymous namespace

smarter::shared_ptr<FsLink, LinkRc> createRoot(helix::UniqueLane sb_lane, helix::UniqueLane lane,
		std::shared_ptr<UnixDevice> device, uint64_t mountCaps, std::string fs_type,
		uint64_t root_inode) {
	auto sb = new Superblock{std::move(sb_lane), device, mountCaps, std::move(fs_type)};
	return sb->internalizeRoot(root_inode, std::move(lane));
}

smarter::shared_ptr<File, FileHandle>
createFile(helix::UniqueLane lane, std::shared_ptr<MountView> mount, smarter::shared_ptr<FsLink, LinkRc> link) {
	auto file = smarter::make_shared<OpenFile>(helix::UniqueLane{},
			std::move(lane), std::move(mount), std::move(link));
	file->setupWeakFile(file);
	return File::constructHandle(std::move(file));
}

} // namespace extern_fs
