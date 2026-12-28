#pragma once

#include <thor-internal/coroutine.hpp>
#include <thor-internal/debug.hpp>
#include <thor-internal/ipl.hpp>
#include <thor-internal/ring-buffer.hpp>

namespace thor {

// Contexts need to obtain a ticket to call into LogHandlers.
// LogHandlers access their hardware through this class.
//
// Tickets are totally ordered. Each ticket is in one of the following states:
// * Pending: the context waits until all prior tickets are expired or revoked.
// * Active: the context may access the hardware. At most one ticket is active at any time.
// * Revoked: a later ticket became active before the context was done.
//   This only happens if the context cannot make progress since it was interrupted (or preempted)
//   by the context of the later ticket, or if it did not make progress for some time.
// * Expired: the context is done.
//
// Contexts that hold tickets on the same CPU must be strictly nested.
struct LogTicket {
	// Obtains a ticket and waits until it is active (or revoked).
	// Precondition: !intsAreEnabled(), except in the log drain fiber.
	//               The fiber is pinned to its CPU. If it is preempted while it holds a ticket, all other
	//               contexts expire their tickets before it can run again, i.e., tickets are still nested.
	LogTicket();

	LogTicket(const LogTicket &) = delete;

	// Expires the ticket.
	~LogTicket();

	LogTicket &operator= (const LogTicket &) = delete;

	// Returns false if the ticket was revoked.
	bool isActive() const;

	// Returns true if contexts of prior tickets may still be within LogHandler functions.
	// In this case, only emitUrgent() and flushUrgent() can be called.
	bool isUrgent() const { return urgent_; }

	// Runs f, which must be a short hardware access, e.g., it must not poll until a device is ready
	// (use pollAccess() for that).
	// The ticket can still be revoked while f is running: by other CPUs if f is delayed for too long,
	// or by NMIs that interrupt f. In this case, this single access can interfere with their output.
	// Returns false if f did not run since the ticket was revoked. This is permanent.
	// Hence, LogHandlers can ignore the return value: the remainder of their output is dropped.
	template<typename F>
	requires std::invocable<F>
	bool access(F f) {
		// IRQ handlers that interrupt us could revoke the ticket after we check it.
		RobustIrqLock irqLock;
		if (!isActive())
			return false;
		noteProgress_();
		f();
		return true;
	}

	// Runs f in separate accesses until it returns true, e.g., until a device is ready.
	// Returns false if the ticket was revoked, see access().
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

private:
	// Not a valid ticket number.
	static constexpr uint64_t noNumber = ~UINT64_C(0);

	// Returns true if we interrupted the context that obtained the given ticket.
	bool interruptedContextOf_(uint64_t number) const;
	void noteProgress_();

	// Contexts that interrupt us can observe the ticket before it has a number.
	std::atomic<uint64_t> number_{noNumber};
	// Ticket of the context that we interrupted (if any).
	LogTicket *outer_;
	bool urgent_;
};

void postLogRecord(frg::string_view record, bool expedited);
// Once the log drain fiber is running, this returns before the handler is flushed.
void flushLogHandler(LogHandler *handler);
// Emits the records that remain in the log ring.
// This is called on panic after other CPUs were halted (potentially while they held LogTickets).
void emitLogOnPanic();
coroutine<void> waitForLog(uint64_t deqPtr);
frg::tuple<bool, uint64_t, uint64_t, size_t> retrieveLogRecord(uint64_t deqPtr, void *data, size_t maxSize);

LogRingBuffer *getGlobalKmsgRing();

} // namespace thor
