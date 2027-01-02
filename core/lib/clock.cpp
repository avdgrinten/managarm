
#include <async/oneshot-event.hpp>
#include <helix/clock.hpp>
#include <helix/memory.hpp>
#include <protocols/clock/defs.hpp>
#include <protocols/mbus/client.hpp>
#include <bragi/helpers-std.hpp>

#include <core/clock.hpp>
#include <clock.bragi.hpp>

namespace clk {

namespace {

helix::UniqueLane trackerLane;
helix::UniqueDescriptor globalTrackerPageMemory;
helix::Mapping trackerPageMapping;

async::result<void> fetchTrackerPage() {
	managarm::clock::AccessPageRequest req;

	auto [offer, sendReq, recvResp, pullMemory] = co_await helix_ng::exchangeMsgs(
		trackerLane,
		helix_ng::offer(
			helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
			helix_ng::recvInline(),
			helix_ng::pullDescriptor(kHelRightRead | kHelRightAssign)
		)
	);
	HEL_CHECK(offer.error());
	HEL_CHECK(sendReq.error());
	HEL_CHECK(recvResp.error());
	HEL_CHECK(pullMemory.error());

	auto resp = *bragi::parse_head_only<managarm::clock::SvrResponse>(recvResp);

	recvResp.reset();
	assert(resp.error() == managarm::clock::Error::SUCCESS);

	globalTrackerPageMemory = pullMemory.descriptor();

	trackerPageMapping = helix::Mapping{globalTrackerPageMemory, 0, kHelPageSize, kHelMapProtRead};
}

template<typename Request>
async::result<std::expected<managarm::clock::SvrResponse, Error>> exchangeWithTracker(Request req) {
	auto [offer, sendReq, recvResp] = co_await helix_ng::exchangeMsgs(
		trackerLane,
		helix_ng::offer(
			helix_ng::sendBragiHeadOnly(req, frg::stl_allocator{}),
			helix_ng::recvInline()
		)
	);
	HEL_CHECK(offer.error());
	HEL_CHECK(sendReq.error());
	HEL_CHECK(recvResp.error());

	auto resp = *bragi::parse_head_only<managarm::clock::SvrResponse>(recvResp);
	recvResp.reset();

	switch(resp.error()) {
		case managarm::clock::Error::SUCCESS:
			co_return std::move(resp);
		case managarm::clock::Error::ILLEGAL_ARGUMENTS:
		case managarm::clock::Error::ILLEGAL_REQUEST:
			co_return std::unexpected{Error::illegalArguments};
	}
	__builtin_unreachable();
}

} // anonymous namespace

helix::BorrowedDescriptor trackerPageMemory() {
	return globalTrackerPageMemory;
}

async::result<void> enumerateTracker() {
	auto filter = mbus_ng::Conjunction{{
		mbus_ng::EqualsFilter{"class", "clocktracker"}
	}};

	auto enumerator = mbus_ng::Instance::global().enumerate(filter);
	auto [_, events] = (co_await enumerator.nextEvents()).unwrap();
	assert(events.size() == 1);

	auto entity = co_await mbus_ng::Instance::global().getEntity(events[0].id);
	trackerLane = (co_await entity.getRemoteLane()).unwrap();
	co_await fetchTrackerPage();
}

int64_t getRealtimeNanos() {
	auto page = reinterpret_cast<TrackerPage *>(trackerPageMapping.get());

	int64_t ref;
	int64_t base;
	while(true) {
		// Start the seqlock read; retry while a writer is active.
		auto seqlock = __atomic_load_n(&page->seqlock, __ATOMIC_ACQUIRE);
		if(seqlock & 1)
			continue;

		// Perform the actual loads.
		ref = __atomic_load_n(&page->refClock, __ATOMIC_RELAXED);
		base = __atomic_load_n(&page->baseRealtime, __ATOMIC_RELAXED);

		// Finish the seqlock read; retry if a writer intervened.
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if(__atomic_load_n(&page->seqlock, __ATOMIC_RELAXED) == seqlock)
			break;
	}

	// Calculate the current time.
	auto now = helix::getClock();

	return base + (now - ref);
}

struct timespec getRealtime() {
	auto realtime = getRealtimeNanos();
	struct timespec result;
	result.tv_sec = realtime / 1'000'000'000;
	result.tv_nsec = realtime % 1'000'000'000;
	return result;
}

struct timespec getTimeSinceBoot() {
	auto now = helix::getClock();

	struct timespec result;
	result.tv_sec = now / 1'000'000'000;
	result.tv_nsec = now % 1'000'000'000;
	return result;
}

async::result<std::expected<void, Error>> setRealtimeNanos(int64_t realtime) {
	managarm::clock::SetRealtimeRequest req;
	req.set_ref_nanos(helix::getClock());
	req.set_realtime_nanos(realtime);

	FRG_CO_TRY(co_await exchangeWithTracker(std::move(req)));
	co_return {};
}

} // namespace clk
