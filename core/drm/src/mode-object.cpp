#include <sys/epoll.h>

#include <frg/bitops.hpp>
#include <helix/memory.hpp>
#include <libdrm/drm_fourcc.h>

#include "core/drm/mode-object.hpp"


// ----------------------------------------------------------------
// ModeObject
// ----------------------------------------------------------------

uint32_t drm_core::ModeObject::id() {
	return _id;
}

drm_core::ObjectType drm_core::ModeObject::type() {
	return _type;
}

drm_core::Encoder *drm_core::ModeObject::asEncoder() {
	if(_type != ObjectType::encoder)
		return nullptr;
	return static_cast<Encoder *>(this);
}

drm_core::Connector *drm_core::ModeObject::asConnector() {
	if(_type != ObjectType::connector)
		return nullptr;
	return static_cast<Connector *>(this);
}

drm_core::Crtc *drm_core::ModeObject::asCrtc() {
	if(_type != ObjectType::crtc)
		return nullptr;
	return static_cast<Crtc *>(this);
}

drm_core::FrameBuffer *drm_core::ModeObject::asFrameBuffer() {
	if(_type != ObjectType::frameBuffer)
		return nullptr;
	return static_cast<FrameBuffer *>(this);
}

drm_core::Plane *drm_core::ModeObject::asPlane() {
	if(_type != ObjectType::plane)
		return nullptr;
	return static_cast<Plane *>(this);
}

void drm_core::ModeObject::setupWeakPtr(std::weak_ptr<ModeObject> self) {
	_self = self;
}

std::shared_ptr<drm_core::ModeObject> drm_core::ModeObject::sharedModeObject() {
	return _self.lock();
}

// ----------------------------------------------------------------
// MappingSpace
// ----------------------------------------------------------------

drm_core::MappingSpace::MappingSpace(size_t size) {
	HelHandle handle;
	HEL_CHECK(helCreateIndirectMemory(size, &handle));
	_memory = helix::UniqueDescriptor{handle};
}

// ----------------------------------------------------------------
// BufferObject
// ----------------------------------------------------------------

async::result<void> drm_core::BufferObject::installInto(std::shared_ptr<MappingSpace> space,
		uint64_t offset) {
	auto [memory, memoryOffset] = getMemory();
	if(memory.getHandle() == kHelNullHandle)
		co_return;
	auto result = co_await helix_ng::installMemoryIndirection(space->memory(), offset,
			memory, memoryOffset, mappingSize());
	HEL_CHECK(result.error());
	space->_installed.insert(this);
	_installations.push_back({std::move(space), offset});
}

size_t drm_core::BufferObject::mappingSize() {
	return (getSize() + kHelPageSize - 1) & ~(kHelPageSize - 1);
}

void drm_core::BufferObject::addFence(std::shared_ptr<Fence> fence, bool write) {
	_pruneFences();
	if(fence->isSignaled())
		return;
	_fences.push_back({std::move(fence), write});
	_fenceSequence++;
	_fenceBell.raise();
}

std::vector<std::shared_ptr<drm_core::Fence>> drm_core::BufferObject::pendingFences(bool write) {
	_pruneFences();
	std::vector<std::shared_ptr<Fence>> fences;
	for(auto &entry : _fences) {
		if(write || entry.write)
			fences.push_back(entry.fence);
	}
	return fences;
}

async::result<bool> drm_core::BufferObject::waitFences(bool write, async::cancellation_token ct) {
	for(auto &fence : pendingFences(write)) {
		if(!co_await fence->wait(ct))
			co_return false;
	}
	co_return true;
}

uint64_t drm_core::BufferObject::fenceSequence() {
	_pruneFences();
	return _fenceSequence;
}

async::result<bool> drm_core::BufferObject::waitFenceSequence(uint64_t sequence, bool write,
		async::cancellation_token ct) {
	while(true) {
		auto fences = pendingFences(write);
		if(_fenceSequence > sequence)
			co_return true;

		if(fences.empty()) {
			if(!co_await _fenceBell.async_wait(ct))
				co_return false;
		}else{
			if(!co_await fences.front()->wait(ct))
				co_return false;
		}
	}
}

void drm_core::BufferObject::_pruneFences() {
	auto pruned = std::erase_if(_fences, [] (const FenceEntry &entry) {
		return entry.fence->isSignaled();
	});
	if(pruned) {
		_fenceSequence++;
		_fenceBell.raise();
	}
}

uint32_t drm_core::BufferObject::getWidth() {
	return _width;
}

uint32_t drm_core::BufferObject::getHeight() {
	return _height;
}

// ----------------------------------------------------------------
// Encoder
// ----------------------------------------------------------------

drm_core::Encoder::Encoder(Device *dev, uint32_t id)
	:drm_core::ModeObject { dev, ObjectType::encoder, id } {
	index = -1;
	_currentCrtc = nullptr;
}

drm_core::Crtc *drm_core::Encoder::currentCrtc() {
	return _currentCrtc;
}

void drm_core::Encoder::setCurrentCrtc(drm_core::Crtc *crtc) {
	_currentCrtc = crtc;
}

drm_core::Connector *drm_core::Encoder::currentConnector() {
	return _connector;
}

void drm_core::Encoder::setCurrentConnector(drm_core::Connector *con) {
	_connector = con;
}

void drm_core::Encoder::setupEncoderType(uint32_t type) {
	_encoderType = type;
}

uint32_t drm_core::Encoder::getEncoderType() {
	return _encoderType;
}

void drm_core::Encoder::setupPossibleCrtcs(std::vector<drm_core::Crtc *> crtcs) {
	_possibleCrtcs = crtcs;
}

const std::vector<drm_core::Crtc *> &drm_core::Encoder::getPossibleCrtcs() {
	return _possibleCrtcs;
}

void drm_core::Encoder::setupPossibleClones(std::vector<drm_core::Encoder *> clones) {
	_possibleClones = clones;
}

const std::vector<drm_core::Encoder *> &drm_core::Encoder::getPossibleClones() {
	return _possibleClones;
}

// ----------------------------------------------------------------
// Crtc
// ----------------------------------------------------------------

drm_core::Crtc::Crtc(Device *dev, uint32_t id)
	:drm_core::ModeObject { dev, ObjectType::crtc, id } {
	index = -1;
}

void drm_core::Crtc::setupState(std::shared_ptr<drm_core::Crtc> crtc) {
	crtc->_drmState = std::make_shared<drm_core::CrtcState>(drm_core::CrtcState(crtc));
}

drm_core::Plane *drm_core::Crtc::cursorPlane() {
	return nullptr;
}

std::shared_ptr<drm_core::CrtcState> drm_core::Crtc::drmState() {
	return _drmState;
}

void drm_core::Crtc::setDrmState(std::shared_ptr<drm_core::CrtcState> new_state) {
	_drmState = new_state;
}

std::vector<drm_core::Assignment> drm_core::Crtc::getAssignments(std::shared_ptr<drm_core::Device> dev) {
	std::vector<drm_core::Assignment> assignments = std::vector<drm_core::Assignment>();

	assignments.push_back(drm_core::Assignment::withInt(this->sharedModeObject(), dev->activeProperty(), drmState()->active));
	assignments.push_back(drm_core::Assignment::withBlob(this->sharedModeObject(), dev->modeIdProperty(), drmState()->mode));

	return assignments;
}

drm_core::CrtcState::CrtcState(std::weak_ptr<Crtc> crtc)
	: _crtc(crtc) {

}

std::weak_ptr<drm_core::Crtc> drm_core::CrtcState::crtc(void) {
	return _crtc;
}

// ----------------------------------------------------------------
// FrameBuffer
// ----------------------------------------------------------------

drm_core::FrameBuffer::FrameBuffer(Device *dev, uint32_t id)
	:drm_core::ModeObject { dev, ObjectType::frameBuffer, id } {
}

uint32_t drm_core::FrameBuffer::format() {
	return _format;
}

void drm_core::FrameBuffer::setFormat(uint32_t format) {
	_format = format;
}

// ----------------------------------------------------------------
// Plane
// ----------------------------------------------------------------

drm_core::Plane::Plane(Device *dev, uint32_t id, PlaneType type)
	:drm_core::ModeObject { dev, ObjectType::plane, id }, _type(type) {

}

void drm_core::Plane::setupState(std::shared_ptr<drm_core::Plane> plane) {
	plane->_drmState = std::make_shared<drm_core::PlaneState>(drm_core::PlaneState(plane));
}

drm_core::Plane::PlaneType drm_core::Plane::type() {
	return _type;
}

void drm_core::Plane::setCurrentFrameBuffer(drm_core::FrameBuffer *fb) {
	_fb = fb;
}

drm_core::FrameBuffer *drm_core::Plane::getFrameBuffer() {
	return _fb;
}

void drm_core::Plane::setupPossibleCrtcs(std::vector<drm_core::Crtc *> crtcs) {
	_possibleCrtcs = crtcs;
}

const std::vector<drm_core::Crtc *> &drm_core::Plane::getPossibleCrtcs() {
	return _possibleCrtcs;
}

void drm_core::Plane::addFormat(uint32_t f) {
	_formats.push_back(f);
}

std::vector<uint32_t> &drm_core::Plane::getFormats() {
	return _formats;
}

void drm_core::Plane::clearFormats() {
	_formats.clear();
}

void drm_core::Plane::updateInFormatsBlob(std::shared_ptr<drm_core::Plane> plane) {
	// each drm_format_modifier entry covers a window of 64 formats starting at its offset.
	size_t count_modifiers = frg::align_up(_formats.size(), 64) / 64;
	size_t formats_offset = sizeof(drm_format_modifier_blob);
	size_t modifiers_offset =
	    (formats_offset + sizeof(uint32_t) * _formats.size() + 7) & ~size_t{7};
	size_t blob_size = modifiers_offset + sizeof(drm_format_modifier) * count_modifiers;

	std::vector<char> buf(blob_size, 0);

	auto blob_header = reinterpret_cast<drm_format_modifier_blob *>(buf.data());
	blob_header->version = FORMAT_BLOB_CURRENT;
	blob_header->count_formats = _formats.size();
	blob_header->formats_offset = formats_offset;
	blob_header->count_modifiers = count_modifiers;
	blob_header->modifiers_offset = modifiers_offset;

	auto formats = reinterpret_cast<uint32_t *>(buf.data() + formats_offset);
	auto modifiers = reinterpret_cast<drm_format_modifier *>(buf.data() + modifiers_offset);

	memcpy(formats, _formats.data(), sizeof(uint32_t) * _formats.size());

	for (size_t i = 0; i < count_modifiers; i++) {
		size_t window = std::min(_formats.size() - i * 64, size_t{64});
		modifiers[i].formats = (window == 64) ? ~uint64_t{0} : ((uint64_t{1} << window) - 1);
		modifiers[i].offset = i * 64;
		modifiers[i].modifier = DRM_FORMAT_MOD_LINEAR;
	}

	auto blob = _device->registerBlob(std::move(buf));
	plane->_drmState->in_formats = blob;
}

std::shared_ptr<drm_core::PlaneState> drm_core::Plane::drmState() {
	return _drmState;
}

void drm_core::Plane::setDrmState(std::shared_ptr<drm_core::PlaneState> new_state) {
	_drmState = new_state;
}

std::vector<drm_core::Assignment> drm_core::Plane::getAssignments(std::shared_ptr<drm_core::Device> dev) {
	std::vector<drm_core::Assignment> assignments = std::vector<drm_core::Assignment>();

	assignments.push_back(drm_core::Assignment::withInt(this->sharedModeObject(), dev->planeTypeProperty(), static_cast<uint64_t>(drmState()->type())));
	assignments.push_back(drm_core::Assignment::withModeObj(this->sharedModeObject(), dev->crtcIdProperty(), drmState()->crtc));
	assignments.push_back(drm_core::Assignment::withInt(this->sharedModeObject(), dev->srcHProperty(), drmState()->src_h << 16));
	assignments.push_back(drm_core::Assignment::withInt(this->sharedModeObject(), dev->srcWProperty(), drmState()->src_w << 16));
	assignments.push_back(drm_core::Assignment::withInt(this->sharedModeObject(), dev->crtcHProperty(), drmState()->crtc_h));
	assignments.push_back(drm_core::Assignment::withInt(this->sharedModeObject(), dev->crtcWProperty(), drmState()->crtc_w));
	assignments.push_back(drm_core::Assignment::withInt(this->sharedModeObject(), dev->srcXProperty(), drmState()->src_x << 16));
	assignments.push_back(drm_core::Assignment::withInt(this->sharedModeObject(), dev->srcYProperty(), drmState()->src_y << 16));
	assignments.push_back(drm_core::Assignment::withInt(this->sharedModeObject(), dev->crtcXProperty(), drmState()->crtc_x));
	assignments.push_back(drm_core::Assignment::withInt(this->sharedModeObject(), dev->crtcYProperty(), drmState()->crtc_y));
	assignments.push_back(drm_core::Assignment::withModeObj(this->sharedModeObject(), dev->fbIdProperty(), drmState()->fb));
	assignments.push_back(drm_core::Assignment::withBlob(this->sharedModeObject(), dev->inFormatsProperty(), drmState()->in_formats));

	return assignments;
}

drm_core::Plane::PlaneType drm_core::PlaneState::type(void) {
	return plane->type();
}

// ----------------------------------------------------------------
// Connector
// ----------------------------------------------------------------

drm_core::Connector::Connector(Device *dev, uint32_t id)
	:drm_core::ModeObject { dev, ObjectType::connector, id } {
	_currentEncoder = nullptr;
	_connectorType = 0;
}

void drm_core::Connector::setupState(std::shared_ptr<drm_core::Connector> connector) {
	connector->_drmState = std::make_shared<drm_core::ConnectorState>(drm_core::ConnectorState(connector));
}

const std::vector<drm_mode_modeinfo> &drm_core::Connector::modeList() {
	return _modeList;
}

void drm_core::Connector::setModeList(std::vector<drm_mode_modeinfo> mode_list) {
	_modeList = mode_list;

	std::sort(_modeList.begin(), _modeList.end(),
			[] (const drm_mode_modeinfo &u, const drm_mode_modeinfo &v) {
		return u.hdisplay * u.vdisplay > v.hdisplay * v.vdisplay;
	});
}

void drm_core::Connector::setCurrentStatus(uint32_t status) {
	_currentStatus = status;
}

void drm_core::Connector::setCurrentEncoder(drm_core::Encoder *encoder) {
	_currentEncoder = encoder;
}

drm_core::Encoder *drm_core::Connector::currentEncoder() {
	return _currentEncoder;
}

uint32_t drm_core::Connector::getCurrentStatus() {
	return _currentStatus;
}

void drm_core::Connector::setupPossibleEncoders(std::vector<drm_core::Encoder *> encoders) {
	_possibleEncoders = encoders;
}

void drm_core::Connector::addPossibleEncoder(drm_core::Encoder * encoder) {
	if(std::ranges::find(_possibleEncoders, encoder) == _possibleEncoders.end())
		_possibleEncoders.push_back(encoder);
}

const std::vector<drm_core::Encoder *> &drm_core::Connector::getPossibleEncoders() {
	return _possibleEncoders;
}

void drm_core::Connector::setupPhysicalDimensions(uint32_t width, uint32_t height) {
	_physicalWidth = width;
	_physicalHeight = height;
}

uint32_t drm_core::Connector::getPhysicalWidth() {
	return _physicalWidth;
}

uint32_t drm_core::Connector::getPhysicalHeight() {
	return _physicalHeight;
}

void drm_core::Connector::setupSubpixel(uint32_t subpixel) {
	_subpixel = subpixel;
}

uint32_t drm_core::Connector::getSubpixel() {
	return _subpixel;
}

void drm_core::Connector::setConnectorType(uint32_t type) {
	_connectorType = type;
}

uint32_t drm_core::Connector::connectorType() {
	return _connectorType;
}

std::shared_ptr<drm_core::ConnectorState> drm_core::Connector::drmState() {
	return _drmState;
}

void drm_core::Connector::setDrmState(std::shared_ptr<drm_core::ConnectorState> new_state) {
	_drmState = new_state;
}

std::vector<drm_core::Assignment> drm_core::Connector::getAssignments(std::shared_ptr<drm_core::Device> dev) {
	std::vector<drm_core::Assignment> assignments = std::vector<drm_core::Assignment>();

	assignments.push_back(drm_core::Assignment::withInt(this->sharedModeObject(), dev->dpmsProperty(), drmState()->dpms));
	assignments.push_back(drm_core::Assignment::withModeObj(this->sharedModeObject(), dev->crtcIdProperty(), drmState()->crtc));

	return assignments;
}

// ----------------------------------------------------------------
// Blob
// ----------------------------------------------------------------

uint32_t drm_core::Blob::id() {
	return _id;
}

size_t drm_core::Blob::size() {
	return _data.size();
}

const void *drm_core::Blob::data() {
	return _data.data();
}
