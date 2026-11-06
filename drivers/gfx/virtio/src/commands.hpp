#pragma once

#include <expected>
#include <memory>
#include <string.h>

#include <arch/dma_structs.hpp>
#include <async/oneshot-event.hpp>
#include <async/result.hpp>
#include <core/virtio/core.hpp>
#include <linux/virtio_gpu.h>

struct GfxDevice;

// Reasons why a command cannot be posted to the control queue.
enum class CommandError {
	// The command needs more descriptors than the control queue has.
	chainTooLong,
};

// A command on the control queue, together with the DMA memory that it references.
// Use makeCommand() to create commands and GfxDevice::{post,execute}Command() to submit them.
struct ControlCommand : virtio_core::Request {
	ControlCommand(GfxDevice *device, size_t requestSize, size_t responseSize);

	template<typename T>
	T *request() {
		return static_cast<T *>(requestBuffer.data());
	}

	template<typename T>
	T *response() {
		return static_cast<T *>(responseBuffer.data());
	}

	virtio_gpu_ctrl_hdr *header() {
		return request<virtio_gpu_ctrl_hdr>();
	}

	uint32_t responseType() {
		return response<virtio_gpu_ctrl_hdr>()->type;
	}

	// Raised once the device returned the command (for fenced commands: after the host
	// finished executing it).
	async::oneshot_event completed;

	arch::dma_buffer requestBuffer;
	// Optional device-readable data that follows the request (e.g., the command stream of SUBMIT_3D).
	arch::dma_buffer payload;
	arch::dma_buffer responseBuffer;

private:
	friend struct GfxDevice;

	static void onComplete(virtio_core::Request *base);

	// Keeps the command alive while it is owned by the device.
	std::shared_ptr<ControlCommand> self_;
};

// Creates a zero-initialized command with request type T.
template<typename T>
std::shared_ptr<ControlCommand> makeCommand(GfxDevice *device, uint32_t type,
		size_t responseSize = sizeof(virtio_gpu_ctrl_hdr)) {
	auto cmd = std::make_shared<ControlCommand>(device, sizeof(T), responseSize);
	cmd->header()->type = type;
	return cmd;
}

// Returns a human-readable name for a response type (for diagnostics).
const char *responseName(uint32_t type);
// Like responseName(), but also covers commands that could not be posted.
const char *responseName(std::expected<uint32_t, CommandError> type);

struct Cmd {
	static async::result<void> transferToHost2d(uint32_t width, uint32_t height, uint32_t resourceId, GfxDevice *device);
	static async::result<void> setScanout(uint32_t width, uint32_t height, uint32_t scanoutId, uint32_t resourceId, GfxDevice *device);
	static async::result<void> resourceFlush(uint32_t width, uint32_t height, uint32_t resourceId, GfxDevice *device);
	static async::result<virtio_gpu_resp_display_info> getDisplayInfo(GfxDevice *device);
	static async::result<void> create2d(uint32_t width, uint32_t height, uint32_t resourceId, GfxDevice *device);
	static async::result<bool> attachBacking(uint32_t resourceId, arch::dma_buffer_view view, GfxDevice *device);
	static async::result<void> detachBacking(uint32_t resourceId, GfxDevice *device);
	static async::result<void> resourceUnref(uint32_t resourceId, GfxDevice *device);
};
