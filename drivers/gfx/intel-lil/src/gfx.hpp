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

#include "address-space.hpp"
#include "exec-queue.hpp"
#include "guc-channel.hpp"
#include "page-fault.hpp"
#include "page-tables.hpp"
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
	static constexpr uint64_t gtVaBase = 0x8000'0000;
	static constexpr unsigned int gtVaOrder = 30;
	// Linux: xe/abi/guc_scheduler_abi.h, GUC_ID_MAX, which counts the IDs.
	static constexpr uint16_t maxQueueId = 65534;

	protocols::hw::Device _hwDevice;
	// The GPU address space of the GTT. Without an aperture, buffers for scanout get the first 2 GiB.
	range_allocator _vramAllocator;
	// The addresses of the buffers that the GuC and the engines access through the GTT. The GuC
	// reaches neither the lowest 8 MiB nor anything from 0xFEE00000 on.
	range_allocator gtVaAllocator_{gtVaOrder, 12, gtVaBase};
	LilGpu *_gpu;
	uint16_t _pchDevId;
	helix::UniqueDescriptor apertureHandle_;
	arch::dma_realm _dmaRealm;
	arch::contiguous_pool _pool{&_dmaRealm, {.addressBits = 64}};

	arch::dma_buffer gttScratch_;
	// The address that unused GTT entries point to.
	uintptr_t gttScratchPhys_ = 0;

	// Memory that the GuC and the engines access through the GTT.
	struct GttBuffer {
		helix::UniqueDescriptor memory;
		arch::imported_dma_buffer pages;
		GpuAddr address = 0;
	};

	// The flags are those of helAllocateMemory(). The buffer can be used right away, or once lil has
	// loaded the GuC.
	async::result<GttBuffer> allocateGttBuffer(size_t size, uint32_t flags, uint8_t patIndex);
	async::result<void> freeGttBuffer(GttBuffer buffer);
	// Makes the GuC and the engines use the current entries of the GTT; false if that fails.
	async::result<bool> invalidateGtt();
	// Lets the GuC invalidate the TLB: what to invalidate, and the range if that has one.
	async::result<bool> invalidateTlb(uint32_t what, std::span<const uint32_t> range);
	// Makes the engines use the current entries for a part of an address space.
	async::result<bool> invalidateAddressSpace(uint32_t id, uint64_t start, uint64_t end);

	// Starts the GuC, without which the GPU can only be used for the display.
	async::result<void> startGt();
	// Routes the interrupts of the GuC and of the engines to the driver; false if the GPU
	// cannot raise any.
	async::result<bool> setupInterrupts();
	async::detached handleInterrupts(helix::UniqueDescriptor irq);
	// Handles what one of the two gtInterrupts registers reports.
	void handleGtInterrupts(unsigned int bank);
	// Lets the GuC control the frequency of the GT; false if it does not.
	async::result<bool> startFrequencyControl();
	// Logs the frequency of the GT and what the GuC does about it.
	async::result<void> logFrequency();
	// Handles an event of the GuC; false if it makes no sense.
	bool handleGucEvent(uint32_t action, std::span<const uint32_t> data);
	// Tells the GuC that the driver does not resolve a page fault.
	async::detached handlePageFault(PageFault fault);
	// Turns on features of the GuC that improve its scheduling.
	async::result<void> enableGucFeatures();
	// Marks the GT as unusable, lets all jobs fail and logs its state.
	void failGt();
	async::detached abandonGt();
	// Logs what the GuC has logged.
	void dumpGucLog();

	// A queue and the memory of its context.
	struct QueueAllocation {
		QueueAllocation(
		    GttBuffer buffer,
		    GucChannel &channel,
		    uint16_t id,
		    EngineContext context,
		    QueuePriority priority
		)
		: buffer{std::move(buffer)}, queue{channel, id, std::move(context), priority} {}

		GttBuffer buffer;
		ExecQueue queue;

		// What watchQueues() has seen last: the first pending job, for how long the engine had
		// executed the context then and when it saw the job for the first time, and how often in a
		// row nothing has changed.
		uint32_t watchedJob = 0;
		uint64_t watchedRuntime = 0;
		uint64_t firstRuntime = 0;
		unsigned int numStalls = 0;
	};

	struct QueueOptions {
		LilEngine engine = LIL_ENGINE_RENDER;
		std::optional<ContextAddressSpace> addressSpace;
		QueuePriority priority = QueuePriority::normal;
		bool disableStateCachePerfFix = false;
	};

	// Creates a queue, whose context is a copy of the default context if there is one already. Null
	// if the GT fails.
	async::result<std::shared_ptr<QueueAllocation>>
	createQueue(QueueOptions options);
	async::result<void> destroyQueue(std::shared_ptr<QueueAllocation> allocation);
	async::detached banQueue(std::shared_ptr<QueueAllocation> allocation);
	// Bans the queues of clients whose jobs do not get done.
	async::detached watchQueues();
	async::result<void> checkQueues();
	// For how long the engine has executed the context of the queue; nothing if the queue has no
	// pending jobs anymore or the GT does not wake up.
	async::result<std::optional<uint64_t>> runtimeOf(const ExecQueue &queue);
	// Executes a batch and waits until it is done; false if it does not get done.
	async::result<bool> executeBatch(ExecQueue &queue, uint32_t batch);
	// Lets the engine save the state that new contexts start with; false if it does not.
	async::result<bool> recordDefaultContext(LilEngine engine);
	// Executes the first batch in a new context, and stores the image of that as the default context.
	async::result<bool>
	saveContext(LilEngine engine, uint32_t setupBatch, uint32_t emptyBatch);

	// What follows is for the clients that use the engines. Their interface is that of Linux's xe
	// driver.

	struct HandleXeIoctl;

	// An address space and its default queue of changes.
	struct ClientAddressSpace {
		ClientAddressSpace(GfxDevice *device, std::unique_ptr<AddressSpace> space);
		ClientAddressSpace(const ClientAddressSpace &) = delete;
		ClientAddressSpace &operator=(const ClientAddressSpace &) = delete;
		~ClientAddressSpace();

		GfxDevice *device;
		std::unique_ptr<AddressSpace> space;
		std::shared_ptr<WorkQueue> binds;
		// Whether the client has destroyed it, although a queue may still use it.
		bool closed = false;
	};

	struct ClientQueue {
		std::shared_ptr<ClientAddressSpace> addressSpace;
		std::shared_ptr<WorkQueue> work;
		// Null if the queue only changes the address space.
		std::shared_ptr<QueueAllocation> allocation;
	};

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
	bool offersEngines() const { return _gpu->guc_firmware; }

	// Null if there are too many already.
	async::result<std::shared_ptr<ClientAddressSpace>> createAddressSpace(bool scratchPages);
	// Creates the address space itself, which does not have to be for a client.
	async::result<std::unique_ptr<AddressSpace>> makeAddressSpace(bool scratchPages);
	async::detached destroyAddressSpace(std::unique_ptr<AddressSpace> space);
	// Destroys the queue. Jobs that are not done yet are aborted.
	async::detached retireClientQueue(std::shared_ptr<ClientQueue> queue);

	// Whether the engines can be used.
	bool gtUsable_ = false;

	// The buffers of the GuC, which it may access from startGt() on.
	GttBuffer gucFirmware_;
	GttBuffer gucAds_;
	GttBuffer gucLog_;
	GttBuffer gucFaultQueues_;
	// The table that describes the GPU to its drivers in userspace.
	GttBuffer hwconfig_;
	size_t hwconfigSize_ = 0;
	LilGtInfo gtInfo_{};
	// The version of the GuC's interface for submitting jobs: major, minor and patch.
	std::array<uint8_t, 3> submissionVersion_{};
	GttBuffer gucRequests_;
	GttBuffer gucResponses_;
	// What the GuC shares about its control of the frequency.
	GttBuffer frequencyData_;

	arch::mem_space regs_;
	std::optional<GucChannel> gucChannel_;
	uint32_t lastInvalidation_ = 0;
	// Memory that the GuC and the engines may still access, although it is not used anymore.
	std::vector<GttBuffer> leakedBuffers_;

	struct EngineState {
		// The status page of the engine itself.
		GttBuffer status;
		// The size of the image of a context.
		size_t contextSize = 0;
		// Where the GuC expects the default context in gucAds_.
		size_t defaultContextOffset = 0;
		// The image of the default context, empty until recordDefaultContext().
		std::vector<std::byte> defaultContext;
	};
	// By LilEngine.
	std::array<EngineState, LIL_NUM_ENGINES> engines_;

	id_allocator<uint16_t> queueIds_{0, maxQueueId};
	// By the ID.
	std::map<uint16_t, std::shared_ptr<QueueAllocation>> queues_;
	// Raised when a client has submitted a job.
	async::recurring_event jobSubmitted_;
	// The address space of the last page fault that was logged, and when that was.
	uint32_t loggedFaultSpace_ = 0;
	uint64_t loggedFaultTime_ = 0;
	// How often in a row the GT did not wake up for runtimeOf().
	unsigned int numClockFailures_ = 0;

	// Linux: xe_device_types.h, XE_MAX_ASID. Kernel contexts use 0.
	id_allocator<uint32_t> addressSpaceIds_{1, (1 << 20) - 1};
	PageTablePool pageTablePool_{_dmaRealm, dmaSpace_};
	// How many address spaces and queues of clients there are, and how much memory their buffers
	// have, in bytes.
	size_t numAddressSpaces_ = 0;
	size_t numClientQueues_ = 0;
	size_t clientMemory_ = 0;
	size_t maxClientMemory_ = 0;
	// The changes of address spaces that wait in queues, and how many tables they may need.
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
		// What a buffer for the engines contains.
		std::span<std::byte> bytes() const;
		// Where the memory of a part of the buffer is for the GPU.
		std::vector<MemoryRun> memoryRuns(uint64_t offset, uint64_t size) const;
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

	// Prepares clearMetadata(); false if the GT fails.
	async::result<bool> setupMetadataClears();
	// Clears the metadata of compression that earlier users of the buffer's memory have left, which
	// must happen before a client can access it; false if the GT fails.
	async::result<bool> clearMetadata(std::shared_ptr<BufferObject> bo);

	struct MetadataClears {
		// Held during a clear, as there is only one batch and one range of addresses.
		async::mutex mutex;
		std::unique_ptr<AddressSpace> addressSpace;
		std::shared_ptr<BufferObject> batch;
		std::shared_ptr<QueueAllocation> queue;
	} metadataClears_;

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
