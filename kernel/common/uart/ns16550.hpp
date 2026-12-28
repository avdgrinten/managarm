#pragma once

#include <stddef.h>
#include <arch/io_space.hpp>
#include <arch/mem_space.hpp>

namespace common::uart {

template <typename Space>
struct Ns16550 {
	explicit Ns16550(Space regs);

	Ns16550(const Ns16550 &) = delete;
	Ns16550 &operator=(const Ns16550 &) = delete;

	void write(char c);
	// Writes a prefix of s without waiting for the UART. Returns the length of that prefix.
	size_t tryWrite(const char *s, size_t n);

private:
	Space regs_;
	// Number of characters that the TX FIFO holds.
	size_t txFifoSize_{1};
};

extern template struct Ns16550<arch::mem_space>;
extern template struct Ns16550<arch::io_space>;

} // namespace common::uart
