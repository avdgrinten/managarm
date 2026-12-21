// Implementation of the virtio_gpu DRM uAPI (virtgpu_drm.h) for 3D acceleration via virgl.
//
// Only the subset that is used by Mesa's virgl and Venus drivers is supported:
// only HOST3D blob resources.

#include <algorithm>
#include <optional>
#include <print>
#include <string.h>

// virtio.hpp includes libdrm's drm.h, which must come before Linux' virtgpu_drm.h
// (the latter includes Linux' drm.h which shares the include guard but does not know about managarm).
#include "src/virtio.hpp"
#include "src/commands.hpp"
#include "src/spec.hpp"

#include <core/dispatch.hpp>
#include <drm/virtgpu_drm.h>
#include <linux/virtio_gpu.h>
#include <protocols/posix/data.hpp>

namespace {

constexpr bool logVirgl = false;

// Upper bounds that protect the driver from absurd requests.
constexpr size_t maxCommandSize = size_t{1} << 20;
constexpr size_t maxBoHandles = size_t{1} << 16;
constexpr size_t maxSyncobjs = size_t{1} << 16;
constexpr size_t maxResourceSize = size_t{1} << 30;

std::shared_ptr<GfxDevice::BufferObject> resolveBo(drm_core::File &file, uint32_t handle) {
	auto bo = file.resolveHandle(handle);
	if(!bo)
		return nullptr;
	return std::static_pointer_cast<GfxDevice::BufferObject>(bo->sharedBufferObject());
}

// Signals the fence once the fenced command completes and keeps the BOs alive until then.
async::detached retireFenced(std::shared_ptr<ControlCommand> cmd, std::shared_ptr<drm_core::Fence> fence,
		[[maybe_unused]] std::vector<std::shared_ptr<GfxDevice::BufferObject>> bos, const char *what) {
	co_await cmd->completed.wait();
	if(cmd->responseType() != VIRTIO_GPU_RESP_OK_NODATA)
		std::println("\e[31mgfx/virtio: {} failed with {}\e[39m", what, responseName(cmd->responseType()));
	fence->signal();
}

} // namespace

// ----------------------------------------------------------------
// Capsets and contexts.
// ----------------------------------------------------------------

async::result<void> GfxDevice::_queryCapsets() {
	auto numCapsets = static_cast<uint32_t>(_transport->space().load(spec::cfg::numCapsets));

	for(uint32_t i = 0; i < numCapsets; i++) {
		auto cmd = makeCommand<virtio_gpu_get_capset_info>(this, VIRTIO_GPU_CMD_GET_CAPSET_INFO,
				sizeof(virtio_gpu_resp_capset_info));
		cmd->request<virtio_gpu_get_capset_info>()->capset_index = i;

		auto type = co_await executeCommand(cmd);
		if(type != VIRTIO_GPU_RESP_OK_CAPSET_INFO) {
			std::println("\e[31mgfx/virtio: GET_CAPSET_INFO({}) failed with {}\e[39m",
					i, responseName(type));
			continue;
		}

		auto resp = cmd->response<virtio_gpu_resp_capset_info>();
		std::println("gfx/virtio: Capset {}: ID {}, max version {}, max size {}",
				i, resp->capset_id, resp->capset_max_version, resp->capset_max_size);
		_capsets.push_back({resp->capset_id, resp->capset_max_version, resp->capset_max_size});
	}
}

async::result<const std::vector<char> *> GfxDevice::_getCapset(const CapsetInfo &info, uint32_t version) {
	auto key = std::make_pair(info.id, version);
	if(auto it = _capsetCache.find(key); it != _capsetCache.end())
		co_return &it->second;

	auto cmd = makeCommand<virtio_gpu_get_capset>(this, VIRTIO_GPU_CMD_GET_CAPSET,
			sizeof(virtio_gpu_resp_capset) + info.maxSize);
	auto req = cmd->request<virtio_gpu_get_capset>();
	req->capset_id = info.id;
	req->capset_version = version;

	auto type = co_await executeCommand(cmd);
	if(type != VIRTIO_GPU_RESP_OK_CAPSET) {
		std::println("\e[31mgfx/virtio: GET_CAPSET(ID {}, version {}) failed with {}\e[39m",
				info.id, version, responseName(type));
		co_return nullptr;
	}

	auto data = cmd->response<char>() + sizeof(virtio_gpu_resp_capset);
	// If a concurrent request already filled the cache, try_emplace() keeps the existing entry.
	auto [it, inserted] = _capsetCache.try_emplace(key, data, data + info.maxSize);
	co_return &it->second;
}

// Must be called with file.mutex held.
async::result<bool> GfxDevice::_createContext(File &file, uint32_t contextInit) {
	assert(!file.contextId);

	auto id = _contextIdAllocator.allocate();

	auto cmd = makeCommand<virtio_gpu_ctx_create>(this, VIRTIO_GPU_CMD_CTX_CREATE);
	auto req = cmd->request<virtio_gpu_ctx_create>();
	req->hdr.ctx_id = id;
	req->context_init = contextInit;
	constexpr const char *name = "managarm";
	req->nlen = strlen(name);
	memcpy(req->debug_name, name, req->nlen);

	auto type = co_await executeCommand(cmd);
	if(type != VIRTIO_GPU_RESP_OK_NODATA) {
		std::println("\e[31mgfx/virtio: CTX_CREATE failed with {}\e[39m", responseName(type));
		_contextIdAllocator.free(id);
		co_return false;
	}

	if(logVirgl)
		std::println("gfx/virtio: Created context {} (context_init {})", id, contextInit);
	file.contextId = id;
	co_return true;
}

// Must be called with file.mutex held.
async::result<bool> GfxDevice::_ensureContext(File &file) {
	if(file.contextId)
		co_return true;
	// context_init = 0 selects the default context type (virgl).
	co_return co_await _createContext(file, 0);
}

async::result<bool> GfxDevice::_attachResources(File &file,
		const std::vector<std::shared_ptr<BufferObject>> &bos) {
	// Dumb BOs create their host resource and attach its backing in the background
	// (initHw2d()); commands that reference them must only be posted afterwards.
	for(auto &bo : bos)
		co_await bo->wait();

	co_await file.mutex.async_lock();

	if(!co_await _ensureContext(file)) {
		file.mutex.unlock();
		co_return false;
	}

	for(auto &bo : bos) {
		if(file.attachedResources.contains(bo->resourceId()))
			continue;

		auto cmd = makeCommand<virtio_gpu_ctx_resource>(this, VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE);
		auto req = cmd->request<virtio_gpu_ctx_resource>();
		req->hdr.ctx_id = file.contextId;
		req->resource_id = bo->resourceId();

		// No need to wait: the device processes commands in order.
		if(!co_await postCommand(cmd)) {
			file.mutex.unlock();
			co_return false;
		}
		file.attachedResources.insert(bo->resourceId());
	}

	file.mutex.unlock();
	co_return true;
}

GfxDevice::File::~File() {
	if(!contextId)
		return;

	[] (GfxDevice *device, uint32_t contextId) -> async::detached {
		auto cmd = makeCommand<virtio_gpu_ctx_destroy>(device, VIRTIO_GPU_CMD_CTX_DESTROY);
		cmd->header()->ctx_id = contextId;

		auto type = co_await device->executeCommand(cmd);
		if(type != VIRTIO_GPU_RESP_OK_NODATA)
			std::println("\e[31mgfx/virtio: CTX_DESTROY failed with {}\e[39m", responseName(type));
		device->_contextIdAllocator.free(contextId);
	}(device, contextId);
}

smarter::shared_ptr<drm_core::File> GfxDevice::createFile(std::shared_ptr<drm_core::Device>) {
	return smarter::make_shared<File>(shared_from_this());
}

async::result<std::shared_ptr<drm_core::Fence>> GfxDevice::_postFenced(
		std::shared_ptr<ControlCommand> cmd, std::vector<std::shared_ptr<BufferObject>> bos,
		const char *what, uint64_t fenceContext) {
	if(!co_await postCommand(cmd, true))
		co_return nullptr;

	// The fence is only added after posting such that fences of each context are posted in order.
	auto fence = std::make_shared<drm_core::Fence>(fenceContext);
	for(auto &bo : bos)
		bo->addFence(fence, true);
	retireFenced(std::move(cmd), fence, std::move(bos), what);
	co_return fence;
}

// ----------------------------------------------------------------
// ioctls.
// ----------------------------------------------------------------

struct GfxDevice::HandleVirtgpuIoctl {
	template<typename Reply>
	static async::result<std::expected<void, DispatchError>>
	sendReply(helix::BorrowedDescriptor conversation, Reply &resp) {
		auto [sendResp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(sendResp.error()));
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmVirtgpuGetParamRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		File *,
		GfxDevice *self
	) {
		managarm::fs::DrmVirtgpuGetParamReply resp;

		int64_t value;
		switch(req.param()) {
			case VIRTGPU_PARAM_3D_FEATURES:
				value = self->_virgl3D;
				break;
			case VIRTGPU_PARAM_CAPSET_QUERY_FIX:
				value = 1;
				break;
			case VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs:
				value = 0;
				for(auto &info : self->_capsets)
					if(info.id < 32)
						value |= int64_t{1} << info.id;
				break;
			case VIRTGPU_PARAM_CONTEXT_INIT:
				value = self->_hasContextInit;
				break;
			case VIRTGPU_PARAM_RESOURCE_BLOB:
				value = self->_hasResourceBlob;
				break;
			case VIRTGPU_PARAM_HOST_VISIBLE:
				value = self->_hostVisibleRegion != nullptr;
				break;
			case VIRTGPU_PARAM_CROSS_DEVICE:
			case VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME:
				value = 0;
				break;
			default:
				resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
				FRG_CO_TRY(co_await sendReply(conversation, resp));
				co_return {};
		}

		if(logVirgl)
			std::println("gfx/virtio: GETPARAM({}) -> {}", req.param(), value);

		resp.set_error(managarm::fs::Errors::SUCCESS);
		resp.set_value(value);
		FRG_CO_TRY(co_await sendReply(conversation, resp));
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmVirtgpuGetCapsRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		File *,
		GfxDevice *self
	) {
		managarm::fs::DrmVirtgpuGetCapsReply resp;
		const std::vector<char> *data = nullptr;

		const CapsetInfo *info = nullptr;
		for(auto &candidate : self->_capsets) {
			if(candidate.id == req.cap_set_id()) {
				info = &candidate;
				break;
			}
		}

		if(self->_capsets.empty()) {
			resp.set_error(managarm::fs::Errors::NOT_SUPPORTED);
		}else if(!info || req.cap_set_ver() > info->maxVersion) {
			resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
		}else{
			data = co_await self->_getCapset(*info, req.cap_set_ver());
			if(data) {
				resp.set_error(managarm::fs::Errors::SUCCESS);
				resp.set_size(std::min<size_t>(req.size(), data->size()));
			}else{
				resp.set_error(managarm::fs::Errors::IO_ERROR);
			}
		}

		if(logVirgl)
			std::println("gfx/virtio: GET_CAPS(ID {}, version {}) -> {} bytes",
					req.cap_set_id(), req.cap_set_ver(), resp.size());

		auto [sendResp, sendData] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{}),
			helix_ng::sendBuffer(data ? data->data() : nullptr, resp.size())
		);
		FRG_CO_TRY(checkClientIpc(sendResp.error()));
		FRG_CO_TRY(checkClientIpc(sendData.error()));
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmVirtgpuResourceCreateRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		File *file,
		GfxDevice *self
	) {
		managarm::fs::DrmVirtgpuResourceCreateReply resp;
		resp.set_error(co_await self->_ioctlResourceCreate(*file, req, resp));
		FRG_CO_TRY(co_await sendReply(conversation, resp));
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmVirtgpuResourceInfoRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		File *file,
		GfxDevice *
	) {
		managarm::fs::DrmVirtgpuResourceInfoReply resp;

		if(auto bo = resolveBo(*file, req.bo_handle())) {
			resp.set_error(managarm::fs::Errors::SUCCESS);
			resp.set_res_handle(bo->resourceId());
			resp.set_size(bo->getSize());
			resp.set_blob_mem(bo->blobMem());
		}else{
			resp.set_error(managarm::fs::Errors::FILE_NOT_FOUND);
		}

		FRG_CO_TRY(co_await sendReply(conversation, resp));
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmVirtgpuMapRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		File *file,
		GfxDevice *self
	) {
		managarm::fs::DrmVirtgpuMapReply resp;

		auto bo = resolveBo(*file, req.handle());
		if(!bo) {
			resp.set_error(managarm::fs::Errors::FILE_NOT_FOUND);
		}else if(bo->getMemory().first.getHandle() == kHelNullHandle) {
			// Blobs that are not mappable.
			resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
		}else if(auto offset = co_await self->mapBufferObject(bo, file->mappingSpace())) {
			resp.set_error(managarm::fs::Errors::SUCCESS);
			resp.set_offset(*offset);
		}else{
			resp.set_error(managarm::fs::Errors::NO_MEMORY);
		}

		FRG_CO_TRY(co_await sendReply(conversation, resp));
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmVirtgpuExecbufferRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		File *file,
		GfxDevice *self
	) {
		managarm::fs::DrmVirtgpuExecbufferReply resp;
		resp.set_error(FRG_CO_TRY(co_await self->_ioctlExecbuffer(*file, req, resp, conversation)));
		FRG_CO_TRY(co_await sendReply(conversation, resp));
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmVirtgpuTransferRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		File *file,
		GfxDevice *self
	) {
		managarm::fs::DrmVirtgpuTransferReply resp;
		resp.set_error(co_await self->_ioctlTransfer(*file, req));
		FRG_CO_TRY(co_await sendReply(conversation, resp));
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmVirtgpuContextInitRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		File *file,
		GfxDevice *self
	) {
		managarm::fs::DrmVirtgpuContextInitReply resp;
		resp.set_error(co_await self->_ioctlContextInit(*file, req, conversation));
		FRG_CO_TRY(co_await sendReply(conversation, resp));
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmVirtgpuResourceCreateBlobRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		File *file,
		GfxDevice *self
	) {
		managarm::fs::DrmVirtgpuResourceCreateBlobReply resp;
		resp.set_error(co_await self->_ioctlResourceCreateBlob(*file, req, resp, conversation));
		FRG_CO_TRY(co_await sendReply(conversation, resp));
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmVirtgpuWaitRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		File *file,
		GfxDevice *
	) {
		managarm::fs::DrmVirtgpuWaitReply resp;

		auto bo = resolveBo(*file, req.handle());
		if(!bo) {
			resp.set_error(managarm::fs::Errors::FILE_NOT_FOUND);
		}else if(req.flags() & VIRTGPU_WAIT_NOWAIT) {
			resp.set_error(bo->pendingFences(true).empty() ? managarm::fs::Errors::SUCCESS
					: managarm::fs::Errors::BUSY);
		}else{
			co_await bo->waitFences(true);
			resp.set_error(managarm::fs::Errors::SUCCESS);
		}

		FRG_CO_TRY(co_await sendReply(conversation, resp));
		co_return {};
	}
};

uint64_t GfxDevice::fdPersonality() {
	return posix::fdPersonalityDrmVirtgpu;
}

async::result<void> GfxDevice::driverIoctl(drm_core::File &file, uint32_t,
		helix_ng::RecvInlineResult msg, helix::UniqueLane conversation) {
	HandleVirtgpuIoctl visitor;

	(void)co_await dispatchRequest<
		managarm::fs::DrmVirtgpuGetParamRequest,
		managarm::fs::DrmVirtgpuGetCapsRequest,
		managarm::fs::DrmVirtgpuResourceCreateRequest,
		managarm::fs::DrmVirtgpuResourceInfoRequest,
		managarm::fs::DrmVirtgpuMapRequest,
		managarm::fs::DrmVirtgpuExecbufferRequest,
		managarm::fs::DrmVirtgpuTransferRequest,
		managarm::fs::DrmVirtgpuWaitRequest,
		managarm::fs::DrmVirtgpuContextInitRequest,
		managarm::fs::DrmVirtgpuResourceCreateBlobRequest
	>(conversation, std::move(msg), visitor, &static_cast<File &>(file), this);
}

async::result<managarm::fs::Errors> GfxDevice::_ioctlResourceCreate(File &file,
		managarm::fs::DrmVirtgpuResourceCreateRequest &req,
		managarm::fs::DrmVirtgpuResourceCreateReply &resp) {
	if(!_virgl3D)
		co_return managarm::fs::Errors::NOT_SUPPORTED;

	size_t size = req.size() ? req.size() : 0x1000;
	if(size > maxResourceSize)
		co_return managarm::fs::Errors::NO_MEMORY;
	size = (size + 0xFFF) & ~size_t{0xFFF};

	auto id = _nextResourceId++;
	auto bo = createBufferObject<BufferObject>(this, id, allocateBacking(size), size,
			req.width(), req.height(), true);

	auto cmd = makeCommand<virtio_gpu_resource_create_3d>(this, VIRTIO_GPU_CMD_RESOURCE_CREATE_3D);
	auto cmdReq = cmd->request<virtio_gpu_resource_create_3d>();
	cmdReq->resource_id = id;
	cmdReq->target = req.target();
	cmdReq->format = req.format();
	cmdReq->bind = req.bind();
	cmdReq->width = req.width();
	cmdReq->height = req.height();
	cmdReq->depth = req.depth();
	cmdReq->array_size = req.array_size();
	cmdReq->last_level = req.last_level();
	cmdReq->nr_samples = req.nr_samples();
	cmdReq->flags = req.flags();

	// Like on Linux, the creation is fenced and the BO is busy until the host retired the fence,
	// i.e., until all previously submitted work has completed. Mesa relies on this: without
	// fence FDs, it implements fences by creating a resource after a submission and waiting on it.
	// Since the host keeps processing subsequent commands while the fence is pending, we do not
	// wait for the fence here (errors are only logged, as on Linux).
	if(!co_await _postFenced(cmd, {bo}, "RESOURCE_CREATE_3D", _fenceContext))
		co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;

	if(!co_await Cmd::attachBacking(id, bo->backing(), this))
		co_return managarm::fs::Errors::NO_MEMORY;
	bo->markCreated();

	if(!co_await _attachResources(file, {bo}))
		co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;

	auto handle = file.createHandle(bo);

	if(logVirgl)
		std::println("gfx/virtio: RESOURCE_CREATE(target {}, format {}, bind 0x{:x}, {}x{}x{}, size {})"
				" -> handle {}, resource {}", req.target(), req.format(), req.bind(),
				req.width(), req.height(), req.depth(), size, handle, id);

	resp.set_bo_handle(handle);
	resp.set_res_handle(id);
	co_return managarm::fs::Errors::SUCCESS;
}

async::result<std::expected<managarm::fs::Errors, DispatchError>> GfxDevice::_ioctlExecbuffer(File &file,
		managarm::fs::DrmVirtgpuExecbufferRequest &req, managarm::fs::DrmVirtgpuExecbufferReply &resp,
		helix::BorrowedDescriptor conversation) {
	constexpr uint32_t supportedFlags = VIRTGPU_EXECBUF_FENCE_FD_IN | VIRTGPU_EXECBUF_FENCE_FD_OUT
			| VIRTGPU_EXECBUF_RING_IDX;
	bool supported = _virgl3D && !(req.flags() & ~supportedFlags);
	bool withinLimits = req.size() <= maxCommandSize && req.num_bo_handles() <= maxBoHandles
			&& req.num_in_syncobjs() <= maxSyncobjs && req.num_out_syncobjs() <= maxSyncobjs;

	// The client always sends all buffers. If we do not accept them, we receive zero bytes,
	// which fails the transfers on both sides but keeps the conversation in sync.
	auto cmd = makeCommand<virtio_gpu_cmd_submit>(this, VIRTIO_GPU_CMD_SUBMIT_3D);
	std::vector<uint32_t> handles;
	std::vector<drm_virtgpu_execbuffer_syncobj> inSyncobjs;
	std::vector<drm_virtgpu_execbuffer_syncobj> outSyncobjs;
	if(supported && withinLimits) {
		if(req.size())
			cmd->payload = allocatePayload(req.size());
		handles.resize(req.num_bo_handles());
		inSyncobjs.resize(req.num_in_syncobjs());
		outSyncobjs.resize(req.num_out_syncobjs());
	}

	// The credentials identify the process (to install the out-fence fd) and the in-fence fd.
	auto [recvCommand, recvHandles, recvInSyncobjs, recvOutSyncobjs, extractProcess, extractInFence]
			= co_await helix_ng::exchangeMsgs(
		conversation,
		helix_ng::recvBuffer(cmd->payload.data(), cmd->payload.size()),
		helix_ng::recvBuffer(handles.data(), handles.size() * sizeof(uint32_t)),
		helix_ng::recvBuffer(inSyncobjs.data(),
				inSyncobjs.size() * sizeof(drm_virtgpu_execbuffer_syncobj)),
		helix_ng::recvBuffer(outSyncobjs.data(),
				outSyncobjs.size() * sizeof(drm_virtgpu_execbuffer_syncobj)),
		helix_ng::extractCredentials(),
		helix_ng::extractCredentials()
	);
	FRG_CO_TRY(checkClientIpc(extractProcess.error()));
	FRG_CO_TRY(checkClientIpc(extractInFence.error()));

	if(!supported) {
		std::println("\e[31mgfx/virtio: Unsupported EXECBUFFER flags 0x{:x} / syncobjs\e[39m",
				req.flags());
		co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;
	}
	if(!withinLimits)
		co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;
	if(recvCommand.error() || recvHandles.error() || recvInSyncobjs.error() || recvOutSyncobjs.error()
			|| recvCommand.actualLength() != cmd->payload.size()
			|| recvHandles.actualLength() != handles.size() * sizeof(uint32_t)
			|| recvInSyncobjs.actualLength() != inSyncobjs.size() * sizeof(drm_virtgpu_execbuffer_syncobj)
			|| recvOutSyncobjs.actualLength() != outSyncobjs.size() * sizeof(drm_virtgpu_execbuffer_syncobj))
		co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;

	// Like on Linux, ring_idx is ignored without VIRTGPU_EXECBUF_RING_IDX.
	// Commands on a ring are fenced on the ring's fence context, all others on _fenceContext.
	std::optional<uint32_t> ring;
	uint64_t fenceContext = _fenceContext;
	if(req.flags() & VIRTGPU_EXECBUF_RING_IDX) {
		if(req.ring_idx() >= file.numRings)
			co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;
		ring = req.ring_idx();
		fenceContext = file.ringFenceContext + *ring;
	}

	std::vector<std::shared_ptr<BufferObject>> bos;
	bos.reserve(handles.size());
	for(auto handle : handles) {
		auto bo = resolveBo(file, handle);
		if(!bo)
			co_return managarm::fs::Errors::FILE_NOT_FOUND;
		bos.push_back(std::move(bo));
	}

	std::vector<std::shared_ptr<drm_core::Fence>> inFences;
	if(req.flags() & VIRTGPU_EXECBUF_FENCE_FD_IN) {
		auto inFile = findSyncFile(extractInFence.credentials());
		if(!inFile)
			co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;
		inFences = inFile->fences();
	}

	// Like on Linux, all syncobjs are resolved before submitting such that errors have no effect.
	std::vector<std::shared_ptr<drm_core::Syncobj>> resetSyncobjs;
	for(auto &desc : inSyncobjs) {
		if(desc.flags & ~VIRTGPU_EXECBUF_SYNCOBJ_RESET)
			co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;
		auto syncobj = file.resolveSyncobjHandle(desc.handle);
		if(!syncobj)
			co_return managarm::fs::Errors::FILE_NOT_FOUND;
		auto fences = syncobj->findFences(desc.point);
		if(!fences)
			co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;
		inFences.insert(inFences.end(), fences->begin(), fences->end());
		if(desc.flags & VIRTGPU_EXECBUF_SYNCOBJ_RESET)
			resetSyncobjs.push_back(std::move(syncobj));
	}

	std::vector<std::pair<std::shared_ptr<drm_core::Syncobj>, uint64_t>> signalSyncobjs;
	for(auto &desc : outSyncobjs) {
		if(desc.flags)
			co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;
		auto syncobj = file.resolveSyncobjHandle(desc.handle);
		if(!syncobj)
			co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;
		signalSyncobjs.push_back({std::move(syncobj), desc.point});
	}

	if(!co_await _attachResources(file, bos))
		co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;

	// Like on Linux, fences of the same timeline need no wait since the host executes it in order.
	// This does not hold across timelines: the host executes the rings of a context (and the
	// control queue) independently of each other.
	for(auto &fence : inFences) {
		if(fence->context() != fenceContext)
			co_await fence->wait();
	}

	auto cmdReq = cmd->request<virtio_gpu_cmd_submit>();
	cmdReq->hdr.ctx_id = file.contextId;
	if(ring) {
		cmdReq->hdr.flags |= VIRTIO_GPU_FLAG_INFO_RING_IDX;
		cmdReq->hdr.ring_idx = *ring;
	}
	cmdReq->size = req.size();

	auto fence = co_await _postFenced(std::move(cmd), std::move(bos), "SUBMIT_3D", fenceContext);
	if(!fence)
		co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;

	for(auto &syncobj : resetSyncobjs)
		syncobj->reset();
	for(auto &[syncobj, point] : signalSyncobjs)
		syncobj->submit(point, {fence});

	// Unlike on Linux (which reserves the fd before submitting), the submission is not undone
	// if the fd cannot be installed.
	if(req.flags() & VIRTGPU_EXECBUF_FENCE_FD_OUT) {
		auto fd = co_await drm_core::createSyncFile(shared_from_this(), {fence},
				extractProcess.credentials());
		if(!fd)
			co_return fd.error();
		resp.set_fence_fd(*fd);
	}

	if(logVirgl)
		std::println("gfx/virtio: EXECBUFFER(flags 0x{:x}, ring {}, size {}, {} in-fences) -> fence fd {}",
				req.flags(), ring ? int64_t{*ring} : -1, req.size(), inFences.size(),
				(req.flags() & VIRTGPU_EXECBUF_FENCE_FD_OUT) ? resp.fence_fd() : -1);
	co_return managarm::fs::Errors::SUCCESS;
}

async::result<managarm::fs::Errors> GfxDevice::_ioctlTransfer(File &file,
		managarm::fs::DrmVirtgpuTransferRequest &req) {
	if(!_virgl3D)
		co_return managarm::fs::Errors::NOT_SUPPORTED;

	auto bo = resolveBo(file, req.bo_handle());
	if(!bo)
		co_return managarm::fs::Errors::FILE_NOT_FOUND;

	std::vector<std::shared_ptr<BufferObject>> bos{bo};
	if(!co_await _attachResources(file, bos))
		co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;

	bool toHost = req.to_host();
	auto cmd = makeCommand<virtio_gpu_transfer_host_3d>(this,
			toHost ? VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D : VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D);
	auto cmdReq = cmd->request<virtio_gpu_transfer_host_3d>();
	cmdReq->hdr.ctx_id = file.contextId;
	cmdReq->box = {
		.x = req.box_x(), .y = req.box_y(), .z = req.box_z(),
		.w = req.box_w(), .h = req.box_h(), .d = req.box_d(),
	};
	cmdReq->offset = req.offset();
	cmdReq->resource_id = bo->resourceId();
	cmdReq->level = req.level();
	cmdReq->stride = req.stride();
	cmdReq->layer_stride = req.layer_stride();

	if(!co_await _postFenced(std::move(cmd), std::move(bos),
			toHost ? "TRANSFER_TO_HOST_3D" : "TRANSFER_FROM_HOST_3D", _fenceContext))
		co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;
	co_return managarm::fs::Errors::SUCCESS;
}

async::result<managarm::fs::Errors> GfxDevice::_ioctlContextInit(File &file,
		managarm::fs::DrmVirtgpuContextInitRequest &req, helix::BorrowedDescriptor conversation) {
	// Like Linux, which accepts each parameter at most once.
	constexpr uint32_t maxParams = 4;

	// Like in _ioctlExecbuffer(), rejected buffers are received as zero bytes.
	std::vector<drm_virtgpu_context_set_param> params;
	if(req.num_params() <= maxParams)
		params.resize(req.num_params());

	auto [recvParams] = co_await helix_ng::exchangeMsgs(conversation,
		helix_ng::recvBuffer(params.data(), params.size() * sizeof(drm_virtgpu_context_set_param))
	);

	if(!_virgl3D || !_hasContextInit)
		co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;
	if(req.num_params() > maxParams || recvParams.error()
			|| recvParams.actualLength() != params.size() * sizeof(drm_virtgpu_context_set_param))
		co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;

	co_await file.mutex.async_lock();

	// Mesa tolerates this error (on Linux, compositors create the context via dumb buffers).
	if(file.contextId) {
		file.mutex.unlock();
		co_return managarm::fs::Errors::ALREADY_EXISTS;
	}

	// Like Linux.
	constexpr uint64_t maxRings = 64;

	std::optional<uint32_t> capsetId;
	std::optional<uint64_t> numRings;
	std::optional<uint64_t> pollRingsMask;
	bool valid = true;
	for(auto &param : params) {
		switch(param.param) {
			case VIRTGPU_CONTEXT_PARAM_CAPSET_ID: {
				bool supported = std::ranges::any_of(_capsets, [&] (const CapsetInfo &info) {
					return info.id == param.value;
				});
				if(capsetId || !supported)
					valid = false;
				capsetId = param.value;
				break;
			}
			case VIRTGPU_CONTEXT_PARAM_NUM_RINGS:
				if(numRings || param.value > maxRings)
					valid = false;
				numRings = param.value;
				break;
			case VIRTGPU_CONTEXT_PARAM_POLL_RINGS_MASK:
				// Venus passes 0. Other masks request DRM events when fences of the rings
				// signal, which we do not support.
				if(pollRingsMask || param.value)
					valid = false;
				pollRingsMask = param.value;
				break;
			default:
				valid = false;
		}
	}
	if(!valid) {
		file.mutex.unlock();
		co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;
	}

	bool created = co_await _createContext(file, capsetId.value_or(0));
	if(created && numRings && *numRings) {
		file.numRings = *numRings;
		file.ringFenceContext = drm_core::allocateFenceContext(*numRings);
	}
	file.mutex.unlock();
	if(!created)
		co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;
	co_return managarm::fs::Errors::SUCCESS;
}

async::result<managarm::fs::Errors> GfxDevice::_ioctlResourceCreateBlob(File &file,
		managarm::fs::DrmVirtgpuResourceCreateBlobRequest &req,
		managarm::fs::DrmVirtgpuResourceCreateBlobReply &resp, helix::BorrowedDescriptor conversation) {
	// Like in _ioctlExecbuffer(), rejected buffers are received as zero bytes.
	auto submit = makeCommand<virtio_gpu_cmd_submit>(this, VIRTIO_GPU_CMD_SUBMIT_3D);
	bool withinLimits = req.cmd_size() <= maxCommandSize && req.size() <= maxResourceSize;
	if(withinLimits && req.cmd_size())
		submit->payload = allocatePayload(req.cmd_size());

	auto [recvCommand] = co_await helix_ng::exchangeMsgs(conversation,
		helix_ng::recvBuffer(submit->payload.data(), submit->payload.size())
	);

	// Mesa's virgl and Venus drivers only create HOST3D blobs.
	// Cross-device blobs would need VIRTIO_GPU_F_RESOURCE_UUID.
	constexpr uint32_t supportedFlags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE | VIRTGPU_BLOB_FLAG_USE_SHAREABLE;
	bool mappable = req.blob_flags() & VIRTGPU_BLOB_FLAG_USE_MAPPABLE;
	if(!_virgl3D || !_hasResourceBlob || (mappable && !_hostVisibleRegion)
			|| req.blob_mem() != VIRTGPU_BLOB_MEM_HOST3D
			|| (req.blob_flags() & ~supportedFlags)) {
		std::println("\e[31mgfx/virtio: Unsupported RESOURCE_CREATE_BLOB (blob_mem {}, blob_flags 0x{:x})\e[39m",
				req.blob_mem(), req.blob_flags());
		co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;
	}
	if(!withinLimits || !req.size() || (req.cmd_size() % 4))
		co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;
	if(recvCommand.error() || recvCommand.actualLength() != submit->payload.size())
		co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;

	size_t size = (req.size() + kHelPageSize - 1) & ~(kHelPageSize - 1);

	co_await file.mutex.async_lock();
	bool hasContext = co_await _ensureContext(file);
	file.mutex.unlock();
	if(!hasContext)
		co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;

	// The command stream typically creates the host object that blob_id refers to.
	// Like Linux, we do not wait for it: the host processes the control queue in order.
	if(req.cmd_size()) {
		auto submitReq = submit->request<virtio_gpu_cmd_submit>();
		submitReq->hdr.ctx_id = file.contextId;
		submitReq->size = req.cmd_size();
		if(!co_await postCommand(std::move(submit)))
			co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;
	}

	auto id = _nextResourceId++;
	auto cmd = makeCommand<virtio_gpu_resource_create_blob>(this, VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB);
	auto cmdReq = cmd->request<virtio_gpu_resource_create_blob>();
	cmdReq->hdr.ctx_id = file.contextId;
	cmdReq->resource_id = id;
	cmdReq->blob_mem = VIRTIO_GPU_BLOB_MEM_HOST3D;
	cmdReq->blob_flags = req.blob_flags();
	cmdReq->blob_id = req.blob_id();
	cmdReq->size = size;

	auto type = co_await executeCommand(cmd);
	if(type != VIRTIO_GPU_RESP_OK_NODATA) {
		std::println("\e[31mgfx/virtio: RESOURCE_CREATE_BLOB failed with {}\e[39m", responseName(type));
		co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;
	}

	// From here on, the BO destroys the host resource.
	auto bo = createBufferObject<BufferObject>(this, id, size, req.blob_mem());

	if(mappable) {
		if(auto error = co_await _mapBlob(bo.get()); error != managarm::fs::Errors::SUCCESS)
			co_return error;
	}
	bo->markCreated();

	if(!co_await _attachResources(file, {bo}))
		co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;

	auto handle = file.createHandle(bo);

	if(logVirgl)
		std::println("gfx/virtio: RESOURCE_CREATE_BLOB(blob_flags 0x{:x}, blob_id {}, size {}, cmd_size {})"
				" -> handle {}, resource {}", req.blob_flags(), req.blob_id(), size, req.cmd_size(),
				handle, id);

	resp.set_bo_handle(handle);
	resp.set_res_handle(id);
	co_return managarm::fs::Errors::SUCCESS;
}

async::result<managarm::fs::Errors> GfxDevice::_mapBlob(BufferObject *bo) {
	auto offset = _hostVisibleAllocator->try_allocate(bo->getSize());
	if(!offset) {
		std::println("\e[31mgfx/virtio: Out of host-visible memory\e[39m");
		co_return managarm::fs::Errors::NO_SPACE_LEFT;
	}

	auto cmd = makeCommand<virtio_gpu_resource_map_blob>(this, VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB,
			sizeof(virtio_gpu_resp_map_info));
	auto req = cmd->request<virtio_gpu_resource_map_blob>();
	req->resource_id = bo->resourceId();
	req->offset = *offset;

	auto type = co_await executeCommand(cmd);
	if(type != VIRTIO_GPU_RESP_OK_MAP_INFO) {
		std::println("\e[31mgfx/virtio: RESOURCE_MAP_BLOB failed with {}\e[39m", responseName(type));
		_hostVisibleAllocator->free(*offset, bo->getSize());
		co_return managarm::fs::Errors::ILLEGAL_ARGUMENT;
	}

	// The guest must map the memory like the host does.
	// Like Linux, everything but WC and UNCACHED (including NONE) is mapped as cached.
	uint32_t sliceFlags = kHelSliceCacheWriteBack;
	auto mapInfo = cmd->response<virtio_gpu_resp_map_info>()->map_info;
	if(mapInfo == VIRTIO_GPU_MAP_CACHE_WC)
		sliceFlags = kHelSliceCacheWriteCombine;
	else if(mapInfo == VIRTIO_GPU_MAP_CACHE_UNCACHED)
		sliceFlags = 0;

	HelHandle slice;
	HEL_CHECK(helCreateSliceView(_hostVisibleRegion->memory.getHandle(),
			_hostVisibleRegion->offset + *offset, bo->getSize(), sliceFlags, &slice));
	// From here on, the BO unmaps the blob and frees the range.
	bo->setHostMapping(*offset, helix::UniqueDescriptor{slice});

	if(logVirgl)
		std::println("gfx/virtio: RESOURCE_MAP_BLOB(resource {}) -> offset 0x{:x}, map_info 0x{:x}",
				bo->resourceId(), *offset, mapInfo);
	co_return managarm::fs::Errors::SUCCESS;
}

async::detached GfxDevice::_releaseBlob(uint32_t resourceId, std::optional<uint64_t> hostOffset,
		size_t size) {
	if(hostOffset) {
		auto cmd = makeCommand<virtio_gpu_resource_unmap_blob>(this, VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB);
		cmd->request<virtio_gpu_resource_unmap_blob>()->resource_id = resourceId;

		// The range can only be reused once the host unmapped it.
		auto type = co_await executeCommand(cmd);
		if(type == VIRTIO_GPU_RESP_OK_NODATA)
			_hostVisibleAllocator->free(*hostOffset, size);
		else
			std::println("\e[31mgfx/virtio: RESOURCE_UNMAP_BLOB failed with {}\e[39m",
					responseName(type));
	}
	co_await Cmd::resourceUnref(resourceId, this);
}
