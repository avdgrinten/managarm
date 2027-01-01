#pragma once

#include <array>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include <libhid.hpp>

namespace handler::touchpad {

// Translates the reports of Precision Touchpads, i.e., of devices that are in touchpad mode.
// Unlike MultitouchHandler, this tracks complete frames: contacts that are missing from a frame
// were lifted. This also covers reports that got lost.
struct TouchpadHandler {
	// Returns nullptr if none of the reports describes a touchpad.
	static std::unique_ptr<TouchpadHandler> create(
			const std::unordered_map<uint8_t, std::vector<Element>> &elements);

	void setup(libevbackend::EventDevice &eventDev);

	// Ignores reports that do not belong to the touchpad.
	void handleReport(libevbackend::EventDevice &eventDev, uint8_t reportId,
			const std::vector<std::pair<bool, int32_t>> &values);

	void releaseContacts(libevbackend::EventDevice &eventDev);

private:
	// Indices into the values of a report.
	struct Finger {
		std::optional<size_t> tip;
		std::optional<size_t> confidence;
		std::optional<size_t> id;
		std::optional<size_t> x;
		std::optional<size_t> y;
	};

	struct Report {
		std::vector<Finger> fingers;
		std::optional<size_t> contactCount;
		std::vector<std::pair<size_t, int>> buttons;
	};

	struct Axis {
		int32_t minimum;
		int32_t maximum;
		int resolution;
	};

	struct Contact {
		int32_t id;
		int32_t x;
		int32_t y;
	};

	struct Slot {
		// Contact ID of the device.
		int32_t id;
		int trackingId;
		// Determines the contact that moves the pointer of clients without multitouch support.
		uint64_t age;
		// The position that we reported last.
		std::optional<std::pair<int32_t, int32_t>> position;
	};

	void commitFrame_(libevbackend::EventDevice &eventDev);

	std::unordered_map<uint8_t, Report> reports_;
	Axis x_{};
	Axis y_{};
	// Whether pressing the surface itself is a button.
	bool isClickpad_ = false;

	// Devices can spread a frame over multiple reports.
	std::vector<Contact> frame_;
	size_t missingContacts_ = 0;

	std::array<std::optional<Slot>, libevbackend::maxMultitouchSlots> slots_;
	uint16_t nextTrackingId_ = 0;
	uint64_t nextAge_ = 0;
};

} // namespace handler::touchpad
