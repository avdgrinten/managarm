#pragma once

#include <expected>
#include <memory>
#include <stdint.h>
#include <string>
#include <unordered_map>
#include <vector>

#include <libevbackend.hpp>

enum class CollectionType {
	Root,
	Collection,
};

struct Collection;

struct Hierarchy {
	Hierarchy(Hierarchy *parent)
	: parent_{std::move(parent)} {

	}

	~Hierarchy();

	Hierarchy(const Hierarchy &) = delete;
	Hierarchy &operator= (const Hierarchy &) = delete;

	virtual CollectionType type() = 0;

	Hierarchy *parent() {
		return parent_;
	}

	std::vector<Collection *> children;

private:
	Hierarchy *parent_ = {};
};

struct Collection final : public Hierarchy {
	Collection(Hierarchy *parent, uint8_t type, uint32_t usage)
	: Hierarchy{std::move(parent)}, type_{type}, usageId_{usage} {

	}

	CollectionType type() override {
		return CollectionType::Collection;
	}

	uint8_t collectionType() {
		return type_;
	}

	uint32_t usageId() {
		return usageId_;
	}

private:
	uint8_t type_;
	uint32_t usageId_;
};

struct Root final : public Hierarchy {
	Root() : Hierarchy{{}} {

	}

	CollectionType type() override {
		return CollectionType::Root;
	}
};

// -----------------------------------------------------
// Fields.
// -----------------------------------------------------

enum class FieldType {
	null,
	padding,
	variable,
	array
};

struct Field {
	FieldType type;
	unsigned int bitSize;
	int dataMin;
	int dataMax;
	bool isSigned;
	int arraySize;
	// Number of usages that the indices of an array refer to.
	int numUsages;
};

// A variable field of a feature report.
struct FeatureField {
	uint16_t usagePage;
	uint16_t usageId;
	uint8_t reportId;
	// Offset into the data of the report, i.e., without the report ID.
	size_t bitOffset;
	unsigned int bitSize;
};

// -----------------------------------------------------
// Elements.
// -----------------------------------------------------

struct Element {
	Element()
	: usageId{0}, usagePage{0}, isAbsolute{false}, isRelative{false},
			inputType{-1}, inputCode{-1}, keyValue{0} { }
	Hierarchy *parent;

	uint32_t usageId;
	uint16_t usagePage;
	int32_t logicalMin;
	int32_t logicalMax;
	// Logical units per millimeter, zero if unknown.
	int resolution = 0;
	uint8_t reportId;
	bool isAbsolute;
	// The main item's Relative flag; unlike isAbsolute, this is also set for array items.
	bool isRelative;

	int inputType;
	int inputCode;
	// Last EV_KEY value that the device reported for this element.
	int32_t keyValue;

	size_t elementNum;
};

// -----------------------------------------------------
// Handler.
// -----------------------------------------------------

// Used for implementing specific Handler for devices that need special logic, like touchscreens.
struct Handler {
	// called for handling a HID report with the given elements and values
	virtual void handleReport(std::shared_ptr<libevbackend::EventDevice> eventDev,
		std::vector<Element> &elements, std::vector<std::pair<bool, int32_t>> &values) = 0;

	// called for setting up evdev events for that Element
	virtual void setupElement(std::shared_ptr<libevbackend::EventDevice> eventDev, Element *) = 0;
};

// -----------------------------------------------------
// HidDevice.
// -----------------------------------------------------

enum class [[nodiscard]] HidError {
	malformedDescriptor,
	unsupportedDescriptor,
	malformedReport,
};

namespace handler::touchpad {
	struct TouchpadHandler;
} // namespace handler::touchpad

struct HidDevice {
	HidDevice(uint16_t vendorId, uint16_t deviceId);

	~HidDevice();

	std::expected<void, HidError> parseReportDescriptor(const uint8_t *p, const uint8_t *limit);

	bool isTouchpad() const;

	// Call this after switching a touchpad to touchpad mode, but before setupEventDevice().
	// Touchpads usually also emulate a mouse; that emulation is ignored in touchpad mode.
	void enableTouchpad();

	// Creates the evdev device. All report descriptors must be parsed already.
	void setupEventDevice(std::string name, uint16_t busType);

	const std::shared_ptr<libevbackend::EventDevice> &eventDevice() {
		return _eventDev;
	}

	// Translates a report (that starts with the report ID if the device uses them) to events.
	std::expected<void, HidError> handleReport(const uint8_t *data, size_t length);

	// Releases all contacts of a touchpad, e.g., if it stopped sending reports.
	void releaseContacts();

	// Returns nullptr if the device does not have the feature.
	const FeatureField *findFeature(uint16_t usagePage, uint16_t usageId) const;

	// Returns the size of a feature report in bytes, without the report ID.
	size_t featureReportSize(uint8_t reportId) const;

	std::pair<uint16_t, uint16_t> getDeviceId() {
		return {_vendorId, _deviceId};
	}

	std::unordered_map<uint8_t, std::vector<Field>> fields{
		{0, {}}
	};

	std::unordered_map<uint8_t, std::vector<Element>> elements{
		{0, {}}
	};

	std::vector<FeatureField> featureFields;

	std::unordered_map<uint8_t, size_t> featureReportBits;

	bool usesReportIds = false;

private:
	void setupElements_();

	std::shared_ptr<libevbackend::EventDevice> _eventDev;

	// Only set in touchpad mode.
	std::unique_ptr<handler::touchpad::TouchpadHandler> touchpad_;

	// Values of the elements of the current report.
	std::vector<std::pair<bool, int32_t>> values_;

	uint16_t _vendorId;
	uint16_t _deviceId;
};
