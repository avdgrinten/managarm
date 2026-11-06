#include <iostream>
#include <print>

#include <linux/virtio_gpu.h>

#include "src/commands.hpp"
#include "src/spec.hpp"
#include "src/virtio.hpp"

// ----------------------------------------------------------------
// ControlCommand.
// ----------------------------------------------------------------

ControlCommand::ControlCommand(GfxDevice *device, size_t requestSize, size_t responseSize)
: requestBuffer{&device->dmaPool(), requestSize},
  responseBuffer{&device->dmaPool(), responseSize} {
	memset(requestBuffer.data(), 0, requestSize);
	memset(responseBuffer.data(), 0, responseSize);
}

void ControlCommand::onComplete(virtio_core::Request *base) {
	auto self = static_cast<ControlCommand *>(base);
	// Drop the device's reference only after waking up the waiters.
	auto keep = std::move(self->self_);
	self->completed.raise();
}

const char *responseName(std::expected<uint32_t, CommandError> type) {
	if(type)
		return responseName(*type);
	switch(type.error()) {
		case CommandError::chainTooLong: return "<chain too long>";
	}
	return "<unknown error>";
}

const char *responseName(uint32_t type) {
	switch(type) {
		case VIRTIO_GPU_RESP_OK_NODATA: return "OK_NODATA";
		case VIRTIO_GPU_RESP_OK_DISPLAY_INFO: return "OK_DISPLAY_INFO";
		case VIRTIO_GPU_RESP_OK_CAPSET_INFO: return "OK_CAPSET_INFO";
		case VIRTIO_GPU_RESP_OK_CAPSET: return "OK_CAPSET";
		case VIRTIO_GPU_RESP_OK_EDID: return "OK_EDID";
		case VIRTIO_GPU_RESP_ERR_UNSPEC: return "ERR_UNSPEC";
		case VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY: return "ERR_OUT_OF_MEMORY";
		case VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID: return "ERR_INVALID_SCANOUT_ID";
		case VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID: return "ERR_INVALID_RESOURCE_ID";
		case VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID: return "ERR_INVALID_CONTEXT_ID";
		case VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER: return "ERR_INVALID_PARAMETER";
		default: return "<unknown>";
	}
}

// ----------------------------------------------------------------
// GfxDevice: command submission.
// ----------------------------------------------------------------

// Larger payloads are not physically contiguous and take one descriptor per DMA-contiguous chunk.
constexpr size_t maxContiguousPayload = size_t{64} << 10;

arch::dma_buffer GfxDevice::allocatePayload(size_t size) {
	if(size <= maxContiguousPayload)
		return arch::dma_buffer{&_transport->contiguousPool_, size};
	return arch::dma_buffer{&dmaPool(), size};
}

async::result<std::expected<void, CommandError>>
GfxDevice::postCommand(std::shared_ptr<ControlCommand> cmd, bool fenced) {
	auto &space = _controlQ->dmaSpace();
	co_await space.ensure_mapped(cmd->requestBuffer);
	if(cmd->payload.size())
		co_await space.ensure_mapped(cmd->payload);
	co_await space.ensure_mapped(cmd->responseBuffer);

	// The request and the payload are read by the device, the response is written by it.
	auto readable = _controlQ->splitContiguous(cmd->requestBuffer);
	if(cmd->payload.size()) {
		auto payloadChunks = _controlQ->splitContiguous(cmd->payload);
		readable.insert(readable.end(), payloadChunks.begin(), payloadChunks.end());
	}
	auto writable = _controlQ->splitContiguous(cmd->responseBuffer);

	// obtainDescriptors() cannot satisfy longer chains (and the device would reject them).
	auto length = readable.size() + writable.size();
	if(length > _controlQ->numDescriptors()) {
		std::println("\e[31mgfx/virtio: Command 0x{:x} needs {} descriptors but the control queue has {}\e[39m",
				cmd->header()->type, length, _controlQ->numDescriptors());
		co_return std::unexpected{CommandError::chainTooLong};
	}

	// Acquire all descriptors of the chain at once to avoid potential deadlocks.
	std::vector<virtio_core::Handle> handles(length);
	co_await _controlQ->obtainDescriptors(handles);

	for(size_t i = 1; i < handles.size(); i++)
		handles[i - 1].setupLink(handles[i]);
	for(size_t i = 0; i < readable.size(); i++)
		handles[i].setupBuffer(virtio_core::hostToDevice, readable[i]);
	for(size_t i = 0; i < writable.size(); i++)
		handles[readable.size() + i].setupBuffer(virtio_core::deviceToHost, writable[i]);

	{
		std::lock_guard lock{_postMutex};

		if(fenced) {
			cmd->header()->flags |= VIRTIO_GPU_FLAG_FENCE;
			cmd->header()->fence_id = ++_lastFenceId;
		}

		auto raw = cmd.get();
		raw->self_ = std::move(cmd);
		_controlQ->postDescriptor(handles.front(), raw, &ControlCommand::onComplete);
	}
	_controlQ->notify();
	co_return {};
}

async::result<std::expected<uint32_t, CommandError>>
GfxDevice::executeCommand(std::shared_ptr<ControlCommand> cmd, bool fenced) {
	if(auto posted = co_await postCommand(cmd, fenced); !posted)
		co_return std::unexpected{posted.error()};
	co_await cmd->completed.wait();
	co_return cmd->responseType();
}

// ----------------------------------------------------------------
// 2D commands.
// ----------------------------------------------------------------

namespace {

void checkNoData(std::expected<uint32_t, CommandError> type, const char *what) {
	if(type != VIRTIO_GPU_RESP_OK_NODATA)
		std::println("\e[31mgfx/virtio: {} failed with {}\e[39m", what, responseName(type));
}

} // namespace

async::result<void> Cmd::transferToHost2d(uint32_t width, uint32_t height, uint32_t resourceId, GfxDevice *device) {
	auto cmd = makeCommand<virtio_gpu_transfer_to_host_2d>(device, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
	auto req = cmd->request<virtio_gpu_transfer_to_host_2d>();
	req->r = {.x = 0, .y = 0, .width = width, .height = height};
	req->resource_id = resourceId;

	checkNoData(co_await device->executeCommand(cmd), "TRANSFER_TO_HOST_2D");
}

async::result<void> Cmd::setScanout(uint32_t width, uint32_t height, uint32_t scanoutId, uint32_t resourceId, GfxDevice *device) {
	auto cmd = makeCommand<virtio_gpu_set_scanout>(device, VIRTIO_GPU_CMD_SET_SCANOUT);
	auto req = cmd->request<virtio_gpu_set_scanout>();
	req->r = {.x = 0, .y = 0, .width = width, .height = height};
	req->scanout_id = scanoutId;
	req->resource_id = resourceId;

	checkNoData(co_await device->executeCommand(cmd), "SET_SCANOUT");
}

async::result<void> Cmd::resourceFlush(uint32_t width, uint32_t height, uint32_t resourceId, GfxDevice *device) {
	auto cmd = makeCommand<virtio_gpu_resource_flush>(device, VIRTIO_GPU_CMD_RESOURCE_FLUSH);
	auto req = cmd->request<virtio_gpu_resource_flush>();
	req->r = {.x = 0, .y = 0, .width = width, .height = height};
	req->resource_id = resourceId;

	checkNoData(co_await device->executeCommand(cmd), "RESOURCE_FLUSH");
}

async::result<virtio_gpu_resp_display_info> Cmd::getDisplayInfo(GfxDevice *device) {
	auto cmd = makeCommand<virtio_gpu_ctrl_hdr>(device, VIRTIO_GPU_CMD_GET_DISPLAY_INFO,
			sizeof(virtio_gpu_resp_display_info));

	auto type = co_await device->executeCommand(cmd);
	if(type != VIRTIO_GPU_RESP_OK_DISPLAY_INFO)
		std::println("\e[31mgfx/virtio: GET_DISPLAY_INFO failed with {}\e[39m", responseName(type));

	co_return *cmd->response<virtio_gpu_resp_display_info>();
}

async::result<void> Cmd::create2d(uint32_t width, uint32_t height, uint32_t resourceId, GfxDevice *device) {
	auto cmd = makeCommand<virtio_gpu_resource_create_2d>(device, VIRTIO_GPU_CMD_RESOURCE_CREATE_2D);
	auto req = cmd->request<virtio_gpu_resource_create_2d>();
	req->resource_id = resourceId;
	req->format = spec::format::bgrx;
	req->width = width;
	req->height = height;

	checkNoData(co_await device->executeCommand(cmd), "RESOURCE_CREATE_2D");
}

async::result<bool> Cmd::attachBacking(uint32_t resourceId, arch::dma_buffer_view view, GfxDevice *device) {
	assert(view.size());
	assert((reinterpret_cast<uintptr_t>(view.data()) & (kHelPageSize - 1)) == 0);
	auto &space = device->dmaSpace();
	size_t pages = (view.size() + kHelPageSize - 1) >> kHelPageShift;
	size_t numEntries = space.iommuActive() ? 1 : pages;

	auto cmd = makeCommand<virtio_gpu_resource_attach_backing>(device,
			VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING);
	auto req = cmd->request<virtio_gpu_resource_attach_backing>();
	req->resource_id = resourceId;
	req->nr_entries = numEntries;

	cmd->payload = device->allocatePayload(numEntries * sizeof(virtio_gpu_mem_entry));
	auto entries = static_cast<virtio_gpu_mem_entry *>(cmd->payload.data());
	memset(entries, 0, cmd->payload.size());

	co_await space.ensure_mapped(view);
	if(space.iommuActive()) {
		entries[0].addr = space.iova_of(view);
		entries[0].length = pages << kHelPageShift;
	} else {
		for(size_t page = 0; page < pages; page++) {
			entries[page].addr = space.iova_of(view.subview(page << kHelPageShift, kHelPageSize));
			entries[page].length = kHelPageSize;
		}
	}

	auto type = co_await device->executeCommand(cmd);
	checkNoData(type, "RESOURCE_ATTACH_BACKING");
	co_return type == VIRTIO_GPU_RESP_OK_NODATA;
}

async::result<void> Cmd::detachBacking(uint32_t resourceId, GfxDevice *device) {
	auto cmd = makeCommand<virtio_gpu_resource_detach_backing>(device,
			VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING);
	cmd->request<virtio_gpu_resource_detach_backing>()->resource_id = resourceId;

	checkNoData(co_await device->executeCommand(cmd), "RESOURCE_DETACH_BACKING");
}

async::result<void> Cmd::resourceUnref(uint32_t resourceId, GfxDevice *device) {
	auto cmd = makeCommand<virtio_gpu_resource_unref>(device, VIRTIO_GPU_CMD_RESOURCE_UNREF);
	cmd->request<virtio_gpu_resource_unref>()->resource_id = resourceId;

	checkNoData(co_await device->executeCommand(cmd), "RESOURCE_UNREF");
}
