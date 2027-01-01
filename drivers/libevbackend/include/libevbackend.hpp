#pragma once

#include <map>
#include <vector>

#include <async/result.hpp>
#include <async/recurring-event.hpp>
#include <async/cancellation.hpp>
#include <frg/intrusive.hpp>
#include <helix/ipc.hpp>
#include <linux/input.h>
#include <protocols/fs/server.hpp>
#include <protocols/mbus/client.hpp>

namespace libevbackend {

struct EventDevice;
struct HandleDevice;

// --------------------------------------------
// Events
// --------------------------------------------

struct StagedEvent {
	int type;
	int code;
	int value;
};

struct PendingEvent {
	int type;
	int code;
	int value;
	struct timespec timestamp;
};

// --------------------------------------------
// EventDevice
// --------------------------------------------

constexpr int ABS_MT_FIRST = ABS_MT_SLOT;
constexpr int ABS_MT_LAST = ABS_MT_TOOL_Y;
constexpr size_t maxMultitouchSlots = 10;

struct File {
	friend struct EventDevice;
	friend struct HandleDevice;
	friend async::detached serveDevice(std::shared_ptr<EventDevice>, helix::UniqueLane);

	struct HandleIoctl;

	// ------------------------------------------------------------------------
	// File operations.
	// ------------------------------------------------------------------------

	static async::result<protocols::fs::ReadResult>
	read(void *object, helix_ng::CredentialsView, void *buffer, size_t length,
			async::cancellation_token ct);

	static async::result<void>
	write(void *object, helix_ng::CredentialsView, const void *buffer, size_t length);

	static async::result<frg::expected<protocols::fs::Error, protocols::fs::PollWaitResult>>
	pollWait(void *object, uint64_t past_seq, int mask,
			async::cancellation_token cancellation);

	static async::result<frg::expected<protocols::fs::Error, protocols::fs::PollStatusResult>>
	pollStatus(void *object);

	static async::result<void>
	ioctl(void *object, uint32_t id, helix_ng::RecvInlineResult,
			helix::UniqueLane conversation);

	static async::result<int> getFileFlags(void *object);
	static async::result<void> setFileFlags(void *object, int flags);

	// ------------------------------------------------------------------------
	// Public File API.
	// ------------------------------------------------------------------------

	static helix::UniqueLane serve(smarter::shared_ptr<File> file);

	File(EventDevice *device, bool non_block);

	~File();

private:
	EventDevice *_device;
	frg::default_list_hook<File> hook_;
	protocols::fs::StatusPageProvider _statusPage;
	async::recurring_event _statusBell;
	uint64_t _currentSeq;

	bool _nonBlock;
	// Clock ID for input timestamps.
	int _clockId;

	std::deque<PendingEvent> _pending;
	bool _overflow = false;
};

struct EventDevice {
	struct AbsoluteSlot {
		int minimum;
		int maximum;

		int value;
		std::optional<int> resolution = std::nullopt;
	};

public:
	friend struct File;
	friend struct HandleDevice;
	friend async::detached serveDevice(std::shared_ptr<EventDevice>, helix::UniqueLane);

	EventDevice(std::string name, uint16_t bustype, uint16_t vendor, uint16_t product);

	void setAbsoluteDetails(int code, int minimum, int maximum);
	void setResolution(int code, int res);

	void enableEvent(int type, int code);

	// Takes INPUT_PROP_* constants.
	void enableProperty(int property);

	void emitEvent(int type, int code, int value);

	void notify();

	struct multitouchInfo {
		// the current values of multitouch codes
		// only multitouch codes are stored, therefore indices are offset by the lowest code
		// index 0 is ABS_MT_FIRST, 1 is (ABS_MT_FIRST + 1), ...
		std::array<int, (ABS_MT_LAST - ABS_MT_FIRST + 1)> abs = {};

		multitouchInfo() {
			abs[ABS_MT_TRACKING_ID - ABS_MT_FIRST] = -1;
		}
	};

	const std::map<int, multitouchInfo> &currentMultitouchState() {
		return _mtState;
	}

private:
	// Supported event bits.
	// The array sizes come from Linux' EV_CNT, KEY_CNT, REL_CNT etc. macros (divided by 8)
	// and can be extended if more event constants are added.
	std::array<uint8_t, 4> _typeBits;
	std::array<uint8_t, 96> _keyBits;
	std::array<uint8_t, 2> _relBits;
	std::array<uint8_t, 8> _absBits;
	std::array<uint8_t, 4> _propertyBits;

	// Input details and current input state.
	std::array<uint8_t, 96> _currentKeys;
	std::array<AbsoluteSlot, 64> _absoluteSlots;

	// current multitouch state, keyed by slot ID
	std::map<int, multitouchInfo> _mtState;

	frg::intrusive_list<File, frg::locate_member<File, frg::default_list_hook<File>, &File::hook_>> files_;

	std::vector<StagedEvent> _staged;

	std::string name_;
	uint16_t busType_;
	uint16_t vendor_;
	uint16_t product_;
};

// --------------------------------------------
// Functions
// --------------------------------------------

async::detached serveDevice(std::shared_ptr<EventDevice> device,
		helix::UniqueLane p);

} // namespace libevbackend
