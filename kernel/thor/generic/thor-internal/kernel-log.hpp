#pragma once

#include <thor-internal/coroutine.hpp>
#include <thor-internal/debug.hpp>
#include <thor-internal/ipl.hpp>
#include <thor-internal/ring-buffer.hpp>

namespace thor {

// LogHandlers access their hardware through this class.
//
// Logs are either emitted by the log drain fiber or synchronously (e.g., urgent logs).
// Synchronous emission must not wait until the drain fiber is done: the drain fiber runs with IRQs
// enabled, so it may be interrupted by an IRQ handler that spins on a lock that the context
// that emits synchronously holds. Instead, synchronous emission revokes the permit of the
// drain fiber, which later emits the interrupted record again.
struct LogPermit {
	// Permit for synchronous emission. This is never revoked.
	// Precondition: !intsAreEnabled().
	LogPermit() = default;

	// Permit for the drain fiber. Fails while logs are being emitted synchronously.
	static frg::optional<LogPermit> tryAcquireForDrain();

	// Returns false if the permit was revoked.
	bool isValid() const;

	// Runs f, which must be a short hardware access, e.g., it must not poll until a device is ready.
	// Returns false if the permit was revoked (either before or while f ran).
	// In this case, the LogHandler should return to its caller.
	template<typename F>
	requires std::invocable<F>
	bool access(F f) {
		if (!drainGeneration_) {
			f();
			return true;
		}

		// Disabling scheduling makes this a read side that suspendKernelDevice() waits for.
		ScheduleGuard scheduleGuard;
		if (!beginDrainAccess_())
			return false;
		f();
		endDrainAccess_();
		return isValid();
	}

private:
	explicit LogPermit(uint64_t drainGeneration)
	: drainGeneration_{drainGeneration} { }

	bool beginDrainAccess_();
	void endDrainAccess_();

	// Only set for permits of the drain fiber.
	frg::optional<uint64_t> drainGeneration_;
};

void postLogRecord(frg::string_view record, bool expedited);
void flushLogHandler(LogHandler *handler);
// Wakes up the log drain fiber (if it is running already).
// Precondition: the current CPU is online.
void wakeLogDrain();
// Emits the records that remain in the log ring.
// This is called on panic after other CPUs were halted (potentially while they held the
// logging mutexes), hence it does not take locks.
void emitLogOnPanic();
coroutine<void> waitForLog(uint64_t deqPtr);
frg::tuple<bool, uint64_t, uint64_t, size_t> retrieveLogRecord(uint64_t deqPtr, void *data, size_t maxSize);

LogRingBuffer *getGlobalKmsgRing();

} // namespace thor
