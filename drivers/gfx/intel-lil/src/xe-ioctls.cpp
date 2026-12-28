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

constexpr uint64_t pageSize = 0x1000;
constexpr uint64_t pageMask = pageSize - 1;
// Of an address space.
constexpr unsigned int addressBits = 48;
constexpr uint64_t addressSpaceSize = uint64_t{1} << addressBits;

constexpr size_t maxQuerySize = 0x10000;
constexpr size_t maxBinds = 0x1000;
// Of all clients.
constexpr size_t maxPendingBinds = 0x40000;
// What a page table takes, with lil's copy of it.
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
	// The address and the value.
	std::optional<std::pair<uint64_t, uint64_t>> userFence;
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
			syncs.userFence = {entry.addr, entry.timeline_value};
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

GfxDevice::ClientAddressSpace::ClientAddressSpace(GfxDevice *device, LilVm *vm)
: device{device},
  vm{vm},
  binds{std::make_shared<WorkQueue>(drm_core::allocateFenceContext(1))} {}

GfxDevice::ClientAddressSpace::~ClientAddressSpace() { device->destroyAddressSpace(vm); }

async::result<std::shared_ptr<GfxDevice::ClientAddressSpace>>
GfxDevice::createAddressSpace(bool scratchPages) {
	if (numAddressSpaces_ >= maxAddressSpaces)
		co_return nullptr;
	numAddressSpaces_++;

	const LilVmOptions options{.scratch_pages = scratchPages};
	LilVm *vm;
	LilError err;
	while ((err = _gpu->gt_functions->vm_create(gt_, &gtWq_, &options, &vm)) == LIL_NO_RESOURCES)
		co_await addPageTables(1);
	if (checkGt(err) != LIL_SUCCESS) {
		numAddressSpaces_--;
		co_return nullptr;
	}
	co_return std::make_shared<ClientAddressSpace>(this, vm);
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

async::detached GfxDevice::destroyAddressSpace(LilVm *vm) {
	LilOperation destroy;
	_gpu->gt_functions->vm_destroy(vm, destroy.callback());
	if (co_await destroy.wait() == LIL_SUCCESS)
		numAddressSpaces_--;
}

// A change of an address space, which keeps the buffer alive.
struct GfxDevice::BindOperation {
	LilBindKind kind;
	uint64_t address = 0;
	uint64_t size = 0;
	std::shared_ptr<BufferObject> bo;
	uint64_t offset = 0;
	uint8_t patIndex = 0;
	bool writable = true;
};

async::result<void>
GfxDevice::bind(LilVm *vm, std::vector<BindOperation> operations, WorkQueue::Fence fence) {
	// Keeps a buffer alive as long as it is bound.
	struct Binding {
		GfxDevice *device;
		std::shared_ptr<BufferObject> bo;
	};
	auto released = [](void *data, LilError status) {
		std::unique_ptr<Binding> binding{static_cast<Binding *>(data)};
		// The GPU may still access the buffer.
		if (status != LIL_SUCCESS)
			binding->device->leakedClientBuffers_.push_back(std::move(binding->bo));
	};

	std::vector<LilBindOp> ops;
	std::vector<std::vector<LilDmaRun>> runs;
	for (const auto &operation : operations) {
		LilBindOp op{};
		op.kind = operation.kind;
		op.address = operation.address;
		op.size = operation.size;
		op.buffer = operation.bo.get();
		if (operation.kind == LIL_BIND_MEMORY) {
			runs.push_back(operation.bo->memoryRuns(operation.offset, operation.size));
			op.runs = runs.back().data();
			op.num_runs = runs.back().size();
			op.pat_index = operation.patIndex;
			op.writable = operation.writable;
			op.released = {.fn = released, .data = new Binding{this, operation.bo}};
		}
		ops.push_back(op);
	}
	const auto numTables = _gpu->gt_functions->tables_for(ops.data(), ops.size());

	LilOperation bind;
	LilError err;
	while ((err = _gpu->gt_functions->vm_bind(vm, ops.data(), ops.size(), bind.callback()))
	       == LIL_NO_RESOURCES)
		co_await addPageTables(numTables);
	if (err == LIL_SUCCESS) {
		checkGt(co_await bind.wait());
	} else {
		// Nothing is bound.
		assert(err == LIL_GT_FAILED);
		checkGt(err);
		for (auto &op : ops) {
			if (op.released.fn)
				op.released.fn(op.released.data, LIL_SUCCESS);
		}
	}
	fence->signal();
}

async::result<void>
GfxDevice::submit(std::shared_ptr<ClientQueue> queue, LilJob job, WorkQueue::Fence fence) {
	// As fences have no error, clients see through the property of the queue whether their job was
	// aborted, or through ECANCELED that the GT has failed. Both must be so before the fence
	// signals.
	struct PendingJob {
		GfxDevice *device;
		std::shared_ptr<ClientQueue> queue;
		WorkQueue::Fence fence;
	};
	auto pending = new PendingJob{this, queue, std::move(fence)};
	LilCallback done{
	    .fn =
	        [](void *data, LilError status) {
		        std::unique_ptr<PendingJob> pending{static_cast<PendingJob *>(data)};
		        pending->device->checkGt(status);
		        pending->fence->signal();
		        pending->queue->jobDone.raise();
	        },
	    .data = pending,
	};

	// Nothing runs between a call that fails and the wait, so that no wakeup is lost.
	LilError err;
	while ((err = _gpu->gt_functions->queue_submit(queue->queue, &job, done)) == LIL_BUSY)
		co_await queue->jobDone.async_wait();
	assert(err == LIL_SUCCESS);
}

async::detached GfxDevice::retireClientQueue(std::shared_ptr<ClientQueue> queue) {
	// Linux: xe_exec_queue_kill()
	if (queue->queue)
		_gpu->gt_functions->queue_ban(queue->queue);
	co_await queue->work->drain();
	if (queue->queue) {
		LilOperation destroy;
		_gpu->gt_functions->queue_destroy(queue->queue, destroy.callback());
		if (co_await destroy.wait() != LIL_SUCCESS)
			leakedContexts_.push_back(std::move(queue->context));
		queue->queue = nullptr;
	}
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
				region.min_page_size = pageSize;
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
				info[DRM_XE_QUERY_CONFIG_MIN_ALIGNMENT] = pageSize;
				info[DRM_XE_QUERY_CONFIG_VA_BITS] = addressBits;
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
				size_t size;
				auto table = static_cast<const std::byte *>(
				    self->_gpu->gt_functions->hwconfig(self->gt_, &size)
				);
				data.assign(table, table + size);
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

			LilOperation read;
			LilEngineClocks clocks;
			auto err = self->_gpu->gt_functions->engine_clocks(
			    self->gt_, *engine, &clocks, read.callback()
			);
			if (err == LIL_SUCCESS)
				err = co_await read.wait();
			if (self->checkGt(err) != LIL_SUCCESS)
				co_return std::unexpected{
				    err == LIL_GT_FAILED ? Errors::CANCELED : Errors::IO_ERROR
				};
			cycles.cpu_timestamp = clocks.cpu_time;
			cycles.cpu_delta = clocks.cpu_duration;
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

		uint8_t submissionVersion[3];
		self->_gpu->gt_functions->submission_version(self->gt_, submissionVersion);
		version.branch_ver = 0;
		version.major_ver = submissionVersion[0];
		version.minor_ver = submissionVersion[1];
		version.patch_ver = submissionVersion[2];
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
		} else if (
		    auto addressSpace =
		        co_await self->createAddressSpace(req.flags() & DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE);
		    !addressSpace
		) {
			reply.set_error(self->gtUsable_ ? Errors::NO_MEMORY : Errors::CANCELED);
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
			if (queue->queue || queue->addressSpace != addressSpace)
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
			if (bind.op == DRM_XE_VM_BIND_OP_MAP) {
				LilBindOp op{};
				op.kind = operation->kind;
				op.size = operation->size;
				numTables += self->_gpu->gt_functions->tables_for(&op, 1);
			}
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
		auto tablesAfter =
		    self->_gpu->gt_functions->used_tables(self->gt_) + self->numPendingTables_ + numTables;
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
			co_await self->bind(addressSpace->vm, std::move(operations), std::move(fence));
			self->numPendingBinds_ -= numBinds;
			self->numPendingTables_ -= numTables;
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
			return BindOperation{.kind = LIL_UNBIND_BUFFER, .bo = std::move(bo)};
		}

		if (bind.addr & pageMask || bind.range & pageMask || !bind.range
		    || bind.range > addressSpaceSize || bind.addr > addressSpaceSize - bind.range)
			return invalid;
		if (bind.op == DRM_XE_VM_BIND_OP_UNMAP) {
			if (bind.obj)
				return invalid;
			return BindOperation{
			    .kind = LIL_UNBIND, .address = bind.addr, .size = bind.range, .bo = nullptr
			};
		}
		if (bind.op != DRM_XE_VM_BIND_OP_MAP)
			return std::unexpected{Errors::NOT_SUPPORTED};
		if (null) {
			if (bind.obj || bind.obj_offset)
				return invalid;
			return BindOperation{
			    .kind = LIL_BIND_NULL, .address = bind.addr, .size = bind.range, .bo = nullptr
			};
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
		return BindOperation{
		    .kind = LIL_BIND_MEMORY,
		    .address = bind.addr,
		    .size = bind.range,
		    .bo = bo,
		    .offset = bind.obj_offset,
		    .patIndex = static_cast<uint8_t>(bind.pat_index),
		    .writable = !(bind.flags & DRM_XE_VM_BIND_FLAG_READONLY),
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
		LilQueueOptions options{};
		options.priority = LIL_PRIORITY_NORMAL;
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
					    p.value == normalPriority ? LIL_PRIORITY_NORMAL : LIL_PRIORITY_LOW;
					break;
				case setDisableStateCachePerfFix:
					if (engine != LIL_ENGINE_RENDER)
						co_return std::unexpected{Errors::NOT_SUPPORTED};
					options.disable_state_cache_perf_fix |= p.value != 0;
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
		queue->work = std::make_shared<WorkQueue>(drm_core::allocateFenceContext(1));
		if (!binds) {
			queue->context =
			    co_await self->allocateGtMemory(self->contextSizes_[options.engine], 0);
			options.vm = addressSpace->vm;
			options.context = queue->context.forLil();
			auto err = self->_gpu->gt_functions->queue_create(
			    self->gt_, &self->gtWq_, &options, &queue->queue
			);
			if (self->checkGt(err) != LIL_SUCCESS) {
				self->numClientQueues_--;
				co_return std::unexpected{
				    err == LIL_NO_RESOURCES ? Errors::NO_MEMORY : Errors::CANCELED
				};
			}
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
			reply.set_value(
			    queue->queue && self->_gpu->gt_functions->queue_is_banned(queue->queue)
			);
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
		if (!queue->queue || req.num_batch_buffer() > 1)
			co_return Errors::ILLEGAL_ARGUMENT;
		co_await queue->work->waitForSpace();

		// The client may have destroyed the queue meanwhile.
		if (!self->gtUsable_ || !queue->queue
		    || self->_gpu->gt_functions->queue_is_banned(queue->queue)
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
		LilJob job{.batch = req.address(), .has_fence = syncs->userFence.has_value()};
		if (syncs->userFence)
			std::tie(job.fence_address, job.fence_value) = *syncs->userFence;
		auto submit = [self = self, queue, job](WorkQueue::Fence fence) {
			return self->submit(queue, job, std::move(fence));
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
