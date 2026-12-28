#pragma once

#include <thor-internal/debug.hpp>

typedef unsigned long SbiWord;

namespace thor {

struct FirmwareLogHandler : public LogHandler {
	void emit(LogTicket &ticket, frg::string_view record) override;
	void emitUrgent(LogTicket &ticket, frg::string_view record) override;

	void printString(LogTicket &ticket, frg::string_view str);
	void printChar(LogTicket &ticket, char c);
	void sbiCall1(int ext, int func, SbiWord arg0);
};

} // namespace thor
