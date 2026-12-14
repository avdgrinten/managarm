#pragma once

#include <arch/register.hpp>

namespace spec {

namespace cfg {
	inline constexpr arch::scalar_register<uint32_t> numScanouts(8);
	inline constexpr arch::scalar_register<uint32_t> numCapsets(12);
} //namespace cfg


} //namespace spec
