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
	while (!tryWrite(&c, 1)) {
		// Do nothing until the UART is ready to transmit.
	}
}

size_t Samsung::tryWrite(const char *s, size_t n) {
	if (!n || !(space_.load(status) & txBufferEmpty))
		return 0;

	space_.store(data, s[0]);
	return 1;
}

} // namespace common::uart
