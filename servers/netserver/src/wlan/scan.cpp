#include <netserver/wlan.hpp>
#include <helix/timer.hpp>


namespace nic::wlan {
	void Link::processScanResult_(Header &header, BssCapabilities &bssCapabilities) {
		auto scanState = scanState_.load();
		if(!scanState)
			return;

		int channel = scanState->channel.load();
		if(!scanState->accepting.load() || scanState->channel.load() != channel)
			return;

		if(!bssCapabilities.channel)
			bssCapabilities.channel = channel;

		auto bss = std::make_shared<Bss>();
		bss->address = header.addresses[2];
		bss->capabilities = bssCapabilities;

		bssCache_.putBss(bss);

		// TODO: netlink event
	}

	async::result<void> Link::scanNextChannel_(std::shared_ptr<Link> self, int channel, uint64_t nsWait) {
		co_await helix::sleepFor(nsWait);

		auto scanState = scanState_.load();
		scanState->accepting.store(false);

		// Get the next usable channel
		RegulatoryRules regulatoryRules;
		while(channel <= channelCount2Ghz) {
			regulatoryRules = regulatoryDatabase_.getRules(channel);
			if(capabilities_.supportsChannel(channel) && !(regulatoryRules.flags & regulatoryDisabled)) {
				if(co_await setChannel(channel, regulatoryRules.maxDbm))
					break;
			}

			++channel;
		}

		if(channel == channelCount2Ghz + 1) {
			scanState_.store(nullptr);
			state_.store(State::down);
			co_return;
		}
		scanState->channel.store(channel);
		scanState->accepting.store(true);

		if(!(regulatoryRules.flags & regulatoryPassive))
			(void)co_await sendWlanPacket(makeProbeRequest_(channel));

		async::detach(scanNextChannel_(self, channel + 1, 120'000'000));
	}

	async::result<std::expected<void, Error>> Link::scan() {
		State expectedState = State::down;
		if(!state_.compare_exchange_strong(expectedState, State::scanning))
			co_return std::unexpected{Error::busy};

		auto setRateResult = co_await setRate(capabilities_.rates._Find_first());
		if(!setRateResult) {
			state_.store(State::down);
			co_return setRateResult;
		}

		bssCache_.clear();
		scanState_.store(std::make_shared<ScanState>());

		async::detach(scanNextChannel_(self_(), 1, 0));
		co_return {};
	}

} // namespace nic::wlan
