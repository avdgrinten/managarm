#include <charconv>
#include <print>
#include <string.h>

#include "drivers.hpp"
#include "spawn.hpp"

namespace {

// Returns the class code of a PCI device (e.g., 0x010802 for NVMe), or -1 for other devices.
int pciClass(const Uevent &uevent) {
	if(lookup(uevent, "SUBSYSTEM") != "pci")
		return -1;
	auto str = lookup(uevent, "PCI_CLASS");
	int value;
	auto [end, ec] = std::from_chars(str.data(), str.data() + str.size(), value, 16);
	if(str.empty() || ec != std::errc{} || end != str.data() + str.size())
		return -1;
	return value;
}

// Checks the vendor and device ID of a PCI device; id is formatted like "8086:A0C8".
bool pciIdIs(const Uevent &uevent, std::string_view id) {
	return lookup(uevent, "SUBSYSTEM") == "pci" && lookup(uevent, "PCI_ID") == id;
}

// Checks the class, subclass and protocol of a USB interface; usbClass is formatted like "8/6/80".
bool usbInterfaceIs(const Uevent &uevent, std::string_view usbClass) {
	return lookup(uevent, "SUBSYSTEM") == "usb"
			&& lookup(uevent, "DEVTYPE") == "usb_interface"
			&& lookup(uevent, "INTERFACE") == usbClass;
}

struct Driver {
	std::string_view server;
	bool (*matches)(const Uevent &uevent);
};

// The USB host controllers and the storage drivers.
// Keep these in sync with the udev rules in drivers/.
constexpr Driver drivers[] = {
#if defined (__x86_64__)
	{"ehci", [] (const Uevent &uevent) { return pciClass(uevent) == 0x0C0320; }},
#endif
	{"xhci", [] (const Uevent &uevent) { return pciClass(uevent) == 0x0C0330; }},
	{"virtio-block", [] (const Uevent &uevent) {
		return pciIdIs(uevent, "1AF4:1001") || pciIdIs(uevent, "1AF4:1042");
	}},
	{"block-ahci", [] (const Uevent &uevent) { return pciClass(uevent) == 0x010601; }},
	{"block-nvme", [] (const Uevent &uevent) { return pciClass(uevent) == 0x010802; }},
	{"usb-storage", [] (const Uevent &uevent) { return usbInterfaceIs(uevent, "8/6/80"); }},
};

} // namespace

bool DriverBinder::handle(const Uevent &uevent) {
	for(auto &driver : drivers) {
		if(!driver.matches(uevent))
			continue;

		auto mbusId = lookup(uevent, "MBUS_ID");
		if(mbusId.empty()) {
			std::println("init: Device {} has no MBUS_ID, not binding {}",
					lookup(uevent, "DEVPATH"), driver.server);
			continue;
		}

		// Only bind once per device, even if the device is reported more than once
		// (or, for USB, once per interface).
		if(!bound_.emplace(driver.server, mbusId).second)
			continue;

		if(auto e = bindServer(driver.server, mbusId); !e)
			std::println("init: Failed to bind {}: {}", driver.server, strerror(e.error()));
	}
	return true;
}
