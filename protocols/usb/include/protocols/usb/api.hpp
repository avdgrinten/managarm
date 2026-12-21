#pragma once

#include <memory>
#include <print>

#include <arch/dma_structs.hpp>
#include <async/result.hpp>
#include <frg/expected.hpp>

#include "usb.hpp"

namespace protocols::usb {

struct Hub;


enum class [[nodiscard]] UsbError {
	none,
	stall,
	babble,
	timeout,
	unsupported,
	other,
	disconnected ///< The server of the device is gone (e.g. since the device was removed)
};

enum class DeviceSpeed {
	lowSpeed,
	fullSpeed,
	highSpeed,
	superSpeed
};

enum XferFlags {
	kXferToDevice = 1,
	kXferToHost = 2
};

struct ControlTransfer {
	ControlTransfer(XferFlags flags, arch::dma_object_view<SetupPacket> setup,
			arch::dma_buffer_view buffer)
	: flags{flags}, setup{setup}, buffer{buffer} { }

	XferFlags flags;
	arch::dma_object_view<SetupPacket> setup;
	arch::dma_buffer_view buffer;
};

struct InterruptTransfer {
	InterruptTransfer(XferFlags flags, arch::dma_buffer_view buffer)
	: flags{flags}, buffer{buffer},
			allowShortPackets{false}, lazyNotification{false} { }

	XferFlags flags;
	arch::dma_buffer_view buffer;
	bool allowShortPackets;
	bool lazyNotification;
};

struct BulkTransfer {
	BulkTransfer(XferFlags flags, arch::dma_buffer_view buffer)
	: flags{flags}, buffer{buffer},
			allowShortPackets{false}, lazyNotification{false} { }

	XferFlags flags;
	arch::dma_buffer_view buffer;
	bool allowShortPackets;
	bool lazyNotification;
};

enum class PipeType {
	null, in, out, control
};

// ----------------------------------------------------------------------------
// EndpointData
// ----------------------------------------------------------------------------

struct EndpointData {
protected:
	~EndpointData() = default;

public:
	virtual async::result<frg::expected<UsbError, size_t>> transfer(ControlTransfer info) = 0;
	virtual async::result<frg::expected<UsbError, size_t>> transfer(InterruptTransfer info) = 0;
	virtual async::result<frg::expected<UsbError, size_t>> transfer(BulkTransfer info) = 0;
};


struct Endpoint {
	Endpoint(std::shared_ptr<EndpointData> state);

	async::result<frg::expected<UsbError, size_t>> transfer(ControlTransfer info) const;
	async::result<frg::expected<UsbError, size_t>> transfer(InterruptTransfer info) const;
	async::result<frg::expected<UsbError, size_t>> transfer(BulkTransfer info) const;

private:
	std::shared_ptr<EndpointData> _state;
};

// ----------------------------------------------------------------------------
// InterfaceData
// ----------------------------------------------------------------------------

struct InterfaceData {
protected:
	InterfaceData(int num) : interface_{num} { }

	~InterfaceData() = default;

public:
	virtual async::result<frg::expected<UsbError, Endpoint>>
	getEndpoint(PipeType type, int number) = 0;

	int interface() const {
		return interface_;
	}
private:
	int interface_;
};

struct Interface {
	Interface(std::shared_ptr<InterfaceData> state);

	async::result<frg::expected<UsbError, Endpoint>>
	getEndpoint(PipeType type, int number) const;

	int num() {
		return _state->interface();
	}
private:
	std::shared_ptr<InterfaceData> _state;
};


// ----------------------------------------------------------------------------
// ConfigurationData
// ----------------------------------------------------------------------------

struct ConfigurationData {
protected:
	~ConfigurationData() = default;

public:
	virtual async::result<frg::expected<UsbError, Interface>>
	useInterface(int number, int alternative) = 0;
};

struct Configuration {
	Configuration(std::shared_ptr<ConfigurationData> state);

	async::result<frg::expected<UsbError, Interface>>
	useInterface(int number, int alternative) const;

private:
	std::shared_ptr<ConfigurationData> _state;
};

// ----------------------------------------------------------------------------
// DeviceData
// ----------------------------------------------------------------------------

struct DeviceData {
protected:
	~DeviceData() = default;

public:
	virtual arch::dma_pool *setupPool() = 0;
	virtual arch::dma_pool *bufferPool() = 0;

	virtual async::result<frg::expected<UsbError, std::string>> deviceDescriptor() = 0;
	virtual async::result<frg::expected<UsbError, std::string>> configurationDescriptor(uint8_t configuration) = 0;
	virtual async::result<frg::expected<UsbError, Configuration>> useConfiguration(uint8_t index, uint8_t value) = 0;
	virtual async::result<frg::expected<UsbError, size_t>> transfer(ControlTransfer info) = 0;

	async::result<frg::expected<UsbError>>
	readDescriptor(arch::dma_buffer_view dest, uint16_t desc) {
		arch::dma_object<SetupPacket> getDesc{setupPool()};
		getDesc->type = setup_type::targetDevice | setup_type::byStandard | setup_type::toHost;
		getDesc->request = request_type::getDescriptor;
		getDesc->value = desc;
		getDesc->index = 0;
		getDesc->length = dest.size();

		FRG_CO_TRY(co_await transfer({kXferToHost, getDesc, dest}));

		co_return frg::success;
	}
};

struct DeviceServerData : DeviceData {
protected:
	~DeviceServerData() = default;
	DeviceServerData(DeviceSpeed speed, std::shared_ptr<Hub> parent, int port)
	: speed_{speed}, parent_{parent}, port_{port} { }

public:
	DeviceSpeed speed() const {
		return speed_;
	}

	std::shared_ptr<Hub> parent() const {
		return parent_;
	}

	int port() const {
		return port_;
	}

	std::tuple<std::shared_ptr<Hub>, int> nearestTTHub() const;

	std::tuple<uint32_t, std::shared_ptr<Hub>, int>
	routeString() const;

	virtual async::result<frg::expected<UsbError>>
	initialize() = 0;

	virtual async::result<frg::expected<UsbError>>
	updateEp0MaxPacketSize(size_t maxPacketSize) {
		(void)maxPacketSize;
		std::println("protocols/usb: I don't support updating EP0 max packet size!");
		co_return UsbError::unsupported;
	}

	virtual async::result<frg::expected<UsbError>>
	configureAsHub(std::shared_ptr<Hub> hub) {
		(void)hub;
		std::println("protocols/usb: I don't support acting as a hub!");
		co_return UsbError::unsupported;
	}

	virtual int address() = 0;

private:
	DeviceSpeed speed_;
	std::shared_ptr<Hub> parent_;
	int port_;
};

struct Device {
	Device(std::shared_ptr<DeviceData> state);

	arch::dma_pool *setupPool() const;
	arch::dma_pool *bufferPool() const;

	async::result<frg::expected<UsbError, std::string>> deviceDescriptor() const;
	async::result<frg::expected<UsbError, std::string>> configurationDescriptor(uint8_t configuration) const;
	async::result<frg::expected<UsbError, uint8_t>> currentConfigurationValue() const;
	async::result<frg::expected<UsbError, Configuration>> useConfiguration(uint8_t index, uint8_t value) const;
	async::result<frg::expected<UsbError, std::string>> getString(size_t number) const;
	async::result<frg::expected<UsbError, size_t>> transfer(ControlTransfer info) const;

	std::shared_ptr<DeviceData> state() const {
		return _state;
	}

private:
	std::shared_ptr<DeviceData> _state;
};

// ----------------------------------------------------------------
// BaseController.
// ----------------------------------------------------------------

struct BaseController {
protected:
	~BaseController() = default;

public:
	virtual std::shared_ptr<DeviceServerData>
	createDevice(std::shared_ptr<Hub> hub, int port, DeviceSpeed speed) = 0;
};

inline std::string getSpeedMbps(DeviceSpeed speed) {
	switch(speed) {
		case DeviceSpeed::fullSpeed: {
			return "12";
		}
		case DeviceSpeed::lowSpeed: {
			return "1.5";
		}
		case DeviceSpeed::highSpeed: {
			return "480";
		}
		case DeviceSpeed::superSpeed: {
			return "5000";
		}
		default: {
			return "unknown";
		}
	}
}

} // namespace protocols::usb
