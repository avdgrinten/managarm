#include <arch/mem_space.hpp>
#include <arch/register.hpp>
#include <thor-internal/arch/debug.hpp>
#include <thor-internal/kernel-log.hpp>

namespace thor {

constinit FirmwareLogHandler firmwareLogHandler;

void setupDebugging() { enableLogHandler(&firmwareLogHandler); }

void FirmwareLogHandler::emit(LogPermit &permit, frg::string_view record) {
	auto [md, msg] = destructureLogRecord(record);
	for (size_t i = 0; i < msg.size(); ++i)
		printChar(permit, msg[i]);
	printChar(permit, '\n');
}

void FirmwareLogHandler::sbiCall1(int ext, int func, SbiWord arg0) {
	register SbiWord rExt asm("a7") = ext;
	register SbiWord rFunc asm("a6") = func;
	register SbiWord rArg0 asm("a0") = arg0;
	register SbiWord rArg1 asm("a1");
	asm volatile("ecall" : "+r"(rArg0), "=r"(rArg1) : "r"(rExt), "r"(rFunc));
	if (rArg0)
		__builtin_trap();
}

void FirmwareLogHandler::printChar(LogPermit &permit, char c) {
	// This firmware call is technically deprecated, but is still
	// almost always supported
	permit.access([&] { sbiCall1(1, 0, c); });
}

} // namespace thor
