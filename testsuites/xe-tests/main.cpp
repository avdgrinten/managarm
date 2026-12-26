// Tests the interface of Linux's xe driver on Intel GPUs, without Mesa: the client writes batches
// of a few commands itself.
//
// Usage: xe-tests [-d <device>] [<test>...]
//
// The scanout test only runs if it is selected, as it needs the primary node (/dev/dri/card*) and
// that nothing else uses the display.

#include <algorithm>
#include <chrono>
#include <cstring>
#include <errno.h>
#include <fcntl.h>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <print>
#include <span>
#include <stdexcept>
#include <stdint.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>

// Linux's xe_drm.h includes a drm.h that does not know about Managarm, unless this one comes first.
#include <libdrm/drm.h>

#include <drm/xe_drm.h>
#include <linux/dma-buf.h>

namespace {

constexpr uint64_t pageSize = 0x1000;
// Where each Fixture maps its batches, and the page after them that the engines may use for fences.
constexpr uint64_t fixtureBatchAddress = 0x7F00'0000'0000;
constexpr uint64_t fixtureBatchSize = 0x10000;
constexpr uint64_t fencePageAddress = fixtureBatchAddress + fixtureBatchSize;
// Longer than it takes to ban a queue.
constexpr uint64_t waitTimeout = 20'000'000'000;

// PAT indices. ANV uses those with a cache of the GPU and the one for scanout. Mesa:
// src/intel/dev/intel_device_info.c, XE2_PAT_ENTRIES
constexpr uint16_t patGpuCache = 0;
constexpr uint16_t patGpuCacheCoherent = 1;
constexpr uint16_t patCoherent = 2;
constexpr uint16_t patUncached = 3;
constexpr uint16_t patScanout = 6;
// These compress memory. ANV uses the first two.
constexpr uint16_t patCompressed = 9;
constexpr uint16_t patCompressedScanout = 11;
constexpr uint16_t patCompressedCoherent = 16;

// Newer than the xe_drm.h of Managarm's linux-headers.
// DRM_XE_EXEC_QUEUE_SET_DISABLE_STATE_CACHE_PERF_FIX
constexpr uint32_t setDisableStateCachePerfFix = 6;
// DRM_XE_GEM_CREATE_FLAG_NO_COMPRESSION
constexpr uint32_t createNoCompression = 1u << 3;

// The engines that execute batches.
struct Engine {
	uint16_t engineClass;
	const char *name;
	// How far the engine may read beyond the end of a batch, which has to be mapped as well. Mesa:
	// src/intel/dev/intel_device_info.c, intel_device_info_calc_engine_prefetch(). The copy engine
	// has 512 bytes there, but the driver relies on this for its own batches.
	uint64_t readAhead;
};
constexpr Engine renderEngine = {DRM_XE_ENGINE_CLASS_RENDER, "render", 4096};
constexpr Engine copyEngine = {DRM_XE_ENGINE_CLASS_COPY, "copy", 1024};
constexpr uint64_t maxReadAhead = 4096;
constexpr Engine engines[] = {renderEngine, copyEngine};

#define CHECK(condition)                                                                           \
	do {                                                                                           \
		if (!(condition))                                                                          \
			throw std::runtime_error{                                                              \
			    "line " + std::to_string(__LINE__) + ": " #condition " is false"                   \
			};                                                                                     \
	} while (0)

struct Device {
	explicit Device(const std::string &path) : fd{open(path.c_str(), O_RDWR | O_CLOEXEC)} {
		if (fd < 0)
			throw std::runtime_error{"cannot open " + path + ": " + strerror(errno)};
	}
	Device(const Device &) = delete;
	Device &operator=(const Device &) = delete;
	~Device() { close(fd); }

	// Returns 0 or an error.
	int tryIoctl(unsigned long request, void *arg) const {
		while (true) {
			if (!ioctl(fd, request, arg))
				return 0;
			if (errno != EINTR && errno != EAGAIN)
				return errno;
		}
	}

	void doIoctl(const char *name, unsigned long request, void *arg) const {
		if (int e = tryIoctl(request, arg))
			throw std::runtime_error{std::string{name} + ": " + strerror(e)};
	}

	std::vector<std::byte> query(uint32_t type) const {
		drm_xe_device_query q{};
		q.query = type;
		doIoctl("DEVICE_QUERY", DRM_IOCTL_XE_DEVICE_QUERY, &q);
		std::vector<std::byte> data(q.size);
		q.data = reinterpret_cast<uintptr_t>(data.data());
		doIoctl("DEVICE_QUERY", DRM_IOCTL_XE_DEVICE_QUERY, &q);
		return data;
	}

	const int fd;
};

struct Buffer {
	// Whether the CPU caches the buffer.
	Buffer(const Device &device, uint64_t size, bool cached, uint32_t vm = 0, uint32_t flags = 0)
	: device{device},
	  size{size},
	  pat{cached ? patGpuCacheCoherent : patGpuCache} {
		drm_xe_gem_create create{};
		create.size = size;
		create.placement = 1;
		create.vm_id = vm;
		create.flags = flags;
		create.cpu_caching = cached ? DRM_XE_GEM_CPU_CACHING_WB : DRM_XE_GEM_CPU_CACHING_WC;
		device.doIoctl("GEM_CREATE", DRM_IOCTL_XE_GEM_CREATE, &create);
		handle = create.handle;

		drm_xe_gem_mmap_offset map{};
		map.handle = handle;
		device.doIoctl("GEM_MMAP_OFFSET", DRM_IOCTL_XE_GEM_MMAP_OFFSET, &map);
		auto p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, device.fd, map.offset);
		if (p == MAP_FAILED)
			throw std::runtime_error{std::string{"mmap: "} + strerror(errno)};
		data = static_cast<uint32_t *>(p);
	}
	Buffer(const Buffer &) = delete;
	Buffer &operator=(const Buffer &) = delete;
	~Buffer() {
		munmap(data, size);
		drm_gem_close close{};
		close.handle = handle;
		device.tryIoctl(DRM_IOCTL_GEM_CLOSE, &close);
	}

	uint32_t load(uint64_t offset) const { return *at(offset); }
	void store(uint64_t offset, uint32_t value) { *at(offset) = value; }
	volatile uint32_t *at(uint64_t offset) const { return data + offset / sizeof(uint32_t); }

	const Device &device;
	const uint64_t size;
	// Can be changed before the buffer is bound.
	uint16_t pat;
	uint32_t handle;
	uint32_t *data;
};

struct Syncobj {
	explicit Syncobj(const Device &device) : device{device} {
		drm_syncobj_create create{};
		device.doIoctl("SYNCOBJ_CREATE", DRM_IOCTL_SYNCOBJ_CREATE, &create);
		handle = create.handle;
	}
	Syncobj(const Syncobj &) = delete;
	Syncobj &operator=(const Syncobj &) = delete;
	~Syncobj() {
		drm_syncobj_destroy destroy{};
		destroy.handle = handle;
		device.tryIoctl(DRM_IOCTL_SYNCOBJ_DESTROY, &destroy);
	}

	drm_xe_sync at(uint64_t point, bool signal) const {
		drm_xe_sync sync{};
		sync.type = point ? DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ : DRM_XE_SYNC_TYPE_SYNCOBJ;
		sync.flags = signal ? DRM_XE_SYNC_FLAG_SIGNAL : 0;
		sync.handle = handle;
		sync.timeline_value = point;
		return sync;
	}
	drm_xe_sync signal(uint64_t point = 0) const { return at(point, true); }
	drm_xe_sync wait(uint64_t point = 0) const { return at(point, false); }

	// Waits on the CPU.
	void await(uint64_t point = 0) const {
		timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		drm_syncobj_timeline_wait wait{};
		wait.handles = reinterpret_cast<uintptr_t>(&handle);
		wait.points = reinterpret_cast<uintptr_t>(&point);
		wait.timeout_nsec = now.tv_sec * 1'000'000'000 + now.tv_nsec + waitTimeout;
		wait.count_handles = 1;
		device.doIoctl("SYNCOBJ_TIMELINE_WAIT", DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &wait);
	}

	const Device &device;
	uint32_t handle;
};

using Syncs = std::vector<drm_xe_sync>;

struct AddressSpace {
	explicit AddressSpace(const Device &device, uint32_t flags = 0) : device{device}, done{device} {
		drm_xe_vm_create create{};
		create.flags = flags;
		device.doIoctl("VM_CREATE", DRM_IOCTL_XE_VM_CREATE, &create);
		id = create.vm_id;
	}
	AddressSpace(const AddressSpace &) = delete;
	AddressSpace &operator=(const AddressSpace &) = delete;
	~AddressSpace() {
		drm_xe_vm_destroy destroy{};
		destroy.vm_id = id;
		device.tryIoctl(DRM_IOCTL_XE_VM_DESTROY, &destroy);
	}

	static drm_xe_vm_bind_op
	mapOp(const Buffer &buffer, uint64_t address, uint64_t offset, uint64_t size) {
		drm_xe_vm_bind_op op{};
		op.op = DRM_XE_VM_BIND_OP_MAP;
		op.obj = buffer.handle;
		op.obj_offset = offset;
		op.addr = address;
		op.range = size;
		op.pat_index = buffer.pat;
		return op;
	}
	static drm_xe_vm_bind_op nullOp(uint64_t address, uint64_t size) {
		drm_xe_vm_bind_op op{};
		op.op = DRM_XE_VM_BIND_OP_MAP;
		op.flags = DRM_XE_VM_BIND_FLAG_NULL;
		op.addr = address;
		op.range = size;
		return op;
	}
	static drm_xe_vm_bind_op unmapOp(uint64_t address, uint64_t size) {
		drm_xe_vm_bind_op op{};
		op.op = DRM_XE_VM_BIND_OP_UNMAP;
		op.addr = address;
		op.range = size;
		return op;
	}
	static drm_xe_vm_bind_op unmapAllOp(const Buffer &buffer) {
		drm_xe_vm_bind_op op{};
		op.op = DRM_XE_VM_BIND_OP_UNMAP_ALL;
		op.obj = buffer.handle;
		return op;
	}

	int tryBind(std::vector<drm_xe_vm_bind_op> ops, Syncs syncs, uint32_t queue = 0) {
		drm_xe_vm_bind bind{};
		bind.vm_id = id;
		bind.exec_queue_id = queue;
		bind.num_binds = ops.size();
		if (ops.size() == 1)
			bind.bind = ops[0];
		else
			bind.vector_of_binds = reinterpret_cast<uintptr_t>(ops.data());
		bind.num_syncs = syncs.size();
		bind.syncs = reinterpret_cast<uintptr_t>(syncs.data());
		return device.tryIoctl(DRM_IOCTL_XE_VM_BIND, &bind);
	}

	// Changes the address space and waits until that is done.
	void bind(std::vector<drm_xe_vm_bind_op> ops) {
		if (int e = tryBind(std::move(ops), {done.signal(++lastBind)}))
			throw std::runtime_error{std::string{"VM_BIND: "} + strerror(e)};
		done.await(lastBind);
	}

	void map(const Buffer &buffer, uint64_t address) {
		bind({mapOp(buffer, address, 0, buffer.size)});
	}

	const Device &device;
	uint32_t id;
	Syncobj done;
	uint64_t lastBind = 0;
};

struct Queue {
	using Properties = std::vector<std::pair<uint32_t, uint64_t>>;

	// The properties are those that ANV sets.
	explicit Queue(
	    const AddressSpace &space,
	    uint16_t engineClass = DRM_XE_ENGINE_CLASS_RENDER,
	    const Properties &properties = {{DRM_XE_EXEC_QUEUE_SET_PROPERTY_PRIORITY, 1}}
	)
	: device{space.device},
	  done{device} {
		if (int e = tryCreate(space, engineClass, properties, id))
			throw std::runtime_error{std::string{"EXEC_QUEUE_CREATE: "} + strerror(e)};
	}
	Queue(const Queue &) = delete;
	Queue &operator=(const Queue &) = delete;
	~Queue() {
		drm_xe_exec_queue_destroy destroy{};
		destroy.exec_queue_id = id;
		device.tryIoctl(DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, &destroy);
	}

	static int tryCreate(
	    const AddressSpace &space, uint16_t engineClass, const Properties &properties, uint32_t &id
	) {
		drm_xe_engine_class_instance instance{};
		instance.engine_class = engineClass;
		std::vector<drm_xe_ext_set_property> extensions(properties.size());
		uint64_t first = 0;
		for (size_t i = 0; i < properties.size(); i++) {
			extensions[i].base.name = DRM_XE_EXEC_QUEUE_EXTENSION_SET_PROPERTY;
			extensions[i].base.next_extension = first;
			std::tie(extensions[i].property, extensions[i].value) = properties[i];
			first = reinterpret_cast<uintptr_t>(&extensions[i]);
		}
		drm_xe_exec_queue_create create{};
		create.extensions = first;
		create.width = 1;
		create.num_placements = 1;
		create.vm_id = space.id;
		create.instances = reinterpret_cast<uintptr_t>(&instance);
		int e = space.device.tryIoctl(DRM_IOCTL_XE_EXEC_QUEUE_CREATE, &create);
		id = create.exec_queue_id;
		return e;
	}

	bool banned() const {
		drm_xe_exec_queue_get_property property{};
		property.exec_queue_id = id;
		property.property = DRM_XE_EXEC_QUEUE_GET_PROPERTY_BAN;
		device.doIoctl("EXEC_QUEUE_GET_PROPERTY", DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, &property);
		return property.value;
	}

	int tryExec(std::optional<uint64_t> batch, Syncs syncs) const {
		drm_xe_exec exec{};
		exec.exec_queue_id = id;
		exec.num_batch_buffer = batch ? 1 : 0;
		exec.address = batch.value_or(0);
		exec.num_syncs = syncs.size();
		exec.syncs = reinterpret_cast<uintptr_t>(syncs.data());
		return device.tryIoctl(DRM_IOCTL_XE_EXEC, &exec);
	}

	void exec(std::optional<uint64_t> batch, Syncs syncs) const {
		if (int e = tryExec(batch, std::move(syncs)))
			throw std::runtime_error{std::string{"EXEC: "} + strerror(e)};
	}

	// Executes the batch and waits until it is done.
	void run(uint64_t batch) {
		exec(batch, {done.signal(++lastJob)});
		done.await(lastJob);
	}

	const Device &device;
	uint32_t id;
	Syncobj done;
	uint64_t lastJob = 0;
};

// Writes commands into a buffer. Linux: drivers/gpu/drm/xe/instructions/xe_mi_commands.h; Mesa:
// src/intel/genxml/xe2.xml
struct Batch {
	Batch(Buffer &buffer, uint64_t address, uint64_t offset = 0)
	: buffer{buffer},
	  start{address + offset},
	  offset{offset},
	  position{offset} {}

	void emit(auto... dwords) {
		((buffer.store(position, static_cast<uint32_t>(dwords)), position += 4), ...);
	}

	Batch &store(uint64_t address, uint32_t value) {
		emit(0x20u << 23 | (4 - 2), address, address >> 32, value);
		return *this;
	}
	Batch &copy(uint64_t to, uint64_t from) {
		// From Xe2 on, reads do not wait for earlier writes of the batch without a fence.
		setFencePage(fencePageAddress);
		emit(0x09u << 23 | 3);
		emit(0x2Eu << 23 | (5 - 2), to, to >> 32, from, from >> 32);
		return *this;
	}
	// Adds one to a dword.
	Batch &increment(uint64_t address) {
		emit(0x2Fu << 23 | 0x05u << 8 | (3 - 2), address, address >> 32);
		return *this;
	}
	// Writes the same value to consecutive dwords, whose number is even.
	Batch &fill(uint64_t address, uint32_t value, uint32_t count) {
		emit(0x20u << 23 | 1u << 21 | (3 + count - 2), address, address >> 32);
		for (uint32_t i = 0; i < count; i++)
			emit(value);
		return *this;
	}
	// Copies memory, whose size and addresses are multiples of 256 bytes, on the copy engine. Linux:
	// drivers/gpu/drm/xe/xe_migrate.c, emit_mem_copy()
	Batch &blit(uint64_t to, uint64_t from, uint64_t size) {
		constexpr uint32_t mocsUncached = 3;
		emit(
		    2u << 29 | 0x5Au << 22 | 1u << 19 | (10 - 2),
		    size / 256 - 1,
		    0,
		    0,
		    0,
		    from,
		    from >> 32,
		    to,
		    to >> 32,
		    mocsUncached << 28 | mocsUncached << 3
		);
		return *this;
	}
	// Lets other contexts interrupt the batch here.
	Batch &allowPreemption() {
		emit(0x05u << 23);
		return *this;
	}
	// Tells the engine which page it may use for fences, which it has to know before the first one.
	Batch &setFencePage(uint64_t address) {
		emit(3u << 29 | 1u << 24 | 9u << 16 | (3 - 2), address, address >> 32);
		return *this;
	}
	// Flushes what the copy engine has written, from all caches, and writes a qword once that is
	// done.
	Batch &flush(uint64_t address, uint64_t value) {
		constexpr uint32_t writeQword = 1u << 14;
		emit(flushCommand | writeQword, address, address >> 32, value, value >> 32);
		return *this;
	}
	// Ends the batch with a loop. Other contexts can interrupt it if it is preemptible.
	uint64_t endless(bool preemptible) {
		const auto loop = start + (position - offset);
		if (preemptible)
			allowPreemption();
		emit(0x31u << 23 | 1u << 8 | (3 - 2), loop, loop >> 32);
		return start;
	}
	// Returns the address of the batch.
	uint64_t end() {
		emit(0x0Au << 23, 0);
		return start;
	}
	// For batches that write memory which the CPU does not snoop. Jobs of the render engine end with
	// a flush of all caches, while those of the copy engine leave that to their batches.
	uint64_t end(const Engine &engine) {
		if (engine.engineClass == DRM_XE_ENGINE_CLASS_COPY)
			emit(flushCommand, 0, 0, 0, 0);
		return end();
	}

	// With the metadata of compressed memory.
	static constexpr uint32_t flushCommand = 0x26u << 23 | 1u << 16 | 1u << 9 | (5 - 2);

	Buffer &buffer;
	const uint64_t start;
	const uint64_t offset;
	uint64_t position;
};

// Something to run batches with.
struct Fixture {
	explicit Fixture(
	    const std::string &path, const Engine &engine = renderEngine, uint32_t spaceFlags = 0
	)
	: device{path},
	  space{device, spaceFlags},
	  queue{space, engine.engineClass},
	  batches{device, fixtureBatchSize + pageSize, false, space.id} {
		space.map(batches, batchAddress);
	}

	// A batch that replaces the previous one.
	Batch batch() { return {batches, batchAddress}; }

	static constexpr uint64_t batchAddress = fixtureBatchAddress;

	Device device;
	AddressSpace space;
	Queue queue;
	Buffer batches;
};

// ----------------------------------------------------------------
// Tests.
// ----------------------------------------------------------------

void testQuery(const std::string &path) {
	Device device{path};
	auto engineData = device.query(DRM_XE_DEVICE_QUERY_ENGINES);
	auto offered = reinterpret_cast<const drm_xe_query_engines *>(engineData.data());
	CHECK(offered->num_engines == std::size(engines));
	for (size_t i = 0; i < std::size(engines); i++) {
		const auto &instance = offered->engines[i].instance;
		CHECK(instance.engine_class == engines[i].engineClass);
		CHECK(!instance.engine_instance && !instance.gt_id);
	}

	auto regionData = device.query(DRM_XE_DEVICE_QUERY_MEM_REGIONS);
	auto regions = reinterpret_cast<const drm_xe_query_mem_regions *>(regionData.data());
	CHECK(regions->num_mem_regions == 1);
	CHECK(regions->mem_regions[0].min_page_size == pageSize);

	auto configData = device.query(DRM_XE_DEVICE_QUERY_CONFIG);
	auto config = reinterpret_cast<const drm_xe_query_config *>(configData.data());
	CHECK(config->num_params > DRM_XE_QUERY_CONFIG_VA_BITS);
	CHECK(config->info[DRM_XE_QUERY_CONFIG_VA_BITS] == 48);
	std::println(
	    "    device {:#x}, {} MiB of memory",
	    config->info[DRM_XE_QUERY_CONFIG_REV_AND_DEVICE_ID],
	    regions->mem_regions[0].total_size >> 20
	);

	auto gtData = device.query(DRM_XE_DEVICE_QUERY_GT_LIST);
	auto gts = reinterpret_cast<const drm_xe_query_gt_list *>(gtData.data());
	CHECK(gts->num_gt == 1);
	const auto &gt = gts->gt_list[0];
	CHECK(gt.type == DRM_XE_QUERY_GT_TYPE_MAIN && gt.near_mem_regions == 1);
	std::println(
	    "    graphics IP {}.{:02} revision {}, timestamps at {} Hz",
	    gt.ip_ver_major,
	    gt.ip_ver_minor,
	    gt.ip_ver_rev,
	    gt.reference_clock
	);

	auto hwconfig = device.query(DRM_XE_DEVICE_QUERY_HWCONFIG);
	CHECK(!hwconfig.empty() && !(hwconfig.size() % 4));
	std::println("    hwconfig table of {} dwords", hwconfig.size() / 4);

	auto topology = device.query(DRM_XE_DEVICE_QUERY_GT_TOPOLOGY);
	int numMasks = 0;
	for (size_t offset = 0; offset < topology.size(); numMasks++) {
		drm_xe_query_topology_mask mask;
		CHECK(offset + sizeof(mask) <= topology.size());
		memcpy(&mask, topology.data() + offset, sizeof(mask));
		offset += sizeof(mask);
		CHECK(offset + mask.num_bytes <= topology.size());
		std::string bytes;
		bool empty = true;
		for (size_t i = mask.num_bytes; i--;) {
			auto byte = std::to_integer<unsigned int>(topology[offset + i]);
			bytes += std::format("{:02x}", byte);
			empty &= !byte;
		}
		CHECK(!empty);
		std::println("    topology mask {}: {}", mask.type, bytes);
		offset += mask.num_bytes;
	}
	CHECK(numMasks == 4);

	auto readCycles = [&](const Engine &engine) {
		drm_xe_query_engine_cycles cycles{};
		cycles.eci.engine_class = engine.engineClass;
		cycles.clockid = CLOCK_MONOTONIC;
		drm_xe_device_query q{};
		q.query = DRM_XE_DEVICE_QUERY_ENGINE_CYCLES;
		q.size = sizeof(cycles);
		q.data = reinterpret_cast<uintptr_t>(&cycles);
		device.doIoctl("DEVICE_QUERY", DRM_IOCTL_XE_DEVICE_QUERY, &q);
		return cycles;
	};
	for (const auto &engine : engines) {
		auto before = readCycles(engine);
		usleep(200'000);
		auto after = readCycles(engine);
		const double seconds = (after.cpu_timestamp - before.cpu_timestamp) / 1e9;
		const double frequency = (after.engine_cycles - before.engine_cycles) / seconds;
		std::println(
		    "    the clock of the {} engine runs at {:.0f} Hz, read in {} ns",
		    engine.name,
		    frequency,
		    after.cpu_delta
		);
		CHECK(frequency > gt.reference_clock * 0.98 && frequency < gt.reference_clock * 1.02);
	}

	drm_xe_query_uc_fw_version firmware{};
	firmware.uc_type = XE_QUERY_UC_TYPE_GUC_SUBMISSION;
	drm_xe_device_query firmwareQuery{};
	firmwareQuery.query = DRM_XE_DEVICE_QUERY_UC_FW_VERSION;
	firmwareQuery.size = sizeof(firmware);
	firmwareQuery.data = reinterpret_cast<uintptr_t>(&firmware);
	device.doIoctl("DEVICE_QUERY", DRM_IOCTL_XE_DEVICE_QUERY, &firmwareQuery);
	std::println(
	    "    GuC submission interface {}.{}.{}",
	    firmware.major_ver,
	    firmware.minor_ver,
	    firmware.patch_ver
	);
	CHECK(firmware.major_ver == 1 && !firmware.branch_ver);
	firmware = {};
	firmware.uc_type = XE_QUERY_UC_TYPE_HUC;
	// The driver does not load it.
	CHECK(device.tryIoctl(DRM_IOCTL_XE_DEVICE_QUERY, &firmwareQuery));

	drm_xe_device_query wrong{};
	wrong.query = 1000;
	CHECK(device.tryIoctl(DRM_IOCTL_XE_DEVICE_QUERY, &wrong) == EINVAL);
}

void runStore(const std::string &path, const Engine &engine) {
	Fixture f{path, engine};
	constexpr std::pair<bool, uint16_t> modes[] = {
	    {true, patGpuCacheCoherent},
	    {true, patCoherent},
	    {false, patGpuCache},
	    {false, patUncached},
	    {false, patScanout},
	};
	for (auto [cached, pat] : modes) {
		std::println(
		    "    {} engine: {}, PAT {}", engine.name, cached ? "cached" : "write-combining", pat
		);
		fflush(stdout);
		Buffer buffer{f.device, 2 * pageSize, cached};
		buffer.pat = pat;
		CHECK(!buffer.load(0) && !buffer.load(pageSize));
		constexpr uint64_t address = 0x1234'5000;
		f.space.map(buffer, address);
		for (uint32_t i = 1; i <= 100; i++) {
			f.queue.run(f.batch().store(address, i).store(address + pageSize + 4, ~i).end(engine));
			CHECK(buffer.load(0) == i);
			CHECK(buffer.load(pageSize + 4) == ~i);
		}
		// The GPU also sees what the CPU writes.
		for (uint32_t i = 1; i <= 100; i++) {
			buffer.store(64, i * 3);
			f.queue.run(f.batch().copy(address + 128, address + 64).end(engine));
			CHECK(buffer.load(128) == i * 3);
		}
	}
}

void testStore(const std::string &path) {
	for (const auto &engine : engines)
		runStore(path, engine);
}

// Mesa extends bit 47 of addresses in batches, and iris also that of the batch itself.
void testHighAddresses(const std::string &path) {
	constexpr uint64_t address = 0xFFFF'F000'0000;
	constexpr uint64_t batchAddress = 0xFFFF'E000'0000;
	constexpr uint64_t extension = 0xFFFF'0000'0000'0000;
	for (const auto &engine : engines) {
		Fixture f{path, engine};
		Buffer buffer{f.device, pageSize, true};
		Buffer batches{f.device, pageSize + maxReadAhead, false};
		f.space.map(buffer, address);
		f.space.map(batches, batchAddress);
		for (uint64_t bits : {uint64_t{0}, extension}) {
			Batch batch{batches, batchAddress | bits};
			batch.store(address | extension, bits >> 32 | 1);
			batch.copy((address + 4) | extension, address | extension);
			f.queue.run(batch.end());
			CHECK(buffer.load(0) == (bits >> 32 | 1) && buffer.load(4) == (bits >> 32 | 1));
		}
		CHECK(!f.queue.banned());
	}
}

// Batches that end as close to the end of the mapped memory as the engines allow.
void testReadAhead(const std::string &path) {
	constexpr uint64_t address = 0x3000'0000;
	constexpr uint64_t batchAddress = 0x4000'0000;
	constexpr uint64_t size = 4 * pageSize;
	// Of the store and the end.
	constexpr uint64_t batchSize = 24;
	for (const auto &engine : engines) {
		Fixture f{path, engine};
		Buffer buffer{f.device, pageSize, true};
		Buffer batches{f.device, size, false};
		f.space.map(buffer, address);
		f.space.map(batches, batchAddress);
		const uint64_t last = size - engine.readAhead - batchSize;
		for (uint32_t i = 1; i <= 100; i++) {
			f.queue.run(Batch{batches, batchAddress, last}.store(address, i).end());
			CHECK(buffer.load(0) == i);
		}
		// Faults are reported later.
		usleep(50'000);
		CHECK(!f.queue.banned());
	}
}

// Atomic operations need a permission of their own in the page tables.
void testAtomics(const std::string &path) {
	Fixture f{path};
	constexpr uint64_t address = 0x4000'0000;
	for (bool cached : {false, true}) {
		Buffer buffer{f.device, pageSize, cached};
		f.space.map(buffer, address);
		buffer.store(8, 40);
		auto batch = f.batch();
		batch.increment(address + 8).increment(address + 8);
		f.queue.run(batch.end());
		CHECK(!f.queue.banned());
		CHECK(buffer.load(8) == 42);
	}
}

void testRebind(const std::string &path) {
	Fixture f{path};
	Buffer first{f.device, pageSize, false};
	Buffer second{f.device, pageSize, false};
	constexpr uint64_t address = 0x8000'0000;
	uint32_t value = 0;
	for (int i = 0; i < 200; i++) {
		auto &buffer = i % 2 ? second : first;
		auto &other = i % 2 ? first : second;
		// Half of the time, there is nothing in between.
		if (i % 4 >= 2)
			f.space.bind({AddressSpace::unmapOp(address, pageSize)});
		// Something else that gets the page tables which are not needed anymore.
		const uint64_t elsewhere = address + (uint64_t{1} << (21 + 9 * (i % 3)));
		if (i % 8 >= 4)
			f.space.map(other, elsewhere);
		f.space.map(buffer, address);
		auto before = other.load(0);
		f.queue.run(f.batch().store(address, ++value).end());
		CHECK(buffer.load(0) == value);
		CHECK(other.load(0) == before);
		if (i % 8 >= 4)
			f.space.bind({AddressSpace::unmapOp(elsewhere, pageSize)});
	}
}

void testPartialUnbind(const std::string &path) {
	Fixture f{path};
	// Large enough for large pages, if the memory allows them.
	constexpr uint64_t size = 6 << 20;
	constexpr uint64_t address = 0x10'0000'0000;
	Buffer buffer{f.device, size, false};
	Buffer patch{f.device, 4 * pageSize, true};
	for (uint64_t offset = 0; offset < size; offset += pageSize)
		buffer.store(offset, offset);
	f.space.map(buffer, address);

	auto check = [&](uint64_t at, uint32_t value) {
		patch.store(0, 0);
		constexpr uint64_t result = 0x5000'0000;
		f.space.map(patch, result);
		f.queue.run(f.batch().copy(result, address + at).end());
		CHECK(patch.load(0) == value);
	};
	check(0, 0);
	check(size - pageSize, size - pageSize);

	// Holes at the start, in the middle and at the end, which other memory fills.
	Buffer filler{f.device, pageSize, false};
	filler.store(0, 0xF111);
	for (uint64_t hole : {uint64_t{0}, uint64_t{0x30'3000}, size - pageSize}) {
		f.space.bind({AddressSpace::unmapOp(address + hole, pageSize)});
		if (hole)
			check(hole - pageSize, hole - pageSize);
		if (hole + pageSize < size)
			check(hole + pageSize, hole + pageSize);
		f.space.map(filler, address + hole);
		check(hole, 0xF111);
	}

	// Null pages read as zeros and ignore writes.
	f.space.bind({AddressSpace::nullOp(address + 0x10'0000, 0x20'0000)});
	check(0x10'0000, 0);
	check(0x2F'F000, 0);
	f.queue.run(f.batch().store(address + 0x18'0000, 1).end());
	check(0x18'0000, 0);
	CHECK(buffer.load(0x18'0000) == 0x18'0000);
	check(0xF'F000, 0xF'F000);
	check(0x30'0000, 0x30'0000);

	// The rest of the buffer goes away, but not the filler.
	f.space.bind({AddressSpace::unmapAllOp(buffer)});
	check(0, 0xF111);
	f.space.bind({AddressSpace::unmapOp(address, size)});

	// Several operations at once, with an offset in the buffer.
	f.space.bind(
	    {AddressSpace::mapOp(buffer, address, 0, size),
	     AddressSpace::unmapOp(address + pageSize, size - pageSize),
	     AddressSpace::mapOp(buffer, address + pageSize, 0x40'0000, pageSize)}
	);
	check(0, 0);
	check(pageSize, 0x40'0000);
}

// Null pages can be large whatever memory there is.
void testLargePages(const std::string &path) {
	Fixture f{path};
	constexpr uint64_t gib = uint64_t{1} << 30;
	constexpr uint64_t address = 0x100'0000'0000;
	constexpr uint64_t resultAddress = 0x5000'0000;
	Buffer page{f.device, pageSize, true};
	Buffer result{f.device, pageSize, true};
	page.store(0, 0xCAFE);
	f.space.map(result, resultAddress);

	auto check = [&](uint64_t at, uint32_t value) {
		result.store(0, ~0u);
		f.queue.run(f.batch().copy(resultAddress, address + at).end());
		CHECK(result.load(0) == value);
	};
	// The GPU has used the large page before it is split.
	for (uint64_t at : {gib + 0x1234'5000, uint64_t{0x20'0000}, 2 * gib - pageSize}) {
		f.space.bind({AddressSpace::nullOp(address, 2 * gib)});
		check(at, 0);
		check(at - pageSize, 0);
		f.space.map(page, address + at);
		check(at, 0xCAFE);
		check(at - pageSize, 0);
		if (at + pageSize < 2 * gib)
			check(at + pageSize, 0);
		check(at ^ gib, 0);
		// Back to large pages.
		f.space.bind({AddressSpace::nullOp(address, 2 * gib)});
		check(at, 0);
	}
}

void runManyBatches(const std::string &path, const Engine &engine) {
	Fixture f{path, engine};
	constexpr uint32_t numJobs = 5000;
	Buffer results{f.device, 0x10000, true};
	Buffer batches{f.device, 0x100000, false};
	constexpr uint64_t resultAddress = 0x4000'0000;
	constexpr uint64_t batchAddress = 0x6000'0000;
	f.space.map(results, resultAddress);
	f.space.map(batches, batchAddress);

	auto start = std::chrono::steady_clock::now();
	for (uint32_t i = 0; i < numJobs; i++) {
		// The first dword only is right if the jobs are executed in order.
		auto batch = Batch{batches, batchAddress, i * 64};
		batch.store(resultAddress, i + 1).store(resultAddress + 4 * (i + 1), i + 1);
		f.queue.exec(batch.end(), {f.queue.done.signal(i + 1)});
	}
	f.queue.done.await(numJobs);
	std::chrono::duration<double, std::micro> time = std::chrono::steady_clock::now() - start;
	CHECK(results.load(0) == numJobs);
	for (uint32_t i = 1; i <= numJobs; i++)
		CHECK(results.load(4 * i) == i);
	std::println("    {} engine: {:.1f} us per batch", engine.name, time.count() / numJobs);
}

void testManyBatches(const std::string &path) {
	for (const auto &engine : engines)
		runManyBatches(path, engine);
}

void runSyncs(
    const std::string &path, const Engine &engine, const Engine &secondEngine, bool cached
) {
	Fixture f{path, engine};
	Queue second{f.space, secondEngine.engineClass};
	Queue binds{f.space, DRM_XE_ENGINE_CLASS_VM_BIND};
	Buffer buffer{f.device, pageSize, cached};
	constexpr uint32_t numSteps = 500;
	constexpr uint64_t slotSize = 128;
	constexpr uint64_t batchesSize = (numSteps * slotSize / pageSize + 1) * pageSize;
	Buffer batches{f.device, batchesSize + maxReadAhead, false};
	constexpr uint64_t address = 0x9000'0000;
	constexpr uint64_t batchAddress = 0xA000'0000;
	f.space.map(batches, batchAddress);

	// Two queues in turn, the first of which waits until the buffer is bound.
	Syncobj bound{f.device};
	Syncobj timeline{f.device};
	CHECK(!f.space.tryBind(
	    {AddressSpace::mapOp(buffer, address, 0, pageSize)}, {bound.signal()}, binds.id
	));
	for (uint32_t i = 0; i < numSteps; i++) {
		Batch batch{batches, batchAddress, i * slotSize};
		auto &queue = i % 2 ? second : f.queue;
		if (!i)
			batch.store(address, 1);
		batch.copy(address + 4 * (i + 1), address + 4 * i);
		queue.exec(
		    batch.end(i % 2 ? secondEngine : engine),
		    {i ? timeline.wait(i) : bound.wait(), timeline.signal(i + 1)}
		);
	}
	timeline.await(numSteps);
	CHECK(buffer.load(4 * numSteps) == 1);

	// Without a batch and without binds, once the queue is idle.
	Syncobj idle{f.device};
	f.queue.exec(std::nullopt, {idle.signal()});
	idle.await();
	CHECK(!f.space.tryBind({}, {idle.signal(1)}, binds.id));
	idle.await(1);

	// A fence in memory.
	drm_xe_sync userFence{};
	userFence.type = DRM_XE_SYNC_TYPE_USER_FENCE;
	userFence.flags = DRM_XE_SYNC_FLAG_SIGNAL;
	userFence.addr = address + 0xFF8;
	userFence.timeline_value = 0x1234'5678'9ABC'DEF0;
	f.queue.exec(f.batch().store(address, 77).end(engine), {userFence, timeline.signal(numSteps + 1)});
	timeline.await(numSteps + 1);
	CHECK(buffer.load(0) == 77);
	CHECK(buffer.load(0xFF8) == 0x9ABC'DEF0 && buffer.load(0xFFC) == 0x1234'5678);
}

void testSyncs(const std::string &path) {
	for (const auto &engine : engines)
		runSyncs(path, engine, engine, true);
}

// Each batch waits for one of the other engine and reads what that has written.
void testEngines(const std::string &path) {
	for (bool cached : {true, false}) {
		std::println("    {}", cached ? "cached" : "write-combining");
		fflush(stdout);
		runSyncs(path, renderEngine, copyEngine, cached);
		runSyncs(path, copyEngine, renderEngine, cached);
	}
}

// What only the copy engine can do.
void testBlit(const std::string &path) {
	Fixture f{path, copyEngine};
	constexpr uint64_t fromAddress = 0x20'0000'0000;
	constexpr uint64_t toAddress = 0x30'0000'0000;
	constexpr uint64_t resultAddress = 0x1000'0000;
	constexpr uint64_t size = 20 * pageSize;
	Buffer result{f.device, 2 * pageSize, true};
	f.space.map(result, resultAddress);

	// This is all that iris does with the engine if there is only one GPU.
	constexpr uint64_t value = 0x1234'5678'9ABC'DEF0;
	f.queue.run(f.batch().setFencePage(resultAddress + pageSize).flush(resultAddress, value).end());
	CHECK(result.load(0) == static_cast<uint32_t>(value) && result.load(4) == value >> 32);
	CHECK(!f.queue.banned());

	uint32_t seed = 0;
	for (bool fromCached : {false, true}) {
		for (bool toCached : {false, true}) {
			Buffer from{f.device, size, fromCached};
			Buffer to{f.device, size, toCached};
			f.space.map(from, fromAddress);
			f.space.map(to, toAddress);
			seed += 0x1000'0000;
			for (uint64_t offset = 0; offset < size; offset += 4)
				from.store(offset, seed + offset);

			// One page further, to notice if too much is copied or to the wrong address.
			constexpr uint64_t length = size - 2 * pageSize;
			f.queue.run(
			    f.batch()
			        .blit(toAddress + pageSize, fromAddress, length)
			        .flush(resultAddress, seed)
			        .end()
			);
			CHECK(result.load(0) == seed);
			for (uint64_t offset = 0; offset < size; offset += 4) {
				const bool copied = offset >= pageSize && offset < pageSize + length;
				CHECK(to.load(offset) == (copied ? seed + offset - pageSize : 0));
			}
		}
	}
	CHECK(!f.queue.banned());
}

void testErrors(const std::string &path) {
	Fixture f{path};
	Buffer cached{f.device, pageSize, true};
	Syncobj empty{f.device};
	AddressSpace other{f.device};
	constexpr uint64_t address = 0x1000'0000;

	auto good = AddressSpace::mapOp(cached, address, 0, pageSize);
	auto expectBind = [&](int error, auto change) {
		auto op = good;
		change(op);
		CHECK(f.space.tryBind({op}, {}) == error);
	};
	expectBind(EINVAL, [](auto &op) { op.addr += 8; });
	expectBind(EINVAL, [](auto &op) { op.addr = uint64_t{1} << 48; });
	expectBind(EINVAL, [](auto &op) { op.addr = -pageSize; });
	expectBind(EINVAL, [](auto &op) { op.range = 0; });
	expectBind(EINVAL, [](auto &op) { op.range = 2 * pageSize; });
	expectBind(EINVAL, [](auto &op) { op.obj_offset = pageSize; });
	expectBind(EINVAL, [](auto &op) { op.pat_index = 17; });
	expectBind(EINVAL, [](auto &op) { op.pat_index = 100; });
	expectBind(ENOENT, [](auto &op) { op.obj = 12345; });
	// Linux has a limit, too, but it depends on the memory.
	CHECK(f.space.tryBind(std::vector(100'000, good), {}) == ENOMEM);
	// The GPU would miss what is in the CPU's caches.
	expectBind(EINVAL, [](auto &op) { op.pat_index = patUncached; });
	// The buffer with the batches belongs to its address space.
	CHECK(other.tryBind({AddressSpace::mapOp(f.batches, address, 0, pageSize)}, {}) == EINVAL);

	CHECK(f.queue.tryExec(f.batch().end(), {empty.wait()}) == EINVAL);
	CHECK(f.queue.tryExec(f.batch().end(), {empty.wait(1)}) == EINVAL);
	auto unknown = empty.signal();
	unknown.handle = 12345;
	CHECK(f.queue.tryExec(f.batch().end(), {unknown}) == ENOENT);

	drm_xe_gem_create create{};
	create.size = pageSize + 1;
	create.placement = 1;
	create.cpu_caching = DRM_XE_GEM_CPU_CACHING_WB;
	CHECK(f.device.tryIoctl(DRM_IOCTL_XE_GEM_CREATE, &create) == EINVAL);
	create.size = uint64_t{1} << 46;
	CHECK(f.device.tryIoctl(DRM_IOCTL_XE_GEM_CREATE, &create) == ENOMEM);

	// Many operations at once, each of which changes many entries.
	f.space.bind(
	    std::vector(100, AddressSpace::nullOp(0x4000'0000, (uint64_t{1} << 46) - pageSize))
	);

	// Nothing of this has any effect on the queue.
	f.space.bind({good});
	f.queue.run(f.batch().store(address, 5).end());
	CHECK(cached.load(0) == 5);

	// An address space cannot be used anymore once it is destroyed, although the queue exists.
	std::optional<AddressSpace> closed{std::in_place, f.device};
	Queue orphan{*closed};
	closed.reset();
	CHECK(orphan.tryExec(Fixture::batchAddress, {}) == ECANCELED);
}

// Memory can only be compressed if the driver clears its metadata before. The command streamer does
// not compress anything itself, so this does not find metadata that is left from earlier.
void testCompression(const std::string &path) {
	Fixture f{path};
	Buffer result{f.device, pageSize, true};
	constexpr uint64_t resultAddress = 0x1000'0000;
	constexpr uint64_t address = 0x20'0000'0000;
	f.space.map(result, resultAddress);

	auto tryMap = [&](Buffer &buffer, uint16_t pat) {
		buffer.pat = pat;
		return f.space.tryBind({AddressSpace::mapOp(buffer, address, 0, buffer.size)}, {});
	};
	for (bool cached : {false, true}) {
		Buffer never{f.device, pageSize, cached, 0, createNoCompression};
		CHECK(tryMap(never, never.pat) == 0);
		for (auto pat : {patCompressed, patCompressedScanout, patCompressedCoherent})
			CHECK(tryMap(never, pat) == EINVAL);
	}
	{
		// The GPU would miss what is in the CPU's caches.
		Buffer cached{f.device, pageSize, true};
		CHECK(tryMap(cached, patCompressed) == EINVAL);
	}

	constexpr std::pair<bool, uint16_t> modes[] = {
	    {false, patCompressed},
	    {false, patCompressedScanout},
	    {false, patCompressedCoherent},
	    {true, patCompressedCoherent},
	};
	// The driver clears the metadata of up to 4 MiB at once.
	constexpr uint64_t part = 4 << 20;
	for (uint64_t size : {pageSize, part, 2 * part + pageSize}) {
		for (auto [cached, pat] : modes) {
			Buffer buffer{f.device, size, cached};
			buffer.pat = pat;
			f.space.map(buffer, address);

			// All of the buffer is zeroed, and keeps what is written.
			std::vector<uint64_t> offsets;
			for (auto offset :
			     {uint64_t{0}, pageSize, part - 4, part, part + pageSize, 2 * part, size - 4}) {
				if (offset < size && !std::ranges::contains(offsets, offset))
					offsets.push_back(offset);
			}
			auto batch = f.batch();
			for (uint32_t i = 0; i < offsets.size(); i++) {
				result.store(8 * i, ~0u);
				batch.copy(resultAddress + 8 * i, address + offsets[i])
				    .store(address + offsets[i], i + 1)
				    .copy(resultAddress + 8 * i + 4, address + offsets[i]);
			}
			f.queue.run(batch.end());
			for (uint32_t i = 0; i < offsets.size(); i++) {
				CHECK(!result.load(8 * i));
				CHECK(result.load(8 * i + 4) == i + 1);
			}
			f.space.bind({AddressSpace::unmapOp(address, size)});
		}
	}

	// Several clients that create buffers at the same time.
	std::vector<pid_t> clients;
	for (int client = 0; client < 4; client++) {
		auto pid = fork();
		CHECK(pid >= 0);
		if (pid) {
			clients.push_back(pid);
			continue;
		}
		int status = 0;
		try {
			Device device{path};
			for (uint64_t i = 1; i <= 100; i++)
				Buffer{device, i % 8 * 16 * pageSize + pageSize, i % 2 == 0};
		} catch (const std::exception &e) {
			std::println("    client {}: {}", client, e.what());
			status = 1;
		}
		fflush(stdout);
		_exit(status);
	}
	bool good = true;
	for (auto pid : clients) {
		int status;
		CHECK(waitpid(pid, &status, 0) == pid);
		good &= WIFEXITED(status) && !WEXITSTATUS(status);
	}
	CHECK(good && !f.queue.banned());
}

void testMemory(const std::string &path) {
	Fixture f{path};
	constexpr uint64_t size = 64 << 20;
	constexpr uint64_t address = 0x20'0000'0000;
	constexpr std::pair<bool, uint32_t> modes[] = {
	    {true, createNoCompression}, {false, createNoCompression}, {true, 0}, {false, 0}
	};
	for (auto [cached, flags] : modes) {
		auto start = std::chrono::steady_clock::now();
		Buffer buffer{f.device, size, cached, 0, flags};
		auto created = std::chrono::steady_clock::now();
		f.space.map(buffer, address);
		auto bound = std::chrono::steady_clock::now();
		f.queue.run(f.batch().store(address, 1).store(address + size - 4, 2).end());
		CHECK(buffer.load(0) == 1 && buffer.load(size - 4) == 2);
		f.space.bind({AddressSpace::unmapOp(address, size)});

		using Milliseconds = std::chrono::duration<double, std::milli>;
		std::println(
		    "    {} MiB, {}{}: created in {:.1f} ms, bound in {:.1f} ms",
		    size >> 20,
		    cached ? "cached" : "write-combining",
		    flags & createNoCompression ? "" : ", can be compressed",
		    Milliseconds{created - start}.count(),
		    Milliseconds{bound - created}.count()
		);
	}

	// Closing the buffer does not take it away from the GPU.
	std::optional<Buffer> buffer{std::in_place, f.device, pageSize, false};
	Buffer result{f.device, pageSize, true};
	buffer->store(0, 0xABCD);
	f.space.map(*buffer, address);
	f.space.map(result, address + pageSize);
	buffer.reset();
	Buffer reuse{f.device, pageSize, false};
	f.queue.run(f.batch().copy(address + pageSize, address).end());
	CHECK(result.load(0) == 0xABCD);
}

// Clients that use the same addresses at the same time.
void testIsolation(const std::string &path) {
	constexpr int numClients = 4;
	constexpr uint32_t numSteps = 1000;
	std::vector<pid_t> clients;
	for (uint32_t client = 0; client < numClients; client++) {
		auto pid = fork();
		CHECK(pid >= 0);
		if (pid) {
			clients.push_back(pid);
			continue;
		}

		int status = 0;
		try {
			Fixture f{path};
			Buffer buffer{f.device, pageSize, true};
			constexpr uint64_t address = 0x3000'0000;
			f.space.map(buffer, address);
			for (uint32_t i = 0; i < numSteps; i++) {
				const uint32_t value = client << 24 | i;
				f.queue.run(f.batch().store(address, value).copy(address + 4, address).end());
				CHECK(buffer.load(0) == value && buffer.load(4) == value);
			}
		} catch (const std::exception &e) {
			std::println("    client {}: {}", client, e.what());
			status = 1;
		}
		fflush(stdout);
		_exit(status);
	}

	bool good = true;
	for (auto pid : clients) {
		int status;
		CHECK(waitpid(pid, &status, 0) == pid);
		good &= WIFEXITED(status) && !WEXITSTATUS(status);
	}
	CHECK(good);
}

// Clients that exit without cleaning up, while the GPU is busy.
void testExit(const std::string &path) {
	for (int i = 0; i < 20; i++) {
		auto pid = fork();
		CHECK(pid >= 0);
		if (!pid) {
			try {
				Fixture f{path};
				Buffer buffer{f.device, pageSize, true};
				f.space.map(buffer, 0x3000'0000);
				auto batch = f.batch().store(0x3000'0000, 1).end();
				for (int j = 0; j < 200; j++)
					f.queue.exec(batch, {});
				_exit(0);
			} catch (const std::exception &e) {
				std::println("    {}", e.what());
			}
			fflush(stdout);
			_exit(1);
		}
		int status;
		CHECK(waitpid(pid, &status, 0) == pid);
		CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
	}
	testStore(path);
}

void testProperties(const std::string &path) {
	Fixture f{path};
	Buffer buffer{f.device, pageSize, true};
	constexpr uint64_t address = 0x3000'0000;
	f.space.map(buffer, address);

	constexpr uint32_t priority = DRM_XE_EXEC_QUEUE_SET_PROPERTY_PRIORITY;
	const Queue::Properties accepted[] = {
	    {},
	    {{priority, 0}},
	    {{priority, 1}, {setDisableStateCachePerfFix, 1}},
	};
	uint32_t value = 0;
	for (const auto &properties : accepted) {
		Queue queue{f.space, DRM_XE_ENGINE_CLASS_RENDER, properties};
		queue.run(f.batch().store(address, ++value).end());
		CHECK(buffer.load(0) == value);
		CHECK(!queue.banned());
	}

	auto create = [&](const Queue::Properties &properties) {
		uint32_t id;
		return Queue::tryCreate(f.space, DRM_XE_ENGINE_CLASS_RENDER, properties, id);
	};
	CHECK(create({{priority, 2}}) == EPERM);
	CHECK(create({{priority, 3}}) == EINVAL);
	CHECK(create({{1000, 0}}) == EINVAL);

	for (uint64_t value : {0, 1}) {
		Queue copies{f.space, DRM_XE_ENGINE_CLASS_COPY, {{priority, value}}};
		copies.run(f.batch().store(address, value + 100).end());
		CHECK(buffer.load(0) == value + 100);
	}
	// Only the render engine has a state cache.
	uint32_t id;
	for (uint16_t engineClass : {DRM_XE_ENGINE_CLASS_COPY, DRM_XE_ENGINE_CLASS_VM_BIND})
		CHECK(
		    Queue::tryCreate(f.space, engineClass, {{setDisableStateCachePerfFix, 1}}, id)
		    == EOPNOTSUPP
		);
	CHECK(Queue::tryCreate(f.space, DRM_XE_ENGINE_CLASS_COMPUTE, {}, id) == EINVAL);
}

// Checks that a queue is banned, but nothing else is affected.
void checkBan(Fixture &f, Queue &banned) {
	CHECK(banned.banned());
	CHECK(banned.tryExec(Fixture::batchAddress, {}) == ECANCELED);

	Buffer buffer{f.device, pageSize, true};
	constexpr uint64_t address = 0x7000'0000;
	f.space.map(buffer, address);
	Queue render{f.space, DRM_XE_ENGINE_CLASS_RENDER};
	Queue copy{f.space, DRM_XE_ENGINE_CLASS_COPY};
	for (auto queue : {&f.queue, &render, &copy}) {
		buffer.store(0, 0);
		queue->run(f.batch().store(address, 0x600D).end());
		CHECK(buffer.load(0) == 0x600D);
		CHECK(!queue->banned());
	}
}

void testHang(const std::string &path) {
	constexpr uint64_t address = 0x3000'0000;
	constexpr uint64_t endlessAddress = 0x7100'0000'0000;
	for (bool preemptible : {true, false}) {
		Fixture f{path};
		Buffer buffer{f.device, pageSize, true};
		Buffer batches{f.device, 2 * pageSize + maxReadAhead, false};
		f.space.map(buffer, address);
		f.space.map(batches, endlessAddress);

		// More jobs than fit into a ring wait behind the endless one.
		Queue victim{f.space};
		constexpr uint32_t numJobs = 100;
		auto start = std::chrono::steady_clock::now();
		auto endless = Batch{batches, endlessAddress}.store(address, 1).endless(preemptible);
		auto next = Batch{batches, endlessAddress, pageSize}.store(address + 4, 1).end();
		victim.exec(endless, {victim.done.signal(1)});
		for (uint32_t i = 2; i <= numJobs; i++)
			victim.exec(next, {victim.done.signal(i)});

		// Another queue still gets its turn.
		for (uint32_t i = 1; i <= 20; i++) {
			f.queue.run(f.batch().store(address + 8, i).end());
			CHECK(buffer.load(8) == i);
		}
		std::chrono::duration<double> others = std::chrono::steady_clock::now() - start;
		victim.done.await(numJobs);
		std::chrono::duration<double> banned = std::chrono::steady_clock::now() - start;
		std::println(
		    "    {}: other jobs done after {:.2f} s, queue banned after {:.2f} s",
		    preemptible ? "preemptible" : "not preemptible",
		    others.count(),
		    banned.count()
		);
		// What the endless batch has written may be lost with the caches of the GPU.
		CHECK(!buffer.load(4));
		checkBan(f, victim);
	}
}

// Creates buffers for a while, for each of which a copy engine has to clear metadata.
struct BufferTimes {
	using Milliseconds = std::chrono::duration<double, std::milli>;
	// More than it takes otherwise, but less than until the GuC resets an engine.
	static constexpr Milliseconds slow{100};

	BufferTimes(const Device &device, Milliseconds duration) {
		using Clock = std::chrono::steady_clock;
		const auto start = Clock::now();
		int count = 0;
		while (!count || Clock::now() - start < duration) {
			const auto before = Clock::now();
			Buffer{device, 16 * pageSize, true};
			const Milliseconds time = Clock::now() - before;
			longest = std::max(longest, time);
			numSlow += time > slow;
			count++;
		}
		mean = Milliseconds{Clock::now() - start} / count;
	}

	void print(const char *when) const {
		std::println(
		    "    {}: buffers created in {:.2f} ms, at most {:.1f} ms, {} of them slowly",
		    when,
		    mean.count(),
		    longest.count(),
		    numSlow
		);
	}

	Milliseconds mean{};
	Milliseconds longest{};
	int numSlow = 0;
};

// The driver clears the metadata of new buffers with a copy engine that clients cannot use. So it
// does not matter to the clears what clients do with theirs.
void testCopyHang(const std::string &path) {
	using Milliseconds = BufferTimes::Milliseconds;
	constexpr uint64_t address = 0x3000'0000;
	constexpr uint64_t endlessAddress = 0x7100'0000'0000;
	for (bool preemptible : {true, false}) {
		Fixture f{path, copyEngine};
		Buffer buffer{f.device, pageSize, true};
		Buffer batches{f.device, pageSize + maxReadAhead, false};
		f.space.map(buffer, address);
		f.space.map(batches, endlessAddress);
		BufferTimes{f.device, Milliseconds{200}}.print("idle");

		// Each batch that cannot be preempted takes a reset of the engine, once another queue waits.
		const size_t numVictims = preemptible ? 1 : 3;
		auto endless = Batch{batches, endlessAddress}.store(address, 1).endless(preemptible);
		std::vector<std::unique_ptr<Queue>> victims;
		for (size_t i = 0; i < numVictims; i++) {
			victims.push_back(std::make_unique<Queue>(f.space, DRM_XE_ENGINE_CLASS_COPY));
			victims[i]->exec(endless, {victims[i]->done.signal(1)});
		}
		const auto start = std::chrono::steady_clock::now();
		usleep(20'000);
		BufferTimes busy{f.device, Milliseconds{1000}};
		busy.print(preemptible ? "preemptible" : "not preemptible");
		CHECK(!busy.numSlow);
		// Other queues of clients get their turn as well.
		for (uint32_t i = 1; i <= 20; i++) {
			f.queue.run(f.batch().store(address + 8, i).end());
			CHECK(buffer.load(8) == i);
		}
		for (auto &victim : victims)
			victim->done.await(1);
		const Milliseconds time = std::chrono::steady_clock::now() - start;
		std::println("    all queues banned after {:.0f} ms", time.count());
		// Without resets, each queue would only be banned once its job has run for too long.
		if (!preemptible)
			CHECK(time < Milliseconds{4000});
		for (auto &victim : victims)
			checkBan(f, *victim);
	}

	// Queues that are destroyed while they hang, at any time during a clear.
	auto pid = fork();
	CHECK(pid >= 0);
	if (!pid) {
		int status = 0;
		try {
			Device device{path};
			BufferTimes times{device, Milliseconds{1000}};
			times.print("while queues are destroyed");
			status = times.numSlow != 0;
		} catch (const std::exception &e) {
			std::println("    {}", e.what());
			status = 1;
		}
		fflush(stdout);
		_exit(status);
	}
	int numQueues = 0;
	int status;
	Fixture f{path, copyEngine};
	while (!waitpid(pid, &status, WNOHANG)) {
		Queue victim{f.space, DRM_XE_ENGINE_CLASS_COPY};
		victim.exec(f.batch().endless(numQueues % 2), {victim.done.signal(1)});
		usleep(numQueues++ * 37 % 500);
	}
	std::println("    {} queues destroyed", numQueues);
	CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
	f.queue.run(f.batch().end());
	CHECK(!f.queue.banned());
}

// A batch may take long, although others create buffers meanwhile. This also holds for batches that
// cannot be preempted: the copy engine does not switch to other contexts between two blits, unless
// the batch allows it. Other clients must not use that engine meanwhile, as programs with OpenGL do
// when they start, since they would have to wait too long for such a batch.
void testLongBlit(const std::string &path) {
	using Milliseconds = BufferTimes::Milliseconds;
	Fixture f{path, copyEngine};
	constexpr uint64_t size = 4 << 20;
	constexpr uint64_t fromAddress = 0x20'0000'0000;
	constexpr uint64_t toAddress = 0x30'0000'0000;
	constexpr uint64_t batchAddress = 0x7100'0000'0000;
	constexpr uint32_t maxBlits = 200'000;
	Buffer from{f.device, size, true};
	Buffer to{f.device, size, true};
	constexpr uint64_t batchesSize = (maxBlits * 44 / pageSize + 1) * pageSize;
	Buffer batches{f.device, batchesSize + maxReadAhead, true};
	f.space.map(from, fromAddress);
	f.space.map(to, toAddress);
	f.space.map(batches, batchAddress);

	auto makeBatch = [&](uint32_t numBlits, bool preemptible) {
		Batch batch{batches, batchAddress};
		for (uint32_t i = 0; i < numBlits; i++) {
			batch.blit(toAddress, fromAddress, size);
			if (preemptible)
				batch.allowPreemption();
		}
		return batch.end();
	};
	const auto start = std::chrono::steady_clock::now();
	constexpr uint32_t numSamples = 20;
	f.queue.run(makeBatch(numSamples, true));
	const Milliseconds sample = std::chrono::steady_clock::now() - start;
	const auto numBlits = static_cast<uint32_t>(
	    std::clamp(1500 / (sample.count() / numSamples), 1.0, double{maxBlits})
	);

	for (bool preemptible : {true, false}) {
		Queue queue{f.space, DRM_XE_ENGINE_CLASS_COPY};
		from.store(size - 4, 0x1234 + preemptible);
		const auto longStart = std::chrono::steady_clock::now();
		queue.exec(makeBatch(numBlits, preemptible), {queue.done.signal(1)});
		BufferTimes{f.device, Milliseconds{1000}}.print(
		    preemptible ? "preemptible" : "not preemptible"
		);
		queue.done.await(1);
		const Milliseconds time = std::chrono::steady_clock::now() - longStart;
		std::println(
		    "    {} blits of {} MiB in {:.0f} ms", numBlits, size >> 20, time.count()
		);
		CHECK(!queue.banned());
		// Otherwise, the batch was not longer than the preemption timeout.
		CHECK(time > Milliseconds{800});
		CHECK(to.load(size - 4) == 0x1234u + preemptible);
	}
}

void runFault(const std::string &path, const Engine &engine) {
	constexpr uint64_t address = 0x3000'0000;
	constexpr uint64_t unmapped = 0xDEAD'0000'0000 >> 1;
	for (bool write : {false, true}) {
		Fixture f{path, engine};
		Buffer buffer{f.device, pageSize, true};
		f.space.map(buffer, address);
		Queue victim{f.space, engine.engineClass};
		auto batch = f.batch();
		if (write)
			batch.store(unmapped, 1);
		else
			batch.copy(address, unmapped);
		auto start = std::chrono::steady_clock::now();
		victim.run(batch.end());
		// The job may still get done, as the GPU does not wait for the result of a write.
		for (int i = 0; i < 5000 && !victim.banned(); i++)
			usleep(1000);
		std::chrono::duration<double, std::milli> time = std::chrono::steady_clock::now() - start;
		std::println(
		    "    {} of the {} engine: banned after {:.1f} ms",
		    write ? "write" : "read",
		    engine.name,
		    time.count()
		);
		// This is faster than the timeout for jobs.
		CHECK(time.count() < 3000);
		checkBan(f, victim);
	}
}

void testFault(const std::string &path) {
	for (const auto &engine : engines)
		runFault(path, engine);
}

// With scratch pages, the GPU reads zeros where nothing is mapped, and must not remember that.
void runScratch(const std::string &path, const Engine &engine) {
	Fixture f{path, engine, DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE};
	Buffer result{f.device, pageSize, true};
	Buffer buffer{f.device, pageSize, false};
	constexpr uint64_t resultAddress = 0x3000'0000;
	f.space.map(result, resultAddress);
	buffer.store(0, 0x1234);

	auto read = [&](uint64_t address) {
		result.store(0, 0xFFFF'FFFF);
		f.queue.run(f.batch().copy(resultAddress, address).end());
		return result.load(0);
	};
	// The entry that changes is one of each level, except for the root: its only one is in use.
	for (int level = 0; level < 4; level++) {
		const uint64_t address = resultAddress + (uint64_t{1} << (12 + 9 * level));
		for (int i = 0; i < 20; i++) {
			CHECK(read(address) == 0);
			f.queue.run(f.batch().store(address, 1).end());
			CHECK(read(address) == 0);

			f.space.map(buffer, address);
			CHECK(read(address) == 0x1234);
			f.queue.run(f.batch().store(address + 4, i).end(engine));
			CHECK(buffer.load(4) == static_cast<uint32_t>(i));

			f.space.bind({AddressSpace::unmapOp(address, pageSize)});
		}
	}
	CHECK(buffer.load(0) == 0x1234);
	CHECK(!f.queue.banned());
}

void testScratch(const std::string &path) {
	for (const auto &engine : engines)
		runScratch(path, engine);
}

// Destroying a queue aborts its jobs, and so does exiting.
void runAbort(const std::string &path, const Engine &engine) {
	for (bool preemptible : {true, false}) {
		Fixture f{path, engine};
		Syncobj aborted{f.device};
		auto start = std::chrono::steady_clock::now();
		{
			Queue victim{f.space, engine.engineClass};
			auto batch = f.batch().endless(preemptible);
			for (uint32_t i = 1; i <= 100; i++)
				victim.exec(batch, {aborted.signal(i)});
		}
		aborted.await(100);
		std::chrono::duration<double, std::milli> time = std::chrono::steady_clock::now() - start;
		std::println("    {} engine: aborted after {:.1f} ms", engine.name, time.count());
		// This is faster than the timeout for jobs.
		CHECK(time.count() < 3000);
		f.queue.run(f.batch().end());
	}

	auto pid = fork();
	CHECK(pid >= 0);
	if (!pid) {
		try {
			Fixture f{path, engine};
			f.queue.exec(f.batch().endless(false), {});
			_exit(0);
		} catch (const std::exception &e) {
			std::println("    {}", e.what());
		}
		fflush(stdout);
		_exit(1);
	}
	int status;
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
	testStore(path);
}

void testAbort(const std::string &path) {
	for (const auto &engine : engines)
		runAbort(path, engine);
}

// Shows what the GPU draws on the first display that is connected, which takes a few seconds.
void testScanout(const std::string &path) {
	Fixture f{path};
	auto &device = f.device;

	drm_mode_card_res resources{};
	device.doIoctl("GETRESOURCES", DRM_IOCTL_MODE_GETRESOURCES, &resources);
	std::vector<uint32_t> connectorIds(resources.count_connectors);
	resources.connector_id_ptr = reinterpret_cast<uintptr_t>(connectorIds.data());
	resources.count_fbs = resources.count_crtcs = resources.count_encoders = 0;
	device.doIoctl("GETRESOURCES", DRM_IOCTL_MODE_GETRESOURCES, &resources);

	uint32_t connectorId = 0;
	uint32_t crtcId = 0;
	drm_mode_modeinfo mode{};
	for (auto id : connectorIds) {
		drm_mode_get_connector connector{};
		connector.connector_id = id;
		device.doIoctl("GETCONNECTOR", DRM_IOCTL_MODE_GETCONNECTOR, &connector);
		if (connector.connection != 1 || !connector.count_modes || !connector.count_encoders)
			continue;
		std::vector<drm_mode_modeinfo> modes(connector.count_modes);
		std::vector<uint32_t> encoderIds(connector.count_encoders);
		connector.modes_ptr = reinterpret_cast<uintptr_t>(modes.data());
		connector.encoders_ptr = reinterpret_cast<uintptr_t>(encoderIds.data());
		connector.count_props = 0;
		device.doIoctl("GETCONNECTOR", DRM_IOCTL_MODE_GETCONNECTOR, &connector);
		drm_mode_get_encoder encoder{};
		encoder.encoder_id = encoderIds[0];
		device.doIoctl("GETENCODER", DRM_IOCTL_MODE_GETENCODER, &encoder);
		connectorId = id;
		crtcId = encoder.crtc_id;
		mode = modes[0];
		break;
	}
	CHECK(connectorId && crtcId);
	std::println("    mode {}x{}", mode.hdisplay, mode.vdisplay);

	// Each command writes this many pixels.
	constexpr uint32_t chunk = 256;
	constexpr uint32_t colors[] = {0xFFFF0000, 0xFF00FF00, 0xFF0000FF, 0xFFFFFFFF};
	const uint32_t width = (mode.hdisplay + chunk - 1) / chunk * chunk;
	const uint32_t height = mode.vdisplay;
	const uint64_t size = (uint64_t{width} * height * 4 + pageSize - 1) / pageSize * pageSize;
	const uint64_t numChunks = uint64_t{width} / chunk * height;
	const uint64_t batchSize =
	    (numChunks * (chunk + 3) * 4 + 2 * pageSize) / pageSize * pageSize + maxReadAhead;
	constexpr uint64_t imageAddress = 0x20'0000'0000;
	constexpr uint64_t drawAddress = 0x30'0000'0000;

	Buffer images[] = {{device, size, false}, {device, size, false}};
	Buffer commands{device, batchSize, false};
	f.space.map(commands, drawAddress);
	uint32_t framebuffers[2];
	for (uint32_t i = 0; i < 2; i++) {
		auto &image = images[i];
		image.pat = patScanout;
		f.space.map(image, imageAddress + i * (uint64_t{1} << 32));
		drm_mode_fb_cmd2 fb{};
		fb.width = mode.hdisplay;
		fb.height = height;
		fb.pixel_format = 'X' | 'R' << 8 | '2' << 16 | '4' << 24;
		fb.handles[0] = image.handle;
		fb.pitches[0] = width * 4;
		device.doIoctl("ADDFB2", DRM_IOCTL_MODE_ADDFB2, &fb);
		framebuffers[i] = fb.fb_id;
	}
	Buffer cached{device, size, true};
	drm_mode_fb_cmd2 unusable{};
	unusable.width = mode.hdisplay;
	unusable.height = height;
	unusable.pixel_format = 'X' | 'R' << 8 | '2' << 16 | '4' << 24;
	unusable.handles[0] = cached.handle;
	unusable.pitches[0] = width * 4;
	CHECK(device.tryIoctl(DRM_IOCTL_MODE_ADDFB2, &unusable) == EINVAL);

	for (uint32_t i = 0; i < 2; i++) {
		// Four bars, whose order is reversed in the second image.
		Batch batch{commands, drawAddress};
		for (uint32_t y = 0; y < height; y++) {
			for (uint32_t x = 0; x < width; x += chunk) {
				const uint32_t bar = std::min(x * 4 / mode.hdisplay, 3u);
				batch.fill(
				    imageAddress + i * (uint64_t{1} << 32) + (uint64_t{y} * width + x) * 4,
				    colors[i ? 3 - bar : bar],
				    chunk
				);
			}
		}

		// The buffer gets the fence of the batch, for which the flip has to wait, as in WSI.
		Syncobj drawn{device};
		f.queue.exec(batch.end(), {drawn.signal()});
		drm_syncobj_handle syncFile{};
		syncFile.handle = drawn.handle;
		syncFile.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE;
		device.doIoctl("SYNCOBJ_HANDLE_TO_FD", DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &syncFile);
		drm_prime_handle prime{};
		prime.handle = images[i].handle;
		prime.flags = O_CLOEXEC | O_RDWR;
		device.doIoctl("PRIME_HANDLE_TO_FD", DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime);
		dma_buf_import_sync_file import{};
		import.flags = DMA_BUF_SYNC_WRITE;
		import.fd = syncFile.fd;
		CHECK(!ioctl(prime.fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &import));
		close(syncFile.fd);
		close(prime.fd);

		drm_mode_crtc crtc{};
		crtc.crtc_id = crtcId;
		crtc.fb_id = framebuffers[i];
		crtc.set_connectors_ptr = reinterpret_cast<uintptr_t>(&connectorId);
		crtc.count_connectors = 1;
		crtc.mode_valid = 1;
		crtc.mode = mode;
		device.doIoctl("SETCRTC", DRM_IOCTL_MODE_SETCRTC, &crtc);
		for (uint64_t offset : {uint64_t{0}, uint64_t{width} * height * 4 - 4})
			CHECK(images[i].load(offset) == colors[i ? (offset ? 0 : 3) : (offset ? 3 : 0)]);
		std::println(
		    "    the display shows bars: {}",
		    i ? "white, blue, green, red" : "red, green, blue, white"
		);
		fflush(stdout);
		sleep(5);
	}
	// The display only shows the start of a buffer, on all of the screen. Other requests have to fail.
	auto part = unusable;
	part.handles[0] = images[0].handle;
	part.offsets[0] = pageSize;
	CHECK(device.tryIoctl(DRM_IOCTL_MODE_ADDFB2, &part) == EINVAL);
	part.offsets[0] = 0;
	part.height = height / 2;
	device.doIoctl("ADDFB2", DRM_IOCTL_MODE_ADDFB2, &part);
	drm_mode_crtc_page_flip flip{};
	flip.crtc_id = crtcId;
	flip.fb_id = part.fb_id;
	CHECK(device.tryIoctl(DRM_IOCTL_MODE_PAGE_FLIP, &flip) == EINVAL);
	device.doIoctl("RMFB", DRM_IOCTL_MODE_RMFB, &part.fb_id);
	if (width > mode.hdisplay) {
		part.width = width;
		part.height = height;
		device.doIoctl("ADDFB2", DRM_IOCTL_MODE_ADDFB2, &part);
		drm_mode_crtc crtc{};
		crtc.crtc_id = crtcId;
		crtc.fb_id = part.fb_id;
		crtc.x = 1;
		crtc.set_connectors_ptr = reinterpret_cast<uintptr_t>(&connectorId);
		crtc.count_connectors = 1;
		crtc.mode_valid = 1;
		crtc.mode = mode;
		CHECK(device.tryIoctl(DRM_IOCTL_MODE_SETCRTC, &crtc) == EINVAL);
		device.doIoctl("RMFB", DRM_IOCTL_MODE_RMFB, &part.fb_id);
	}

	for (auto id : framebuffers)
		device.doIoctl("RMFB", DRM_IOCTL_MODE_RMFB, &id);
}

struct Test {
	const char *name;
	void (*run)(const std::string &path);
};

constexpr Test tests[] = {
    {"query", testQuery},
    {"store", testStore},
    {"high-addresses", testHighAddresses},
    {"read-ahead", testReadAhead},
    {"atomics", testAtomics},
    {"rebind", testRebind},
    {"partial-unbind", testPartialUnbind},
    {"large-pages", testLargePages},
    {"many-batches", testManyBatches},
    {"syncs", testSyncs},
    {"engines", testEngines},
    {"blit", testBlit},
    {"errors", testErrors},
    {"compression", testCompression},
    {"memory", testMemory},
    {"isolation", testIsolation},
    {"exit", testExit},
    {"properties", testProperties},
    {"abort", testAbort},
    {"scratch", testScratch},
    {"fault", testFault},
    {"hang", testHang},
    {"copy-hang", testCopyHang},
    {"long-blit", testLongBlit},
};

constexpr Test scanoutTest = {"scanout", testScanout};

} // namespace

int main(int argc, char **argv) {
	std::string path = "/dev/dri/renderD128";
	std::vector<std::string> selected;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-d") && i + 1 < argc)
			path = argv[++i];
		else
			selected.emplace_back(argv[i]);
	}

	std::vector<Test> toRun;
	for (const auto &test : tests) {
		if (selected.empty() || std::ranges::contains(selected, test.name))
			toRun.push_back(test);
	}
	if (std::ranges::contains(selected, scanoutTest.name))
		toRun.push_back(scanoutTest);

	int numFailed = 0;
	for (const auto &test : toRun) {
		std::println("{}", test.name);
		fflush(stdout);
		try {
			test.run(path);
			std::println("    ok");
		} catch (const std::exception &e) {
			std::println("    FAILED: {}", e.what());
			numFailed++;
		}
		fflush(stdout);
	}
	std::println("xe-tests: {}", numFailed ? "some tests have failed" : "all tests have passed");
	return numFailed != 0;
}
