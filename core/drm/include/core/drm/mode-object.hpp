#pragma once

#include <optional>
#include <unordered_set>
#include <vector>

#include <async/recurring-event.hpp>
#include <async/result.hpp>
#include <core/id-allocator.hpp>
#include <helix/ipc.hpp>
#include <libdrm/drm_fourcc.h>

#include "fwd-decls.hpp"

#include "device.hpp"
#include "fence.hpp"
#include "property.hpp"

namespace drm_core {

enum struct ObjectType {
	encoder,
	connector,
	crtc,
	frameBuffer,
	plane
};

// An IndirectMemory through which userspace maps BufferObjects.
struct MappingSpace {
	friend struct BufferObject;
	friend struct Device;

	MappingSpace(size_t size);

	helix::BorrowedDescriptor memory() {
		return _memory;
	}

private:
	helix::UniqueDescriptor _memory;
	// BufferObjects that are installed here and not yet released.
	std::unordered_set<BufferObject *> _installed;
};

struct BufferObject {
	friend struct Device;

protected:
	BufferObject(uint32_t w, uint32_t h) : _width{w}, _height{h} { }

	virtual ~BufferObject() = default;

public:
	virtual std::shared_ptr<BufferObject> sharedBufferObject() = 0;
	virtual size_t getSize() = 0;
	// Returns a null descriptor if the BufferObject has no memory that can be mapped.
	virtual std::pair<helix::BorrowedDescriptor, uint64_t> getMemory() = 0;

	uint32_t getWidth();
	uint32_t getHeight();

	// Installs the memory of this BufferObject at offset of space; the caller must keep a
	// reference to the BufferObject. The indirection is removed when the BufferObject is released.
	// BufferObjects without memory are not installed (accesses to the range fault).
	async::result<void> installInto(std::shared_ptr<MappingSpace> space, uint64_t offset);

	// Indirections are page-granular; the memory of a BufferObject extends to the next page.
	size_t mappingSize();

	// Implicit synchronization (like Linux' dma_resv): the fences of in-flight work that
	// accesses this BufferObject. Writes must wait for all fences, reads only for those of writes.
	void addFence(std::shared_ptr<Fence> fence, bool write);
	// The unsignaled fences that a write (or a read, if !write) must wait for.
	std::vector<std::shared_ptr<Fence>> pendingFences(bool write);
	// Returns false if the wait was cancelled.
	async::result<bool> waitFences(bool write, async::cancellation_token ct = {});
	// Increases whenever a fence is added or is observed to be signaled.
	uint64_t fenceSequence();
	// Waits until fenceSequence() exceeds sequence. While fences that a write (or a read) must wait
	// for are pending, only their signaling is waited for. Returns false if the wait was cancelled.
	async::result<bool> waitFenceSequence(uint64_t sequence, bool write, async::cancellation_token ct);

private:
	struct Installation {
		std::shared_ptr<MappingSpace> space;
		uint64_t offset;
	};

	struct FenceEntry {
		std::shared_ptr<Fence> fence;
		bool write;
	};

	void _pruneFences();

	// Device-wide mmap() offset, allocated by the first MAP_DUMB (like drm_gem_create_mmap_offset()).
	std::optional<uint64_t> _mmapOffset;
	std::vector<Installation> _installations;
	uint32_t _width;
	uint32_t _height;
	std::vector<FenceEntry> _fences;
	uint64_t _fenceSequence = 1;
	async::recurring_event _fenceBell;
};

struct Blob {
	Blob(std::vector<char> data, uint32_t id)
	: _data(std::move(data)), _id(id) {  };

	uint32_t id();
	size_t size();
	const void *data();

private:
	std::vector<char> _data;
	uint32_t _id;
};

/**
 * A ModeObject represents modeset objects visible to userspace.
 * It can represent Connectors, CRTCs, Encoders, Framebuffers and Planes.
 */
struct ModeObject {
	ModeObject(Device *dev, ObjectType type, uint32_t id)
	: _device{dev}, _type(type), _id(id) { };

	virtual ~ModeObject() = default;

	uint32_t id();
	ObjectType type();

	Encoder *asEncoder();
	Connector *asConnector();
	Crtc *asCrtc();
	FrameBuffer *asFrameBuffer();
	Plane *asPlane();

	void setupWeakPtr(std::weak_ptr<ModeObject> self);
	std::shared_ptr<ModeObject> sharedModeObject();

	/**
	 * Get a vector of assignments for the ModeObject
	 *
	 * @param dev
	 * @return std::vector<drm_core::Assignment>
	 */
	virtual std::vector<drm_core::Assignment> getAssignments(std::shared_ptr<Device> dev);
protected:
	Device *_device;
private:
	ObjectType _type;
	uint32_t _id;
	std::weak_ptr<ModeObject> _self;
};

struct CrtcState {
	CrtcState(std::weak_ptr<Crtc> crtc);

	virtual ~CrtcState() = default;

	virtual std::shared_ptr<CrtcState> clone() const {
		return std::make_shared<drm_core::CrtcState>(*this);
	}

	std::weak_ptr<Crtc> crtc(void);

	std::weak_ptr<Crtc> _crtc;
	bool active = 0;

	bool planesChanged = 0;
	bool modeChanged = 0;
	bool activeChanged = 0;
	bool connectorsChanged = 0;
	uint32_t planeMask = 0;
	uint32_t connectorMask = 0;
	uint32_t encoderMask = 0;

	std::shared_ptr<Blob> mode;
};

struct Crtc : ModeObject {
	Crtc(Device *dev, uint32_t id);

protected:
	~Crtc() = default;

public:
	void setupState(std::shared_ptr<Crtc> crtc);

	virtual Plane *primaryPlane() = 0;
	virtual Plane *cursorPlane();

	std::shared_ptr<drm_core::CrtcState> drmState();
	void setDrmState(std::shared_ptr<drm_core::CrtcState> new_state);

	std::vector<drm_core::Assignment> getAssignments(std::shared_ptr<Device> dev);

	int index;

private:
	std::shared_ptr<CrtcState> _drmState;
};

/**
 * The Encoder is responsible for converting a frame into the appropriate format for a connector.
 * Together with a Connector, it forms what xrandr would understand as an output.
 */
struct Encoder : ModeObject {
	Encoder(Device *dev, uint32_t id);

	drm_core::Crtc *currentCrtc();
	void setCurrentCrtc(drm_core::Crtc *crtc);
	drm_core::Connector *currentConnector();
	void setCurrentConnector(drm_core::Connector *con);
	void setupEncoderType(uint32_t type);
	uint32_t getEncoderType();
	void setupPossibleCrtcs(std::vector<Crtc *> crtcs);
	const std::vector<Crtc *> &getPossibleCrtcs();
	void setupPossibleClones(std::vector<Encoder *> clones);
	const std::vector<Encoder *> &getPossibleClones();

	int index;

private:
	drm_core::Crtc *_currentCrtc;
	drm_core::Connector *_connector;
	uint32_t _encoderType;
	std::vector<Crtc *> _possibleCrtcs;
	std::vector<Encoder *> _possibleClones;
};

struct ConnectorState {
	ConnectorState(std::weak_ptr<Connector> connector) : connector{connector}, crtc{}, encoder{} {};

	std::shared_ptr<Connector> connector;
	std::shared_ptr<Crtc> crtc;
	std::shared_ptr<Encoder> encoder;
	uint32_t dpms = 0;
};

/**
 * Represents a display connector.
 * It transmits the signal to the display, detects display connection and removal and exposes the display's supported modes.
 */
struct Connector : ModeObject {
	Connector(Device *dev, uint32_t id);

	void setupState(std::shared_ptr<drm_core::Connector> connector);

	const std::vector<drm_mode_modeinfo> &modeList();
	void setModeList(std::vector<drm_mode_modeinfo> mode_list);

	drm_core::Encoder *currentEncoder();
	void setCurrentEncoder(drm_core::Encoder *encoder);

	void setCurrentStatus(uint32_t status);
	uint32_t getCurrentStatus();


	// Equivalent to Linux's connector->funcs->fill_modes call where it performs a probe
	// on the connector, except that this updates the state of the connector so it can be read out
	// via the usual ways.
	virtual async::result<void> probe() {
		co_return;
	}

	void setupPossibleEncoders(std::vector<Encoder *> encoders);
	void addPossibleEncoder(Encoder * encoder);
	const std::vector<Encoder *> &getPossibleEncoders();

	void setupPhysicalDimensions(uint32_t width, uint32_t height);
	uint32_t getPhysicalWidth();
	uint32_t getPhysicalHeight();
	void setupSubpixel(uint32_t subpixel);
	uint32_t getSubpixel();
	void setConnectorType(uint32_t type);
	uint32_t connectorType();

	std::shared_ptr<drm_core::ConnectorState> drmState();
	void setDrmState(std::shared_ptr<drm_core::ConnectorState> new_state);

	std::vector<drm_core::Assignment> getAssignments(std::shared_ptr<Device> dev);

private:
	std::vector<drm_mode_modeinfo> _modeList;
	drm_core::Encoder *_currentEncoder;
	uint32_t _currentStatus;
	std::vector<Encoder *> _possibleEncoders;
	uint32_t _physicalWidth = 0;
	uint32_t _physicalHeight = 0;
	uint32_t _subpixel = 0;
	uint32_t _connectorType;

	std::shared_ptr<ConnectorState> _drmState;
};

/**
 * Holds all info relating to a framebuffer, such as size and pixel format.
 */
struct FrameBuffer : ModeObject {
	FrameBuffer(Device *dev, uint32_t id);

protected:
	~FrameBuffer() = default;

private:
	uint32_t _format = DRM_FORMAT_XRGB8888;

public:
	uint32_t format();
	void setFormat(uint32_t format);

	virtual void notifyDirty() = 0;
	virtual uint32_t getWidth() = 0;
	virtual uint32_t getHeight() = 0;
	virtual uint64_t getModifier() = 0;
};

struct Plane : ModeObject {
	enum struct PlaneType {
		OVERLAY = 0,
		PRIMARY = 1,
		CURSOR = 2,
	};

	Plane(Device *dev, uint32_t id, PlaneType type);

	void setupState(std::shared_ptr<Plane> plane);

	std::vector<drm_core::Assignment> getAssignments(std::shared_ptr<Device> dev);

	PlaneType type();

	void setCurrentFrameBuffer(drm_core::FrameBuffer *crtc);
	drm_core::FrameBuffer *getFrameBuffer();

	void setupPossibleCrtcs(std::vector<Crtc *> crtcs);
	const std::vector<Crtc *> &getPossibleCrtcs();

	void addFormat(uint32_t);
	std::vector<uint32_t> &getFormats();
	void clearFormats();

	std::shared_ptr<drm_core::PlaneState> drmState();
	void setDrmState(std::shared_ptr<drm_core::PlaneState> new_state);

	// commit formats to the "IN_FORMATS" blob
	void updateInFormatsBlob(std::shared_ptr<drm_core::Plane> plane);

private:
	PlaneType _type;
	drm_core::FrameBuffer *_fb = nullptr;
	std::vector<Crtc *> _possibleCrtcs;
	std::shared_ptr<PlaneState> _drmState;
	std::vector<uint32_t> _formats = { DRM_FORMAT_XRGB8888 };
};

struct PlaneState {
	PlaneState(std::weak_ptr<Plane> plane) : plane{plane}, crtc{}, fb{} { };

	Plane::PlaneType type(void);

	std::shared_ptr<Plane> plane;
	std::shared_ptr<Crtc> crtc;
	std::shared_ptr<FrameBuffer> fb;
	int32_t crtc_x = 0;
	int32_t crtc_y = 0;
	uint32_t crtc_w = 0;
	uint32_t crtc_h = 0;
	uint32_t src_x = 0;
	uint32_t src_y = 0;
	uint32_t src_w = 0;
	uint32_t src_h = 0;

	std::shared_ptr<Blob> in_formats;
};

} //namespace drm_core
