#pragma once

#include <mutex>
#include <optional>
#include <string>

#include <async/cancellation.hpp>
#include <async/mutex.hpp>
#include <protocols/fs/server.hpp>

#include "vfs.hpp"

struct Process;
struct FileDescriptor;

namespace cgroupfs {

struct LinkCompare;
struct Link;
struct DirectoryNode;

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
public:
	static void serve(smarter::shared_ptr<RegularFile> file);

	explicit RegularFile(std::shared_ptr<MountView> mount, smarter::shared_ptr<FsLink, LinkRc> link);

	void handleClose() override;

	async::result<frg::expected<Error, off_t>> seek(off_t offset, VfsSeek whence) override;
	async::result<frg::expected<Error, off_t>> getPosition() override;

	async::result<std::expected<size_t, Error>>
	readSome(Process *, void *data, size_t max_length, async::cancellation_token ct) override;

	async::result<frg::expected<Error, size_t>>
	writeAll(Process *, const void *data, size_t length) override;

	helix::BorrowedDescriptor getPassthroughLane() override;

private:
	helix::UniqueLane _passthrough;
	async::cancellation_event _cancelServe;

	// Held across show().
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

	RegularNode();
	void initializeOwner(CreationOwnership owner) { owner_ = owner; }
	virtual ~RegularNode() = default;

	VfsType getType() override;
	async::result<frg::expected<Error, FileStats>> getStats() override;
	async::result<frg::expected<Error, smarter::shared_ptr<File, FileHandle>>>
	open(Process *, std::shared_ptr<MountView> mount, smarter::shared_ptr<FsLink, LinkRc> link,
			SemanticFlags semantic_flags) override;

	async::result<Error> chmod(int) override {
		co_return Error::success;
	}

protected:
	CreationOwnership owner_{0, 0, false};
	virtual async::result<std::string> show() = 0;
	virtual async::result<void> store(std::string buffer) = 0;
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
	async::result<frg::expected<Error>> unlink(std::string name) override;
	async::result<frg::expected<Error>> rmdir(std::string name) override;

	async::result<Error> chmod(int) override {
		co_return Error::success;
	}

	std::expected<smarter::shared_ptr<Link, LinkRc>, Error> createCgroupDirectory(FsLink *parent, std::string name, CreationOwnership owner, mode_t mode);
	void createCgroupFiles(FsLink *parent);

private:
	CreationOwnership owner_;
	mode_t mode_;
	// Protected by treeMutex in cgroupfs.cpp.
	std::set<smarter::shared_ptr<Link, LinkRc>, LinkCompare> _entries;
	// Set by rmdir(). Protected by treeMutex in cgroupfs.cpp.
	bool _dead = false;
};

struct ProcsNode final : RegularNode {
	ProcsNode() {}

	async::result<std::string> show() override;
	async::result<void> store(std::string) override;
private:
	// Process *_process;
};

struct ControllersNode final : RegularNode {
	ControllersNode() {}

	async::result<std::string> show() override;
	async::result<void> store(std::string) override;
private:
	// Process *_process;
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
