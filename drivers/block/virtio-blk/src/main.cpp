
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <iostream>
#include <memory>
#include <queue>
#include <unordered_set>
#include <vector>

#include <async/result.hpp>
#include <hel.h>
#include <hel-syscalls.h>
#include <helix/dispatcher-pool.hpp>
#include <helix/ipc.hpp>
#include <protocols/mbus/client.hpp>
#include <protocols/hw/client.hpp>
#include <protocols/svrctl/server.hpp>

#include "block.hpp"

// TODO: Support more than one device.

// mbus IDs of the devices that we are bound to.
std::unordered_set<int64_t> boundDevices;

async::detached startDevice(mbus_ng::Entity hwEntity) {
	protocols::hw::Device hwDevice((co_await hwEntity.getRemoteLane()).unwrap());
	auto transport = co_await virtio_core::discover(std::move(hwDevice),
			virtio_core::DiscoverMode::transitional);
	if(!transport)
		co_return;

	auto device = new block::virtio::Device{std::move(transport), hwEntity.id()};
	co_await device->runDevice();

/*
	auto info = co_await hw_device.getPciInfo();
	assert(info.barInfo[0].ioType == protocols::hw::IoType::kIoTypePort);
	auto bar = co_await hw_device.accessBar(0);
	auto irq = co_await hw_device.accessIrq();

	HEL_CHECK(helEnableIo(bar.getHandle()));

	std::cout << "Setting up the device" << std::endl;
	device.setupDevice(info.barInfo[0].address, std::move(irq));
*/
}

async::result<protocols::svrctl::Error> bindDevice(int64_t base_id) {
	// Devices can be bound more than once (e.g., by init and again by udev).
	if(!boundDevices.insert(base_id).second)
		co_return protocols::svrctl::Error::success;

	auto entity = co_await mbus_ng::Instance::global().getEntity(base_id);
	auto properties = (co_await entity.getProperties()).unwrap();
	auto matches = [&] (const char *name, std::string_view value) {
		auto item = std::get_if<mbus_ng::StringItem>(&properties[name]);
		return item && item->value == value;
	};
	if(!matches("pci-vendor", "1af4")
			|| !(matches("pci-device", "1001") || matches("pci-device", "1042"))) {
		boundDevices.erase(base_id);
		co_return protocols::svrctl::Error::deviceNotSupported;
	}

	std::cout << "virtio-blk: Binding to device " << base_id << std::endl;
	startDevice(std::move(entity));
	co_return protocols::svrctl::Error::success;
}

constexpr protocols::svrctl::ControlOperations controlOps = {
	.bind = bindDevice,
};

// --------------------------------------------------------
// main() function
// --------------------------------------------------------

int main() {
	printf("Starting virtio-block driver\n");

//	HEL_CHECK(helSetPriority(kHelThisThread, 3));

	// Create this thread's run queue before starting coroutines on it.
	helix::Dispatcher::global();
	async::detach(protocols::svrctl::serveControl(&controlOps));
	helix::DispatcherPool::global().blockOn(
			async::suspend_indefinitely(async::cancellation_token{}));
}

