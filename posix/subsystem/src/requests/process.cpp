#include "common.hpp"
#include "../requests.hpp"
#include <signal.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <iostream>

namespace requests {

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::WaitIdRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	if((req.flags() & ~(WNOHANG | WCONTINUED | WEXITED | WSTOPPED | WNOWAIT)) ||
		!(req.flags() & (WEXITED | WSTOPPED | WCONTINUED))) {
		std::cout << "posix: WAIT_ID invalid flags: " << req.flags() << std::endl;
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::WaitIdResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	WaitFlags flags = 0;

	if(req.flags() & WNOHANG)
		flags |= waitNonBlocking;

	if(req.flags() & WEXITED)
		flags |= waitExited;

	if(req.flags() & WSTOPPED)
		flags |= waitStopped;

	if(req.flags() & WCONTINUED)
		flags |= waitContinued;

	if(req.flags() & WNOWAIT)
		flags |= waitLeaveZombie;

	int wait_pid = 0;
	bool failIfWouldBlock = false;
    // TODO (geert): make this operation cancelable.
	if(req.idtype() == P_PID) {
		wait_pid = req.id();
	} else if(req.idtype() == P_ALL) {
		wait_pid = -1;
	} else if(req.idtype() == P_PIDFD) {
		auto fd = self->fileContext()->getFile(req.id());
		if(!fd || fd->kind() != FileKind::pidfd) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::WaitIdResponse>(conversation, managarm::posix::Errors::NO_SUCH_FD));
			co_return {};
		}
		auto pidfd = smarter::static_pointer_cast<pidfd::OpenFile>(fd);
		wait_pid = pidfd->pid();
		if(pidfd->nonBlock()) {
			flags |= waitNonBlocking;
			// Like Linux, only WNOHANG reports a missing state change as success.
			failIfWouldBlock = !(req.flags() & WNOHANG);
		}
	} else {
		std::cout << "\e[31mposix: WAIT_ID idtype other than P_PID, P_PIDFD and P_ALL are not implemented\e[39m" << std::endl;
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::WaitIdResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	logRequest(logRequests, self, "WAIT_ID", "pid={}", wait_pid);

	auto wait_result = co_await self->wait(wait_pid, flags, {});

	managarm::posix::WaitIdResponse resp;

	if(wait_result) {
		auto proc_state = wait_result.value();
		resp.set_error(managarm::posix::Errors::SUCCESS);
		resp.set_pid(proc_state.pid);
		resp.set_uid(proc_state.uid);
		resp.set_signo(SIGCHLD);

		if(auto byExit = std::get_if<TerminationByExit>(&proc_state.state); byExit) {
			resp.set_status(byExit->code);
			resp.set_code(CLD_EXITED);
		}else if(auto bySignal = std::get_if<TerminationBySignal>(&proc_state.state); bySignal) {
			resp.set_status(bySignal->signo);
			resp.set_code(CLD_KILLED);
		}else if(auto stopped = std::get_if<StoppedBySignal>(&proc_state.state); stopped) {
			resp.set_status(stopped->signo);
			resp.set_code(CLD_STOPPED);
		}else if(std::holds_alternative<ContinuedBySignal>(proc_state.state)) {
			resp.set_status(SIGCONT);
			resp.set_code(CLD_CONTINUED);
		}else{
			resp.set_status(0);
			resp.set_code(0);
			assert(std::holds_alternative<std::monostate>(proc_state.state));
		}
	} else if (wait_result.error() == Error::wouldBlock && failIfWouldBlock) {
		resp.set_error(managarm::posix::Errors::WOULD_BLOCK);
	} else if (wait_result.error() == Error::wouldBlock) {
		// No child changed state; like Linux, report an all-zero siginfo.
		resp.set_error(managarm::posix::Errors::SUCCESS);
		resp.set_pid(0);
	} else {
		resp.set_error(wait_result.error() | toPosixProtoError);
	}

	auto [sendResp] = co_await helix_ng::exchangeMsgs(
		conversation,
		helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
	);
	FRG_CO_TRY(checkClientIpc(sendResp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::WaitRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>,
		async::cancellation_token cancellation) {
	id = preamble.id();
	logBragiRequest(req);

	if(req.flags() & ~(WNOHANG | WUNTRACED | WCONTINUED)) {
		std::println("posix: WAIT invalid flags: {:#x}", req.flags());
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::WaitResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	WaitFlags flags = waitExited;

	if(req.flags() & WNOHANG)
		flags |= waitNonBlocking;

	if(req.flags() & WUNTRACED)
		flags |= waitStopped;

	if(req.flags() & WCONTINUED)
		flags |= waitContinued;

	logRequest(logRequests, self, "WAIT", "pid={}", req.pid());

	auto waitResult = co_await self->wait(req.pid(), flags, cancellation);

	managarm::posix::WaitResponse resp;
	if(waitResult) {
		auto proc_state = waitResult.value();
		resp.set_error(managarm::posix::Errors::SUCCESS);
		resp.set_pid(proc_state.pid);
		resp.set_ru_user_time(proc_state.stats.userTime);

		uint32_t status = 0;
		if(auto byExit = std::get_if<TerminationByExit>(&proc_state.state); byExit) {
			status |= W_EXITCODE(byExit->code, 0);
		}else if(auto bySignal = std::get_if<TerminationBySignal>(&proc_state.state); bySignal) {
			status |= W_EXITCODE(0, bySignal->signo);
		}else if(auto stopped = std::get_if<StoppedBySignal>(&proc_state.state); stopped) {
			status |= W_EXITCODE(stopped->signo, 0x7f);
		}else if(std::holds_alternative<ContinuedBySignal>(proc_state.state)) {
			status |= 0xffff;
		}else{
			assert(std::holds_alternative<std::monostate>(proc_state.state));
		}
		resp.set_status(status);
	} else if (waitResult.error() == Error::wouldBlock) {
		resp.set_error(managarm::posix::Errors::SUCCESS);
		resp.set_pid(0);
	} else {
		resp.set_error(waitResult.error() | toPosixProtoError);
	}

	auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
		helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
	);
	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);

	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::SetAffinityRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();

	auto tailRes = co_await dispatchTail(req, conversation, preamble);
	if(!tailRes)
		co_return std::unexpected(tailRes.error());
	logBragiRequest(req);

	logRequest(logRequests, self, "SET_AFFINITY");

	auto target = self;

	if(self->pid() != req.pid()) {
		// TODO: permission checking
		target = Process::findProcess(req.pid());
		if(!target) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SetAffinityResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
			co_return {};
		}
	}

	// Applications may pass masks that are larger than what thor accepts (e.g., sizeof(cpu_set_t)).
	// Like Linux, ignore the bits beyond the last CPU instead of rejecting the oversized mask.
	auto maskSize = std::min(req.mask().size(), getAffinityMaskSize());

	HelError e = target->setAffinity(req.mask().data(), maskSize);

	if(e == kHelErrIllegalArgs || e == kHelErrThreadTerminated) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SetAffinityResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	} else if(e != kHelErrNone) {
		std::cout << "posix: SET_AFFINITY hel call returned unexpected error: " << e << std::endl;
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SetAffinityResponse>(conversation, managarm::posix::Errors::INTERNAL_ERROR));
		co_return {};
	}

	managarm::posix::SetAffinityResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);

	auto [sendResp] = co_await helix_ng::exchangeMsgs(
		conversation,
		helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
	);
	FRG_CO_TRY(checkClientIpc(sendResp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::GetAffinityRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	logRequest(logRequests, self, "GET_AFFINITY");

	if(!req.size()) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::GetAffinityResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	std::vector<uint8_t> affinity(req.size());

	auto target = self;

	if(req.pid() && self->pid() != req.pid()) {
		// TODO: permission checking
		target = Process::findProcess(req.pid());
		if(!target) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::GetAffinityResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
			co_return {};
		}
	}

	size_t actual_size;
	HelError e = target->getAffinity(affinity.data(), req.size(), &actual_size);

	if(e == kHelErrBufferTooSmall || e == kHelErrThreadTerminated) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::GetAffinityResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	} else if(e != kHelErrNone) {
		std::cout << "posix: GET_AFFINITY hel call returned unexpected error: " << e << std::endl;
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::GetAffinityResponse>(conversation, managarm::posix::Errors::INTERNAL_ERROR));
		co_return {};
	}

	managarm::posix::GetAffinityResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);
	resp.set_pid(self->pid());

	auto [sendResp, sendData] = co_await helix_ng::exchangeMsgs(
		conversation,
		helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{}),
		helix_ng::sendBuffer(affinity.data(), affinity.size())
	);
	FRG_CO_TRY(checkClientIpc(sendResp.error()));
	FRG_CO_TRY(checkClientIpc(sendData.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::GetPgidRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	logRequest(logRequests, self, "GET_PGID");

	std::shared_ptr<ThreadGroup> target = nullptr;
	if(req.pid()) {
		target = ThreadGroup::findThreadGroup(req.pid());
		if(!target) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::GetPgidResponse>(conversation, managarm::posix::Errors::NO_SUCH_RESOURCE));
			co_return {};
		}
	} else {
		target = self->threadGroup()->shared_from_this();
	}

	auto pg = target->pgPointer();
	if(!pg) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::GetPgidResponse>(conversation, managarm::posix::Errors::NO_SUCH_RESOURCE));
		co_return {};
	}

	managarm::posix::GetPgidResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);
	resp.set_pid(pg->getHull()->getPid());

	auto [send_resp] = co_await helix_ng::exchangeMsgs(
			conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);

	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::SetPgidRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	logRequest(logRequests, self, "SET_PGID");

	if(auto e = self->threadGroup()->setProcessGroupOf(req.pid(), req.pgid()); e != Error::success) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SetPgidResponse>(conversation, e | toPosixProtoError));
		co_return {};
	}

	managarm::posix::SetPgidResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);

	auto [send_resp] = co_await helix_ng::exchangeMsgs(
			conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);

	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::GetSidRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	logRequest(logRequests, self, "GET_SID", "pid={}", req.pid());

	std::shared_ptr<ThreadGroup> target;
	if(req.pid()) {
		target = ThreadGroup::findThreadGroup(req.pid());
		if(!target) {
			FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::GetSidResponse>(conversation, managarm::posix::Errors::NO_SUCH_RESOURCE));
			co_return {};
		}
	} else {
		target = self->threadGroup()->shared_from_this();
	}
	auto pg = target->pgPointer();
	if(!pg) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::GetSidResponse>(conversation, managarm::posix::Errors::NO_SUCH_RESOURCE));
		co_return {};
	}

	managarm::posix::GetSidResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);
	resp.set_pid(pg->getSession()->getSessionId());

	auto [send_resp] = co_await helix_ng::exchangeMsgs(
			conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);

	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::SetSidRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);
	logRequest(logRequests, self, "SETSID");

	auto sid = self->threadGroup()->createSession();
	if(!sid) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::SetSidResponse>(conversation, sid.error() | toPosixProtoError));
		co_return {};
	}

	managarm::posix::SetSidResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);
	resp.set_sid(*sid);

	auto ser = resp.SerializeAsString();
	auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBuffer(ser.data(), ser.size()));
	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiSerializedReply(ser);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::ParentDeathSignalRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	if(req.signal() < 0 || req.signal() > 64) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::ParentDeathSignalResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	self->threadGroup()->setParentDeathSignal(req.signal() ? std::optional{req.signal()} : std::nullopt);

	managarm::posix::ParentDeathSignalResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);

	auto [send_resp] = co_await helix_ng::exchangeMsgs(
		conversation,
		helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
	);

	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::ProcessDumpableRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	managarm::posix::ProcessDumpableResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);

	if(req.set()) {
		self->threadGroup()->setDumpable(req.new_value());
	}

	resp.set_value(self->threadGroup()->getDumpable());

	auto [send_resp] = co_await helix_ng::exchangeMsgs(
		conversation,
		helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
	);

	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::SetResourceLimitRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	managarm::posix::SetResourceLimitResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);

	switch(req.resource()) {
		case RLIMIT_NOFILE:
			self->fileContext()->setFdLimit(req.cur());
			break;
		default:
			resp.set_error(managarm::posix::Errors::ILLEGAL_ARGUMENTS);
			break;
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
HandleRequest::operator()(managarm::posix::GetResourceUsageRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);
	logRequest(logRequests, self, "GET_RESOURCE_USAGE");

	HelThreadStats stats;
	HEL_CHECK(helQueryThreadStats(self->threadDescriptor().getHandle(), &stats));

	int32_t mode = static_cast<int32_t>(req.mode());
	uint64_t user_time;
	if(mode == RUSAGE_SELF) {
		user_time = stats.userTime;
	}else if(mode == RUSAGE_CHILDREN) {
		user_time = self->threadGroup()->accumulatedUsage().userTime;
	}else if(mode == RLIMIT_FSIZE) {
		user_time = RLIM_INFINITY;
	}else{
		std::println("\e[31mposix: GET_RESOURCE_USAGE mode is not supported, requested mode: {}\e[39m", mode);
		user_time = 0;
		// TODO: Return an error response.
	}

	managarm::posix::GetResourceUsageResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);
	resp.set_ru_user_time(user_time);

	auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
		helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
	);
	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::SigactionRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logRequest(logRequests, self, "SIG_ACTION");

	// Like Linux, drop unknown flags instead of rejecting them.
	if(req.flags() & ~(SA_ONSTACK | SA_SIGINFO | SA_RESETHAND | SA_NODEFER | SA_RESTART | SA_NOCLDSTOP | SA_NOCLDWAIT)) {
		std::cout << "\e[31mposix: Unknown SIG_ACTION flags: 0x"
				<< std::hex << req.flags()
				<< std::dec << "\e[39m" << std::endl;
	}

	managarm::posix::SigactionResponse resp;

	if(req.sig_number() <= 0 || req.sig_number() > 64
			|| (req.mode() && (unblockableSignals & signalBit(req.sig_number())))) {
		resp.set_error(managarm::posix::Errors::ILLEGAL_ARGUMENTS);
		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	auto removePendingSignal = [&](int signo) {
		// This function does *not* drop delayedSignals (if we did, we would cause spurious EINTR).

		for (auto &thread : self->threadGroup()->threads())
			while (auto item = thread->tryFetchSignal(signalBit(signo)))
				delete item;
	};

	std::set<int> defaultIgnoredSignals = {SIGCHLD, SIGURG, SIGWINCH, SIGCONT};

	SignalHandler saved_handler;
	if(req.mode()) {
		SignalHandler handler;
		if(req.sig_handler() == uintptr_t(SIG_DFL)) {
			handler.disposition = SignalDisposition::none;
			// POSIX requires discarding pending signals when setting SIG_DFL for signals,
			// if their default action is to ignore (POSIX 2024, B.2.4.3 Signal Actions)
			if (defaultIgnoredSignals.contains(req.sig_number()))
				removePendingSignal(req.sig_number());
		}else if(req.sig_handler() == uintptr_t(SIG_IGN)) {
			// POSIX requires discarding pending signals when setting SIG_IGN
			handler.disposition = SignalDisposition::ignore;
			removePendingSignal(req.sig_number());
		}else{
			handler.disposition = SignalDisposition::handle;
			handler.handlerIp = req.sig_handler();
		}

		handler.flags = 0;
		handler.mask = req.sig_mask();
		handler.restorerIp = req.sig_restorer();

		if(req.flags() & SA_SIGINFO)
			handler.flags |= signalInfo;
		if(req.flags() & SA_RESETHAND)
			handler.flags |= signalOnce;
		if(req.flags() & SA_NODEFER)
			handler.flags |= signalReentrant;
		if(req.flags() & SA_ONSTACK)
			handler.flags |= signalOnStack;
		if(req.flags() & SA_NOCLDSTOP)
			handler.flags |= signalNoChildStopped;
		if(req.flags() & SA_NOCLDWAIT)
			handler.flags |= signalNoChildWait;

		saved_handler = self->threadGroup()->signalContext()->changeHandler(req.sig_number(), handler);
	}else{
		saved_handler = self->threadGroup()->signalContext()->getHandler(req.sig_number());
	}

	int saved_flags = 0;
	if(saved_handler.flags & signalInfo)
		saved_flags |= SA_SIGINFO;
	if(saved_handler.flags & signalOnce)
		saved_flags |= SA_RESETHAND;
	if(saved_handler.flags & signalReentrant)
		saved_flags |= SA_NODEFER;
	if(saved_handler.flags & signalOnStack)
		saved_flags |= SA_ONSTACK;
	if(saved_handler.flags & signalNoChildWait)
		saved_flags |= SA_NOCLDWAIT;
	if(saved_handler.flags & signalNoChildStopped)
		saved_flags |= SA_NOCLDSTOP;

	resp.set_error(managarm::posix::Errors::SUCCESS);
	resp.set_flags(saved_flags);
	resp.set_sig_mask(saved_handler.mask);
	if(saved_handler.disposition == SignalDisposition::handle) {
		resp.set_sig_handler(saved_handler.handlerIp);
		resp.set_sig_restorer(saved_handler.restorerIp);
	}else if(saved_handler.disposition == SignalDisposition::none) {
		resp.set_sig_handler((uint64_t)SIG_DFL);
	}else{
		assert(saved_handler.disposition == SignalDisposition::ignore);
		resp.set_sig_handler((uint64_t)SIG_IGN);
	}

	auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
		helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
	);
	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

} // namespace requests
