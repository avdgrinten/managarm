#pragma once

#include <stdint.h>
#include <time.h>

#include <async/cancellation.hpp>
#include <async/result.hpp>

namespace posix {

// If relative is true, the result is an absolute time of CLOCK_MONOTONIC.
uint64_t convertToNanos(const timespec &ts, bool relative = false);

// Current time of CLOCK_MONOTONIC or CLOCK_REALTIME.
uint64_t getClockNanos(clockid_t clock);

// Waits until CLOCK_REALTIME reaches the given time, even if the clock is set in the meantime.
// Returns false if the wait was cancelled.
async::result<bool> sleepUntilRealtime(uint64_t nanos, async::cancellation_token ct);

// Must be called after CLOCK_REALTIME was set.
void notifyRealtimeSet();

} // namespace posix
