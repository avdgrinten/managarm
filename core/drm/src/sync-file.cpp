#include <algorithm>
#include <linux/sync_file.h>
#include <print>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>

#include <async/cancellation.hpp>
#include <core/dispatch.hpp>
#include <helix/ipc.hpp>

#include "fs.bragi.hpp"

#include "core/drm/core.hpp"
#include "core/drm/debug.hpp"

namespace {

// pollStatus() sequence numbers: the only edge is the transition to signaled.
constexpr uint64_t seqUnsignaled = 1;
constexpr uint64_t seqSignaled = 2;

bool allSignaled(const std::vector<std::shared_ptr<drm_core::Fence>> &fences) {
	return std::ranges::all_of(fences, [] (const auto &fence) {
		return fence->isSignaled();
	});
}

constexpr auto syncFileOperations = protocols::fs::FileOperations{
	.ioctl = &drm_core::SyncFile::ioctl,
	.pollWait = &drm_core::SyncFile::pollWait,
	.pollStatus = &drm_core::SyncFile::pollStatus,
};

} // namespace

drm_core::SyncFile::SyncFile(std::shared_ptr<Device> device,
		std::vector<std::shared_ptr<Fence>> fences, helix_ng::Credentials creds)
: _device{std::move(device)}, _fences{std::move(fences)}, _creds{creds} {
	_device->registerSyncFile(this, _creds);
}

drm_core::SyncFile::~SyncFile() {
	_device->unregisterSyncFile(_creds);
}

struct drm_core::SyncFile::HandleIoctl {
	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::SyncFileMergeRequest &&,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		SyncFile *self
	) {
		auto [extractProcess, extractOther] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::extractCredentials(),
			helix_ng::extractCredentials()
		);
		HEL_CHECK(extractProcess.error());
		HEL_CHECK(extractOther.error());

		managarm::fs::SyncFileMergeReply resp;

		// Fails for sync_files of other devices (Linux can merge any two sync_files).
		auto other = self->_device->findSyncFile(extractOther.credentials());
		if(!other) {
			resp.set_error(managarm::fs::Errors::FILE_NOT_FOUND);
		}else{
			std::vector<std::shared_ptr<Fence>> fences;
			for(auto file : {self, other}) {
				for(auto &fence : file->_fences) {
					if(!fence->isSignaled() && std::ranges::find(fences, fence) == fences.end())
						fences.push_back(fence);
				}
			}

			auto fd = co_await createSyncFile(self->_device, std::move(fences),
					extractProcess.credentials());
			if(!fd) {
				resp.set_error(fd.error());
			}else{
				if(logSyncFiles)
					std::println("core/drm: SYNC_IOC_MERGE -> fd {}", *fd);
				resp.set_error(managarm::fs::Errors::SUCCESS);
				resp.set_fd(*fd);
			}
		}

		auto [sendResp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		HEL_CHECK(sendResp.error());
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::SyncFileInfoRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		SyncFile *self
	) {
		managarm::fs::SyncFileInfoReply resp;
		std::vector<sync_fence_info> infos;

		if(req.num_fences() && req.num_fences() < self->_fences.size()) {
			resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
		}else{
			resp.set_error(managarm::fs::Errors::SUCCESS);
			resp.set_status(allSignaled(self->_fences) ? 1 : 0);
			resp.set_num_fences(self->_fences.size());

			if(req.num_fences()) {
				auto driverName = std::get<0>(self->_device->driverInfo());
				for(auto &fence : self->_fences) {
					sync_fence_info info{};
					snprintf(info.obj_name, sizeof(info.obj_name), "context %lu", fence->context());
					strncpy(info.driver_name, driverName.c_str(), sizeof(info.driver_name) - 1);
					info.status = fence->isSignaled() ? 1 : 0;
					if(fence->isSignaled())
						info.timestamp_ns = fence->signalTimestamp();
					infos.push_back(info);
				}
			}
		}

		auto [sendResp, sendInfos] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{}),
			helix_ng::sendBuffer(infos.data(), infos.size() * sizeof(sync_fence_info))
		);
		HEL_CHECK(sendResp.error());
		// The client controls the buffer (and it may be too small or not mapped).
		(void)sendInfos;
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::SyncFileSetDeadlineRequest &&,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		SyncFile *
	) {
		// Deadlines are only a hint for frequency scaling; ignore them.
		managarm::fs::SyncFileSetDeadlineReply resp;
		resp.set_error(managarm::fs::Errors::SUCCESS);

		auto [sendResp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		HEL_CHECK(sendResp.error());
		co_return {};
	}
};

async::result<void> drm_core::SyncFile::ioctl(void *object, uint32_t, helix_ng::RecvInlineResult msg,
		helix::UniqueLane conversation) {
	auto self = static_cast<SyncFile *>(object);
	HandleIoctl visitor;

	auto res = co_await dispatchRequest<
		managarm::fs::SyncFileMergeRequest,
		managarm::fs::SyncFileInfoRequest,
		managarm::fs::SyncFileSetDeadlineRequest
	>(conversation, std::move(msg), visitor, self);

	if(!res) {
		auto [dismiss] = co_await helix_ng::exchangeMsgs(conversation, helix_ng::dismiss());
		HEL_CHECK(dismiss.error());
	}
}

async::result<frg::expected<protocols::fs::Error, protocols::fs::PollStatusResult>>
drm_core::SyncFile::pollStatus(void *object) {
	auto self = static_cast<SyncFile *>(object);

	if(allSignaled(self->_fences))
		co_return protocols::fs::PollStatusResult{seqSignaled, EPOLLIN};
	co_return protocols::fs::PollStatusResult{seqUnsignaled, 0};
}

async::result<frg::expected<protocols::fs::Error, protocols::fs::PollWaitResult>>
drm_core::SyncFile::pollWait(void *object, uint64_t sequence, int mask,
		async::cancellation_token cancellation) {
	auto self = static_cast<SyncFile *>(object);

	if(sequence > seqSignaled)
		co_return protocols::fs::Error::illegalArguments;

	if(sequence < seqSignaled && (mask & EPOLLIN)) {
		for(auto &fence : self->_fences) {
			if(!co_await fence->wait(cancellation))
				co_return protocols::fs::PollWaitResult{seqUnsignaled, 0};
		}
		co_return protocols::fs::PollWaitResult{seqSignaled, EPOLLIN};
	}

	// There are no further edges.
	co_await async::suspend_indefinitely(cancellation);
	co_return protocols::fs::PollWaitResult{
		allSignaled(self->_fences) ? seqSignaled : seqUnsignaled, 0};
}

async::result<std::expected<int, managarm::fs::Errors>> drm_core::createSyncFile(
		std::shared_ptr<Device> device, std::vector<std::shared_ptr<Fence>> fences,
		helix_ng::Credentials processCredentials) {
	auto [localLane, remoteLane] = helix::createStream(true);

	// Like PrimeFiles, SyncFiles are identified by the credentials of their lane.
	char credsData[16];
	HEL_CHECK(helGetCredentials(remoteLane.getHandle(), 0, credsData));
	auto file = smarter::make_shared<SyncFile>(device, std::move(fences),
			helix_ng::Credentials{{credsData}});

	async::detach(protocols::fs::servePassthrough(
			std::move(localLane), file, &syncFileOperations));

	// Like on Linux, sync_file fds are close-on-exec.
	co_return co_await device->serveFd(remoteLane, processCredentials, true);
}
