#include <arpa/inet.h>
#include <async/algorithm.hpp>
#include <async/execution.hpp>
#include <core/bpf.hpp>
#include <linux/filter.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <sys/epoll.h>

#include "raw.hpp"

Raw &raw() {
	static Raw inst;
	return inst;
}

static async::result<void> serveLanes(
	helix::UniqueLane ctrlLane,
	helix::UniqueLane ptLane,
	smarter::shared_ptr<RawSocket> sock
) {
	co_await async::race_and_cancel(
		[&](async::cancellation_token) {
			return protocols::fs::serveFile(std::move(ctrlLane),
					sock.get(), &RawSocket::ops);
		},
		[&](async::cancellation_token ct) {
			return protocols::fs::servePassthrough(std::move(ptLane),
					sock, &RawSocket::ops, ct);
		}
	);
	sock->handleClose();
}

managarm::fs::Errors Raw::serveSocket(helix::UniqueLane ctrlLane, helix::UniqueLane ptLane, int type, int proto, int flags) {
	(void) flags;

	// TODO: Support SOCK_DGRAM, which strips the link-layer header on receive.
	if(type != SOCK_RAW)
		return managarm::fs::Errors::ILLEGAL_ARGUMENT;

	auto raw_socket = smarter::make_shared<RawSocket>(this, ntohs(static_cast<uint16_t>(proto)));
	sockets_.push_back(raw_socket);
	async::detach(serveLanes(std::move(ctrlLane), std::move(ptLane), raw_socket));

	return managarm::fs::Errors::SUCCESS;
}

void Raw::feedPacket(uint16_t ethertype, arch::dma_buffer_view frame) {
	// Like Linux, 802.3 frames carry a length here and are classified as raw 802.3 or 802.2 LLC.
	if(ethertype < ETH_P_802_3_MIN) {
		auto data = static_cast<const uint8_t *>(frame.data());
		bool raw8023 = frame.size() >= nic::ethernetHeaderSize + 2
				&& data[14] == 0xFF && data[15] == 0xFF;
		ethertype = raw8023 ? ETH_P_802_3 : ETH_P_802_2;
	}

	for(auto s = sockets_.begin(); s != sockets_.end(); s++) {
		if(!(*s)->accepts(ethertype))
			continue;

		size_t accept_bytes = SIZE_MAX;

		if((*s)->filter_) {
			Bpf bpf{(*s)->filter_.value()};
			accept_bytes = bpf.run(frame);

			if(!accept_bytes)
				continue;
		}

		// The frame is only borrowed for the duration of this call, so we have to copy it.
		auto snapLen = std::min(frame.size(), accept_bytes);
		if(!(*s)->rcvBudget_.tryCharge(snapLen))
			continue;
		arch::dma_buffer snapshot{nullptr, snapLen};
		memcpy(snapshot.data(), frame.data(), snapLen);

		(*s)->queue_.emplace(RawSocket::PacketInfo{frame.size(), std::move(snapshot)});
		(*s)->_inSeq = ++(*s)->_currentSeq;
		(*s)->_statusBell.raise();
	}
}

bool RawSocket::accepts(uint16_t ethertype) const {
	// Like Linux, protocol 0 does not receive anything until bind() sets a protocol.
	if(!proto)
		return false;
	return proto == ETH_P_ALL || proto == ethertype;
}

void RawSocket::handleClose() {
	std::erase_if(parent->sockets_, [this](const auto &s) { return s.get() == this; });
}

async::result<protocols::fs::Error> RawSocket::bind(void* obj,
		helix_ng::CredentialsView creds, const void *addr_ptr, size_t addr_size) {
	(void) creds;

	if(!addr_ptr || addr_size < sizeof(sockaddr_ll))
		co_return protocols::fs::Error::illegalArguments;

	auto self = static_cast<RawSocket *>(obj);
	auto sa_ll = reinterpret_cast<const sockaddr_ll *>(addr_ptr);
	if(sa_ll->sll_family != AF_PACKET)
		co_return protocols::fs::Error::illegalArguments;

	std::shared_ptr<nic::Link> link;
	if(sa_ll->sll_ifindex == 0) {
		auto &links = nic::Link::getLinks();
		if(!links.empty())
			link = links.begin()->second;
	} else {
		link = nic::Link::byIndex(sa_ll->sll_ifindex);
	}

	if(!link)
		co_return protocols::fs::Error::noBackingDevice;

	self->link = std::move(link);
	if(sa_ll->sll_protocol)
		self->proto = ntohs(sa_ll->sll_protocol);

	co_return protocols::fs::Error::none;
}

async::result<frg::expected<protocols::fs::Error, size_t>> RawSocket::write(void *obj,
		helix_ng::CredentialsView credentials, const void *buffer, size_t length) {
	(void) credentials;

	auto self = static_cast<RawSocket *>(obj);
	if(!self->link)
		co_return protocols::fs::Error::noBackingDevice;
	if(length < nic::ethernetHeaderSize)
		co_return protocols::fs::Error::illegalArguments;
	// Like Linux, leave room for an 802.1Q tag if the frame carries one.
	auto data = static_cast<const uint8_t *>(buffer);
	size_t vlanTagSize = ((data[12] << 8) | data[13]) == ETH_P_8021Q ? 4 : 0;
	if(length > self->link->mtu + nic::ethernetHeaderSize + vlanTagSize)
		co_return protocols::fs::Error::messageSize;

	auto packet = self->link->allocatePacket(length);
	auto body = packet.allocate(length);
	memcpy(body.data(), buffer, length);
	if (self->link->rawIp()) {
		std::println("netserver: Cannot send from raw socket to IP-only NIC");
		co_return length;
	}
	co_await self->link->send(std::move(packet));

	co_return length;
}

async::result<protocols::fs::RecvResult> RawSocket::recvmsg(void *obj,
			helix_ng::CredentialsView creds, uint32_t flags, void *data, size_t len,
			void *addr_buf, size_t addr_size, size_t max_ctrl_len) {
	(void) creds;
	(void) flags;
	(void) addr_buf;
	(void) addr_size;

	auto self = static_cast<RawSocket *>(obj);

	auto element = co_await self->queue_.async_get();
	assert(element);
	self->rcvBudget_.release(element->buffer.size());

	size_t data_len = std::min(len, element->buffer.size());
	memcpy(data, element->buffer.data(), data_len);

	protocols::fs::CtrlBuilder ctrl{max_ctrl_len};

	if(self->packetAuxData_) {
		auto truncated = ctrl.message(SOL_PACKET, PACKET_AUXDATA, sizeof(struct tpacket_auxdata));
		if(!truncated)
			ctrl.write<struct tpacket_auxdata>({
				.tp_status = (TP_STATUS_USER | TP_STATUS_CSUM_VALID),
				.tp_len = static_cast<uint32_t>(element->len),
				.tp_snaplen = static_cast<uint32_t>(element->buffer.size()),
			});
	}

	co_return protocols::fs::RecvData{ctrl.buffer(), data_len, 0, 0};
}

async::result<frg::expected<protocols::fs::Error>> RawSocket::setSocketOption(void *obj,
		int layer, int number, std::vector<char> optbuf) {
	auto self = static_cast<RawSocket *>(obj);

	if(layer == SOL_SOCKET && number == SO_ATTACH_FILTER) {
		if(optbuf.size() % sizeof(struct sock_filter))
			co_return protocols::fs::Error::illegalArguments;

		if(self->filterLocked_)
			co_return protocols::fs::Error::insufficientPermissions;

		Bpf bpf{optbuf};
		if(!bpf.validate())
			co_return protocols::fs::Error::illegalArguments;

		self->filter_ = optbuf;
	} else if(layer == SOL_SOCKET && number == SO_DETACH_FILTER) {
		if(self->filterLocked_)
			co_return protocols::fs::Error::insufficientPermissions;

		self->filter_ = std::nullopt;
	} else if(layer == SOL_SOCKET && number == SO_LOCK_FILTER) {
		if(optbuf.size() < sizeof(int))
			co_return protocols::fs::Error::illegalArguments;
		auto opt = *reinterpret_cast<int *>(optbuf.data());
		if(!opt && self->filterLocked_)
			co_return protocols::fs::Error::insufficientPermissions;
		else
			self->filterLocked_ = true;
	} else if(layer == SOL_PACKET && number == PACKET_AUXDATA) {
		if(optbuf.size() < sizeof(int))
			co_return protocols::fs::Error::illegalArguments;
		auto opt = *reinterpret_cast<int *>(optbuf.data());
		self->packetAuxData_ = (opt != 0);
	} else {
		printf("netserver: unhandled setsockopt layer %d number %d\n", layer, number);
		co_return protocols::fs::Error::invalidProtocolOption;
	}

	co_return {};
}

async::result<frg::expected<protocols::fs::Error, protocols::fs::PollWaitResult>> RawSocket::pollWait(
		void *obj, uint64_t past_seq, int mask, async::cancellation_token cancellation) {
	auto self = static_cast<RawSocket *>(obj);
	if(past_seq > self->_currentSeq)
		co_return protocols::fs::Error::illegalArguments;
	int edges = 0;

	while(true) {
		// For now making sockets always writable is sufficient.
		edges = EPOLLOUT | EPOLLWRNORM | EPOLLWRBAND;
		if(self->_inSeq > past_seq)
			edges |= EPOLLIN | EPOLLRDNORM;

		if (edges & mask)
			break;

		if (!co_await self->_statusBell.async_wait(cancellation))
			break;
	}

	co_return protocols::fs::PollWaitResult(self->_currentSeq, edges & mask);
}

async::result<frg::expected<protocols::fs::Error, protocols::fs::PollStatusResult>> RawSocket::pollStatus(void *obj) {
	auto self = static_cast<RawSocket *>(obj);
	int events = EPOLLOUT | EPOLLWRNORM | EPOLLWRBAND;
	if(!self->queue_.empty())
		events |= EPOLLIN | EPOLLRDNORM;

	co_return protocols::fs::PollStatusResult(self->_currentSeq, events);
}
