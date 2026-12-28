#include <frg/cmdline.hpp>
#include <frg/scope_exit.hpp>
#include <frg/string.hpp>
#include <frg/small_vector.hpp>
#include <thor-internal/fiber.hpp>
#include <thor-internal/int-call.hpp>
#include <thor-internal/kernel-io.hpp>
#include <thor-internal/kernel-log.hpp>
#include <thor-internal/main.hpp>
#include <thor-internal/reentrancy.hpp>
#include <thor-internal/schedule.hpp>
#include <thor-internal/timer.hpp>

namespace thor {

namespace {
	constexpr int recordsBeforeFlush = 16;

	// ----------------------------------------------------------------------------------
	// General log ring infrastructure.
	// ----------------------------------------------------------------------------------

	// Protects pushes to the logRing.
	constinit ReentrancySafeSpinlock postMutex;

	constinit ReentrantRecordRing logRing;

	// ----------------------------------------------------------------------------------
	// emit() logic.
	// Logs are first posted to the logRing and then emitted to LogHandlers
	// via emit() or emitUrgent().
	// Calls into LogHandlers happen either in the drain fiber (see below)
	// or, for expedited logs, in postLogRecord().
	// ----------------------------------------------------------------------------------

	// Advanced by the context that holds the active LogTicket, but contexts whose ticket was revoked
	// can race with this.
	constinit std::atomic<uint64_t> emitSeq{0};

	// Set while a record is emitted, i.e., while LogHandlers may be in the middle of a line.
	constinit std::atomic<bool> midRecord{false};

	// The variables below determine the states of all LogTickets.
	// A ticket is pending if its number is above servingTicket and active if its number is equal to
	// servingTicket. Otherwise, it is revoked or expired.

	constinit std::atomic<uint64_t> nextTicket{0};
	constinit std::atomic<uint64_t> servingTicket{0};
	constinit std::atomic<uint64_t> numExpiredTickets{0};

	// Incremented whenever the context that holds the active ticket accesses hardware.
	constinit std::atomic<uint64_t> ticketProgress{0};

	// Detects whether the context that holds the active ticket is stuck.
	struct StallDetector {
		// This must be long enough for a single access.
		// Longer delays are possible (e.g., if the drain fiber or the entire CPU is preempted).
		// However, waiting for them is not always an option: an IRQ handler that interrupted the
		// drain fiber may spin on a lock that we hold.
		static constexpr uint64_t maxNanos = 10'000'000;
		// Used if there is no clock (yet).
		static constexpr uint64_t maxSpins = UINT64_C(1) << 20;

		bool check(uint64_t serving) {
			auto progress = ticketProgress.load(std::memory_order_relaxed);
			auto now = haveClock_ ? getClockNanos() : spins_++;
			if (serving != serving_ || progress != progress_) {
				serving_ = serving;
				progress_ = progress;
				since_ = now;
				return false;
			}
			return now - since_ >= (haveClock_ ? maxNanos : maxSpins);
		}

	private:
		// CPUs calibrate their clocks before they are online.
		bool haveClock_{getCpuData()->cpuState.load(std::memory_order_relaxed) == CpuState::online
				&& haveTimer()};
		uint64_t spins_{0};
		uint64_t serving_{~UINT64_C(0)};
		uint64_t progress_{0};
		uint64_t since_{0};
	};

	// Returns false if there are no records or if the ticket was revoked.
	bool emitLogFromRing(LogTicket &ticket) {
		if (!ticket.isActive())
			return false;

		// If the ticket is revoked, we can observe the emitSeq of a later ticket. Pairs with the CAS below
		// such that we also observe a head of the log ring that is not before emitSeq.
		auto seq = emitSeq.load(std::memory_order_acquire);
		char buffer[logLineLength];
		auto [success, recordPtr, nextPtr, actualSize] = retrieveLogRecord(
				seq, buffer, logLineLength);
		if (!success)
			return false;

		if (actualSize < sizeof(LogMetadata))
			panic();
		// Scheduling may be enabled here but this is fine since LogHandlers are never destroyed.
		auto dispatch = [&] (frg::string_view record) {
			for (const auto &it : globalLogList) {
				if (ticket.isUrgent())
					it->emitUrgent(ticket, record);
				else
					it->emit(ticket, record);
			}
		};

		// Terminate the line of a context whose ticket was revoked by emitting an empty record.
		if (midRecord.exchange(true, std::memory_order_relaxed)) {
			LogMetadata md{.severity = Severity::info};
			dispatch({reinterpret_cast<const char *>(&md), sizeof(LogMetadata)});
		}
		dispatch({buffer, actualSize});

		// The LogHandlers may have dropped (parts of) the record, so it must be emitted again.
		if (!ticket.isActive())
			return false;
		midRecord.store(false, std::memory_order_relaxed);

		// Do a CAS since the ticket may be revoked at this point,
		// i.e., another context may have emitted more logs in the meantime.
		emitSeq.compare_exchange_strong(
			seq, nextPtr, std::memory_order_release, std::memory_order_relaxed
		);
		return true;
	}

	// Returns false if the ticket was revoked, i.e., if the LogHandlers must be flushed again.
	bool flushLogHandlers(LogTicket &ticket) {
		if (!ticket.isActive())
			return false;
		for (const auto &it : globalLogList) {
			if (ticket.isUrgent())
				it->flushUrgent(ticket);
			else
				it->flush(ticket);
		}
		return ticket.isActive();
	}

	// Emits all records before target and flushes the LogHandlers.
	// Assumption: !intsAreEnabled().
	void emitLogUntil(uint64_t target) {
		while (true) {
			LogTicket ticket;

			// We are emitting all events up to target anyway (without releasing the ticket),
			// so flushing in between records offers little advantages. Simply flush at the end.
			while (emitSeq.load(std::memory_order_relaxed) < target) {
				if (!emitLogFromRing(ticket))
					break;
			}
			if (flushLogHandlers(ticket))
				break;
		}
	}

	// ----------------------------------------------------------------------------------
	// Log draining fiber.
	// ----------------------------------------------------------------------------------

	// Raised whenever new log records are published.
	constinit SelfIntEvent drainEvent;

	// Raised by the drain fiber after each pass over the log ring.
	// Other waiters cannot use drainEvent: its raises coalesce until the drain fiber clears it.
	constinit async::recurring_event drainedEvent;

	// Whether the log drain fiber has started yet.
	constinit std::atomic<bool> drainOnline{false};

	// Set by thor.sync-log. The drain fiber still runs to wake up waitForLog() consumers.
	constinit std::atomic<bool> syncLog{false};

	// Set if the drain fiber must flush the LogHandlers even if there are no new records.
	constinit std::atomic<bool> flushRequested{false};

	// Returns true if the current CPU can raise drainEvent.
	// Assumption: !intsAreEnabled().
	bool canWakeDrain() {
		return drainOnline.load(std::memory_order_relaxed)
				&& getCpuData()->cpuState.load(std::memory_order_relaxed) == CpuState::online;
	}

	void runLogDrain() {
		drainOnline.store(true, std::memory_order_relaxed);

		while(true) {
			KernelFiber::asyncBlockCurrent(drainEvent.wait());

			int sinceFlush = 0;
			bool mustWake = false;
			while(true) {
				// Wake waitForLog() even if records keep arriving, but not while holding a ticket.
				if (mustWake) {
					drainedEvent.raise();
					mustWake = false;

					// drainedEvent.raise() can resume waitForLog() consumers on this CPU, which does not
					// send an IPI. We may not block for a long time, so check for preemption explicitly.
					StatelessIrqLock irqLock;
					localScheduler.get().checkPreemption(ipl::passive);
				}

				LogTicket ticket;

				if (emitLogFromRing(ticket)) {
					// Flush every few records.
					// Without this, the screen may not be updated for extended periods of time
					// while the system is emitting a lot of logs.
					++sinceFlush;
					if (sinceFlush >= recordsBeforeFlush) {
						if (flushLogHandlers(ticket))
							sinceFlush = 0;
						mustWake = true;
					}
					continue;
				} else {
					// Handle this like a new record, i.e., the request stays pending if our ticket is revoked.
					if (flushRequested.exchange(false, std::memory_order_acquire))
						++sinceFlush;

					// Flush before we sleep again in the even above.
					if (sinceFlush && flushLogHandlers(ticket))
						sinceFlush = 0;
					mustWake = true;
				}

				// Contexts that revoke our ticket do not necessarily emit all remaining records.
				if (!ticket.isActive())
					continue;

				if (!drainEvent.clear())
					break;
			}

			drainedEvent.raise();
		}
	}

	initgraph::Task initLogDrainTask{&globalInitEngine, "generic.init-log-drain",
		initgraph::Requires{getFibersAvailableStage()},
		[] {
			bool wantSyncLog = false;
			frg::array args = {
				frg::option{"thor.sync-log", frg::store_true(wantSyncLog)},
			};
			frg::parse_arguments(getKernelCmdline(), args);
			if(wantSyncLog) {
				infoLogger() << "thor: Synchronous logging is enabled" << frg::endlog;
				syncLog.store(true, std::memory_order_relaxed);
			}

			KernelFiber::run([] {
				runLogDrain();
			});
		}
	};
} // anonymous namespace

LogTicket::LogTicket() {
	auto cpuData = getCpuData();
	outer_ = cpuData->logTicket.load(std::memory_order_relaxed);
	// Contexts that interrupt us can only access the ticket after it is initialized.
	std::atomic_signal_fence(std::memory_order_release);
	cpuData->logTicket.store(this, std::memory_order_relaxed);
	std::atomic_signal_fence(std::memory_order_seq_cst);

	auto number = nextTicket.fetch_add(1, std::memory_order_acq_rel);
	number_.store(number, std::memory_order_relaxed);

	StallDetector stallDetector;
	uint64_t serving;
	while ((serving = servingTicket.load(std::memory_order_acquire)) < number) {
		if (interruptedContextOf_(serving) || stallDetector.check(serving)) {
			// This revokes all prior tickets that are not expired yet.
			servingTicket.compare_exchange_strong(
				serving, number, std::memory_order_acq_rel, std::memory_order_relaxed
			);
			continue;
		}
		frg::detail::loophint();
	}

	// Note that numExpiredTickets can also count later tickets. However, those only expire after our own
	// ticket is revoked. Hence, isActive() must be checked *after* loading numExpiredTickets.
	urgent_ = numExpiredTickets.load(std::memory_order_acquire) != number || !isActive();
}

LogTicket::~LogTicket() {
	auto cpuData = getCpuData();
	auto number = number_.load(std::memory_order_relaxed);

	// Expire the ticket *before* the next ticket becomes active,
	// otherwise the context of the next ticket would needlessly emit urgent logs.
	numExpiredTickets.fetch_add(1, std::memory_order_release);
	// This fails if the ticket was revoked.
	auto serving = number;
	servingTicket.compare_exchange_strong(
		serving, number + 1, std::memory_order_release, std::memory_order_relaxed
	);

	// Contexts that interrupt us must see the ticket until the next ticket is active.
	std::atomic_signal_fence(std::memory_order_seq_cst);
	cpuData->logTicket.store(outer_, std::memory_order_relaxed);
}

bool LogTicket::isActive() const {
	return servingTicket.load(std::memory_order_acquire) == number_.load(std::memory_order_relaxed);
}

bool LogTicket::interruptedContextOf_(uint64_t number) const {
	for (auto ticket = outer_; ticket; ticket = ticket->outer_) {
		if (ticket->number_.load(std::memory_order_relaxed) == number)
			return true;
	}
	return false;
}

void LogTicket::noteProgress_() {
	ticketProgress.fetch_add(1, std::memory_order_relaxed);
}

void postLogRecord(frg::string_view record, bool expedited) {
	RobustIrqLock irqLock;

	// First, post the record to the log ring.
	uint64_t target;
	{
		bool reentrant{postMutex.owner() == getCpuData()};
		if (!reentrant)
			postMutex.lock();
		frg::scope_exit unlockOnExit{[&] {
			if (!reentrant)
				postMutex.unlock();
		}};

		logRing.enqueue(record.data(), record.size());
		target = logRing.peekHeadPtr();
	}

	// We always wake up the logging thread.
	auto useThreaded = canWakeDrain();
	if (useThreaded)
		drainEvent.raise();

	// For expedited logs, we call into log handlers synchronously.
	if (!useThreaded || expedited || syncLog.load(std::memory_order_relaxed))
		emitLogUntil(target);
}

void emitLogOnPanic() {
	emitLogUntil(logRing.peekHeadPtr());
}

void flushLogHandler(LogHandler *handler) {
	StatelessIrqLock irqLock;

	// Flushing is slow, so prefer the drain fiber since it runs with IRQs enabled.
	if (canWakeDrain()) {
		flushRequested.store(true, std::memory_order_release);
		drainEvent.raise();
		return;
	}

	while (true) {
		LogTicket ticket;
		if (ticket.isUrgent())
			handler->flushUrgent(ticket);
		else
			handler->flush(ticket);
		if (ticket.isActive())
			break;
	}
}

coroutine<void> waitForLog(uint64_t deqPtr) {
	// TODO: Log records that are posted after a drain pass may become available earlier
	//       to consumers of the asynchronous waitForLog() / retrieveLogRecord() API
	//       than for synchronous LogHandlers.
	//       We could wait for emitSeq to avoid making logs beyond emitSeq available.
	co_await drainedEvent.async_wait_if([=] () -> bool {
		return logRing.peekHeadPtr() == deqPtr;
	});
}

frg::tuple<bool, uint64_t, uint64_t, size_t> retrieveLogRecord(uint64_t deqPtr, void *data, size_t maxSize) {
	return logRing.dequeueAt(deqPtr, data, maxSize);
}

//-----------------------------------------------------------------------------
// Kmsg implementation.
//-----------------------------------------------------------------------------

namespace {
	frg::manual_box<LogRingBuffer> globalKmsgRing;

	struct KmsgLogHandlerContext {
		uint64_t kmsgSeq_ = 0;
		int state_ = 0;

		frg::small_vector<char, logLineLength + 1, KernelAlloc> buffer_{*kernelAlloc};
	};

	void printChar(KmsgLogHandlerContext *ctx, char c) {
		auto emit = [&](const char c) {
			ctx->buffer_.push_back(c);

			if(c == '\n') {
				ctx->buffer_.push_back(0);
				getGlobalKmsgRing()->enqueue(ctx->buffer_.data(), ctx->buffer_.size());
				ctx->buffer_.resize(0);
			}
		};

		if(!ctx->state_) {
			if(c == '\x1B') {
				ctx->state_ = 1;
			} else {
				emit(c);
			}
		} else if(ctx->state_ == 1) {
			if(c == '[')
				ctx->state_ = 2;
			else {
				emit(c);
				ctx->state_ = 0;
			}
		} else if(ctx->state_ == 2) {
			if(c >= '0' && c <= '?') {
				// ignore them
			} else if(c >= ' ' && c <= '/') {
				ctx->state_ = 3;
			} else if(c >= '@' && c <= '~') {
				ctx->state_ = 0;
			} else {
				emit(c);
				ctx->state_ = 0;
			}
		} else if(ctx->state_ == 3) {
			if(c >= ' ' && c <= '/') {
				// ignore them
			} else if(c >= '@' && c <= '~') {
				ctx->state_ = 0;
			} else {
				emit(c);
				ctx->state_ = 0;
			}
		} else {
			assert(!"invalid state reached!");
			emit(c);
			ctx->state_ = 0;
		}
	}

	void setPriority(KmsgLogHandlerContext *ctx, Severity prio) {
		assert(ctx->buffer_.empty());
		auto now = getClockNanos() / 1000;
		frg::output_to(ctx->buffer_) << frg::fmt("{},{},{};", uint8_t(prio), ctx->kmsgSeq_++, now);
	}

	void translateRecord(KmsgLogHandlerContext *ctx, frg::string_view record) {
		auto [md, msg] = destructureLogRecord(record);
		setPriority(ctx, md.severity);
		for (size_t i = 0; i < msg.size(); ++i)
			printChar(ctx, msg[i]);
		printChar(ctx, '\n');
	}

	coroutine<void> dumpLogToKmsg() {
		char buffer[logLineLength];
		uint64_t deqPtr = 0;
		KmsgLogHandlerContext ctx;
		while (true) {
			auto [success, recordPtr, nextPtr, actualSize] = retrieveLogRecord(
					deqPtr, buffer, logLineLength);
			if (!success) {
				co_await waitForLog(deqPtr);
				continue;
			}

			frg::string_view record{buffer, actualSize};
			translateRecord(&ctx, record);

			deqPtr = nextPtr;
		}
	}

	initgraph::Task initKmsg{&globalInitEngine, "generic.init-kmsg",
		initgraph::Requires{getFibersAvailableStage(),
			getIoChannelsDiscoveredStage(), getTaskingAvailableStage()},
		[] {
			// Initialize globalKmsgRing and related functionality.
			void *kmsgMemory = kernelAlloc->allocate(1 << 20);
			globalKmsgRing.initialize(reinterpret_cast<uintptr_t>(kmsgMemory), 1 << 20);

			spawnOnWorkQueue(*kernelAlloc, WorkQueue::generalQueue().lock(), dumpLogToKmsg());

			// Expose globalKmsgRing as I/O channel.
			spawnOnWorkQueue(*kernelAlloc, WorkQueue::generalQueue().lock(),
					dumpRingToChannel(globalKmsgRing.get(), "kernel-log", 2048));
		}
	};
} // namespace


LogRingBuffer *getGlobalKmsgRing() {
	return globalKmsgRing.get();
}

} // namespace thor
