#pragma once

#include <arch/io_space.hpp>
#include <async/result.hpp>
#include <async/queue.hpp>
#include <helix/ipc.hpp>
#include <libevbackend.hpp>
#include <array>
#include <memory>
#include <protocols/hw/client.hpp>

struct stl_allocator {
	void *allocate(size_t size) {
		return operator new(size);
	}

	void deallocate(void *p, size_t) {
		return operator delete(p);
	}
};

struct NoDevice {};

enum class Ps2Error {
	none,
	timeout,
	nack,
	invalid,
};

namespace controller_cmd {
	struct DisablePort {};
	struct EnablePort {};
	struct GetByte0 {};
	struct SetByte0 {};
	struct SendBytePort2 {};
	struct SelfTest {};
}

namespace device_cmd {
	struct DisableScan {};
	struct EnableScan {};
	struct Identify {};
	struct GetStatus {};
	struct SlicedCommand {};

	// mouse specific
	struct SetReportRate {};
	struct Reset {};

	// keyboard specific
	struct SetScancodeSet {};
	struct GetScancodeSet {};
}

template<typename T>
struct FlagGuard {
	FlagGuard(T &flag, T target)
	: _flag{flag}, _target{target} {}
	~FlagGuard() {
		_flag = _target;
	}

private:
	T &_flag;
	T _target;
};

struct DeviceType {
	bool keyboard = false;
	bool mouse = false;

	bool hasScrollWheel = false;
	bool has5Buttons = false;

	// The keyboard ID was translated by the controller.
	bool translated = false;
};

struct ScancodeSetInfo {
	int set;
	// The reply was translated by the controller.
	bool translated;
};

struct Controller {
	Controller(mbus_ng::EntityId mbusParent, std::shared_ptr<protocols::hw::Device> device,
		std::array<uintptr_t, 2> ports,
		std::optional<std::pair<uint32_t, std::shared_ptr<protocols::hw::Device>>> primaryIrq,
		std::optional<std::pair<uint32_t, std::shared_ptr<protocols::hw::Device>>> secondaryIrq);
	async::detached init();

	struct Device {
		virtual ~Device() = default;

	public:
		virtual async::result<void> run() = 0;
	};

	struct Port {
		Port(Controller *controller, int port);

		async::result<void> init();

		int getIndex() {
			return _port;
		}

		bool isDead() {
			return _dead;
		}

		DeviceType deviceType() {
			return _deviceType;
		}

		mbus_ng::EntityId mbusParent() const {
			return _controller->mbusParent_;
		}

		Controller *controller() const {
			return _controller;
		}

		void pushByte(uint8_t byte);
		async::result<std::optional<uint8_t>> pullByte(async::cancellation_token ct = {});

		async::result<frg::expected<Ps2Error>>
		submitCommand(device_cmd::DisableScan tag);

		async::result<frg::expected<Ps2Error>>
		submitCommand(device_cmd::EnableScan tag);

		async::result<frg::expected<Ps2Error, DeviceType>>
		submitCommand(device_cmd::Identify tag);

		async::result<frg::expected<Ps2Error>>
		submitCommand(device_cmd::SlicedCommand, uint8_t cmd);

		void sendByte(uint8_t byte);
		async::result<std::optional<uint8_t>> transferByte(uint8_t byte);
		async::result<std::optional<uint8_t>> recvResponseByte(uint64_t timeout = 0);

	private:
		Controller *_controller;
		int _port;
		DeviceType _deviceType;
		bool _dead = false;

		async::queue<uint8_t, stl_allocator> _dataQueue;
		std::unique_ptr<Device> _device;
	};

	struct KbdDevice final : Device {
		KbdDevice(Port *port)
		: _port{port} { }

		async::result<void> run() override;

	private:
		async::result<frg::expected<Ps2Error>>
		submitCommand(device_cmd::SetScancodeSet tag, int set);

		async::result<frg::expected<Ps2Error, ScancodeSetInfo>>
		submitCommand(device_cmd::GetScancodeSet tag);

		async::detached processReports();

		Port *_port;
		std::shared_ptr<libevbackend::EventDevice> _evDev;
		int _codeSet = 0;
	};

	struct MouseDevice final : Device {
		MouseDevice(Port *port)
		: _port{port} { }

		async::result<void> run() override;

		async::result<frg::expected<Ps2Error, std::array<uint8_t, 3>>>
		submitCommand(device_cmd::GetStatus);

		async::result<frg::expected<Ps2Error>>
		submitCommand(device_cmd::Reset);

	private:
		async::result<frg::expected<Ps2Error>>
		submitCommand(device_cmd::SetReportRate tag, int rate);

		async::detached processReports();

		Port *_port;
		DeviceType _deviceType;
		std::shared_ptr<libevbackend::EventDevice> _evDev;
	};

	async::detached handleIrqsFor(helix::UniqueIrq &irq, int port);

	void submitCommand(controller_cmd::DisablePort tag, int port);
	void submitCommand(controller_cmd::EnablePort tag, int port);
	uint8_t submitCommand(controller_cmd::GetByte0 tag);
	void submitCommand(controller_cmd::SetByte0 tag, uint8_t val);
	void submitCommand(controller_cmd::SendBytePort2 tag);
	bool submitCommand(controller_cmd::SelfTest);

	// Enables translation for broken ECs that translate even when it is disabled.
	void enableTranslation();

private:
	bool processData(int port);

	void sendCommandByte(uint8_t byte);
	void sendDataByte(uint8_t byte);
	std::optional<uint8_t> recvResponseByte(uint64_t timeout = 0);

	std::array<Port *, 2> _ports{};
	bool _hasSecondPort = true;
	bool _portsOwnData = false;
	uint8_t _configuration = 0;

	std::shared_ptr<protocols::hw::Device> _hwDevice;
	mbus_ng::EntityId mbusParent_;
	std::array<uintptr_t, 2> _ioPorts;

	arch::io_space _dataSpace;
	arch::io_space _commandSpace;

	std::optional<std::pair<uint32_t, std::shared_ptr<protocols::hw::Device>>> _primaryIrq;
	std::optional<std::pair<uint32_t, std::shared_ptr<protocols::hw::Device>>> _secondaryIrq;

	helix::UniqueIrq _port1Irq;
	std::optional<helix::UniqueIrq> _port2Irq;

};

