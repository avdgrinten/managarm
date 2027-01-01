#include <algorithm>
#include <map>

#include <linux/input.h>

#include "../spec.hpp"
#include "touchpad.hpp"

namespace handler::touchpad {

namespace {

constexpr uint32_t usageID(uint16_t page, uint16_t id) {
	return (page << 16) | id;
}

constexpr uint8_t applicationCollection = 1;

// Indexed by the number of contacts minus one.
constexpr std::array toolCodes{
	BTN_TOOL_FINGER, BTN_TOOL_DOUBLETAP, BTN_TOOL_TRIPLETAP, BTN_TOOL_QUADTAP, BTN_TOOL_QUINTTAP
};

Collection *parentCollection(Hierarchy *node) {
	auto parent = node->parent();
	if(!parent || parent->type() != CollectionType::Collection)
		return nullptr;
	return static_cast<Collection *>(parent);
}

bool isInTouchpadApplication(Collection *collection) {
	for(auto c = collection; c; c = parentCollection(c)) {
		if(c->collectionType() == applicationCollection)
			return c->usageId() == usageID(pages::digitizers, usage::digitizers::touchpad);
	}
	return false;
}

std::optional<int32_t> valueOf(const std::vector<std::pair<bool, int32_t>> &values,
		std::optional<size_t> index) {
	// Values outside of the logical range are invalid.
	if(!index || !values.at(*index).first)
		return std::nullopt;
	return values.at(*index).second;
}

} // namespace

std::unique_ptr<TouchpadHandler> TouchpadHandler::create(
		const std::unordered_map<uint8_t, std::vector<Element>> &elements) {
	auto handler = std::make_unique<TouchpadHandler>();

	for(auto &[reportId, reportElements] : elements) {
		Report report;
		// Collections in the order of the descriptor.
		std::vector<Collection *> fingerCollections;

		for(size_t i = 0; i < reportElements.size(); i++) {
			auto &e = reportElements[i];
			if(e.parent->type() != CollectionType::Collection)
				continue;
			auto collection = static_cast<Collection *>(e.parent);
			if(!isInTouchpadApplication(collection))
				continue;

			if(collection->usageId() == usageID(pages::digitizers, usage::digitizers::finger)) {
				auto it = std::ranges::find(fingerCollections, collection);
				if(it == fingerCollections.end()) {
					it = fingerCollections.insert(it, collection);
					report.fingers.emplace_back();
				}
				auto &finger = report.fingers[it - fingerCollections.begin()];

				switch(usageID(e.usagePage, e.usageId)) {
				case usageID(pages::digitizers, usage::digitizers::tipSwitch):
					finger.tip = i;
					break;
				case usageID(pages::digitizers, usage::digitizers::touchValid):
					finger.confidence = i;
					break;
				case usageID(pages::digitizers, usage::digitizers::contactIdentifier):
					finger.id = i;
					break;
				case usageID(pages::genericDesktop, usage::genericDesktop::x):
					finger.x = i;
					handler->x_ = {e.logicalMin, e.logicalMax, e.resolution};
					break;
				case usageID(pages::genericDesktop, usage::genericDesktop::y):
					finger.y = i;
					handler->y_ = {e.logicalMin, e.logicalMax, e.resolution};
					break;
				default:
					break;
				}
			}else if(e.usagePage == pages::digitizers
					&& e.usageId == usage::digitizers::contactCount) {
				report.contactCount = i;
			}else if(e.usagePage == pages::button) {
				// Button 1 is below the surface, the others are separate left and right buttons.
				switch(e.usageId) {
				case 1:
					handler->isClickpad_ = true;
					report.buttons.push_back({i, BTN_LEFT});
					break;
				case 2: report.buttons.push_back({i, BTN_LEFT}); break;
				case 3: report.buttons.push_back({i, BTN_RIGHT}); break;
				default: break;
				}
			}
		}

		std::erase_if(report.fingers, [] (const Finger &finger) {
			return !finger.tip || !finger.id || !finger.x || !finger.y;
		});
		if(!report.fingers.empty())
			handler->reports_.emplace(reportId, std::move(report));
	}

	if(handler->reports_.empty())
		return nullptr;
	return handler;
}

void TouchpadHandler::setup(libevbackend::EventDevice &eventDev) {
	auto setupAxis = [&] (int code, const Axis &axis) {
		eventDev.setAbsoluteDetails(code, axis.minimum, axis.maximum);
		eventDev.setResolution(code, axis.resolution);
		eventDev.enableEvent(EV_ABS, code);
	};
	setupAxis(ABS_X, x_);
	setupAxis(ABS_Y, y_);
	setupAxis(ABS_MT_POSITION_X, x_);
	setupAxis(ABS_MT_POSITION_Y, y_);
	setupAxis(ABS_MT_SLOT, {0, libevbackend::maxMultitouchSlots - 1, 0});
	setupAxis(ABS_MT_TRACKING_ID, {0, UINT16_MAX, 0});

	eventDev.enableEvent(EV_KEY, BTN_TOUCH);
	for(auto code : toolCodes)
		eventDev.enableEvent(EV_KEY, code);
	for(auto &[_, report] : reports_) {
		for(auto [index, code] : report.buttons)
			eventDev.enableEvent(EV_KEY, code);
	}

	eventDev.enableProperty(INPUT_PROP_POINTER);
	if(isClickpad_)
		eventDev.enableProperty(INPUT_PROP_BUTTONPAD);
}

void TouchpadHandler::handleReport(libevbackend::EventDevice &eventDev, uint8_t reportId,
		const std::vector<std::pair<bool, int32_t>> &values) {
	auto it = reports_.find(reportId);
	if(it == reports_.end())
		return;
	auto &report = it->second;

	// Only the first report of a frame has a non-zero count.
	auto count = valueOf(values, report.contactCount);
	if(!report.contactCount) {
		frame_.clear();
		missingContacts_ = report.fingers.size();
	}else if(count.value_or(0) > 0 || !missingContacts_) {
		frame_.clear();
		missingContacts_ = std::max(count.value_or(0), 0);
	}

	// The remaining entries are not in use, i.e., they do not describe a contact with ID zero.
	auto numUsed = std::min(missingContacts_, report.fingers.size());
	for(size_t i = 0; i < numUsed; i++) {
		auto &finger = report.fingers[i];
		auto id = valueOf(values, finger.id);
		auto x = valueOf(values, finger.x);
		auto y = valueOf(values, finger.y);
		// The device lacks confidence in contacts that are not fingers, e.g., palms.
		bool isFinger = valueOf(values, finger.tip).value_or(0)
				&& (!finger.confidence || valueOf(values, finger.confidence).value_or(0));
		if(isFinger && id && x && y)
			frame_.push_back({*id, *x, *y});
	}
	missingContacts_ -= numUsed;
	if(!report.contactCount)
		missingContacts_ = 0;

	std::map<int, bool> buttons;
	for(auto [index, code] : report.buttons)
		buttons[code] |= valueOf(values, index).value_or(0) != 0;

	if(!missingContacts_)
		commitFrame_(eventDev);
	for(auto [code, pressed] : buttons)
		eventDev.emitEvent(EV_KEY, code, pressed);
	eventDev.emitEvent(EV_SYN, SYN_REPORT, 0);
	eventDev.notify();
}

void TouchpadHandler::releaseContacts(libevbackend::EventDevice &eventDev) {
	if(std::ranges::none_of(slots_, [] (auto &slot) { return slot.has_value(); }))
		return;

	frame_.clear();
	missingContacts_ = 0;
	commitFrame_(eventDev);
	eventDev.emitEvent(EV_SYN, SYN_REPORT, 0);
	eventDev.notify();
}

void TouchpadHandler::commitFrame_(libevbackend::EventDevice &eventDev) {
	auto findContact = [&] (int32_t id) {
		return std::ranges::find(frame_, id, &Contact::id);
	};

	// Clients do not expect that a slot is released and used again in the same frame.
	std::array<bool, libevbackend::maxMultitouchSlots> released{};
	for(size_t i = 0; i < slots_.size(); i++) {
		if(!slots_[i] || findContact(slots_[i]->id) != frame_.end())
			continue;
		slots_[i] = std::nullopt;
		released[i] = true;
		eventDev.emitEvent(EV_ABS, ABS_MT_SLOT, i);
		eventDev.emitEvent(EV_ABS, ABS_MT_TRACKING_ID, -1);
	}

	for(auto &contact : frame_) {
		auto it = std::ranges::find_if(slots_, [&] (auto &slot) {
			return slot && slot->id == contact.id;
		});
		if(it == slots_.end()) {
			it = std::ranges::find_if(slots_, [&] (auto &slot) {
				return !slot && !released[&slot - slots_.data()];
			});
			if(it == slots_.end())
				continue;
			*it = Slot{contact.id, nextTrackingId_++, nextAge_++, std::nullopt};
		}

		auto position = std::pair{contact.x, contact.y};
		if((*it)->position == position)
			continue;
		(*it)->position = position;

		eventDev.emitEvent(EV_ABS, ABS_MT_SLOT, it - slots_.begin());
		eventDev.emitEvent(EV_ABS, ABS_MT_TRACKING_ID, (*it)->trackingId);
		eventDev.emitEvent(EV_ABS, ABS_MT_POSITION_X, contact.x);
		eventDev.emitEvent(EV_ABS, ABS_MT_POSITION_Y, contact.y);
	}

	size_t numContacts = 0;
	const Slot *oldest = nullptr;
	for(auto &slot : slots_) {
		if(!slot)
			continue;
		numContacts++;
		if(!oldest || slot->age < oldest->age)
			oldest = &*slot;
	}

	eventDev.emitEvent(EV_KEY, BTN_TOUCH, numContacts > 0);
	// Deselect the previous tool before selecting a new one.
	auto tool = std::min(numContacts, toolCodes.size());
	for(size_t i = 0; i < toolCodes.size(); i++) {
		if(i + 1 != tool)
			eventDev.emitEvent(EV_KEY, toolCodes[i], 0);
	}
	if(tool)
		eventDev.emitEvent(EV_KEY, toolCodes[tool - 1], 1);

	if(oldest) {
		auto contact = findContact(oldest->id);
		eventDev.emitEvent(EV_ABS, ABS_X, contact->x);
		eventDev.emitEvent(EV_ABS, ABS_Y, contact->y);
	}
}

} // namespace handler::touchpad
