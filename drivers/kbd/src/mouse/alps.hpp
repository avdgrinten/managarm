#pragma once

#include <array>
#include <async/result.hpp>
#include <expected>
#include <format>
#include <string_view>

#include "../ps2.hpp"

struct AlpsTouchpadDevice {
	enum class Protocol : uint8_t {
		v3,
	};

	struct ProbeData {
		Protocol protocol;
		std::array<uint8_t, 3> e7;
		std::array<uint8_t, 3> ec;
	};

	static async::result<std::expected<ProbeData, Ps2Error>> probe(Controller::Port *port);
};

template<>
struct std::formatter<AlpsTouchpadDevice::Protocol> : std::formatter<std::string_view> {
	auto format(AlpsTouchpadDevice::Protocol protocol, std::format_context &ctx) const {
		std::string_view name = "unknown";

		switch (protocol) {
			case AlpsTouchpadDevice::Protocol::v3: name = "v3"; break;
		}

		return std::formatter<std::string_view>::format(name, ctx);
	}
};
