#include <charconv>
#include <unordered_set>

#include <helix/memory.hpp>
#include <protocols/hw/client.hpp>
#include <protocols/mbus/client.hpp>
#include <protocols/svrctl/server.hpp>
#include <uhda/uhda.h>

#include "controller.hpp"

namespace {

std::vector<std::unique_ptr<Controller>> globalControllers;

// mbus IDs of the controllers that we are bound to.
std::unordered_set<int64_t> boundControllers;

} // namespace

async::detached handleIrqs(helix::BorrowedDescriptor irq, UhdaIrqHandlerFn fn, void *arg) {
	uint64_t irqSequence = 0;

	while (true) {
		auto awaitResult = co_await helix_ng::awaitEvent(irq, irqSequence);

		HEL_CHECK(awaitResult.error());
		irqSequence = awaitResult.sequence();

		bool handled = fn(arg);

		if (handled) {
			HEL_CHECK(helAcknowledgeIrq(irq.getHandle(), kHelAckAcknowledge, irqSequence));
		} else {
			HEL_CHECK(helAcknowledgeIrq(irq.getHandle(), kHelAckNack, irqSequence));
		}
	}
}

async::detached bindController(mbus_ng::Entity entity) {
	protocols::hw::Device dev{(co_await entity.getRemoteLane()).unwrap()};

	if(auto outcome = co_await dev.enterD0(); !outcome) {
		std::cout << "sound/hda: Failed to enter D0" << std::endl;
		co_return;
	}
	auto info = co_await dev.getPciInfo();
	co_await dev.enableBusmaster();
	co_await dev.enableDma(false);
	auto dmaSpaceInfo = co_await dev.getDmaSpace();
	if(!dmaSpaceInfo) {
		std::cout << "sound/hda: Failed to get DMA space" << std::endl;
		co_return;
	}
	auto [iommuActive, dmaSpace, _] = std::move(*dmaSpaceInfo);

	auto controller = std::make_unique<Controller>(std::move(dev), info.numMsis != 0, std::move(dmaSpace), iommuActive);

	UhdaController *uhdaCtrl;
	auto status = uhda_init(reinterpret_cast<uintptr_t>(controller.get()), &uhdaCtrl);
	assert(status == UHDA_STATUS_SUCCESS);

	const UhdaCodec *const *codecs;
	size_t codecCount;
	uhda_get_codecs(uhdaCtrl, &codecs, &codecCount);

	const UhdaOutput *chosenOutput;

	for (size_t i = 0; i < codecCount; ++i) {
		auto codec = codecs[i];

		const UhdaOutputGroup *const *outputGroups;
		size_t outputGroupCount;
		uhda_codec_get_output_groups(codec, &outputGroups, &outputGroupCount);

		for(size_t j = 0; j < outputGroupCount; ++j) {
			auto group = outputGroups[j];

			const UhdaOutput *const *outputs;
			size_t outputCount;
			uhda_output_group_get_outputs(group, &outputs, &outputCount);

			for(size_t k = 0; k < outputCount; ++k) {
				auto output = outputs[k];

				bool presence;
				status = uhda_output_get_presence(output, &presence);
				if(status == UHDA_STATUS_UNSUPPORTED) {
					presence = true;
				} else {
					assert(status == UHDA_STATUS_SUCCESS);
				}

				if(!presence) {
					continue;
				}

				auto info = uhda_output_get_info(output);
				if(info.type == UHDA_OUTPUT_TYPE_LINE_OUT ||
					info.type == UHDA_OUTPUT_TYPE_HEADPHONE) {
					chosenOutput = output;
					break;
				}
			}

			if(chosenOutput) {
				break;
			}
		}

		if (chosenOutput) {
			break;
		}
	}

	if (!chosenOutput) {
		uhda_destroy(uhdaCtrl);
		co_return;
	}

	UhdaPath *path;
	status = uhda_find_path(chosenOutput, nullptr, 0, false, &path);
	assert(status == UHDA_STATUS_SUCCESS);

	controller->uhda = uhdaCtrl;
	controller->codecs = codecs;
	controller->codecCount = codecCount;

	UhdaStream** outputStreams;
	size_t outputStreamCount;
	uhda_get_output_streams(uhdaCtrl, &outputStreams, &outputStreamCount);

	for (size_t i = 0; i < outputStreamCount; ++i) {
		auto hdaStream = std::make_unique<Stream>(outputStreams[i], false);
		controller->playbackStreams.push_back(std::move(hdaStream));
	}

	co_await controller->run(1);

	co_await controller->mbusPublishedEvent.wait();
	auto device = std::make_unique<Device>(controller.get(), path, sound::DeviceType::playback, controller->mbusId);
	sound::runDevice(device.get());
	controller->devices.push_back(std::move(device));

	globalControllers.push_back(std::move(controller));
}

async::result<protocols::svrctl::Error> bindDevice(int64_t base_id) {
	// Devices can be bound more than once (e.g., by init and again by udev).
	if(!boundControllers.insert(base_id).second)
		co_return protocols::svrctl::Error::success;

	auto entity = co_await mbus_ng::Instance::global().getEntity(base_id);
	auto properties = (co_await entity.getProperties()).unwrap();
	// Returns the value of a hexadecimal PCI property, or -1 if it is missing or malformed.
	auto hexProperty = [&] (const char *name) -> int {
		auto item = std::get_if<mbus_ng::StringItem>(&properties[name]);
		if(!item)
			return -1;
		int value;
		auto [end, ec] = std::from_chars(item->value.data(),
				item->value.data() + item->value.size(), value, 16);
		if(ec != std::errc{} || end != item->value.data() + item->value.size())
			return -1;
		return value;
	};
	auto vendor = hexProperty("pci-vendor");
	auto device = hexProperty("pci-device");
	auto clazz = hexProperty("pci-class");
	auto subclass = hexProperty("pci-subclass");
	bool supported = (vendor >= 0 && device >= 0 && uhda_device_matches(vendor, device))
			|| (clazz >= 0 && subclass >= 0 && uhda_class_matches(clazz, subclass));
	if(!supported) {
		boundControllers.erase(base_id);
		co_return protocols::svrctl::Error::deviceNotSupported;
	}

	std::cout << "sound/hda: Binding to controller " << base_id << std::endl;
	bindController(std::move(entity));
	co_return protocols::svrctl::Error::success;
}

constexpr protocols::svrctl::ControlOperations controlOps = {
	.bind = bindDevice,
};

int main() {
	std::cout << "sound/hda: Starting driver" << std::endl;

	// Create this thread's run queue before starting coroutines on it.
	helix::Dispatcher::global();
	async::detach(protocols::svrctl::serveControl(&controlOps));
	async::run_forever(helix::currentDispatcher);
}
