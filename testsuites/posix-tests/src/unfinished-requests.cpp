#include <assert.h>
#include <sys/wait.h>
#include <unistd.h>

#include <vector>

#include <async/result.hpp>
#include <bragi/helpers-std.hpp>
#include <helix/ipc.hpp>
#include <posix.bragi.hpp>
#include <protocols/posix/data.hpp>
#include <protocols/posix/supercalls.hpp>

#include "testsuite.hpp"

// These tests check that posix can tear down a thread that did not finish its last request.

namespace {

HelHandle getPosixLane() {
	posix::ManagarmProcessData data;
	HEL_CHECK(helSyscall2(kHelCallSuper + posix::superGetProcessData,
			reinterpret_cast<HelWord>(&data), sizeof(posix::ManagarmProcessData)));
	return data.posixLane;
}

// Sends the head of a request (and receives the head of the reply) but neither
// sends the request's tail nor receives the reply's tail.
template<typename Message>
async::result<void> startRequest(Message req, bool recvHead) {
	std::vector<uint8_t> head(req.size_of_head());
	auto encoded = bragi::write_head_only(req, head);
	assert(encoded);

	auto [offer, sendReq] = co_await helix_ng::exchangeMsgs(
		helix::BorrowedDescriptor{getPosixLane()},
		helix_ng::offer(
			helix_ng::want_lane,
			helix_ng::sendBuffer(head.data(), head.size())
		)
	);
	HEL_CHECK(offer.error());
	HEL_CHECK(sendReq.error());
	auto conversation = offer.descriptor();

	if(recvHead) {
		auto [recvResp] = co_await helix_ng::exchangeMsgs(conversation, helix_ng::recvInline());
		HEL_CHECK(recvResp.error());
	}

	// Closing the lane would already unblock posix.
	conversation.release();
}

// Leaves a request unfinished in a child, runs finish() in the child and
// expects that the child exits with status zero afterwards.
template<typename Message, typename F>
void leaveUnfinished(Message req, bool recvHead, F finish) {
	pid_t pid = fork();
	assert_errno("fork", pid >= 0);
	if(!pid) {
		async::run(startRequest(std::move(req), recvHead), helix::currentDispatcher);
		// Let posix block on the conversation. Note that further requests would block, too.
		usleep(10'000);
		finish();
		_exit(1);
	}

	int status = 0;
	for(int i = 0; i < 10'000; i++) {
		pid_t waited = waitpid(pid, &status, WNOHANG);
		assert_errno("waitpid", waited >= 0);
		if(waited == pid) {
			assert(WIFEXITED(status));
			assert(!WEXITSTATUS(status));
			return;
		}
		usleep(1000);
	}
	assert(!"child did not terminate within 10 s");
}

template<typename F>
void leaveEachUnfinished(F finish) {
	// posix waits until the head of the reply is received.
	leaveUnfinished(managarm::posix::GetPidRequest{}, false, finish);

	// posix waits until the tail of the reply is received.
	leaveUnfinished(managarm::posix::TtyNameRequest{}, true, finish);
	leaveUnfinished(managarm::posix::GetGroupsRequest{}, true, finish);
	leaveUnfinished(managarm::posix::UnameRequest{}, true, finish);

	// posix waits until the tail of the request is sent.
	managarm::posix::ChdirRequest chdirReq;
	chdirReq.set_path("/");
	leaveUnfinished(std::move(chdirReq), false, finish);

	// posix waits until the forwarded message is sent.
	leaveUnfinished(managarm::posix::NetserverRequest{}, false, finish);
}

} // anonymous namespace

DEFINE_TEST(exit_with_unfinished_request, ([] {
	leaveEachUnfinished([] {
		_exit(0);
	});
}))

DEFINE_TEST(execve_with_unfinished_request, ([] {
	leaveEachUnfinished([] {
		execl("/usr/bin/true", "true", static_cast<char *>(nullptr));
	});
}))
