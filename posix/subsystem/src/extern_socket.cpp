#include "extern_socket.hpp"
#include "fs.hpp"

#include "fs.bragi.hpp"
#include "protocols/fs/client.hpp"

namespace {
struct Socket : File {
	Socket(CreationOwnership owner, helix::UniqueLane ctrlLane, helix::UniqueLane ptLane)
	: File{FileKind::unknown, StructName::get("extern-socket"), nullptr,
			SpecialLink::makeSpecialLink(VfsType::socket, 0777, owner)},
		_control{std::move(ctrlLane)},
		_file{std::move(ptLane)} { }

	async::result<frg::expected<Error, PollWaitResult>>
	pollWait(Process *, uint64_t sequence, int mask,
			async::cancellation_token cancellation) override {
		auto resultOrError = co_await _file.pollWait(sequence, mask, cancellation);
		if(!resultOrError)
			co_return resultOrError.error() | toPosixError;
		co_return resultOrError.value();
	}

	async::result<frg::expected<Error, PollStatusResult>>
	pollStatus(Process *) override {
		auto resultOrError = co_await _file.pollStatus();
		if(!resultOrError)
			co_return resultOrError.error() | toPosixError;
		co_return resultOrError.value();
	}

	async::result<protocols::fs::Error> listen() override {
		managarm::fs::CntRequest req;
		req.set_req_type(managarm::fs::CntReqType::PT_LISTEN);

		auto [offer, sendReq, recvResp] =
			co_await helix_ng::exchangeMsgs(
				getPassthroughLane(),
				helix_ng::offer(
					helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
					helix_ng::recvInline()
				)
			);

		if(auto e = checkServerIpc({offer.error(), sendReq.error(), recvResp.error()}); !e)
			co_return e.error() | protocols::fs::toFsProtoError;

		managarm::fs::SvrResponse resp;
		if(!resp.ParseFromArray(recvResp.data(), recvResp.length()))
			co_return protocols::fs::Error::ioError;

		co_return resp.error() | protocols::fs::toFsProtoError;
	}

	async::result<frg::expected<Error, AcceptResult>> accept(Process *creator) override {
		managarm::fs::AcceptRequest req;

		auto [offer, sendReq, recvResp, pullCtrl, pullPt] = co_await helix_ng::exchangeMsgs(
			_file.getLane(),
			helix_ng::offer(
				helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
				helix_ng::recvInline(),
				helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage),
				helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage)
			)
		);
		if(auto e = checkServerIpc({offer.error(), sendReq.error(), recvResp.error()}); !e)
			co_return e.error() | toPosixError;

		managarm::fs::SvrResponse resp;
		if(!resp.ParseFromArray(recvResp.data(), recvResp.length()))
			co_return Error::ioError;
		recvResp.reset();

		if (resp.error() != managarm::fs::Errors::SUCCESS)
			co_return resp.error() | toPosixError;
		if(auto e = checkServerIpc({pullCtrl.error(), pullPt.error()}); !e)
			co_return e.error() | toPosixError;

		auto file = smarter::make_shared<Socket>(creationOwnership(creator), pullCtrl.descriptor(), pullPt.descriptor());
		file->setupWeakFile(file);
		co_return File::constructHandle(file);
	}

	void handleClose() override {
		// Close the control lane to inform the server that we closed the file.
		_control = helix::UniqueLane{};
	}

	helix::BorrowedDescriptor getPassthroughLane() override {
		return _file.getLane();
	}

private:
	helix::UniqueLane _control;
	protocols::fs::File _file;
};
}

namespace extern_socket {

async::result<std::expected<smarter::shared_ptr<File, FileHandle>, Error>> createSocket(Process *creator, helix::BorrowedLane lane,
		int domain, int type, int proto, int flags) {
	managarm::fs::CntRequest req;
	req.set_req_type(managarm::fs::CntReqType::CREATE_SOCKET);
	req.set_domain(domain);
	req.set_type(type);
	req.set_protocol(proto);
	req.set_flags(flags);

	auto [offer, sendReq, recvResp, pullCtrl, pullPt] = co_await helix_ng::exchangeMsgs(
		lane,
		helix_ng::offer(
			helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
			helix_ng::recvInline(),
			helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage),
			helix_ng::pullDescriptor(kHelRightInvoke | kHelRightManage)
		)
	);
	if(auto e = checkServerIpc({offer.error(), sendReq.error(), recvResp.error()}); !e)
		co_return std::unexpected{e.error() | toPosixError};

	managarm::fs::SvrResponse resp;
	if(!resp.ParseFromArray(recvResp.data(), recvResp.length()))
		co_return std::unexpected{Error::ioError};
	recvResp.reset();

	if (resp.error() != managarm::fs::Errors::SUCCESS)
		co_return std::unexpected{resp.error() | toPosixError};
	if(auto e = checkServerIpc({pullCtrl.error(), pullPt.error()}); !e)
		co_return std::unexpected{e.error() | toPosixError};

	auto file = smarter::make_shared<Socket>(creationOwnership(creator), pullCtrl.descriptor(), pullPt.descriptor());
	file->setupWeakFile(file);
	co_return File::constructHandle(file);
}

} // namespace extern_socket
