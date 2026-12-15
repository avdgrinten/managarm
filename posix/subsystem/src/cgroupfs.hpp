#pragma once

#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <async/cancellation.hpp>
#include <async/mutex.hpp>
#include <protocols/fs/server.hpp>

#include "vfs.hpp"

struct Process;
struct ThreadGroup;
struct FileDescriptor;

namespace cgroupfs {

struct LinkCompare;
struct Link;
struct DirectoryNode;
struct ProcsNode;

struct Membership {
	// Lifecycle operations require exclusive processGraphMutex.
	static void enterRoot(ThreadGroup &group, smarter::shared_ptr<FsLink, LinkRc> root);
	static void inherit(ThreadGroup &group, const ThreadGroup &parent);
	static void leave(ThreadGroup &group);

	static void drainNotifications();
	static std::string procPath(const ThreadGroup &group);

private:
	friend struct ProcsNode;
	static void enrollLocked(ThreadGroup &group, smarter::shared_ptr<FsLink, LinkRc> link);
	static void updatePopulationLocked(FsLink &start, FsLink *stop, bool entering);
	static Error move(
	    FsLink &procsLink,
	    Process &writer,
	    pid_t pid,
	    const protocols::fs::CreationCredentials &openerCredentials
	);
};

// ----------------------------------------------------------------------------
// FS data structures.
// This API is only intended for private use.
// ----------------------------------------------------------------------------

struct LinkCompare {
	struct is_transparent { };

	bool operator() (const smarter::shared_ptr<Link, LinkRc> &a, const smarter::shared_ptr<Link, LinkRc> &b) const;
	bool operator() (const smarter::shared_ptr<Link, LinkRc> &link, const std::string &name) const;
	bool operator() (const std::string &name, const smarter::shared_ptr<Link, LinkRc> &link) const;
};

struct RegularFile final : FileWithDefaults {
	friend struct ProcsNode;

public:
	static void serve(smarter::shared_ptr<RegularFile> file);

	explicit RegularFile(
	    std::shared_ptr<MountView> mount,
	    smarter::shared_ptr<FsLink, LinkRc> link,
	    std::optional<protocols::fs::CreationCredentials> openerCredentials
	);

	void handleClose() override;

	async::result<frg::expected<Error, off_t>> seek(off_t offset, VfsSeek whence) override;
	async::result<frg::expected<Error, off_t>> getPosition() override;

	async::result<std::expected<size_t, Error>>
	readSome(Process *, void *data, size_t max_length, async::cancellation_token ct) override;

	async::result<frg::expected<Error, size_t>>
	writeAll(Process *, const void *data, size_t length) override;

	helix::BorrowedDescriptor getPassthroughLane() override;

private:
	const std::optional<protocols::fs::CreationCredentials> openerCredentials_;
	helix::UniqueLane _passthrough;
	async::cancellation_event _cancelServe;

	async::mutex _mutex;
	// Protected by _mutex.
	bool _cached;
	// Protected by _mutex.
	std::string _buffer;
	// Protected by _mutex.
	size_t _offset;
};

struct DirectoryFile final : FileWithDefaults {
public:
	static void serve(smarter::shared_ptr<DirectoryFile> file);

	explicit DirectoryFile(std::shared_ptr<MountView> mount, smarter::shared_ptr<FsLink, LinkRc> link);

	void handleClose() override;

	FutureMaybe<std::expected<protocols::fs::ReadEntriesResult, managarm::fs::Errors>> readEntries() override;
	helix::BorrowedDescriptor getPassthroughLane() override;

private:
	// TODO: Remove this and extract it from the associatedLink().
	DirectoryNode *_node;

	helix::UniqueLane _passthrough;
	async::cancellation_event _cancelServe;

	std::mutex _positionMutex;
	// Protected by _positionMutex.
	DotEntriesPhase _dots = DotEntriesPhase::dot;
	// Protected by _positionMutex. Name of the last entry that readEntries() returned.
	std::optional<std::string> _lastName;
	// Protected by _positionMutex.
	size_t _numEntries = 0;
};

struct Link final : FsLink {
	explicit Link(smarter::shared_ptr<FsNode> target);

	explicit Link(smarter::shared_ptr<FsLink, LinkRc> owner,
			std::string name, smarter::shared_ptr<FsNode> target);

	smarter::shared_ptr<FsLink, LinkRc> getParent() override;
	std::string getName() override;
	smarter::shared_ptr<FsNode> getTarget() override;

private:
	smarter::shared_ptr<FsLink, LinkRc> _owner;
	std::string _name;
	smarter::shared_ptr<FsNode> _target;
};

struct RegularNode : FsNode {
	friend struct RegularFile;
	friend struct Membership;

	explicit RegularNode(mode_t mode, DefaultOps defaultOps = 0);
	void initializeOwner(CreationOwnership owner) { owner_ = owner; }
	virtual ~RegularNode() = default;

	VfsType getType() override;
	async::result<frg::expected<Error, FileStats>> getStats() override;
	async::result<frg::expected<Error, smarter::shared_ptr<File, FileHandle>>>
	open(Process *, std::shared_ptr<MountView> mount, smarter::shared_ptr<FsLink, LinkRc> link,
			SemanticFlags semantic_flags) override;

	async::result<Error> chmodForCaller(Process &process, int mode) override;
	async::result<std::expected<void, Error>>
	chownForCaller(Process &process, std::optional<uid_t> uid, std::optional<gid_t> gid) override;

protected:
	CreationOwnership owner_{0, 0, false};
	mode_t mode_;
	bool writableByLocked(const protocols::fs::CreationCredentials &credentials) const;
	virtual bool acceptsWrites() const { return false; }
	virtual bool usesOpenerCredentials() const { return false; }
	virtual std::string show(FsLink &link) = 0;
	virtual Error store(RegularFile &file, Process &writer, std::string_view buffer) = 0;
};

struct SuperBlock final : FsSuperblock {
public:
	SuperBlock() {
		deviceMinor_ = allocateUnnamedDeviceId();
	}

	FutureMaybe<smarter::shared_ptr<FsNode>> createRegular(Process *) override;

	async::result<frg::expected<Error, smarter::shared_ptr<FsLink, LinkRc>>>
			rename(FsLink *source, FsLink *directory, std::string name) override;
	async::result<frg::expected<Error, FsStats>> getFsStats() override;

	std::string getFsType() override {
		return "cgroup2";
	}

	dev_t deviceNumber() override {
		return makedev(0, deviceMinor_);
	}

private:
	unsigned int deviceMinor_;
};

struct DirectoryNode final : FsNode {
	friend struct DirectoryFile;
	friend struct EventsNode;
	friend struct Membership;
	friend struct ProcsNode;
	friend struct RegularNode;
	friend struct SubtreeControlNode;

	static smarter::shared_ptr<Link, LinkRc> createRootDirectory();

	DirectoryNode(CreationOwnership owner = {0, 0, false}, mode_t mode = 0755);

	smarter::shared_ptr<Link, LinkRc> directMkregular(FsLink *parent, std::string name,
			smarter::shared_ptr<RegularNode> regular);
	smarter::shared_ptr<Link, LinkRc> directMknode(FsLink *parent, std::string name,
			smarter::shared_ptr<FsNode> node);
	async::result<std::variant<Error, smarter::shared_ptr<FsLink, LinkRc>>>
	mkdir(FsLink *parent, Process *, std::string name, mode_t mode) override;

	VfsType getType() override;
	async::result<frg::expected<Error, FileStats>> getStats() override;

	async::result<frg::expected<Error, smarter::shared_ptr<FsLink, LinkRc>>> link(FsLink *parent, std::string name,
			smarter::shared_ptr<FsNode> target) override;

	async::result<frg::expected<Error, smarter::shared_ptr<File, FileHandle>>>
	open(Process *, std::shared_ptr<MountView> mount, smarter::shared_ptr<FsLink, LinkRc> link,
			SemanticFlags semantic_flags) override;
	async::result<frg::expected<Error, smarter::shared_ptr<FsLink, LinkRc>>> getLink(FsLink *parent, std::string name) override;
	async::result<std::expected<smarter::shared_ptr<FsLink, LinkRc>, Error>>
	getLinkOrCreate(FsLink *, Process *, std::string name, mode_t, bool exclusive, mode_t) override;
	async::result<frg::expected<Error>> unlink(std::string name) override;
	async::result<frg::expected<Error>> rmdir(std::string name) override;

	async::result<Error> chmodForCaller(Process &process, int mode) override;
	async::result<std::expected<void, Error>>
	chownForCaller(Process &process, std::optional<uid_t> uid, std::optional<gid_t> gid) override;

	std::expected<smarter::shared_ptr<Link, LinkRc>, Error> createCgroupDirectory(FsLink *parent, std::string name, CreationOwnership owner, mode_t mode);
	void createCgroupFiles(FsLink *parent);

private:
	CreationOwnership owner_;
	mode_t mode_;
	// Protected by treeMutex in cgroupfs.cpp.
	std::set<smarter::shared_ptr<Link, LinkRc>, LinkCompare> _entries;
	// Protected by treeMutex. Contains only live thread group IDs.
	std::set<pid_t> members_;
	// Protected by treeMutex. Counts live groups in this directory and its descendants.
	size_t subtreeMembers_ = 0;
	// Protected by treeMutex after publication.
	smarter::shared_ptr<FsNode> eventsNode_;
	// Set by rmdir(). Protected by treeMutex in cgroupfs.cpp.
	bool _dead = false;
};

struct ProcsNode final : RegularNode {
	ProcsNode() : RegularNode{0644} {}

	bool acceptsWrites() const override { return true; }
	bool usesOpenerCredentials() const override { return true; }
	std::string show(FsLink &link) override;
	Error store(RegularFile &file, Process &writer, std::string_view buffer) override;
};

struct ControllersNode final : RegularNode {
	ControllersNode() : RegularNode{0444} {}

	std::string show(FsLink &link) override;
	Error store(RegularFile &file, Process &writer, std::string_view buffer) override;
};

struct SubtreeControlNode final : RegularNode {
	SubtreeControlNode() : RegularNode{0644} {}

	bool acceptsWrites() const override { return true; }
	std::string show(FsLink &link) override;
	Error store(RegularFile &file, Process &writer, std::string_view buffer) override;
};

struct EventsNode final : RegularNode {
	EventsNode() : RegularNode{0444, defaultSupportsObservers} {}

	std::string show(FsLink &link) override;
	Error store(RegularFile &file, Process &writer, std::string_view buffer) override;
};

struct LinkNode : FsNode {
	LinkNode();

	async::result<frg::expected<Error, FileStats>> getStats() override {
		std::cout << "\e[31mposix: Fix cgroupfs LinkNode::getStats()\e[39m" << std::endl;
		co_return FileStats{};
	}


	VfsType getType() override {
		return VfsType::symlink;
	}
};

} // namespace cgroupfs

smarter::shared_ptr<FsLink, LinkRc> getCgroupfs();
