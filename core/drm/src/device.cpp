#include <algorithm>
#include <print>
#include <core/dispatch.hpp>
#include <protocols/posix/data.hpp>

#include "posix.bragi.hpp"

#include "core/drm/core.hpp"
#include "core/drm/device.hpp"
#include "core/drm/debug.hpp"
#include "core/drm/property.hpp"

// ----------------------------------------------------------------
// Device
// ----------------------------------------------------------------

void drm_core::Device::setupCrtc(drm_core::Crtc *crtc) {
	crtc->index = _crtcs.size();
	_crtcs.push_back(crtc);
}

void drm_core::Device::setupEncoder(drm_core::Encoder *encoder) {
	encoder->index = _encoders.size();
	_encoders.push_back(encoder);
}

void drm_core::Device::attachConnector(drm_core::Connector *connector) {
	_connectors.push_back(connector);
}

const std::vector<drm_core::Crtc *> &drm_core::Device::getCrtcs() {
	return _crtcs;
}

const std::vector<drm_core::Encoder *> &drm_core::Device::getEncoders() {
	return _encoders;
}

const std::vector<drm_core::Connector *> &drm_core::Device::getConnectors() {
	return _connectors;
}

void drm_core::Device::registerObject(drm_core::ModeObject *object) {
	_objects.insert({object->id(), object});
}

std::shared_ptr<drm_core::ModeObject> drm_core::Device::findObject(uint32_t id) {
	auto it = _objects.find(id);
	if(it == _objects.end())
		return nullptr;
	return it->second->sharedModeObject();
}

std::shared_ptr<drm_core::Blob> drm_core::Device::registerBlob(std::vector<char> data) {
	uint32_t id = _blobIdAllocator.allocate();
	auto blob = std::make_shared<drm_core::Blob>(data, id);
	_blobs.insert({id, blob});

	return blob;
}

bool drm_core::Device::deleteBlob(uint32_t id) {
	if(_blobs.contains(id)) {
		_blobs.erase(id);
		return true;
	}

	return false;
}

std::shared_ptr<drm_core::Blob> drm_core::Device::findBlob(uint32_t id) {
	auto it = _blobs.find(id);
	if(it == _blobs.end())
		return nullptr;
	return it->second;
}

std::unique_ptr<drm_core::AtomicState> drm_core::Device::atomicState() {
	auto state = AtomicState(this);
	return std::make_unique<drm_core::AtomicState>(state);
}

/**
 * Adds a (credentials, BufferObject) pair to the list of exported BOs for this device
 */
void drm_core::Device::registerBufferObject(std::shared_ptr<drm_core::BufferObject> obj, helix_ng::Credentials creds) {
	_exportedBufferObjects.insert({creds, obj});
}

void drm_core::Device::unregisterBufferObject(helix_ng::Credentials creds) {
	_exportedBufferObjects.erase(creds);
}

/**
 * Retrieves a BufferObject from the list of exported BOs for this device, given the credentials for it
 */
std::shared_ptr<drm_core::BufferObject> drm_core::Device::findBufferObject(helix_ng::Credentials creds) {
	auto it = _exportedBufferObjects.find(creds);
	if(it == _exportedBufferObjects.end())
		return nullptr;
	return it->second;
}

async::result<std::expected<int, managarm::fs::Errors>> drm_core::Device::serveFd(
		helix::BorrowedDescriptor lane, helix_ng::Credentials passthroughCredentials,
		bool closeOnExec) {
	// Request POSIX to register our file as a passthrough file, while giving out a fd we can pass back to our client
	managarm::posix::ServeFdRequest fd_req;
	fd_req.set_passthrough_credentials(passthroughCredentials);
	fd_req.set_close_on_exec(closeOnExec);

	auto fd_ser = fd_req.SerializeAsString();
	auto [offer, send_req, send_handle, recv_resp] = co_await helix_ng::exchangeMsgs(
		_posixLane,
		helix_ng::offer(
			helix_ng::sendBuffer(fd_ser.data(), fd_ser.size()),
			helix_ng::pushDescriptor(lane, kHelRightInvoke | kHelRightManage),
			helix_ng::recvInline())
	);
	HEL_CHECK(offer.error());
	HEL_CHECK(send_req.error());
	HEL_CHECK(send_handle.error());
	HEL_CHECK(recv_resp.error());

	managarm::posix::ServeFdResponse posix_resp;
	posix_resp.ParseFromArray(recv_resp.data(), recv_resp.length());
	recv_resp.reset();

	if(posix_resp.error() == managarm::posix::Errors::NO_FILE_DESCRIPTORS_AVAILABLE)
		co_return std::unexpected{managarm::fs::Errors::NO_FILE_DESCRIPTORS_AVAILABLE};
	if(posix_resp.error() != managarm::posix::Errors::SUCCESS) {
		std::println("\e[31mcore/drm: POSIX failed to install a fd with error {}\e[39m",
				static_cast<int>(posix_resp.error()));
		co_return std::unexpected{managarm::fs::Errors::INTERNAL_ERROR};
	}
	co_return posix_resp.fd();
}

void drm_core::Device::registerSyncFile(SyncFile *file, helix_ng::Credentials creds) {
	auto [it, inserted] = _syncFiles.insert({creds, file});
	assert(inserted);
}

void drm_core::Device::unregisterSyncFile(helix_ng::Credentials creds) {
	_syncFiles.erase(creds);
}

drm_core::SyncFile *drm_core::Device::findSyncFile(helix_ng::Credentials creds) {
	auto it = _syncFiles.find(creds);
	if(it == _syncFiles.end())
		return nullptr;
	return it->second;
}

void drm_core::Device::registerSyncobjFile(SyncobjFile *file, helix_ng::Credentials creds) {
	auto [it, inserted] = _syncobjFiles.insert({creds, file});
	assert(inserted);
}

void drm_core::Device::unregisterSyncobjFile(helix_ng::Credentials creds) {
	_syncobjFiles.erase(creds);
}

drm_core::SyncobjFile *drm_core::Device::findSyncobjFile(helix_ng::Credentials creds) {
	auto it = _syncobjFiles.find(creds);
	if(it == _syncobjFiles.end())
		return nullptr;
	return it->second;
}

smarter::shared_ptr<drm_core::File> drm_core::Device::createFile(std::shared_ptr<Device> self) {
	return smarter::make_shared<File>(std::move(self));
}

uint64_t drm_core::Device::fdPersonality() {
	return posix::fdPersonalityDefault;
}

async::result<void> drm_core::Device::driverIoctl(File &, uint32_t,
		helix_ng::RecvInlineResult, helix::UniqueLane conversation) {
	auto [dismiss] = co_await helix_ng::exchangeMsgs(conversation, helix_ng::dismiss());
	(void)checkClientIpc(dismiss.error());
}

async::result<std::optional<uint64_t>> drm_core::Device::mapBufferObject(
		std::shared_ptr<BufferObject> bo, std::shared_ptr<MappingSpace> space) {
	// Serializes offset allocation and installation such that MAP_DUMB only returns
	// after the BufferObject is installed into space.
	co_await _mmapMutex.async_lock();

	if(!bo->_mmapOffset) {
		if(bo->mappingSize() > (uint64_t{1} << 32)) {
			std::println("\e[31mcore/drm: BufferObject of size {:#x} is too large to be mmap()ed\e[39m",
					bo->getSize());
			_mmapMutex.unlock();
			co_return std::nullopt;
		}
		if(_numMmapSlotsInUse == numMmapSlots - 1) {
			std::println("\e[31mcore/drm: Out of mmap() offsets\e[39m");
			_mmapMutex.unlock();
			co_return std::nullopt;
		}
		bo->_mmapOffset = uint64_t{_mmapSlotAllocator.allocate()} << 32;
		_numMmapSlotsInUse++;
	}
	auto offset = *bo->_mmapOffset;

	auto installed = std::ranges::any_of(bo->_installations, [&] (const auto &installation) {
		return installation.space == space;
	});
	if(!installed)
		co_await bo->installInto(std::move(space), offset);

	_mmapMutex.unlock();
	co_return offset;
}

// posix keeps the owner of a MappingSpace alive while it is mapped, so nothing maps the space anymore.
// Its indirections would only accumulate in BufferObjects that outlive the owner.
async::detached drm_core::Device::retireMappingSpace(std::shared_ptr<MappingSpace> space) {
	// Removing the indirections must complete before the BufferObjects can be released.
	std::vector<std::shared_ptr<BufferObject>> bos;
	for(auto bo : space->_installed)
		bos.push_back(bo->sharedBufferObject());
	space->_installed.clear();

	for(auto &bo : bos) {
		auto it = std::ranges::find_if(bo->_installations, [&] (const auto &installation) {
			return installation.space == space;
		});
		assert(it != bo->_installations.end());
		auto offset = it->offset;
		bo->_installations.erase(it);

		auto result = co_await helix_ng::removeMemoryIndirection(space->memory(),
				offset, bo->mappingSize());
		HEL_CHECK(result.error());
	}
}

void drm_core::Device::releaseBufferObject(BufferObject *bo) {
	// The BufferObject cannot be referenced anymore, so retireMappingSpace() must skip it.
	for(auto &installation : bo->_installations)
		installation.space->_installed.erase(bo);

	if(bo->_installations.empty() && !bo->_mmapOffset) {
		delete bo;
		return;
	}
	finishRelease(bo);
}

// Drivers reuse the memory of a BufferObject in its destructor (e.g., intel-lil hands its GTT range
// to the next BufferObject), so no mapping may reach that memory by then.
// TODO: On Linux, mmap()s keep the BufferObject alive (the VMA holds a reference).
// Here, accesses through mappings that outlive the BufferObject fault.
async::detached drm_core::Device::finishRelease(BufferObject *bo) {
	for(auto &installation : bo->_installations) {
		auto result = co_await helix_ng::removeMemoryIndirection(installation.space->memory(),
				installation.offset, bo->mappingSize());
		HEL_CHECK(result.error());
	}

	if(bo->_mmapOffset) {
		_mmapSlotAllocator.free(*bo->_mmapOffset >> 32);
		_numMmapSlotsInUse--;
	}
	delete bo;
}

void drm_core::Device::setupMinDimensions(uint32_t width, uint32_t height) {
	_minWidth = width;
	_minHeight = height;
}

void drm_core::Device::setupMaxDimensions(uint32_t width, uint32_t height) {
	_maxWidth = width;
	_maxHeight = height;
}

void drm_core::Device::setupCursorDimensions(uint32_t width, uint32_t height) {
	_cursorWidth = width;
	_cursorHeight = height;
}

uint32_t drm_core::Device::getMinWidth() {
	return _minWidth;
}

uint32_t drm_core::Device::getMaxWidth() {
	return _maxWidth;
}

uint32_t drm_core::Device::getMinHeight() {
	return _minHeight;
}

uint32_t drm_core::Device::getMaxHeight() {
	return _maxHeight;
}

uint32_t drm_core::Device::getCursorWidth() {
	return _cursorWidth;
}

uint32_t drm_core::Device::getCursorHeight() {
	return _cursorHeight;
}

bool drm_core::Device::getAddFb2ModifiersSupport() {
	return fb2ModifiersSupport;
}

bool drm_core::Device::getSyncobjSupport() {
	return syncobjSupport;
}

drm_core::Property *drm_core::Device::srcWProperty() {
	return _srcWProperty.get();
}

drm_core::Property *drm_core::Device::srcHProperty() {
	return _srcHProperty.get();
}

drm_core::Property *drm_core::Device::fbIdProperty() {
	return _fbIdProperty.get();
}

drm_core::Property *drm_core::Device::modeIdProperty() {
	return _modeIdProperty.get();
}

drm_core::Property *drm_core::Device::crtcXProperty() {
	return _crtcXProperty.get();
}

drm_core::Property *drm_core::Device::crtcYProperty() {
	return _crtcYProperty.get();
}

drm_core::Property *drm_core::Device::planeTypeProperty() {
	return _planeTypeProperty.get();
}

drm_core::Property *drm_core::Device::dpmsProperty() {
	return _dpmsProperty.get();
}

drm_core::Property *drm_core::Device::crtcIdProperty() {
	return _crtcIdProperty.get();
}

drm_core::Property *drm_core::Device::activeProperty() {
	return _activeProperty.get();
}

drm_core::Property *drm_core::Device::srcXProperty() {
	return _srcXProperty.get();
}

drm_core::Property *drm_core::Device::srcYProperty() {
	return _srcYProperty.get();
}

drm_core::Property *drm_core::Device::crtcWProperty() {
	return _crtcWProperty.get();
}

drm_core::Property *drm_core::Device::crtcHProperty() {
	return _crtcHProperty.get();
}

drm_core::Property *drm_core::Device::inFormatsProperty() {
	return _inFormatsProperty.get();
}

void drm_core::Device::registerProperty(std::shared_ptr<drm_core::Property> p) {
	_properties.insert({p->id(), p});
}

std::shared_ptr<drm_core::Property> drm_core::Device::getProperty(uint32_t id) {
	auto it = _properties.find(id);

	if(it == _properties.end()) {
		return nullptr;
	}

	return it->second;
}
