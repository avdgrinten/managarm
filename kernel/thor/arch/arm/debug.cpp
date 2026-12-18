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

void UartLogHandler::emit(LogPermit &permit, frg::string_view record) {
	auto [md, msg] = destructureLogRecord(record);
	print(permit, msg);
}

void UartLogHandler::emitUrgent(frg::string_view record) {
	auto [md, msg] = destructureLogRecord(record);
	LogPermit permit;
	print(permit, "URGENT: ", false);
	print(permit, msg);
}

void UartLogHandler::print(LogPermit &permit, frg::string_view line, bool printNL) {
	std::visit(
	    frg::overloaded{
	        [](std::monostate) { __builtin_trap(); },
	        [&](auto &inner) {
		        auto write = [&](char c) {
			        bool done = false;
			        while (!done) {
				        // Output is lost while the UART is suspended.
				        auto granted =
				            permit.access([&] { done = isSuspended() || inner.tryWrite(c); });
				        if (!granted)
					        return;
			        }
		        };

		        for (size_t i = 0; i < line.size(); ++i) {
			        auto c = line[i];
			        if (c == '\n') {
				        write('\r');
				        write('\n');
			        } else {
				        write(c);
			        }
		        }
		        if (printNL) {
			        write('\r');
			        write('\n');
		        }
	        }
	    },
	    *uart_
	);
}

} // namespace thor
