#pragma once

#include <array>
#include <expected>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <variant>
#include <vector>

#include <arch/dma_pool.hpp>
#include <async/mutex.hpp>
#include <async/recurring-event.hpp>
#include <core/drm/core.hpp>
#include <core/id-allocator.hpp>
#include <protocols/hw/client.hpp>

#include <lil/intel.h>

#include "lil-wq.hpp"
#include "work-queue.hpp"

// The PAT indices of GTT entries, see lil's vmem_map(). The display engine does not snoop the CPU's
// caches, so scanout is uncached.
inline constexpr uint8_t patCoherent = 2;
inline constexpr uint8_t patUncached = 3;

const char *lilErrorName(LilError err);

struct GfxDevice final : drm_core::Device, std::enable_shared_from_this<GfxDevice> {
	std::unique_ptr<drm_core::Configuration> createConfiguration() override;
	std::pair<std::shared_ptr<drm_core::BufferObject>, uint32_t> createDumb(uint32_t width,
			uint32_t height, uint32_t bpp) override;
	std::expected<std::shared_ptr<drm_core::FrameBuffer>, managarm::fs::Errors>
			createFrameBuffer(std::shared_ptr<drm_core::BufferObject> bo,
			uint32_t width, uint32_t height, uint32_t format, uint32_t pitch, uint64_t modifier) override;

	//returns major, minor, patchlvl
	std::tuple<int, int, int> driverVersion() override;
	//returns name, desc, date
	std::tuple<std::string, std::string, std::string> driverInfo() override;

	smarter::shared_ptr<drm_core::File> createFile(std::shared_ptr<drm_core::Device> self) override;
	uint64_t fdPersonality() override;
	async::result<void> driverIoctl(drm_core::File &file, uint32_t id,
			helix_ng::RecvInlineResult msg, helix::UniqueLane conversation) override;

private:
	protocols::hw::Device _hwDevice;
	// The GPU address space of the GTT. Without an aperture, buffers for scanout get the first 2 GiB,
	// as lil uses what follows.
	range_allocator _vramAllocator;
	LilGpu *_gpu;
	uint16_t _pchDevId;
	helix::UniqueDescriptor apertureHandle_;
	arch::dma_realm _dmaRealm;
	arch::contiguous_pool _pool{&_dmaRealm, {.addressBits = 64}};

	arch::dma_buffer gttScratch_;
	// The address that unused GTT entries point to.
	uintptr_t gttScratchPhys_ = 0;

	// Memory that lil uses for the GT, for page tables or for the context of a queue.
	struct GtMemory {
		helix::UniqueDescriptor memory;
		arch::imported_dma_buffer pages;
		std::vector<LilDmaRun> runs;

		LilMemory forLil() const;
	};

	// The flags are those of helAllocateMemory().
	async::result<GtMemory> allocateGtMemory(size_t size, uint32_t flags);
	std::vector<LilDmaRun> dmaRunsOf(arch::dma_buffer_view view);
	// Gives lil memory for at least that many page tables.
	async::result<void> addPageTables(size_t count);

	// Lets lil start the GT, without which the GPU can only be used for the display.
	async::result<void> startGt();
	async::detached handleInterrupts(helix::UniqueDescriptor irq);

	// What follows is for the clients that use the engines. Their interface is that of Linux's xe
	// driver.

	struct HandleXeIoctl;

	// An address space and its default queue of changes.
	struct ClientAddressSpace {
		ClientAddressSpace(GfxDevice *device, LilVm *vm);
		ClientAddressSpace(const ClientAddressSpace &) = delete;
		ClientAddressSpace &operator=(const ClientAddressSpace &) = delete;
		~ClientAddressSpace();

		GfxDevice *device;
		LilVm *vm;
		std::shared_ptr<WorkQueue> binds;
		// Whether the client has destroyed it, although a queue may still use it.
		bool closed = false;
	};

	struct ClientQueue {
		std::shared_ptr<ClientAddressSpace> addressSpace;
		std::shared_ptr<WorkQueue> work;
		// Null if the queue only changes the address space.
		LilQueue *queue = nullptr;
		GtMemory context{};
		// Raised when a job is done.
		async::recurring_event jobDone{};
	};

	struct BindOperation;

	struct File final : drm_core::File {
		File(std::shared_ptr<GfxDevice> device);
		~File() override;

		GfxDevice *device;
		// By the IDs that the client knows. Those of queues and of address spaces are independent.
		std::map<uint32_t, std::shared_ptr<ClientAddressSpace>> addressSpaces;
		std::map<uint32_t, std::shared_ptr<ClientQueue>> queues;
		id_allocator<uint32_t> addressSpaceIds;
		id_allocator<uint32_t> queueIds;
	};

	// Whether the GPU has engines that clients can use, unless the GT fails.
	bool offersEngines() const { return _gpu->gt_functions; }

	// Null if there are too many already.
	async::result<std::shared_ptr<ClientAddressSpace>> createAddressSpace(bool scratchPages);
	async::detached destroyAddressSpace(LilVm *vm);
	// Applies the operations, and signals the fence afterwards.
	async::result<void> bind(LilVm *vm, std::vector<BindOperation> operations, WorkQueue::Fence fence);
	// Submits the job once lil takes it. The fence signals when it is done or aborted.
	async::result<void>
	submit(std::shared_ptr<ClientQueue> queue, LilJob job, WorkQueue::Fence fence);
	// Destroys the queue. Jobs that are not done yet are aborted.
	async::detached retireClientQueue(std::shared_ptr<ClientQueue> queue);

	// Whether the engines can be used.
	bool gtUsable_ = false;
	// Notices with the first operation that the GT has failed, as lil reports it later than that.
	LilError checkGt(LilError status) {
		if (status == LIL_GT_FAILED)
			gtUsable_ = false;
		return status;
	}

	LilWq gtWq_;
	LilGt *gt_ = nullptr;
	LilGtInfo gtInfo_{};
	// What lil and the engines use from startGt() on.
	GtMemory gtMemory_;
	GtMemory gtFaultQueues_;
	std::vector<GtMemory> pageTables_;
	// How much memory the context of a queue takes, by the LilEngine.
	std::array<size_t, LIL_NUM_ENGINES> contextSizes_{};
	// The contexts of queues that the engines may still access, as the GT has failed.
	std::vector<GtMemory> leakedContexts_;

	// How many address spaces and queues of clients there are, and how much memory their buffers
	// have, in bytes.
	size_t numAddressSpaces_ = 0;
	size_t numClientQueues_ = 0;
	size_t clientMemory_ = 0;
	size_t maxClientMemory_ = 0;
	// The changes of address spaces that wait in queues, and how many page tables they may need.
	size_t numPendingBinds_ = 0;
	uint64_t numPendingTables_ = 0;
	// Buffers that the GPU may still access, although they are not bound anymore.
	std::vector<std::shared_ptr<drm_core::BufferObject>> leakedClientBuffers_;

	uint16_t pciDevice_ = 0;
	uint8_t pciRevision_ = 0;

public:
	struct BufferObject final : drm_core::BufferObject, std::enable_shared_from_this<BufferObject> {
		// The pages of a buffer come from the DMA pool on GPUs with an aperture, through which
		// clients map them; on GPUs without one, they are a memory object of their own, which
		// clients map directly.
		using Pages = std::variant<arch::dma_buffer, arch::imported_dma_buffer>;

		BufferObject(
		    GfxDevice *device,
		    GpuAddr gpu_addr,
		    Pages pages,
		    helix::UniqueDescriptor memory,
		    uint32_t width,
		    uint32_t height,
		    size_t size
		);
		// Creates a buffer for the engines, which is not mapped in the GTT yet. If there is an address
		// space, the buffer can only be bound to that one.
		BufferObject(
		    GfxDevice *device,
		    arch::imported_dma_buffer pages,
		    helix::UniqueDescriptor memory,
		    size_t size,
		    bool cached,
		    const std::shared_ptr<ClientAddressSpace> &addressSpace
		);
		~BufferObject() override;

		std::shared_ptr<drm_core::BufferObject> sharedBufferObject() override;
		size_t getSize() override;
		std::pair<helix::BorrowedDescriptor, uint64_t> getMemory() override;

		// Maps the buffer in the GTT, unless it is mapped already; an error if it cannot be scanned
		// out.
		std::expected<void, managarm::fs::Errors> mapForScanout();
		GpuAddr getAddress();
		// Whether the CPU's caches may have contents of the buffer.
		bool isCached() const { return cached_; }
		bool canBindTo(const std::shared_ptr<ClientAddressSpace> &addressSpace) const;
		// Whether clients may access the buffer in ways that compress it. This is only safe once
		// its metadata is cleared, or if there is none.
		bool canBeCompressed() const { return canBeCompressed_; }
		void allowCompression() { canBeCompressed_ = true; }
		// Where the memory of a part of the buffer is for the GPU.
		std::vector<LilDmaRun> memoryRuns(uint64_t offset, uint64_t size) const;
		// Makes the CPU's writes to the buffer visible to the display engine.
		void flushForScanout();
	private:
		void mapIntoGtt(GpuAddr address);

		GfxDevice *_device;
		std::optional<GpuAddr> _gpuAddr;
		size_t _size;
		bool cached_;
		// Whether the buffer is for the engines, and counts as memory of clients.
		bool forEngines_ = false;
		bool isPrivate_ = false;
		bool canBeCompressed_ = false;
		std::weak_ptr<ClientAddressSpace> addressSpace_;
		// What clients map: a slice of the aperture, or the memory object of pages_.
		helix::UniqueDescriptor memory_;
		Pages pages_;
	};

	struct FrameBuffer final : drm_core::FrameBuffer {
		FrameBuffer(GfxDevice *device, std::shared_ptr<GfxDevice::BufferObject> bo,
				uint32_t width, uint32_t height, uint32_t pitch);

		void notifyDirty() override;
		uint32_t getWidth() override;
		uint32_t getHeight() override;
		uint64_t getModifier() override;

		GfxDevice::BufferObject *getBufferObject();
		uint32_t getPitch() { return _pitch; }
	private:
		std::shared_ptr<GfxDevice::BufferObject> _bo;
		uint32_t _width;
		uint32_t _height;
		uint32_t _pitch;
	};

	struct Connector : drm_core::Connector {
		Connector(GfxDevice *device, LilConnector *lil);

		// Reads from lil whether a display is connected, its modes and its size.
		void refresh();
		async::result<void> probe() override;

		// The mode of the last refresh() with the timings of drm_mode; lil's mode carries more than
		// the timings in the DRM mode, such as sync polarities.
		std::optional<LilModeInfo> lilModeOf(const drm_mode_modeinfo &drm_mode);

		LilConnector *_lil;
	private:
		GfxDevice *_device;
		std::vector<LilModeInfo> lilModes_;
		std::vector<drm_core::Encoder *> _encoders;
	};

	struct Encoder : drm_core::Encoder {
		Encoder(GfxDevice *device);
	};

	struct Plane : drm_core::Plane {
		Plane(GfxDevice *device, PlaneType type, LilPlane *lil);

		LilPlane *_lil;
	};

	struct Crtc final : drm_core::Crtc {
		Crtc(GfxDevice *device, LilCrtc *lil, Plane *primaryPlane);

		drm_core::Plane *primaryPlane() override;

		LilCrtc *_lil;

		// Commits that touch the CRTC apply one after the other, each once the previous one's flips
		// have taken effect.
		async::mutex commitMutex_;
	private:
		GfxDevice *_device;
		Plane *_primaryPlane;
	};

	struct Configuration : drm_core::Configuration {
		Configuration(GfxDevice *device)
		: _device(device) { };
		~Configuration() override;

		bool capture(std::vector<drm_core::Assignment> assignment, std::unique_ptr<drm_core::AtomicState> &state) override;
		void dispose() override;
		void commit(std::unique_ptr<drm_core::AtomicState> state) override;

	private:
		async::detached _doCommit(std::unique_ptr<drm_core::AtomicState> state);

		GfxDevice *_device;
		// Cleared on destruction: a commit outlives its configuration unless a client waits for it.
		std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
	};

private:
	// Creates a buffer for the engines, see BufferObject. It counts as memory of clients.
	async::result<std::shared_ptr<BufferObject>> createEngineBuffer(
	    size_t size, bool cached, const std::shared_ptr<ClientAddressSpace> &addressSpace
	);

	// Clears the metadata of compression that earlier users of the buffer's memory have left, which
	// must happen before a client can access it; false if the GT fails.
	async::result<bool> clearMetadata(std::shared_ptr<BufferObject> bo);

	// The connector that the CRTC drives.
	Connector *connectorOf(LilCrtc *crtc);

	// Whether the commit changes the CRTC, its plane or its connector.
	bool touchesCrtc(drm_core::AtomicState &state, Crtc *crtc);

	// Held by probes and commits while they call into lil, which is not reentrant although its
	// sleeps dispatch other coroutines. Taken after the mutexes of the CRTCs.
	async::mutex lilMutex_;

	std::vector<std::shared_ptr<Plane>> planes_;
	std::vector<std::shared_ptr<Crtc>> crtcs_;
	std::vector<std::shared_ptr<Connector>> connectors_;
	std::vector<std::shared_ptr<Encoder>> encoders_;

	helix::UniqueDescriptor dmaSpaceHandle_;
	arch::dma_space dmaSpace_;

public:
	GfxDevice(
	    protocols::hw::Device hw_device,
	    uint16_t pch_devid,
	    bool iommuActive,
	    helix::UniqueDescriptor dmaSpace
	);

	async::result<std::unique_ptr<drm_core::Configuration>> initialize();
};

template<>
struct std::formatter<LilTranscoder> : std::formatter<string_view> {
	auto format(const LilTranscoder& t, std::format_context& ctx) const {
		std::string temp;

		switch(t) {
			case TRANSCODER_A: temp = "TRANS_A"; break;
			case TRANSCODER_B: temp = "TRANS_B"; break;
			case TRANSCODER_C: temp = "TRANS_C"; break;
			case TRANSCODER_EDP: temp = "TRANS_EDP"; break;
			default: temp = "TRANS_INVALID"; break;
		}

		return std::formatter<string_view>::format(temp, ctx);
	}
};

template<>
struct std::formatter<GfxDevice::Crtc *> : std::formatter<string_view> {
	auto format(const GfxDevice::Crtc *crtc, std::format_context& ctx) const {
		std::string temp;
		std::format_to(std::back_inserter(temp), "Crtc(Transcoder={}, Pipe={}, planes={})",
			crtc->_lil->transcoder, crtc->_lil->pipe_id, crtc->_lil->num_planes);

		return std::formatter<string_view>::format(temp, ctx);
	}
};
