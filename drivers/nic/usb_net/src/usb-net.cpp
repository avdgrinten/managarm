#include <nic/usb_net/usb_net.hpp>

#include "usb-net.hpp"
#include "usb-ecm.hpp"
#include "usb-ncm.hpp"
#include "usb-mbim.hpp"

UsbNic::UsbNic(protocols::usb::Device hw_device, nic::MacAddress mac,
		protocols::usb::Interface ctrl_intf, protocols::usb::Endpoint ctrl_ep,
		protocols::usb::Interface data_intf, protocols::usb::Endpoint in, protocols::usb::Endpoint out,
		size_t txHeadroom)
	: nic::Link{1500, &dmaPool_, txHeadroom}, device_{hw_device}, ctrl_intf_{ctrl_intf}, ctrl_ep_{ctrl_ep},
	data_intf_{data_intf}, data_in_{in}, data_out_{out} {
	mac_ = mac;
}

void UsbNic::giveUp(protocols::usb::UsbError error) {
	l1_up_ = false;
	// All endpoints fail if the device disconnects.
	if(failed_)
		return;
	failed_ = true;
	printf("netserver: giving up on USB NIC %s\n", error == protocols::usb::UsbError::disconnected
			? "since it disconnected" : "due to a USB error");
}

namespace nic::usb_net {

async::result<frg::expected<protocols::usb::UsbError, std::shared_ptr<nic::Link>>>
makeShared(mbus_ng::EntityId entity, protocols::usb::Device hw_device, MacAddress mac,
		ConfigurationInfo info) {
	auto config = FRG_CO_TRY(co_await hw_device.useConfiguration(info.configuration_index, *info.chosen_configuration));
	auto ctrl_intf = FRG_CO_TRY(co_await config.useInterface(*info.control_if, 0));
	auto ctrl_ep = FRG_CO_TRY(co_await ctrl_intf.getEndpoint(protocols::usb::PipeType::in, *info.int_endp_number));

	auto data_intf = FRG_CO_TRY(co_await config.useInterface(*info.data_if, info.data_if_alt));
	auto data_in = FRG_CO_TRY(co_await data_intf.getEndpoint(protocols::usb::PipeType::in, info.in_endp_number.value()));
	auto data_out = FRG_CO_TRY(co_await data_intf.getEndpoint(protocols::usb::PipeType::out, info.out_endp_number.value()));

	if(info.subclass == protocols::usb::cdc_subclass::ncm) {
		auto nic = std::make_shared<nic::usb_ncm::UsbNcmNic>(entity, std::move(hw_device), mac, std::move(ctrl_intf), std::move(ctrl_ep),
			std::move(data_intf), std::move(data_in), std::move(data_out), info.configuration_index);
		FRG_CO_TRY(co_await nic->initialize());

		co_return std::shared_ptr<nic::Link>{std::move(nic)};
	} else if(info.subclass == protocols::usb::cdc_subclass::mbim) {
		auto nic = std::make_shared<nic::usb_mbim::UsbMbimNic>(entity, std::move(hw_device), mac, std::move(ctrl_intf), std::move(ctrl_ep),
			std::move(data_intf), std::move(data_in), std::move(data_out), info.configuration_index);
		FRG_CO_TRY(co_await nic->initialize());

		co_return std::shared_ptr<nic::Link>{std::move(nic)};
	} else {
		auto nic = std::make_shared<nic::usb_ecm::UsbEcmNic>(entity, std::move(hw_device), mac, std::move(ctrl_intf), std::move(ctrl_ep),
			std::move(data_intf), std::move(data_in), std::move(data_out));
		FRG_CO_TRY(co_await nic->initialize());

		co_return std::shared_ptr<nic::Link>{std::move(nic)};
	}
}

} // namespace nic::usb_net
