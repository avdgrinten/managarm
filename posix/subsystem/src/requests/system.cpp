#include "common.hpp"
#include "../requests.hpp"
#include "../procfs.hpp"
#include "../devserver.hpp"
#include "../device.hpp"
#include "../pts.hpp"
#include "../tmp_fs.hpp"
#include "../cgroupfs.hpp"
#include <unistd.h>
#include <kerncfg.bragi.hpp>
#include <hw.bragi.hpp>
#include <sys/mount.h>

namespace requests {

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::RebootRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	logRequest(logRequests, self, "REBOOT", "command={}", req.cmd());

	if(!self->threadGroup()->isRoot()) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RebootResponse>(conversation, managarm::posix::Errors::INSUFFICIENT_PERMISSION));
		co_return {};
	}

	managarm::hw::RebootRequest hwRequest;
	hwRequest.set_cmd(req.cmd());
	auto pmLane = co_await getPmLane();
	auto [offer, hwSendResp, hwResp] = co_await helix_ng::exchangeMsgs(
		pmLane,
		helix_ng::offer(
			helix_ng::sendBragiHeadOnly(hwRequest, frg::stl_allocator{}),
			helix_ng::recvInline()
		)
	);
	if(!checkServerIpc({offer.error(), hwSendResp.error(), hwResp.error()})) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RebootResponse>(conversation, managarm::posix::Errors::INTERNAL_ERROR));
		co_return {};
	}
	auto hwResult = bragi::parse_head_only<managarm::hw::SvrResponse>(hwResp);
	hwResp.reset();

	// The pm-interface only responds if it could not power off or restart the system.
	if(!hwResult || hwResult->error() != managarm::hw::Errors::SUCCESS) {
		auto error = managarm::posix::Errors::INTERNAL_ERROR;
		if(hwResult && hwResult->error() == managarm::hw::Errors::ILLEGAL_ARGUMENTS)
			error = managarm::posix::Errors::ILLEGAL_ARGUMENTS;
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::RebootResponse>(conversation, error));
		co_return {};
	}

	managarm::posix::RebootResponse resp;

	resp.set_error(managarm::posix::Errors::SUCCESS);

	auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
		helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
	);
	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::MountRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	auto flags = req.flags();
	logRequest(logRequests, self, "MOUNT", "fstype={} on={} to={} flags={:#x}", req.fs_type(), req.path(), req.target_path(), flags);

	constexpr uint64_t attrFlags = MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_NOATIME | MS_NODIRATIME | MS_RELATIME |
			MS_STRICTATIME;
	constexpr uint64_t acceptedFlags = attrFlags | MS_SILENT | MS_REMOUNT;
	if(flags & ~acceptedFlags) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MountResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}
	auto resolveResult = co_await resolve(self->fsContext()->getRoot(),
			self->fsContext()->getWorkingDirectory(), req.target_path(), self.get());
	if(!resolveResult) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MountResponse>(conversation, resolveResult.error() | toPosixError | toPosixProtoError));
		co_return {};
	}
	auto target = resolveResult.value();

	if (flags & MS_REMOUNT) {
		if (target.second.get() != target.first->getOrigin().get()) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MountResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
			co_return {};
		}

		auto wasReadOnly = target.first->isReadOnly();
		auto setFlagsResult = target.first->setFlags(flags & attrFlags);
		if (!setFlagsResult) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MountResponse>(conversation, setFlagsResult.error() | toPosixProtoError));
			co_return {};
		}

		if (!wasReadOnly && (flags & MS_RDONLY)) {
			auto e = co_await target.second->getTarget()->superblock()->synchronize(protocols::fs::SynchronizeFlags::none);
			if (e != Error::success) {
				FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MountResponse>(conversation, e | toPosixProtoError));
				co_return {};
			}
		}
	} else {
		flags &= attrFlags;

		std::expected<void, Error> mountResult;
		if(req.fs_type() == "procfs" || req.fs_type() == "proc") {
			mountResult = co_await target.first->mount(target.second, getProcfs(), flags);
		}else if(req.fs_type() == "sysfs") {
			mountResult = co_await target.first->mount(target.second, co_await devserver::getSysfsRoot(), flags);
		}else if(req.fs_type() == "devtmpfs") {
			mountResult = co_await target.first->mount(target.second, getDevtmpfs(), flags);
		}else if(req.fs_type() == "tmpfs") {
			auto res = tmp_fs::createRoot(self.get(), req.mount_data());
			if (!res) {
				FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MountResponse>(conversation, res.error() | toPosixProtoError));
				co_return {};
			}
			mountResult = co_await target.first->mount(target.second, *res, flags);
		}else if(req.fs_type() == "devpts") {
			mountResult = co_await target.first->mount(target.second, pts::getFsRoot(), flags);
		}else if(req.fs_type() == "cgroup2") {
			mountResult = co_await target.first->mount(target.second, getCgroupfs(), flags);
		}else{
			if(req.fs_type() != "ext2" && req.fs_type() != "btrfs") {
				std::cout << "posix: Trying to mount unsupported FS of type: " << req.fs_type() << std::endl;
				FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MountResponse>(conversation, managarm::posix::Errors::NO_BACKING_DEVICE));
				co_return {};
			}

			auto sourceResult = co_await resolve(self->fsContext()->getRoot(),
					self->fsContext()->getWorkingDirectory(), req.path(), self.get());
			if(!sourceResult) {
				FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MountResponse>(conversation, sourceResult.error() | toPosixError | toPosixProtoError));
				co_return {};
			}
			auto source = sourceResult.value();
			assert(source.second);
			assert(source.second->getTarget()->getType() == VfsType::blockDevice);
			auto device = blockRegistry.get(source.second->getTarget()->readDevice());
			if(!device) {
				FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MountResponse>(conversation, managarm::posix::Errors::NO_BACKING_DEVICE));
				co_return {};
			}
			auto link = co_await device->mount(req.fs_type());
			if(!link) {
				FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MountResponse>(conversation, link.error() | toPosixProtoError));
				co_return {};
			}
			mountResult = co_await target.first->mount(target.second, std::move(link.value()), flags, source);
		}

		if(!mountResult) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::MountResponse>(conversation, mountResult.error() | toPosixProtoError));
			co_return {};
		}
	}

	logRequest(logRequests, self, "MOUNT", "succeeded");

	managarm::posix::MountResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);

	auto [send_resp] = co_await helix_ng::exchangeMsgs(
				conversation,
				helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
			);

	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::UnmountRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	auto flags = req.flags();
	logRequest(logRequests, self, "UNMOUNT", "path={} flags={:#x}", req.path(), flags);

	constexpr int acceptedFlags = MNT_DETACH | UMOUNT_NOFOLLOW | MNT_FORCE;
	if(flags & ~acceptedFlags) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UnmountResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	ResolveFlags resolveFlags = 0;
	if(flags & UMOUNT_NOFOLLOW)
		resolveFlags |= resolveDontFollow;

	std::shared_ptr<MountView> view;
	{
		auto resolveResult = co_await resolve(self->fsContext()->getRoot(),
				self->fsContext()->getWorkingDirectory(), req.path(), self.get(), resolveFlags);
		if(!resolveResult) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UnmountResponse>(conversation, resolveResult.error() | toPosixError | toPosixProtoError));
			co_return {};
		}

		auto target = std::move(resolveResult.value());
		if(target.second.get() != target.first->getOrigin().get()) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UnmountResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
			co_return {};
		}

		view = std::move(target.first);
	}

	auto unmountResult = co_await view->unmount(flags);
	if(!unmountResult) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::UnmountResponse>(conversation, unmountResult.error() | toPosixProtoError));
		co_return {};
	}

	if(!(flags & MNT_DETACH)) {
		auto e = co_await view->getOrigin()->getTarget()->superblock()->synchronize(protocols::fs::SynchronizeFlags::none);
		if(e != Error::success)
			std::cout << "posix: Failed to synchronize superblock on unmount" << std::endl;

		auto released = view->superblockReleased();
		view = nullptr;
		co_await released->wait();
	}

	logRequest(logRequests, self, "UNMOUNT", "succeeded");

	managarm::posix::UnmountResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);

	auto [send_resp] = co_await helix_ng::exchangeMsgs(
				conversation,
				helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
			);

	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::SwaponRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	// Swap priorities and discard flags have no effect yet.
	logRequest(logRequests, self, "SWAPON", "path={} flags={:#x}", req.path(), req.flags());

	if(!self->threadGroup()->isRoot()) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SwaponResponse>(conversation, managarm::posix::Errors::INSUFFICIENT_PERMISSION));
		co_return {};
	}

	auto pathResult = co_await resolve(self->fsContext()->getRoot(),
			self->fsContext()->getWorkingDirectory(), req.path(), self.get());
	if(!pathResult) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SwaponResponse>(conversation, pathResult.error() | toPosixError | toPosixProtoError));
		co_return {};
	}
	auto node = pathResult.value().second->getTarget();

	// The block device's driver or the file's file system sets up the swap area.
	std::expected<void, Error> result;
	if(node->getType() == VfsType::blockDevice) {
		auto device = blockRegistry.get(node->readDevice());
		if(device)
			result = co_await device->swapon();
		else
			result = std::unexpected{Error::noBackingDevice};
	} else if(node->getType() == VfsType::regular) {
		result = co_await node->swapon();
	} else {
		result = std::unexpected{Error::illegalArguments};
	}
	if(!result) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SwaponResponse>(conversation, result.error() | toPosixProtoError));
		co_return {};
	}

	logRequest(logRequests, self, "SWAPON", "succeeded");

	managarm::posix::SwaponResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);

	auto [send_resp] = co_await helix_ng::exchangeMsgs(
				conversation,
				helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
			);

	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::SysconfRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	logRequest(logRequests, self, "SYSCONF");

	managarm::posix::SysconfResponse resp;

	// Configured == available == online
	if(req.num() == _SC_NPROCESSORS_CONF || req.num() == _SC_NPROCESSORS_ONLN) {
		managarm::kerncfg::GetNumCpuRequest kerncfgRequest;
		auto [offer, kerncfgSendResp, kerncfgResp] = co_await helix_ng::exchangeMsgs(
		getKerncfgLane(),
		helix_ng::offer(
				helix_ng::sendBragiHeadOnly(kerncfgRequest, frg::stl_allocator{}),
				helix_ng::recvInline()
			)
		);
		if(!checkServerIpc({offer.error(), kerncfgSendResp.error(), kerncfgResp.error()})) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SysconfResponse>(conversation, managarm::posix::Errors::INTERNAL_ERROR));
			co_return {};
		}

		auto kernResp = bragi::parse_head_only<managarm::kerncfg::GetNumCpuResponse>(kerncfgResp);
		kerncfgResp.reset();
		if(!kernResp) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SysconfResponse>(conversation, managarm::posix::Errors::INTERNAL_ERROR));
			co_return {};
		}

		resp.set_error(managarm::posix::Errors::SUCCESS);
		resp.set_value(kernResp->num_cpu());
	} else {
		// Not handled, bubble up EINVAL.
		resp.set_error(managarm::posix::Errors::ILLEGAL_ARGUMENTS);
	}
	auto [send_resp] = co_await helix_ng::exchangeMsgs(
		conversation,
		helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
	);

	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::GetMemoryInformationRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	logRequest(logRequests, self, "GET_MEMORY_INFORMATION");

	managarm::kerncfg::GetMemoryInformationRequest kerncfgRequest;
	auto [offer, kerncfgSendResp, kerncfgResp] = co_await helix_ng::exchangeMsgs(
		getKerncfgLane(),
		helix_ng::offer(
			helix_ng::sendBragiHeadOnly(kerncfgRequest, frg::stl_allocator{}),
			helix_ng::recvInline()
		)
	);

	std::optional<managarm::kerncfg::GetMemoryInformationResponse> kernResp;
	if(checkServerIpc({offer.error(), kerncfgSendResp.error(), kerncfgResp.error()}))
		kernResp = bragi::parse_head_only<managarm::kerncfg::GetMemoryInformationResponse>(kerncfgResp);
	kerncfgResp.reset();

	// The response cannot carry an error, hence report zeros if kerncfg fails.
	managarm::posix::GetMemoryInformationResponse resp;
	if(kernResp) {
		resp.set_total_usable_memory(kernResp->total_usable_memory());
		resp.set_available_memory(kernResp->available_memory());
		resp.set_memory_unit(kernResp->memory_unit());
	}

	auto [sendResp] = co_await helix_ng::exchangeMsgs(
		conversation,
		helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
	);
	FRG_CO_TRY(checkClientIpc(sendResp.error()));
	logBragiReply(resp);
	co_return {};
}


async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::UnameRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	logRequest(logRequests, self, "UNAME");

	auto utsContext = self->utsContext();

	managarm::posix::UnameResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);
	resp.set_sysname("Managarm");
	resp.set_nodename(utsContext->getHostname());
	resp.set_release("0.0.1-rolling");
	resp.set_version("Managarm is not Managram");
#if defined(__x86_64__)
	resp.set_machine("x86_64");
#elif defined(__aarch64__)
	resp.set_machine("aarch64");
#elif defined(__riscv) && __riscv_xlen == 64
	resp.set_machine("riscv64");
#else
#	error "Unknown architecture"
#endif
	resp.set_domainname(utsContext->getDomainname());

	auto [sendResp, sendTail] = co_await helix_ng::exchangeMsgs(
		conversation,
		helix_ng::sendBragiHeadTail(resp, frg::stl_allocator{})
	);
	FRG_CO_TRY(checkClientIpc(sendResp.error()));
	FRG_CO_TRY(checkClientIpc(sendTail.error()));
	logBragiReply(resp);
	co_return {};
}

namespace {

// Checks the name passed to sethostname() or setdomainname() and returns the name to store.
std::expected<std::string, managarm::posix::Errors>
checkUtsName(const std::shared_ptr<Process> &self, std::string name) {
	if(!self->threadGroup()->isRoot())
		return std::unexpected{managarm::posix::Errors::INSUFFICIENT_PERMISSION};

	if(name.size() > UtsContext::maxNameLength)
		return std::unexpected{managarm::posix::Errors::ILLEGAL_ARGUMENTS};
	if(auto nul = name.find('\0'); nul != std::string::npos)
		name.resize(nul);
	return name;
}

} // namespace

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::SetHostnameRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	logRequest(logRequests, self, "SETHOSTNAME", "name={}", req.name());

	auto name = checkUtsName(self, std::move(req.name()));
	if(!name) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SetHostnameResponse>(conversation, name.error()));
		co_return {};
	}

	self->utsContext()->setHostname(std::move(name.value()));

	managarm::posix::SetHostnameResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);

	auto [sendResp] = co_await helix_ng::exchangeMsgs(
		conversation,
		helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
	);
	FRG_CO_TRY(checkClientIpc(sendResp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::SetDomainnameRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	logRequest(logRequests, self, "SETDOMAINNAME", "name={}", req.name());

	auto name = checkUtsName(self, std::move(req.name()));
	if(!name) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SetDomainnameResponse>(conversation, name.error()));
		co_return {};
	}

	self->utsContext()->setDomainname(std::move(name.value()));

	managarm::posix::SetDomainnameResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);

	auto [sendResp] = co_await helix_ng::exchangeMsgs(
		conversation,
		helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
	);
	FRG_CO_TRY(checkClientIpc(sendResp.error()));
	logBragiReply(resp);
	co_return {};
}

} // namespace requests
