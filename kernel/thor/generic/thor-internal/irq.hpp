#pragma once

#include <atomic>
#include <concepts>
#include <expected>

#include <async/recurring-event.hpp>
#include <frg/expected.hpp>
#include <frg/functional.hpp>
#include <frg/list.hpp>
#include <frg/string.hpp>
#include <smarter.hpp>
#include <thor-internal/coroutine.hpp>
#include <thor-internal/error.hpp>
#include <thor-internal/kernel-heap.hpp>
#include <thor-internal/kernlet.hpp>
#include <thor-internal/rcu.hpp>
#include <thor-internal/rcu-base.hpp>
#include <thor-internal/work-queue.hpp>

namespace thor {

struct IrqObject;

struct AwaitIrqNode {
	friend struct IrqObject;

	void setup(Worklet *awaited, IrqObject *irq, async::cancellation_token ct, WorkQueue *wq) {
		awaited_ = awaited;
		ct_ = ct;
		irq_ = irq;
		wq_ = wq;
	}

	Error error() { return error_; }
	uint64_t sequence() { return sequence_; }

	bool wasCancelled() const { return wasCancelled_; }
	void cancel();

private:
	Worklet *awaited_;
	async::cancellation_token ct_;

	IrqObject *irq_;
	WorkQueue *wq_;
	bool wasCancelled_ = false;
	async::cancellation_observer<frg::bound_mem_fn<&AwaitIrqNode::cancel>> cancelCb_{this};
	async::cancellation_token cancelToken_;

	Error error_;
	uint64_t sequence_;

	frg::default_list_hook<AwaitIrqNode> _queueNode;
};

// ----------------------------------------------------------------------------

struct IrqPin;
struct MsiPin;
struct SoftwareIrqPin;

// null is used for interrupt controllers that do not implement configurable trigger modes.
enum class TriggerMode {
	null,
	edge,
	level
};

// null is used for interrupt controllers that do not implement configurable polarities.
enum class Polarity {
	null,
	high,
	low
};

struct IrqConfiguration {
	bool compatible(IrqConfiguration other) {
		return trigger == other.trigger
				&& polarity == other.polarity;
	}

	TriggerMode trigger = TriggerMode::null;
	Polarity polarity = Polarity::null;
};

// ----------------------------------------------------------------------------

enum class IrqStatus {
	standBy,
	indefinite,
	acked,
	nacked
};

struct IrqSink {
	friend struct IrqPin;

	IrqSink(frg::string<KernelAlloc> name);

	const frg::string<KernelAlloc> &name() {
		return _name;
	}

	// This method is called with sinkMutex() held.
	virtual IrqStatus raise() = 0;

	virtual void dumpHardwareState();

	// TODO: This needs to be thread-safe.
	IrqPin *getPin();

	frg::default_list_hook<IrqSink> hook;

protected:
	frg::ticket_spinlock *sinkMutex() {
		return &_mutex;
	}

	// Protected by the pin->_mutex and sinkMutex().
	uint64_t currentSequence() {
		return _currentSequence;
	}

	~IrqSink();

private:
	frg::string<KernelAlloc> _name;

	smarter::shared_ptr<IrqPin> _pin;

	// Must be protected against IRQs.
	frg::ticket_spinlock _mutex;

	// The following fields are protected by pin->_mutex and _mutex.
private:
	uint64_t _currentSequence;
	IrqStatus _status = IrqStatus::standBy;
};

using IrqStrategy = uint32_t;

namespace irq_strategy {

// The line can be masked in hardware: mask()/unmask() are implemented. Guards every mask() call
// and gates the buffer/nack-stall machinery (a line that cannot be held off must not be stalled).
constexpr IrqStrategy maskable = IrqStrategy{1} << 0;
// Mask the interrupt while its being serviced.
constexpr IrqStrategy maskInService = IrqStrategy{1} << 1;
// Do not drive the hardware mask while the line is in service: the controller suppresses the
// in-service IRQ itself (e.g. the PLIC does not re-raise a claimed source until it is completed),
// and masking a claimed source would drop its completion. Out of service _maskState drives the
// mask normally, so unlike !maskable the line can still be masked (e.g. manually).
constexpr IrqStrategy suppressMaskInService = IrqStrategy{1} << 2;
// Whether endOfInterrupt() should be called.
constexpr IrqStrategy endOfInterrupt = IrqStrategy{1} << 8;
// Whether endOfService() should be called.
constexpr IrqStrategy endOfService = IrqStrategy{1} << 9;

} // namespace irq_strategy

// Represents a (not necessarily physical) "pin" of an interrupt controller.
// This class handles the IRQ configuration and acknowledgement.
struct IrqPin : RcuProtected {
private:
	static constexpr int maskedForService = 1;
	static constexpr int maskedWhileBuffered = 2;
	static constexpr int maskedForNack = 4;

public:
	static void attachSink(smarter::shared_ptr<IrqPin> pin, IrqSink *sink);
	static void detachSink(IrqSink *sink);
	static Error ackSink(IrqSink *sink, uint64_t sequence);
	static Error nackSink(IrqSink *sink, uint64_t sequence);
	static Error kickSink(IrqSink *sink, bool wantClear);

public:
	IrqPin(frg::string<KernelAlloc> name);

	IrqPin(const IrqPin &) = delete;

	IrqPin &operator= (const IrqPin &) = delete;

	const frg::string<KernelAlloc> &name() const {
		return _name;
	}
	uint32_t hash() const {
		return _hash;
	}

	std::expected<void, Error> configure(IrqConfiguration cfg);

	// This function is called from handleIrq().
	void raise();

	// Set by createIrqPin().
	smarter::borrowed_ptr<IrqPin> selfPtr;

private:
	void _acknowledge();
	void _nack();
	void _kick(bool doClear);
	void _dispatch();

public:
	void warnIfPending();

	virtual void dumpHardwareState();

	// Non-null iff this pin is message-signaled.
	virtual MsiPin *asMsiPin() { return nullptr; }

	// Non-null iff this pin is raised by software.
	virtual SoftwareIrqPin *asSoftwarePin() { return nullptr; }

protected:
	virtual std::expected<IrqStrategy, Error> program(TriggerMode mode, Polarity polarity) = 0;

	virtual void mask() = 0;
	virtual void unmask() = 0;

	// Sends an end-of-interrupt signal to the interrupt controller.
	virtual void endOfInterrupt();
	// Called when an interrupt exits service (i.e., when it is acked).
	virtual void endOfService();

	~IrqPin() = default;

private:
	void _doService();
	void _updateMask();
	// Whether the line should be masked in hardware (may differ from _maskState while in service).
	bool _hwMaskRequested();

	frg::string<KernelAlloc> _name;
	// Hash of the IRQ name. Mostly useful when extracting entropy from IRQs.
	uint32_t _hash;

	// Must be protected against IRQs.
	frg::ticket_spinlock _mutex;

	IrqConfiguration _activeCfg;
	bool _configured = false;

	IrqStrategy _strategy;

	bool _inService;
	// Whether we should immediately re-raise an IRQ if it goes out of service.
	// This is used by edge triggered IRQs to "buffer" (at most one) edge.
	bool _raiseBuffered = false;
	// _dispatchAcks and _dispatchKicks determine how _dispatch() clears the IRQ.
	bool _dispatchAcks = false;
	bool _dispatchKicks = false;
	unsigned int _dueSinks;
	int _maskState;
	unsigned int _maskedRaiseCtr = 0;

	// Timestamp of the last acknowledge() operation.
	// Relative to currentNanos().
	uint64_t _raiseClock;

	bool _warnedAfterPending;

	// Unstall logic to unmask an IRQ periodically after NACK.
	int _unstallExponent = 0;
	async::recurring_event _unstallEvent;

	// TODO: This list should change rarely. Use a RCU list.
	frg::intrusive_list<
		IrqSink,
		frg::locate_member<
			IrqSink,
			frg::default_list_hook<IrqSink>,
			&IrqSink::hook
		>
	> _sinkList;
};

struct MsiPin : IrqPin {
	MsiPin(frg::string<KernelAlloc> name)
	: IrqPin{std::move(name)} { }

	MsiPin *asMsiPin() override { return this; }

	virtual uint64_t getMessageAddress() = 0;
	virtual uint32_t getMessageData() = 0;

protected:
	~MsiPin() = default;
};

// Pin of an interrupt controller that is driven by userspace (e.g., a GPIO controller).
// The driver of the controller raises the pin and waits until the pin leaves service,
// e.g., to unmask a level-triggered line.
struct SoftwareIrqPin final : IrqPin {
private:
	struct CtorToken {};

public:
	static std::expected<smarter::shared_ptr<SoftwareIrqPin>, Error> create(
			frg::string<KernelAlloc> name);

	SoftwareIrqPin(CtorToken, frg::string<KernelAlloc> name)
	: IrqPin{std::move(name)} { }

	SoftwareIrqPin *asSoftwarePin() override { return this; }

	void raiseBySoftware();

	// Completes with the number of times that the pin left service once it exceeds the given one.
	coroutine<frg::expected<Error, uint64_t>> awaitEndOfService(uint64_t sequence,
			async::cancellation_token cancelToken);

protected:
	std::expected<IrqStrategy, Error> program(TriggerMode mode, Polarity polarity) override;

	void mask() override { }
	void unmask() override { }

	void endOfService() override;

private:
	std::atomic<uint64_t> serviceSequence_{0};
	async::recurring_event serviceEvent_;
};

// Allocates an IrqPin and sets up its self-pointer.
template<typename Pin, typename... Args>
requires std::derived_from<Pin, IrqPin>
smarter::shared_ptr<Pin> createIrqPin(Args &&... args) {
	auto pin = allocate_rcu_shared<Pin>(*kernelAlloc, std::forward<Args>(args)...);
	pin->selfPtr = pin;
	return pin;
}

// ----------------------------------------------------------------------------

// This class implements the user-visible part of IRQ handling.
struct IrqObject : IrqSink, RcuProtected {
	friend AwaitIrqNode;

	void finalizeBeforeRcu();

	void automate(smarter::shared_ptr<BoundKernlet> kernlet);

	IrqStatus raise() override;

	void submitAwait(AwaitIrqNode *node, uint64_t sequence);

	// ----------------------------------------------------------------------------------
	// awaitIrq() and its boilerplate.
	// ----------------------------------------------------------------------------------

	template<typename Receiver>
	struct AwaitIrqOperation : AwaitIrqNode {
		AwaitIrqOperation(IrqObject *object, uint64_t sequence, WorkQueue *wq, Receiver r)
		: object_{object}, sequence_{sequence}, wq_{wq}, r_{std::move(r)} { }

		void start() {
			worklet_.setup([] (Worklet *base) {
				auto self = frg::container_of(base, &AwaitIrqOperation::worklet_);
				if(self->error() != Error::success) {
					async::execution::set_value(self->r_, self->error());
				}else{
					async::execution::set_value(self->r_, self->sequence());
				}
			});
			setup(&worklet_, object_, {}, wq_);
			object_->submitAwait(this, sequence_);
		}

	private:
		IrqObject *object_;
		uint64_t sequence_;
		WorkQueue *wq_;
		Receiver r_;
		Worklet worklet_;
	};

	struct AwaitIrqSender {
		using value_type = frg::expected<Error, uint64_t>;

		template<typename Receiver>
		friend AwaitIrqOperation<Receiver> connect(AwaitIrqSender s, Receiver r) {
			return {s.object, s.sequence, s.wq, std::move(r)};
		}

		friend async::sender_awaiter<AwaitIrqSender, frg::expected<Error, uint64_t>>
		operator co_await (AwaitIrqSender s) {
			return {s};
		}

		IrqObject *object;
		uint64_t sequence;
		WorkQueue *wq;
	};

	AwaitIrqSender awaitIrq(uint64_t sequence, WorkQueue *wq) {
		return {this, sequence, wq};
	}

private:
	smarter::shared_ptr<BoundKernlet> _automationKernlet;

	// Protected by the sinkMutex.
	frg::intrusive_list<
		AwaitIrqNode,
		frg::locate_member<
			AwaitIrqNode,
			frg::default_list_hook<AwaitIrqNode>,
			&AwaitIrqNode::_queueNode
		>
	> _waitQueue;

protected:
	IrqObject(frg::string<KernelAlloc> name);

	~IrqObject() = default;
};
static_assert(HasFinalizeBeforeRcu<IrqObject>);

struct GenericIrqObject final : IrqObject {
private:
	struct CtorToken {};

public:
	static std::expected<smarter::shared_ptr<GenericIrqObject>, Error> create(
			frg::string<KernelAlloc> name);

	GenericIrqObject(CtorToken, frg::string<KernelAlloc> name)
	: IrqObject{name} { }
};

} // namespace thor
