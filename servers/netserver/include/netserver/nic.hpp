#pragma once

#include <array>
#include <arch/dma_pool.hpp>
#include <async/result.hpp>
#include <frg/logging.hpp>
#include <frg/formatting.hpp>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <format>
#include <functional>
#include <ostream>
#include <print>
#include <protocols/mbus/client.hpp>
#include <span>
#include <unordered_map>

namespace nic {
struct MacAddress {
	MacAddress() = default;
	explicit MacAddress(std::array<uint8_t, 6> data) : mac_{data} {}

	uint8_t &operator[](size_t idx);
	const uint8_t &operator[](size_t idx) const;
	inline uint8_t *data() {
		return mac_.data();
	}
	inline const uint8_t *data() const {
		return mac_.data();
	}

	friend bool operator==(const MacAddress &l, const MacAddress &r);
	friend bool operator!=(const MacAddress &l, const MacAddress &r);

	explicit operator bool() const {
		return !(mac_[0] == 0 && mac_[1] == 0 && mac_[2] == 0 && mac_[3] == 0 && mac_[4] == 0 && mac_[5] == 0);
	}

	inline friend uint8_t *begin(MacAddress &m) {
		return m.mac_.begin();
	}

	inline friend uint8_t *end(MacAddress &m) {
		return m.mac_.end();
	}
private:
	std::array<uint8_t, 6> mac_ = {};
};

enum EtherType : uint16_t {
	ETHER_TYPE_IP4 = 0x0800,
	ETHER_TYPE_ARP = 0x0806,
};

constexpr size_t ethernetHeaderSize = 14;

// The I/G bit of the first octet marks group (i.e. multicast and broadcast) addresses.
inline bool isGroupMac(const MacAddress &mac) {
	return mac[0] & 0x01;
}

struct PacketBuffer {
	PacketBuffer() = default;

	PacketBuffer(arch::dma_buffer frame, size_t headroom, size_t tailroom)
	: frame_{std::move(frame)}, usableSize_{frame_.size() - headroom - tailroom}, headroom_{headroom}, tailroom_{tailroom} {}

	[[nodiscard]] std::span<uint8_t> allocate(size_t size) {
		if(size > usableSize_ - allocated_)
			return {};

		allocated_ += size;
		auto view = frame_.subview(headroom_ + usableSize_ - allocated_ - allocatedHeadroom_, size);
		return {static_cast<uint8_t *>(view.data()), view.size()};
	}

	[[nodiscard]] std::span<uint8_t> allocateHead(size_t size) {
		if(size > headroom_ - allocatedHeadroom_)
			return {};

		allocatedHeadroom_ += size;
		auto view = frame_.subview(headroom_ + usableSize_ - allocated_ - allocatedHeadroom_, size);
		return {static_cast<uint8_t *>(view.data()), view.size()};
	}

	[[nodiscard]] std::span<uint8_t> allocateTail(size_t size) {
		if(size > tailroom_ - allocatedTailroom_)
			return {};

		auto view = frame_.subview(headroom_ + usableSize_ + allocatedTailroom_, size);
		allocatedTailroom_ += size;
		return {static_cast<uint8_t *>(view.data()), view.size()};
	}

	arch::dma_buffer_view view() {
		auto start = headroom_ + usableSize_ - allocated_ - allocatedHeadroom_;
		auto size = allocatedHeadroom_ + allocated_ + allocatedTailroom_;
		return frame_.subview(start, size);
	}

private:
	arch::dma_buffer frame_;
	size_t usableSize_ = 0;
	size_t allocated_ = 0;
	size_t headroom_ = 0;
	size_t allocatedHeadroom_ = 0;
	size_t tailroom_ = 0;
	size_t allocatedTailroom_ = 0;
};

// TODO(arsen): Expose interface for csum offloading, constructing frames, and
// other features of NICs
struct Link : std::enable_shared_from_this<Link> {
	Link(unsigned int mtu, arch::dma_pool *dmaPool,
		size_t txHeadroom = ethernetHeaderSize, size_t txTailroom = 0);
	virtual ~Link() = default;
	//! Sends an entire ethernet frame
	virtual async::result<void> send(PacketBuffer packet) = 0;
	async::result<void> sendTo(PacketBuffer packet, MacAddress to, EtherType type);
	//! Called by the driver for each received frame, in order.
	//! The frame is borrowed for the duration of the call; the driver reposts it afterwards.
	void feedPacket(arch::dma_buffer_view frame);
	arch::dma_pool *dmaPool();
	PacketBuffer allocatePacket(size_t size);

	MacAddress deviceMac();
	int index();
	void configureName(std::string prefix);
	std::string name();
	unsigned int mtu;
	unsigned int min_mtu;
	unsigned int max_mtu;
	unsigned int iff_flags();

	bool rawIp() {
		return raw_ip_;
	}

	mbus_ng::Properties mbusNetworkProperties() {
		return {
			{"net.ifname", mbus_ng::StringItem{name()}},
			{"net.ifindex", mbus_ng::StringItem{std::to_string(index())}},
		};
	}

	static std::shared_ptr<Link> byIndex(int index);
	static std::shared_ptr<Link> byName(std::string name);

	static std::unordered_map<int64_t, std::shared_ptr<nic::Link>> &getLinks();
protected:
	arch::dma_pool *dmaPool_;
	const size_t txHeadroom_;
	const size_t txTailroom_;
	MacAddress mac_;
	int index_;
	std::string namePrefix_;
	int nameId_ = -1;

	bool promiscuous_ = false;
	bool multicast_ = false;
	bool all_multicast_ = false;
	bool broadcast_ = false;
	bool l1_up_ = false;

	int extra_iff_flags_ = 0;

	bool raw_ip_ = false;
};

std::shared_ptr<Link> getLoopback();
} // namespace nic

inline std::ostream &operator<<(std::ostream &os, const nic::MacAddress &mac) {
    frg::to(os) << frg::fmt("{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return os;
}

template<>
struct std::formatter<nic::MacAddress, char> {
	template<class Ctx>
	constexpr Ctx::iterator parse(Ctx &ctx) {
		return ctx.begin();
	}

	template<class Ctx>
	Ctx::iterator format(const nic::MacAddress &mac, Ctx &ctx) const {
		return std::format_to(ctx.out(), "{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}",
				mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	}
};

template<>
struct std::hash<nic::MacAddress> {
	size_t operator()(const nic::MacAddress &mac) const noexcept {
		uint64_t v = 0;
		memcpy(&v, mac.data(), 6);
		return std::hash<uint64_t>{}(v);
	}
};
