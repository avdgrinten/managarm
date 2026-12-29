#include <core/tty.hpp>
#include <set>

#include "../controller.hpp"
#include "ft232.hpp"

const std::set<std::pair<std::string, std::string>> devices = {
	{"0403", "6001"},
};

bool Ft232::valid(std::string vendor, std::string product) {
	return devices.contains({vendor, product});
}

async::result<frg::expected<protocols::usb::UsbError>>
Ft232::initialize() {
	auto deviceDescriptor = co_await hw().deviceDescriptor();
	if(!deviceDescriptor)
		co_return deviceDescriptor.error();
	auto desc = reinterpret_cast<protocols::usb::DeviceDescriptor *>(deviceDescriptor.value().data());

	switch(desc->bcdDevice) {
		case 0x400:
			type_ = Type::FT232B;
			break;
		case 0x600:
			type_ = Type::FT232R;
			break;
		default:
			printf("usb-serial: FTDI FT232 bcdDevice 0x%04x is unsupported\n", desc->bcdDevice);
			assert(!"unsupported");
	}

	auto descriptorOrError = co_await hw().configurationDescriptor(0);
	if(!descriptorOrError)
		co_return descriptorOrError.error();

	auto cfg = protocols::usb::configurationRange(descriptorOrError.value());

	auto configDesc = protocols::usb::configDescriptorFrom(cfg);
	if(!configDesc) {
		printf("usb-serial: Missing configuration descriptor\n");
		co_return protocols::usb::UsbError::other;
	}
	auto config_number = configDesc->configValue;

	std::optional<int> in_endp_number;
	std::optional<int> out_endp_number;

	for(auto [intf, body] : protocols::usb::groupByInterface(cfg)) {
		// Use only alternateSetting zero.
		// Matches Linux which only ever uses the current altenate setting and never switches away from zero.
		if(intf.alternateSetting != 0)
			continue;
		intfNumber_ = intf.interfaceNumber;
		for(auto ep : protocols::usb::endpointsOf(body)) {
			if(ep.endpointAddress & 0x80) {
				in_endp_number = ep.endpointAddress & 0x0F;
			} else {
				out_endp_number = ep.endpointAddress & 0x0F;
				outMaxPacketSize_ = ep.maxPacketSize;
			}
		}
		break;
	}

	auto config = FRG_CO_TRY(co_await hw().useConfiguration(0, config_number));
	if_ = FRG_CO_TRY(co_await config.useInterface(intfNumber_.value(), 0));
	in_ = FRG_CO_TRY(co_await if_->getEndpoint(protocols::usb::PipeType::in, in_endp_number.value()));
	out_ = FRG_CO_TRY(co_await if_->getEndpoint(protocols::usb::PipeType::out, out_endp_number.value()));

	FRG_CO_TRY(co_await setConfiguration(activeSettings));
	co_return frg::success;
}

std::optional<uint32_t> Ft232::encodeBaud(size_t baud) {
	std::array<const uint8_t, 8> encoded_fraction = {0, 3, 2, 4, 1, 5, 6, 7};
	uint32_t clk = 3000000;

	if(baud < (clk >> 14) || baud > clk)
		return std::nullopt;

	uint32_t divisor = (clk << 4) / baud;

	if((divisor & 0xF) == 1)
		divisor &= ~7U;
	else
		divisor += 1;

	divisor >>= 1;

	uint32_t frac = divisor & 0x7;
	divisor >>= 3;

	if(divisor == 1) {
		if(frac == 0)
			divisor = 0;
		else
			frac = 0;
	}

	return (encoded_fraction.at(frac) << 14) | divisor;
}

async::result<frg::expected<protocols::usb::UsbError>>
Ft232::setConfiguration(struct termios &new_config) {
	size_t termios_baud = ttyConvertSpeed(cfgetospeed(&new_config));
	auto baud_setting = *encodeBaud(termios_baud);

	uint16_t lcr = 0;
	uint8_t v_start = 0;
	uint8_t v_stop = 0;
	uint8_t v_flow = 0;

	if (new_config.c_cflag & CSTOPB)
		lcr = uint16_t(ft232::StopBits::Bits2);
	else
		lcr = uint16_t(ft232::StopBits::Bits1);

	if (new_config.c_cflag & PARENB) {
		if (new_config.c_cflag & PARODD) {
			lcr |= uint16_t(ft232::Parity::Odd);
		} else {
			lcr |= uint16_t(ft232::Parity::Even);
		}
	} else {
		lcr |= uint16_t(ft232::Parity::None);
	}

	switch (new_config.c_cflag & CSIZE) {
		case CS5:
			lcr |= 5;
			break;
		case CS6:
			lcr |= 6;
			break;
		case CS7:
			lcr |= 7;
			break;
		case CS8:
			lcr |= 8;
			break;
		default:
			// the switch above is exhaustive
			abort();
	}

	if (new_config.c_cflag & CRTSCTS) {
		v_flow = uint8_t(ft232::FlowControl::Rts_Cts_Handshake);
	} else if (new_config.c_iflag & (IXON | IXOFF)) {
		v_flow = uint8_t(ft232::FlowControl::Xon_Xoff_Handshake);
		v_start = new_config.c_cc[VSTART];
		v_stop = new_config.c_cc[VSTOP];
	} else {
		v_flow = uint8_t(ft232::FlowControl::Disable);
	}

	FRG_CO_TRY(co_await transferControl(hw_, pool_, false, uint8_t(ft232::Request::SetBaudRate), baud_setting & 0xFFFF, baud_setting >> 16, {}));
	FRG_CO_TRY(co_await transferControl(hw_, pool_, false, uint8_t(ft232::Request::SetData), lcr, 0, {}));
	FRG_CO_TRY(co_await transferControl(hw_, pool_, false, uint8_t(ft232::Request::SetFlowControl), v_stop | (v_start << 8), v_flow, {}));

	ttyCopyTermios(new_config, activeSettings);

	co_return frg::success;
}

async::result<protocols::usb::UsbError> Ft232::send(protocols::usb::BulkTransfer transfer) {
	co_return (co_await out_->transfer(std::move(transfer))).maybe_error();
}

size_t Ft232::sendFifoSize() {
	return outMaxPacketSize_;
}
