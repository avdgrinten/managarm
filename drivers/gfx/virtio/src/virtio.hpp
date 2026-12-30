#pragma once

#include <queue>
#include <map>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <arch/mem_space.hpp>
#include <async/recurring-event.hpp>
#include <async/oneshot-event.hpp>
#include <async/mutex.hpp>
#include <async/result.hpp>
#include <core/dispatch.hpp>
#include <core/drm/core.hpp>
#include <core/drm/range-allocator.hpp>
#include <core/virtio/core.hpp>
#include <fs.bragi.hpp>
#include <helix/ipc.hpp>

#include "commands.hpp"
#include "spec.hpp"

struct Cmd;
struct ControlCommand;

// Allocates each BufferObject's backing as a dedicated, page-granular memory object.
// Dedicated memory objects are required since BufferObjects are mapped into clients (via the
// indirect memory of drm_core::File) and those mappings can outlive the BufferObject;
// the memory must hence never be reused for other allocations.
struct BackingPool final : arch::dma_pool {
	explicit BackingPool(arch::dma_realm *realm)
	: realm_{realm} { }

	arch::dma_ptr allocate(size_t size, size_t count, size_t align) override;
	void deallocate(arch::dma_ptr ptr, size_t size, size_t count, size_t align) override;

private:
	arch::dma_realm *realm_;
};

struct GfxDevice final : drm_core::Device, std::enable_shared_from_this<GfxDevice> {
	friend struct Cmd;

	struct FrameBuffer;

	struct ScanoutState {
		ScanoutState()
		: width(0), height(0) { };

		GfxDevice::FrameBuffer *fb;
		std::shared_ptr<drm_core::Blob> mode;
		int width;
		int height;
	};

	struct Configuration : drm_core::Configuration {
		Configuration(GfxDevice *device)
		: _device(device) { };

		bool capture(std::vector<drm_core::Assignment> assignment, std::unique_ptr<drm_core::AtomicState> &state) override;
		void dispose() override;
		void commit(std::unique_ptr<drm_core::AtomicState> state) override;

	private:
		// Keeps the framebuffers of oldPlaneStates alive until the new ones are scanned out.
		async::detached _dispatch(std::unique_ptr<drm_core::AtomicState> state,
				std::vector<std::shared_ptr<drm_core::PlaneState>> oldPlaneStates);

		GfxDevice *_device;
	};

	struct Plane : drm_core::Plane {
		Plane(GfxDevice *device, int id, PlaneType type);

		int scanoutId();

	private:
		int _scanoutId;
	};

	struct BufferObject final : drm_core::BufferObject, std::enable_shared_from_this<BufferObject> {
		// buf must be allocated by GfxDevice::allocateBacking(size).
		BufferObject(
		    GfxDevice *device, uint32_t id, arch::dma_buffer buf, size_t size,
		    uint32_t width, uint32_t height, bool is3D
		)
		: drm_core::BufferObject{width, height},
		  _device{device},
		  _resourceId{id},
		  _is3D{is3D},
		  _size{size},
		  dmaObject_{std::move(buf)} {
			assert(dmaObject_.size() >= _size);
		};

		// A blob resource, which has no guest backing.
		BufferObject(GfxDevice *device, uint32_t id, size_t size, uint32_t blobMem)
		: drm_core::BufferObject{0, 0},
		  _device{device},
		  _resourceId{id},
		  _is3D{true},
		  _size{size},
		  _blobMem{blobMem} { }

		~BufferObject();

		std::shared_ptr<drm_core::BufferObject> sharedBufferObject() override;
		size_t getSize() override;
		std::pair<helix::BorrowedDescriptor, uint64_t> getMemory() override;

		// Creates the 2D host resource of a dumb buffer and attaches its backing.
		static async::detached initHw2d(std::shared_ptr<BufferObject> self);
		// Marks the host resource as created (see wait()).
		void markCreated();
		// Waits until the host resource has been created.
		async::result<void> wait();

		uint32_t resourceId();
		bool is3D();
		// VIRTGPU_BLOB_MEM_* of blob resources, 0 otherwise.
		uint32_t blobMem();
		arch::dma_buffer_view backing();
		// Makes the host-visible memory at offset of the host-visible region the memory of the BO.
		void setHostMapping(uint64_t offset, helix::UniqueDescriptor slice);

	private:
		GfxDevice *_device;
		uint32_t _resourceId;
		bool _is3D;
		size_t _size;
		uint32_t _blobMem = 0;
		arch::dma_buffer dmaObject_;
		// Offset within the host-visible region and the slice of the region that this BO maps.
		std::optional<uint64_t> _hostOffset;
		helix::UniqueDescriptor _hostSlice;
		async::oneshot_event _jump;
	};

	// A File together with its host 3D context (created lazily).
	struct File final : drm_core::File {
		File(std::shared_ptr<GfxDevice> device)
		: drm_core::File{device}, device{device.get()} { }

		~File() override;

		GfxDevice *device;
		// Protects context creation and attachment of resources.
		async::mutex mutex;
		// Host context ID, 0 if the context has not been created yet.
		uint32_t contextId = 0;
		// Resources that are attached to the context.
		std::unordered_set<uint32_t> attachedResources;
		// Number of rings (VIRTGPU_CONTEXT_PARAM_NUM_RINGS) and the fence context of ring 0;
		// ring i uses fence context ringFenceContext + i.
		uint32_t numRings = 0;
		uint64_t ringFenceContext = 0;
	};

	struct CapsetInfo {
		uint32_t id;
		uint32_t maxVersion;
		uint32_t maxSize;
	};

	struct Connector : drm_core::Connector {
		Connector(GfxDevice *device);
	};

	struct Encoder : drm_core::Encoder {
		Encoder(GfxDevice *device);
	};

	struct Crtc final : drm_core::Crtc {
		Crtc(GfxDevice *device, int id, std::shared_ptr<Plane> plane);

		drm_core::Plane *primaryPlane() override;
		int scanoutId();
		// cursorPlane

	private:
		GfxDevice *_device;
		int _scanoutId;
		std::shared_ptr<Plane> _primaryPlane;
	};

	struct FrameBuffer final : drm_core::FrameBuffer {
		FrameBuffer(GfxDevice *device, std::shared_ptr<GfxDevice::BufferObject> bo);

		GfxDevice::BufferObject *getBufferObject();
		void notifyDirty() override;
		uint32_t getWidth() override;
		uint32_t getHeight() override;
		uint64_t getModifier() override {
			return DRM_FORMAT_MOD_LINEAR;
		}
		async::detached _xferAndFlush();

	private:
		std::shared_ptr<GfxDevice::BufferObject> _bo;
		GfxDevice *_device;
	};

	GfxDevice(std::unique_ptr<virtio_core::Transport> transport);

	arch::contiguous_pool &dmaPool() const {
		return _transport->memoryPool_;
	}

	arch::dma_space &dmaSpace() const {
		return _transport->dmaSpace_;
	}

	async::result<std::unique_ptr<drm_core::Configuration>> initialize();

	// Allocates page-aligned backing memory for a BufferObject of the given size.
	arch::dma_buffer allocateBacking(size_t size);

	// Allocates memory for ControlCommand::payload.
	arch::dma_buffer allocatePayload(size_t size);

	// Posts a command to the control queue. The device processes commands in the order in which
	// they are posted. Fenced commands are only completed after the host executed them.
	// Returns once the command is posted, use ControlCommand::completed to wait for completion.
	async::result<std::expected<void, CommandError>>
	postCommand(std::shared_ptr<ControlCommand> cmd, bool fenced = false);
	// Posts a command and waits for its completion. Returns the response type.
	async::result<std::expected<uint32_t, CommandError>>
	executeCommand(std::shared_ptr<ControlCommand> cmd, bool fenced = false);

	smarter::shared_ptr<drm_core::File> createFile(std::shared_ptr<drm_core::Device>) override;
	uint64_t fdPersonality() override;
	async::result<void> driverIoctl(drm_core::File &file, uint32_t id,
			helix_ng::RecvInlineResult msg, helix::UniqueLane conversation) override;
	std::unique_ptr<drm_core::Configuration> createConfiguration() override;
	std::pair<std::shared_ptr<drm_core::BufferObject>, uint32_t> createDumb(uint32_t width,
			uint32_t height, uint32_t bpp) override;
	std::expected<std::shared_ptr<drm_core::FrameBuffer>, managarm::fs::Errors>
			createFrameBuffer(std::shared_ptr<drm_core::BufferObject> bo,
			uint32_t width, uint32_t height, uint32_t format, uint32_t pitch, uint64_t mod [[maybe_unused]]) override;

	//returns major, minor, patchlvl
	std::tuple<int, int, int> driverVersion() override;
	//returns name, desc, date
	std::tuple<std::string, std::string, std::string> driverInfo() override;

private:
	// Implementation of the virtgpu DRM uAPI (see virgl.cpp).
	struct HandleVirtgpuIoctl;
	async::result<managarm::fs::Errors> _ioctlResourceCreate(File &file,
			managarm::fs::DrmVirtgpuResourceCreateRequest &req,
			managarm::fs::DrmVirtgpuResourceCreateReply &resp);
	async::result<std::expected<managarm::fs::Errors, DispatchError>> _ioctlExecbuffer(File &file,
			managarm::fs::DrmVirtgpuExecbufferRequest &req, managarm::fs::DrmVirtgpuExecbufferReply &resp,
			helix::BorrowedDescriptor conversation);
	async::result<managarm::fs::Errors> _ioctlTransfer(File &file,
			managarm::fs::DrmVirtgpuTransferRequest &req);
	async::result<managarm::fs::Errors> _ioctlContextInit(File &file,
			managarm::fs::DrmVirtgpuContextInitRequest &req, helix::BorrowedDescriptor conversation);
	async::result<managarm::fs::Errors> _ioctlResourceCreateBlob(File &file,
			managarm::fs::DrmVirtgpuResourceCreateBlobRequest &req,
			managarm::fs::DrmVirtgpuResourceCreateBlobReply &resp, helix::BorrowedDescriptor conversation);
	// Maps a blob resource into the host-visible region.
	async::result<managarm::fs::Errors> _mapBlob(BufferObject *bo);

	async::result<void> _queryCapsets();
	async::result<const std::vector<char> *> _getCapset(const CapsetInfo &info, uint32_t version);
	// Creates the host context of a File that does not have one yet.
	async::result<bool> _createContext(File &file, uint32_t contextInit);
	async::result<bool> _ensureContext(File &file);
	async::result<bool> _attachResources(File &file,
			const std::vector<std::shared_ptr<BufferObject>> &bos);
	// Destroys the host resource and frees its backing once the host is done with it.
	async::detached _releaseResource(uint32_t resourceId, arch::dma_buffer backing);
	// Unmaps a blob resource (if hostOffset is set) and destroys it.
	async::detached _releaseBlob(uint32_t resourceId, std::optional<uint64_t> hostOffset, size_t size);
	// Posts a fenced command and adds its fence to the BOs. Returns nullptr if posting failed.
	// fenceContext must be _fenceContext or, for commands on a ring, the ring's fence context.
	async::result<std::shared_ptr<drm_core::Fence>> _postFenced(std::shared_ptr<ControlCommand> cmd,
			std::vector<std::shared_ptr<BufferObject>> bos, const char *what, uint64_t fenceContext);

	std::shared_ptr<Crtc> _theCrtcs[16];
	std::shared_ptr<Encoder> _theEncoders[16];
	std::shared_ptr<Plane> _thePlanes[16];
	std::shared_ptr<Connector> _activeConnectors[16];

	std::unique_ptr<virtio_core::Transport> _transport;
	std::unique_ptr<BackingPool> _backingPool;
	virtio_core::Queue *_controlQ;
	virtio_core::Queue *_cursorQ;
	bool _claimedDevice;
	// Commits suspend between their commands, so without this, a later commit could overtake them.
	async::mutex _commitMutex;
	// Resource IDs are never reused (File::attachedResources relies on this).
	uint32_t _nextResourceId = 1;

	// Makes assigning fence IDs and posting atomic, such that fence IDs are posted in increasing order.
	// Nothing suspends while it is held (like Linux' ctrlq.qlock).
	std::mutex _postMutex;
	uint64_t _lastFenceId = 0;
	// Fences of commands on the control queue, which the host processes in order.
	uint64_t _fenceContext = drm_core::allocateFenceContext(1);

	bool _virgl3D = false;
	bool _hasContextInit = false;
	bool _hasResourceBlob = false;
	// The region into which blob resources are mapped (nullptr if there is none) and its allocator.
	const virtio_core::SharedMemoryRegion *_hostVisibleRegion = nullptr;
	std::optional<range_allocator> _hostVisibleAllocator;
	std::vector<CapsetInfo> _capsets;
	// Maps (capset ID, version) to the capset data.
	std::map<std::pair<uint32_t, uint32_t>, std::vector<char>> _capsetCache;
	id_allocator<uint32_t> _contextIdAllocator;
};
