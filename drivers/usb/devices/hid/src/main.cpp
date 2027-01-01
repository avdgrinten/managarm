#include <format>
#include <iostream>
#include <optional>

#include <assert.h>
#include <linux/input.h>
#include <stdio.h>
#include <string.h>

#include <async/result.hpp>
#include <core/logging.hpp>
#include <libevbackend.hpp>
#include <libhid.hpp>
#include <protocols/mbus/client.hpp>
#include <protocols/usb/usb.hpp>
#include <protocols/usb/api.hpp>
#include <protocols/usb/client.hpp>

namespace {
	constexpr bool logRawPackets = false;
} // namespace

namespace proto = protocols::usb;

struct HidDescriptor : public protocols::usb::DescriptorBase {
	struct [[ gnu::packed ]] Entry {
		uint8_t descriptorType;
		uint16_t descriptorLength;
	};

	uint16_t hidClass;
	uint8_t countryCode;
	uint8_t numDescriptors;
	Entry entries[];
};

struct UsbHidDevice {
	UsbHidDevice(mbus_ng::EntityId parentId) : parentId_{parentId} {}

	async::result<frg::expected<protocols::usb::UsbError>>
	run(protocols::usb::Device device, int config_num, int intf_num);

private:
	mbus_ng::EntityId parentId_;
	std::unordered_map<int, mbus_ng::EntityId> interfaceEntities_;
};

async::result<frg::expected<proto::UsbError>>
UsbHidDevice::run(proto::Device device, int config_num, int intf_num) {
	auto devdesc_data = FRG_CO_TRY(co_await device.deviceDescriptor());
	auto devdesc = reinterpret_cast<protocols::usb::DeviceDescriptor *>(devdesc_data.data());
	auto manufacturer = co_await device.getString(devdesc->manufacturer);
	auto product = co_await device.getString(devdesc->product);

	// String descriptors are optional; fall back to the IDs if the device lacks them.
	std::string name;
	if(manufacturer && product) {
		name = std::format("{} {}", manufacturer.value(), product.value());
	}else{
		name = std::format("USB HID {:04x}:{:04x}", devdesc->idVendor, devdesc->idProduct);
	}

	HidDevice hid{devdesc->idVendor, devdesc->idProduct};

	auto descriptor = FRG_CO_TRY(co_await device.configurationDescriptor(0));

	std::vector<size_t> report_descs;
	std::optional<int> in_endp_number;
	size_t in_endp_pktsize;

	auto cfg = proto::configurationRange(descriptor);

	auto configDesc = proto::configDescriptorFrom(cfg);
	if(!configDesc || configDesc->configValue != config_num) {
		std::cout << "usb-hid: Configuration value mismatch" << std::endl;
		co_return proto::UsbError::other;
	}

	for(auto [intf, body] : proto::groupByInterface(cfg)) {
		// Use only alternateSetting zero.
		// Matches Linux which only ever uses the current altenate setting and never switches away from zero.
		if(intf.interfaceNumber != intf_num || intf.alternateSetting != 0)
			continue;

		for(auto [head, bytes] : body) {
			if(head.descriptorType != proto::descriptor_type::hid)
				continue;

			// HidDescriptor has a trailing Entry array, so it cannot be a value
			// type; validate its size and read the fixed header in place.
			if(bytes.size() < sizeof(HidDescriptor)) {
				std::cout << "usb-hid: Truncated HID descriptor" << std::endl;
				continue;
			}
			auto desc = reinterpret_cast<const HidDescriptor *>(bytes.data());

			auto entriesSize = desc->numDescriptors * sizeof(HidDescriptor::Entry);
			if(bytes.size() < sizeof(HidDescriptor) + entriesSize) {
				std::cout << "usb-hid: HID descriptor entries are truncated" << std::endl;
				continue;
			}

			for(size_t i = 0; i < desc->numDescriptors; i++) {
				auto entry = proto::extractDescriptor<HidDescriptor::Entry>(
						bytes.subspan(sizeof(HidDescriptor) + i * sizeof(HidDescriptor::Entry)));
				// We later fetch these as Report descriptors, so skip any other
				// class descriptor type (e.g. Physical descriptors).
				if(entry->descriptorType != proto::descriptor_type::report)
					continue;
				report_descs.push_back(entry->descriptorLength);
			}
		}

		for(auto ep : proto::endpointsOf(body)) {
			if(!in_endp_number) {
				in_endp_number = ep.endpointAddress & 0x0F;
				in_endp_pktsize = ep.maxPacketSize;
			}
		}
	}

	std::cout << "usb-hid: Using endpoint number " << in_endp_number.value() << std::endl;

	// Parse all report descriptors.
	std::cout << "usb-hid: Parsing report descriptor" << std::endl;
	for(size_t i = 0; i < report_descs.size(); i++) {
		arch::dma_object<proto::SetupPacket> get_descriptor{device.setupPool()};
		get_descriptor->type = proto::setup_type::targetInterface | proto::setup_type::byStandard
				| proto::setup_type::toHost;
		get_descriptor->request = proto::request_type::getDescriptor;
		get_descriptor->value = (proto::descriptor_type::report << 8) | i;
		get_descriptor->index = intf_num;
		get_descriptor->length = report_descs[i];

		arch::dma_buffer buffer{device.bufferPool(), report_descs[i]};

		FRG_CO_TRY(co_await device.transfer(proto::ControlTransfer{proto::kXferToHost,
				get_descriptor, buffer}));

		auto p = reinterpret_cast<uint8_t *>(buffer.data());
		auto limit = reinterpret_cast<uint8_t *>(buffer.data()) + report_descs[i];
		if(!hid.parseReportDescriptor(p, limit)) {
			std::cout << "usb-hid: Failed to parse report descriptor" << std::endl;
			co_return proto::UsbError::other;
		}
	}
	hid.setupEventDevice(name, BUS_USB);

	auto config = FRG_CO_TRY(co_await device.useConfiguration(0, config_num));
	auto intf = FRG_CO_TRY(co_await config.useInterface(intf_num, 0));

	if (!interfaceEntities_.contains(intf.num())) {
		mbus_ng::Properties interfaceDescriptor = {
			{"drvcore.mbus-parent", mbus_ng::StringItem{std::to_string(parentId_)}},
			{"usb.interface_drivers", mbus_ng::ArrayItem{{
				mbus_ng::ArrayItem{{
					mbus_ng::StringItem{std::format("{}.{}", config_num, intf.num())},
					mbus_ng::StringItem{"usbhid"},
				}},
			}}},
		};
		auto interfaceEntity = (co_await mbus_ng::Instance::global().createEntity("usb-interface", interfaceDescriptor)).unwrap();

		interfaceEntities_.insert({intf.num(), interfaceEntity.id()});

		[] (mbus_ng::EntityManager entity) -> async::detached {
			while (true) {
				auto [localLane, remoteLane] = helix::createStream();

				// If this fails, too bad!
				(void)(co_await entity.serveRemoteLane(std::move(remoteLane)));
			}
		}(std::move(interfaceEntity));
	}

	// Create an mbus object for the device.
	mbus_ng::Properties mbusDescriptor{
		{"unix.subsystem", mbus_ng::StringItem{"input"}},
		{"drvcore.mbus-parent", mbus_ng::StringItem{std::to_string(parentId_)}},
		{"usb.parent-interface", mbus_ng::StringItem{std::format("{}.{}", config_num, intf.num())},},
	};

	auto entity = (co_await mbus_ng::Instance::global().createEntity(
		"input-usb-hid", mbusDescriptor)).unwrap();

	[] (auto evDev, mbus_ng::EntityManager entity) -> async::detached {
		while (true) {
			auto [localLane, remoteLane] = helix::createStream();

			// If this fails, too bad!
			(void)(co_await entity.serveRemoteLane(std::move(remoteLane)));

			libevbackend::serveDevice(evDev, std::move(localLane));
		}
	}(hid.eventDevice(), std::move(entity));

	auto endp = FRG_CO_TRY(co_await intf.getEndpoint(proto::PipeType::in, in_endp_number.value()));

	// Read reports from the USB device.
	std::cout << "usb-hid: Entering report loop" << std::endl;

	while(true) {
//		std::cout << "usb-hid: Requesting new report" << std::endl;
		arch::dma_buffer report{device.bufferPool(), in_endp_pktsize};
		proto::InterruptTransfer transfer{proto::XferFlags::kXferToHost, report};
		transfer.allowShortPackets = true;
		auto length = FRG_CO_TRY(co_await endp.transfer(transfer));

		// Some devices (e.g. bochs) send empty packets instead of NAKs.
		if(!length)
			continue;

		if(logRawPackets) {
			std::cout << "usb-hid: Report size: " << length
					<< " (packet size is " << in_endp_pktsize << ")" << std::endl;
			std::cout << "usb-hid: Packet:";
			for(size_t i = 0; i < length; i++)
				std::cout << std::format(" {:02x}", reinterpret_cast<uint8_t *>(report.data())[i]);
			std::cout << std::endl;
		}

		if(!hid.handleReport(reinterpret_cast<uint8_t *>(report.data()), length))
			std::cout << "usb-hid: Ignoring malformed report" << std::endl;
	}
}

async::detached bindDevice(mbus_ng::Entity entity) {
	auto lane = (co_await entity.getRemoteLane()).unwrap();
	auto device = proto::connect(std::move(lane));

	auto descriptorOrError = co_await device.configurationDescriptor(0);
	if(!descriptorOrError) {
		std::cout << "usb-hid: Failed to get configuration descriptor" << std::endl;
		co_return;
	}

	std::optional<int> intf_number;
	std::optional<int> intf_alternative;

	auto cfg = proto::configurationRange(descriptorOrError.value());

	auto configDesc = proto::configDescriptorFrom(cfg);
	if(!configDesc) {
		std::cout << "usb-hid: Missing configuration descriptor" << std::endl;
		co_return;
	}
	auto config_number = configDesc->configValue;

	for(auto intf : proto::interfacesOf(cfg)) {
		if(intf.interfaceClass != protocols::usb::usb_class::hid)
			continue;

		if(intf_number) {
			std::cout << "usb-hid: Ignoring secondary HID interface: "
					<< int{intf.interfaceNumber}
					<< ", alternative: " << int{intf.alternateSetting} << std::endl;
			continue;
		}

		intf_number = intf.interfaceNumber;
		intf_alternative = intf.alternateSetting;
	}

	if(!intf_number)
		co_return;
	std::cout << "usb-hid: Detected HID device. "
			"Interface: " << intf_number.value()
			<< ", alternative: " << intf_alternative.value() << std::endl;

	auto hid_device = new UsbHidDevice(entity.id());
	auto result = co_await hid_device->run(device, config_number, intf_number.value());
	// We do not support removing devices yet; the evdev device remains but does not report events.
	if(!result)
		std::cout << "usb-hid: Stopping device with mbus ID " << entity.id()
				<< (result.error() == proto::UsbError::disconnected
						? " since it disconnected" : " due to a USB error") << std::endl;
}

async::detached observeDevices() {
	auto filter = mbus_ng::Conjunction{{
		mbus_ng::EqualsFilter{"usb.type", "device"},
		mbus_ng::EqualsFilter{"usb.class", "00"}
	}};

	auto enumerator = mbus_ng::Instance::global().enumerate(filter);
	while (true) {
		auto [_, events] = (co_await enumerator.nextEvents()).unwrap();

		for (auto &event : events) {
			if (event.type != mbus_ng::EnumerationEvent::Type::created)
				continue;

			auto entity = co_await mbus_ng::Instance::global().getEntity(event.id);
			std::cout << "usb-hid: Detected USB device" << std::endl;
			bindDevice(std::move(entity));
		}
	}
}

// --------------------------------------------------------
// main() function
// --------------------------------------------------------

int main() {
	printf("usb-hid: Starting driver\n");

//	HEL_CHECK(helSetPriority(kHelThisThread, 2));

	// Create this thread's run queue before starting coroutines on it.
	helix::Dispatcher::global();
	observeDevices();
	async::run_forever(helix::currentDispatcher);
}

