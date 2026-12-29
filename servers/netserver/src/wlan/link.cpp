#include <netserver/wlan.hpp>

namespace nic::wlan {

async::result<std::expected<void, Error>> Link::tuneTo_(std::shared_ptr<Bss> bss) {
	auto commonRates = capabilities_.rates & bss->capabilities.rates;
	if(commonRates.none()) {
		state_.store(State::down);
		co_return std::unexpected{Error::unsupported};
	}

	auto channel = bss->capabilities.channel;
	if(!capabilities_.supportsChannel(channel)) {
		state_.store(State::down);
		co_return std::unexpected{Error::unsupported};
	}

	auto regulatoryRules = regulatoryDatabase_.getRules(channel);
	if(regulatoryRules.flags & regulatoryDisabled) {
		state_.store(State::down);
		co_return std::unexpected{Error::unsupported};
	}

	auto setRateResult = co_await setRate(commonRates._Find_first());
	if(!setRateResult) {
		state_.store(State::down);
		co_return setRateResult;
	}

	auto setChannelResult = co_await setChannel(channel, regulatoryRules.maxDbm);
	if(!setChannelResult) {
		state_.store(State::down);
		co_return setChannelResult;
	}

	co_return {};
}

bool Link::cancelAuth_(MacAddress &address, State nextState) {
	auto authState = authState_.load();
	if(!authState || authState->bss->address != address)
		return false;

	if(!authState_.compare_exchange_strong(authState, nullptr))
		return false;

	state_.store(nextState);
	return true;
}

bool Link::cancelAssoc_(MacAddress &address, State nextState) {
	auto assocState = assocState_.load();
	if(!assocState || assocState->bss->address != address)
		return false;

	if(!assocState_.compare_exchange_strong(assocState, nullptr))
		return false;

	state_.store(nextState);
	return true;
}

bool Link::leaveBss_(MacAddress &address, State nextState) {
	auto bss = bss_.load();
	if(!bss || bss->address != address)
		return false;

	if(!bss_.compare_exchange_strong(bss, nullptr))
		return false;

	l1_up_ = false;
	state_.store(nextState);
	return true;
}

} // namespace nic::wlan
