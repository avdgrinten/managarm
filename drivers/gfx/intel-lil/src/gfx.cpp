#include <algorithm>
#include <bit>
#include <optional>
#include <print>
#include <span>
#include <vector>

#include <arch/cache.hpp>
#include <arch/dma_structs.hpp>
#include <core/process-data.hpp>
#include <frg/bitops.hpp>
#include <frg/mutex.hpp>
#include <helix/timer.hpp>
#include <lil/imports.h>
#include <lil/intel.h>
#include <protocols/svrctl/server.hpp>

#include "debug.hpp"
#include "gfx.hpp"

namespace {

// The connection states of libdrm's drmModeConnection.
constexpr uint32_t connectorConnected = 1;
constexpr uint32_t connectorDisconnected = 2;

// How often and how long a commit polls for its flips to take effect, in nanoseconds. The timeout is
// longer than a frame at the lowest refresh rate of a panel.
constexpr uint64_t flipPollInterval = 500'000;
constexpr uint64_t flipTimeout = 100'000'000;

// The strides, in bytes, that primary planes can scan out. Only GPUs without an aperture take more
// than 32 KiB.
constexpr uint32_t pitchAlignment = 64;
constexpr uint32_t maxPitchAperture = 32 * 1024;
constexpr uint32_t maxPitch = 128 * 1024;

// Primary planes ignore the alpha channel.
constexpr uint32_t opaqueFormat(uint32_t format) {
	switch (format) {
		case DRM_FORMAT_ARGB8888:
			return DRM_FORMAT_XRGB8888;
		case DRM_FORMAT_ABGR8888:
			return DRM_FORMAT_XBGR8888;
		default:
			return format;
	}
}

// lil's sync polarities, as read from the EDID.
constexpr int lilSyncUnspecified = 0;
constexpr int lilSyncNegative = 1;

drm_mode_modeinfo toDrmMode(const LilModeInfo &lil) {
	drm_mode_modeinfo r{};
	r.clock = lil.clock;
	r.hdisplay = static_cast<uint16_t>(lil.hactive);
	r.hsync_start = static_cast<uint16_t>(lil.hsyncStart);
	r.hsync_end = static_cast<uint16_t>(lil.hsyncEnd);
	r.htotal = static_cast<uint16_t>(lil.htotal);
	r.vdisplay = static_cast<uint16_t>(lil.vactive);
	r.vsync_start = static_cast<uint16_t>(lil.vsyncStart);
	r.vsync_end = static_cast<uint16_t>(lil.vsyncEnd);
	r.vtotal = static_cast<uint16_t>(lil.vtotal);

	uint64_t pixels = uint64_t{r.htotal} * r.vtotal;
	if (pixels)
		r.vrefresh = static_cast<uint32_t>((uint64_t{r.clock} * 1000 + pixels / 2) / pixels);

	// Without a polarity in the EDID, keep what was reported before lil knew it.
	r.flags |= lil.hsyncPolarity == lilSyncNegative ? DRM_MODE_FLAG_NHSYNC : DRM_MODE_FLAG_PHSYNC;
	r.flags |= lil.vsyncPolarity == lilSyncNegative || lil.vsyncPolarity == lilSyncUnspecified
	               ? DRM_MODE_FLAG_NVSYNC
	               : DRM_MODE_FLAG_PVSYNC;

	r.type = DRM_MODE_TYPE_DRIVER;
	auto name = std::to_string(r.hdisplay) + "x" + std::to_string(r.vdisplay);
	strncpy(r.name, name.c_str(), sizeof(r.name) - 1);
	return r;
}

} // namespace

const char *lilErrorName(LilError err) {
	switch (err) {
		case LIL_SUCCESS:
			return "success";
		case LIL_TIMEOUT:
			return "timeout";
		case LIL_INVALID_PLL:
			return "no PLL configuration";
		case LIL_NO_RESOURCES:
			return "out of display resources";
		case LIL_UNSUPPORTED:
			return "unsupported";
	}
	return "unknown error";
}

bool operator==(const LilModeInfo &lil, const drm_mode_modeinfo &drm) {
	return lil.clock == drm.clock && lil.hactive == drm.hdisplay
	       && lil.hsyncStart == drm.hsync_start && lil.hsyncEnd == drm.hsync_end
	       && lil.htotal == drm.htotal && lil.vactive == drm.vdisplay
	       && lil.vsyncStart == drm.vsync_start && lil.vsyncEnd == drm.vsync_end
	       && lil.vtotal == drm.vtotal;
}

GfxDevice::GfxDevice(
    protocols::hw::Device hw_device,
    uint16_t pch_devid,
    bool iommuActive,
    helix::UniqueDescriptor dmaSpace
)
: _hwDevice{std::move(hw_device)},
  _vramAllocator(26, 12),
  _pchDevId{pch_devid},
  dmaSpaceHandle_{std::move(dmaSpace)},
  dmaSpace_{_dmaRealm.attachDmaSpace(dmaSpaceHandle_, iommuActive)} {

  };

async::result<std::unique_ptr<drm_core::Configuration>> GfxDevice::initialize() {
	std::vector<drm_core::Assignment> assignments;

	auto sd = protocols::svrctl::getServerData();
	std::array<uintptr_t, 2> ports = { 0x3C4, 0x3C5 };
	HelHandle handle;
	HEL_CHECK(helAccessIo(sd.hardwareAccess, ports.data(), ports.size(), &handle));
	HEL_CHECK(helEnableIo(handle));

	std::println("gfx/intel-lil: attempting GPU init");
	auto success = lil_init_gpu(&_gpu, &_hwDevice, _pchDevId);
	assert(success);
	std::println("gfx/intel-lil: GPU init done");

	size_t buffer_space;
	if (_gpu->vram) {
		// Dumb buffers are accessed through the aperture, so they can use as much of the GPU
		// address space as the aperture covers.
		apertureHandle_ = co_await _hwDevice.accessBar(2);
		auto pci_info = co_await _hwDevice.getPciInfo();
		buffer_space = pci_info.barInfo[2].length;
	} else {
		// Without an aperture, buffers can use the GPU address space that the GTT covers, up to
		// what is left to the GT.
		buffer_space = std::min<size_t>((_gpu->gtt_size / 8) << 12, gtVaBase);
	}
	assert(buffer_space >= kHelPageSize);
	auto buffer_order = static_cast<unsigned int>(std::bit_width(buffer_space) - 1);
	_vramAllocator = range_allocator{buffer_order, 12};
	std::println(
	    "gfx/intel-lil: {} MiB of GPU address space for buffers", (size_t{1} << buffer_order) >> 20
	);

	gttScratch_ = arch::dma_buffer{&_pool, 0x1000};
	co_await dmaSpace_.ensure_mapped(gttScratch_);
	uintptr_t phys = dmaSpace_.iova_of(gttScratch_);
	gttScratchPhys_ = phys;

	for (size_t i = 0; i < _gpu->gtt_size / 8; i++) {
		_gpu->vmem_map(_gpu, phys, i << 12, patCoherent);
	}

	// startGt() enables the interrupts, whose handler may call into lil through failGt().
	co_await lilMutex_.async_lock();
	frg::unique_lock lilLock{frg::adopt_lock, lilMutex_};
	co_await startGt();

	for (size_t i = 0; i < _gpu->num_connectors; i++) {
		LilConnector *lil_con = &_gpu->connectors[i];

		if constexpr (logLilVerbose)
			printf("gfx/intel-lil: Connector %zd, ID: %u\n", i, lil_con->id);

		if (!lil_con->is_connected) {
			printf("gfx/intel-lil: Connector ID %u cannot be used!\n", lil_con->id);
			continue;
		}

		LilCrtc *lil_crtc = lil_con->crtc;
		assert(lil_crtc);

		auto plane = std::make_shared<Plane>(this, Plane::PlaneType::PRIMARY, &lil_crtc->planes[0]);
		plane->setupWeakPtr(plane);
		plane->setupState(plane);
		plane->updateInFormatsBlob(plane);
		registerObject(plane.get());

		auto crtc = std::make_shared<Crtc>(this, lil_crtc, plane.get());
		crtc->setupWeakPtr(crtc);
		crtc->setupState(crtc);
		registerObject(crtc.get());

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

		plane->setupPossibleCrtcs({crtc.get()});

		setupCrtc(crtc.get());

		crtcs_.push_back(crtc);
		planes_.push_back(plane);

		setupMinDimensions(0, 0);
		setupMaxDimensions(16384, 16384);
		fb2ModifiersSupport = true;

		// Connectors are registered whether or not a display is connected, as probe() picks up
		// displays connected later.
		auto encoder = std::make_shared<Encoder>(this);
		encoder->setupWeakPtr(encoder);
		registerObject(encoder.get());

		auto con = std::make_shared<Connector>(this, lil_con);
		con->setupWeakPtr(con);
		con->setupState(con);
		registerObject(con.get());

		assignments.push_back(drm_core::Assignment::withInt(con, dpmsProperty(), 3));
		assignments.push_back(drm_core::Assignment::withModeObj(con, crtcIdProperty(), nullptr));

		encoder->setCurrentCrtc(crtc.get());
		encoder->setupPossibleCrtcs({crtc.get()});
		encoder->setupPossibleClones({encoder.get()});
		encoder->setupEncoderType(0);

		con->setupPossibleEncoders({encoder.get()});
		con->setCurrentEncoder(encoder.get());
		con->setupSubpixel(0);

		switch (lil_con->type) {
			case EDP:
				con->setConnectorType(DRM_MODE_CONNECTOR_eDP);
				break;
			case DISPLAYPORT:
				con->setConnectorType(DRM_MODE_CONNECTOR_DisplayPort);
				break;
			case HDMI:
				con->setConnectorType(DRM_MODE_CONNECTOR_HDMIA);
				break;
			case LVDS:
				con->setConnectorType(DRM_MODE_CONNECTOR_LVDS);
				break;
		}

		con->refresh();

		setupEncoder(encoder.get());
		attachConnector(con.get());

		encoders_.push_back(encoder);
		connectors_.push_back(con);

		lil_crtc->shutdown(_gpu, lil_crtc);
	}

	if (gtUsable_)
		co_await logFrequency();

	lilLock.unlock();

	auto config = createConfiguration();
	auto state = atomicState();
	auto captured = config->capture(assignments, state);
	assert(captured);
	config->commit(std::move(state));

	co_return std::move(config);
}

std::unique_ptr<drm_core::Configuration> GfxDevice::createConfiguration() {
	return std::make_unique<Configuration>(this);
}

std::pair<std::shared_ptr<drm_core::BufferObject>, uint32_t>
GfxDevice::createDumb(uint32_t width, uint32_t height, uint32_t bpp) {
	size_t pitch = frg::align_up(width * (bpp / 8), 64);
	size_t size = height * pitch;
	size_t mappingSize = frg::align_up(size, kHelPageSize);

	auto freeVa = _vramAllocator.try_allocate(size);
	if (!freeVa)
		return {nullptr, 0};
	auto gpuVa = *freeVa;

	if (!_gpu->vram) {
		HelHandle memoryHandle;
		HEL_CHECK(helAllocateMemory(
		    core::getProcessHierarchy(), mappingSize, 0, nullptr, &memoryHandle
		));
		helix::UniqueDescriptor memory{memoryHandle};
		auto pages = _dmaRealm.importMemory(helix::BorrowedDescriptor{memory}, 0, mappingSize);

		async::run(dmaSpace_.ensure_mapped(pages.view()), helix::currentDispatcher);

		auto buffer = createBufferObject<GfxDevice::BufferObject>(
		    this, gpuVa, std::move(pages), std::move(memory), width, height, size
		);
		return std::make_pair(std::move(buffer), pitch);
	}

	auto dmaBuffer = arch::dma_buffer{&_pool, mappingSize, 0x1000};

	async::run(dmaSpace_.ensure_mapped(dmaBuffer), helix::currentDispatcher);
	for (size_t page = 0; page < mappingSize; page += 0x1000) {
		auto phys = dmaSpace_.iova_of(dmaBuffer.subview(page, 0x1000));

		_gpu->vmem_map(_gpu, phys, gpuVa + page, patUncached);
	}

	HelHandle sliceHandle;
	HEL_CHECK(helCreateSliceView(
	    apertureHandle_.getHandle(), gpuVa, mappingSize, kHelSliceCacheWriteCombine, &sliceHandle
	));
	helix::UniqueDescriptor apertureMemoryView{sliceHandle};

	auto buffer = createBufferObject<GfxDevice::BufferObject>(
	    this, gpuVa, std::move(dmaBuffer), std::move(apertureMemoryView), width, height, size
	);

	return std::make_pair(std::move(buffer), pitch);
}

std::expected<std::shared_ptr<drm_core::FrameBuffer>, managarm::fs::Errors> GfxDevice::createFrameBuffer(
    std::shared_ptr<drm_core::BufferObject> base_bo,
    uint32_t width,
    uint32_t height,
    uint32_t format,
    uint32_t pitch,
    uint64_t modifier
) {
	bool supported = std::ranges::any_of(planes_, [&](const auto &plane) {
		return std::ranges::contains(plane->getFormats(), opaqueFormat(format));
	});
	auto bo = std::static_pointer_cast<GfxDevice::BufferObject>(base_bo);
	if (!supported || modifier != DRM_FORMAT_MOD_LINEAR || pitch % pitchAlignment
	    || pitch > (_gpu->vram ? maxPitchAperture : maxPitch))
		return std::unexpected{managarm::fs::Errors::ILLEGAL_ARGUMENT};
	if (auto mapped = bo->mapForScanout(); !mapped)
		return std::unexpected{mapped.error()};

	auto fb = std::make_shared<FrameBuffer>(this, bo, width, height, pitch);
	fb->setupWeakPtr(fb);
	registerObject(fb.get());

	fb->setFormat(format);

	return fb;
}

// returns major, minor, patchlvl
std::tuple<int, int, int> GfxDevice::driverVersion() { return {1, 0, 0}; }

// returns name, desc, date
std::tuple<std::string, std::string, std::string> GfxDevice::driverInfo() {
	// Mesa selects its backend by the name.
	return {offersEngines() ? "xe" : "intel-lil", "Intel GPU driver based on lil", "0"};
}

bool GfxDevice::Configuration::capture(
    std::vector<drm_core::Assignment> assignment, std::unique_ptr<drm_core::AtomicState> &state
) {
	if (logLilVerbose)
		std::cout << "gfx/intel-lil: Configuration capture" << std::endl;

	for (auto &assign : assignment) {
		if (!assign.property->validate(assign))
			return false;
		assign.property->writeToState(assign, state);
	}

	auto gpu = _device->_gpu;

	// Every CRTC that is active after this commit, with its mode. CRTCs that the commit does not
	// touch keep their current state.
	std::vector<LilCrtc *> lil_crtcs;
	std::vector<LilModeInfo> lil_modes;
	for (auto &crtc : _device->crtcs_) {
		auto it = state->crtc_states().find(crtc->id());
		bool touched = it != state->crtc_states().end();
		auto crtc_state = touched ? it->second : crtc->drmState();

		if (bool(crtc_state->mode) != crtc_state->active)
			return false;
		if (!crtc_state->active)
			continue;

		auto drm_mode = reinterpret_cast<const drm_mode_modeinfo *>(crtc_state->mode->data());

		// CRTCs whose mode stays keep lil's mode from their last modeset.
		auto lil_mode = crtc->_lil->current_mode;
		// Only modes that the connector reported can be set.
		if (touched && (crtc_state->modeChanged || crtc_state->activeChanged)) {
			auto con = _device->connectorOf(crtc->_lil);
			auto new_mode = con ? con->lilModeOf(*drm_mode) : std::nullopt;
			if (!new_mode) {
				std::println(
				    "gfx/intel-lil: rejecting mode {}x{} at {} kHz, which the connector does not "
				    "support",
				    drm_mode->hdisplay,
				    drm_mode->vdisplay,
				    drm_mode->clock
				);
				return false;
			}
			lil_mode = *new_mode;
		}

		lil_crtcs.push_back(crtc->_lil);
		lil_modes.push_back(lil_mode);

		// lil's planes always show the start of the buffer on the entire CRTC. Compositors try
		// buffers of clients in other ways and depend on the error.
		auto plane = crtc->primaryPlane();
		auto plane_it = state->plane_states().find(plane->id());
		bool plane_touched = plane_it != state->plane_states().end();
		if (!touched && !plane_touched)
			continue;
		auto plane_state = plane_touched ? plane_it->second : plane->drmState();
		if (!plane_state->fb)
			continue;
		const uint32_t width = drm_mode->hdisplay;
		const uint32_t height = drm_mode->vdisplay;
		if (plane_state->src_x || plane_state->src_y || plane_state->crtc_x || plane_state->crtc_y
		    || plane_state->src_w != width || plane_state->src_h != height
		    || plane_state->crtc_w != width || plane_state->crtc_h != height
		    || plane_state->fb->getWidth() < width || plane_state->fb->getHeight() < height)
			return false;
	}

	// lil knows whether the hardware can drive all of the modes at once.
	if (gpu->check_modeset) {
		auto err = gpu->check_modeset(gpu, lil_crtcs.size(), lil_crtcs.data(), lil_modes.data());
		if (err != LIL_SUCCESS) {
			std::println("gfx/intel-lil: rejecting modeset: {}", lilErrorName(err));
			return false;
		}
	}

	return true;
}

void GfxDevice::Configuration::dispose() {}

void GfxDevice::Configuration::commit(std::unique_ptr<drm_core::AtomicState> state) {
	_doCommit(std::move(state));
}

GfxDevice::Configuration::~Configuration() { *alive_ = false; }

async::detached GfxDevice::Configuration::_doCommit(std::unique_ptr<drm_core::AtomicState> state) {
	// Only complete() may touch the configuration after the first suspension.
	auto device = _device;
	auto alive = alive_;
	auto gpu = device->_gpu;

	// crtcs_ is sorted by ID; the common order keeps commits from deadlocking.
	std::vector<frg::unique_lock<async::mutex>> commitLocks;
	for (auto &crtc : device->crtcs_) {
		if (!device->touchesCrtc(*state, crtc.get()))
			continue;
		co_await crtc->commitMutex_.async_lock();
		commitLocks.emplace_back(frg::adopt_lock, crtc->commitMutex_);
	}

	// The engines may still render to the new buffers. This comes first, as other calls into lil do
	// not have to wait for them.
	bool waited = false;
	for (auto &[id, plane_state] : state->plane_states()) {
		auto fb = std::static_pointer_cast<GfxDevice::FrameBuffer>(plane_state->fb);
		if (!fb || fb->getBufferObject()->pendingFences(false).empty())
			continue;
		co_await fb->getBufferObject()->waitFences(false);
		waited = true;
	}
	// Fences resume the commit from within the handler of the GT's interrupts, which must not have
	// to wait for a modeset.
	if (waited)
		co_await helix::sleepFor(0);

	co_await device->lilMutex_.async_lock();
	frg::unique_lock lilLock{frg::adopt_lock, device->lilMutex_};

	auto update_surface = [&](GfxDevice::Plane *plane, GfxDevice::FrameBuffer *fb) {
		if (!fb || !fb->getBufferObject())
			return;
		fb->getBufferObject()->flushForScanout();
		LilPlane *lil_plane = plane->_lil;
		if (!lil_plane->update_surface(
		        gpu, lil_plane, fb->getBufferObject()->getAddress(), fb->getPitch()
		    ))
			lil_panic("primary plane update failed");
	};
	// The planes whose surface the CRTCs below set up.
	std::vector<GfxDevice::Plane *> updated_planes;

	// Disable every CRTC whose mode changes first, so that the CRTCs being enabled find the pipes
	// and PLLs that the others give up.
	for (auto [id, crtc_state] : state->crtc_states()) {
		auto crtc = std::static_pointer_cast<GfxDevice::Crtc>(crtc_state->crtc().lock());
		if (!crtc || !(crtc_state->modeChanged || crtc_state->activeChanged))
			continue;

		crtc->_lil->shutdown(gpu, crtc->_lil);
	}

	for (auto [id, crtc_state] : state->crtc_states()) {
		auto crtc = std::static_pointer_cast<GfxDevice::Crtc>(crtc_state->crtc().lock());
		if (!crtc)
			continue;

		auto plane = static_cast<GfxDevice::Plane *>(crtc->primaryPlane());
		LilCrtc *lil_crtc = crtc->_lil;
		auto con = device->connectorOf(lil_crtc);
		LilPlane *lil_plane = plane->_lil;
		// The plane itself has the framebuffer of whatever was captured last.
		auto plane_state = state->plane_states().find(plane->id());
		auto fb = std::static_pointer_cast<GfxDevice::FrameBuffer>(
		    plane_state != state->plane_states().end() ? plane_state->second->fb
		                                               : plane->drmState()->fb
		);

		auto new_mode = crtc_state->mode;
		auto drm_mode = new_mode
		                    ? reinterpret_cast<const struct drm_mode_modeinfo *>(new_mode->data())
		                    : nullptr;
		// capture() rejects an active CRTC without a mode, and the other way around.
		assert(bool(drm_mode) == crtc_state->active);

		if ((crtc_state->modeChanged || crtc_state->activeChanged) && crtc_state->active) {
			if (!con->_lil->is_connected(gpu, con->_lil)) {
				std::println("gfx/intel-lil: Connector ID {} was disconnected", con->_lil->id);
				continue;
			}

			auto mode = con->lilModeOf(*drm_mode);
			if (!mode) {
				std::println(
				    "gfx/intel-lil: Connector ID {} no longer supports {}x{} at {} kHz",
				    con->_lil->id,
				    drm_mode->hdisplay,
				    drm_mode->vdisplay,
				    drm_mode->clock
				);
				continue;
			}
			lil_crtc->current_mode = *mode;

			lil_plane->enabled = true;
			if (fb)
				lil_plane->pixel_format = fb->format();

			auto err = lil_crtc->commit_modeset(gpu, lil_crtc);
			if (err != LIL_SUCCESS) {
				std::println(
				    "gfx/intel-lil: modeset on CRTC {} failed: {}", crtc->id(), lilErrorName(err)
				);
				lil_plane->enabled = false;
				continue;
			}

			if constexpr (logLilVerbose)
				printf(
				    "gfx/intel-lil: mode %ux%u has been set on CRTC %u\n",
				    drm_mode->hdisplay,
				    drm_mode->vdisplay,
				    crtc->id()
				);
		}

		update_surface(plane, fb.get());
		updated_planes.push_back(plane);
	}

	// Page flips only change the state of a plane, not that of its CRTC.
	for (auto [id, plane_state] : state->plane_states()) {
		auto plane = std::static_pointer_cast<GfxDevice::Plane>(plane_state->plane);
		if (std::ranges::contains(updated_planes, plane.get()))
			continue;
		update_surface(plane.get(), static_cast<GfxDevice::FrameBuffer *>(plane_state->fb.get()));
		updated_planes.push_back(plane.get());
	}

	// update_pending() only reads the state of its plane, so other calls may be in progress.
	lilLock.unlock();

	// Clients reuse the buffers of the previous state once the commit completes, so it completes
	// once the planes have stopped scanning them out.
	for (auto plane : updated_planes) {
		LilPlane *lil_plane = plane->_lil;
		if (!lil_plane->update_pending)
			continue;
		uint64_t waited = 0;
		while (lil_plane->update_pending(gpu, lil_plane)) {
			if (waited >= flipTimeout) {
				std::println("gfx/intel-lil: plane {} did not latch its new surface", plane->id());
				break;
			}
			co_await helix::sleepFor(flipPollInterval);
			waited += flipPollInterval;
		}
	}

	for (auto [_, plane_state] : state->plane_states()) {
		plane_state->plane->setDrmState(plane_state);
	}

	for (auto [_, crtc_state] : state->crtc_states()) {
		crtc_state->crtc().lock()->setDrmState(crtc_state);
	}

	for (auto [_, connector_state] : state->connector_states()) {
		connector_state->connector->setDrmState(connector_state);
	}

	if (*alive)
		complete();

	co_return;
}

GfxDevice::Crtc::Crtc(GfxDevice *device, LilCrtc *lil, Plane *primary)
: drm_core::Crtc{device, device->allocator.allocate()},
  _lil{lil},
  _primaryPlane{primary} {
	_device = device;
}

drm_core::Plane *GfxDevice::Crtc::primaryPlane() { return _primaryPlane; }

GfxDevice::Connector::Connector(GfxDevice *device, LilConnector *lil)
: drm_core::Connector{device, device->allocator.allocate()},
  _lil{lil},
  _device{device} {}

void GfxDevice::Connector::refresh() {
	auto gpu = _device->_gpu;
	bool connected = _lil->is_connected(gpu, _lil);

	std::vector<drm_mode_modeinfo> modes;
	std::vector<LilModeInfo> lil_modes;
	uint32_t width_mm = 0;
	uint32_t height_mm = 0;
	if (connected && _lil->get_connector_info) {
		auto info = _lil->get_connector_info(gpu, _lil);
		for (auto &mode : std::span{info.modes, info.num_modes}) {
			if (!mode.hactive || !mode.vactive || !mode.clock)
				continue;

			if constexpr (logLilVerbose)
				printf("\tmode %dx%d clock %u\n", mode.hactive, mode.vactive, mode.clock);

			auto drm_mode = toDrmMode(mode);
			// lil lists the preferred mode first.
			if (modes.empty()) {
				drm_mode.type |= DRM_MODE_TYPE_PREFERRED;
				width_mm = mode.horizontalMm;
				height_mm = mode.verticalMm;
			}
			modes.push_back(drm_mode);
			lil_modes.push_back(mode);
		}
		lil_free(info.modes);
	}

	setModeList(std::move(modes));
	lilModes_ = std::move(lil_modes);
	setupPhysicalDimensions(width_mm, height_mm);
	setCurrentStatus(connected ? connectorConnected : connectorDisconnected);
}

async::result<void> GfxDevice::Connector::probe() {
	co_await _device->lilMutex_.async_lock();
	frg::unique_lock lilLock{frg::adopt_lock, _device->lilMutex_};

	refresh();
}

std::optional<LilModeInfo> GfxDevice::Connector::lilModeOf(const drm_mode_modeinfo &drm_mode) {
	auto mode =
	    std::ranges::find_if(lilModes_, [&](const LilModeInfo &m) { return m == drm_mode; });
	if (mode == lilModes_.end())
		return std::nullopt;
	return *mode;
}

GfxDevice::Connector *GfxDevice::connectorOf(LilCrtc *crtc) {
	for (auto &con : connectors_) {
		if (con->_lil == crtc->connector)
			return con.get();
	}
	return nullptr;
}

bool GfxDevice::touchesCrtc(drm_core::AtomicState &state, Crtc *crtc) {
	auto con = connectorOf(crtc->_lil);
	return state.crtc_states().contains(crtc->id())
	       || state.plane_states().contains(crtc->primaryPlane()->id())
	       || (con && state.connector_states().contains(con->id()));
}

GfxDevice::Plane::Plane(GfxDevice *device, PlaneType type, LilPlane *lil)
: drm_core::Plane{device, device->allocator.allocate(), type},
  _lil{lil} {
	size_t formats = 0;
	uint32_t *base = _lil->get_formats(device->_gpu, &formats);

	clearFormats();

	for (auto s : std::span<uint32_t>{base, formats}) {
		addFormat(s);
	}
}

GfxDevice::Encoder::Encoder(GfxDevice *device)
: drm_core::Encoder{device, device->allocator.allocate()} {}

GfxDevice::FrameBuffer::FrameBuffer(
    GfxDevice *device,
    std::shared_ptr<GfxDevice::BufferObject> bo,
    uint32_t width,
    uint32_t height,
    uint32_t pitch
)
: drm_core::FrameBuffer{device, device->allocator.allocate()},
  _bo{bo},
  _width{width},
  _height{height},
  _pitch{pitch} {}

void GfxDevice::FrameBuffer::notifyDirty() { _bo->flushForScanout(); }

uint32_t GfxDevice::FrameBuffer::getWidth() { return _width; }

uint32_t GfxDevice::FrameBuffer::getHeight() { return _height; }

uint64_t GfxDevice::FrameBuffer::getModifier() { return DRM_FORMAT_MOD_LINEAR; }

GfxDevice::BufferObject *GfxDevice::FrameBuffer::getBufferObject() { return _bo.get(); }

GfxDevice::BufferObject::BufferObject(
    GfxDevice *device,
    GpuAddr gpu_addr,
    Pages pages,
    helix::UniqueDescriptor memory,
    uint32_t width,
    uint32_t height,
    size_t size
)
: drm_core::BufferObject{width, height},
  _device{device},
  _gpuAddr{gpu_addr},
  _size{size},
  cached_{std::holds_alternative<arch::imported_dma_buffer>(pages)},
  memory_{std::move(memory)},
  pages_{std::move(pages)} {
	_size = (_size + (kHelPageSize - 1)) & ~(kHelPageSize - 1);
	// createDumb() maps buffers from the DMA pool.
	if (std::holds_alternative<arch::imported_dma_buffer>(pages_))
		mapIntoGtt(gpu_addr);
}

GfxDevice::BufferObject::BufferObject(
    GfxDevice *device,
    arch::imported_dma_buffer pages,
    helix::UniqueDescriptor memory,
    size_t size,
    bool cached,
    const std::shared_ptr<ClientAddressSpace> &addressSpace
)
: drm_core::BufferObject{0, 0},
  _device{device},
  _size{size},
  cached_{cached},
  forEngines_{true},
  isPrivate_{addressSpace != nullptr},
  addressSpace_{addressSpace},
  memory_{std::move(memory)},
  pages_{std::move(pages)} {}

GfxDevice::BufferObject::~BufferObject() {
	if (forEngines_)
		_device->clientMemory_ -= _size;
	if (!_gpuAddr)
		return;

	// The GTT entries point to the scratch page again before the pages and the range are reused.
	auto gpu = _device->_gpu;
	for (size_t page = 0; page < _size; page += 0x1000)
		gpu->vmem_map(gpu, _device->gttScratchPhys_, *_gpuAddr + page, patCoherent);

	_device->_vramAllocator.free(*_gpuAddr, _size);
}

// Linux: xe/display/xe_display_bo.c, xe_display_bo_framebuffer_init(), and xe/display/xe_fb_pin.c
std::expected<void, managarm::fs::Errors> GfxDevice::BufferObject::mapForScanout() {
	if (_gpuAddr)
		return {};
	// The display engine does not see what the GPU leaves in the CPU's caches.
	if (cached_)
		return std::unexpected{managarm::fs::Errors::ILLEGAL_ARGUMENT};
	auto address = _device->_vramAllocator.try_allocate(_size);
	if (!address)
		return std::unexpected{managarm::fs::Errors::NO_MEMORY};
	mapIntoGtt(*address);
	_gpuAddr = *address;
	return {};
}

void GfxDevice::BufferObject::mapIntoGtt(GpuAddr address) {
	auto gpu = _device->_gpu;
	auto view = std::get<arch::imported_dma_buffer>(pages_).view();
	size_t page = 0;
	_device->dmaSpace_.for_iova_ranges_of(view, [&](uintptr_t iova, size_t length) {
		for (size_t off = 0; off < length; off += 0x1000, page += 0x1000)
			gpu->vmem_map(gpu, iova + off, address + page, patUncached);
	});
}

GpuAddr GfxDevice::BufferObject::getAddress() { return _gpuAddr.value(); }

bool GfxDevice::BufferObject::canBindTo(
    const std::shared_ptr<ClientAddressSpace> &addressSpace
) const {
	return !isPrivate_ || addressSpace_.lock() == addressSpace;
}

std::vector<MemoryRun>
GfxDevice::BufferObject::memoryRuns(uint64_t offset, uint64_t size) const {
	std::vector<MemoryRun> runs;
	// GPUs with an aperture do not offer their engines to clients.
	auto view = std::get<arch::imported_dma_buffer>(pages_).view();
	_device->dmaSpace_.for_iova_ranges_of(
	    view.subview(offset, size),
	    [&](uintptr_t address, size_t length) {
		    runs.push_back({.address = address, .size = length});
	    }
	);
	return runs;
}

std::span<std::byte> GfxDevice::BufferObject::bytes() const {
	auto view = std::get<arch::imported_dma_buffer>(pages_).view();
	return {static_cast<std::byte *>(view.data()), view.size()};
}

void GfxDevice::BufferObject::flushForScanout() {
	if (!_device->_gpu->scanout_needs_flush)
		return;
	// The aperture and the buffers of the engines that can be scanned out are write-combining.
	if (cached_) {
		auto view = std::get<arch::imported_dma_buffer>(pages_).view();
		arch::cache_writeback(reinterpret_cast<uintptr_t>(view.data()), _size);
	}
}

std::shared_ptr<drm_core::BufferObject> GfxDevice::BufferObject::sharedBufferObject() {
	return this->shared_from_this();
}

size_t GfxDevice::BufferObject::getSize() { return _size; }

std::pair<helix::BorrowedDescriptor, uint64_t> GfxDevice::BufferObject::getMemory() {
	return std::make_pair(helix::BorrowedDescriptor{memory_}, 0);
}
