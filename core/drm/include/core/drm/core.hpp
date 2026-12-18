#pragma once

#include <queue>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <optional>
#include <variant>

#include <arch/mem_space.hpp>
#include <async/cancellation.hpp>
#include <async/recurring-event.hpp>
#include <async/oneshot-event.hpp>
#include <async/mutex.hpp>
#include <async/result.hpp>
#include <core/id-allocator.hpp>
#include <helix/memory.hpp>

#include "fwd-decls.hpp"

#include "device.hpp"
#include "range-allocator.hpp"
#include "property.hpp"
#include "syncobj.hpp"

#include <libdrm/drm.h>
#include <libdrm/drm_mode.h>

#include <protocols/fs/defs.hpp>
#include <protocols/fs/server.hpp>

namespace drm_core {

struct Event {
	uint64_t cookie;
	uint32_t crtcId;
	uint64_t timestamp;
};

/**
 * This structure tracks DRM state per open file descriptor.
 */
struct File {
	File(std::shared_ptr<Device> device);
	virtual ~File();

	struct HandleIoctl;

	static async::result<protocols::fs::ReadResult>

	/**
	 * A read operation on a DRM fd returning pending events, if any.
	 */
	read(void *object, helix_ng::CredentialsView, void *buffer, size_t length, async::cancellation_token ce);

	static async::result<helix::BorrowedDescriptor>
	accessMemory(void *object);

	static async::result<void>
	ioctl(void *object, uint32_t id, helix_ng::RecvInlineResult, helix::UniqueLane conversation);

	static async::result<frg::expected<protocols::fs::Error, protocols::fs::PollWaitResult>>
	pollWait(void *object, uint64_t sequence, int mask,
			async::cancellation_token cancellation);

	static async::result<frg::expected<protocols::fs::Error, protocols::fs::PollStatusResult>>
	pollStatus(void *object);

	void setBlocking(bool blocking);

	void attachFrameBuffer(std::shared_ptr<FrameBuffer> frame_buffer);
	void detachFrameBuffer(FrameBuffer *frame_buffer);
	const std::vector<std::shared_ptr<FrameBuffer>> &getFrameBuffers();

	/**
	 * Create a handle that refers to a BufferObject in this File.
	 *
	 * @param bo BufferObject to create the handle for
	 * @return uint32_t The new handle
	 */
	uint32_t createHandle(std::shared_ptr<BufferObject> bo);
	BufferObject *resolveHandle(uint32_t handle);
	std::optional<uint32_t> getHandle(std::shared_ptr<drm_core::BufferObject> bo);

	std::pair<std::shared_ptr<drm_core::BufferObject>, uint32_t>
	importBufferObject(helix_ng::Credentials creds);

	uint32_t createSyncobjHandle(std::shared_ptr<Syncobj> syncobj);
	std::shared_ptr<Syncobj> resolveSyncobjHandle(uint32_t handle);

	/**
	 * Add an @p event to the queue of pending events to be read by userspace.
	 *
	 * @param[in] event
	 */
	void postEvent(Event event);

	helix::BorrowedDescriptor statusPageMemory() {
		return _statusPage.getMemory();
	}

	// The space into which mmap()s of this File reach, for driver-specific MAP ioctls.
	std::shared_ptr<MappingSpace> mappingSpace() {
		return _mappingSpace;
	}

private:
	async::detached pageFlipEvent(std::unique_ptr<drm_core::Configuration> config,
		drm_core::File *self, uint64_t cookie, uint32_t crtc_id);
	async::detached pageFlipEvent(std::unique_ptr<drm_core::Configuration> config,
		drm_core::File *self, uint64_t cookie, std::unordered_set<uint32_t> crtc_id);
	void _retirePageFlip(uint64_t cookie, uint32_t crtc_id);

	std::shared_ptr<Device> _device;

	// MAP_DUMB installs BufferObjects here, at their device-wide mmap() offset.
	// TODO: Linux revokes a File's access to an offset when the File closes its handle
	// (drm_vma_node_revoke()), such that new mmap()s fail; here, the BufferObject stays installed
	// until it is released.
	// TODO: Linux allows a File to mmap() the offset of any BufferObject that it has a handle for;
	// here, the File must have called MAP_DUMB itself.
	// TODO: Linux fails mmap()s of offsets that the File may not access; here, the mmap() succeeds
	// and accesses fault.
	std::shared_ptr<MappingSpace> _mappingSpace;

	std::vector<std::shared_ptr<FrameBuffer>> _frameBuffers;

	// BufferObjects associated with this file.
	std::unordered_map<uint32_t, std::shared_ptr<BufferObject>> _buffers;
	// id allocator for mapping BufferObjects
	id_allocator<uint32_t> _allocator;

	std::unordered_map<uint32_t, std::shared_ptr<Syncobj>> _syncobjs;
	id_allocator<uint32_t> _syncobjAllocator;

	// Event queuing structures.
	bool _isBlocking = true;
	std::deque<Event> _pendingEvents;
	uint64_t _eventSequence;
	async::recurring_event _eventBell;

	protocols::fs::StatusPageProvider _statusPage;

	bool universalPlanes;
	bool atomic;
};

struct PrimeFile {
	PrimeFile(std::shared_ptr<Device> device, std::shared_ptr<BufferObject> bo,
			helix_ng::Credentials creds);
	~PrimeFile();

	struct HandleIoctl;

	static async::result<helix::BorrowedDescriptor> accessMemory(void *object);
	static async::result<void> ioctl(void *object, uint32_t id, helix_ng::RecvInlineResult msg,
			helix::UniqueLane conversation);

	static async::result<protocols::fs::SeekResult> seekAbs(void *object, int64_t offset);
	static async::result<protocols::fs::SeekResult> seekRel(void *object, int64_t offset);
	static async::result<protocols::fs::SeekResult> seekEof(void *object, int64_t offset);
	static async::result<frg::expected<protocols::fs::Error, protocols::fs::PollStatusResult>> pollStatus(void *object);
	static async::result<frg::expected<protocols::fs::Error, protocols::fs::PollWaitResult>> pollWait(void *object, uint64_t sequence, int mask, async::cancellation_token cancellation);

	std::shared_ptr<Device> _device;
	// Like a dma-buf, the PRIME fd keeps its BufferObject alive.
	std::shared_ptr<BufferObject> _bo;
	helix_ng::Credentials _creds;
	// Maps the BufferObject at offset 0, honoring the offset of its memory within the memory object.
	std::shared_ptr<MappingSpace> _mappingSpace;

	size_t offset = 0;
	size_t size;
};

// A sync_file: signals once all of its fences are signaled.
struct SyncFile {
	SyncFile(std::shared_ptr<Device> device, std::vector<std::shared_ptr<Fence>> fences,
			helix_ng::Credentials creds);
	~SyncFile();

	struct HandleIoctl;

	static async::result<void> ioctl(void *object, uint32_t id, helix_ng::RecvInlineResult msg,
			helix::UniqueLane conversation);
	static async::result<frg::expected<protocols::fs::Error, protocols::fs::PollStatusResult>> pollStatus(void *object);
	static async::result<frg::expected<protocols::fs::Error, protocols::fs::PollWaitResult>> pollWait(void *object, uint64_t sequence, int mask, async::cancellation_token cancellation);

	const std::vector<std::shared_ptr<Fence>> &fences() {
		return _fences;
	}

private:
	std::shared_ptr<Device> _device;
	std::vector<std::shared_ptr<Fence>> _fences;
	helix_ng::Credentials _creds;
};

// Creates a SyncFile for fences and installs it as a new fd into the process identified by
// processCredentials. Returns the fd.
async::result<std::expected<int, managarm::fs::Errors>> createSyncFile(std::shared_ptr<Device> device,
		std::vector<std::shared_ptr<Fence>> fences, helix_ng::Credentials processCredentials);

// The fd of a Syncobj (that DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD exports to share it across Files).
struct SyncobjFile {
	SyncobjFile(std::shared_ptr<Device> device, std::shared_ptr<Syncobj> syncobj,
			helix_ng::Credentials creds);
	~SyncobjFile();

	const std::shared_ptr<Syncobj> &syncobj() {
		return _syncobj;
	}

private:
	std::shared_ptr<Device> _device;
	std::shared_ptr<Syncobj> _syncobj;
	helix_ng::Credentials _creds;
};

// Creates a SyncobjFile for syncobj and installs it as a new fd into the process identified by
// processCredentials. Returns the fd.
async::result<std::expected<int, managarm::fs::Errors>> createSyncobjFile(std::shared_ptr<Device> device,
		std::shared_ptr<Syncobj> syncobj, helix_ng::Credentials processCredentials);

struct Configuration {
	virtual ~Configuration() = default;

	virtual bool capture(std::vector<Assignment> assignment, std::unique_ptr<AtomicState> &state) = 0;
	virtual void dispose() = 0;
	virtual void commit(std::unique_ptr<AtomicState> state) = 0;

	auto waitForCompletion() {
		return _ev.wait();
	}

protected:
	// TODO: Let derive classes handle the event?
	void complete() {
		_ev.raise();
	}

private:
	async::oneshot_primitive _ev;
};

async::detached serveDrmDevice(std::shared_ptr<drm_core::Device> device,
		helix::UniqueLane lane);

// ---------------------------------------------
// Formats
// ---------------------------------------------

std::optional<uint32_t> convertLegacyFormat(uint32_t bpp, uint32_t depth);

#define DRM_FORMAT_MAX_PLANES 4

struct FormatInfo {
	uint32_t format;
	bool has_alpha;
	uint8_t char_per_block[DRM_FORMAT_MAX_PLANES];
	uint8_t block_w[DRM_FORMAT_MAX_PLANES] = {1, 0, 0, 0};
	uint8_t block_h[DRM_FORMAT_MAX_PLANES] = {1, 0, 0, 0};
	size_t planes = 1;
};

std::optional<FormatInfo> getFormatInfo(uint32_t fourcc);
uint8_t getFormatBlockHeight(const FormatInfo &info, size_t plane);
uint8_t getFormatBlockWidth(const FormatInfo &info, size_t plane);
uint8_t getFormatBpp(const FormatInfo &info, size_t plane);

drm_mode_modeinfo makeModeInfo(const char *name, uint32_t type,
		uint32_t clock, unsigned int hdisplay, unsigned int hsync_start,
		unsigned int hsync_end, unsigned int htotal, unsigned int hskew,
		unsigned int vdisplay, unsigned int vsync_start, unsigned int vsync_end,
		unsigned int vtotal, unsigned int vscan, uint32_t flags);

void addDmtModes(std::vector<drm_mode_modeinfo> &supported_modes,
		unsigned int max_width, unsigned max_height);

// Copies 16-byte aligned buffers. Expected to be faster than plain memcpy().
#if defined(__x86_64__) || defined(__aarch64__)
	extern "C" void fastCopy16(void *, const void *, size_t);
#else
	inline void fastCopy16(void *dst, const void *src, size_t size) {
		memcpy(dst, src, size);
	}
#endif

} //namespace drm_core

