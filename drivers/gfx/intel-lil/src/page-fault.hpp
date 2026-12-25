#pragma once

#include <algorithm>
#include <array>
#include <span>
#include <stddef.h>
#include <stdint.h>

// A page fault, as the GuC describes it.
//
// Linux v7.3: drivers/gpu/drm/xe/xe_guc_fwif.h, struct xe_guc_pagefault_desc and struct
// xe_guc_pagefault_reply, and xe_guc_pagefault.c
class PageFault {
public:
	static constexpr size_t numDwords = 4;

	constexpr explicit PageFault(std::span<const uint32_t, numDwords> dwords) {
		std::ranges::copy(dwords, dwords_.begin());
	}

	// The ID of the address space.
	constexpr uint32_t addressSpace() const { return dwords_[1] >> 12; }
	constexpr uint64_t address() const {
		return uint64_t{dwords_[3]} << 32 | (dwords_[2] & ~uint32_t{0xFFF});
	}
	constexpr bool isWrite() const { return (dwords_[2] & 0x3) == 1; }
	constexpr bool isAtomic() const { return (dwords_[2] & 0x3) == 2; }
	// Whether nothing depends on the result.
	constexpr bool isPrefetch() const { return dwords_[2] >> 11 & 1; }

	// The data of the response which says that the fault is not resolved.
	constexpr std::array<uint32_t, 2> rejection() const {
		constexpr uint32_t valid = 1u << 0;
		// Linux calls this bit PFR_SUCCESS, but sets it if there was an error.
		constexpr uint32_t unresolved = 1u << 1;
		constexpr uint32_t faultResponse = 1u << 10;

		const uint32_t function = dwords_[2] >> 4 & 0x3F;
		const uint32_t engineInstance = dwords_[0] >> 19 & 0x3F;
		const uint32_t engineClass = dwords_[0] >> 25 & 0x7;
		// Means nothing to the driver.
		const uint32_t cookie = dwords_[0] >> 28 | (dwords_[1] & 0xFFF) << 4;
		return {
		    valid | unresolved | faultResponse | addressSpace() << 12,
		    function | uint32_t{isPrefetch()} << 6 | engineInstance << 7 | engineClass << 13
		        | cookie << 16,
		};
	}

private:
	std::array<uint32_t, numDwords> dwords_{};
};
