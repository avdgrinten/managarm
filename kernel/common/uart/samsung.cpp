#include <arch/bits.hpp>
#include <arch/register.hpp>
#include <uart/samsung.hpp>

namespace common::uart {

namespace {

constexpr arch::bit_register<uint32_t> status{0x10};
constexpr arch::scalar_register<uint32_t> data{0x20};

constexpr arch::field<uint32_t, bool> txBufferEmpty{1, 1};

} // anonymous namespace

Samsung::Samsung(uintptr_t base) : base_{base}, space_{base} {}

void Samsung::write(char c) {
	while (!tryWrite(c)) {
		// Do nothing until the UART is ready to transmit.
	}
}

bool Samsung::tryWrite(char c) {
	if (!(space_.load(status) & txBufferEmpty))
		return false;

	space_.store(data, c);
	return true;
}

} // namespace common::uart
