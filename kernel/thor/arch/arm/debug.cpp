#include <arch/mem_space.hpp>
#include <arch/register.hpp>
#include <eir/interface.hpp>
#include <thor-internal/arch/debug.hpp>
#include <thor-internal/elf-notes.hpp>
#include <thor-internal/kernel-log.hpp>
#include <thor-internal/main.hpp>
#include <uart/uart.hpp>

namespace thor {

constinit common::uart::AnyUart bootUart;
constinit frg::manual_box<UartLogHandler> uartLogHandler;

extern bool debugToSerial;

extern ManagarmElfNote<BootUartConfig> bootUartConfig;
THOR_DEFINE_ELF_NOTE(bootUartConfig){elf_note_type::bootUartConfig, {}};

void setupDebugging() {
	if (debugToSerial) {
		if (bootUartConfig->type == BootUartType::pl011) {
			bootUart.emplace<common::uart::PL011>(bootUartConfig->window, 0);
		} else if (bootUartConfig->type == BootUartType::samsung) {
			bootUart.emplace<common::uart::Samsung>(bootUartConfig->window);
		}

		if (!std::holds_alternative<std::monostate>(bootUart)) {
			uartLogHandler.initialize(&bootUart);
			enableLogHandler(uartLogHandler.get());
		}
	}
}

// The device is registered only here since its resources live on the kernel heap.
static initgraph::Task registerBootUartTask{&globalInitEngine, "arm.register-boot-uart",
	[] {
		if (!uartLogHandler.valid())
			return;
		uartLogHandler->addResource(
		    {KernelDeviceResourceKind::mmio, bootUartConfig->address, bootUartConfig->size}
		);
		registerKernelDevice(uartLogHandler.get());
	}
};

void UartLogHandler::emit(LogTicket &ticket, frg::string_view record) {
	auto [md, msg] = destructureLogRecord(record);
	print(ticket, msg);
}

void UartLogHandler::emitUrgent(LogTicket &ticket, frg::string_view record) {
	auto [md, msg] = destructureLogRecord(record);
	print(ticket, "URGENT: ", false);
	print(ticket, msg);
}

void UartLogHandler::print(LogTicket &ticket, frg::string_view line, bool printNL) {
	std::visit(
	    frg::overloaded{
	        [](std::monostate) { __builtin_trap(); },
	        [&](auto &inner) {
		        auto write = [&](frg::string_view s) {
			        size_t written = 0;
			        ticket.pollAccess([&] {
				        // Output is lost while the UART is suspended.
				        if (isSuspended())
					        return true;
				        written += inner.tryWrite(s.data() + written, s.size() - written);
				        return written == s.size();
			        });
		        };

		        while (true) {
			        auto i = line.find_first('\n');
			        if (i == size_t(-1))
				        break;
			        write(line.sub_string(0, i));
			        write("\r\n");
			        line = line.sub_string(i + 1, line.size() - i - 1);
		        }
		        write(line);
		        if (printNL)
			        write("\r\n");
	        }
	    },
	    *uart_
	);
}

} // namespace thor
