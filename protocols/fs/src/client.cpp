
#include <atomic>
#include <bragi/helpers-std.hpp>
#include <iostream>
#include <optional>

#include "fs.bragi.hpp"
#include "protocols/fs/client.hpp"

namespace protocols {
namespace fs {

namespace {

// A File can be used from several threads, but a std::atomic member would make it immovable.
std::atomic<uint64_t> nextCancellationId{1};

// Like helix_ng::exchangeMsgs(), but sends a CancelOperation for cancelId on the same lane
// if ct is cancelled while the request is in flight.
template <typename... Args>
auto exchangeMsgsCancelViaLane(helix::BorrowedDescriptor lane, helix::BorrowedDescriptor credsToken,
		uint64_t cancelId, async::cancellation_token ct, Args... args)
		-> async::result<decltype(helix_ng::createResultsTuple(args...))> {
	auto exchange = helix_ng::exchangeMsgs(lane, std::move(args)...);
	std::optional<decltype(helix_ng::createResultsTuple(args...))> results;

	// The request is a plain sender, not a coroutine: race_and_cancel() starts its branches in
	// order and the sender submits synchronously, so the CancelOperation cannot overtake it.
	co_await async::race_and_cancel(
		[&](auto) {
			return async::transform(std::move(exchange), [&](auto r) { results = std::move(r); });
		},
		async::lambda([&](auto c) -> async::result<void> {
			co_await async::suspend_indefinitely(c, ct);

			if (!ct.is_cancellation_requested())
				co_return;

			managarm::fs::CancelOperation req;
			req.set_cancellation_id(cancelId);

			auto [offer, send_req, imbue_creds] =
			co_await helix_ng::exchangeMsgs(
				lane,
				helix_ng::offer(
					helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
					helix_ng::imbueCredentials(credsToken)
				)
			);

			// A server that closed the lane has no operation left to cancel.
			(void)checkServerIpc({offer.error(), send_req.error(), imbue_creds.error()});
		})
	);

	co_return std::move(*results);
}

} // anonymous namespace

async::result<Error> synchronize(helix::BorrowedDescriptor lane, SynchronizeFlags flags) {
	managarm::fs::SynchronizeRequest req;
	if(flags == SynchronizeFlags::dataOnly)
		req.set_flags(managarm::fs::SynchronizeFlags::DATA_ONLY);
	else
		req.set_flags(0);

	auto [offer, sendReq, recvResp] = co_await helix_ng::exchangeMsgs(
		lane,
		helix_ng::offer(
			helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
			helix_ng::recvInline()
		)
	);
	// Servers that do not implement synchronization dismiss the request, which yields notSupported.
	// In contrast, a server that exited may have lost data.
	if(auto e = checkServerIpc({offer.error(), sendReq.error(), recvResp.error()}); !e)
		co_return e.error() | toFsProtoError;

	auto resp = bragi::parse_head_only<managarm::fs::SynchronizeResponse>(recvResp);
	if(!resp)
		co_return Error::ioError;
	co_return resp->error() | toFsProtoError;
}

File::File(helix::UniqueDescriptor lane)
: _lane(std::move(lane)) {
	HelHandle credsToken;
	HEL_CHECK(helCreateToken(&credsToken));
	credsToken_ = helix::UniqueDescriptor{credsToken};
}

async::result<std::expected<int64_t, Error>> File::seekAbsolute(int64_t offset) {
	managarm::fs::CntRequest req;
	req.set_req_type(managarm::fs::CntReqType::SEEK_ABS);
	req.set_rel_offset(offset);

	auto ser = req.SerializeAsString();
	uint8_t buffer[128];

	auto [offer, send_req, recv_resp] =
		co_await helix_ng::exchangeMsgs(
			_lane,
			helix_ng::offer(
				helix_ng::sendBuffer(ser.data(), ser.size()),
				helix_ng::recvBuffer(buffer, 128)
			)
		);

	if(auto e = checkServerIpc({offer.error(), send_req.error(), recv_resp.error()}); !e)
		co_return std::unexpected{e.error() | toFsProtoError};

	managarm::fs::SvrResponse resp;
	if(!resp.ParseFromArray(buffer, recv_resp.actualLength()))
		co_return std::unexpected{Error::ioError};
	if(resp.error() != managarm::fs::Errors::SUCCESS)
		co_return std::unexpected{resp.error() | toFsProtoError};
	co_return resp.offset();
}

async::result<std::expected<int64_t, Error>> File::seekRelative(int64_t offset) {
	managarm::fs::CntRequest req;
	req.set_req_type(managarm::fs::CntReqType::SEEK_REL);
	req.set_rel_offset(offset);

	auto ser = req.SerializeAsString();

	auto [offer, send_req, recv_resp] =
		co_await helix_ng::exchangeMsgs(
			_lane,
			helix_ng::offer(
				helix_ng::sendBuffer(ser.data(), ser.size()),
				helix_ng::recvInline()
			)
		);

	if(auto e = checkServerIpc({offer.error(), send_req.error(), recv_resp.error()}); !e)
		co_return std::unexpected{e.error() | toFsProtoError};

	auto resp = bragi::parse_head_only<managarm::fs::SvrResponse>(recv_resp);
	if(!resp)
		co_return std::unexpected{Error::ioError};
	if(resp->error() != managarm::fs::Errors::SUCCESS)
		co_return std::unexpected{resp->error() | toFsProtoError};
	co_return resp->offset();
}

async::result<std::expected<int64_t, Error>> File::seekEof(int64_t offset) {
	managarm::fs::CntRequest req;
	req.set_req_type(managarm::fs::CntReqType::SEEK_EOF);
	req.set_rel_offset(offset);

	auto ser = req.SerializeAsString();

	auto [offer, send_req, recv_resp] =
		co_await helix_ng::exchangeMsgs(
			_lane,
			helix_ng::offer(
				helix_ng::sendBuffer(ser.data(), ser.size()),
				helix_ng::recvInline()
			)
		);

	if(auto e = checkServerIpc({offer.error(), send_req.error(), recv_resp.error()}); !e)
		co_return std::unexpected{e.error() | toFsProtoError};

	auto resp = bragi::parse_head_only<managarm::fs::SvrResponse>(recv_resp);
	if(!resp)
		co_return std::unexpected{Error::ioError};
	if(resp->error() != managarm::fs::Errors::SUCCESS)
		co_return std::unexpected{resp->error() | toFsProtoError};
	co_return resp->offset();
}

async::result<ReadResult>
File::readSome(void *data, size_t max_length, async::cancellation_token ct) {
	auto cancelId = nextCancellationId.fetch_add(1, std::memory_order_relaxed);

	managarm::fs::ReadRequest req;
	req.set_size(max_length);
	req.set_cancellation_id(cancelId);

	uint8_t buffer[128];
	auto [offer, send_req, imbue_creds, recv_resp, recv_data] =
		co_await exchangeMsgsCancelViaLane(
			_lane, credsToken_, cancelId, ct,
			helix_ng::offer(
				helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
				helix_ng::imbueCredentials(credsToken_),
				helix_ng::recvBuffer(buffer, 128),
				helix_ng::recvBuffer(data, max_length)
			)
		);

	// Fails if the server closed the lane (e.g., because the file was closed meanwhile).
	if(auto e = checkServerIpc({offer.error(), send_req.error(), imbue_creds.error(),
			recv_resp.error()}); !e)
		co_return std::unexpected{e.error() | toFsProtoError};

	managarm::fs::SvrResponse resp;
	if(!resp.ParseFromArray(buffer, recv_resp.actualLength()))
		co_return std::unexpected{Error::ioError};
	// Servers do not necessarily send data on failure.
	if(resp.error() != managarm::fs::Errors::SUCCESS)
		co_return std::unexpected{resp.error() | toFsProtoError};

	if(auto e = checkServerIpc(recv_data.error()); !e)
		co_return std::unexpected{e.error() | toFsProtoError};
	auto actualLength = recv_data.actualLength();
	if(max_length && actualLength == 0)
		co_return std::unexpected{Error::endOfFile};
	co_return actualLength;
}

async::result<std::expected<size_t, Error>> File::writeSome(const void *data, size_t maxLength) {
	managarm::fs::WriteRequest req;
	req.set_size(maxLength);

	auto [offer, sendReq, imbueCreds, sendData, recvResp] =
		co_await helix_ng::exchangeMsgs(
			_lane,
			helix_ng::offer(
				helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
				helix_ng::imbueCredentials(),
				helix_ng::sendBuffer(data, maxLength),
				helix_ng::recvInline()
			)
		);

	if(auto e = checkServerIpc({offer.error(), sendReq.error(), imbueCreds.error(),
			sendData.error(), recvResp.error()}); !e)
		co_return std::unexpected{e.error() | toFsProtoError};

	managarm::fs::SvrResponse resp;
	if(!resp.ParseFromArray(recvResp.data(), recvResp.length()))
		co_return std::unexpected{Error::ioError};
	recvResp.reset();
	if(resp.error() == managarm::fs::Errors::END_OF_FILE)
		co_return 0;
	if(resp.error() != managarm::fs::Errors::SUCCESS)
		co_return std::unexpected{resp.error() | toFsProtoError};
	co_return resp.size();
}

async::result<frg::expected<Error, PollWaitResult>> File::pollWait(uint64_t sequence, int mask,
		async::cancellation_token ct) {
	auto cancelId = nextCancellationId.fetch_add(1, std::memory_order_relaxed);

	managarm::fs::FilePollRequest req;
	req.set_sequence(sequence);
	req.set_event_mask(mask);
	req.set_cancellation_id(cancelId);

	auto [offer, send_req, imbue_creds, recv_resp] = co_await exchangeMsgsCancelViaLane(
		_lane, credsToken_, cancelId, ct,
		helix_ng::offer(
			helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
			helix_ng::imbueCredentials(credsToken_),
			helix_ng::recvInline()
		)
	);

	// Fails if the server closed the lane (e.g., because the file was closed meanwhile).
	if(auto e = checkServerIpc({offer.error(), send_req.error(), imbue_creds.error(),
			recv_resp.error()}); !e)
		co_return e.error() | toFsProtoError;

	managarm::fs::FilePollResponse resp;
	if(!resp.ParseFromArray(recv_resp.data(), recv_resp.size()))
		co_return Error::ioError;

	if(resp.error() != managarm::fs::Errors::SUCCESS)
		co_return static_cast<Error>(resp.error());
	co_return PollWaitResult(resp.sequence(), resp.edges());
}

async::result<frg::expected<Error, PollStatusResult>> File::pollStatus() {
	managarm::fs::CntRequest req;
	req.set_req_type(managarm::fs::CntReqType::FILE_POLL_STATUS);

	auto ser = req.SerializeAsString();
	uint8_t buffer[128];

	auto [offer, send_req, recv_resp] =
		co_await helix_ng::exchangeMsgs(
			_lane,
			helix_ng::offer(
				helix_ng::sendBuffer(ser.data(), ser.size()),
				helix_ng::recvBuffer(buffer, 128)
			)
		);

	if(auto e = checkServerIpc({offer.error(), send_req.error(), recv_resp.error()}); !e)
		co_return e.error() | toFsProtoError;

	managarm::fs::SvrResponse resp;
	if(!resp.ParseFromArray(buffer, recv_resp.actualLength()))
		co_return Error::ioError;

	if(resp.error() != managarm::fs::Errors::SUCCESS)
		co_return static_cast<Error>(resp.error());
	co_return PollStatusResult(resp.sequence(), resp.status());
}

async::result<std::expected<helix::UniqueDescriptor, Error>> File::accessMemory() {
	managarm::fs::CntRequest req;
	req.set_req_type(managarm::fs::CntReqType::MMAP);

	auto ser = req.SerializeAsString();
	uint8_t buffer[128];

	auto [offer, send_req, recv_resp, recv_memory] =
		co_await helix_ng::exchangeMsgs(
			_lane,
			helix_ng::offer(
				helix_ng::sendBuffer(ser.data(), ser.size()),
				helix_ng::recvBuffer(buffer, 128),
				// We do not require any RWX bits at the protocol level.
				// The caller needs to know or determine the RWX bits (e.g., before mapping the memory view).
				helix_ng::pullDescriptor(kHelRightAssign)
			)
		);

	if(auto e = checkServerIpc({offer.error(), send_req.error(), recv_resp.error()}); !e)
		co_return std::unexpected{e.error() | toFsProtoError};

	managarm::fs::SvrResponse resp;
	if(!resp.ParseFromArray(buffer, recv_resp.actualLength()))
		co_return std::unexpected{Error::ioError};
	// Servers do not push the memory on failure.
	if(resp.error() != managarm::fs::Errors::SUCCESS)
		co_return std::unexpected{resp.error() | toFsProtoError};

	if(auto e = checkServerIpc(recv_memory.error()); !e)
		co_return std::unexpected{e.error() | toFsProtoError};
	co_return recv_memory.descriptor();
}

async::result<frg::expected<Error, File>> File::createSocket(helix::BorrowedLane lane,
		int domain, int type, int proto, int flags) {
	managarm::fs::CntRequest req;
	req.set_req_type(managarm::fs::CntReqType::CREATE_SOCKET);
	req.set_domain(domain);
	req.set_type(type);
	req.set_protocol(proto);
	req.set_flags(flags);

	auto [offer, send_req, recv_resp, pull_ctrl, pull_pt] = co_await helix_ng::exchangeMsgs(
		lane,
		helix_ng::offer(
			helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
			helix_ng::recvInline(),
			helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage),
			helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage)
		)
	);
	if(auto e = checkServerIpc({offer.error(), send_req.error(), recv_resp.error()}); !e)
		co_return e.error() | toFsProtoError;

	managarm::fs::SvrResponse resp;
	if(!resp.ParseFromArray(recv_resp.data(), recv_resp.length()))
		co_return Error::ioError;
	recv_resp.reset();
	if(resp.error() != managarm::fs::Errors::SUCCESS)
		co_return static_cast<Error>(resp.error());

	if(auto e = checkServerIpc({pull_ctrl.error(), pull_pt.error()}); !e)
		co_return e.error() | toFsProtoError;

	File file{pull_pt.descriptor()};
	file.ctrlLane_ = pull_ctrl.descriptor();
	co_return std::move(file);
}

async::result<Error> File::connect(const struct sockaddr *addr_ptr, socklen_t addr_length) {
	managarm::fs::CntRequest req;
	req.set_req_type(managarm::fs::CntReqType::PT_CONNECT);

	auto [offer, send_req, imbue_creds, send_addr, recv_resp] = co_await helix_ng::exchangeMsgs(
	    _lane,
	    helix_ng::offer(
	        helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
	        helix_ng::imbueCredentials(),
	        helix_ng::sendBuffer(const_cast<struct sockaddr *>(addr_ptr), addr_length),
	        helix_ng::recvInline()
	    )
	);

	if(auto e = checkServerIpc({offer.error(), send_req.error(), imbue_creds.error(),
			send_addr.error(), recv_resp.error()}); !e)
		co_return e.error() | toFsProtoError;

	managarm::fs::SvrResponse resp;
	if(!resp.ParseFromArray(recv_resp.data(), recv_resp.length()))
		co_return Error::ioError;
	recv_resp.reset();

	co_return static_cast<Error>(resp.error());
}

async::result<frg::expected<Error, size_t>>
File::sendto(const void *buf, size_t len, int flags, const struct sockaddr *addr_ptr, socklen_t addr_length) {
	managarm::fs::SendMsgRequest req;
	req.set_flags(flags);
	req.set_size(len);
	req.set_has_cmsg_creds(false);
	req.set_has_cmsg_rights(false);

	auto [offer, send_head, send_tail, send_data, imbue_creds, send_addr, recv_resp] =
	    co_await helix_ng::exchangeMsgs(
	        _lane,
	        helix_ng::offer(
	            helix_ng::sendBragiHeadTail(req, frg::stl_allocator{}),
	            helix_ng::sendBuffer(buf, len),
	            helix_ng::imbueCredentials(),
	            helix_ng::sendBuffer(addr_ptr, addr_length),
	            helix_ng::recvInline()
	        )
	    );

	if(auto e = checkServerIpc({offer.error(), send_head.error(), send_tail.error(),
			send_data.error(), imbue_creds.error(), send_addr.error(), recv_resp.error()}); !e)
		co_return e.error() | toFsProtoError;

	managarm::fs::SendMsgReply resp;
	if(!resp.ParseFromArray(recv_resp.data(), recv_resp.length()))
		co_return Error::ioError;
	recv_resp.reset();

	if(resp.error() != managarm::fs::Errors::SUCCESS)
		co_return static_cast<Error>(resp.error());

	co_return resp.size();
}

async::result<frg::expected<Error, size_t>>
File::recvfrom(void *buf, size_t len, int flags, struct sockaddr *addr_ptr, socklen_t addr_length) {
	managarm::fs::RecvMsgRequest req;
	req.set_flags(flags);
	req.set_size(len);
	req.set_addr_size(addr_length);
	req.set_ctrl_size(0);

	auto [offer, send_req, imbue_creds, recv_resp, recv_addr, recv_data, recv_ctrl] =
	    co_await helix_ng::exchangeMsgs(
	        _lane,
	        helix_ng::offer(
	            helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
	            helix_ng::imbueCredentials(),
	            helix_ng::recvInline(),
	            helix_ng::recvBuffer(reinterpret_cast<void *>(addr_ptr), addr_length),
	            helix_ng::recvBuffer(buf, len),
	            helix_ng::recvBuffer(nullptr, 0)
	        )
	    );

	if(auto e = checkServerIpc({offer.error(), send_req.error(), imbue_creds.error(),
			recv_resp.error()}); !e)
		co_return e.error() | toFsProtoError;

	managarm::fs::RecvMsgReply resp;
	if(!resp.ParseFromArray(recv_resp.data(), recv_resp.length()))
		co_return Error::ioError;
	recv_resp.reset();

	if(resp.error() != managarm::fs::Errors::SUCCESS)
		co_return static_cast<Error>(resp.error());

	if(auto e = checkServerIpc({recv_addr.error(), recv_data.error(), recv_ctrl.error()}); !e)
		co_return e.error() | toFsProtoError;

	co_return resp.ret_val();
}

} } // namespace protocol::fs
