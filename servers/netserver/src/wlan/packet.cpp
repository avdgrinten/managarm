#include <algorithm>
#include <array>
#include <linux/if_ether.h>
#include <netserver/wlan.hpp>
#include <utility>
#include <vector>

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

	constexpr std::array<uint8_t, 6> snapHeader{0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00};

	enum class ElementId : uint8_t {
		ssid = 0,
		supportedRates = 1,
		channel = 3,
		extendedSupportedRates = 50,
	};

	void appendElement(std::vector<uint8_t> &elements, ElementId id, std::span<uint8_t> body) {
		elements.push_back(static_cast<uint8_t>(id));
		elements.push_back(body.size());
		elements.insert(elements.end(), body.begin(), body.end());
	}

	void appendRates(std::vector<uint8_t> &elements, const std::bitset<128> &rateBitmap) {
		std::vector<uint8_t> rates;
		for(size_t rate = 0; rate < rateBitmap.size(); ++rate) {
			if(rateBitmap.test(rate))
				rates.push_back(rate);
		}

		auto supportedRates = std::span{rates}.first(std::min<size_t>(rates.size(), 8));
		auto extendedRates = std::span{rates}.subspan(supportedRates.size());

		appendElement(elements, ElementId::supportedRates, supportedRates);
		if(!extendedRates.empty())
			appendElement(elements, ElementId::extendedSupportedRates, extendedRates);
	}
}

namespace nic::wlan {

arch::bit_value<uint16_t> Link::nextTxSequence_() {
	return Header::scSequence(txSequence_.fetch_add(1, std::memory_order_relaxed));
}

bool Link::isDuplicate_(Header &header) {
	if(isGroupMac(header.addresses[0]))
		return false;

	RxSequenceControl frame{header.addresses[1], static_cast<uint16_t>(header.sequenceControl)};
	auto last = lastReceived_.exchange(frame, std::memory_order_relaxed);

	if (!(header.frameControl & Header::fcRetry))
		return false;

	return last.transmitter == frame.transmitter && last.sequenceControl == frame.sequenceControl;
}

void Link::processDataPacket_(Header &header) {
	if((header.frameControl & Header::fcDataSubtype) != Header::Subtype::Data::data)
		return;

	if((header.frameControl & Header::fcToDs) || !(header.frameControl & Header::fcFromDs))
		return;

	auto bss = bss_.load();
	if(!bss || bss->address != header.addresses[1])
		return;

	// TODO: Encryption.
	if(header.frameControl & Header::fcProtectedFrame)
		return;

	// TODO: Support reassembly.
	if((header.frameControl & Header::fcMoreFragments) || (header.sequenceControl & Header::scFragment))
		return;

	auto destination = header.addresses[0];
	auto source = header.addresses[2];

	// Packets that got echoed back.
	if(isGroupMac(destination) && source == mac_)
		return;

	if(header.data.size() < snapHeader.size() + 2)
		return;

	if(!std::ranges::equal(header.data.first(snapHeader.size()), snapHeader))
		return;

	// The ethertype is already in place.
	auto ethernetFrame = header.data.data() - 6;
	memcpy(ethernetFrame, destination.data(), sizeof(MacAddress));
	memcpy(ethernetFrame + sizeof(MacAddress), source.data(), sizeof(MacAddress));

	feedPacket(arch::dma_buffer_view{nullptr, ethernetFrame, header.data.size() + 6});
}

async::result<void> Link::send(PacketBuffer packet) {
	auto bss = bss_.load();
	if(!bss)
		co_return;

	auto ethernetHeader = static_cast<uint8_t *>(packet.view().data());
	uint16_t ethertype = ethernetHeader[12] << 8 | ethernetHeader[13];

	Header header;
	header.frameControl = Header::fcType(Header::Type::data)
		| Header::fcDataSubtype(Header::Subtype::Data::data)
		| Header::fcToDs(true);
	header.addresses[0] = bss->address;
	memcpy(header.addresses[1].data(), ethernetHeader + 6, sizeof(MacAddress));
	memcpy(header.addresses[2].data(), ethernetHeader, sizeof(MacAddress));
	header.sequenceControl = nextTxSequence_();

	if(ethertype >= ETH_P_802_3_MIN) {
		auto headroom = packet.allocateHead(18);
		assert(headroom.size() == 18);

		std::ranges::copy(snapHeader, ethernetHeader + 6);
	}else {
		auto headroom = packet.allocateHead(10);
		assert(headroom.size() == 10);
	}

	auto view = packet.view();
	std::span<uint8_t> frame{static_cast<uint8_t *>(view.data()), view.size()};

	auto serializeResult = header.serialize(frame);
	assert(serializeResult);

	(void)co_await sendWlanPacket(std::move(packet));
}

void Link::processManagementPacket_(Header &header, std::span<uint8_t> packet) {
	switch(header.frameControl & Header::fcManagementSubtype) {
		case Header::Subtype::Management::probeResponse:
		case Header::Subtype::Management::beacon: {
			BssCapabilities bssCapabilities;
			if(!bssCapabilities.fromPacket(header))
				return;

			processScanResult_(header, bssCapabilities);
			break;
		}
		case Header::Subtype::Management::authentication: {
			AuthenticationData authData;
			if(!authData.fromPacket(header))
				return;

			processAuthResult_(header, packet, authData);
			break;
		}
		case Header::Subtype::Management::associationResponse: {
			AssociationData assocData;
			if(!assocData.fromPacket(header))
				return;

			processAssocResult_(header, packet, assocData);
			break;
		}
		case Header::Subtype::Management::disassociation:
			processDisassociation_(header, packet);
			break;
		case Header::Subtype::Management::deauthentication:
			processDeauthentication_(header, packet);
			break;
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

	auto bss = bss_.load();
	if(bss && header.addresses[1] != bss->address)
		return;

	if(isDuplicate_(header))
		return;

	switch(header.frameControl & Header::fcType) {
		case Header::Type::management:
			processManagementPacket_(header, packet);
			break;
		case Header::Type::data:
			processDataPacket_(header);
			break;
	}
}

PacketBuffer Link::makeProbeRequest_(int channel) {
	std::vector<uint8_t> elements;
	appendElement(elements, ElementId::ssid, {});
	appendRates(elements, capabilities_.rates);
	uint8_t channelBody[] = {static_cast<uint8_t>(channel)};
	appendElement(elements, ElementId::channel, channelBody);

	MacAddress broadcast{{0xff, 0xff, 0xff, 0xff, 0xff, 0xff}};

	Header header;
	header.frameControl = Header::fcType(Header::Type::management)
		| Header::fcManagementSubtype(Header::Subtype::Management::probeRequest);
	header.addresses[0] = broadcast;
	header.addresses[1] = mac_;
	header.addresses[2] = broadcast;
	header.sequenceControl = nextTxSequence_();

	auto headerSize = header.size().value();
	auto packet = allocatePacket(headerSize + elements.size());

	auto body = packet.allocate(elements.size());
	assert(body.size() == elements.size());
	memcpy(body.data(), elements.data(), elements.size());

	auto serializeResult = header.serialize(packet.allocate(headerSize));
	assert(serializeResult);

	return packet;
}

PacketBuffer Link::makeAuthRequest_(std::shared_ptr<Bss> bss, AuthenticationData &authData) {
	auto bodySize = 6 + authData.extraIEs.size();

	Header header;
	header.frameControl = Header::fcType(Header::Type::management)
		| Header::fcManagementSubtype(Header::Subtype::Management::authentication);
	header.addresses[0] = bss->address;
	header.addresses[1] = mac_;
	header.addresses[2] = bss->address;
	header.sequenceControl = nextTxSequence_();

	auto headerSize = header.size().value();
	auto packet = allocatePacket(headerSize + bodySize);

	auto body = packet.allocate(bodySize);
	assert(body.size() == bodySize);
	putLe16(body, 0, arch::bit_value<uint16_t>{static_cast<uint16_t>(authData.algorithm)});
	putLe16(body, 2, arch::bit_value<uint16_t>{static_cast<uint16_t>(authData.transaction)});
	putLe16(body, 4, arch::bit_value<uint16_t>{static_cast<uint16_t>(authData.status)});
	std::ranges::copy(authData.extraIEs, body.subspan(6).begin());

	auto serializeResult = header.serialize(packet.allocate(headerSize));
	assert(serializeResult);

	return packet;
}

PacketBuffer Link::makeAssocRequest_(std::shared_ptr<Bss> bss, std::span<uint8_t> extraIEs) {
	std::vector<uint8_t> elements;
	appendElement(elements, ElementId::ssid, bss->capabilities.ssid);
	appendRates(elements, capabilities_.rates & bss->capabilities.rates);
	elements.insert(elements.end(), extraIEs.begin(), extraIEs.end());

	Header header;
	header.frameControl = Header::fcType(Header::Type::management)
		| Header::fcManagementSubtype(Header::Subtype::Management::associationRequest);
	header.addresses[0] = bss->address;
	header.addresses[1] = mac_;
	header.addresses[2] = bss->address;
	header.sequenceControl = nextTxSequence_();

	auto bodySize = 4 + elements.size();
	auto headerSize = header.size().value();
	auto packet = allocatePacket(headerSize + bodySize);

	auto body = packet.allocate(bodySize);
	assert(body.size() == bodySize);

	putLe16(body, 0, BssCapabilities::capEss(true)
		| BssCapabilities::capShortPreamble(true)
		| BssCapabilities::capShortSlotTime(true)
		| BssCapabilities::capPrivacy(bss->capabilities.capabilities & BssCapabilities::capPrivacy));
	putLe16(body, 2, arch::bit_value<uint16_t>{10}); // Unused until power saving is implemented.
	std::ranges::copy(elements, body.subspan(4).begin());

	auto serializeResult = header.serialize(packet.allocate(headerSize));
	assert(serializeResult);

	return packet;
}

PacketBuffer Link::makeDeauthPacket_(std::shared_ptr<Bss> bss, uint16_t reason) {
	Header header;
	header.frameControl = Header::fcType(Header::Type::management)
		| Header::fcManagementSubtype(Header::Subtype::Management::deauthentication);
	header.addresses[0] = bss->address;
	header.addresses[1] = mac_;
	header.addresses[2] = bss->address;
	header.sequenceControl = nextTxSequence_();

	auto headerSize = header.size().value();
	auto packet = allocatePacket(headerSize + 2);

	auto body = packet.allocate(2);
	assert(body.size() == 2);

	putLe16(body, 0, arch::bit_value<uint16_t>{reason});

	auto serializeResult = header.serialize(packet.allocate(headerSize));
	assert(serializeResult);

	return packet;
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

std::expected<void, Error> AuthenticationData::fromPacket(Header &packet) {
	auto data = packet.data;
	if(data.size() < 6)
		return std::unexpected{Error::malformed};

	algorithm = static_cast<AuthAlgorithm>(static_cast<uint16_t>(getLe16(data, 0)));
	transaction = static_cast<uint16_t>(getLe16(data, 2));
	status = static_cast<uint16_t>(getLe16(data, 4));
	extraIEs = data.subspan(6);

	return {};
}

std::expected<void, Error> AssociationData::fromPacket(Header &packet) {
	auto data = packet.data;
	if(data.size() < 6)
		return std::unexpected{Error::malformed};

	status = static_cast<uint16_t>(getLe16(data, 2));
	associationId = static_cast<uint16_t>(getLe16(data, 4)) & 0x07ff;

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
