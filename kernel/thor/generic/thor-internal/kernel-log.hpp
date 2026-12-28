#pragma once

#include <thor-internal/coroutine.hpp>
#include <thor-internal/debug.hpp>
#include <thor-internal/ring-buffer.hpp>

namespace thor {

// LogHandlers access their hardware through this class.
struct LogTicket {
	LogTicket() = default;

	LogTicket(const LogTicket &) = delete;

	LogTicket &operator= (const LogTicket &) = delete;

	// Runs f, which must be a short hardware access, e.g., it must not poll until a device is ready
	// (use pollAccess() for that).
	// Returns false if f did not run since we may not access the hardware anymore. This is permanent.
	// Hence, LogHandlers can ignore the return value: the remainder of their output is dropped.
	template<typename F>
	requires std::invocable<F>
	bool access(F f) {
		f();
		return true;
	}

	// Runs f in separate accesses until it returns true, e.g., until a device is ready.
	// Returns false if we may not access the hardware anymore, see access().
	template<typename F>
	requires std::predicate<F>
	bool pollAccess(F f) {
		bool done = false;
		while (!done) {
			if (!access([&] { done = f(); }))
				return false;
		}
		return true;
	}
};

void postLogRecord(frg::string_view record, bool expedited);
void flushLogHandler(LogHandler *handler);
// Emits the records that remain in the log ring.
// This is called on panic after other CPUs were halted (potentially while they held the
// logging mutexes), hence it does not take locks.
void emitLogOnPanic();
coroutine<void> waitForLog(uint64_t deqPtr);
frg::tuple<bool, uint64_t, uint64_t, size_t> retrieveLogRecord(uint64_t deqPtr, void *data, size_t maxSize);

LogRingBuffer *getGlobalKmsgRing();

} // namespace thor
