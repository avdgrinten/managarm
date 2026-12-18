#include <arch/bits.hpp>
#include <arch/io_space.hpp>
#include <arch/register.hpp>
#include <thor-internal/arch/debug.hpp>
#include <thor-internal/kernel-log.hpp>
#include <thor-internal/main.hpp>

namespace thor {

constinit frg::manual_box<PIOLogHandler> pioLogHandler;

inline constexpr arch::scalar_register<uint8_t> data(0);
inline constexpr arch::scalar_register<uint8_t> baudLow(0);
inline constexpr arch::scalar_register<uint8_t> interruptEnable(1);
inline constexpr arch::scalar_register<uint8_t> baudHigh(1);
inline constexpr arch::bit_register<uint8_t> fifoControl(2);
inline constexpr arch::bit_register<uint8_t> lineControl(3);
inline constexpr arch::bit_register<uint8_t> modemControl(4);
inline constexpr arch::bit_register<uint8_t> lineStatus(5);

inline constexpr arch::field<uint8_t, bool> txReady(5, 1);

inline constexpr arch::field<uint8_t, int> dataBits(0, 2);
inline constexpr arch::field<uint8_t, bool> stopBit(2, 1);
inline constexpr arch::field<uint8_t, int> parityBits(3, 3);
inline constexpr arch::field<uint8_t, bool> dlab(7, 1);

inline constexpr arch::field<uint8_t, bool> enableFifos(0, 1);
inline constexpr arch::field<uint8_t, bool> clearRxFifo(1, 1);
inline constexpr arch::field<uint8_t, bool> clearTxFifo(2, 1);

inline constexpr arch::field<uint8_t, bool> dtr(0, 1);
inline constexpr arch::field<uint8_t, bool> rts(1, 1);

extern bool debugToSerial;
extern bool debugToBochs;

void setupDebugging() {
	pioLogHandler.initialize();

	if(debugToSerial) {
		auto base = arch::global_io.subspace(0x3F8);

		// disable all interrupts
		base.store(interruptEnable, 0);

		// Set the baud rate.
		base.store(lineControl, dlab(true));
		base.store(baudLow, 0x01);
		base.store(baudHigh, 0x00);

		// Configure: 8 data bits, 1 stop bit, no parity.
		base.store(lineControl, dataBits(3) | stopBit(0) | parityBits(0) | dlab(false));

		// clear and enable FIFOs
		base.store(fifoControl, enableFifos(true) | clearRxFifo(true) | clearTxFifo(true));

		// set DTR + RTS
		base.store(modemControl, dtr(true) | rts(true));
	}

	enableLogHandler(pioLogHandler.get());
}

// The device is registered only here since its resources live on the kernel heap.
static initgraph::Task registerBootSerialTask{&globalInitEngine, "x86.register-boot-serial",
	[] {
		if(!debugToSerial)
			return;
		pioLogHandler->addResource({KernelDeviceResourceKind::io, 0x3F8, 8});
		registerKernelDevice(pioLogHandler.get());
	}
};

void PIOLogHandler::emit(LogPermit &permit, frg::string_view record) {
	auto [md, msg] = destructureLogRecord(record);
	Writer writer{this, &permit};
	auto csiSent = writer.setPriority(md.severity);
	writer.printString(msg);
	if (csiSent)
		writer.resetPriority();
	writer.printChar('\n');
	writer.flushSerial();
}

void PIOLogHandler::emitUrgent(frg::string_view record) {
	auto [md, msg] = destructureLogRecord(record);
	LogPermit permit;
	Writer writer{this, &permit};
	auto csiSent = writer.setPriority(md.severity);
	writer.printString("URGENT: ");
	writer.printString(msg);
	if (csiSent)
		writer.resetPriority();
	writer.printChar('\n');
	writer.flushSerial();
}

void PIOLogHandler::Writer::flushSerial() {
	if(!serialBufferIndex)
		return;

	auto count = serialBufferIndex;
	serialBufferIndex = 0;

	auto base = arch::global_io.subspace(0x3F8);
	bool done = false;
	while(!done) {
		auto granted = permit->access([&] {
			// Output is lost while the UART is suspended.
			if (handler->isSuspended()) {
				done = true;
				return;
			}
			// do nothing until the UART is ready to transmit.
			if(!(base.load(lineStatus) & txReady))
				return;
			base.store_iterative(data, serialBuffer.data(), count);
			done = true;
		});
		if (!granted)
			return;
	}
}

void PIOLogHandler::Writer::printString(frg::string_view str) {
	for (size_t i = 0; i < str.size(); i++)
		printChar(str[i]);
}

void PIOLogHandler::Writer::printChar(char c) {
	auto bufferSerial = [this](uint8_t val) {
		serialBuffer[serialBufferIndex++] = val;
		if (serialBufferIndex == serialBuffer.size())
			flushSerial();
	};

	if(debugToSerial) {
		if(c == '\n')
			bufferSerial('\r');
		bufferSerial(c);
	}

	if(debugToBochs) {
		auto base = arch::global_io.subspace(0xE9);
		permit->access([&] { base.store(data, c); });
	}
}

bool PIOLogHandler::Writer::setPriority(Severity prio) {
	int c;
	switch(prio) {
		case Severity::emergency:
		case Severity::alert:
		case Severity::critical:
		case Severity::error:
			c = 1;
			break;
		case Severity::warning:
			c = 3;
			break;
		case Severity::debug:
			c = 5;
			break;
		default:
			// No CSI necessary.
			return false;
	}

	printString("\e[3");
	printChar('0' + c);
	printChar('m');
	return true;
}

void PIOLogHandler::Writer::resetPriority() {
	printString("\e[39m");
}

} // namespace thor
