#pragma once

#include <arch/variable.hpp>
#include <bitset>
#include <cstdint>
#include <expected>
#include <span>
#include <netserver/nic.hpp>
#include <memory>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace nic::wlan {

inline constexpr int channelCount2Ghz = 14;

enum class [[nodiscard]] Error {
	notEnoughSpace,
	unsupported,
	busy,
	malformed,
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
			beacon = 8,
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

	static constexpr arch::field<uint16_t, unsigned int> scFragment{0, 4};
	static constexpr arch::field<uint16_t, unsigned int> scSequence{4, 12};

	arch::bit_value<uint16_t> frameControl{0};
	arch::bit_value<uint16_t> durationId{0};
	MacAddress addresses[4];
	arch::bit_value<uint16_t> sequenceControl{0};

	std::span<uint8_t> data;
};

struct BssCapabilities {
	[[nodiscard]] std::expected<void, Error> fromPacket(Header &packet);

	static constexpr arch::field<uint16_t, bool> capEss{0, 1};
	static constexpr arch::field<uint16_t, bool> capPrivacy{4, 1};
	static constexpr arch::field<uint16_t, bool> capShortPreamble{5, 1};
	static constexpr arch::field<uint16_t, bool> capShortSlotTime{10, 1};

	arch::bit_value<uint16_t> capabilities{0};
	std::bitset<128> rates;
	std::bitset<128> basicRates;
	std::vector<uint8_t> ssid;
	int channel = 0;
};

struct Bss {
	MacAddress address;
	BssCapabilities capabilities;
};

struct BssCache {
	explicit BssCache(size_t maxEntries) : maxEntries_{maxEntries} {}

	void clear() {
		std::unique_lock lock{mutex_};
		map_.clear();
	}

	std::shared_ptr<Bss> getBss(MacAddress address) {
		std::shared_lock lock{mutex_};
		auto it = map_.find(address);
		return it != map_.end() ? it->second : nullptr;
	}

	void putBss(std::shared_ptr<Bss> bss) {
		std::unique_lock lock{mutex_};

		if(map_.size() == maxEntries_)
			return;

		map_[bss->address] = bss;
	}
private:
	size_t maxEntries_;
	std::unordered_map<MacAddress, std::shared_ptr<Bss>> map_;
	std::shared_mutex mutex_;
};

using RegulatoryFlags = uint32_t;
inline constexpr RegulatoryFlags regulatoryDisabled = 1;
inline constexpr RegulatoryFlags regulatoryPassive = 2;

struct RegulatoryRules {
	RegulatoryFlags flags;
	int maxDbm;
};

struct RegulatoryDatabase {
	RegulatoryDatabase() {
		// By default we can expect to be able to transmit on channels 1-11 on most
		// areas of the world. Channels 12 and 13 can be transmitted on if there are
		// APs there and channel 14 is Japan only.
		for(int i = 0; i < 11; ++i)
			rules_[i] = {0, 20};

		rules_[11] = {regulatoryPassive, 20};
		rules_[12] = {regulatoryPassive, 20};
		rules_[13] = {regulatoryDisabled, 0};
	}

	RegulatoryRules getRules(int channel) {
		if(channel <= 0 || channel > channelCount2Ghz)
			return {regulatoryDisabled, 0};

		std::shared_lock lock{mutex_};
		return rules_[channel - 1];
	}

	void setRules(int channel, RegulatoryRules rules) {
		assert(channel > 0 && channel <= channelCount2Ghz);

		std::unique_lock lock{mutex_};
		rules_[channel - 1] = rules;
	}
private:
	std::shared_mutex mutex_;
	RegulatoryRules rules_[channelCount2Ghz];
};

struct LinkCapabilities {
	bool supportsChannel(int channel) {
		return channel > 0 && channel <= channelCount2Ghz && channels.test(channel - 1);
	}

	std::bitset<channelCount2Ghz> channels;
	std::bitset<128> rates;
};

enum class AuthAlgorithm {
	open = 0
};

struct AuthenticationData {
	[[nodiscard]] std::expected<void, Error> fromPacket(Header &packet);

	AuthAlgorithm algorithm;
	int transaction;
	int status;
	std::span<uint8_t> extraIEs;
};

struct AssociationData {
	[[nodiscard]] std::expected<void, Error> fromPacket(Header &packet);

	int status;
	int associationId;
};

class Link : public nic::Link {
public:
	Link(unsigned int mtu, arch::dma_pool *dmaPool, LinkCapabilities capabilities)
	: nic::Link{mtu, dmaPool, 32}, capabilities_{capabilities} {
		configureName("wlan");
	}

	async::result<void> send(PacketBuffer packet) override;

	async::result<std::expected<void, Error>> scan();
	async::result<std::expected<void, Error>> authenticate(std::shared_ptr<Bss> bss, AuthenticationData &authData);
	async::result<std::expected<void, Error>> associate(std::shared_ptr<Bss> bss, std::span<uint8_t> extraIEs);
	async::result<std::expected<void, Error>> deauthenticate(std::shared_ptr<Bss> bss, uint16_t reason);

protected:
	virtual async::result<std::expected<void, Error>> setChannel(int channel, int maxDbm) = 0;
	virtual async::result<std::expected<void, Error>> setRate(int rate) = 0;
	virtual async::result<std::expected<void, Error>> sendWlanPacket(PacketBuffer packet) = 0;
	void processWlanPacket(std::span<uint8_t> packet);

private:
	enum class State {
		down,
		scanning,
		authenticating,
		associating,
		associated,
		deauthenticating,
	};

	struct ScanState {
		std::atomic<int> channel = 0;
		std::atomic<bool> accepting = false;
	};

	struct AuthState {
		std::shared_ptr<Bss> bss;
		AuthAlgorithm authAlgorithm = AuthAlgorithm::open;
		int authTransaction = 0;
	};

	struct AssocState {
		std::shared_ptr<Bss> bss;
	};

	struct RxSequenceControl {
		MacAddress transmitter;
		uint16_t sequenceControl;
	};

	std::shared_ptr<Link> self_() {
		return std::static_pointer_cast<Link>(shared_from_this());
	}

	async::result<std::expected<void, Error>> tuneTo_(std::shared_ptr<Bss> bss);
	bool cancelAuth_(MacAddress &address, State nextState = State::down);
	bool cancelAssoc_(MacAddress &address, State nextState = State::down);
	bool leaveBss_(MacAddress &address, State nextState = State::down);

	arch::bit_value<uint16_t> nextTxSequence_();
	bool isDuplicate_(Header &header);

	async::result<void> scanNextChannel_(std::shared_ptr<Link> self, int channel, uint64_t nsWait);
	void processScanResult_(Header &header, BssCapabilities &bssCapabilities);
	void processAuthResult_(Header &header, std::span<uint8_t> packet, AuthenticationData &authData);
	void processAssocResult_(Header &header, std::span<uint8_t> packet, AssociationData &assocData);
	void processDisassociation_(Header &header, std::span<uint8_t> packet);
	void processDeauthentication_(Header &header, std::span<uint8_t> packet);

	void processDataPacket_(Header &header);
	void processManagementPacket_(Header &header, std::span<uint8_t> packet);

	PacketBuffer makeProbeRequest_(int channel);
	PacketBuffer makeAuthRequest_(std::shared_ptr<Bss> bss, AuthenticationData &authData);
	PacketBuffer makeAssocRequest_(std::shared_ptr<Bss> bss, std::span<uint8_t> extraIEs);
	PacketBuffer makeDeauthPacket_(std::shared_ptr<Bss> bss, uint16_t reason);

	LinkCapabilities capabilities_;
	std::atomic<State> state_;
	RegulatoryDatabase regulatoryDatabase_;
	BssCache bssCache_{1000};
	std::atomic<std::shared_ptr<ScanState>> scanState_;
	std::atomic<std::shared_ptr<AuthState>> authState_;
	std::atomic<std::shared_ptr<AssocState>> assocState_;

	std::atomic<std::shared_ptr<Bss>> bss_;

	std::atomic<uint16_t> txSequence_{0};
	std::atomic<RxSequenceControl> lastReceived_;
};

} // namespace nic::wlan
