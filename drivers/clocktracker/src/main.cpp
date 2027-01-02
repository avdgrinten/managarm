
#include <iostream>

#include <async/oneshot-event.hpp>
#include <core/dispatch.hpp>
#include <core/process-data.hpp>
#include <helix/memory.hpp>
#include <protocols/clock/defs.hpp>
#include <protocols/mbus/client.hpp>
#include <bragi/helpers-std.hpp>
#include <clock.bragi.hpp>

// ----------------------------------------------------------------------------
// RTC handling.
// ----------------------------------------------------------------------------

// Pair of (reference clock, rtc time).
using RtcTime = std::pair<int64_t, int64_t>;

helix::UniqueLane rtcLane;
async::oneshot_event foundRtc;

async::result<void> enumerateRtc() {
	auto filter = mbus_ng::Conjunction{{
		mbus_ng::EqualsFilter{"class", "rtc"}
	}};

	auto enumerator = mbus_ng::Instance::global().enumerate(filter);
	auto [_, events] = (co_await enumerator.nextEvents()).unwrap();
	assert(events.size() == 1);

	auto entity = co_await mbus_ng::Instance::global().getEntity(events[0].id);
	rtcLane = (co_await entity.getRemoteLane()).unwrap();
}

async::result<RtcTime> getRtcTime() {
	managarm::clock::GetRtcTimeRequest req;

	auto [offer, sendReq, recvResp] = co_await helix_ng::exchangeMsgs(
		rtcLane,
		helix_ng::offer(
			helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
			helix_ng::recvInline())
	);
	HEL_CHECK(offer.error());
	HEL_CHECK(sendReq.error());
	HEL_CHECK(recvResp.error());

	auto resp = *bragi::parse_head_only<managarm::clock::SvrResponse>(recvResp);
	recvResp.reset();
	assert(resp.error() == managarm::clock::Error::SUCCESS);

	co_return RtcTime{resp.ref_nanos(), resp.rtc_nanos()};
}

// ----------------------------------------------------------------------------
// Tracker page handling.
// ----------------------------------------------------------------------------

helix::UniqueDescriptor trackerPageMemory;
helix::Mapping trackerPageMapping;

TrackerPage *accessPage() {
	return reinterpret_cast<TrackerPage *>(trackerPageMapping.get());
}

void updatePage(int64_t refClock, int64_t baseRealtime) {
	auto page = accessPage();

	// Start the seqlock write.
	auto seqlock = __atomic_load_n(&page->seqlock, __ATOMIC_RELAXED);
	__atomic_store_n(&page->seqlock, seqlock + 1, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);

	__atomic_store_n(&page->refClock, refClock, __ATOMIC_RELAXED);
	__atomic_store_n(&page->baseRealtime, baseRealtime, __ATOMIC_RELAXED);

	// Finish the seqlock write.
	__atomic_store_n(&page->seqlock, seqlock + 2, __ATOMIC_RELEASE);
}

// Leaves enough room for 30 years of uptime before the realtime clock overflows (as on Linux).
constexpr int64_t maxRealtime = INT64_MAX - 30LL * 365 * 24 * 60 * 60 * 1'000'000'000;

// ----------------------------------------------------------------------------
// clocktracker mbus interface.
// ----------------------------------------------------------------------------

struct HandleRequest {
	async::result<std::expected<void, DispatchError>>
	operator()(managarm::clock::AccessPageRequest &&, helix::BorrowedDescriptor conversation, bragi::preamble) {
		managarm::clock::SvrResponse resp;
		resp.set_error(managarm::clock::Error::SUCCESS);

		auto [sendResp, sendMemory] = co_await helix_ng::exchangeMsgs(
			conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{}),
			helix_ng::pushDescriptor(trackerPageMemory, kHelRightRead | kHelRightAssign)
		);
		FRG_CO_TRY(checkClientIpc(sendResp.error()));
		FRG_CO_TRY(checkClientIpc(sendMemory.error()));
		co_return {};
	}

	async::result<std::expected<void, DispatchError>>
	operator()(managarm::clock::SetRealtimeRequest &&req, helix::BorrowedDescriptor conversation, bragi::preamble) {
		managarm::clock::SvrResponse resp;
		// The system must not have booted before the epoch, such that conversions between the clocks cannot underflow.
		if(req.ref_nanos() < 0 || req.realtime_nanos() < req.ref_nanos()
				|| req.realtime_nanos() > maxRealtime) {
			resp.set_error(managarm::clock::Error::ILLEGAL_ARGUMENTS);
		} else {
			updatePage(req.ref_nanos(), req.realtime_nanos());
			resp.set_error(managarm::clock::Error::SUCCESS);
		}
		co_return co_await sendResponse(conversation, std::move(resp));
	}

private:
	static async::result<std::expected<void, DispatchError>>
	sendResponse(helix::BorrowedDescriptor conversation, managarm::clock::SvrResponse resp) {
		auto [sendResp] = co_await helix_ng::exchangeMsgs(
			conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(sendResp.error()));
		co_return {};
	}
};

async::detached serve(helix::UniqueLane lane) {
	while(true) {
		auto res = co_await dispatchRequest<
			managarm::clock::AccessPageRequest,
			managarm::clock::SetRealtimeRequest
		>(lane, HandleRequest{});
		if(!res) {
			if(res.error() == DispatchError::shutdown)
				co_return;
			if(res.error() == DispatchError::conversationClosed)
				continue;
			std::cout << "clocktracker: dispatch error" << std::endl;
			continue;
		}
	}
}

// ----------------------------------------------------------------
// Freestanding mbus functions.
// ----------------------------------------------------------------

async::detached initializeDriver() {
	// Find an RTC on the mbus.

	// TODO
#if !defined(__aarch64__) && !defined(__riscv)
	co_await enumerateRtc();
#endif

	// Allocate and map our tracker page.
	size_t page_size = kHelPageSize;
	HelHandle handle;
	HEL_CHECK(helAllocateMemory(core::getProcessHierarchy(), page_size, 0, nullptr, &handle));
	trackerPageMemory = helix::UniqueDescriptor{handle};
	trackerPageMapping = helix::Mapping{trackerPageMemory, 0, page_size};

	// Initialize the tracker page.
	auto page = accessPage();
	memset(page, 0, page_size);

	// Read the RTC to initialize the realtime clock.
	// TODO
#if defined(__aarch64__) || defined(__riscv)
	auto result = RtcTime{0, 0};
#else
	auto result = co_await getRtcTime();
#endif

	std::cout << "drivers/clocktracker: Initializing time to "
			<< std::get<1>(result) << std::endl;
	updatePage(std::get<0>(result), std::get<1>(result));

	// Create an mbus object for the device.
	mbus_ng::Properties descriptor{
		{"class", mbus_ng::StringItem{"clocktracker"}},
	};

	auto entity = (co_await mbus_ng::Instance::global().createEntity(
		"clocktracker", descriptor)).unwrap();

	[] (mbus_ng::EntityManager entity) -> async::detached {
		while (true) {
			auto [localLane, remoteLane] = helix::createStream();

			// If this fails, too bad!
			(void)(co_await entity.serveRemoteLane(std::move(remoteLane)));

			serve(std::move(localLane));
		}
	}(std::move(entity));
}

int main() {
	std::cout << "drivers/clocktracker: Starting driver" << std::endl;

	// Create this thread's run queue before starting coroutines on it.
	helix::Dispatcher::global();
	{
		initializeDriver();
	}

	async::run_forever(helix::currentDispatcher);

	return 0;
}


