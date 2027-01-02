#pragma once

#include <expected>

#include <async/result.hpp>
#include <helix/ipc.hpp>

namespace clk {

enum class Error {
	illegalArguments,
};

helix::BorrowedDescriptor trackerPageMemory();

async::result<void> enumerateTracker();

int64_t getRealtimeNanos();

struct timespec getRealtime();
struct timespec getTimeSinceBoot();

// Sets the realtime clock (but not the RTC).
async::result<std::expected<void, Error>> setRealtimeNanos(int64_t realtime);

} // namespace clk
