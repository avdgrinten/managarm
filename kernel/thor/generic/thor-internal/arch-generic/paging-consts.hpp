#pragma once

#include <thor-internal/types.hpp>
#include <hel.h>

namespace thor {

enum {
	kPageSize = kHelPageSize,
	kPageShift = kHelPageShift
};

constexpr Word kPfAccess = 1;
constexpr Word kPfWrite = 2;
constexpr Word kPfUser = 4;
constexpr Word kPfBadTable = 8;
constexpr Word kPfInstruction = 16;

using PageFlags = uint32_t;

namespace page_access {
	static constexpr uint32_t write = 1;
	static constexpr uint32_t execute = 2;
	static constexpr uint32_t read = 4;
}

using PageStatus = uint32_t;

namespace page_status {
	static constexpr PageStatus present = 1;
	static constexpr PageStatus dirty = 2;
};

enum class CachingMode {
	null,
	uncached,
	// Normal (i.e., non-device) memory that bypasses the CPU caches, e.g., for non-coherent DMA.
	normalUncached,
	writeCombine,
	writeThrough,
	writeBack,
	mmio,
	mmioNonPosted
};

} // namespace thor
