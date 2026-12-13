
#include <iostream>
#include <format>
#include <print>

#include <stdio.h>
#include <string.h>
#include <linux/input.h>

#include <arch/bits.hpp>
#include <arch/register.hpp>
#include <arch/io_space.hpp>
#include <async/result.hpp>
#include <helix/ipc.hpp>
#include <libevbackend.hpp>
#include <protocols/mbus/client.hpp>
#include <async/queue.hpp>
#include <helix/timer.hpp>
#include <protocols/hw/client.hpp>

#include "spec.hpp"
#include "ps2.hpp"
#include "mouse/alps.hpp"
#include "mouse/elantech.hpp"

namespace {

constexpr bool logInconsistencies = false;
constexpr bool logPackets = false;
constexpr bool logMouse = false;

constexpr int default_timeout = 500'000'000;

constexpr std::array<const char *, 26> keyboardPnpIds = {{
	"PNP0300",
	"PNP0301",
	"PNP0302",
	"PNP0303",
	"PNP0304",
	"PNP0305",
	"PNP0306",
	"PNP0307",
	"PNP0308",
	"PNP0309",
	"PNP030A",
	"PNP030B",
	"PNP0320",
	"PNP0321",
	"PNP0322",
	"PNP0323",
	"PNP0324",
	"PNP0325",
	"PNP0326",
	"PNP0327",
	"PNP0340",
	"PNP0341",
	"PNP0342",
	"PNP0343",
	"PNP0343",
	"PNP0344",
}};

constexpr std::array<const char *, 38> mousePnpIds = {{
	"PNP0F00",
	"PNP0F01",
	"PNP0F02",
	"PNP0F03",
	"PNP0F04",
	"PNP0F05",
	"PNP0F06",
	"PNP0F07",
	"PNP0F08",
	"PNP0F09",
	"PNP0F0A",
	"PNP0F0B",
	"PNP0F0C",
	"PNP0F0D",
	"PNP0F0E",
	"PNP0F0F",
	"PNP0F10",
	"PNP0F11",
	"PNP0F12",
	"PNP0F13",
	"PNP0F14",
	"PNP0F15",
	"PNP0F16",
	"PNP0F17",
	"PNP0F18",
	"PNP0F19",
	"PNP0F1A",
	"PNP0F1B",
	"PNP0F1C",
	"PNP0F1D",
	"PNP0F1E",
	"PNP0F1F",
	"PNP0F20",
	"PNP0F21",
	"PNP0F22",
	"PNP0F23",
	"PNP0FFC",
	"PNP0FFF",
}};

} // namespace

// --------------------------------------------------------------------
// EventDevice
// --------------------------------------------------------------------

struct EventDevice final : libevbackend::EventDevice {
	EventDevice(std::string name)
	: libevbackend::EventDevice(std::move(name), BUS_I8042, 0, 0) {

	}
};

// --------------------------------------------------------------------
// Controller
// --------------------------------------------------------------------

Controller::Controller(mbus_ng::EntityId mbusParent, std::shared_ptr<protocols::hw::Device> device,
	std::array<uintptr_t, 2> ports,
	std::optional<std::pair<uint32_t, std::shared_ptr<protocols::hw::Device>>> primaryIrq,
	std::optional<std::pair<uint32_t, std::shared_ptr<protocols::hw::Device>>> secondaryIrq)
	: _hwDevice{std::move(device)}, mbusParent_{mbusParent}, _ioPorts{ports}, _primaryIrq{primaryIrq},
	_secondaryIrq{secondaryIrq} {

	if(!secondaryIrq)
		_hasSecondPort = false;
}

async::detached Controller::init() {
	auto first_port = co_await _hwDevice->accessBar(0);
	HEL_CHECK(helEnableIo(first_port.getHandle()));
	_dataSpace = arch::global_io.subspace(_ioPorts[0]);

	auto second_port = co_await _hwDevice->accessBar(1);
	HEL_CHECK(helEnableIo(second_port.getHandle()));
	_commandSpace = arch::global_io.subspace(_ioPorts[1]);

	auto first_handle = co_await _primaryIrq->second->accessIrq(0);
	if(!first_handle) {
		std::println("ps2-hid: cannot access the IRQ of the first port, skipping further init");
		co_return;
	}
	_port1Irq = helix::UniqueIrq{std::move(*first_handle)};

	if(_secondaryIrq) {
		// if the IRQs are on the same device, we use index 1; if not, it's index 0
		auto irq_num = _secondaryIrq->second == _primaryIrq->second ? 1 : 0;

		auto second_handle = co_await _secondaryIrq->second->accessIrq(irq_num);
		if(!second_handle) {
			std::println("ps2-hid: cannot access the IRQ of the second port, skipping further init");
			co_return;
		}
		_port2Irq = helix::UniqueIrq{std::move(*second_handle)};
	}

	// disable both devices
	submitCommand(controller_cmd::DisablePort{}, 0);
	submitCommand(controller_cmd::DisablePort{}, 1);

	// flush the output buffer
	while(_commandSpace.load(kbd_register::status) & status_bits::outBufferStatus)
		_dataSpace.load(kbd_register::data);

	if (!submitCommand(controller_cmd::SelfTest{})) {
		std::println("ps2-hid: controller self-test failed, skipping further init");
		co_return;
	}

	// enable interrupt for second device
	auto configuration = submitCommand(controller_cmd::GetByte0{});
	_hasSecondPort = (configuration & (1 << 5)) && _hasSecondPort;

	configuration |= 0b11; // enable interrupts
	configuration &= ~(1 << 6); // disable translation
	configuration &= ~(1 << 4); // ensure that the keyboard is not disabled

	_configuration = configuration;
	submitCommand(controller_cmd::SetByte0{}, configuration);

	// ensure that translation is indeed disabled
	assert(!(submitCommand(controller_cmd::GetByte0{}) & (1 << 6)));

	// From this point on, data read from the data port belongs to the device.
	_portsOwnData = true;
	handleIrqsFor(_port1Irq, 0);
	if(_port2Irq)
		handleIrqsFor(_port2Irq.value(), 1);
	// Firmware might have left ports enabled, and the user might have typed during boot.
	// Reset the IRQ status to ensure that the following code works.
	HEL_CHECK(helAcknowledgeIrq(_port1Irq.getHandle(), kHelAckKick, 0));
	if(_port2Irq)
		HEL_CHECK(helAcknowledgeIrq(_port2Irq->getHandle(), kHelAckKick, 0));
	// enable devices
	submitCommand(controller_cmd::EnablePort{}, 0);
	if(_hasSecondPort)
		submitCommand(controller_cmd::EnablePort{}, 1);

	// Initialize devices.
	printf("ps2-hid: Setting up first port\n");
	_ports[0] = new Port{this, 0};
	co_await _ports[0]->init();

	if (_ports[0]->isDead())
		printf("ps2-hid: No device on first port\n");

	if (_hasSecondPort) {
		printf("ps2-hid: Setting up second port\n");
		_ports[1] = new Port{this, 1};
		co_await _ports[1]->init();

		if (_ports[1]->isDead())
			printf("ps2-hid: No device on second port\n");
	}

	printf("ps2-hid: Initialization done\n");
}

void Controller::sendCommandByte(uint8_t byte) {
	bool inEmpty = helix::busyWaitUntil(default_timeout, [&] {
		return !(_commandSpace.load(kbd_register::status) & status_bits::inBufferStatus);
	});
	if(!inEmpty)
		printf("ps2-hid: Controller failed to empty input buffer\n");
	// There is not a load that we can do if the controller misbehaves; for now we just abort.
	assert(inEmpty);

	_commandSpace.store(kbd_register::command, byte);
}

void Controller::sendDataByte(uint8_t byte) {
	bool inEmpty = helix::busyWaitUntil(default_timeout, [&] {
		return !(_commandSpace.load(kbd_register::status) & status_bits::inBufferStatus);
	});
	if(!inEmpty)
		printf("ps2-hid: Controller failed to empty input buffer\n");
	// There is not a lot that we can do if the controller misbehaves; for now we just abort.
	assert(inEmpty);

	_dataSpace.store(kbd_register::data, byte);
}

std::optional<uint8_t> Controller::recvResponseByte(uint64_t timeout) {
	assert(!_portsOwnData);

	if (timeout) {
		bool ready = helix::busyWaitUntil(timeout, [&] {
			return _commandSpace.load(kbd_register::status) & status_bits::outBufferStatus;
		});

		if (!ready)
			return std::nullopt;

		return _dataSpace.load(kbd_register::data);
	}

	while (!(_commandSpace.load(kbd_register::status) & status_bits::outBufferStatus))
		;
	return _dataSpace.load(kbd_register::data);
}

void Controller::submitCommand(controller_cmd::DisablePort, int port) {
	if (port == 0)
		sendCommandByte(disable1stPort);
	else if (port == 1)
		sendCommandByte(disable2ndPort);
	_configuration |= (1 << (4 + port));
}

void Controller::submitCommand(controller_cmd::EnablePort, int port) {
	if (port == 0)
		sendCommandByte(enable1stPort);
	else if (port == 1)
		sendCommandByte(enable2ndPort);
	_configuration &= ~(1 << (4 + port));
}

uint8_t Controller::submitCommand(controller_cmd::GetByte0) {
	sendCommandByte(readByte0);

	auto result = recvResponseByte(default_timeout);

	assert(result != std::nullopt && "timed out");

	return result.value();
}

void Controller::submitCommand(controller_cmd::SetByte0, uint8_t val) {
	sendCommandByte(writeByte0);
	sendDataByte(val);
}

void Controller::enableTranslation() {
	// SetByte0 does not produce a reply, so this is safe while the ports own the data.
	_configuration |= (1 << 6);
	submitCommand(controller_cmd::SetByte0{}, _configuration);
}

void Controller::submitCommand(controller_cmd::SendBytePort2) {
	sendCommandByte(0xD4); // TODO: define a constant?
}

bool Controller::submitCommand(controller_cmd::SelfTest) {
	sendCommandByte(performSelfTest);
	auto result = recvResponseByte(default_timeout);
	return (result && *result == 0x55);
}

async::detached Controller::handleIrqsFor(helix::UniqueIrq &irq, int port) {
	assert(_portsOwnData);

	uint64_t sequence = 0;
	while(true) {
		auto await = co_await helix_ng::awaitEvent(irq, sequence);
		HEL_CHECK(await.error());
		sequence = await.sequence();

		// TODO: detect whether we want to ack/nack
		processData(port);
		HEL_CHECK(helAcknowledgeIrq(irq.getHandle(), kHelAckAcknowledge, sequence));
	}
}

bool Controller::processData(int irqPort) {
	size_t count = 0;
	while (true) {
		auto status = _commandSpace.load(kbd_register::status);
		if (!(status & status_bits::outBufferStatus))
			break;
		auto val = _dataSpace.load(kbd_register::data);

		auto port = (status & status_bits::secondPort ? 1 : 0);
		if (logInconsistencies && port != irqPort)
			std::cout << "ps2-hid: Disparity between status register and IRQ "
					<< " (IRQ on port " << irqPort << ", status reports " << port << ")"
					<< std::endl;

		if (logPackets)
			printf("ps2-hid: received byte 0x%02x on port %d!\n", val, port);

		// The second port is only constructed after its IRQ handler is already running.
		if (!_ports[port] || _ports[port]->isDead()) {
			printf("ps2-hid: received irq for non-existent device!\n");
		} else {
			_ports[port]->pushByte(val);
		}

		count++;
	}

	return count > 0;
}

// --------------------------------------------------------------------
// Controller::Port
// --------------------------------------------------------------------

Controller::Port::Port(Controller *controller, int port)
: _controller{controller}, _port{port}, _deviceType{} {
}

async::result<void> Controller::Port::init() {
	auto res1 = co_await submitCommand(device_cmd::DisableScan{});
	if (!res1) {
		_dead = true;
		co_return;
	}

	auto res2 = co_await submitCommand(device_cmd::Identify{});
	if (!res2) {
		_dead = true;
		co_return;
	}
	_deviceType = res2.value();

	if (_deviceType.keyboard) {
		_device = std::make_unique<KbdDevice>(this);
	} else if (_deviceType.mouse) {
		if (auto probe = co_await ElantechTouchpadDevice::probe(this); probe) {
			_device = std::make_unique<ElantechTouchpadDevice>(this, probe.value());
		} else if (auto probe = co_await AlpsTouchpadDevice::probe(this); probe) {
			// TODO: Support ALPS absolute mode. Until then, MouseDevice resets the touchpad
			// into PS/2 compatible relative mode.
			_device = std::make_unique<MouseDevice>(this);
		} else {
			_device = std::make_unique<MouseDevice>(this);
		}
	}

	if (!_device) {
		_dead = true;
		co_return;
	}
	co_await _device->run();
}

int scanSet1NoPrefix(uint8_t data);
int scanSet1E0(uint8_t data);
int scanSet2NoPrefix(uint8_t data);
int scanSet2E0(uint8_t data);

async::result<void> Controller::KbdDevice::run() {
	// Some controllers (e.g. laptop ECs) translate even though translation is disabled
	// in the configuration byte. Translated replies to Identify or GetScancodeSet reveal this.
	bool translated = _port->deviceType().translated;
	int set = 2;

	// Like Linux, leave a translated keyboard in its default set 2.
	if (!translated) {
		// Set scancode set 2.
		auto res1 = co_await submitCommand(device_cmd::SetScancodeSet{}, 2);
		if(res1) {
			// Make sure it is used.
			auto res2 = co_await submitCommand(device_cmd::GetScancodeSet{});
			if (res2) {
				set = res2.value().set;
				translated = res2.value().translated;
			} else if (res2.error() == Ps2Error::invalid) {
				co_return;
			}
			// Otherwise, the keyboard does not support this command, e.g. the
			// built-in keyboard in my laptop (qookie).
			// Sucks, but what can you do. Linux just assumes 2 in this case.
		}
	}

	if (set != 1 && set != 2) {
		std::cout << std::format("\e[31m"
			"ps2-hid: Keyboard supports neither scancode set 1 nor 2, uses set {}"
			"\e[39m\n", set);
		co_return;
	}

	if (translated) {
		// Translating anything but set 2 yields garbage.
		if (set != 2) {
			std::cout << std::format("\e[31m"
				"ps2-hid: Controller translates scancode set {}, which is unsupported"
				"\e[39m\n", set);
			co_return;
		}
		std::println("ps2-hid: Controller translates scancodes despite translation being disabled");
		// Such ECs misbehave with translation disabled, so turn it back on.
		// The controller only translates data from the first port.
		if (_port->getIndex() == 0)
			_port->controller()->enableTranslation();
		// The controller translates set 2 into set 1.
		_codeSet = 1;
	} else {
		_codeSet = set;
	}

	// setup evdev stuff
	_evDev = std::make_shared<EventDevice>("PS/2 keyboard");

	// libevdev drops codes that are not advertised, so derive the advertised keys from the tables.
	auto noPrefix = _codeSet == 1 ? scanSet1NoPrefix : scanSet2NoPrefix;
	auto e0 = _codeSet == 1 ? scanSet1E0 : scanSet2E0;
	for (int data = 0; data < 256; data++) {
		for (int key : {noPrefix(data), e0(data)}) {
			if (key != KEY_RESERVED)
				_evDev->enableEvent(EV_KEY, key);
		}
	}
	// The E1 sequences and the Hanja/Hangeul bytes are decoded outside of the tables.
	_evDev->enableEvent(EV_KEY, KEY_PAUSE);
	_evDev->enableEvent(EV_KEY, KEY_HANJA);
	_evDev->enableEvent(EV_KEY, KEY_HANGEUL);

	// Create an mbus object for the partition.
	mbus_ng::Properties descriptor{
		{"unix.subsystem", mbus_ng::StringItem{"input"}},
		{"drvcore.mbus-parent", mbus_ng::StringItem{std::to_string(_port->mbusParent())}},
	};

	auto entity = (co_await mbus_ng::Instance::global().createEntity(
		"ps2kbd", descriptor)).unwrap();

	[] (auto evDev, mbus_ng::EntityManager entity) -> async::detached {
		while (true) {
			auto [localLane, remoteLane] = helix::createStream();

			// If this fails, too bad!
			(void)(co_await entity.serveRemoteLane(std::move(remoteLane)));

			libevbackend::serveDevice(evDev, std::move(localLane));
		}
	}(_evDev, std::move(entity));

	// Finalize the device initialization.
	auto res3 = co_await _port->submitCommand(device_cmd::EnableScan{});
	assert(res3);

	processReports();
}

async::result<void> Controller::MouseDevice::run() {
	_deviceType = _port->deviceType();

	auto res0 = co_await submitCommand(device_cmd::Reset{});
	assert(res0);

	// attempt to enable scroll wheel
	auto res1 = co_await submitCommand(device_cmd::SetReportRate{}, 200);
	assert(res1);

	res1 = co_await submitCommand(device_cmd::SetReportRate{}, 100);
	assert(res1);

	res1 = co_await submitCommand(device_cmd::SetReportRate{}, 80);
	assert(res1);

	auto res2 = co_await _port->submitCommand(device_cmd::Identify{});
	assert(res2);

	auto type = res2.value();
	assert(type.mouse); // ensure the mouse is still a mouse
	_deviceType.hasScrollWheel = _deviceType.hasScrollWheel || type.hasScrollWheel;

	// attempt to enable the 4th and 5th buttons
	res1 = co_await submitCommand(device_cmd::SetReportRate{}, 200);
	assert(res1);

	res1 = co_await submitCommand(device_cmd::SetReportRate{}, 200);
	assert(res1);

	res1 = co_await submitCommand(device_cmd::SetReportRate{}, 80);
	assert(res1);

	res2 = co_await _port->submitCommand(device_cmd::Identify{});
	assert(res2);

	type = res2.value();
	assert(type.mouse); // ensure the mouse is still a mouse
	_deviceType.has5Buttons = _deviceType.has5Buttons || type.has5Buttons;

	// set report rate to the default
	res1 = co_await submitCommand(device_cmd::SetReportRate{}, 100);
	assert(res1);

	// setup evdev stuff
	_evDev = std::make_shared<EventDevice>("PS/2 mouse");

	_evDev->enableEvent(EV_REL, REL_X);
	_evDev->enableEvent(EV_REL, REL_Y);

	if (_deviceType.hasScrollWheel)
		_evDev->enableEvent(EV_REL, REL_WHEEL);

	_evDev->enableEvent(EV_KEY, BTN_LEFT);
	_evDev->enableEvent(EV_KEY, BTN_RIGHT);
	_evDev->enableEvent(EV_KEY, BTN_MIDDLE);

	if (_deviceType.has5Buttons) {
		_evDev->enableEvent(EV_KEY, BTN_SIDE);
		_evDev->enableEvent(EV_KEY, BTN_EXTRA);
	}

	// Create an mbus object for the partition.
	mbus_ng::Properties descriptor{
		{"unix.subsystem", mbus_ng::StringItem{"input"}},
		{"drvcore.mbus-parent", mbus_ng::StringItem{std::to_string(_port->mbusParent())}},
	};

	auto entity = (co_await mbus_ng::Instance::global().createEntity(
		"ps2mouse", descriptor)).unwrap();

	[] (auto evDev, mbus_ng::EntityManager entity) -> async::detached {
		while (true) {
			auto [localLane, remoteLane] = helix::createStream();

			// If this fails, too bad!
			(void)(co_await entity.serveRemoteLane(std::move(remoteLane)));

			libevbackend::serveDevice(evDev, std::move(localLane));
		}
	}(_evDev, std::move(entity));

	// Finalize the device initialization.
	auto res3 = co_await _port->submitCommand(device_cmd::EnableScan{});
	assert(res3);

	processReports();
}

async::detached Controller::MouseDevice::processReports() {
	while (true) {
		uint8_t byte0, byte1, byte2, byte3 = 0;
		byte0 = (co_await _port->pullByte()).value();

		if (!(byte0 & 8)) {
			printf("ps2-hid: Mouse desync; first byte is %02x\n", byte0);
			continue;
		}

		byte1 = (co_await _port->pullByte()).value();
		byte2 = (co_await _port->pullByte()).value();

		if (_deviceType.has5Buttons || _deviceType.hasScrollWheel)
			byte3 = (co_await _port->pullByte()).value();

		int movement_x = (int)byte1 - (int)((byte0 << 4) & 0x100);
		int movement_y = (int)byte2 - (int)((byte0 << 3) & 0x100);

		int movement_wheel = 0;
		if (_deviceType.hasScrollWheel) {
			movement_wheel = (int)(byte3 & 0x7) - (int)(byte3 & 0x8);
		}

		if (byte0 & 0xC0) {
			printf("ps2-hid: overflow\n");
			continue;
		}

		if(logMouse) {
			printf("ps2-hid: mouse packet dump:\n");
			printf("ps2-hid: x move: %d, y move: %d, z move: %d\n",
					movement_x, movement_y, movement_wheel);
			printf("ps2-hid: left: %d, right: %d, middle: %d\n",
					(byte0 & 1) > 0, (byte0 & 2) > 0, (byte0 & 4));
			printf("ps2-hid: 4th: %d, 5th: %d\n",
					(byte3 & 4) > 0, (byte3 & 5) > 0);
		}

		_evDev->emitEvent(EV_REL, REL_X, byte1 ? movement_x : 0);
		_evDev->emitEvent(EV_REL, REL_Y, byte2 ? -movement_y : 0);

		if (_deviceType.hasScrollWheel) {
			_evDev->emitEvent(EV_REL, REL_WHEEL, -movement_wheel);
		}

		_evDev->emitEvent(EV_KEY, BTN_LEFT, byte0 & 1);
		_evDev->emitEvent(EV_KEY, BTN_RIGHT, byte0 & 2);
		_evDev->emitEvent(EV_KEY, BTN_MIDDLE, byte0 & 4);

		if (_deviceType.has5Buttons) {
			_evDev->emitEvent(EV_KEY, BTN_SIDE, byte3 & 4);
			_evDev->emitEvent(EV_KEY, BTN_EXTRA, byte3 & 5);
		}

		_evDev->emitEvent(EV_SYN, SYN_REPORT, 0);
		_evDev->notify();
	}
}

int scanSet1NoPrefix(uint8_t data) {
	switch (data) {
		case 0x01: return KEY_ESC;
		case 0x02: return KEY_1;
		case 0x03: return KEY_2;
		case 0x04: return KEY_3;
		case 0x05: return KEY_4;
		case 0x06: return KEY_5;
		case 0x07: return KEY_6;
		case 0x08: return KEY_7;
		case 0x09: return KEY_8;
		case 0x0A: return KEY_9;
		case 0x0B: return KEY_0;
		case 0x0C: return KEY_MINUS;
		case 0x0D: return KEY_EQUAL;
		case 0x0E: return KEY_BACKSPACE;
		case 0x0F: return KEY_TAB;
		case 0x10: return KEY_Q;
		case 0x11: return KEY_W;
		case 0x12: return KEY_E;
		case 0x13: return KEY_R;
		case 0x14: return KEY_T;
		case 0x15: return KEY_Y;
		case 0x16: return KEY_U;
		case 0x17: return KEY_I;
		case 0x18: return KEY_O;
		case 0x19: return KEY_P;
		case 0x1A: return KEY_LEFTBRACE;
		case 0x1B: return KEY_RIGHTBRACE;
		case 0x1C: return KEY_ENTER;
		case 0x1D: return KEY_LEFTCTRL;
		case 0x1E: return KEY_A;
		case 0x1F: return KEY_S;
		case 0x20: return KEY_D;
		case 0x21: return KEY_F;
		case 0x22: return KEY_G;
		case 0x23: return KEY_H;
		case 0x24: return KEY_J;
		case 0x25: return KEY_K;
		case 0x26: return KEY_L;
		case 0x27: return KEY_SEMICOLON;
		case 0x28: return KEY_APOSTROPHE;
		case 0x29: return KEY_GRAVE;
		case 0x2A: return KEY_LEFTSHIFT;
		case 0x2B: return KEY_BACKSLASH;
		case 0x2C: return KEY_Z;
		case 0x2D: return KEY_X;
		case 0x2E: return KEY_C;
		case 0x2F: return KEY_V;
		case 0x30: return KEY_B;
		case 0x31: return KEY_N;
		case 0x32: return KEY_M;
		case 0x33: return KEY_COMMA;
		case 0x34: return KEY_DOT;
		case 0x35: return KEY_SLASH;
		case 0x36: return KEY_RIGHTSHIFT;
		case 0x37: return KEY_KPASTERISK;
		case 0x38: return KEY_LEFTALT;
		case 0x39: return KEY_SPACE;
		case 0x3A: return KEY_CAPSLOCK;
		case 0x3B: return KEY_F1;
		case 0x3C: return KEY_F2;
		case 0x3D: return KEY_F3;
		case 0x3E: return KEY_F4;
		case 0x3F: return KEY_F5;
		case 0x40: return KEY_F6;
		case 0x41: return KEY_F7;
		case 0x42: return KEY_F8;
		case 0x43: return KEY_F9;
		case 0x44: return KEY_F10;
		case 0x45: return KEY_NUMLOCK;
		case 0x46: return KEY_SCROLLLOCK;
		case 0x47: return KEY_KP7;
		case 0x48: return KEY_KP8;
		case 0x49: return KEY_KP9;
		case 0x4A: return KEY_KPMINUS;
		case 0x4B: return KEY_KP4;
		case 0x4C: return KEY_KP5;
		case 0x4D: return KEY_KP6;
		case 0x4E: return KEY_KPPLUS;
		case 0x4F: return KEY_KP1;
		case 0x50: return KEY_KP2;
		case 0x51: return KEY_KP3;
		case 0x52: return KEY_KP0;
		case 0x53: return KEY_KPDOT;
		case 0x54: return KEY_SYSRQ;
		case 0x56: return KEY_102ND;
		case 0x57: return KEY_F11;
		case 0x58: return KEY_F12;
		case 0x59: return KEY_KPEQUAL;
		case 0x5C: return KEY_KPJPCOMMA;
		case 0x5D: return KEY_F13;
		case 0x5E: return KEY_F14;
		case 0x5F: return KEY_F15;
		case 0x64: return KEY_F13;
		case 0x65: return KEY_F14;
		case 0x66: return KEY_F15;
		case 0x67: return KEY_F16;
		case 0x68: return KEY_F17;
		case 0x69: return KEY_F18;
		case 0x6A: return KEY_F19;
		case 0x6B: return KEY_F20;
		case 0x6C: return KEY_F21;
		case 0x6D: return KEY_F22;
		case 0x6E: return KEY_F23;
		case 0x70: return KEY_KATAKANAHIRAGANA;
		case 0x73: return KEY_RO;
		case 0x76: return KEY_F24;
		case 0x77: return KEY_HIRAGANA;
		case 0x78: return KEY_KATAKANA;
		case 0x79: return KEY_HENKAN;
		case 0x7B: return KEY_MUHENKAN;
		case 0x7D: return KEY_YEN;
		case 0x7E: return KEY_KPCOMMA;
		default: return KEY_RESERVED;
	}
}

int scanSet1E0(uint8_t data) {
	switch (data) {
		case 0x10: return KEY_PREVIOUSSONG;
		case 0x19: return KEY_NEXTSONG;
		case 0x1C: return KEY_KPENTER;
		case 0x1D: return KEY_RIGHTCTRL;
		case 0x20: return KEY_MUTE;
		case 0x21: return KEY_CALC;
		case 0x22: return KEY_PLAYPAUSE;
		case 0x24: return KEY_STOPCD;
		case 0x2E: return KEY_VOLUMEDOWN;
		case 0x30: return KEY_VOLUMEUP;
		case 0x32: return KEY_HOMEPAGE;
		case 0x35: return KEY_KPSLASH;
		case 0x37: return KEY_SYSRQ;
		case 0x38: return KEY_RIGHTALT;
		case 0x46: return KEY_PAUSE;
		case 0x47: return KEY_HOME;
		case 0x48: return KEY_UP;
		case 0x49: return KEY_PAGEUP;
		case 0x4B: return KEY_LEFT;
		case 0x4C: return KEY_MACRO;
		case 0x4D: return KEY_RIGHT;
		case 0x4E: return KEY_KPPLUSMINUS;
		case 0x4F: return KEY_END;
		case 0x50: return KEY_DOWN;
		case 0x51: return KEY_PAGEDOWN;
		case 0x52: return KEY_INSERT;
		case 0x53: return KEY_DELETE;
		case 0x5B: return KEY_LEFTMETA;
		case 0x5C: return KEY_RIGHTMETA;
		case 0x5D: return KEY_COMPOSE;
		case 0x5E: return KEY_POWER;
		case 0x5F: return KEY_SLEEP;
		case 0x63: return KEY_WAKEUP;
		case 0x65: return KEY_SEARCH;
		case 0x66: return KEY_BOOKMARKS;
		case 0x67: return KEY_REFRESH;
		case 0x68: return KEY_STOP;
		case 0x69: return KEY_FORWARD;
		case 0x6A: return KEY_BACK;
		case 0x6B: return KEY_COMPUTER;
		case 0x6C: return KEY_MAIL;
		case 0x6D: return KEY_MEDIA;
		case 0x6F: return KEY_MACRO;
		default: return KEY_RESERVED;
	}
}

int scanSet1E1(uint8_t data1, uint8_t data2) {
	if (data1 == 0x1D && data2 == 0x45) {
		return KEY_PAUSE;
	} else {
		return KEY_RESERVED;
	}
}

int scanSet2NoPrefix(uint8_t data) {
	switch (data) {
		case 0x01: return KEY_F9;
		case 0x02: return KEY_F7;
		case 0x03: return KEY_F5;
		case 0x04: return KEY_F3;
		case 0x05: return KEY_F1;
		case 0x06: return KEY_F2;
		case 0x07: return KEY_F12;
		case 0x08: return KEY_F13;
		case 0x09: return KEY_F10;
		case 0x0A: return KEY_F8;
		case 0x0B: return KEY_F6;
		case 0x0C: return KEY_F4;
		case 0x0D: return KEY_TAB;
		case 0x0E: return KEY_GRAVE;
		case 0x0F: return KEY_KPEQUAL;
		case 0x10: return KEY_F14;
		case 0x11: return KEY_LEFTALT;
		case 0x12: return KEY_LEFTSHIFT;
		case 0x13: return KEY_KATAKANAHIRAGANA;
		case 0x14: return KEY_LEFTCTRL;
		case 0x15: return KEY_Q;
		case 0x16: return KEY_1;
		case 0x18: return KEY_F15;
		case 0x1A: return KEY_Z;
		case 0x1B: return KEY_S;
		case 0x1C: return KEY_A;
		case 0x1D: return KEY_W;
		case 0x1E: return KEY_2;
		case 0x20: return KEY_F16;
		case 0x21: return KEY_C;
		case 0x22: return KEY_X;
		case 0x23: return KEY_D;
		case 0x24: return KEY_E;
		case 0x25: return KEY_4;
		case 0x26: return KEY_3;
		case 0x27: return KEY_KPJPCOMMA;
		case 0x28: return KEY_F17;
		case 0x29: return KEY_SPACE;
		case 0x2A: return KEY_V;
		case 0x2B: return KEY_F;
		case 0x2C: return KEY_T;
		case 0x2D: return KEY_R;
		case 0x2E: return KEY_5;
		case 0x2F: return KEY_F13;
		case 0x30: return KEY_F18;
		case 0x31: return KEY_N;
		case 0x32: return KEY_B;
		case 0x33: return KEY_H;
		case 0x34: return KEY_G;
		case 0x35: return KEY_Y;
		case 0x36: return KEY_6;
		case 0x37: return KEY_F14;
		case 0x38: return KEY_F19;
		case 0x3A: return KEY_M;
		case 0x3B: return KEY_J;
		case 0x3C: return KEY_U;
		case 0x3D: return KEY_7;
		case 0x3E: return KEY_8;
		case 0x3F: return KEY_F15;
		case 0x40: return KEY_F20;
		case 0x41: return KEY_COMMA;
		case 0x42: return KEY_K;
		case 0x76: return KEY_ESC;
		case 0x43: return KEY_I;
		case 0x44: return KEY_O;
		case 0x45: return KEY_0;
		case 0x46: return KEY_9;
		case 0x48: return KEY_F21;
		case 0x49: return KEY_DOT;
		case 0x4A: return KEY_SLASH;
		case 0x4B: return KEY_L;
		case 0x4C: return KEY_SEMICOLON;
		case 0x4D: return KEY_P;
		case 0x4E: return KEY_MINUS;
		case 0x50: return KEY_F22;
		case 0x51: return KEY_RO;
		case 0x52: return KEY_APOSTROPHE;
		case 0x54: return KEY_LEFTBRACE;
		case 0x55: return KEY_EQUAL;
		case 0x57: return KEY_F23;
		case 0x58: return KEY_CAPSLOCK;
		case 0x59: return KEY_RIGHTSHIFT;
		case 0x5A: return KEY_ENTER;
		case 0x5B: return KEY_RIGHTBRACE;
		case 0x5D: return KEY_BACKSLASH;
		case 0x5F: return KEY_F24;
		case 0x61: return KEY_102ND;
		case 0x62: return KEY_HIRAGANA;
		case 0x63: return KEY_KATAKANA;
		case 0x64: return KEY_HENKAN;
		case 0x66: return KEY_BACKSPACE;
		case 0x67: return KEY_MUHENKAN;
		case 0x69: return KEY_KP1;
		case 0x6A: return KEY_YEN;
		case 0x6B: return KEY_KP4;
		case 0x6C: return KEY_KP7;
		case 0x6D: return KEY_KPCOMMA;
		case 0x70: return KEY_KP0;
		case 0x71: return KEY_KPDOT;
		case 0x72: return KEY_KP2;
		case 0x73: return KEY_KP5;
		case 0x74: return KEY_KP6;
		case 0x75: return KEY_KP8;
		case 0x77: return KEY_NUMLOCK;
		case 0x78: return KEY_F11;
		case 0x79: return KEY_KPPLUS;
		case 0x7A: return KEY_KP3;
		case 0x7B: return KEY_KPMINUS;
		case 0x7C: return KEY_KPASTERISK;
		case 0x7D: return KEY_KP9;
		case 0x7E: return KEY_SCROLLLOCK;
		case 0x7F: return KEY_SYSRQ;
		case 0x83: return KEY_F7;
		case 0x84: return KEY_SYSRQ;
		default: return KEY_RESERVED;
	}
}

int scanSet2E0(uint8_t data) {
	switch (data) {
		case 0x10: return KEY_SEARCH;
		case 0x11: return KEY_RIGHTALT;
		case 0x14: return KEY_RIGHTCTRL;
		case 0x15: return KEY_PREVIOUSSONG;
		case 0x18: return KEY_BOOKMARKS;
		case 0x1F: return KEY_LEFTMETA;
		case 0x20: return KEY_REFRESH;
		case 0x21: return KEY_VOLUMEDOWN;
		case 0x23: return KEY_MUTE;
		case 0x27: return KEY_RIGHTMETA;
		case 0x28: return KEY_STOP;
		case 0x2B: return KEY_CALC;
		case 0x2F: return KEY_COMPOSE;
		case 0x30: return KEY_FORWARD;
		case 0x32: return KEY_VOLUMEUP;
		case 0x34: return KEY_PLAYPAUSE;
		case 0x37: return KEY_POWER;
		case 0x38: return KEY_BACK;
		case 0x3A: return KEY_HOMEPAGE;
		case 0x3B: return KEY_STOPCD;
		case 0x3F: return KEY_SLEEP;
		case 0x40: return KEY_COMPUTER;
		case 0x48: return KEY_MAIL;
		case 0x4A: return KEY_KPSLASH;
		case 0x4D: return KEY_NEXTSONG;
		case 0x50: return KEY_MEDIA;
		case 0x5A: return KEY_KPENTER;
		case 0x5E: return KEY_WAKEUP;
		case 0x69: return KEY_END;
		case 0x6B: return KEY_LEFT;
		case 0x6C: return KEY_HOME;
		case 0x6F: return KEY_MACRO;
		case 0x70: return KEY_INSERT;
		case 0x71: return KEY_DELETE;
		case 0x72: return KEY_DOWN;
		case 0x73: return KEY_MACRO;
		case 0x74: return KEY_RIGHT;
		case 0x75: return KEY_UP;
		case 0x79: return KEY_KPPLUSMINUS;
		case 0x7A: return KEY_PAGEDOWN;
		case 0x7C: return KEY_SYSRQ;
		case 0x7D: return KEY_PAGEUP;
		case 0x7E: return KEY_PAUSE;
		default: return KEY_RESERVED;
	}
}

int scanSet2E1(uint8_t data1, uint8_t data2) {
	if (data1 == 0x14 && data2 == 0x77) {
		return KEY_PAUSE;
	} else {
		return KEY_RESERVED;
	}
}

async::detached Controller::KbdDevice::processReports() {
	while (true) {
		int key = -1;
		bool released = false;
		uint8_t byte0, byte1, byte2;

		byte0 = (co_await _port->pullByte()).value();

		// The Hanja and Hangeul keys send a single byte on press and nothing on release.
		if (byte0 == 0xF1 || byte0 == 0xF2) {
			key = byte0 == 0xF1 ? KEY_HANJA : KEY_HANGEUL;
			_evDev->emitEvent(EV_KEY, key, 1);
			_evDev->emitEvent(EV_SYN, SYN_REPORT, 0);
			_evDev->emitEvent(EV_KEY, key, 0);
			_evDev->emitEvent(EV_SYN, SYN_REPORT, 0);
			_evDev->notify();
			continue;
		}

		if (_codeSet == 1) {
			if (byte0 == 0xE0) {
				byte1 = (co_await _port->pullByte()).value();
				key = scanSet1E0(byte1 & 0x7F);
				released = byte1 & 0x80;
			} else if (byte0 == 0xE1) {
				byte1 = (co_await _port->pullByte()).value();
				byte2 = (co_await _port->pullByte()).value();
				key = scanSet1E1(byte1 & 0x7F, byte2 & 0x7F);
				released = byte1 & 0x80;
				assert((byte1 & 0x80) == (byte2 & 0x80));
			} else {
				key = scanSet1NoPrefix(byte0 & 0x7F);
				released = byte0 & 0x80;
			}
		} else {
			assert(_codeSet == 2);

			if (byte0 == 0xE0) {
				byte1 = (co_await _port->pullByte()).value();
				if (byte1 == 0xF0) {
					released = true;
					byte1 = (co_await _port->pullByte()).value();
				}
				key = scanSet2E0(byte1);
			} else if (byte0 == 0xE1) {
				byte1 = (co_await _port->pullByte()).value();
				if (byte1 == 0xF0) {
					released = true;
					byte1 = (co_await _port->pullByte()).value();
				}
				byte2 = (co_await _port->pullByte()).value();
				if (byte2 == 0xF0) {
					if(!released)
						std::cout << "ps2: Got inconsistent E1 release codes" << std::endl;
					released = true;
					byte2 = (co_await _port->pullByte()).value();
				}
				key = scanSet2E1(byte1, byte2);
			} else {
				if (byte0 == 0xF0) {
					released = true;
					byte0 = (co_await _port->pullByte()).value();
				}
				key = scanSet2NoPrefix(byte0);
			}
		}

		// Unknown codes and the E0-prefixed fake shifts do not correspond to a key.
		if (key == KEY_RESERVED)
			continue;

		_evDev->emitEvent(EV_KEY, key, !released);
		_evDev->emitEvent(EV_SYN, SYN_REPORT, 0);
		_evDev->notify();
	}
}

void Controller::Port::pushByte(uint8_t byte) {
	_dataQueue.put(byte);
}

async::result<std::optional<uint8_t>>
Controller::Port::pullByte(async::cancellation_token ct) {
	auto result = co_await _dataQueue.async_get(ct);

	// We need to convert the frg::optional to a std::optional here.
	if(!result)
		co_return std::nullopt;
	co_return *result;
}

static DeviceType determineTypeById(uint16_t id) {
	if (id == 0)
		return DeviceType{.mouse = true};
	if (id == 0x3)
		return DeviceType{.mouse = true, .hasScrollWheel = true};
	if (id == 0x4)
		return DeviceType{.mouse = true, .has5Buttons = true};
	if (id == 0xAB83 || id == 0xAB84)
		return DeviceType{.keyboard = true};
	// The IDs above as translated by the controller.
	if (id == 0xAB41 || id == 0xABC1 || id == 0xAB54)
		return DeviceType{.keyboard = true, .translated = true};

	printf("ps2-hid: unknown device id %04x, please submit a bug report\n", id);
	return DeviceType{}; // we assume nothing
}

async::result<frg::expected<Ps2Error, DeviceType>>
Controller::Port::submitCommand(device_cmd::Identify) {
	auto cmdResp = co_await transferByte(0xF2);
	if (!cmdResp)
		co_return Ps2Error::timeout;
	if (*cmdResp != 0xFA) {
		printf("ps2-hid: Expected ACK after Identify command on port %d, got 0x%02x\n",
				_port, *cmdResp);
		co_return Ps2Error::nack;
	}

	auto data0 = co_await recvResponseByte(default_timeout);
	auto data1 = co_await recvResponseByte(default_timeout);

	if (!data0 && !data1) {
		// Ancient AT keyboard (identify command returns nothing).
		co_return DeviceType{.keyboard = true};
	} else if (!data1) {
		co_return determineTypeById(static_cast<uint16_t>(*data0));
	} else {
		co_return determineTypeById((static_cast<uint16_t>(*data0) << 8)
				| static_cast<uint16_t>(*data1));
	}
}

async::result<frg::expected<Ps2Error>>
Controller::Port::submitCommand(device_cmd::DisableScan) {
	auto cmdResp = co_await transferByte(0xF5);
	if (!cmdResp)
		co_return Ps2Error::timeout;
	if (*cmdResp != 0xFA) {
		printf("ps2-hid: Expected ACK after DisableScan command on port %d, got 0x%02x\n",
				_port, *cmdResp);
		co_return Ps2Error::nack;
	}

	co_return {};
}

async::result<frg::expected<Ps2Error>>
Controller::Port::submitCommand(device_cmd::EnableScan) {
	auto cmdResp = co_await transferByte(0xF4);
	if (!cmdResp)
		co_return Ps2Error::timeout;
	if (*cmdResp != 0xFA) {
		printf("ps2-hid: Expected ACK after EnableScan command on port %d, got 0x%02x\n",
				_port, *cmdResp);
		co_return Ps2Error::nack;
	}

	co_return {};
}

async::result<frg::expected<Ps2Error>>
Controller::Port::submitCommand(device_cmd::SlicedCommand, uint8_t cmd) {
	auto cmdResp = co_await transferByte(0xE6);
	if (!cmdResp)
		co_return Ps2Error::timeout;
	if (*cmdResp != 0xFA) {
		printf("ps2-hid: Expected ACK after sliced command on port %d, got 0x%02x\n",
				getIndex(), *cmdResp);
		co_return Ps2Error::nack;
	}

	for (int i = 6; i >= 0; i -= 2) {
		auto setup = co_await transferByte(0xE8);
		if (!setup)
			co_return Ps2Error::timeout;
		if (*setup != 0xFA) {
			printf("ps2-hid: Expected ACK after sliced command on port %d, got 0x%02x\n",
					getIndex(), *setup);
			co_return Ps2Error::nack;
		}
		auto transfer = co_await transferByte((cmd >> i) & 0b11);
		if (!transfer)
			co_return Ps2Error::timeout;
		if (*transfer != 0xFA) {
			printf("ps2-hid: Expected ACK after sliced command on port %d, got 0x%02x\n",
					getIndex(), *transfer);
			co_return Ps2Error::nack;
		}
	}

	co_return {};
}

async::result<frg::expected<Ps2Error>>
Controller::MouseDevice::submitCommand(device_cmd::SetReportRate, int rate) {
	auto cmdResp = co_await _port->transferByte(0xF3);
	if (!cmdResp)
		co_return Ps2Error::timeout;
	if (*cmdResp != 0xFA) {
		printf("ps2-hid: Expected ACK after SetReportRate command on port %d, got 0x%02x\n",
				_port->getIndex(), *cmdResp);
		co_return Ps2Error::nack;
	}

	auto outResp = co_await _port->transferByte(rate);
	if (!outResp)
		co_return Ps2Error::timeout;
	if (*outResp != 0xFA) {
		printf("ps2-hid: Expected ACK after SetReportRate output byte on port %d, got 0x%02x\n",
				_port->getIndex(), *outResp);
		co_return Ps2Error::nack;
	}

	co_return {};
}

async::result<frg::expected<Ps2Error>>
Controller::MouseDevice::submitCommand(device_cmd::Reset) {
	auto cmdResp = co_await _port->transferByte(0xFF);
	if (!cmdResp)
		co_return Ps2Error::timeout;
	if (*cmdResp != 0xFA) {
		printf("ps2-hid: Expected ACK after Reset command on port %d, got 0x%02x\n",
				_port->getIndex(), *cmdResp);
		co_return Ps2Error::nack;
	}

	auto bat0 = co_await _port->recvResponseByte(default_timeout);
	if (!bat0)
		co_return Ps2Error::timeout;

	auto bat1 = co_await _port->recvResponseByte(default_timeout);
	if (!bat1)
		co_return Ps2Error::timeout;
	std::println("ps2-hid: mouse device ID 0x{:02x}", *bat1);

	co_return {};
}

async::result<frg::expected<Ps2Error, std::array<uint8_t, 3>>>
Controller::MouseDevice::submitCommand(device_cmd::GetStatus) {
	auto cmdResp = co_await _port->transferByte(0xE9);
	if (!cmdResp)
		co_return Ps2Error::timeout;
	if (*cmdResp != 0xFA) {
		printf("ps2-hid: Expected ACK after GetStatus command on port %d, got 0x%02x\n",
				_port->getIndex(), *cmdResp);
		co_return Ps2Error::nack;
	}

	auto b1 = co_await _port->recvResponseByte(default_timeout);
	if (!b1)
		co_return Ps2Error::timeout;

	auto b2 = co_await _port->recvResponseByte(default_timeout);
	if (!b2)
		co_return Ps2Error::timeout;

	auto b3 = co_await _port->recvResponseByte(default_timeout);
	if (!b3)
		co_return Ps2Error::timeout;

	co_return std::array<uint8_t, 3>{*b1, *b2, *b3};
}

async::result<frg::expected<Ps2Error>>
Controller::KbdDevice::submitCommand(device_cmd::SetScancodeSet, int set) {
	// If set == 0, this would be a GetScancodeSet command.
	assert(set);

	auto cmdResp = co_await _port->transferByte(0xF0);
	if (!cmdResp)
		co_return Ps2Error::timeout;
	if (*cmdResp != 0xFA) {
		printf("ps2-hid: Expected ACK after SetScancodeSet data byte on port %d, got 0x%02x\n",
				_port->getIndex(), *cmdResp);
		co_return Ps2Error::nack;
	}

	auto outResp = co_await _port->transferByte(set);
	if (!outResp)
		co_return Ps2Error::timeout;
	if (*outResp != 0xFA) {
		printf("ps2-hid: Expected ACK after setScancodeSet output byte on port %d, got 0x%02x\n",
				_port->getIndex(), *outResp);
		co_return Ps2Error::nack;
	}

	co_return {};
}

async::result<frg::expected<Ps2Error, ScancodeSetInfo>>
Controller::KbdDevice::submitCommand(device_cmd::GetScancodeSet) {
	auto cmdResp = co_await _port->transferByte(0xF0);
	if (!cmdResp)
		co_return Ps2Error::timeout;
	if (*cmdResp != 0xFA) {
		printf("ps2-hid: Expected ACK after SetScancodeSet data byte on port %d, got 0x%02x\n",
				_port->getIndex(), *cmdResp);
		co_return Ps2Error::nack;
	}

	auto outResp = co_await _port->transferByte(0);
	if (!outResp)
		co_return Ps2Error::timeout;
	if (*outResp != 0xFA) {
		printf("ps2-hid: Expected ACK after setScancodeSet output byte on port %d, got 0x%02x\n",
				_port->getIndex(), *outResp);
		co_return Ps2Error::nack;
	}

	auto setResp = co_await _port->recvResponseByte(default_timeout);
	if (!setResp)
		co_return Ps2Error::timeout;

	switch(setResp.value()) {
		case 0x01:
			co_return ScancodeSetInfo{.set = 1, .translated = false};
		case 0x02:
			co_return ScancodeSetInfo{.set = 2, .translated = false};
		case 0x03:
			co_return ScancodeSetInfo{.set = 3, .translated = false};
		// Replies as translated by the controller.
		case 0x43:
			co_return ScancodeSetInfo{.set = 1, .translated = true};
		case 0x41:
			co_return ScancodeSetInfo{.set = 2, .translated = true};
		case 0x3f:
			co_return ScancodeSetInfo{.set = 3, .translated = true};
		default:
			printf("ps2-hid: Unexpected GetScancodeSet reply on port %d: 0x%02x\n",
					_port->getIndex(), setResp.value());
			co_return Ps2Error::invalid;
	}
}

void Controller::Port::sendByte(uint8_t byte) {
	if (_port == 1) {
		_controller->submitCommand(controller_cmd::SendBytePort2{});
	}

	_controller->sendDataByte(byte);
}


async::result<std::optional<uint8_t>> Controller::Port::transferByte(uint8_t byte) {
	while (true) {
		sendByte(byte);

		auto resp = co_await recvResponseByte(default_timeout);

		// 0xFE requests a retransmission.
		if (!resp || *resp != 0xFE)
			co_return resp;
	}
}

async::result<std::optional<uint8_t>> Controller::Port::recvResponseByte(uint64_t timeout) {
	frg::optional<uint8_t> result;
	if (timeout) {
		async::cancellation_event ev;
		helix::TimeoutCancellation timer{timeout, ev};

		result = co_await _dataQueue.async_get(ev);
		co_await timer.retire();
	} else {
		result = co_await _dataQueue.async_get();
	}

	// We need to convert the frg::optional to a std::optional here.
	if(!result)
		co_return std::nullopt;
	co_return *result;
}

Controller *_controller;

async::detached observeControllers() {
	mbus_ng::Disjunction devlist({
		mbus_ng::EqualsFilter{"acpi.status", "ps2.init_complete"},
	});

	for(auto v : keyboardPnpIds) {
		devlist.operands().push_back(mbus_ng::EqualsFilter{"acpi.hid", v});
		devlist.operands().push_back(mbus_ng::EqualsFilter{"acpi.cid", v});
	}

	for(auto v : mousePnpIds) {
		devlist.operands().push_back(mbus_ng::EqualsFilter{"acpi.hid", v});
		devlist.operands().push_back(mbus_ng::EqualsFilter{"acpi.cid", v});
	}

	auto filter = mbus_ng::Conjunction({
		mbus_ng::EqualsFilter{"unix.subsystem", "acpi"},
		devlist,
	});

	bool done = false;
	bool ready = false;

	std::optional<std::shared_ptr<protocols::hw::Device>> hwDevice = std::nullopt;
	std::optional<uintptr_t> primaryPort = std::nullopt;
	std::optional<uintptr_t> secondaryPort = std::nullopt;
	std::optional<std::pair<uint32_t, std::shared_ptr<protocols::hw::Device>>> primaryIrq = std::nullopt;
	std::optional<std::pair<uint32_t, std::shared_ptr<protocols::hw::Device>>> secondaryIrq = std::nullopt;
	std::optional<mbus_ng::EntityId> entityId = std::nullopt;

	auto enumerator = mbus_ng::Instance::global().enumerate(filter);
	while(!ready && !done) {
		auto [paginated, events] = (co_await enumerator.nextEvents()).unwrap();

		for(auto &event : events) {
			if(event.type != mbus_ng::EnumerationEvent::Type::created)
				continue;

			// if all ACPI PS/2 devices have shown up, set `ready` to true, in order to only parse
			// events up to that mbus seq number
			if(event.properties.contains("acpi.status") &&
			std::get<mbus_ng::StringItem>(event.properties.at("acpi.status")).value == "ps2.init_complete") {
				ready = true;
				continue;
			}

			auto entity = co_await mbus_ng::Instance::global().getEntity(event.id);
			entityId = entity.id();
			auto device = std::make_shared<protocols::hw::Device>((co_await entity.getRemoteLane()).unwrap());
			auto res = co_await device->getResources();

			if(res->io_ports.size() == 2 && !primaryPort && !secondaryPort) {
				primaryPort = res->io_ports.at(0);
				secondaryPort = res->io_ports.at(1);
				hwDevice = device;
			}

			for(auto irq : res->irqs) {
				if(!primaryIrq)
					primaryIrq = {irq, device};
				else if(!secondaryIrq)
					secondaryIrq = {irq, std::move(device)};
			}
		}

		if(ready)
			done = !paginated;
	}

	if(!primaryPort || !secondaryPort) {
		std::cout << std::format("ps2-hid: invalid ports reported: {}, {}\n",
			primaryPort ? std::format("0x{:x}", primaryPort.value()) : "none",
			secondaryPort ? std::format("0x{:x}", secondaryPort.value()) : "none"
		);
		co_return;
	}

	if(!primaryIrq) {
		std::cout << std::format("ps2-hid: invalid IRQs reported: {}, {}\n",
			primaryIrq ? std::to_string(primaryIrq.value().first) : "none",
			secondaryIrq ? std::to_string(secondaryIrq.value().first) : "none"
		);
		co_return;
	}

	assert(entityId);
	std::array<uintptr_t, 2> ports{*primaryPort, *secondaryPort};

	_controller = new Controller(*entityId, hwDevice.value(), ports, primaryIrq, secondaryIrq);
	_controller->init();
}

int main() {
	std::cout << "ps2-hid: Starting driver" << std::endl;

	// Elevate out priority such that we can handle IRQs with less delay
	// (since the buffer size of the controller is quite small).
	HEL_CHECK(helSetPriority(kHelThisThread, 1));

	// Create this thread's run queue before starting coroutines on it.
	helix::Dispatcher::global();
	observeControllers();

	async::run_forever(helix::currentDispatcher);
}
