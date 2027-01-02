#include "common.hpp"
#include "../timerfd.hpp"
#include <sys/time.h>
#include <sys/timerfd.h>

namespace requests {

async::result<std::expected<void, DispatchError>>
HandleRequest::operator()(managarm::posix::SetIntervalTimerRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	managarm::posix::SetIntervalTimerResponse resp;
	if(req.which() == ITIMER_REAL) {
		logRequest(logRequests, self, "SETITIMER", "value={}.{:06d}s interval={}.{:06d}s",
			req.value_sec(), req.value_usec(), req.interval_sec(), req.interval_usec());

		std::shared_ptr<ThreadGroup::IntervalTimer> newTimer;
		if (req.value_sec() || req.value_usec()) {
			auto valueNanos = posix::convertToNanos(
				timespec{static_cast<time_t>(req.value_sec()), static_cast<long>(req.value_usec() * 1000)},
				true);
			auto intervalNanos = posix::convertToNanos(
				timespec{static_cast<time_t>(req.interval_sec()), static_cast<long>(req.interval_usec() * 1000)});

			newTimer = std::make_shared<ThreadGroup::IntervalTimer>(self,
					valueNanos, intervalNanos);
		}

		std::shared_ptr<ThreadGroup::IntervalTimer> oldTimer;
		{
			std::lock_guard lock{self->threadGroup()->timerMutex};
			oldTimer = std::exchange(self->threadGroup()->realTimer, newTimer);
		}

		uint64_t value = 0;
		uint64_t interval = 0;
		if(oldTimer) {
			oldTimer->getTime(value, interval);
			oldTimer->cancel();
		}

		resp.set_value_sec(value / 1'000'000'000);
		resp.set_value_usec((value % 1'000'000'000) / 1'000);
		resp.set_interval_sec(interval / 1'000'000'000);
		resp.set_interval_usec((interval % 1'000'000'000) / 1'000);

		if(newTimer)
			posix::IntervalTimer::arm(std::move(newTimer));

		resp.set_error(managarm::posix::Errors::SUCCESS);
	} else {
		// TODO: handle ITIMER_VIRTUAL and ITIMER_PROF
		resp.set_error(managarm::posix::Errors::ILLEGAL_ARGUMENTS);
		std::cout << "posix: ITIMER_VIRTUAL and ITIMER_PROF are unsupported" << std::endl;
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
HandleRequest::operator()(managarm::posix::TimerCreateRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	logRequest(logRequests, self, "TIMER_CREATE", "clockid={}", req.clockid());

	if(req.sigev_tid() && (req.sigev_signo() <= 0 || req.sigev_signo() > 64)) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::TimerCreateResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	managarm::posix::TimerCreateResponse resp;
	if(req.clockid() == CLOCK_MONOTONIC || req.clockid() == CLOCK_REALTIME) {
		auto timerContext = std::make_shared<ThreadGroup::PosixTimerContext>(
			req.clockid(),
			nullptr,
			req.sigev_tid() ? std::optional{req.sigev_tid()} : std::nullopt,
			req.sigev_signo()
		);

		int timerId;
		{
			std::lock_guard lock{self->threadGroup()->timerMutex};
			timerId = self->threadGroup()->timerIdAllocator.allocate();
			assert(!self->threadGroup()->timers.contains(timerId));
			self->threadGroup()->timers[timerId] = std::move(timerContext);
		}

		resp.set_error(managarm::posix::Errors::SUCCESS);
		resp.set_timer_id(timerId);
	} else {
		resp.set_error(managarm::posix::Errors::ILLEGAL_ARGUMENTS);
		std::println("posix: unsupported clock_id {}", req.clockid());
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
HandleRequest::operator()(managarm::posix::TimerSetRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	logRequest(logRequests, self, "TIMER_SET", "timer={}", req.timer());

	managarm::posix::TimerSetResponse resp;
	resp.set_error(managarm::posix::Errors::ILLEGAL_ARGUMENTS);

	std::shared_ptr<ThreadGroup::PosixTimerContext> timerContext;
	{
		std::lock_guard lock{self->threadGroup()->timerMutex};
		auto it = self->threadGroup()->timers.find(req.timer());
		if(it != self->threadGroup()->timers.end())
			timerContext = it->second;
	}

	if(timerContext) {
		auto targetThread = self;
		if(timerContext->tid && targetThread->tid() != *timerContext->tid)
			targetThread = self->threadGroup()->findThread(*timerContext->tid);

		std::shared_ptr<ThreadGroup::PosixTimer> newTimer;
		if(targetThread) {
			bool relative = !(req.flags() & TFD_TIMER_ABSTIME);
			uint64_t valueNanos = 0;
			uint64_t intervalNanos = 0;

			if(req.value_sec() || req.value_nsec()) {
				valueNanos = posix::convertToNanos(
					{static_cast<time_t>(req.value_sec()), static_cast<long>(req.value_nsec())},
					relative);
				intervalNanos = posix::convertToNanos(
					{static_cast<time_t>(req.interval_sec()), static_cast<long>(req.interval_nsec())});
			}

			newTimer = std::make_shared<ThreadGroup::PosixTimer>(targetThread,
				timerContext->tid, timerContext->signo, req.timer(),
				relative ? CLOCK_MONOTONIC : timerContext->clockid, valueNanos, intervalNanos);
		}

		std::shared_ptr<ThreadGroup::PosixTimer> oldTimer;
		{
			std::lock_guard lock{self->threadGroup()->timerMutex};
			// timer_delete() may have removed the timer since we looked it up; then nothing
			// could cancel a timer that we install.
			auto it = self->threadGroup()->timers.find(req.timer());
			if(it == self->threadGroup()->timers.end() || it->second != timerContext) {
				newTimer = nullptr;
			}else{
				oldTimer = timerContext->timer;
				if(newTimer)
					timerContext->timer = newTimer;
			}
		}

		uint64_t value = 0;
		uint64_t interval = 0;
		if(oldTimer) {
			oldTimer->getTime(value, interval);
			oldTimer->cancel();
		}

		resp.set_value_sec(value / 1'000'000'000);
		resp.set_value_nsec(value % 1'000'000'000);
		resp.set_interval_sec(interval / 1'000'000'000);
		resp.set_interval_nsec(interval % 1'000'000'000);

		if(newTimer) {
			posix::IntervalTimer::arm(std::move(newTimer));
			resp.set_error(managarm::posix::Errors::SUCCESS);
		}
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
HandleRequest::operator()(managarm::posix::TimerGetRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	logRequest(logRequests, self, "TIMER_GET", "timer={}", req.timer());

	managarm::posix::TimerGetResponse resp;
	bool found = false;
	std::shared_ptr<ThreadGroup::PosixTimer> timer;
	{
		std::lock_guard lock{self->threadGroup()->timerMutex};
		auto it = self->threadGroup()->timers.find(req.timer());
		if(it != self->threadGroup()->timers.end()) {
			found = true;
			timer = it->second->timer;
		}
	}

	if(found) {
		resp.set_error(managarm::posix::Errors::SUCCESS);

		uint64_t value = 0;
		uint64_t interval = 0;
		if(timer)
			timer->getTime(value, interval);

		resp.set_value_sec(value / 1'000'000'000);
		resp.set_value_nsec(value % 1'000'000'000);
		resp.set_interval_sec(interval / 1'000'000'000);
		resp.set_interval_nsec(interval % 1'000'000'000);
	} else {
		resp.set_error(managarm::posix::Errors::ILLEGAL_ARGUMENTS);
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
HandleRequest::operator()(managarm::posix::TimerDeleteRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	logRequest(logRequests, self, "TIMER_DELETE", "timer={}", req.timer());

	managarm::posix::TimerDeleteResponse resp;
	bool found = false;
	std::shared_ptr<ThreadGroup::PosixTimer> timer;
	{
		std::lock_guard lock{self->threadGroup()->timerMutex};
		auto it = self->threadGroup()->timers.find(req.timer());
		if(it != self->threadGroup()->timers.end()) {
			found = true;
			timer = std::exchange(it->second->timer, nullptr);
			self->threadGroup()->timers.erase(it);
			self->threadGroup()->timerIdAllocator.free(req.timer());
		}
	}

	if(found) {
		if(timer)
			timer->cancel();
		resp.set_error(managarm::posix::Errors::SUCCESS);
	} else {
		resp.set_error(managarm::posix::Errors::ILLEGAL_ARGUMENTS);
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
HandleRequest::operator()(managarm::posix::ClockSetRequest &&req,
		helix::BorrowedDescriptor conversation, bragi::preamble preamble,
		std::shared_ptr<Process> self, std::shared_ptr<Generation>) {
	id = preamble.id();
	logBragiRequest(req);

	logRequest(logRequests, self, "CLOCK_SET", "clockid={} value={}.{:09d}s",
		req.clockid(), req.secs(), req.nanos());

	int64_t realtime;
	if(req.clockid() != CLOCK_REALTIME
			|| req.nanos() < 0 || req.nanos() >= 1'000'000'000
			|| __builtin_mul_overflow(req.secs(), int64_t{1'000'000'000}, &realtime)
			|| __builtin_add_overflow(realtime, req.nanos(), &realtime)) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::ClockSetResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}

	if(!self->threadGroup()->isRoot()) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::ClockSetResponse>(conversation, managarm::posix::Errors::INSUFFICIENT_PERMISSION));
		co_return {};
	}

	if(!(co_await clk::setRealtimeNanos(realtime))) {
		FRG_CO_TRY(co_await sendErrorResponse<managarm::posix::ClockSetResponse>(conversation, managarm::posix::Errors::ILLEGAL_ARGUMENTS));
		co_return {};
	}
	posix::notifyRealtimeSet();
	timerfd::notifyRealtimeSet();

	managarm::posix::ClockSetResponse resp;
	resp.set_error(managarm::posix::Errors::SUCCESS);

	auto [send_resp] = co_await helix_ng::exchangeMsgs(
		conversation,
		helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
	);

	FRG_CO_TRY(checkClientIpc(send_resp.error()));
	logBragiReply(resp);
	co_return {};
}

} // namespace requests
