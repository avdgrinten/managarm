
#include <string.h>

#include <bragi/helpers-std.hpp>
#include <core/dispatch.hpp>
#include <core/ipc-errors.hpp>
#include <helix/dispatcher-pool.hpp>
#include <helix/memory.hpp>
#include <protocols/fs/client.hpp>
#include <protocols/fs/defs.hpp>

#include "common.hpp"
#include "device.hpp"
#include "extern_fs.hpp"
#include "process.hpp"
#include "tmp_fs.hpp"
#include <fs.bragi.hpp>
#include <posix.bragi.hpp>

#include <bitset>

UnixDeviceRegistry charRegistry;
UnixDeviceRegistry blockRegistry;

// --------------------------------------------------------
// UnixDevice
// --------------------------------------------------------

async::result<std::expected<smarter::shared_ptr<FsLink, LinkRc>, Error>> UnixDevice::mount(std::string) {
	// TODO: Return an error.
	throw std::logic_error("Device cannot be mounted!");
}

async::result<std::expected<void, Error>> UnixDevice::swapon() {
	co_return std::unexpected{Error::illegalOperationTarget};
}

async::result<Error> UnixDevice::synchronize(protocols::fs::SynchronizeFlags) {
	co_return Error::success;
}

// --------------------------------------------------------
// UnixDeviceRegistry
// --------------------------------------------------------

void UnixDeviceRegistry::install(std::shared_ptr<UnixDevice> device) {
	assert(device->getId() != DeviceId(0, 0));
	{
		std::unique_lock lock{_mutex};
		// TODO: Ensure that the insert succeeded.
		_devices.insert(device);
	}

	// Create the node synchronously such that it exists once install() returns.
	// Like Linux, we do not fail the device if its node cannot be created
	// (e.g., because userspace created a conflicting file in /dev).
	auto node_path = device->nodePath();
	if(node_path.empty())
		return;
	auto result = tmp_fs::createDevtmpfsNode(getDevtmpfs().get(), node_path,
			device->type(), device->getId());
	if(!result)
		std::cout << "posix: Failed to create device node /dev/" << node_path
				<< ": " << result.error() << std::endl;
}

std::shared_ptr<UnixDevice> UnixDeviceRegistry::get(DeviceId id) {
	std::shared_lock lock{_mutex};
	auto it = _devices.find(id);
	if(it == _devices.end())
		return nullptr;
	return *it;
}

std::vector<std::shared_ptr<UnixDevice>> UnixDeviceRegistry::devices() {
	std::shared_lock lock{_mutex};
	return {_devices.begin(), _devices.end()};
}

async::result<frg::expected<Error, smarter::shared_ptr<File, FileHandle>>>
openDevice(Process *process, VfsType type, DeviceId id, std::shared_ptr<MountView> mount,
	smarter::shared_ptr<FsLink, LinkRc> link, SemanticFlags semantic_flags) {
	if(type == VfsType::charDevice) {
		auto device = charRegistry.get(id);
		if(device == nullptr)
			co_return Error::noBackingDevice;
		co_return co_await device->open(process, std::move(mount), std::move(link),
				semantic_flags);
	}else{
		assert(type == VfsType::blockDevice);
		auto device = blockRegistry.get(id);
		if(device == nullptr)
			co_return Error::noBackingDevice;
		co_return co_await device->open(process, std::move(mount), std::move(link),
				semantic_flags);
	}
}

// --------------------------------------------------------
// devtmpfs functions.
// --------------------------------------------------------

smarter::shared_ptr<FsLink, LinkRc> getDevtmpfs() {
	static smarter::shared_ptr<FsLink, LinkRc> devtmpfs = tmp_fs::createDevTmpFsRoot();
	return devtmpfs;
}

// --------------------------------------------------------
// File implementation for external devices.
// --------------------------------------------------------

namespace {

constexpr bool logStatusSeqlock = false;

struct DeviceFile : FileWithDefaults {
private:
	async::result<frg::expected<Error, off_t>> seek(off_t offset, VfsSeek whence) override {
		std::expected<int64_t, protocols::fs::Error> result;
		if(whence == VfsSeek::absolute) {
			result = co_await _file.seekAbsolute(offset);
		} else if(whence == VfsSeek::relative) {
			result = co_await _file.seekRelative(offset);
		} else {
			assert(whence == VfsSeek::eof);
			result = co_await _file.seekEof(offset);
		}
		if(!result)
			co_return result.error() | toPosixError;
		co_return result.value();
	}

	// TODO: Ensure that the process is null? Pass credentials of the thread in the request?
	async::result<std::expected<size_t, Error>>
	readSome(Process *, void *data, size_t max_length, async::cancellation_token ce) override {
		auto res = co_await _file.readSome(data, max_length, ce);
		co_return res.transform_error(toPosixError);
	}

	async::result<frg::expected<Error, size_t>>
	writeAll(Process *, const void *data, size_t length) override {
		size_t progress = 0;
		while(progress < length) {
			auto chunk = co_await _file.writeSome(
					reinterpret_cast<const char *>(data) + progress,
					length - progress);
			if(!chunk) {
				// Like Linux, report partial writes; the next write returns the error.
				if(progress)
					co_return progress;
				co_return chunk.error() | toPosixError;
			}
			progress += chunk.value();
		}
		co_return length;
	}

	async::result<frg::expected<Error, PollWaitResult>> pollWait(Process *,
			uint64_t sequence, int mask,
			async::cancellation_token cancellation = {}) override {
		auto resultOrError = co_await _file.pollWait(sequence, mask, cancellation);
		if(!resultOrError)
			co_return resultOrError.error() | toPosixError;
		co_return resultOrError.value();
	}

	async::result<frg::expected<Error, PollStatusResult>> pollStatus(Process *) override {
		auto pollOverIpc = [this] ()
				-> async::result<frg::expected<Error, PollStatusResult>> {
			auto resultOrError = co_await _file.pollStatus();
			if(!resultOrError)
				co_return resultOrError.error() | toPosixError;
			co_return resultOrError.value();
		};

		if(!_statusMapping) {
			std::cout << "posix: No file status page. DeviceFile::pollStatus()"
					" falls back to slower IPC request" << std::endl;
			co_return co_await pollOverIpc();
		}

		auto page = reinterpret_cast<protocols::fs::StatusPage *>(_statusMapping.get());

		// Start the seqlock read.
		auto seqlock = __atomic_load_n(&page->seqlock, __ATOMIC_ACQUIRE);
		if(seqlock & 1) {
			if(logStatusSeqlock)
				std::cout << "posix: Status page update in progess;"
						" falling back to IPC request." << std::endl;
			co_return co_await pollOverIpc();
		}

		// Perform the actual loads.
		auto sequence = __atomic_load_n(&page->sequence, __ATOMIC_RELAXED);
		auto status = __atomic_load_n(&page->status, __ATOMIC_RELAXED);

		// Finish the seqlock read.
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if(__atomic_load_n(&page->seqlock, __ATOMIC_RELAXED) != seqlock) {
			if(logStatusSeqlock)
				std::cout << "posix: Stale data from status page;"
						" falling back to IPC request." << std::endl;
			co_return co_await pollOverIpc();
		}

		// TODO: Return a full edge mask or edges since sequence zero.
		co_return PollStatusResult{sequence, status};
	}

	FutureMaybe<std::expected<helix::UniqueDescriptor, Error>> accessMemory() override {
		auto memory = co_await _file.accessMemory();
		co_return std::move(memory).transform_error(toPosixError);
	}

	async::result<Error> synchronize(protocols::fs::SynchronizeFlags flags) override {
		auto e = co_await protocols::fs::synchronize(_file.getLane(), flags);
		// Like Linux, report EINVAL for devices that cannot be synchronized.
		if(e == protocols::fs::Error::notSupported)
			co_return Error::illegalOperationTarget;
		co_return e | toPosixError;
	}

	helix::BorrowedDescriptor getPassthroughLane() override {
		return _file.getLane();
	}

	uint64_t getFdPersonality() override {
		return _fdPersonality;
	}

public:
	DeviceFile(helix::UniqueLane control, helix::UniqueLane lane,
			std::shared_ptr<MountView> mount, smarter::shared_ptr<FsLink, LinkRc> link,
			helix::Mapping status_mapping, uint64_t fd_personality)
	: FileWithDefaults{FileKind::unknown,  StructName::get("devicefile"), std::move(mount), std::move(link)},
			_control{std::move(control)}, _file{std::move(lane)},
			_statusMapping{std::move(status_mapping)}, _fdPersonality{fd_personality} { }

	~DeviceFile() override {
		// It's not necessary to do any cleanup here.
	}

	void handleClose() override {
		// Close the control lane to inform the server that we closed the file.
		_control = helix::UniqueLane{};
	}

private:
	helix::UniqueLane _control;
	protocols::fs::File _file;
	helix::Mapping _statusMapping;
	uint64_t _fdPersonality;
};

} // anonymous namespace

// --------------------------------------------------------
// External device helpers.
// --------------------------------------------------------

async::result<frg::expected<Error, smarter::shared_ptr<File, FileHandle>>>
openExternalDevice(helix::BorrowedLane lane,
		std::shared_ptr<MountView> mount, smarter::shared_ptr<FsLink, LinkRc> link,
		SemanticFlags semantic_flags) {
	if(semantic_flags & ~(semanticNonBlock | semanticRead | semanticWrite | semanticAppend)){
		std::cout << "\e[31mposix: openExternalDevice() received illegal arguments:"
			<< std::bitset<32>(semantic_flags)
			<< "\nOnly semanticNonBlock (0x1), semanticRead (0x2) and semanticWrite(0x4) are allowed.\e[39m"
			<< std::endl;
		co_return Error::illegalArguments;
	}

	uint32_t open_flags = 0;
	if(semantic_flags & semanticNonBlock)
		open_flags |= managarm::fs::OpenFlags::OF_NONBLOCK;

	managarm::fs::CntRequest req;
	req.set_req_type(managarm::fs::CntReqType::DEV_OPEN);
	req.set_flags(open_flags);

	auto ser = req.SerializeAsString();
	auto [offer, send_req, recv_resp, pull_pt] = co_await helix_ng::exchangeMsgs(lane,
		helix_ng::offer(
			helix_ng::want_lane,
			helix_ng::sendBuffer(ser.data(), ser.size()),
			helix_ng::recvInline(),
			helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage))
	);
	if(auto e = checkServerIpc(offer.error()); !e)
		co_return e.error() | toPosixError;
	auto conversation = offer.descriptor();
	if(auto e = checkServerIpc({send_req.error(), recv_resp.error()}); !e)
		co_return e.error() | toPosixError;

	managarm::fs::SvrResponse resp;
	if(!resp.ParseFromArray(recv_resp.data(), recv_resp.length()))
		co_return Error::ioError;
	recv_resp.reset();
	// The server does not push a lane on failure.
	if(resp.error() != managarm::fs::Errors::SUCCESS)
		co_return resp.error() | toPosixError;
	if(auto e = checkServerIpc(pull_pt.error()); !e)
		co_return e.error() | toPosixError;

	helix::Mapping status_mapping;
	if(resp.caps() & managarm::fs::FileCaps::FC_STATUS_PAGE) {
		auto [pull_page] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::pullDescriptor(kHelRightRead | kHelRightAssign)
		);
		if(auto e = checkServerIpc(pull_page.error()); !e)
			co_return e.error() | toPosixError;
		status_mapping = helix::Mapping{pull_page.descriptor(), 0, kHelPageSize, kHelMapProtRead};
	}

	if(resp.caps() & managarm::fs::FileCaps::FC_POSIX_LANE) {
		auto [local_lane, remote_lane] = helix::createStream();
		auto [push_posix_lane] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::pushDescriptor(remote_lane, kHelRightInvoke | kHelRightManage)
		);
		if(auto e = checkServerIpc(push_posix_lane.error()); !e)
			co_return e.error() | toPosixError;
		helix::DispatcherPool::global().detach(serveServerLane(std::move(local_lane)));
	}

	uint64_t fd_personality = resp.fd_personality();
	if(!fd_personality)
		fd_personality = posix::fdPersonalityDefault;

	auto file = smarter::make_shared<DeviceFile>(helix::UniqueLane{},
			pull_pt.descriptor(), std::move(mount), std::move(link), std::move(status_mapping),
			fd_personality);
	file->setupWeakFile(file);
	co_return File::constructHandle(std::move(file));
}

async::result<void> serveServerLane(helix::UniqueDescriptor lane) {
	while(true) {
		auto [accept, recv_req] = co_await helix_ng::exchangeMsgs(
			lane,
			helix_ng::accept(
				helix_ng::recvInline())
		);

		// TODO: Handle end-of-lane correctly. Why does it even happen here?
		if(accept.error() == kHelErrLaneShutdown
				|| accept.error() == kHelErrEndOfLane)
			co_return;

		if(!checkClientIpc(accept.error()))
			continue;
		if(!checkClientIpc(recv_req.error()))
			continue;
		auto conversation = accept.descriptor();

		auto preamble = bragi::read_preamble(recv_req);
		if (preamble.error()) {
			std::println("posix: error decoding preamble");
			auto [dismiss] = co_await helix_ng::exchangeMsgs(
				conversation, helix_ng::dismiss());
			(void)checkClientIpc(dismiss.error());
			continue;
		}
		auto id = preamble.id();

		if(id == bragi::message_id<managarm::posix::ServeFdRequest>) {
			auto req = *bragi::parse_head_only<managarm::posix::ServeFdRequest>(recv_req);
			recv_req.reset();

			managarm::posix::ServeFdResponse resp;

			auto [recv_handle] = co_await helix_ng::exchangeMsgs(
				conversation,
				helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage)
			);
			if(!checkClientIpc(recv_handle.error()))
				continue;

			auto creds = helix_ng::CredentialsView{req.passthrough_credentials()};
			auto maybeProcess = findProcessWithCredentials(creds);

			auto handle = helix::UniqueLane(recv_handle.descriptor());
			auto dev_file = smarter::make_shared<PassthroughFile>(std::move(handle));
			dev_file->setupWeakFile(dev_file);
			auto file = File::constructHandle(std::move(dev_file));

			if(!maybeProcess) {
				std::cout << "posix: FD_SERVE with unknown process credentials" << std::endl;
				resp.set_error(Error::badProcessCredentials | toPosixProtoError);
			} else if(auto fileContext = (*maybeProcess)->fileContext(); !fileContext) {
				resp.set_error(managarm::posix::Errors::NO_SUCH_RESOURCE);
			} else {
				auto fd = fileContext->attachFile(file, req.close_on_exec());
				if (fd) {
					resp.set_error(managarm::posix::Errors::SUCCESS);
					resp.set_fd(fd.value());
				} else {
					resp.set_error(fd.error() | toPosixProtoError);
				}
			}

			auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
				helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
			);
			(void)checkClientIpc(send_resp.error());
		} else if(id == bragi::message_id<managarm::posix::AccessProcessMemoryRequest>) {
			auto req = *bragi::parse_head_only<managarm::posix::AccessProcessMemoryRequest>(recv_req);
			recv_req.reset();

			managarm::posix::AccessProcessMemoryResponse resp;

			auto creds = helix_ng::CredentialsView{req.passthrough_credentials()};
			auto process = findProcessWithCredentials(creds);
			if(!process) {
				std::cout << "posix: ACCESS_PROCESS_MEMORY with unknown process credentials" << std::endl;
				resp.set_error(managarm::posix::Errors::NO_SUCH_RESOURCE);
				auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
					helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
				);
				(void)checkClientIpc(send_resp.error());
				continue;
			}

			auto area = co_await (*process)->vmContext()->findAreaMemory(req.address());
			if(!area) {
				resp.set_error(managarm::posix::Errors::ILLEGAL_ARGUMENTS);
				auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
					helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
				);
				(void)checkClientIpc(send_resp.error());
				continue;
			}

			resp.set_error(managarm::posix::Errors::SUCCESS);
			resp.set_base(area->baseAddress);
			resp.set_size(area->size);
			resp.set_offset(area->memoryOffset);
			resp.set_native_flags(area->nativeFlags);

			HelRights rights = kHelRightAssign;
			if(area->nativeFlags & kHelMapProtRead)
				rights |= kHelRightRead | kHelRightExecute;
			if(area->nativeFlags & kHelMapProtWrite)
				rights |= kHelRightWrite;

			auto [send_resp, push_memory] = co_await helix_ng::exchangeMsgs(conversation,
				helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{}),
				helix_ng::pushDescriptor(area->memory, rights)
			);
			(void)checkClientIpc(send_resp.error());
			(void)checkClientIpc(push_memory.error());
		} else {
			auto [dismiss] = co_await helix_ng::exchangeMsgs(
				conversation, helix_ng::dismiss());
			(void)checkClientIpc(dismiss.error());
		}
	}
}

async::result<std::expected<smarter::shared_ptr<FsLink, LinkRc>, Error>> mountExternalDevice(helix::BorrowedLane lane, std::shared_ptr<UnixDevice> device, std::string fs_type) {
	managarm::fs::MountRequest req;
	req.set_fs_type(fs_type);

	auto [offer, send_head, send_tail, recv_resp, pull_node] = co_await helix_ng::exchangeMsgs(lane,
		helix_ng::offer(
			helix_ng::sendBragiHeadTail(req, frg::stl_allocator{}),
			helix_ng::recvInline(),
			helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage))
	);
	if(auto e = checkServerIpc({offer.error(), send_head.error(), send_tail.error(),
			recv_resp.error()}); !e)
		co_return std::unexpected{e.error() | toPosixError};

	managarm::fs::MountResponse resp;
	auto parsed = resp.ParseFromArray(recv_resp.data(), recv_resp.length());
	recv_resp.reset();
	if(!parsed)
		co_return std::unexpected{Error::ioError};
	// The server does not push a node on failure.
	if(resp.error() != managarm::fs::Errors::SUCCESS)
		co_return std::unexpected{resp.error() | toPosixError};
	if(auto e = checkServerIpc(pull_node.error()); !e)
		co_return std::unexpected{e.error() | toPosixError};
	co_return extern_fs::createRoot(lane.dup(), pull_node.descriptor(), device, resp.caps(),
			std::move(fs_type), resp.root_inode());
}

async::result<std::expected<void, Error>> swaponExternal(helix::BorrowedLane lane) {
	managarm::fs::SwaponRequest req;

	auto [offer, send_req, recv_resp] = co_await helix_ng::exchangeMsgs(lane,
		helix_ng::offer(
			helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
			helix_ng::recvInline())
	);
	if(auto e = checkServerIpc({offer.error(), send_req.error()}); !e)
		co_return std::unexpected{e.error() | toPosixError};
	// Servers that do not implement swapon drop the request.
	if(recv_resp.error() == kHelErrEndOfLane || recv_resp.error() == kHelErrDismissed)
		co_return std::unexpected{Error::illegalOperationTarget};
	if(auto e = checkServerIpc(recv_resp.error()); !e)
		co_return std::unexpected{e.error() | toPosixError};

	auto resp = bragi::parse_head_only<managarm::fs::SwaponResponse>(recv_resp);
	recv_resp.reset();
	if(!resp)
		co_return std::unexpected{Error::ioError};
	if(resp->error() != managarm::fs::Errors::SUCCESS)
		co_return std::unexpected{resp->error() | toPosixError};
	co_return {};
}
