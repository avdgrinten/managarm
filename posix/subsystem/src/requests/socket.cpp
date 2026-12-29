#include "common.hpp"
#include "../net.hpp"
#include "../extern_socket.hpp"
#include "../un-socket.hpp"
#include "../netlink/nl-socket.hpp"
#include "../vsock.hpp"
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <linux/netlink.h>

namespace requests {

namespace {

template<typename Reply>
async::result<std::expected<Reply, protocols::fs::Error>>
requestFromNetserver(managarm::fs::IfreqRequest &req) {
	auto [offer, send_req, send_tail, recv_resp] = co_await helix_ng::exchangeMsgs(
		co_await net::getNetLane(),
		helix_ng::offer(
			helix_ng::want_lane,
			helix_ng::sendBragiHeadTail(req, frg::stl_allocator{}),
			helix_ng::recvInline()
		)
	);
	if(auto e = checkServerIpc({offer.error(), send_req.error(), send_tail.error(),
			recv_resp.error()}); !e)
		co_return std::unexpected{e.error() | protocols::fs::toFsProtoError};

	auto preamble = bragi::read_preamble(recv_resp);
	if(preamble.error() || preamble.id() != bragi::message_id<Reply>) {
		std::cout << "posix: unexpected message in netserver forward" << std::endl;
		co_return std::unexpected{protocols::fs::Error::ioError};
	}

	std::vector<uint8_t> tail(preamble.tail_size());
	auto [recv_tail] = co_await helix_ng::exchangeMsgs(
		offer.descriptor(),
		helix_ng::recvBuffer(tail.data(), tail.size())
	);
	if(auto e = checkServerIpc(recv_tail.error()); !e)
		co_return std::unexpected{e.error() | protocols::fs::toFsProtoError};

	auto resp = bragi::parse_head_tail<Reply>(recv_resp, tail);
	if(!resp)
		co_return std::unexpected{protocols::fs::Error::ioError};
	co_return std::move(*resp);
}

template<typename Reply>
async::result<std::expected<void, DispatchError>>
relayToNetserver(helix::BorrowedDescriptor conversation, managarm::fs::IfreqRequest &req) {
	auto result = co_await requestFromNetserver<Reply>(req);

	Reply resp;
	if(result)
		resp = std::move(*result);
	else
		resp.set_error(result.error() | protocols::fs::toFsError);

	auto [send_resp, send_tail] = co_await helix_ng::exchangeMsgs(
		conversation,
		helix_ng::sendBragiHeadTail(resp, frg::stl_allocator{})
	);
	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	FRG_CO_TRY(checkClientIpc(send_tail.error()));
	co_return {};
}

} // namespace

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::NetserverRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	auto [pt_msg] = co_await helix_ng::exchangeMsgs(conversation, helix_ng::RecvInline());

	FRG_CO_TRY(checkClientIpc(pt_msg.error()));

	logRequest(logRequests, self, "NETSERVER_REQUEST", "ioctl");

	// Do not relay arbitrary messages: netserver's lane also serves requests that only posix may send.
	auto pt_preamble = bragi::read_preamble(pt_msg);
	if(pt_preamble.error())
		co_return std::unexpected(DispatchError::malformedMessage);
	auto pt_req = bragi::parse_head_only<managarm::fs::IfreqRequest>(pt_msg);
	pt_msg.reset();
	if(!pt_req)
		co_return std::unexpected(DispatchError::malformedMessage);
	auto tailRes = co_await dispatchTail(*pt_req, conversation, pt_preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());

	// The type of the reply depends on the command.
	if(pt_req->command() == SIOCGIFCONF) {
		FRG_CO_TRY(co_await relayToNetserver<managarm::fs::IfconfReply>(conversation, *pt_req));
	} else {
		FRG_CO_TRY(co_await relayToNetserver<managarm::fs::IfreqReply>(conversation, *pt_req));
	}
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::SocketRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	logRequest(logRequests, self, "SOCKET");

	managarm::posix::SocketResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);

	if(req.flags() & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SocketResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	smarter::shared_ptr<File, FileHandle> file;
	if(req.domain() == AF_UNIX) {
		if(req.socktype() != SOCK_DGRAM && req.socktype() != SOCK_STREAM
		&& req.socktype() != SOCK_SEQPACKET) {
			std::println("posix: unexpected socket type {:#x}", req.socktype());
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SocketResponse>(conversation, managarm::posix::Errors::UNSUPPORTED_SOCKET_TYPE));
			co_return {};
		}

		if(req.protocol()) {
			std::println("posix: unexpected protocol {:#x} for socket", req.protocol());
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SocketResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
			co_return {};
		}

		auto un = un_socket::createSocketFile(self.get(), req.flags() & SOCK_NONBLOCK, req.socktype());

		if(!un) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SocketResponse>(conversation, un.error() | toPosixProtoError));
			co_return {};
		}

		file = std::move(un.value());
	}else if(req.domain() == AF_NETLINK) {
		if(req.socktype() != SOCK_RAW && req.socktype() != SOCK_DGRAM) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SocketResponse>(conversation, managarm::posix::Errors::UNSUPPORTED_SOCKET_TYPE));
			co_return {};
		}
		// NL_ROUTE gets handled by the netserver.
		if(req.protocol() == NETLINK_ROUTE) {
			auto ext = co_await extern_socket::createSocket(self.get(),
				co_await net::getNetLane(),
				req.domain(),
				req.socktype(), req.protocol(),
				req.flags() & SOCK_NONBLOCK
			);
			if(!ext) {
				FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SocketResponse>(conversation, ext.error() | toPosixProtoError));
				co_return {};
			}
			file = std::move(ext.value());
		}else if(netlink::nl_socket::protocol_supported(req.protocol()))
			file = netlink::nl_socket::createSocketFile(creationOwnership(self.get()),
				req.protocol(), req.socktype(), req.flags() & SOCK_NONBLOCK);
		else {
			std::cout << std::format("posix: unhandled netlink protocol 0x{:X}",
				req.protocol()) << std::endl;
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SocketResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
			co_return {};
		}
	} else if (req.domain() == AF_INET || req.domain() == AF_PACKET) {
		// TODO: Require root for AF_PACKET (Linux: CAP_NET_RAW) and fail with EPERM otherwise.
		if(req.domain() == AF_PACKET && req.socktype() != SOCK_RAW) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SocketResponse>(conversation, managarm::posix::Errors::UNSUPPORTED_SOCKET_TYPE));
			co_return {};
		}

		auto ext = co_await extern_socket::createSocket(self.get(),
			co_await net::getNetLane(),
			req.domain(),
			req.socktype(), req.protocol(),
			req.flags() & SOCK_NONBLOCK);
		if(!ext) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SocketResponse>(conversation, ext.error() | toPosixProtoError));
			co_return {};
		}
		file = std::move(ext.value());
	}else if(req.domain() == AF_VSOCK) {
		if(req.socktype() != SOCK_STREAM) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SocketResponse>(conversation, managarm::posix::Errors::UNSUPPORTED_SOCKET_TYPE));
			co_return {};
		}
		if(req.protocol() && req.protocol() != PF_VSOCK) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SocketResponse>(conversation, managarm::posix::Errors::PROTOCOL_NOT_SUPPORTED));
			co_return {};
		}

		auto lane = vsock::getLane();
		if(!lane) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SocketResponse>(conversation, managarm::posix::Errors::ADDRESS_FAMILY_NOT_SUPPORTED));
			co_return {};
		}

		auto ext = co_await extern_socket::createSocket(self.get(),
			*lane,
			req.domain(),
			req.socktype(), req.protocol(),
			req.flags() & SOCK_NONBLOCK);
		if(!ext) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SocketResponse>(conversation, ext.error() | toPosixProtoError));
			co_return {};
		}
		file = std::move(ext.value());
	}else{
		std::cout << "posix: SOCKET: Handle unknown protocols families, this is: " << req.domain() << std::endl;
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SocketResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	auto fd = self->fileContext()->attachFile(file,
			req.flags() & SOCK_CLOEXEC);

	if (fd) {
		resp.set_fd(fd.value());
	} else {
		resp.set_error(fd.error() | toPosixProtoError);
	}

	auto [send_resp] = co_await helix_ng::exchangeMsgs(
			conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);

	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::SockpairRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	logRequest(logRequests, self, "SOCKPAIR");

	if(req.flags() & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SockpairResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	if(req.domain() != AF_UNIX) {
		std::cout << "\e[31mposix: socketpair() with domain " << req.domain() <<
				" is not implemented correctly\e[39m" << std::endl;
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SockpairResponse>(conversation, managarm::posix::Errors::ADDRESS_FAMILY_NOT_SUPPORTED));
		co_return {};
	}
	if(req.socktype() != SOCK_DGRAM && req.socktype() != SOCK_STREAM
			&& req.socktype() != SOCK_SEQPACKET) {
		std::cout << "\e[31mposix: socketpair() with socktype " << req.socktype() <<
				" is not implemented correctly\e[39m" << std::endl;
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SockpairResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}
	if(req.protocol() && req.protocol() != PF_UNSPEC) {
		std::cout << "\e[31mposix: socketpair() with protocol " << req.protocol() <<
				" is not implemented correctly\e[39m" << std::endl;
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SockpairResponse>(conversation, managarm::posix::Errors::PROTOCOL_NOT_SUPPORTED));
		co_return {};
	}

	auto pair = un_socket::createSocketPair(self.get(), req.flags() & SOCK_NONBLOCK, req.socktype());
	auto fd0 = self->fileContext()->attachFile(std::get<0>(pair),
			req.flags() & SOCK_CLOEXEC);
	auto fd1 = self->fileContext()->attachFile(std::get<1>(pair),
			req.flags() & SOCK_CLOEXEC);

	managarm::posix::SockpairResponse resp;
	if (fd0 && fd1) {
		resp.set_error(managarm::posix::Errors::SUCCESS);
		resp.set_fds({fd0.value(), fd1.value()});
	} else {
		resp.set_error((!fd0 ? fd0.error() : fd1.error()) | toPosixProtoError);
		if (fd0)
			(void)self->fileContext()->closeFile(fd0.value());
		if (fd1)
			(void)self->fileContext()->closeFile(fd1.value());
	}

	auto [send_resp] = co_await helix_ng::exchangeMsgs(
			conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);

	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::AcceptRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	logRequest(logRequests, self, "ACCEPT", "fd={}", req.fd());

	auto sockfile = self->fileContext()->getFile(req.fd());
	if(!sockfile) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::AcceptResponse>(conversation, managarm::posix::Errors::NO_SUCH_FD));
		co_return {};
	}

	auto newfileResult = co_await sockfile->accept(self.get());
	if(!newfileResult) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::AcceptResponse>(conversation, newfileResult.error() | toPosixProtoError));
		co_return {};
	}
	auto newfile = newfileResult.value();
	auto fd = self->fileContext()->attachFile(std::move(newfile));

	managarm::posix::AcceptResponse resp;
	if (fd) {
		resp.set_error(managarm::posix::Errors::SUCCESS);
		resp.set_fd(fd.value());
	} else {
		resp.set_error(fd.error() | toPosixProtoError);
	}

	auto [send_resp] = co_await helix_ng::exchangeMsgs(
			conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);

	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

} // namespace requests
