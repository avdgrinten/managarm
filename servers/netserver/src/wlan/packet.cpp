#include <netserver/wlan.hpp>
#include <utility>

namespace {
	arch::bit_value<uint16_t> getLe16(std::span<uint8_t> packet, size_t off) {
		return arch::bit_value<uint16_t>{static_cast<uint16_t>(packet[off] | (packet[off + 1] << 8))};
	}

	void putLe16(std::span<uint8_t> packet, size_t off, arch::bit_value<uint16_t> value) {
		auto v = static_cast<uint16_t>(value);
		packet[off] = v & 0xff;
		packet[off + 1] = v >> 8;
	}
}

namespace nic::wlan {

std::expected<size_t, Error> Header::size() {
	switch(frameControl & fcType) {
		case Type::management:
			return 24;
		case Type::data: {
			Subtype::Data subtype = frameControl & fcDataSubtype;

			if(subtype != Subtype::Data::data && subtype != Subtype::Data::null)
				return std::unexpected{Error::unsupported};

			return (frameControl & fcToDs) && (frameControl & fcFromDs) ? 30 : 24;
		}
		default:
			return std::unexpected{Error::unsupported};
	}
}

std::expected<void, Error> Header::serializeManagement(std::span<uint8_t> packet) {
	if(packet.size() < 14)
		return std::unexpected{Error::notEnoughSpace};

	memcpy(packet.subspan(0, 6).data(), addresses[1].data(), 6);
	memcpy(packet.subspan(6, 6).data(), addresses[2].data(), 6);
	putLe16(packet, 12, sequenceControl);

	return {};
}

std::expected<void, Error> Header::serializeData(std::span<uint8_t> packet) {
	Subtype::Data subtype = frameControl & fcDataSubtype;

	if(subtype != Subtype::Data::data && subtype != Subtype::Data::null)
		return std::unexpected{Error::unsupported};

	size_t headerSize = (frameControl & fcToDs) && (frameControl & fcFromDs) ? 20 : 14;
	if(packet.size() < headerSize)
		return std::unexpected{Error::notEnoughSpace};

	memcpy(packet.subspan(0, 6).data(), addresses[1].data(), 6);
	memcpy(packet.subspan(6, 6).data(), addresses[2].data(), 6);
	putLe16(packet, 12, sequenceControl);
	if(headerSize == 20)
		memcpy(packet.subspan(14, 6).data(), addresses[3].data(), 6);

	return {};
}

std::expected<void, Error> Header::serialize(std::span<uint8_t> packet) {
	if(packet.size() < 10)
		return std::unexpected{Error::notEnoughSpace};

	putLe16(packet, 0, frameControl);
	putLe16(packet, 2, durationId);
	memcpy(packet.subspan(4, 6).data(), addresses[0].data(), 6);

	switch(frameControl & fcType) {
		case Type::management:
			return serializeManagement(packet.subspan(10));
		case Type::data:
			return serializeData(packet.subspan(10));
		default:
			return std::unexpected{Error::unsupported};
	}
}

std::expected<void, Error> Header::deserializeManagement(std::span<uint8_t> packet) {
	if(packet.size() < 14)
		return std::unexpected{Error::notEnoughSpace};

	memcpy(addresses[1].data(), packet.subspan(0, 6).data(), 6);
	memcpy(addresses[2].data(), packet.subspan(6, 6).data(), 6);

	sequenceControl = getLe16(packet, 12);
	data = packet.subspan(14);

	return {};
}

std::expected<void, Error> Header::deserializeData(std::span<uint8_t> packet) {
	Subtype::Data subtype = frameControl & fcDataSubtype;

	if(subtype != Subtype::Data::data && subtype != Subtype::Data::null)
		return std::unexpected{Error::unsupported};

	size_t headerSize = (frameControl & fcToDs) && (frameControl & fcFromDs) ? 20 : 14;
	if(packet.size() < headerSize)
		return std::unexpected{Error::notEnoughSpace};

	memcpy(addresses[1].data(), packet.subspan(0, 6).data(), 6);
	memcpy(addresses[2].data(), packet.subspan(6, 6).data(), 6);
	sequenceControl = getLe16(packet, 12);

	if(headerSize == 20)
		memcpy(addresses[3].data(), packet.subspan(14, 6).data(), 6);

	data = packet.subspan(headerSize);

	return {};
}

std::expected<void, Error> Header::deserialize(std::span<uint8_t> packet) {
	if(packet.size() < 10)
		return std::unexpected{Error::notEnoughSpace};

	frameControl = getLe16(packet, 0);
	durationId = getLe16(packet, 2);
	memcpy(addresses[0].data(), packet.subspan(4, 6).data(), 6);

	switch(frameControl & fcType) {
		case Type::management:
			return deserializeManagement(packet.subspan(10));
		case Type::data:
			return deserializeData(packet.subspan(10));
		default:
			return std::unexpected{Error::unsupported};
	}
}

} // namespace nic::wlan
