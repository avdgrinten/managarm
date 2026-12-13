#pragma once

#include <set>
#include <string>
#include <string_view>
#include <utility>

#include "reactor.hpp"

// Binds drivers to the devices that show up, like the udev rules in the real root do.
// Only the drivers that are needed early (in particular, to find the root partition) are bound;
// once init leaves the first stage, udev takes over.
class DriverBinder final : public UeventRule {
public:
	explicit DriverBinder(Reactor &reactor) : UeventRule{reactor} {}

	bool handle(const Uevent &uevent) override;

private:
	// Servers and MBUS_IDs that we already launched the server for.
	std::set<std::pair<std::string_view, std::string>> bound_;
};
