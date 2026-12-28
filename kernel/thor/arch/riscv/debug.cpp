#include <arch/mem_space.hpp>
#include <arch/register.hpp>
#include <thor-internal/arch/debug.hpp>
#include <thor-internal/kernel-log.hpp>

namespace thor {

constinit FirmwareLogHandler firmwareLogHandler;

void setupDebugging() { enableLogHandler(&firmwareLogHandler); }

void FirmwareLogHandler::emit(LogTicket &ticket, frg::string_view record) {
	auto [md, msg] = destructureLogRecord(record);
	printString(ticket, msg);
	printChar(ticket, '\n');
}

void FirmwareLogHandler::emitUrgent(LogTicket &ticket, frg::string_view record) {
	auto [md, msg] = destructureLogRecord(record);
	printString(ticket, "URGENT: ");
	printString(ticket, msg);
	printChar(ticket, '\n');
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

void FirmwareLogHandler::printString(LogTicket &ticket, frg::string_view str) {
	for (size_t i = 0; i < str.size(); ++i)
		printChar(ticket, str[i]);
}

void FirmwareLogHandler::printChar(LogTicket &ticket, char c) {
	// This firmware call is technically deprecated, but is still
	// almost always supported
	ticket.access([&] { sbiCall1(1, 0, c); });
}

} // namespace thor
