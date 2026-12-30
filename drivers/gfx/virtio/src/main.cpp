
#include <assert.h>
#include <stdio.h>
#include <bit>
#include <iostream>
#include <memory>

#include <arch/bits.hpp>
#include <arch/register.hpp>
#include <async/result.hpp>
#include <helix/ipc.hpp>
#include <linux/virtio_gpu.h>
#include <protocols/fs/server.hpp>
#include <protocols/hw/client.hpp>
#include <protocols/mbus/client.hpp>
#include <protocols/svrctl/server.hpp>
#include <core/drm/core.hpp>
#include <core/process-data.hpp>

#include <libdrm/drm.h>
#include <libdrm/drm_mode.h>

#include "src/commands.hpp"
#include "virtio.hpp"
#include <fs.bragi.hpp>

// Maps mbus IDs to device objects
std::unordered_map<int64_t, std::shared_ptr<GfxDevice>> baseDeviceMap;

// ----------------------------------------------------------------
// GfxDevice.
// ----------------------------------------------------------------

GfxDevice::GfxDevice(std::unique_ptr<virtio_core::Transport> transport)
: _transport{std::move(transport)}, _claimedDevice{false} {
	_backingPool = std::make_unique<BackingPool>(&_transport->dmaRealm_);
	syncobjSupport = true;
}

// ----------------------------------------------------------------
// BackingPool.
// ----------------------------------------------------------------

namespace {

size_t backingBytes(size_t size, size_t count) {
	return (size * count + 0xFFF) & ~size_t{0xFFF};
}

} // namespace

arch::dma_ptr BackingPool::allocate(size_t size, size_t count, size_t align) {
	assert(align <= 0x1000);
	auto bytes = backingBytes(size, count);

	HelAllocRestrictions restrictions{};
	restrictions.addressBits = 64;
	HelHandle memory;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), bytes, 0, &restrictions, &memory));

	auto region = new arch::dma_memory_region{realm_, this, helix::UniqueDescriptor{memory}, 0, bytes,
			static_cast<size_t>(restrictions.addressBits)};
	return {region, 0};
}

void BackingPool::deallocate(arch::dma_ptr ptr, size_t, size_t, size_t) {
	auto region = static_cast<arch::dma_memory_region *>(ptr.region());
	assert(!ptr.offset());
	// ~dma_memory_region() unmaps the region from the CPU and from all DMA spaces.
	delete region;
}

async::result<std::unique_ptr<drm_core::Configuration>> GfxDevice::initialize() {
	if(_transport->checkDeviceFeature(VIRTIO_GPU_F_VIRGL)) {
		_transport->acknowledgeDriverFeature(VIRTIO_GPU_F_VIRGL);
		_virgl3D = true;
	}

	if(_transport->checkDeviceFeature(VIRTIO_GPU_F_EDID))
		_transport->acknowledgeDriverFeature(VIRTIO_GPU_F_EDID);

	if(_transport->checkDeviceFeature(VIRTIO_GPU_F_CONTEXT_INIT)) {
		_transport->acknowledgeDriverFeature(VIRTIO_GPU_F_CONTEXT_INIT);
		_hasContextInit = true;
	}

	if(_transport->checkDeviceFeature(VIRTIO_GPU_F_RESOURCE_BLOB)) {
		_transport->acknowledgeDriverFeature(VIRTIO_GPU_F_RESOURCE_BLOB);
		_hasResourceBlob = true;

		auto region = _transport->sharedMemoryRegion(VIRTIO_GPU_SHM_ID_HOST_VISIBLE);
		if(region && region->size >= kHelPageSize && !(region->offset & (kHelPageSize - 1))) {
			// range_allocator manages a power-of-two range: use the largest one that fits.
			_hostVisibleRegion = region;
			_hostVisibleAllocator.emplace(std::bit_width(region->size) - 1, kHelPageShift);
			std::cout << "gfx/virtio: Host-visible region of " << (region->size >> 20)
					<< " MiB" << std::endl;
		}
	}

	_transport->finalizeFeatures();
	_transport->claimQueues(2);

	_controlQ = co_await _transport->setupQueue(0);
	_cursorQ = co_await _transport->setupQueue(1);

	// This driver runs on a single thread, so both queues share one interrupt.
	async::detach(_controlQ->serviceQueue());
	async::detach(_cursorQ->serviceQueue());

	_transport->runDevice();

	if(_virgl3D)
		co_await _queryCapsets();

	std::vector<drm_core::Assignment> assignments;

	setupMinDimensions(64, 64);
	setupMaxDimensions(5120, 2160);

	auto num_scanouts = static_cast<uint32_t>(_transport->space().load(spec::cfg::numScanouts));
	for(size_t i = 0; i < num_scanouts; i++) {
		auto plane = std::make_shared<Plane>(this, i, Plane::PlaneType::PRIMARY);
		auto crtc = std::make_shared<Crtc>(this, i, plane);
		auto encoder = std::make_shared<Encoder>(this);

		plane->setupWeakPtr(plane);
		plane->setupState(plane);
		crtc->setupWeakPtr(crtc);
		crtc->setupState(crtc);
		encoder->setupWeakPtr(encoder);

		plane->setupPossibleCrtcs({crtc.get()});

		encoder->setupPossibleCrtcs({crtc.get()});
		encoder->setupPossibleClones({encoder.get()});
		encoder->setCurrentCrtc(crtc.get());

		registerObject(plane.get());
		registerObject(crtc.get());
		registerObject(encoder.get());

		assignments.push_back(drm_core::Assignment::withInt(crtc, activeProperty(), 0));

		assignments.push_back(drm_core::Assignment::withInt(plane, planeTypeProperty(), 1));
		assignments.push_back(drm_core::Assignment::withModeObj(plane, crtcIdProperty(), nullptr));
		assignments.push_back(drm_core::Assignment::withInt(plane, srcHProperty(), 0));
		assignments.push_back(drm_core::Assignment::withInt(plane, srcWProperty(), 0));
		assignments.push_back(drm_core::Assignment::withInt(plane, crtcHProperty(), 0));
		assignments.push_back(drm_core::Assignment::withInt(plane, crtcWProperty(), 0));
		assignments.push_back(drm_core::Assignment::withInt(plane, srcXProperty(), 0));
		assignments.push_back(drm_core::Assignment::withInt(plane, srcYProperty(), 0));
		assignments.push_back(drm_core::Assignment::withInt(plane, crtcXProperty(), 0));
		assignments.push_back(drm_core::Assignment::withInt(plane, crtcYProperty(), 0));
		assignments.push_back(drm_core::Assignment::withModeObj(plane, fbIdProperty(), nullptr));

		setupCrtc(crtc.get());
		setupEncoder(encoder.get());

		_theCrtcs[i] = crtc;
		_theEncoders[i] = encoder;
		_thePlanes[i] = plane;
	}

	auto info = co_await Cmd::getDisplayInfo(this);

	for(size_t i = 0; i < 16; i++) {
		if(info.pmodes[i].enabled) {
			auto connector = std::make_shared<Connector>(this);
			connector->setupWeakPtr(connector);
			connector->setupState(connector);

			auto crtc = _theCrtcs[i];

			connector->setupPossibleEncoders({_theEncoders[i].get()});
			connector->setCurrentEncoder(_theEncoders[i].get());
			connector->setCurrentStatus(1);
			connector->setupPhysicalDimensions(306, 230);
			connector->setupSubpixel(0);
			connector->setConnectorType(DRM_MODE_CONNECTOR_VIRTUAL);

			registerObject(connector.get());
			attachConnector(connector.get());

			assignments.push_back(drm_core::Assignment::withInt(crtc->primaryPlane()->sharedModeObject(), srcWProperty(), info.pmodes[i].r.width << 16));
			assignments.push_back(drm_core::Assignment::withInt(crtc->primaryPlane()->sharedModeObject(), srcHProperty(), info.pmodes[i].r.height << 16));
			assignments.push_back(drm_core::Assignment::withInt(crtc->primaryPlane()->sharedModeObject(), crtcWProperty(), info.pmodes[i].r.width));
			assignments.push_back(drm_core::Assignment::withInt(crtc->primaryPlane()->sharedModeObject(), crtcHProperty(), info.pmodes[i].r.height));

			assignments.push_back(drm_core::Assignment::withInt(connector, dpmsProperty(), 3));
			assignments.push_back(drm_core::Assignment::withModeObj(connector, crtcIdProperty(), nullptr));

			std::vector<drm_mode_modeinfo> supported_modes;
			drm_core::addDmtModes(supported_modes, info.pmodes[i].r.width,
					info.pmodes[i].r.height);
			connector->setModeList(supported_modes);

			_activeConnectors[i] = connector;
		}
	}

	auto config = createConfiguration();
	auto state = atomicState();
	assert(config->capture(assignments, state));
	config->commit(std::move(state));

	co_return config;
}

std::unique_ptr<drm_core::Configuration> GfxDevice::createConfiguration() {
	return std::make_unique<Configuration>(this);
}

std::expected<std::shared_ptr<drm_core::FrameBuffer>, managarm::fs::Errors>
GfxDevice::createFrameBuffer(std::shared_ptr<drm_core::BufferObject> base_bo,
		uint32_t width, uint32_t, uint32_t, uint32_t pitch, uint64_t mod) {
	auto bo = std::static_pointer_cast<GfxDevice::BufferObject>(base_bo);

	if(mod != DRM_FORMAT_MOD_LINEAR || pitch % 4 || pitch / 4 < width)
		return std::unexpected{managarm::fs::Errors::ILLEGAL_ARGUMENT};

	auto fb = std::make_shared<FrameBuffer>(this, std::move(bo));
	fb->setupWeakPtr(fb);
	registerObject(fb.get());
	return fb;
}

arch::dma_buffer GfxDevice::allocateBacking(size_t size) {
	return arch::dma_buffer{_backingPool.get(), size, 0x1000};
}

std::tuple<int, int, int> GfxDevice::driverVersion() {
	// Like on Linux; Mesa's virgl driver only uses fence FDs from version 0.1 on.
	return {0, 1, 0};
}

std::tuple<std::string, std::string, std::string> GfxDevice::driverInfo() {
	return {"virtio_gpu", "virtio GPU", "0"};
}

std::pair<std::shared_ptr<drm_core::BufferObject>, uint32_t>
GfxDevice::createDumb(uint32_t width, uint32_t height, uint32_t bpp) {
	auto size = ((width * height * bpp / 8) + (kHelPageSize - 1)) & ~(kHelPageSize - 1);

	auto bo = createBufferObject<BufferObject>(this, _nextResourceId++, allocateBacking(size), size,
			width, height, false);
	uint32_t pitch = width * bpp / 8;

	BufferObject::initHw2d(bo);
	return std::make_pair(bo, pitch);
}

// ----------------------------------------------------------------
// GfxDevice::Configuration.
// ----------------------------------------------------------------

bool GfxDevice::Configuration::capture(std::vector<drm_core::Assignment> assignment, std::unique_ptr<drm_core::AtomicState> &state) {
	for(auto &assign : assignment) {
		assert(assign.property->validate(assign));
		assign.property->writeToState(assign, state);
	}

	auto crtc_states = state->crtc_states();

	for(auto pair : crtc_states) {
		auto cs = pair.second;
		auto pps = state->plane(cs->crtc().lock()->primaryPlane()->id());

		if(cs->modeChanged && cs->mode != nullptr) {
			drm_mode_modeinfo mode_info;
			memcpy(&mode_info, cs->mode->data(), sizeof(drm_mode_modeinfo));
			pps->src_h = mode_info.vdisplay;
			pps->src_w = mode_info.hdisplay;

			// TODO: Check max dimensions: _state[i]->width > 1024 || _state[i]->height > 768
			if(pps->src_w <= 0 || pps->src_h <= 0) {
				return false;
			}
		}
	}

	return true;
}

void GfxDevice::Configuration::dispose() {

}

void GfxDevice::Configuration::commit(std::unique_ptr<drm_core::AtomicState> state) {
	for(auto &[_, cs] : state->crtc_states()) {
		cs->crtc().lock()->setDrmState(cs);
	}

	std::vector<std::shared_ptr<drm_core::PlaneState>> oldPlaneStates;
	for(auto &[_, ps] : state->plane_states()) {
		oldPlaneStates.push_back(ps->plane->drmState());
		ps->plane->setDrmState(ps);
	}

	for(auto &[_, cs] : state->connector_states()) {
		cs->connector->setDrmState(cs);
	}

	_dispatch(std::move(state), std::move(oldPlaneStates));
}

async::detached GfxDevice::Configuration::_dispatch(std::unique_ptr<drm_core::AtomicState> state,
		std::vector<std::shared_ptr<drm_core::PlaneState>> oldPlaneStates) {
	co_await _device->_commitMutex.async_lock();
	frg::unique_lock commitLock{frg::adopt_lock, _device->_commitMutex};

	auto crtc_states = state->crtc_states();

	for(auto pair : crtc_states) {
		auto cs = pair.second;
		auto crtc = cs->crtc().lock();
		auto pps = state->plane(crtc->primaryPlane()->id());

		// The kernel keeps rendering to the firmware framebuffer until the first modeset.
		if(cs->mode == nullptr && !_device->_claimedDevice)
			continue;

		if(!_device->_claimedDevice) {
			co_await _device->_transport->hwDevice().claimDevice();
			_device->_claimedDevice = true;
		}

		if(cs->mode == nullptr) {
			std::cout << "gfx/virtio: Disable scanout" << std::endl;
			co_await Cmd::setScanout(0, 0, 0, 0, _device);

			continue;
		}

		if(pps->fb != nullptr) {
			auto fb = static_pointer_cast<GfxDevice::FrameBuffer>(pps->fb);
			auto scanoutId = static_pointer_cast<GfxDevice::Plane>(pps->plane)->scanoutId();
			auto resourceId = fb->getBufferObject()->resourceId();

			co_await fb->getBufferObject()->wait();

			// 3D resources are rendered on the host, there is nothing to transfer.
			if(!fb->getBufferObject()->is3D())
				co_await Cmd::transferToHost2d(pps->src_w, pps->src_h, resourceId, _device);
			co_await Cmd::setScanout(pps->src_w, pps->src_h, scanoutId, resourceId, _device);
			co_await Cmd::resourceFlush(pps->src_w, pps->src_h, resourceId, _device);
		}
	}

	auto plane_states = state->plane_states();

	for(auto pair : plane_states) {
		auto ps = pair.second;

		if(ps->fb != nullptr) {
			auto fb = static_pointer_cast<GfxDevice::FrameBuffer>(ps->fb);
			auto resourceId = fb->getBufferObject()->resourceId();

			co_await fb->getBufferObject()->wait();

			if(!fb->getBufferObject()->is3D())
				co_await Cmd::transferToHost2d(ps->src_w, ps->src_h, resourceId, _device);

			co_await Cmd::setScanout(ps->src_w, ps->src_h, static_pointer_cast<GfxDevice::Plane>(ps->plane)->scanoutId(), resourceId, _device);
			co_await Cmd::resourceFlush(ps->src_w, ps->src_h, resourceId, _device);
		}
	}

	oldPlaneStates.clear();

	complete();
}

// ----------------------------------------------------------------
// GfxDevice::Connector.
// ----------------------------------------------------------------

GfxDevice::Connector::Connector(GfxDevice *device)
	: drm_core::Connector { device, device->allocator.allocate() } {
//	_encoders.push_back(device->_theEncoder.get());
}

// ----------------------------------------------------------------
// GfxDevice::Encoder.
// ----------------------------------------------------------------

GfxDevice::Encoder::Encoder(GfxDevice *device)
	:drm_core::Encoder { device, device->allocator.allocate() } {
}

// ----------------------------------------------------------------
// GfxDevice::Crtc.
// ----------------------------------------------------------------

GfxDevice::Crtc::Crtc(GfxDevice *device, int id, std::shared_ptr<Plane> plane)
	:drm_core::Crtc { device, device->allocator.allocate() } {
	_device = device;
	_scanoutId = id;
	_primaryPlane = plane;
}

drm_core::Plane *GfxDevice::Crtc::primaryPlane() {
	return _primaryPlane.get();
}

int GfxDevice::Crtc::scanoutId() {
	return _scanoutId;
}

// ----------------------------------------------------------------
// GfxDevice::FrameBuffer.
// ----------------------------------------------------------------

GfxDevice::FrameBuffer::FrameBuffer(GfxDevice *device, std::shared_ptr<GfxDevice::BufferObject> bo)
: drm_core::FrameBuffer{device, device->allocator.allocate()},
  _bo{std::move(bo)},
  _device{device} {}

GfxDevice::BufferObject *GfxDevice::FrameBuffer::getBufferObject() {
	return _bo.get();
}

void GfxDevice::FrameBuffer::notifyDirty() {
	_xferAndFlush();
}

uint32_t GfxDevice::FrameBuffer::getWidth() {
	return _bo->getWidth();
}

uint32_t GfxDevice::FrameBuffer::getHeight() {
	return _bo->getHeight();
}

async::detached GfxDevice::FrameBuffer::_xferAndFlush() {
	if(!_bo->is3D())
		co_await Cmd::transferToHost2d(_bo->getWidth(), _bo->getHeight(), _bo->resourceId(), _device);
	co_await Cmd::resourceFlush(_bo->getWidth(), _bo->getHeight(), _bo->resourceId(), _device);
}

// ----------------------------------------------------------------
// GfxDevice: Plane.
// ----------------------------------------------------------------

GfxDevice::Plane::Plane(GfxDevice *device, int id, PlaneType type)
	:drm_core::Plane { device, device->allocator.allocate(), type } {
	_scanoutId = id;
}

int GfxDevice::Plane::scanoutId() {
	return _scanoutId;
}

// ----------------------------------------------------------------
// GfxDevice: BufferObject.
// ----------------------------------------------------------------

GfxDevice::BufferObject::~BufferObject() {
	if(_blobMem)
		_device->_releaseBlob(_resourceId, _hostOffset, _size);
	else
		_device->_releaseResource(_resourceId, std::move(dmaObject_));
}

std::shared_ptr<drm_core::BufferObject> GfxDevice::BufferObject::sharedBufferObject() {
	return this->shared_from_this();
}

size_t GfxDevice::BufferObject::getSize() {
	return _size;
}

uint32_t GfxDevice::BufferObject::resourceId() {
	return _resourceId;
}

bool GfxDevice::BufferObject::is3D() {
	return _is3D;
}

uint32_t GfxDevice::BufferObject::blobMem() {
	return _blobMem;
}

void GfxDevice::BufferObject::setHostMapping(uint64_t offset, helix::UniqueDescriptor slice) {
	assert(!_hostOffset);
	_hostOffset = offset;
	_hostSlice = std::move(slice);
}

arch::dma_buffer_view GfxDevice::BufferObject::backing() {
	return dmaObject_.subview(0, _size);
}

void GfxDevice::BufferObject::markCreated() {
	_jump.raise();
}

async::result<void> GfxDevice::BufferObject::wait() {
	return async::make_result(_jump.wait());
}

std::pair<helix::BorrowedDescriptor, uint64_t> GfxDevice::BufferObject::getMemory() {
	if(_blobMem) {
		// Blobs that are not mappable have no memory.
		if(!_hostSlice)
			return {};
		return {_hostSlice, 0};
	}
	auto ptr = dmaObject_.get_dma_ptr();
	auto region = static_cast<arch::dma_memory_region *>(ptr.region());
	auto [memory, regionOffset] = region->getMemory();
	return {memory, regionOffset + ptr.offset()};
}

async::detached GfxDevice::BufferObject::initHw2d(std::shared_ptr<BufferObject> self) {
	co_await Cmd::create2d(self->getWidth(), self->getHeight(), self->_resourceId, self->_device);
	co_await Cmd::attachBacking(self->_resourceId, self->backing(), self->_device);

	self->markCreated();
}

async::detached GfxDevice::_releaseResource(uint32_t resourceId, [[maybe_unused]] arch::dma_buffer backing) {
	co_await Cmd::detachBacking(resourceId, this);
	co_await Cmd::resourceUnref(resourceId, this);
	// backing is freed here, after the host no longer references it.
}

// ----------------------------------------------------------------
// Freestanding PCI discovery functions.
// ----------------------------------------------------------------

async::result<protocols::svrctl::Error> doBind(mbus_ng::Entity hwEntity) {
	protocols::hw::Device hwDevice((co_await hwEntity.getRemoteLane()).unwrap());
	auto transport = co_await virtio_core::discover(std::move(hwDevice),
			virtio_core::DiscoverMode::modernOnly);
	if(!transport)
		co_return protocols::svrctl::Error::deviceNotSupported;

	auto gfxDevice = std::make_shared<GfxDevice>(std::move(transport));
	auto config = co_await gfxDevice->initialize();

	// Create an mbus object for the device.
	mbus_ng::Properties descriptor{
		{"drvcore.mbus-parent", mbus_ng::StringItem{std::to_string(hwEntity.id())}},
		{"unix.subsystem", mbus_ng::StringItem{"drm"}},
		{"unix.devname", mbus_ng::StringItem{"dri/card"}}
	};

	co_await config->waitForCompletion();

	auto gfxEntity = (co_await mbus_ng::Instance::global().createEntity(
		"gfx_virtio", descriptor)).unwrap();

	[] (auto device, mbus_ng::EntityManager entity) -> async::detached {
		while (true) {
			auto [localLane, remoteLane] = helix::createStream();

			// If this fails, too bad!
			(void)(co_await entity.serveRemoteLane(std::move(remoteLane)));

			drm_core::serveDrmDevice(device, std::move(localLane));
		}
	}(gfxDevice, std::move(gfxEntity));

	baseDeviceMap.insert({hwEntity.id(), gfxDevice});
	co_return protocols::svrctl::Error::success;
}

async::result<protocols::svrctl::Error> bindDevice(int64_t base_id) {
	std::cout << "gfx/virtio: Binding to device " << base_id << std::endl;
	auto hwEntity = co_await mbus_ng::Instance::global().getEntity(base_id);

	// Do not bind to devices that are already bound to this driver.
	if(baseDeviceMap.find(hwEntity.id()) != baseDeviceMap.end())
		co_return protocols::svrctl::Error::success;

	// Make sure that we only bind to supported devices.
	auto properties = (co_await hwEntity.getProperties()).unwrap();
	if(auto vendor_str = std::get_if<mbus_ng::StringItem>(&properties["pci-vendor"]);
			!vendor_str || vendor_str->value != "1af4")
		co_return protocols::svrctl::Error::deviceNotSupported;
	if(auto device_str = std::get_if<mbus_ng::StringItem>(&properties["pci-device"]);
			!device_str || device_str->value != "1050")
		co_return protocols::svrctl::Error::deviceNotSupported;

	co_return co_await doBind(std::move(hwEntity));
}

static constexpr protocols::svrctl::ControlOperations controlOps = {
	.bind = bindDevice
};

int main() {
	std::cout << "gfx/virtio: Starting driver" << std::endl;

	// Create this thread's run queue before starting coroutines on it.
	helix::Dispatcher::global();
	async::detach(protocols::svrctl::serveControl(&controlOps));
	async::run_forever(helix::currentDispatcher);
}

