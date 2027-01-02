#include <iostream>
#include <memory>
#include <unordered_set>

#include <protocols/mbus/client.hpp>
#include <protocols/hw/client.hpp>
#include <protocols/svrctl/server.hpp>

#include <helix/dispatcher-pool.hpp>
#include <helix/timer.hpp>

#include "controller.hpp"

std::vector<std::unique_ptr<Controller>> globalControllers;

// mbus IDs of the controllers that we are bound to.
std::unordered_set<int64_t> boundControllers;

async::detached bindController(mbus_ng::Entity hwEntity) {
	protocols::hw::Device device((co_await hwEntity.getRemoteLane()).unwrap());
	if(auto outcome = co_await device.enterD0(); !outcome) {
		std::cout << "block/ahci: Failed to enter D0" << std::endl;
		co_return;
	}
	auto info = co_await device.getPciInfo();

	auto& ahciBarInfo = info.barInfo[5];
	assert(ahciBarInfo.ioType == protocols::hw::IoType::kIoTypeMemory);
	auto ahciBar = co_await device.accessBar(5);

	helix::UniqueDescriptor irq;

	if (info.numMsis) {
		// TODO: Don't hardcode 0 here
		irq = co_await device.installMsi(0);
		co_await device.enableMsi();
	} else {
		auto intx = co_await device.accessIrq();
		if(!intx) {
			std::cout << "ahci: Failed to access the IRQ" << std::endl;
			co_return;
		}
		irq = std::move(*intx);
	}

	co_await device.enableBusmaster();
	co_await device.enableDma(false);
	auto dmaSpaceInfo = co_await device.getDmaSpace();
	if(!dmaSpaceInfo) {
		std::cout << "block/ahci: Failed to get DMA space" << std::endl;
		co_return;
	}
	auto [iommuActive, dmaSpace, _] = std::move(*dmaSpaceInfo);

	helix::Mapping mapping{ahciBar, ahciBarInfo.offset, ahciBarInfo.length};

	auto controller = std::make_unique<Controller>(
	    hwEntity.id(),
	    std::move(device),
	    std::move(mapping),
	    std::move(irq),
	    info.numMsis > 0,
	    std::move(dmaSpace),
	    iommuActive
	);
	controller->run();
	globalControllers.push_back(std::move(controller));
}

async::result<protocols::svrctl::Error> bindDevice(int64_t base_id) {
	// Devices can be bound more than once (e.g., by init and again by udev).
	if(!boundControllers.insert(base_id).second)
		co_return protocols::svrctl::Error::success;

	auto entity = co_await mbus_ng::Instance::global().getEntity(base_id);
	auto properties = (co_await entity.getProperties()).unwrap();
	auto matches = [&] (const char *name, std::string_view value) {
		auto item = std::get_if<mbus_ng::StringItem>(&properties[name]);
		return item && item->value == value;
	};
	if(!matches("pci-class", "01") || !matches("pci-subclass", "06")
			|| !matches("pci-interface", "01")) {
		boundControllers.erase(base_id);
		co_return protocols::svrctl::Error::deviceNotSupported;
	}

	std::cout << "block/ahci: Binding to controller " << base_id << std::endl;
	bindController(std::move(entity));
	co_return protocols::svrctl::Error::success;
}

constexpr protocols::svrctl::ControlOperations controlOps = {
	.bind = bindDevice,
};

int main() {
	std::cout << "block/ahci: Starting driver\n";

	// Create this thread's run queue before starting coroutines on it.
	helix::Dispatcher::global();
	async::detach(protocols::svrctl::serveControl(&controlOps));
	// This driver is not thread-safe yet; run the pool single threaded.
	helix::DispatcherPool::global().setThreadCount(1);
	helix::DispatcherPool::global().blockOn(
			async::suspend_indefinitely(async::cancellation_token{}));
}
