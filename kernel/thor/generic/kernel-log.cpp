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

	// Protects against concurrent synchronous calls to log handlers.
	// The drain fiber does not take this mutex, see LogPermit.
	constinit ReentrancySafeSpinlock emitMutex;

	// Advanced both by the drain fiber and by synchronous emission (including reentrant contexts).
	constinit std::atomic<uint64_t> emitSeq{0};

	// Number of contexts that are currently emitting logs synchronously.
	constinit std::atomic<unsigned int> syncEmitters{0};

	// Incremented whenever synchronous emission starts.
	// This revokes the LogPermit of the drain fiber.
	constinit std::atomic<uint64_t> syncGeneration{0};

	// Index of the CPU on which the drain fiber is within LogPermit::access() (or -1).
	constinit std::atomic<int> drainAccessCpu{-1};

	// Set while the drain fiber emits a record, i.e., handlers may be in the middle of a line.
	// Cleared by the context that emits synchronously if the drain fiber is interrupted.
	constinit std::atomic<bool> drainMidRecord{false};

	// Keeps the drain fiber from accessing the hardware behind the LogHandlers.
	struct SyncEmissionScope {
		SyncEmissionScope() {
			syncEmitters.fetch_add(1, std::memory_order_relaxed);
			syncGeneration.fetch_add(1, std::memory_order_release);
			// Pairs with the fence in LogPermit::beginDrainAccess_():
			// either the drain fiber observes the new generation or we observe its access.
			std::atomic_thread_fence(std::memory_order_seq_cst);

			// Accesses are short. However, the drain fiber may have been interrupted during an access.
			// Hence, this wait must be bounded; see LogPermit. If we hit the bound, the output of that
			// single access can end up within our output.
			// This counts iterations since the clock may not be usable in this context.
			auto self = getCpuData()->cpuIndex;
			for (size_t i = 0; i < (size_t{1} << 16); ++i) {
				auto cpu = drainAccessCpu.load(std::memory_order_acquire);
				if (cpu == -1 || cpu == self)
					break;
				frg::detail::loophint();
			}
		}

		SyncEmissionScope(const SyncEmissionScope &) = delete;

		~SyncEmissionScope() {
			syncEmitters.fetch_sub(1, std::memory_order_release);
		}

		SyncEmissionScope &operator= (const SyncEmissionScope &) = delete;
	};

	// fn returns whether the record was fully emitted.
	template<typename F>
	requires std::predicate<F, frg::string_view>
	bool dispatchLogFromRing(F fn) {
		auto seq = emitSeq.load(std::memory_order_relaxed);
		char buffer[logLineLength];
		auto [success, recordPtr, nextPtr, actualSize] = retrieveLogRecord(
				seq, buffer, logLineLength);
		if (!success)
			return false;

		if (actualSize < sizeof(LogMetadata))
			panic();
		frg::string_view record{buffer, actualSize};
		if (!fn(record))
			return false;

		// Do a CAS since another context may have emitted more logs in the meantime.
		emitSeq.compare_exchange_strong(
			seq, nextPtr, std::memory_order_relaxed, std::memory_order_relaxed
		);
		return true;
	}

	void emitRecord(LogPermit &permit, frg::string_view record) {
		for (const auto &it : globalLogList)
			it->emit(permit, record);
	}

	bool emitLogFromRing(LogPermit &permit) {
		return dispatchLogFromRing([&] (frg::string_view record) {
			emitRecord(permit, record);
			return true;
		});
	}

	bool emitUrgentLogFromRing() {
		return dispatchLogFromRing([] (frg::string_view record) {
			for (const auto &it : globalLogList)
				it->emitUrgent(record);
			return true;
		});
	}

	void flushLogHandlers(LogPermit &permit) {
		for (const auto &it : globalLogList)
			it->flush(permit);
	}

	void flushUrgentLogHandlers() {
		for (const auto &it : globalLogList)
			it->flushUrgent();
	}

	// Emits all records in the log ring and flushes the LogHandlers.
	// Assumption: !intsAreEnabled().
	void emitLogSynchronously() {
		SyncEmissionScope syncScope;

		// We are emitting all remaining events here anyway (without releasing the lock),
		// so flushing in between records offers little advantages. Simply flush at the end.
		bool reentrant{emitMutex.owner() == getCpuData()};
		if (!reentrant) {
			auto emitLock = frg::guard(&emitMutex);
			LogPermit permit;

			// Terminate the line that we interrupted by emitting an empty record.
			// The interrupted record is still in the log ring and will be emitted again.
			if (drainMidRecord.exchange(false, std::memory_order_relaxed)) {
				LogMetadata md{.severity = Severity::info};
				emitRecord(permit, {reinterpret_cast<const char *>(&md), sizeof(LogMetadata)});
			}

			while (emitLogFromRing(permit))
				;
			flushLogHandlers(permit);
		} else {
			while (emitUrgentLogFromRing())
				;
			flushUrgentLogHandlers();
		}
	}

	// ----------------------------------------------------------------------------------
	// Log draining fiber.
	// ----------------------------------------------------------------------------------

	// Raised whenever new log records are published and after logs were emitted synchronously.
	constinit SelfIntEvent drainEvent;

	// Raised by the drain fiber after each pass over the log ring.
	// Other waiters cannot use drainEvent: its raises coalesce until the drain fiber clears it.
	constinit async::recurring_event drainedEvent;

	// Whether the log drain fiber has started yet.
	constinit std::atomic<bool> drainOnline{false};

	// Set by thor.sync-log. The drain fiber still runs to wake up waitForLog() consumers.
	constinit std::atomic<bool> syncLog{false};

	// Set if the drain fiber needs to flush the LogHandlers even if there are no new records.
	constinit std::atomic<bool> flushPending{false};

	// Whether the current CPU can raise drainEvent.
	bool canWakeDrain() {
		return drainOnline.load(std::memory_order_relaxed)
				&& getCpuData()->cpuState.load(std::memory_order_relaxed) == CpuState::online;
	}

	// Returns false if the log ring is empty or if the permit was revoked.
	bool drainLogFromRing(LogPermit &permit) {
		return dispatchLogFromRing([&] (frg::string_view record) {
			drainMidRecord.store(true, std::memory_order_relaxed);
			emitRecord(permit, record);
			if (!permit.isValid())
				return false;
			drainMidRecord.store(false, std::memory_order_relaxed);
			return true;
		});
	}

	// Emits all records in the log ring and flushes the LogHandlers.
	void drainLog() {
		while (true) {
			// On failure, drainEvent will be raised again once synchronous emission is done.
			auto permit = LogPermit::tryAcquireForDrain();
			if (!permit)
				return;

			// Flush every few records.
			// Without this, the screen may not be updated for extended periods of time
			// while the system is emitting a lot of logs.
			int sinceFlush = 0;
			while (sinceFlush < recordsBeforeFlush && drainLogFromRing(*permit))
				++sinceFlush;

			if (flushPending.exchange(false, std::memory_order_relaxed) || sinceFlush) {
				flushLogHandlers(*permit);
				if (!permit->isValid())
					flushPending.store(true, std::memory_order_relaxed);
			}

			if (sinceFlush < recordsBeforeFlush && permit->isValid())
				return;

			// Wake waitForLog() even if records keep arriving.
			drainedEvent.raise();

			// Wakeups on the current CPU do not cause IPIs. As we may not block for a long time,
			// we have to check for preemption explicitly.
			StatelessIrqLock irqLock;
			localScheduler.get().checkPreemption(ipl::passive);
		}
	}

	void runLogDrain() {
		drainOnline.store(true, std::memory_order_relaxed);

		while(true) {
			KernelFiber::asyncBlockCurrent(drainEvent.wait());

			while (drainEvent.clear()) {
				// With thor.sync-log, postLogRecord() emits all records.
				if (!syncLog.load(std::memory_order_relaxed))
					drainLog();

				drainedEvent.raise();
			}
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

frg::optional<LogPermit> LogPermit::tryAcquireForDrain() {
	// Load the generation first: synchronous emission that starts after this load revokes the permit.
	auto generation = syncGeneration.load(std::memory_order_acquire);
	if (syncEmitters.load(std::memory_order_acquire))
		return frg::null_opt;
	return LogPermit{generation};
}

bool LogPermit::isValid() const {
	return !drainGeneration_ || syncGeneration.load(std::memory_order_acquire) == *drainGeneration_;
}

bool LogPermit::beginDrainAccess_() {
	drainAccessCpu.store(getCpuData()->cpuIndex, std::memory_order_relaxed);
	// Pairs with the fence in SyncEmissionScope.
	std::atomic_thread_fence(std::memory_order_seq_cst);
	if (!isValid()) {
		drainAccessCpu.store(-1, std::memory_order_release);
		return false;
	}
	return true;
}

void LogPermit::endDrainAccess_() {
	// Accesses must be visible before the check whether the permit is still valid.
	// In particular, this flushes write-combining buffers.
	std::atomic_thread_fence(std::memory_order_seq_cst);
	drainAccessCpu.store(-1, std::memory_order_release);
}

void postLogRecord(frg::string_view record, bool expedited) {
	RobustIrqLock irqLock;

	// First, post the record to the log ring.
	{
		bool reentrant{postMutex.owner() == getCpuData()};
		if (!reentrant)
			postMutex.lock();
		frg::scope_exit unlockOnExit{[&] {
			if (!reentrant)
				postMutex.unlock();
		}};

		logRing.enqueue(record.data(), record.size());
	}

	// For expedited logs, we call into log handlers synchronously.
	auto useThreaded = canWakeDrain();
	if (!useThreaded || expedited || syncLog.load(std::memory_order_relaxed))
		emitLogSynchronously();

	// We always wake up the logging thread.
	// Do this last since the drain fiber cannot emit logs during synchronous emission.
	if (useThreaded)
		drainEvent.raise();
}

void emitLogOnPanic() {
	SyncEmissionScope syncScope;
	while(emitUrgentLogFromRing())
		;
	flushUrgentLogHandlers();
}

void flushLogHandler(LogHandler *handler) {
	if (drainOnline.load(std::memory_order_relaxed) && !syncLog.load(std::memory_order_relaxed)) {
		flushPending.store(true, std::memory_order_relaxed);
		wakeLogDrain();
		return;
	}

	{
		StatelessIrqLock irqLock;
		SyncEmissionScope syncScope;
		auto emitLock = frg::guard(&emitMutex);

		LogPermit permit;
		handler->flush(permit);
	}

	// As in postLogRecord(), the drain fiber cannot emit logs during synchronous emission.
	wakeLogDrain();
}

void wakeLogDrain() {
	RobustIrqLock irqLock;
	if (canWakeDrain())
		drainEvent.raise();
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
