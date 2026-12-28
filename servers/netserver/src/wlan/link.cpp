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

} // namespace nic::wlan
