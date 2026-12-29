#include <netserver/wlan.hpp>
#include <helix/timer.hpp>

namespace nic::wlan {

void Link::processAssocResult_(Header &header, std::span<uint8_t> packet, AssociationData &assocData) {
	(void)packet; // This will be passed alongside the netlink event.
	auto assocState = assocState_.load();
	if(!assocState)
		return;

	if(header.addresses[1] != assocState->bss->address || header.addresses[2] != assocState->bss->address)
		return;

	if(!assocState_.compare_exchange_strong(assocState, nullptr))
		return;

	// TODO: netlink event

	if(assocData.status != 0) {
		state_.store(State::down);
		return;
	}

	state_.store(State::associated);
	l1_up_ = true;
	bss_.store(assocState->bss);
}

void Link::processDisassociation_(Header &header, std::span<uint8_t> packet) {
	(void)packet; // This will be passed alongside the netlink event.
	if(header.addresses[1] != header.addresses[2])
		return;

	if(!leaveBss_(header.addresses[2]))
		return;

	// TODO: netlink event
}

async::result<std::expected<void, Error>> Link::associate(std::shared_ptr<Bss> bss, std::span<uint8_t> extraIEs) {
	// TODO: Encryption.
	if(bss->capabilities.capabilities & BssCapabilities::capPrivacy)
		co_return std::unexpected{Error::unsupported};

	State expectedState = State::down;
	if(!state_.compare_exchange_strong(expectedState, State::associating))
		co_return std::unexpected{Error::busy};

	auto tuneResult = co_await tuneTo_(bss);
	if(!tuneResult)
		co_return tuneResult;

	auto assocState = std::make_shared<AssocState>();
	assocState->bss = bss;
	assocState_.store(assocState);

	auto packet = makeAssocRequest_(bss, extraIEs);
	auto sendResult = co_await sendWlanPacket(std::move(packet));
	if(!sendResult) {
		if(!assocState_.compare_exchange_strong(assocState, nullptr))
			co_return {};

		state_.store(State::down);
		co_return sendResult;
	}

	async::detach([](std::shared_ptr<Link> self, std::shared_ptr<AssocState> assocState) -> async::result<void> {
		co_await helix::sleepFor(5'000'000'000);

		if(self->assocState_.compare_exchange_strong(assocState, nullptr))
			self->state_.store(State::down);
	}(self_(), assocState));
	co_return {};
}

} // namespace nic::wlan
