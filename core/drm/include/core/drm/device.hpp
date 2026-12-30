#pragma once

#include <async/mutex.hpp>
#include <async/result.hpp>
#include <core/id-allocator.hpp>
#include <expected>
#include <helix/ipc.hpp>
#include <map>
#include <memory>
#include <optional>
#include <smarter.hpp>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#include "fs.bragi.hpp"
#include "fwd-decls.hpp"

#include "mode-object.hpp"

namespace drm_core {

/**
 * This is what gets instantiated as the DRM device, accessible as /dev/dri/card/[num].
 * It represents a complete card that may or may not contain mutiple heads.
 * It holds all the persistent properties that are not bound on a by-fd basis. (?)
 */
struct Device {
	Device();

protected:
	~Device() = default;

public:
	virtual std::unique_ptr<Configuration> createConfiguration() = 0;
	virtual std::pair<std::shared_ptr<BufferObject>, uint32_t> createDumb(uint32_t width,
			uint32_t height, uint32_t bpp) = 0;
	// Only called if the format is known and the buffer is large enough for it. Fails if the driver
	// cannot scan out the buffer like this.
	virtual std::expected<std::shared_ptr<FrameBuffer>, managarm::fs::Errors>
			createFrameBuffer(std::shared_ptr<BufferObject> buff,
			uint32_t width, uint32_t height, uint32_t format, uint32_t pitch, uint64_t modifier) = 0;
	//returns major, minor, patchlvl
	virtual std::tuple<int, int, int> driverVersion() = 0;
	//returns name, desc, date
	virtual std::tuple<std::string, std::string, std::string> driverInfo() = 0;

	/**
	 * Creates the File of a newly opened fd; @p self is this Device.
	 * Drivers that need per-File state (e.g. a GPU context) return a subclass of File.
	 */
	virtual smarter::shared_ptr<File> createFile(std::shared_ptr<Device> self);

	/**
	 * Returns the posix::FdPersonality that is announced to POSIX on DEV_OPEN.
	 * Drivers with a driver-specific uAPI return their own personality so that clients know
	 * which driver ioctl messages to send.
	 */
	virtual uint64_t fdPersonality();

	/**
	 * Handles an ioctl request message that core/drm does not know (i.e., a driver-specific one).
	 * The default implementation dismisses the conversation.
	 */
	virtual async::result<void> driverIoctl(File &file, uint32_t id,
			helix_ng::RecvInlineResult msg, helix::UniqueLane conversation);

	void setupCrtc(Crtc *crtc);
	void setupEncoder(Encoder *encoder);
	void attachConnector(Connector *connector);
	const std::vector<Crtc *> &getCrtcs();
	const std::vector<Encoder *> &getEncoders();
	const std::vector<Connector *> &getConnectors();

	void registerObject(ModeObject *object);
	std::shared_ptr<ModeObject> findObject(uint32_t);

	std::shared_ptr<Blob> registerBlob(std::vector<char> data);
	bool deleteBlob(uint32_t id);
	std::shared_ptr<Blob> findBlob(uint32_t id);

	std::unique_ptr<AtomicState> atomicState();

	// Drivers create BufferObjects through this function so that the Device controls their release.
	template<typename T, typename... Args>
	std::shared_ptr<T> createBufferObject(Args &&...args) {
		return std::shared_ptr<T>{new T(std::forward<Args>(args)...), [this] (T *bo) {
			releaseBufferObject(bo);
		}};
	}

	// mmap() offsets are slot << 32; this bounds the number of BufferObjects that are mapped at once.
	static constexpr uint32_t numMmapSlots = 1 << 16;

	/**
	 * Implements DRM_IOCTL_MODE_MAP_DUMB: installs @p bo into @p space (if it is not
	 * installed there yet) at the device-wide mmap() offset of @p bo, which is allocated
	 * on first use.
	 *
	 * @return The mmap() offset, or std::nullopt if no offset could be allocated.
	 */
	async::result<std::optional<uint64_t>> mapBufferObject(std::shared_ptr<BufferObject> bo,
			std::shared_ptr<MappingSpace> space);

	// Removes all BufferObjects from @p space when its owner (a File or PrimeFile) is destroyed.
	async::detached retireMappingSpace(std::shared_ptr<MappingSpace> space);

	void setupMinDimensions(uint32_t width, uint32_t height);
	void setupMaxDimensions(uint32_t width, uint32_t height);
	void setupCursorDimensions(uint32_t width, uint32_t height);
	uint32_t getMinWidth();
	uint32_t getMaxWidth();
	uint32_t getMinHeight();
	uint32_t getMaxHeight();
	uint32_t getCursorWidth();
	uint32_t getCursorHeight();
	bool getAddFb2ModifiersSupport();
	bool getSyncobjSupport();

	helix::UniqueDescriptor _posixLane;
private:
	void releaseBufferObject(BufferObject *bo);
	async::detached finishRelease(BufferObject *bo);

	std::vector<Crtc *> _crtcs;
	std::vector<Encoder *> _encoders;
	std::vector<Connector *> _connectors;
	std::unordered_map<uint32_t, ModeObject *> _objects;
	std::unordered_map<uint32_t, std::shared_ptr<Blob>> _blobs;

	id_allocator<uint32_t> _blobIdAllocator;

	/**
	 * Holds (property_id, property) pairs for this device.
	 *
	 * This should not be confused with Assignments, which are attached to ModeObjects and hold
	 * a value. This is only a property, not a property instance!
	 */
	std::unordered_map<uint32_t, std::shared_ptr<drm_core::Property>> _properties;

	async::mutex _mmapMutex;
	id_allocator<uint32_t> _mmapSlotAllocator{1, numMmapSlots - 1};
	uint32_t _numMmapSlotsInUse = 0;
	uint32_t _minWidth = 0;
	uint32_t _maxWidth = 0;
	uint32_t _minHeight = 0;
	uint32_t _maxHeight = 0;
	uint32_t _cursorWidth = 32;
	uint32_t _cursorHeight = 32;
	std::shared_ptr<Property> _srcWProperty;
	std::shared_ptr<Property> _srcHProperty;
	std::shared_ptr<Property> _fbIdProperty;
	std::shared_ptr<Property> _modeIdProperty;
	std::shared_ptr<Property> _crtcXProperty;
	std::shared_ptr<Property> _crtcYProperty;
	std::shared_ptr<Property> _planeTypeProperty;
	std::shared_ptr<Property> _dpmsProperty;
	std::shared_ptr<Property> _crtcIdProperty;
	std::shared_ptr<Property> _activeProperty;
	std::shared_ptr<Property> _srcXProperty;
	std::shared_ptr<Property> _srcYProperty;
	std::shared_ptr<Property> _crtcWProperty;
	std::shared_ptr<Property> _crtcHProperty;
	std::shared_ptr<Property> _inFormatsProperty;

	std::map<helix_ng::Credentials, std::shared_ptr<drm_core::BufferObject>> _exportedBufferObjects;
	std::map<helix_ng::Credentials, SyncFile *> _syncFiles;
	std::map<helix_ng::Credentials, SyncobjFile *> _syncobjFiles;

protected:
	bool fb2ModifiersSupport = false;
	// Whether the driver attaches fences to syncobjs (like Linux' DRIVER_SYNCOBJ{,_TIMELINE}).
	bool syncobjSupport = false;

public:
	void registerBufferObject(std::shared_ptr<drm_core::BufferObject> obj, helix_ng::Credentials creds);
	void unregisterBufferObject(helix_ng::Credentials creds);
	std::shared_ptr<drm_core::BufferObject> findBufferObject(helix_ng::Credentials creds);

	async::result<std::expected<int, managarm::fs::Errors>> serveFd(helix::BorrowedDescriptor lane,
			helix_ng::Credentials passthroughCredentials, bool closeOnExec);

	void registerSyncFile(SyncFile *file, helix_ng::Credentials creds);
	void unregisterSyncFile(helix_ng::Credentials creds);
	// Returns the SyncFile that is served on the lane with the given credentials, if any.
	SyncFile *findSyncFile(helix_ng::Credentials creds);

	void registerSyncobjFile(SyncobjFile *file, helix_ng::Credentials creds);
	void unregisterSyncobjFile(helix_ng::Credentials creds);
	// Returns the SyncobjFile that is served on the lane with the given credentials, if any.
	SyncobjFile *findSyncobjFile(helix_ng::Credentials creds);

	id_allocator<uint32_t> allocator;

	/**
	 * Register a Property @p p with DRM
	 *
	 * Please note that this only makes a Property known to DRM and has no relation
	 * to instances (i.e. values attached to a Property). Assigning values to
	 * Property objects is handled via Configuration, {Crtc,Plane,Connector}States
	 * and Assignments.
	 *
	 * @param p
	 */
	void registerProperty(std::shared_ptr<drm_core::Property> p);

	/**
	 * Obtain a Property object via its @p id.
	 *
	 * @param id
	 * @return std::shared_ptr<drm_core::Property>
	 */
	std::shared_ptr<drm_core::Property> getProperty(uint32_t id);

	Property *srcWProperty();
	Property *srcHProperty();
	Property *fbIdProperty();
	Property *modeIdProperty();
	Property *crtcXProperty();
	Property *crtcYProperty();
	Property *planeTypeProperty();
	Property *dpmsProperty();
	Property *crtcIdProperty();
	Property *activeProperty();
	Property *srcXProperty();
	Property *srcYProperty();
	Property *crtcWProperty();
	Property *crtcHProperty();
	Property *inFormatsProperty();
};

} //namespace drm_core
