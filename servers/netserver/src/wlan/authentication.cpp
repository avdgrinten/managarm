#include <netserver/wlan.hpp>
#include <helix/timer.hpp>

namespace nic::wlan {

void Link::processAuthResult_(Header &header, std::span<uint8_t> packet, AuthenticationData &authData) {
	(void)packet; // TODO: this will be passed alongside the netlink event
	auto authState = authState_.load();
	if(!authState)
		return;

	if(header.addresses[1] != authState->bss->address || header.addresses[2] != authState->bss->address)
		return;

	if(authData.algorithm != authState->authAlgorithm || authData.transaction != authState->authTransaction + 1)
		return;

	// TODO: netlink event

	if(!authState_.compare_exchange_strong(authState, nullptr))
		return;

	state_.store(State::down);
}

void Link::processDeauthentication_(Header &header, std::span<uint8_t> packet) {
	(void)packet; // This will be passed alongside the netlink event.
	if(header.addresses[1] != header.addresses[2])
		return;

	if(!cancelAssoc_(header.addresses[2]) && !leaveBss_(header.addresses[2]))
		return;

	// TODO: netlink event
}

async::result<std::expected<void, Error>> Link::authenticate(std::shared_ptr<Bss> bss, AuthenticationData &authData) {
	State expectedState = State::down;
	if(!state_.compare_exchange_strong(expectedState, State::authenticating))
		co_return std::unexpected{Error::busy};

	auto tuneResult = co_await tuneTo_(bss);
	if(!tuneResult)
		co_return tuneResult;

	auto authState = std::make_shared<AuthState>();
	authState->bss = bss;
	authState->authAlgorithm = authData.algorithm;
	authState->authTransaction = authData.transaction;
	authState_.store(authState);

	auto packet = makeAuthRequest_(bss, authData);
	auto sendResult = co_await sendWlanPacket(std::move(packet));
	if(!sendResult) {
		if(!authState_.compare_exchange_strong(authState, nullptr))
			co_return {};

		state_.store(State::down);
		co_return sendResult;
	}

	async::detach([](std::shared_ptr<Link> self, std::shared_ptr<AuthState> authState) -> async::result<void> {
		co_await helix::sleepFor(5'000'000'000);

		if(self->authState_.compare_exchange_strong(authState, nullptr))
			self->state_.store(State::down);
	}(self_(), authState));
	co_return {};
}

async::result<std::expected<void, Error>> Link::deauthenticate(std::shared_ptr<Bss> bss, uint16_t reason) {
	if(!cancelAuth_(bss->address, State::deauthenticating)
			&& !cancelAssoc_(bss->address, State::deauthenticating)
			&& !leaveBss_(bss->address, State::deauthenticating)) {
		State expected = State::down;
		if(!state_.compare_exchange_strong(expected, State::deauthenticating))
			co_return std::unexpected{Error::busy};
	}

	auto tuneResult = co_await tuneTo_(bss);
	if(!tuneResult)
		co_return tuneResult;

	auto sendResult = co_await sendWlanPacket(makeDeauthPacket_(bss, reason));
	state_.store(State::down);

	// TODO: netlink event

	co_return sendResult;
}

} // namespace nic::wlan
