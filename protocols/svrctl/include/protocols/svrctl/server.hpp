#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#include <async/cancellation.hpp>
#include <async/result.hpp>
#include <helix/ipc.hpp>
#include <helix/memory.hpp>
#include <protocols/svrctl/supercalls.hpp>
#include <smarter.hpp>

namespace protocols {
namespace svrctl {

enum class [[nodiscard]] Error {
	success,
	deviceNotSupported = 4
};

struct ControlOperations {
	// Tries to bind to a device with a given mbus ID.
	// Returns Error::deviceNotSupported if the operation is not possible.
	async::result<Error> (*bind)(int64_t base_id);
};

ManagarmServerData getServerData();

async::result<void>
serveControl(const ControlOperations *ops);

} } // namespace protocols::svrctl
