#pragma once

#include <thor-internal/coroutine.hpp>
#include <thor-internal/debug.hpp>
#include <thor-internal/ring-buffer.hpp>

namespace thor {

// LogHandlers access their hardware through this class.
struct LogPermit {
	// Runs f, which must be a short hardware access, e.g., it must not poll until a device is ready.
	// Returns false if the LogHandler should return to its caller without accessing the hardware again.
	template<typename F>
	requires std::invocable<F>
	bool access(F f) {
		f();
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
