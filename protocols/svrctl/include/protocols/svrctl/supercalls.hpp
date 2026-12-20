#pragma once

#include <hel.h>
#include <stdint.h>

namespace protocols {
namespace svrctl {

inline constexpr uint32_t superGetServerData = 64;
inline constexpr uint32_t superGetInitrdData = 65;

struct ManagarmServerData {
	HelHandle hardwareAccess;
	HelHandle controlLane;
};

struct ManagarmInitrdData {
	HelHandle memory;
	size_t offset;
	size_t size;
};

} } // namespace protocols::svrctl
