#include <optional>
#include <print>

#include "alps.hpp"

namespace {

using Protocol = AlpsTouchpadDevice::Protocol;

std::optional<Protocol> matchProtocol(std::array<uint8_t, 3> e7, std::array<uint8_t, 3> ec) {
	(void)e7;

	if (ec[0] == 0x88 && ec[1] == 0x07 && ec[2] >= 0x90 && ec[2] <= 0x9d)
		return Protocol::v3;

	return std::nullopt;
}

async::result<bool> sendCommand(Controller::Port *port, uint8_t byte) {
	auto r = co_await port->transferByte(byte);
	co_return r && *r == 0xFA;
}

// Sends SetResolution(0), the given command three times and returns the GetStatus reply.
async::result<std::expected<std::array<uint8_t, 3>, Ps2Error>>
reportCommand(Controller::Port *port, uint8_t repeatedCommand) {
	if (!co_await sendCommand(port, 0xE8) || !co_await sendCommand(port, 0x00))
		co_return std::unexpected{Ps2Error::invalid};

	for (int i = 0; i < 3; i++) {
		if (!co_await sendCommand(port, repeatedCommand))
			co_return std::unexpected{Ps2Error::invalid};
	}

	auto status = co_await Controller::MouseDevice(port).submitCommand(device_cmd::GetStatus{});
	if (!status)
		co_return std::unexpected{Ps2Error::invalid};
	co_return status.value();
}

} // namespace

async::result<std::expected<AlpsTouchpadDevice::ProbeData, Ps2Error>>
AlpsTouchpadDevice::probe(Controller::Port *port) {
	// E6 report: ALPS devices reply with 0, 0, 10 or 0, 0, 100 (bits 0-2 of the first byte
	// reflect pressed buttons).
	auto e6 = co_await reportCommand(port, 0xE6);
	if (!e6)
		co_return std::unexpected{e6.error()};
	if ((e6->at(0) & 0xF8) || e6->at(1) || (e6->at(2) != 10 && e6->at(2) != 100))
		co_return std::unexpected{Ps2Error::invalid};

	// The "E7" and "EC" reports identify the model. The EC report enters command mode.
	auto e7 = co_await reportCommand(port, 0xE7);
	if (!e7)
		co_return std::unexpected{e7.error()};
	auto ec = co_await reportCommand(port, 0xEC);
	if (!ec)
		co_return std::unexpected{ec.error()};

	// Exit command mode by setting stream mode.
	if (!co_await sendCommand(port, 0xEA))
		co_return std::unexpected{Ps2Error::invalid};

	auto protocol = matchProtocol(*e7, *ec);
	if (!protocol)
		co_return std::unexpected{Ps2Error::invalid};

	std::println(
	    "ps2-hid: ALPS {} touchpad detected: E7={:02x} {:02x} {:02x}, EC={:02x} {:02x} {:02x}",
	    *protocol,
	    e7->at(0),
	    e7->at(1),
	    e7->at(2),
	    ec->at(0),
	    ec->at(1),
	    ec->at(2)
	);

	co_return ProbeData{*protocol, *e7, *ec};
}
