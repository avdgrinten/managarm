#pragma once

#include <arch/variable.hpp>
#include <cstdint>
#include <expected>
#include <span>
#include <netserver/nic.hpp>

namespace nic::wlan {

enum class [[nodiscard]] Error {
	notEnoughSpace,
	unsupported,
};

struct Header {
private:
	[[nodiscard]] std::expected<void, Error> deserializeManagement(std::span<uint8_t> packet);
	[[nodiscard]] std::expected<void, Error> deserializeData(std::span<uint8_t> packet);

	[[nodiscard]] std::expected<void, Error> serializeManagement(std::span<uint8_t> packet);
	[[nodiscard]] std::expected<void, Error> serializeData(std::span<uint8_t> packet);
public:
	[[nodiscard]] std::expected<void, Error> serialize(std::span<uint8_t> packet);
	[[nodiscard]] std::expected<void, Error> deserialize(std::span<uint8_t> packet);

	[[nodiscard]] std::expected<size_t, Error> size();

	enum class Type : uint8_t {
		management = 0,
		data = 2
	};

	struct Subtype {
		enum class Management : uint8_t {
			associationRequest = 0,
			associationResponse = 1,
			probeRequest = 4,
			probeResponse = 5,
			disassociation = 10,
			authentication = 11,
			deauthentication = 12,
		};

		enum class Data : uint8_t {
			data = 0,
			null = 4,
		};
	};

	static constexpr arch::field<uint16_t, unsigned int> fcVersion{0, 2};
	static constexpr arch::field<uint16_t, Type> fcType{2, 2};
	static constexpr arch::field<uint16_t, Subtype::Management> fcManagementSubtype{4, 4};
	static constexpr arch::field<uint16_t, Subtype::Data> fcDataSubtype{4, 4};
	static constexpr arch::field<uint16_t, bool> fcToDs{8, 1};
	static constexpr arch::field<uint16_t, bool> fcFromDs{9, 1};
	static constexpr arch::field<uint16_t, bool> fcMoreFragments{10, 1};
	static constexpr arch::field<uint16_t, bool> fcRetry{11, 1};
	static constexpr arch::field<uint16_t, bool> fcPowerManagement{12, 1};
	static constexpr arch::field<uint16_t, bool> fcMoreData{13, 1};
	static constexpr arch::field<uint16_t, bool> fcProtectedFrame{14, 1};
	static constexpr arch::field<uint16_t, bool> fcOrder{15, 1};

	arch::bit_value<uint16_t> frameControl{0};
	arch::bit_value<uint16_t> durationId{0};
	MacAddress addresses[4];
	arch::bit_value<uint16_t> sequenceControl{0};

	std::span<uint8_t> data;
};

} // namespace nic::wlan
