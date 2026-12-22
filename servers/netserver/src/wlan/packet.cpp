#include <netserver/wlan.hpp>
#include <utility>

namespace {
	bool addressedTo(nic::wlan::Header &header, nic::MacAddress &mac) {
		return nic::isGroupMac(header.addresses[0]) || header.addresses[0] == mac;
	}

	arch::bit_value<uint16_t> getLe16(std::span<uint8_t> packet, size_t off) {
		return arch::bit_value<uint16_t>{static_cast<uint16_t>(packet[off] | (packet[off + 1] << 8))};
	}

	void putLe16(std::span<uint8_t> packet, size_t off, arch::bit_value<uint16_t> value) {
		auto v = static_cast<uint16_t>(value);
		packet[off] = v & 0xff;
		packet[off + 1] = v >> 8;
	}

	enum class ElementId : uint8_t {
		ssid = 0,
		supportedRates = 1,
		channel = 3,
		extendedSupportedRates = 50,
	};
}

namespace nic::wlan {

void Link::processDataPacket_(Header &) {
	return;
}

void Link::processManagementPacket_(Header &header) {
	switch(header.frameControl & Header::fcManagementSubtype) {
		case Header::Subtype::Management::probeResponse:
		case Header::Subtype::Management::beacon: {
			BssCapabilities bssCapabilities;
			if(!bssCapabilities.fromPacket(header))
				return;

			processScanResult_(header, bssCapabilities);
			break;
		}
		default:
			break;
	}
}

void Link::processWlanPacket(std::span<uint8_t> packet) {
	Header header;
	if(!header.deserialize(packet))
		return;

	if(!addressedTo(header, mac_))
		return;

	switch(header.frameControl & Header::fcType) {
		case Header::Type::management:
			processManagementPacket_(header);
			break;
		case Header::Type::data:
			processDataPacket_(header);
			break;
	}
}

std::expected<void, Error> BssCapabilities::fromPacket(Header &packet) {
	constexpr size_t ssidLength = 32;

	auto data = packet.data;
	if(data.size() < 12)
		return std::unexpected{Error::malformed};

	capabilities = getLe16(data, 10);

	auto elements = data.subspan(12);
	while(!elements.empty()) {
		if(elements.size() < 2 || elements.size() - 2 < elements[1])
			return std::unexpected{Error::malformed};

		auto id = static_cast<ElementId>(elements[0]);
		auto body = elements.subspan(2, elements[1]);
		elements = elements.subspan(2 + body.size());

		switch(id) {
			case ElementId::ssid:
				if(body.size() > ssidLength)
					return std::unexpected{Error::malformed};

				ssid.assign(body.begin(), body.end());
				break;
			case ElementId::supportedRates:
			case ElementId::extendedSupportedRates:
				// TODO: there's some other useful info here
				for(uint8_t rate : body) {
					rates.set(rate & 0x7f);
					if(rate & 0x80)
						basicRates.set(rate & 0x7f);
				}
				break;
			case ElementId::channel:
				if(body.size() != 1)
					return std::unexpected{Error::malformed};

				channel = body[0];
				break;
		}
	}

	return {};
}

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
