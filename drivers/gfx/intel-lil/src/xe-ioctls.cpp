#include <algorithm>
#include <array>
#include <cstring>
#include <expected>
#include <optional>
#include <print>
#include <span>
#include <time.h>
#include <utility>
#include <vector>

#include <core/dispatch.hpp>
#include <core/process-data.hpp>
#include <frg/mutex.hpp>
#include <helix/clock.hpp>
#include <protocols/posix/data.hpp>

// gfx.hpp includes libdrm's drm.h, which must come before Linux's xe_drm.h.
#include "gfx.hpp"

#include <drm/xe_drm.h>

// The interface to clients is that of Linux v7.3, drivers/gpu/drm/xe, and so are the checks of
// their requests: xe_query.c, xe_bo.c, xe_vm.c, xe_exec_queue.c, xe_exec.c and xe_sync.c.

namespace {

using managarm::fs::Errors;

// These are newer than the xe_drm.h of Managarm's linux-headers.
//
// DRM_XE_QUERY_CONFIG_FLAG_HAS_NO_COMPRESSION_HINT
constexpr uint64_t configNoCompressionHint = 1u << 3;
// DRM_XE_QUERY_CONFIG_FLAG_HAS_DISABLE_STATE_CACHE_PERF_FIX
constexpr uint64_t configDisableStateCachePerfFix = 1u << 4;
// DRM_XE_EXEC_QUEUE_SET_DISABLE_STATE_CACHE_PERF_FIX
constexpr uint32_t setDisableStateCachePerfFix = 6;
// DRM_XE_GEM_CREATE_FLAG_NO_COMPRESSION
constexpr uint32_t createNoCompression = 1u << 3;
// DRM_XE_VM_BIND_FLAG_CHECK_PXP
constexpr uint32_t bindCheckPxp = 1u << 4;
// DRM_XE_MAX_SYNCS
constexpr size_t maxSyncs = 1024;

constexpr uint64_t pageMask = PageTables::pageSize - 1;

constexpr size_t maxQuerySize = 0x10000;
constexpr size_t maxBinds = 0x1000;
// Of all clients.
constexpr size_t maxPendingBinds = 0x40000;
// What a page table takes, with the driver's copy of it.
constexpr uint64_t pageTableCost = 0x3000;
constexpr size_t maxProperties = 16;
constexpr size_t maxInstances = 64;
// Linux only limits the memory. A queue takes 64 KiB of the GTT's address range for the GT.
constexpr size_t maxQueues = 4096;
constexpr size_t maxAddressSpaces = 4096;

// The only memory region.
constexpr uint32_t systemMemory = 0;

// Linux: xe_exec_queue_types.h, enum xe_exec_queue_priority
constexpr uint64_t normalPriority = 1;
constexpr uint64_t highPriority = 2;

// The PAT indices that clients can use, see lil's src/panther_lake/gt-caching.hpp.
constexpr uint32_t patBits(auto... indices) { return ((1u << indices) | ...); }
constexpr uint32_t reservedPats = patBits(17, 18, 19);
// Accesses that compress memory.
constexpr uint32_t compressedPats = patBits(9, 10, 11, 12, 14, 15, 16, 21, 25, 29);
// Accesses that snoop the CPU's caches.
constexpr uint32_t coherentPats = patBits(1, 2, 4, 5, 7, 16, 22, 23, 26, 27, 30, 31);

constexpr bool containsPat(uint32_t pats, uint16_t index) { return pats >> index & 1; }

template <typename T>
std::span<std::byte> writableBytes(std::vector<T> &elements) {
	return std::as_writable_bytes(std::span{elements});
}

// Receives buffers of exactly these sizes; false if the client sends others. If the request is not
// going to be accepted, the buffers are empty, which fails the transfers on both sides but keeps
// the conversation in sync.
async::result<bool>
receiveBuffer(helix::BorrowedDescriptor conversation, std::span<std::byte> buffer) {
	auto [receive] = co_await helix_ng::exchangeMsgs(
	    conversation, helix_ng::recvBuffer(buffer.data(), buffer.size())
	);
	co_return !receive.error() && receive.actualLength() == buffer.size();
}

async::result<bool> receiveBuffers(
    helix::BorrowedDescriptor conversation, std::span<std::byte> first, std::span<std::byte> second
) {
	auto [receiveFirst, receiveSecond] = co_await helix_ng::exchangeMsgs(
	    conversation,
	    helix_ng::recvBuffer(first.data(), first.size()),
	    helix_ng::recvBuffer(second.data(), second.size())
	);
	co_return !receiveFirst.error() && receiveFirst.actualLength() == first.size()
	    && !receiveSecond.error() && receiveSecond.actualLength() == second.size();
}

template <typename Reply>
async::result<std::expected<void, DispatchError>>
sendReply(helix::BorrowedDescriptor conversation, Reply &reply) {
	auto [send] = co_await helix_ng::exchangeMsgs(
	    conversation, helix_ng::sendBragiHeadOnly(reply, frg::stl_allocator{})
	);
	FRG_CO_TRY(checkClientIpc(send.error()));
	co_return {};
}

struct Syncs {
	std::vector<std::shared_ptr<drm_core::Fence>> waitFor;
	std::optional<Job::Write> userFence;
	std::vector<std::pair<std::shared_ptr<drm_core::Syncobj>, uint64_t>> signals;

	void signalWith(const std::shared_ptr<drm_core::Fence> &fence) {
		for (auto &[syncobj, point] : signals)
			syncobj->submit(point, {fence});
	}
};

// Linux: xe_sync_entry_parse()
std::expected<Syncs, Errors>
parseSyncs(drm_core::File &file, std::span<const drm_xe_sync> entries, bool allowUserFence) {
	Syncs syncs;
	for (const auto &entry : entries) {
		if (entry.extensions || entry.flags & ~DRM_XE_SYNC_FLAG_SIGNAL)
			return std::unexpected{Errors::ILLEGAL_ARGUMENT};
		const bool signal = entry.flags & DRM_XE_SYNC_FLAG_SIGNAL;

		if (entry.type == DRM_XE_SYNC_TYPE_USER_FENCE) {
			if (!allowUserFence || !signal)
				return std::unexpected{Errors::NOT_SUPPORTED};
			if (syncs.userFence || entry.addr % sizeof(uint64_t))
				return std::unexpected{Errors::ILLEGAL_ARGUMENT};
			syncs.userFence = {.address = entry.addr, .value = entry.timeline_value};
			continue;
		}

		uint64_t point = 0;
		if (entry.type == DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ) {
			point = entry.timeline_value;
			if (!point)
				return std::unexpected{Errors::ILLEGAL_ARGUMENT};
		} else if (entry.type != DRM_XE_SYNC_TYPE_SYNCOBJ) {
			return std::unexpected{Errors::ILLEGAL_ARGUMENT};
		}
		if (entry.addr >> 32)
			return std::unexpected{Errors::ILLEGAL_ARGUMENT};
		auto syncobj = file.resolveSyncobjHandle(entry.handle);
		if (!syncobj)
			return std::unexpected{Errors::FILE_NOT_FOUND};

		if (signal) {
			syncs.signals.emplace_back(std::move(syncobj), point);
			continue;
		}
		auto fences = syncobj->findFences(point);
		if (!fences)
			return std::unexpected{Errors::ILLEGAL_ARGUMENT};
		syncs.waitFor.insert(syncs.waitFor.end(), fences->begin(), fences->end());
	}
	return syncs;
}

template <typename T>
std::shared_ptr<T> find(const std::map<uint32_t, std::shared_ptr<T>> &objects, uint32_t id) {
	auto it = objects.find(id);
	return it == objects.end() ? nullptr : it->second;
}

// Loads what the client passes to a query, unless it only asks for the size of the result.
template <typename T>
Errors loadParameters(T &object, std::span<const std::byte> parameters) {
	if (parameters.empty())
		return Errors::SUCCESS;
	if (parameters.size() != sizeof(T))
		return Errors::ILLEGAL_ARGUMENT;
	memcpy(&object, parameters.data(), sizeof(T));
	return Errors::SUCCESS;
}

// Linux: xe_gt_types.h, XE_MAX_DSS_FUSE_REGS
constexpr size_t numDssMasks = 4;

std::array<uint32_t, numDssMasks> dssMask(const uint32_t (&masks)[LIL_NUM_DSS_MASKS]) {
	std::array<uint32_t, numDssMasks> padded{};
	std::ranges::copy(masks, padded.begin());
	return padded;
}

template <typename T>
void append(std::vector<std::byte> &data, const T &object) {
	auto bytes = std::as_bytes(std::span{&object, 1});
	data.insert(data.end(), bytes.begin(), bytes.end());
}

// The engines that clients can use. There is one of each class. Linux: xe_hw_engine_types.h, enum
// xe_hw_engine_id, for the order
constexpr std::pair<uint16_t, LilEngine> clientEngines[] = {
    {DRM_XE_ENGINE_CLASS_RENDER, LIL_ENGINE_RENDER},
    {DRM_XE_ENGINE_CLASS_COPY, LIL_ENGINE_COPY0},
};

std::optional<LilEngine> findEngine(const drm_xe_engine_class_instance &instance) {
	if (instance.engine_instance || instance.gt_id)
		return std::nullopt;
	for (auto [engineClass, engine] : clientEngines) {
		if (instance.engine_class == engineClass)
			return engine;
	}
	return std::nullopt;
}

} // namespace

// ----------------------------------------------------------------
// Address spaces and queues of clients.
// ----------------------------------------------------------------

GfxDevice::ClientAddressSpace::ClientAddressSpace(
    GfxDevice *device, std::unique_ptr<AddressSpace> space
)
: device{device},
  space{std::move(space)},
  binds{std::make_shared<WorkQueue>(drm_core::allocateFenceContext(1))} {}

GfxDevice::ClientAddressSpace::~ClientAddressSpace() {
	device->destroyAddressSpace(std::move(space));
}

async::result<std::shared_ptr<GfxDevice::ClientAddressSpace>>
GfxDevice::createAddressSpace(bool scratchPages) {
	if (numAddressSpaces_ >= maxAddressSpaces)
		co_return nullptr;
	numAddressSpaces_++;

	auto space = co_await makeAddressSpace(scratchPages);
	co_return std::make_shared<ClientAddressSpace>(this, std::move(space));
}

async::result<std::unique_ptr<AddressSpace>> GfxDevice::makeAddressSpace(bool scratchPages) {
	co_return co_await AddressSpace::create(
	    addressSpaceIds_.allocate(),
	    pageTablePool_,
	    {
	        .memoryRuns = [](
	                          drm_core::BufferObject &bo, uint64_t offset, uint64_t size
	                      ) { return static_cast<BufferObject &>(bo).memoryRuns(offset, size); },
	        .invalidate = [this](
	                          uint32_t id, uint64_t start, uint64_t end
	                      ) { return invalidateAddressSpace(id, start, end); },
	        .leak = [this](
	                    auto buffers
	                ) { std::ranges::move(buffers, std::back_inserter(leakedClientBuffers_)); },
	    },
	    scratchPages
	);
}

async::result<std::shared_ptr<GfxDevice::BufferObject>> GfxDevice::createEngineBuffer(
    size_t size, bool cached, const std::shared_ptr<ClientAddressSpace> &addressSpace
) {
	// The buffer gives this back.
	clientMemory_ += size;

	HelHandle memoryHandle;
	HEL_CHECK(helAllocateMemory(
	    core::getProcessHierarchy(),
	    size,
	    cached ? 0 : kHelAllocWriteCombine,
	    nullptr,
	    &memoryHandle
	));
	helix::UniqueDescriptor memory{memoryHandle};
	auto pages = _dmaRealm.importMemory(helix::BorrowedDescriptor{memory}, 0, size);
	co_await dmaSpace_.ensure_mapped(pages.view());

	co_return createBufferObject<BufferObject>(
	    this, std::move(pages), std::move(memory), size, cached, addressSpace
	);
}

async::detached GfxDevice::destroyAddressSpace(std::unique_ptr<AddressSpace> space) {
	if (!co_await space->destroy())
		co_return;
	addressSpaceIds_.free(space->id());
	numAddressSpaces_--;
	// The next address space with that ID is another one.
	if (loggedFaultSpace_ == space->id())
		loggedFaultSpace_ = 0;
}

async::detached GfxDevice::retireClientQueue(std::shared_ptr<ClientQueue> queue) {
	// Linux: xe_exec_queue_kill()
	if (queue->allocation)
		co_await queue->allocation->queue.ban();
	co_await queue->work->drain();
	if (queue->allocation)
		co_await destroyQueue(std::move(queue->allocation));
	numClientQueues_--;
}

GfxDevice::File::File(std::shared_ptr<GfxDevice> device)
: drm_core::File{device},
  device{device.get()} {}

GfxDevice::File::~File() {
	for (auto &[id, queue] : queues)
		device->retireClientQueue(std::move(queue));
}

smarter::shared_ptr<drm_core::File> GfxDevice::createFile(std::shared_ptr<drm_core::Device>) {
	return smarter::make_shared<File>(shared_from_this());
}

uint64_t GfxDevice::fdPersonality() {
	return offersEngines() ? posix::fdPersonalityDrmXe : posix::fdPersonalityDefault;
}

// ----------------------------------------------------------------
// ioctls.
// ----------------------------------------------------------------

struct GfxDevice::HandleXeIoctl {
	template <typename T>
	using Result = async::result<std::expected<T, Errors>>;

	// Every ioctl fails once the GT has failed, as in Linux.
	GfxDevice *self;

	template <typename Request>
	async::result<std::expected<void, DispatchError>>
	operator()(Request &&req, helix::BorrowedDescriptor conversation, bragi::preamble, File *file) {
		co_return co_await handle(req, conversation, *file);
	}

private:
	// ------------------------------------------------------------
	// Queries.
	// ------------------------------------------------------------

	async::result<std::expected<void, DispatchError>> handle(
	    managarm::fs::DrmXeDeviceQueryRequest &req, helix::BorrowedDescriptor conversation, File &
	) {
		managarm::fs::DrmXeDeviceQueryReply reply;
		bool acceptable = self->gtUsable_ && req.size() <= maxQuerySize;
		std::vector<std::byte> parameters(acceptable ? req.size() : 0);
		bool received = co_await receiveBuffer(conversation, parameters);

		std::vector<std::byte> data;
		if (!self->gtUsable_) {
			reply.set_error(Errors::CANCELED);
		} else if (auto result = co_await query(req.query(), parameters); !result) {
			reply.set_error(result.error());
		} else if (req.size() && (!received || req.size() != result->size())) {
			reply.set_error(Errors::ILLEGAL_ARGUMENT);
		} else {
			reply.set_error(Errors::SUCCESS);
			reply.set_size(result->size());
			if (req.size())
				data = std::move(*result);
		}

		auto [sendHead, sendData] = co_await helix_ng::exchangeMsgs(
		    conversation,
		    helix_ng::sendBragiHeadOnly(reply, frg::stl_allocator{}),
		    helix_ng::sendBuffer(data.data(), data.size())
		);
		FRG_CO_TRY(checkClientIpc(sendHead.error()));
		FRG_CO_TRY(checkClientIpc(sendData.error()));
		co_return {};
	}

	// The parameters are empty if the client only asks for the size of the result.
	Result<std::vector<std::byte>> query(uint32_t type, std::span<const std::byte> parameters) {
		std::vector<std::byte> data;
		switch (type) {
			case DRM_XE_DEVICE_QUERY_ENGINES: {
				append(data, drm_xe_query_engines{.num_engines = std::size(clientEngines)});
				for (auto [engineClass, _] : clientEngines) {
					drm_xe_engine engine{};
					engine.instance.engine_class = engineClass;
					append(data, engine);
				}
				co_return data;
			}
			case DRM_XE_DEVICE_QUERY_MEM_REGIONS: {
				append(data, drm_xe_query_mem_regions{.num_mem_regions = 1});
				drm_xe_mem_region region{};
				region.mem_class = DRM_XE_MEM_REGION_CLASS_SYSMEM;
				region.instance = systemMemory;
				region.min_page_size = PageTables::pageSize;
				region.total_size = self->maxClientMemory_;
				region.used = self->clientMemory_;
				append(data, region);
				co_return data;
			}
			case DRM_XE_DEVICE_QUERY_CONFIG: {
				std::array<uint64_t, DRM_XE_QUERY_CONFIG_MAX_EXEC_QUEUE_PRIORITY + 1> info{};
				info[DRM_XE_QUERY_CONFIG_REV_AND_DEVICE_ID] =
				    self->pciDevice_ | uint32_t{self->pciRevision_} << 16;
				info[DRM_XE_QUERY_CONFIG_FLAGS] =
				    configNoCompressionHint | configDisableStateCachePerfFix;
				info[DRM_XE_QUERY_CONFIG_MIN_ALIGNMENT] = PageTables::pageSize;
				info[DRM_XE_QUERY_CONFIG_VA_BITS] = PageTables::addressBits;
				info[DRM_XE_QUERY_CONFIG_MAX_EXEC_QUEUE_PRIORITY] = normalPriority;
				append(data, drm_xe_query_config{.num_params = info.size()});
				append(data, info);
				co_return data;
			}
			case DRM_XE_DEVICE_QUERY_GT_LIST: {
				append(data, drm_xe_query_gt_list{.num_gt = 1});
				drm_xe_gt gt{};
				gt.type = DRM_XE_QUERY_GT_TYPE_MAIN;
				gt.reference_clock = self->gtInfo_.timestamp_frequency;
				gt.near_mem_regions = 1u << systemMemory;
				gt.ip_ver_major = self->gtInfo_.ip_major;
				gt.ip_ver_minor = self->gtInfo_.ip_minor;
				gt.ip_ver_rev = self->gtInfo_.ip_revision;
				append(data, gt);
				co_return data;
			}
			case DRM_XE_DEVICE_QUERY_HWCONFIG: {
				auto table = static_cast<const std::byte *>(self->hwconfig_.pages.view().data());
				data.assign(table, table + self->hwconfigSize_);
				co_return data;
			}
			case DRM_XE_DEVICE_QUERY_GT_TOPOLOGY: {
				auto appendMask = [&](uint16_t type, const auto &mask) {
					append(
					    data, drm_xe_query_topology_mask{.type = type, .num_bytes = sizeof(mask)}
					);
					append(data, mask);
				};
				const auto &gt = self->gtInfo_;
				appendMask(DRM_XE_TOPO_DSS_GEOMETRY, dssMask(gt.geometry_dss));
				appendMask(DRM_XE_TOPO_DSS_COMPUTE, dssMask(gt.compute_dss));
				appendMask(DRM_XE_TOPO_L3_BANK, gt.l3_banks);
				// Linux pads this one as well.
				appendMask(DRM_XE_TOPO_SIMD16_EU_PER_DSS, uint64_t{gt.eus_per_dss});
				co_return data;
			}
			case DRM_XE_DEVICE_QUERY_ENGINE_CYCLES:
				co_return co_await queryEngineCycles(parameters);
			case DRM_XE_DEVICE_QUERY_UC_FW_VERSION:
				co_return queryFirmwareVersion(parameters);
			default:
				co_return std::unexpected{Errors::ILLEGAL_ARGUMENT};
		}
	}

	// Linux: xe_query.c, query_engine_cycles()
	Result<std::vector<std::byte>> queryEngineCycles(std::span<const std::byte> parameters) {
		drm_xe_query_engine_cycles cycles{};
		if (auto e = loadParameters(cycles, parameters); e != Errors::SUCCESS)
			co_return std::unexpected{e};

		if (!parameters.empty()) {
			auto engine = findEngine(cycles.eci);
			// TODO: Support CLOCK_REALTIME, CLOCK_BOOTTIME and CLOCK_TAI.
			if (!engine
			    || (cycles.clockid != CLOCK_MONOTONIC && cycles.clockid != CLOCK_MONOTONIC_RAW))
				co_return std::unexpected{Errors::ILLEGAL_ARGUMENT};

			co_await self->lilMutex_.async_lock();
			frg::unique_lock lilLock{frg::adopt_lock, self->lilMutex_};
			LilEngineClocks clocks;
			cycles.cpu_timestamp = helix::getClock();
			if (!self->_gpu->engine_clocks(self->_gpu, *engine, &clocks))
				co_return std::unexpected{Errors::IO_ERROR};
			cycles.cpu_delta = helix::getClock() - cycles.cpu_timestamp;
			cycles.engine_cycles = clocks.timestamp;
			cycles.width = 64;
		}
		std::vector<std::byte> data;
		append(data, cycles);
		co_return data;
	}

	// Linux: xe_query.c, query_uc_fw_version()
	std::expected<std::vector<std::byte>, Errors>
	queryFirmwareVersion(std::span<const std::byte> parameters) {
		drm_xe_query_uc_fw_version version{};
		if (auto e = loadParameters(version, parameters); e != Errors::SUCCESS)
			return std::unexpected{e};
		if (version.pad || version.pad2 || version.reserved)
			return std::unexpected{Errors::ILLEGAL_ARGUMENT};
		if (version.uc_type == XE_QUERY_UC_TYPE_HUC)
			return std::unexpected{Errors::NO_BACKING_DEVICE};
		if (version.uc_type != XE_QUERY_UC_TYPE_GUC_SUBMISSION)
			return std::unexpected{Errors::ILLEGAL_ARGUMENT};

		version.branch_ver = 0;
		version.major_ver = self->submissionVersion_[0];
		version.minor_ver = self->submissionVersion_[1];
		version.patch_ver = self->submissionVersion_[2];
		std::vector<std::byte> data;
		append(data, version);
		return data;
	}

	// ------------------------------------------------------------
	// Buffers.
	// ------------------------------------------------------------

	async::result<std::expected<void, DispatchError>> handle(
	    managarm::fs::DrmXeGemCreateRequest &req, helix::BorrowedDescriptor conversation, File &file
	) {
		// The only property is for protected content.
		bool received = co_await receiveBuffer(conversation, {});
		managarm::fs::DrmXeGemCreateReply reply;
		auto handle = received && !req.num_properties() ? co_await createBuffer(file, req)
		                                                : std::unexpected{Errors::ILLEGAL_ARGUMENT};
		reply.set_error(handle ? Errors::SUCCESS : handle.error());
		reply.set_handle(handle.value_or(0));
		co_return co_await sendReply(conversation, reply);
	}

	Result<uint32_t> createBuffer(File &file, managarm::fs::DrmXeGemCreateRequest &req) {
		constexpr uint32_t supportedFlags = DRM_XE_GEM_CREATE_FLAG_DEFER_BACKING
		                                    | DRM_XE_GEM_CREATE_FLAG_SCANOUT | createNoCompression;

		if (!self->gtUsable_)
			co_return std::unexpected{Errors::CANCELED};
		const bool cached = req.cpu_caching() == DRM_XE_GEM_CPU_CACHING_WB;
		if (!cached && req.cpu_caching() != DRM_XE_GEM_CPU_CACHING_WC)
			co_return std::unexpected{Errors::ILLEGAL_ARGUMENT};
		// The display engine does not snoop the caches.
		if (cached && req.flags() & DRM_XE_GEM_CREATE_FLAG_SCANOUT)
			co_return std::unexpected{Errors::ILLEGAL_ARGUMENT};
		if (req.flags() & ~supportedFlags || req.placement() != 1u << systemMemory || !req.size()
		    || req.size() & pageMask)
			co_return std::unexpected{Errors::ILLEGAL_ARGUMENT};

		std::shared_ptr<ClientAddressSpace> addressSpace;
		if (req.vm_id()) {
			addressSpace = find(file.addressSpaces, req.vm_id());
			if (!addressSpace)
				co_return std::unexpected{Errors::FILE_NOT_FOUND};
		}

		if (req.size() > self->maxClientMemory_ - self->clientMemory_)
			co_return std::unexpected{Errors::NO_MEMORY};
		auto bo = co_await self->createEngineBuffer(req.size(), cached, addressSpace);
		// Linux: xe_bo.c, xe_bo_needs_ccs_pages()
		if (!(req.flags() & createNoCompression)) {
			if (self->gtInfo_.compression && !co_await self->clearMetadata(bo))
				co_return std::unexpected{Errors::CANCELED};
			bo->allowCompression();
		}
		co_return file.createHandle(std::move(bo));
	}

	async::result<std::expected<void, DispatchError>> handle(
	    managarm::fs::DrmXeGemMmapOffsetRequest &req,
	    helix::BorrowedDescriptor conversation,
	    File &file
	) {
		managarm::fs::DrmXeGemMmapOffsetReply reply;
		if (!self->gtUsable_) {
			reply.set_error(Errors::CANCELED);
		} else if (req.flags()) {
			reply.set_error(Errors::ILLEGAL_ARGUMENT);
		} else if (auto bo = resolveBuffer(file, req.handle()); !bo) {
			reply.set_error(Errors::FILE_NOT_FOUND);
		} else if (auto offset = co_await self->mapBufferObject(bo, file.mappingSpace())) {
			reply.set_error(Errors::SUCCESS);
			reply.set_offset(*offset);
		} else {
			reply.set_error(Errors::NO_MEMORY);
		}
		co_return co_await sendReply(conversation, reply);
	}

	static std::shared_ptr<BufferObject> resolveBuffer(File &file, uint32_t handle) {
		auto bo = file.resolveHandle(handle);
		if (!bo)
			return nullptr;
		return std::static_pointer_cast<BufferObject>(bo->sharedBufferObject());
	}

	// ------------------------------------------------------------
	// Address spaces.
	// ------------------------------------------------------------

	async::result<std::expected<void, DispatchError>> handle(
	    managarm::fs::DrmXeVmCreateRequest &req, helix::BorrowedDescriptor conversation, File &file
	) {
		managarm::fs::DrmXeVmCreateReply reply;
		if (!self->gtUsable_) {
			reply.set_error(Errors::CANCELED);
		} else if (req.flags() & ~DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE) {
			reply.set_error(Errors::ILLEGAL_ARGUMENT);
		} else if (auto addressSpace = co_await self->createAddressSpace(
		               req.flags() & DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE
		           );
		           !addressSpace) {
			reply.set_error(Errors::NO_MEMORY);
		} else {
			auto id = file.addressSpaceIds.allocate();
			file.addressSpaces.emplace(id, std::move(addressSpace));
			reply.set_error(Errors::SUCCESS);
			reply.set_vm_id(id);
		}
		co_return co_await sendReply(conversation, reply);
	}

	async::result<std::expected<void, DispatchError>> handle(
	    managarm::fs::DrmXeVmDestroyRequest &req, helix::BorrowedDescriptor conversation, File &file
	) {
		managarm::fs::DrmXeVmDestroyReply reply;
		if (!self->gtUsable_) {
			reply.set_error(Errors::CANCELED);
		} else if (auto it = file.addressSpaces.find(req.vm_id()); it == file.addressSpaces.end()) {
			reply.set_error(Errors::FILE_NOT_FOUND);
		} else {
			it->second->closed = true;
			file.addressSpaces.erase(it);
			file.addressSpaceIds.free(req.vm_id());
			reply.set_error(Errors::SUCCESS);
		}
		co_return co_await sendReply(conversation, reply);
	}

	async::result<std::expected<void, DispatchError>> handle(
	    managarm::fs::DrmXeVmBindRequest &req, helix::BorrowedDescriptor conversation, File &file
	) {
		bool acceptable =
		    self->gtUsable_ && req.num_binds() <= maxBinds && req.num_syncs() <= maxSyncs;
		std::vector<drm_xe_vm_bind_op> binds(acceptable ? req.num_binds() : 0);
		std::vector<drm_xe_sync> syncs(acceptable ? req.num_syncs() : 0);
		bool received =
		    co_await receiveBuffers(conversation, writableBytes(binds), writableBytes(syncs));

		managarm::fs::DrmXeVmBindReply reply;
		if (!self->gtUsable_)
			reply.set_error(Errors::CANCELED);
		else if (req.num_binds() > maxBinds)
			// ANV tries again with fewer ones.
			reply.set_error(Errors::NO_MEMORY);
		else if (!acceptable || !received)
			reply.set_error(Errors::ILLEGAL_ARGUMENT);
		else
			reply.set_error(co_await bind(file, req, binds, syncs));
		co_return co_await sendReply(conversation, reply);
	}

	async::result<Errors> bind(
	    File &file,
	    managarm::fs::DrmXeVmBindRequest &req,
	    std::span<const drm_xe_vm_bind_op> binds,
	    std::span<const drm_xe_sync> entries
	) {
		auto addressSpace = find(file.addressSpaces, req.vm_id());
		if (!addressSpace)
			co_return Errors::ILLEGAL_ARGUMENT;
		auto work = addressSpace->binds;
		if (req.exec_queue_id()) {
			auto queue = find(file.queues, req.exec_queue_id());
			if (!queue)
				co_return Errors::FILE_NOT_FOUND;
			if (queue->allocation || queue->addressSpace != addressSpace)
				co_return Errors::ILLEGAL_ARGUMENT;
			work = queue->work;
		}
		co_await work->waitForSpace();

		std::vector<BindOperation> operations;
		uint64_t numTables = 0;
		for (const auto &bind : binds) {
			auto operation = parseBind(file, addressSpace, bind);
			if (!operation)
				co_return operation.error();
			if (bind.op == DRM_XE_VM_BIND_OP_MAP)
				numTables +=
				    PageTables::maxTablesFor(bind.range, bind.flags & DRM_XE_VM_BIND_FLAG_NULL);
			operations.push_back(std::move(*operation));
		}
		// TODO: Support user fences, which are in the memory of the client here.
		auto syncs = parseSyncs(file, entries, false);
		if (!syncs)
			co_return syncs.error();

		if (operations.empty()) {
			syncs->signalWith(work->pushMarker(std::move(syncs->waitFor)));
			co_return Errors::SUCCESS;
		}

		// Page tables count as memory of clients, too. Unbinding always works, as it frees memory
		// in the end.
		auto tablesAfter = self->pageTablePool_.numUsed() + self->numPendingTables_ + numTables;
		if (self->numPendingBinds_ + operations.size() > maxPendingBinds
		    || (numTables
		        && self->clientMemory_ + tablesAfter * pageTableCost > self->maxClientMemory_))
			co_return Errors::NO_MEMORY;
		self->numPendingBinds_ += operations.size();
		self->numPendingTables_ += numTables;

		auto apply = [self = self, addressSpace, numTables, operations = std::move(operations)](
		                 WorkQueue::Fence fence
		             ) mutable -> async::result<void> {
			const auto numBinds = operations.size();
			co_await addressSpace->space->bind(std::move(operations));
			self->numPendingBinds_ -= numBinds;
			self->numPendingTables_ -= numTables;
			fence->signal();
		};
		syncs->signalWith(work->push(std::move(syncs->waitFor), std::move(apply)));
		co_return Errors::SUCCESS;
	}

	// Linux: vm_bind_ioctl_check_args() and xe_vm_bind_ioctl_validate_bo()
	static std::expected<BindOperation, Errors> parseBind(
	    File &file,
	    const std::shared_ptr<ClientAddressSpace> &addressSpace,
	    const drm_xe_vm_bind_op &bind
	) {
		constexpr uint32_t supportedFlags =
		    DRM_XE_VM_BIND_FLAG_READONLY | DRM_XE_VM_BIND_FLAG_IMMEDIATE | DRM_XE_VM_BIND_FLAG_NULL
		    | DRM_XE_VM_BIND_FLAG_DUMPABLE | bindCheckPxp;
		const auto invalid = std::unexpected{Errors::ILLEGAL_ARGUMENT};

		const bool null = bind.flags & DRM_XE_VM_BIND_FLAG_NULL;
		if (bind.extensions || bind.flags & ~supportedFlags || bind.pat_index >= 32
		    || containsPat(reservedPats, bind.pat_index)
		    || (null && bind.op != DRM_XE_VM_BIND_OP_MAP))
			return invalid;

		if (bind.op == DRM_XE_VM_BIND_OP_UNMAP_ALL) {
			if (bind.addr || bind.range || !bind.obj)
				return invalid;
			auto bo = resolveBuffer(file, bind.obj);
			if (!bo)
				return std::unexpected{Errors::FILE_NOT_FOUND};
			return UnbindBuffer{.bo = std::move(bo)};
		}

		if (bind.addr & pageMask || bind.range & pageMask || !bind.range
		    || bind.range > AddressSpace::size || bind.addr > AddressSpace::size - bind.range)
			return invalid;
		if (bind.op == DRM_XE_VM_BIND_OP_UNMAP) {
			if (bind.obj)
				return invalid;
			return Unbind{.address = bind.addr, .size = bind.range};
		}
		if (bind.op != DRM_XE_VM_BIND_OP_MAP)
			return std::unexpected{Errors::NOT_SUPPORTED};
		if (null) {
			if (bind.obj || bind.obj_offset)
				return invalid;
			return BindNull{.address = bind.addr, .size = bind.range};
		}

		if (!bind.obj)
			return invalid;
		auto bo = resolveBuffer(file, bind.obj);
		if (!bo)
			return std::unexpected{Errors::FILE_NOT_FOUND};
		if (bind.obj_offset & pageMask || bind.range > bo->getSize()
		    || bind.obj_offset > bo->getSize() - bind.range || !bo->canBindTo(addressSpace))
			return invalid;
		if (bo->isCached() && !containsPat(coherentPats, bind.pat_index))
			return invalid;
		if (containsPat(compressedPats, bind.pat_index) && !bo->canBeCompressed())
			return invalid;
		return BindMemory{
		    .address = bind.addr,
		    .size = bind.range,
		    .bo = bo,
		    .offset = bind.obj_offset,
		    .attributes = {
		        .patIndex = static_cast<uint8_t>(bind.pat_index),
		        .writable = !(bind.flags & DRM_XE_VM_BIND_FLAG_READONLY),
		    },
		};
	}

	// ------------------------------------------------------------
	// Queues.
	// ------------------------------------------------------------

	async::result<std::expected<void, DispatchError>> handle(
	    managarm::fs::DrmXeExecQueueCreateRequest &req,
	    helix::BorrowedDescriptor conversation,
	    File &file
	) {
		const auto numInstances = uint64_t{req.width()} * req.num_placements();
		bool acceptable = self->gtUsable_ && numInstances <= maxInstances
		                  && req.num_properties() <= maxProperties;
		std::vector<drm_xe_engine_class_instance> instances(acceptable ? numInstances : 0);
		std::vector<drm_xe_ext_set_property> properties(acceptable ? req.num_properties() : 0);
		bool received = co_await receiveBuffers(
		    conversation, writableBytes(instances), writableBytes(properties)
		);

		managarm::fs::DrmXeExecQueueCreateReply reply;
		std::expected<uint32_t, Errors> id = std::unexpected{Errors::ILLEGAL_ARGUMENT};
		if (!self->gtUsable_)
			id = std::unexpected{Errors::CANCELED};
		else if (acceptable && received)
			id = co_await createQueue(file, req, instances, properties);
		reply.set_error(id ? Errors::SUCCESS : id.error());
		reply.set_exec_queue_id(id.value_or(0));
		co_return co_await sendReply(conversation, reply);
	}

	Result<uint32_t> createQueue(
	    File &file,
	    managarm::fs::DrmXeExecQueueCreateRequest &req,
	    std::span<const drm_xe_engine_class_instance> instances,
	    std::span<const drm_xe_ext_set_property> properties
	) {
		// There is one engine of each class, so that the client cannot choose between several.
		if (req.flags() || instances.size() != 1 || instances[0].engine_instance
		    || instances[0].gt_id)
			co_return std::unexpected{Errors::ILLEGAL_ARGUMENT};
		const bool binds = instances[0].engine_class == DRM_XE_ENGINE_CLASS_VM_BIND;
		auto engine = findEngine(instances[0]);
		if (!binds && !engine)
			co_return std::unexpected{Errors::ILLEGAL_ARGUMENT};
		QueueOptions options;
		if (engine)
			options.engine = *engine;
		for (const auto &p : properties) {
			if (p.base.name != DRM_XE_EXEC_QUEUE_EXTENSION_SET_PROPERTY)
				co_return std::unexpected{Errors::ILLEGAL_ARGUMENT};
			switch (p.property) {
				case DRM_XE_EXEC_QUEUE_SET_PROPERTY_PRIORITY:
					if (p.value > highPriority)
						co_return std::unexpected{Errors::ILLEGAL_ARGUMENT};
					if (p.value > normalPriority)
						co_return std::unexpected{Errors::INSUFFICIENT_PERMISSIONS};
					options.priority =
					    p.value == normalPriority ? QueuePriority::normal : QueuePriority::low;
					break;
				case setDisableStateCachePerfFix:
					if (engine != LIL_ENGINE_RENDER)
						co_return std::unexpected{Errors::NOT_SUPPORTED};
					options.disableStateCachePerfFix |= p.value != 0;
					break;
				default:
					co_return std::unexpected{Errors::ILLEGAL_ARGUMENT};
			}
		}
		auto addressSpace = find(file.addressSpaces, req.vm_id());
		if (!addressSpace)
			co_return std::unexpected{Errors::FILE_NOT_FOUND};
		if (self->numClientQueues_ >= maxQueues)
			co_return std::unexpected{Errors::NO_MEMORY};

		self->numClientQueues_++;
		auto queue = std::make_shared<ClientQueue>();
		queue->addressSpace = addressSpace;
		if (binds) {
			queue->work = std::make_shared<WorkQueue>(drm_core::allocateFenceContext(1));
		} else {
			options.addressSpace = addressSpace->space->forContext();
			queue->allocation = co_await self->createQueue(options);
			if (!queue->allocation)
				co_return std::unexpected{Errors::CANCELED};
			queue->work = std::make_shared<WorkQueue>(queue->allocation->queue.fenceContext());
		}
		auto id = file.queueIds.allocate();
		file.queues.emplace(id, std::move(queue));
		co_return id;
	}

	async::result<std::expected<void, DispatchError>> handle(
	    managarm::fs::DrmXeExecQueueDestroyRequest &req,
	    helix::BorrowedDescriptor conversation,
	    File &file
	) {
		managarm::fs::DrmXeExecQueueDestroyReply reply;
		if (!self->gtUsable_) {
			reply.set_error(Errors::CANCELED);
		} else if (auto it = file.queues.find(req.exec_queue_id()); it == file.queues.end()) {
			reply.set_error(Errors::FILE_NOT_FOUND);
		} else {
			self->retireClientQueue(std::move(it->second));
			file.queues.erase(it);
			file.queueIds.free(req.exec_queue_id());
			reply.set_error(Errors::SUCCESS);
		}
		co_return co_await sendReply(conversation, reply);
	}

	async::result<std::expected<void, DispatchError>> handle(
	    managarm::fs::DrmXeExecQueueGetPropertyRequest &req,
	    helix::BorrowedDescriptor conversation,
	    File &file
	) {
		managarm::fs::DrmXeExecQueueGetPropertyReply reply;
		if (!self->gtUsable_) {
			reply.set_error(Errors::CANCELED);
		} else if (auto queue = find(file.queues, req.exec_queue_id()); !queue) {
			reply.set_error(Errors::FILE_NOT_FOUND);
		} else if (req.property() != DRM_XE_EXEC_QUEUE_GET_PROPERTY_BAN) {
			reply.set_error(Errors::ILLEGAL_ARGUMENT);
		} else {
			reply.set_error(Errors::SUCCESS);
			reply.set_value(queue->allocation && queue->allocation->queue.banned());
		}
		co_return co_await sendReply(conversation, reply);
	}

	async::result<std::expected<void, DispatchError>> handle(
	    managarm::fs::DrmXeExecRequest &req, helix::BorrowedDescriptor conversation, File &file
	) {
		bool acceptable = self->gtUsable_ && req.num_syncs() <= maxSyncs;
		std::vector<drm_xe_sync> syncs(acceptable ? req.num_syncs() : 0);
		bool received = co_await receiveBuffer(conversation, writableBytes(syncs));

		managarm::fs::DrmXeExecReply reply;
		if (!self->gtUsable_)
			reply.set_error(Errors::CANCELED);
		else if (!acceptable || !received)
			reply.set_error(Errors::ILLEGAL_ARGUMENT);
		else
			reply.set_error(co_await execute(file, req, syncs));
		co_return co_await sendReply(conversation, reply);
	}

	async::result<Errors>
	execute(File &file, managarm::fs::DrmXeExecRequest &req, std::span<const drm_xe_sync> entries) {
		auto queue = find(file.queues, req.exec_queue_id());
		if (!queue)
			co_return Errors::FILE_NOT_FOUND;
		if (!queue->allocation || req.num_batch_buffer() > 1)
			co_return Errors::ILLEGAL_ARGUMENT;
		auto allocation = queue->allocation;
		co_await queue->work->waitForSpace();

		if (allocation->queue.banned() || allocation->queue.failed()
		    || (req.num_batch_buffer() && queue->addressSpace->closed))
			co_return Errors::CANCELED;
		auto syncs = parseSyncs(file, entries, req.num_batch_buffer());
		if (!syncs)
			co_return syncs.error();

		// Without a batch, clients wait until the queue is idle.
		if (!req.num_batch_buffer()) {
			syncs->signalWith(queue->work->pushMarker(std::move(syncs->waitFor)));
			co_return Errors::SUCCESS;
		}
		Job job{.batch = req.address(), .finalWrite = syncs->userFence};
		auto submit =
		    [self = self, allocation, job](WorkQueue::Fence fence) -> async::result<void> {
			co_await allocation->queue.submit(job, std::move(fence));
			self->jobSubmitted_.raise();
		};
		syncs->signalWith(queue->work->push(std::move(syncs->waitFor), std::move(submit)));
		co_return Errors::SUCCESS;
	}
};

async::result<void> GfxDevice::driverIoctl(
    drm_core::File &file,
    uint32_t id,
    helix_ng::RecvInlineResult msg,
    helix::UniqueLane conversation
) {
	if (!offersEngines()) {
		co_await drm_core::Device::driverIoctl(file, id, std::move(msg), std::move(conversation));
		co_return;
	}

	HandleXeIoctl visitor{this};
	(void)co_await dispatchRequest<
	    managarm::fs::DrmXeDeviceQueryRequest,
	    managarm::fs::DrmXeGemCreateRequest,
	    managarm::fs::DrmXeGemMmapOffsetRequest,
	    managarm::fs::DrmXeVmCreateRequest,
	    managarm::fs::DrmXeVmDestroyRequest,
	    managarm::fs::DrmXeVmBindRequest,
	    managarm::fs::DrmXeExecQueueCreateRequest,
	    managarm::fs::DrmXeExecQueueDestroyRequest,
	    managarm::fs::DrmXeExecQueueGetPropertyRequest,
	    managarm::fs::DrmXeExecRequest>(
	    conversation, std::move(msg), visitor, &static_cast<File &>(file)
	);
}
