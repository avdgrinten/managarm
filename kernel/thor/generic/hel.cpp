#include <expected>
#include <span>
#include <string.h>
#include <cstddef>

#include <async/algorithm.hpp>
#include <async/cancellation.hpp>
#include <frg/container_of.hpp>
#include <frg/formatting.hpp>
#include <frg/dyn_array.hpp>
#include <frg/safe_int.hpp>
#include <frg/small_vector.hpp>
#include <thor-internal/cancel.hpp>
#include <thor-internal/event.hpp>
#include <thor-internal/coroutine.hpp>
#include <thor-internal/hierarchy.hpp>
#include <thor-internal/io.hpp>
#include <thor-internal/iommu.hpp>
#include <thor-internal/ipc-queue.hpp>
#ifdef THOR_HAS_KCOV
#include <thor-internal/kcov.hpp>
#endif
#include <thor-internal/irq.hpp>
#include <thor-internal/kernlet.hpp>
#include <thor-internal/load-balancing.hpp>
#include <thor-internal/physical.hpp>
#include <thor-internal/random.hpp>
#include <thor-internal/stream.hpp>
#include <thor-internal/thread.hpp>
#include <thor-internal/timer.hpp>
#include <thor-internal/user-clock.hpp>
#include <thor-internal/acpi/acpi.hpp>
#ifdef THOR_HAS_DTB_SUPPORT
#include <thor-internal/dtb/dtb.hpp>
#endif
#ifdef __x86_64__
#include <thor-internal/arch/virtualization.hpp>
#include <thor-internal/arch/debug.hpp>
#include <thor-internal/arch/ept.hpp>
#include <thor-internal/arch/vmx.hpp>
#include <thor-internal/arch/npt.hpp>
#include <thor-internal/arch/svm.hpp>
#include <thor-internal/arch/pic.hpp>
#endif
#if defined(__riscv) && __riscv_xlen == 64
#include <thor-internal/arch/hypervisor.hpp>
#endif
#include <hel.h>

using namespace thor;


extern "C" int doCopyFromUser(void *dest, const void *src, size_t size);
extern "C" int doCopyToUser(void *dest, const void *src, size_t size);

[[nodiscard]] bool readUserMemory(void *kernelPtr, const void *userPtr, size_t size) {
	uintptr_t limit;
	if(!(frg::safe_int{reinterpret_cast<uintptr_t>(userPtr)} + frg::safe_int{size}).into(limit))
		return false;
	if(inHigherHalf(limit))
		return false;
	enableUserAccess();
	int e = doCopyFromUser(kernelPtr, userPtr, size);
	disableUserAccess();
	return !e;
}

[[nodiscard]] bool writeUserMemory(void *userPtr, const void *kernelPtr, size_t size) {
	uintptr_t limit;
	if(!(frg::safe_int{reinterpret_cast<uintptr_t>(userPtr)} + frg::safe_int{size}).into(limit))
		return false;
	if(inHigherHalf(limit))
		return false;
	enableUserAccess();
	int e = doCopyToUser(userPtr, kernelPtr, size);
	disableUserAccess();
	return !e;
}

template<typename T>
[[nodiscard]] bool readUserObject(const T *pointer, T &object) {
	return readUserMemory(static_cast<void *>(&object), static_cast<const void *>(pointer), sizeof(T));
}

template<typename T>
[[nodiscard]] bool writeUserObject(T *pointer, T object) {
	return writeUserMemory(pointer, &object, sizeof(T));
}

template<typename T>
[[nodiscard]] bool readUserArray(const T *pointer, T *array, size_t count) {
	size_t size;
	if(!(frg::safe_int{sizeof(T)} * frg::safe_int{count}).into(size))
		return false;
	return readUserMemory(array, pointer, size);
}

template<typename T>
[[nodiscard]] bool writeUserArray(T *pointer, const T *array, size_t count) {
	size_t size;
	if(!(frg::safe_int{sizeof(T)} * frg::safe_int{count}).into(size))
		return false;
	return writeUserMemory(pointer, array, size);
}

size_t ipcSourceSize(size_t size) {
	return (size + 7) & ~size_t(7);
}

HelError translateError(Error error) {
	switch(error) {
	case Error::success: return kHelErrNone;
	case Error::illegalArgs: return kHelErrIllegalArgs;
	case Error::illegalObject: return kHelErrIllegalObject;
	case Error::illegalState: return kHelErrIllegalState;
	case Error::outOfBounds: return kHelErrOutOfBounds;
	case Error::cancelled: return kHelErrCancelled;
	case Error::futexRace: return kHelErrFutexRace;
	case Error::bufferTooSmall: return kHelErrBufferTooSmall;
	case Error::threadExited: return kHelErrThreadTerminated;
	case Error::transmissionMismatch: return kHelErrTransmissionMismatch;
	case Error::laneShutdown: return kHelErrLaneShutdown;
	case Error::endOfLane: return kHelErrEndOfLane;
	case Error::dismissed: return kHelErrDismissed;
	case Error::fault: return kHelErrFault;
	case Error::noBacking: return kHelErrFault;
	case Error::remoteFault: return kHelErrRemoteFault;
	case Error::noMemory: return kHelErrNoMemory;
	case Error::noHardwareSupport: return kHelErrNoHardwareSupport;
	case Error::alreadyExists: return kHelErrAlreadyExists;
	case Error::badPermissions: return kHelErrBadPermissions;
	case Error::noDescriptor: return kHelErrNoDescriptor;
	case Error::badDescriptor: return kHelErrBadDescriptor;
	case Error::badRights: return kHelErrBadRights;
	case Error::noHandleSlots: return kHelErrNoHandleSlots;
	case Error::deadUniverse: return kHelErrDeadUniverse;
	case Error::rankViolation: return kHelErrRankViolation;
	case Error::unsupportedOperation: return kHelErrUnsupportedOperation;
	case Error::other: return kHelErrOther;

	// Thor-internal error cases that should not be passed down to userspace.
	case Error::hardwareBroken: [[fallthrough]];
	case Error::protocolViolation: [[fallthrough]];
	case Error::spuriousOperation:
		warningLogger() << "thor: Encountered unexpected internal error "
				<< std::to_underlying(error) << " during translation to HelError" << frg::endlog;
		return kHelErrOther;
	}

	// The switch above should handle all cases due to -Wswitch.
	// If we still get here, something is most likely broken.
	warningLogger() << "thor: Encountered broken error "
			<< std::to_underlying(error) << " during translation to HelError" << frg::endlog;
	return kHelErrOther;
}

namespace {

template<typename Sink>
std::optional<size_t> printLog(Sink &p, const char *log, size_t chunk) {
	for(size_t i = 0; i < chunk && log[i]; i++) {
		if(log[i] == '\n') {
			p << frg::endlog;
			return i + 1;
		} else if(log[i] == '\0') {
			p << frg::endlog;
			return std::nullopt;
		} else {
			p << frg::char_fmt(log[i]);
		}
	}
	p << frg::endlog;
	return chunk;
};

} // namespace

HelError helLog(HelLogSeverity severity, const char *string, size_t length) {
	size_t offset = 0;
	while(offset < length) {
		char log[logLineLength];
		auto chunk = frg::min(length - offset, size_t{logLineLength});

		if(!readUserArray(string + offset, log, chunk))
			return kHelErrFault;

		switch(severity) {
			case kHelLogSeverityEmergency:
			case kHelLogSeverityAlert:
			case kHelLogSeverityCritical:
			case kHelLogSeverityError: {
				auto p = urgentLogger();
				auto ret = printLog(p, log, chunk);
				if(ret)
					chunk = ret.value();
				else
					return kHelErrNone;
				break;
			}
			case kHelLogSeverityWarning: {
				auto p = warningLogger();
				auto ret = printLog(p, log, chunk);
				if(ret)
					chunk = ret.value();
				else
					return kHelErrNone;
				break;
			}
			case kHelLogSeverityNotice:
			case kHelLogSeverityInfo:
			default: {
				auto p = infoLogger();
				auto ret = printLog(p, log, chunk);
				if(ret)
					chunk = ret.value();
				else
					return kHelErrNone;
				break;
			}
			case kHelLogSeverityDebug: {
				auto p = debugLogger();
				auto ret = printLog(p, log, chunk);
				if(ret)
					chunk = ret.value();
				else
					return kHelErrNone;
				break;
			}
		}

		offset += chunk;
	}

	return kHelErrNone;
}

HelError helNop() {
	return kHelErrNone;
}

HelError doSubmitAsyncNop(smarter::shared_ptr<IpcQueue> queue, uintptr_t context) {
	// IpcQueue::create() guarantees that a HelSimpleResult fits into a chunk.

	[] (smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
			enable_detached_coroutine) -> void {
		HelSimpleResult helResult{.error = kHelErrNone, .reserved = {}};
		QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	}(std::move(queue), context,
		enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});

	return kHelErrNone;
}

HelError helSubmitAsyncNop(HelHandle queueHandle, uintptr_t context) {
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	auto queueOutcome = thisUniverse->resolveObject<DescriptorType::queue>(queueHandle, kHelRightInvoke);
	if(!queueOutcome)
		return translateError(queueOutcome.error());

	doSubmitAsyncNop(std::move(*queueOutcome), context);

	return kHelErrNone;
}

HelError helCreateUniverse(HelHandle *handle) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto universeOutcome = Universe::create(this_universe->depth() + 1);
	if(!universeOutcome)
		return translateError(universeOutcome.error());

	auto handleOutcome = this_universe->attachDescriptor(
			AnyDescriptor::make<DescriptorType::universe>(
					std::move(*universeOutcome), kHelRightGrant | kHelRightTake | kHelRightAssign));
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*handle = *handleOutcome;

	return kHelErrNone;
}

HelError
helTransferDescriptor(
	HelHandle handle,
	HelHandle universeHandle,
	uint32_t flags,
	uint32_t exposedRights,
	uint32_t requiredRights,
	HelHandle *outHandle
) {
	if(flags & ~(kHelTransferDescriptorOut | kHelTransferDescriptorIn))
		return kHelErrIllegalArgs;
	uint32_t direction = flags & (kHelTransferDescriptorOut | kHelTransferDescriptorIn);
	if(direction != kHelTransferDescriptorOut && direction != kHelTransferDescriptorIn)
		return kHelErrIllegalArgs;

	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	smarter::shared_ptr<Universe> universe;
	if(universeHandle == kHelThisUniverse) {
		universe = thisUniverse.lock();
	}else{
		uint32_t rightsRequired;
		if (direction == kHelTransferDescriptorOut) {
			rightsRequired = kHelRightGrant;
		} else {
			assert(direction == kHelTransferDescriptorIn);
			rightsRequired = kHelRightTake;
		}
		auto universeOutcome = thisUniverse->resolveObject<DescriptorType::universe>(universeHandle, rightsRequired);
		if(!universeOutcome)
			return translateError(universeOutcome.error());
		universe = smarter::rc_policy_downcast<smarter::default_rc_policy>(std::move(*universeOutcome));
	}

	smarter::shared_ptr<Universe> srcUniverse;
	smarter::shared_ptr<Universe> dstUniverse;
	if(direction == kHelTransferDescriptorOut) {
		srcUniverse = thisUniverse.lock();
		dstUniverse = universe;
	} else {
		assert(direction == kHelTransferDescriptorIn);
		dstUniverse = thisUniverse.lock();
		srcUniverse = universe;
	}

	auto maybeDescriptor = srcUniverse->getDescriptor(handle);
	if (!maybeDescriptor)
		return kHelErrNoDescriptor;
	auto descriptor = std::move(*maybeDescriptor);

	descriptor.exposeRights(exposedRights);

	if (!checkRights(descriptor.rights(), requiredRights))
		return kHelErrBadRights;

	auto handleOutcome = dstUniverse->attachDescriptor(std::move(descriptor));
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*outHandle = *handleOutcome;
	return kHelErrNone;
}

HelError helDescriptorInfo(HelHandle handle, HelDescriptorInfo *) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto infoOutcome = this_universe->inspectDescriptor(handle,
			[](const DescriptorView &desc) -> std::expected<void, Error> {
		switch(desc.type()) {
		default:
			return std::unexpected{Error::other};
		}
	});
	if(!infoOutcome)
		return translateError(infoOutcome.error());

	return kHelErrNone;
}

HelError helGetCredentials(HelHandle handle, uint32_t flags, char *credentials) {
	if (flags)
		return kHelErrIllegalArgs;

	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	std::array<char, 16> creds;
	if(handle == kHelThisThread) {
		creds = thisThread->credentials();
	}else{
		smarter::shared_ptr<Thread, ActiveHandle> thread;
		smarter::shared_ptr<Stream, LanePolicy> lane;
		auto outcome = thisUniverse->inspectDescriptor(handle,
				[&](const DescriptorView &desc) -> std::expected<void, Error> {
			if(desc.is<DescriptorType::thread>()) {
				auto threadOutcome = desc.resolveObject<DescriptorType::thread>(kHelRightNull);
				if(!threadOutcome)
					return std::unexpected{threadOutcome.error()};
				thread = std::move(*threadOutcome);
			}else if(desc.is<DescriptorType::lane>()) {
				auto laneOutcome = desc.resolveObject<DescriptorType::lane>(kHelRightNull);
				if(!laneOutcome)
					return std::unexpected{laneOutcome.error()};
				lane = std::move(*laneOutcome);
			}else{
				return std::unexpected{Error::badDescriptor};
			}
			return {};
		});
		if(!outcome)
			return translateError(outcome.error());

		if(thread) {
			creds = thread->credentials();
		}else{
			auto laneCreds = lane->credentials();
			if(!laneCreds)
				return translateError(laneCreds.error());
			creds = *laneCreds;
		}
	}

	if(!writeUserMemory(credentials, creds.data(), creds.size()))
		return kHelErrFault;

	return kHelErrNone;
}

HelError helCloseDescriptor(HelHandle universeHandle, HelHandle handle) {
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	smarter::shared_ptr<Universe> universe;
	if(universeHandle == kHelThisUniverse) {
		universe = thisUniverse.lock();
	}else{
		auto universeOutcome = thisUniverse->resolveObject<DescriptorType::universe>(universeHandle, kHelRightGrant);
		if(!universeOutcome)
			return translateError(universeOutcome.error());
		universe = smarter::rc_policy_downcast<smarter::default_rc_policy>(std::move(*universeOutcome));
	}

	auto descriptor = universe->detachDescriptor(handle);
	if(!descriptor)
		return kHelErrNoDescriptor;

	// Note that the descriptor is released outside of the locks.

	return kHelErrNone;
}

HelError helObtainHandle(int kind, HelHandle *handle) {
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	switch(kind) {
	case kHelObtainZeroMemory: {
		auto handleOutcome = thisUniverse->attachDescriptor(
			AnyDescriptor::make<DescriptorType::memoryView>(
				getZeroMemory(),
				kHelRightRead | kHelRightAssign
			)
		);
		if(!handleOutcome)
			return translateError(handleOutcome.error());
		*handle = *handleOutcome;
		break;
	}
	case kHelObtainClockPage: {
		auto handleOutcome = thisUniverse->attachDescriptor(
			AnyDescriptor::make<DescriptorType::memoryView>(
				getUserClockMemory(),
				kHelRightRead | kHelRightAssign
			)
		);
		if(!handleOutcome)
			return translateError(handleOutcome.error());
		*handle = *handleOutcome;
		break;
	}
	default:
		return kHelErrIllegalArgs;
	}

	return kHelErrNone;
}

HelError helCreateQueue(const HelQueueParameters *paramsPtr, HelHandle *handle) {
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	HelQueueParameters params;
	if(!readUserObject(paramsPtr, params))
		return kHelErrFault;

	if(params.flags)
		return kHelErrIllegalArgs;

	auto queueOutcome = IpcQueue::create(params.numChunks, params.chunkSize,
			params.numSqChunks);
	if(!queueOutcome)
		return translateError(queueOutcome.error());
	auto handleOutcome = thisUniverse->attachDescriptor(
		AnyDescriptor::make<DescriptorType::queue>(
			std::move(*queueOutcome),
			kHelRightRead | kHelRightWrite | kHelRightInvoke | kHelRightAssign | kHelRightWait | kHelRightSignal
		)
	);
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*handle = *handleOutcome;

	return kHelErrNone;
}

HelError helDriveQueue(HelHandle handle, uint32_t flags, uint32_t notifyMask) {
	if (flags & ~kHelDriveWait)
		return kHelErrIllegalArgs;

	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	auto queueOutcome = thisUniverse->resolveObject<DescriptorType::queue>(handle, kHelRightInvoke | kHelRightWait);
	if(!queueOutcome)
		return translateError(queueOutcome.error());
	auto queue = std::move(*queueOutcome);

	// Always raise cqEvent to indicate that kernelNotify may have changed.
	queue->raiseCqEvent();

	// Process any pending SQ elements.
	queue->processSq();

	// If requested, wait until userNotify & kNotifyProgress is non-zero.
	if(flags & kHelDriveWait) {
		if (!queue->checkUserNotify((int)notifyMask)) {
			auto outcome = Thread::asyncBlockCurrentInterruptible(
				async::lambda([&](async::cancellation_token ct) {
					return queue->waitUserEvent((int)notifyMask, ct);
				}),
				thisThread->mainWorkQueue().get()
			);
			if (!outcome) {
				return kHelErrCancelled;
			}
		}
	}

	return kHelErrNone;
}

HelError helAlertQueue(HelHandle handle) {
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	auto queueOutcome = thisUniverse->resolveObject<DescriptorType::queue>(handle, kHelRightSignal);
	if(!queueOutcome)
		return translateError(queueOutcome.error());
	auto queue = std::move(*queueOutcome);

	queue->alert();

	return kHelErrNone;
}

HelError helAllocateMemory(HelHandle hierarchyHandle, size_t size, uint32_t flags,
		const HelAllocRestrictions *restrictions, HelHandle *handle) {
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	auto hierarchyOutcome = thisUniverse->resolveObject<DescriptorType::hierarchy>(
		hierarchyHandle, kHelRightProvision
	);
	if(!hierarchyOutcome)
		return translateError(hierarchyOutcome.error());

//	auto pressure = physicalAllocator->numUsedPages() * kPageSize;
//	infoLogger() << "Allocate " << (void *)size
//			<< ", sum of allocated memory: " << (void *)pressure << frg::endlog;

	HelAllocRestrictions effective{
		.addressBits = 64
	};
	if(restrictions)
		if(!readUserMemory(&effective, restrictions, sizeof(HelAllocRestrictions)))
			return kHelErrFault;

	if((flags & kHelAllocUncached) && (flags & kHelAllocWriteCombine))
		return kHelErrIllegalArgs;
	auto cachingMode = CachingMode::null;
	if(flags & kHelAllocUncached)
		cachingMode = CachingMode::normalUncached;
	if(flags & kHelAllocWriteCombine)
		cachingMode = CachingMode::writeCombine;

	std::expected<smarter::shared_ptr<AllocatedMemory>, Error> memoryOutcome;
	if(flags & kHelAllocContinuous) {
		memoryOutcome = AllocatedMemory::create(*hierarchyOutcome, size, effective.addressBits,
				size, kPageSize, cachingMode);
	}else if(flags & kHelAllocOnDemand) {
		memoryOutcome = AllocatedMemory::create(*hierarchyOutcome, size, effective.addressBits,
				kPageSize, kPageSize, cachingMode);
	}else{
		// TODO:
		memoryOutcome = AllocatedMemory::create(*hierarchyOutcome, size, effective.addressBits,
				kPageSize, kPageSize, cachingMode);
	}
	if(!memoryOutcome)
		return translateError(memoryOutcome.error());

	auto handleOutcome = thisUniverse->attachDescriptor(
		AnyDescriptor::make<DescriptorType::memoryView>(
			std::move(*memoryOutcome),
			kHelRightRead | kHelRightWrite | kHelRightExecute | kHelRightAssign | kHelRightProvision | kHelRightPin | kHelRightFence | kHelRightManage
		)
	);
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*handle = *handleOutcome;

	return kHelErrNone;
}

HelError helCreateKcovBuffer(size_t size, HelHandle *handle) {
#ifndef THOR_HAS_KCOV
	(void)size;
	(void)handle;
	return kHelErrUnsupportedOperation;
#else
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	auto bufferOutcome = KcovBuffer::create(size);
	if(!bufferOutcome)
		return translateError(bufferOutcome.error());

	auto handleOutcome = thisUniverse->attachDescriptor(
		AnyDescriptor::make<DescriptorType::kcovBuffer>(
			std::move(*bufferOutcome),
			kHelRightRead | kHelRightWrite | kHelRightExecute | kHelRightAssign
		)
	);
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*handle = *handleOutcome;

	return kHelErrNone;
#endif
}

HelError helEnableCoverage(HelHandle threadHandle, HelHandle bufferHandle, uint32_t mode) {
#ifndef THOR_HAS_KCOV
	(void)threadHandle;
	(void)bufferHandle;
	(void)mode;
	return kHelErrUnsupportedOperation;
#else
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	smarter::shared_ptr<Thread> thread;
	if(threadHandle == kHelThisThread) {
		thread = thisThread.lock();
	}else{
		auto threadOutcome = thisUniverse->resolveObject<DescriptorType::thread>(
			threadHandle, kHelRightManage
		);
		if(!threadOutcome)
			return translateError(threadOutcome.error());
		thread = smarter::rc_policy_downcast<smarter::default_rc_policy>(std::move(*threadOutcome));
	}
	auto bufferOutcome = thisUniverse->resolveObject<DescriptorType::kcovBuffer>(
		bufferHandle, kHelRightWrite
	);
	if(!bufferOutcome)
		return translateError(bufferOutcome.error());

	return translateError(KcovBuffer::attach(std::move(*bufferOutcome), thread.get(), mode));
#endif
}

HelError helDisableCoverage(HelHandle threadHandle) {
#ifndef THOR_HAS_KCOV
	(void)threadHandle;
	return kHelErrUnsupportedOperation;
#else
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	smarter::shared_ptr<Thread> thread;
	if(threadHandle == kHelThisThread) {
		thread = thisThread.lock();
	}else{
		auto threadOutcome = thisUniverse->resolveObject<DescriptorType::thread>(
			threadHandle, kHelRightManage
		);
		if(!threadOutcome)
			return translateError(threadOutcome.error());
		thread = smarter::rc_policy_downcast<smarter::default_rc_policy>(std::move(*threadOutcome));
	}

	return translateError(KcovBuffer::detach(thread.get()));
#endif
}

HelError doSubmitResizeMemory(HelHandle handle, smarter::shared_ptr<IpcQueue> queue,
		size_t newSize, uintptr_t context) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto memoryOutcome = this_universe->resolveObject<DescriptorType::memoryView>(handle, kHelRightManage);
	if(!memoryOutcome)
		return translateError(memoryOutcome.error());
	auto memory = std::move(*memoryOutcome);

	// IpcQueue::create() guarantees that a HelSimpleResult fits into a chunk.

	[](smarter::shared_ptr<MemoryView> memory, size_t newSize,
			smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
			enable_detached_coroutine) -> void {
		auto outcome = co_await onExceptionalWq(memory->resize(newSize));

		HelSimpleResult helResult{.error = kHelErrNone, .reserved = {}};
		if (!outcome)
			helResult.error = translateError(outcome.error());
		QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	}(std::move(memory), newSize, std::move(queue), context,
		enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});

	return kHelErrNone;
}

HelError helCreateManagedMemory(HelHandle hierarchyHandle, size_t size, uint32_t flags,
		HelHandle *backing_handle, HelHandle *frontal_handle) {
	if(flags & ~uint32_t{kHelManagedReadahead})
		return kHelErrIllegalArgs;

	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	auto hierarchyOutcome = thisUniverse->resolveObject<DescriptorType::hierarchy>(
		hierarchyHandle, kHelRightProvision
	);
	if(!hierarchyOutcome)
		return translateError(hierarchyOutcome.error());

	auto managedOutcome = ManagedSpace::create(*hierarchyOutcome, size, flags & kHelManagedReadahead);
	if(!managedOutcome)
		return translateError(managedOutcome.error());
	auto managed = std::move(*managedOutcome);
	auto backingOutcome = BackingMemory::create(managed);
	if(!backingOutcome)
		return translateError(backingOutcome.error());
	auto frontalOutcome = FrontalMemory::create(std::move(managed));
	if(!frontalOutcome)
		return translateError(frontalOutcome.error());

	auto handlesOutcome = thisUniverse->attachDescriptors(std::array{
		AnyDescriptor::make<DescriptorType::memoryView>(
			std::move(*backingOutcome),
			kHelRightRead | kHelRightWrite | kHelRightExecute | kHelRightAssign | kHelRightProvision | kHelRightPin | kHelRightFence | kHelRightManage
		),
		AnyDescriptor::make<DescriptorType::memoryView>(
			std::move(*frontalOutcome),
			kHelRightRead | kHelRightWrite | kHelRightExecute | kHelRightAssign | kHelRightProvision | kHelRightPin | kHelRightFence | kHelRightManage
		)
	});
	if(!handlesOutcome)
		return translateError(handlesOutcome.error());
	auto [backing, frontal] = *handlesOutcome;
	*backing_handle = backing;
	*frontal_handle = frontal;

	return kHelErrNone;
}

HelError helCreateSwapSpace(HelHandle hierarchyHandle, uint32_t flags,
		HelHandle *backingHandle, HelHandle *swapHandle) {
	if(flags)
		return kHelErrIllegalArgs;

	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	auto hierarchyOutcome = thisUniverse->resolveObject<DescriptorType::hierarchy>(
		hierarchyHandle, kHelRightProvision
	);
	if(!hierarchyOutcome)
		return translateError(hierarchyOutcome.error());

	auto spaceOutcome = SwapSpace::create(std::move(*hierarchyOutcome));
	if(!spaceOutcome)
		return translateError(spaceOutcome.error());
	auto space = std::move(*spaceOutcome);
	auto backingOutcome = BackingMemory::create(space);
	if(!backingOutcome)
		return translateError(backingOutcome.error());

	auto handlesOutcome = thisUniverse->attachDescriptors(std::array{
		AnyDescriptor::make<DescriptorType::memoryView>(
			std::move(*backingOutcome),
			kHelRightRead | kHelRightWrite | kHelRightExecute | kHelRightAssign | kHelRightProvision | kHelRightPin | kHelRightFence | kHelRightManage
		),
		AnyDescriptor::make<DescriptorType::swapSpace>(
			std::move(space),
			kHelRightAssign | kHelRightManage
		)
	});
	if(!handlesOutcome)
		return translateError(handlesOutcome.error());
	auto [backing, swap] = *handlesOutcome;
	*backingHandle = backing;
	*swapHandle = swap;

	return kHelErrNone;
}

HelError helAllocateSwappableMemory(HelHandle hierarchyHandle, HelHandle swapSpaceHandle,
		size_t size, uint32_t flags, HelHandle *handle) {
	if(flags)
		return kHelErrIllegalArgs;

	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	auto hierarchyOutcome = thisUniverse->resolveObject<DescriptorType::hierarchy>(
		hierarchyHandle, kHelRightProvision
	);
	if(!hierarchyOutcome)
		return translateError(hierarchyOutcome.error());

	auto spaceOutcome = thisUniverse->resolveObject<DescriptorType::swapSpace>(
			swapSpaceHandle, kHelRightAssign);
	if(!spaceOutcome)
		return translateError(spaceOutcome.error());

	auto memoryOutcome = SwappableMemory::create(std::move(*hierarchyOutcome),
			std::move(*spaceOutcome), size);
	if(!memoryOutcome)
		return translateError(memoryOutcome.error());

	auto handleOutcome = thisUniverse->attachDescriptor(
		AnyDescriptor::make<DescriptorType::memoryView>(
			std::move(*memoryOutcome),
			kHelRightRead | kHelRightWrite | kHelRightExecute | kHelRightAssign | kHelRightDerive | kHelRightProvision | kHelRightPin | kHelRightFence | kHelRightManage
		)
	);
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*handle = *handleOutcome;

	return kHelErrNone;
}

static_assert(kHelSwapRegionShift == SwapSpace::regionShift + kPageShift);
static_assert(kHelNumSwapRegions == SwapSpace::maxRegions);

HelError doSubmitSetSwapRegion(HelHandle swapSpaceHandle, smarter::shared_ptr<IpcQueue> queue,
		uint32_t region, size_t numPages, uintptr_t context) {
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	auto spaceOutcome = thisUniverse->resolveObject<DescriptorType::swapSpace>(
			swapSpaceHandle, kHelRightManage);
	if(!spaceOutcome)
		return translateError(spaceOutcome.error());
	auto space = std::move(*spaceOutcome);

	// IpcQueue::create() guarantees that a HelSimpleResult fits into a chunk.

	[](smarter::shared_ptr<SwapSpace> space, uint32_t region, size_t numPages,
			smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
			enable_detached_coroutine) -> void {
		auto outcome = co_await space->setRegionCapacity(region, numPages);

		HelSimpleResult helResult{.error = kHelErrNone, .reserved = {}};
		if(!outcome)
			helResult.error = translateError(outcome.error());
		QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	}(std::move(space), region, numPages, std::move(queue), context,
		enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});

	return kHelErrNone;
}

HelError helCopyOnWrite(HelHandle hierarchyHandle, HelHandle swapSpaceHandle, HelHandle memoryHandle,
		uintptr_t offset, size_t size, HelHandle *outHandle) {
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	auto hierarchyOutcome = thisUniverse->resolveObject<DescriptorType::hierarchy>(
		hierarchyHandle, kHelRightProvision
	);
	if(!hierarchyOutcome)
		return translateError(hierarchyOutcome.error());

	smarter::shared_ptr<SwapSpace> space;
	if(swapSpaceHandle != kHelNullHandle) {
		auto spaceOutcome = thisUniverse->resolveObject<DescriptorType::swapSpace>(
				swapSpaceHandle, kHelRightAssign);
		if(!spaceOutcome)
			return translateError(spaceOutcome.error());
		space = std::move(*spaceOutcome);
	}

	auto viewOutcome = thisUniverse->resolveObject<DescriptorType::memoryView>(memoryHandle, kHelRightRead | kHelRightAssign);
	if(!viewOutcome)
		return translateError(viewOutcome.error());

	auto sliceOutcome = CopyOnWriteMemory::create(*hierarchyOutcome, std::move(space), std::move(*viewOutcome),
			offset, size);
	if(!sliceOutcome)
		return translateError(sliceOutcome.error());

	auto handleOutcome = thisUniverse->attachDescriptor(
		AnyDescriptor::make<DescriptorType::memoryView>(
			std::move(*sliceOutcome),
			kHelRightRead | kHelRightWrite | kHelRightExecute | kHelRightAssign | kHelRightDerive | kHelRightProvision | kHelRightPin | kHelRightFence | kHelRightManage
		)
	);
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*outHandle = *handleOutcome;

	return kHelErrNone;
}

HelError helAccessPhysical(
	HelHandle accessHandle, uintptr_t physical, size_t size, uint32_t cachingMode, HelHandle *handle
) {
	CachingMode caching;
	switch(cachingMode) {
	case kHelCachingDefault: {
		// Derive the caching mode from the firmware memory map.
		auto firmwareMode = determineFirmwareCachingMode(physical, size);
		if(!firmwareMode)
			return kHelErrIllegalArgs;
		caching = *firmwareMode;
	} break;
	case kHelCachingUncached: caching = CachingMode::uncached; break;
	case kHelCachingWriteCombine: caching = CachingMode::writeCombine; break;
	case kHelCachingWriteThrough: caching = CachingMode::writeThrough; break;
	case kHelCachingWriteBack: caching = CachingMode::writeBack; break;
	case kHelCachingMmio: caching = CachingMode::mmio; break;
	case kHelCachingMmioNonPosted: caching = CachingMode::mmioNonPosted; break;
	default:
		return kHelErrIllegalArgs;
	}

	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	// Require the hardware access token to proceed.
	auto accessOutcome = this_universe->resolveObject<DescriptorType::token>(accessHandle, kHelRightInvoke);
	if(!accessOutcome)
		return translateError(accessOutcome.error());
	if (accessOutcome->get() != hardwareAccessToken().get())
		return kHelErrIllegalObject;

	auto memoryOutcome = HardwareMemory::create(physical, size, caching);
	if(!memoryOutcome)
		return translateError(memoryOutcome.error());
	auto handleOutcome = this_universe->attachDescriptor(
		AnyDescriptor::make<DescriptorType::memoryView>(
			std::move(*memoryOutcome),
			kHelRightRead | kHelRightWrite | kHelRightExecute | kHelRightAssign | kHelRightProvision | kHelRightPin | kHelRightManage
		)
	);
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*handle = *handleOutcome;

	return kHelErrNone;
}

HelError helCreateIndirectMemory(size_t size, HelHandle *handle) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto memoryOutcome = IndirectMemory::create(size);
	if(!memoryOutcome)
		return translateError(memoryOutcome.error());
	auto handleOutcome = this_universe->attachDescriptor(
		AnyDescriptor::make<DescriptorType::memoryView>(
			std::move(*memoryOutcome),
			// No kHelRightExecute: we only require kHelRightRead | kHelRightWrite in kHelSubmitAlterMemoryIndirection,
			// so allowing kHelRightExecute would allow users to launder rights.
			kHelRightRead | kHelRightWrite | kHelRightAssign | kHelRightProvision | kHelRightFence | kHelRightManage
		)
	);
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*handle = *handleOutcome;

	return kHelErrNone;
}

HelError doSubmitAlterMemoryIndirection(HelHandle indirectHandle, HelHandle memoryHandle,
		smarter::shared_ptr<IpcQueue> queue, uintptr_t offset, uintptr_t memoryOffset, size_t size,
		uintptr_t context) {
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	auto indirectOutcome = thisUniverse->resolveObject<DescriptorType::memoryView>(indirectHandle, kHelRightManage);
	if(!indirectOutcome)
		return translateError(indirectOutcome.error());
	auto indirectView = std::move(*indirectOutcome);

	smarter::shared_ptr<MemoryView> memoryView;
	smarter::shared_ptr<MemorySlice> slice;
	// Without a memory object, the indirection is removed.
	if(memoryHandle != kHelNullHandle) {
		auto memoryOutcome = thisUniverse->inspectDescriptor(memoryHandle,
				[&](const DescriptorView &desc) -> std::expected<void, Error> {
			if(desc.is<DescriptorType::memoryView>()) {
				auto viewOutcome = desc.resolveObject<DescriptorType::memoryView>(kHelRightRead | kHelRightWrite | kHelRightAssign);
				if(!viewOutcome)
					return std::unexpected{viewOutcome.error()};
				memoryView = std::move(*viewOutcome);
			} else if(desc.is<DescriptorType::memorySlice>()) {
				auto sliceOutcome = desc.resolveObject<DescriptorType::memorySlice>(kHelRightRead | kHelRightWrite | kHelRightAssign);
				if(!sliceOutcome)
					return std::unexpected{sliceOutcome.error()};
				slice = std::move(*sliceOutcome);
			} else {
				return std::unexpected{Error::badDescriptor};
			}
			return {};
		});
		if(!memoryOutcome)
			return translateError(memoryOutcome.error());
	}

	// IpcQueue::create() guarantees that a HelSimpleResult fits into a chunk.

	[](smarter::shared_ptr<MemoryView> indirectView, smarter::shared_ptr<MemoryView> memoryView,
			smarter::shared_ptr<MemorySlice> slice, uintptr_t offset, uintptr_t memoryOffset,
			size_t size, smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
			enable_detached_coroutine) -> void {
		HelError error;
		if(slice) {
			if(memoryOffset > slice->length() || size > slice->length() - memoryOffset) {
				error = kHelErrOutOfBounds;
			}else{
				auto outcome = indirectView->installIndirection(offset, slice->getView(),
						slice->offset() + memoryOffset, size, slice->getCachingFlags());
				error = outcome ? kHelErrNone : translateError(outcome.error());
			}
		}else if(memoryView) {
			auto outcome = indirectView->installIndirection(offset, std::move(memoryView),
					memoryOffset, size, 0);
			error = outcome ? kHelErrNone : translateError(outcome.error());
		}else{
			auto outcome = co_await onExceptionalWq(indirectView->removeIndirection(offset, size));
			error = outcome ? kHelErrNone : translateError(outcome.error());
		}

		HelSimpleResult helResult{.error = error, .reserved = {}};
		QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	}(std::move(indirectView), std::move(memoryView), std::move(slice), offset, memoryOffset, size,
		std::move(queue), context,
		enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});

	return kHelErrNone;
}

HelError helCreateSliceView(HelHandle memoryHandle,
		uintptr_t offset, size_t size, uint32_t flags, HelHandle *handle) {
	if (flags & ~(kHelSliceCacheWriteCombine | kHelSliceCacheWriteBack))
		return kHelErrIllegalArgs;
	if ((flags & kHelSliceCacheWriteCombine) && (flags & kHelSliceCacheWriteBack))
		return kHelErrIllegalArgs;

	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto viewOutcome = this_universe->resolveCapability<DescriptorType::memoryView>(memoryHandle, kHelRightAssign);
	if(!viewOutcome)
		return translateError(viewOutcome.error());
	auto [view, rights] = std::move(*viewOutcome);

	CachingFlags cachingFlags = 0;
	if(flags & kHelSliceCacheWriteCombine)
		cachingFlags = cacheWriteCombine;
	if(flags & kHelSliceCacheWriteBack)
		cachingFlags = cacheWriteBack;

	auto sliceOutcome = MemorySlice::create(std::move(view), offset, size, cachingFlags);
	if(!sliceOutcome)
		return translateError(sliceOutcome.error());
	auto handleOutcome = this_universe->attachDescriptor(
		AnyDescriptor::make<DescriptorType::memorySlice>(
			std::move(*sliceOutcome), rights & (kHelRightRead | kHelRightWrite | kHelRightExecute | kHelRightAssign | kHelRightManage)
		)
	);
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*handle = *handleOutcome;

	return kHelErrNone;
}

HelError doSubmitForkMemory(HelHandle hierarchyHandle, HelHandle handle, smarter::shared_ptr<IpcQueue> queue,
		uintptr_t context) {
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	auto hierarchyOutcome = thisUniverse->resolveObject<DescriptorType::hierarchy>(
		hierarchyHandle, kHelRightProvision
	);
	if(!hierarchyOutcome)
		return translateError(hierarchyOutcome.error());

	auto viewOutcome = thisUniverse->resolveCapability<DescriptorType::memoryView>(handle, kHelRightRead | kHelRightDerive);
	if(!viewOutcome)
		return translateError(viewOutcome.error());
	auto [view, rights] = std::move(*viewOutcome);

	if(!queue->validSize(ipcSourceSize(sizeof(HelHandleResult))))
		return kHelErrQueueTooSmall;

	[](smarter::weak_ptr<Universe> weakUniverse,
			smarter::shared_ptr<Hierarchy> hierarchy,
			smarter::shared_ptr<MemoryView> view, uint32_t rights,
			smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
			enable_detached_coroutine) -> void {
		auto outcome = co_await onExceptionalWq(view->fork(std::move(hierarchy)));

		if(!outcome) {
			HelHandleResult helResult{.error = translateError(outcome.error())};
			QueueSource ipcSource{&helResult, sizeof(HelHandleResult), nullptr};
			co_await queue->submit(&ipcSource, context);
			co_return;
		}

		auto universe = weakUniverse.lock();
		if (!universe) {
			HelHandleResult helResult{.error = kHelErrThreadTerminated};
			QueueSource ipcSource{&helResult, sizeof(HelHandleResult), nullptr};
			co_await queue->submit(&ipcSource, context);
			co_return;
		}

		auto handleOutcome = universe->attachDescriptor(
			AnyDescriptor::make<DescriptorType::memoryView>(
				outcome.value(),
				rights & (kHelRightRead | kHelRightWrite | kHelRightExecute | kHelRightAssign | kHelRightDerive | kHelRightProvision | kHelRightPin | kHelRightFence | kHelRightManage)
			)
		);
		if(!handleOutcome) {
			HelHandleResult helResult{.error = translateError(handleOutcome.error())};
			QueueSource ipcSource{&helResult, sizeof(HelHandleResult), nullptr};
			co_await queue->submit(&ipcSource, context);
			co_return;
		}

		HelHandleResult helResult{.error = kHelErrNone, .handle = *handleOutcome};
		QueueSource ipcSource{&helResult, sizeof(HelHandleResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	}(thisUniverse.lock(), std::move(*hierarchyOutcome), std::move(view), rights, std::move(queue), context,
		enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});

	return kHelErrNone;
}

HelError doSubmitWritebackFence(HelHandle handle, smarter::shared_ptr<IpcQueue> queue,
		uintptr_t offset, size_t size, uintptr_t context) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto memoryOutcome = this_universe->resolveObject<DescriptorType::memoryView>(handle, kHelRightFence);
	if(!memoryOutcome)
		return translateError(memoryOutcome.error());
	auto memory = std::move(*memoryOutcome);

	// IpcQueue::create() guarantees that a HelSimpleResult fits into a chunk.

	[](smarter::shared_ptr<MemoryView> memory, uintptr_t offset, size_t size,
			smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
			enable_detached_coroutine) -> void {
		auto outcome = co_await onExceptionalWq(memory->writebackFence(offset, size));

		HelSimpleResult helResult{.error = kHelErrNone, .reserved = {}};
		if (!outcome)
			helResult.error = translateError(outcome.error());
		QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	}(std::move(memory), offset, size, std::move(queue), context,
		enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});

	return kHelErrNone;
}

HelError doSubmitInvalidateMemory(HelHandle handle, smarter::shared_ptr<IpcQueue> queue,
		uintptr_t offset, size_t size, uint32_t flags, uintptr_t context) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	if(flags & ~kHelInvalidateNoWriteback)
		return kHelErrIllegalArgs;
	auto mode = (flags & kHelInvalidateNoWriteback)
			? DiscardMode::dropDirty
			: DiscardMode::keepDirty;

	auto memoryOutcome = this_universe->resolveObject<DescriptorType::memoryView>(handle, kHelRightManage);
	if(!memoryOutcome)
		return translateError(memoryOutcome.error());
	auto memory = std::move(*memoryOutcome);

	// IpcQueue::create() guarantees that a HelSimpleResult fits into a chunk.

	[](smarter::shared_ptr<MemoryView> memory, uintptr_t offset, size_t size, DiscardMode mode,
			smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
			enable_detached_coroutine) -> void {
		auto outcome = co_await onExceptionalWq(memory->invalidateRange(offset, size, mode));

		HelSimpleResult helResult{.error = kHelErrNone, .reserved = {}};
		if (!outcome)
			helResult.error = translateError(outcome.error());
		QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	}(std::move(memory), offset, size, mode, std::move(queue), context,
		enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});

	return kHelErrNone;
}

HelError doSubmitPopulateSpace(HelHandle handle, smarter::shared_ptr<IpcQueue> queue,
		uintptr_t addr, size_t len, uintptr_t context) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto dmaSpaceOutcome = this_universe->resolveObject<DescriptorType::dmaSpace>(handle, kHelRightProvision);
	if(!dmaSpaceOutcome)
		return translateError(dmaSpaceOutcome.error());
	auto space = std::move(*dmaSpaceOutcome);

	// IpcQueue::create() guarantees that a HelSimpleResult fits into a chunk.

	[](smarter::shared_ptr<DmaSpace, BindableHandle> space, uintptr_t addr, size_t len,
			smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
			enable_detached_coroutine) -> void {
		auto outcome = co_await onExceptionalWq(space->populate(addr, len));

		HelSimpleResult helResult{.error = kHelErrNone, .reserved = {}};
		if (!outcome)
			helResult.error = translateError(outcome.error());

		QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	}(std::move(space), addr, len, std::move(queue), context,
		enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});

	return kHelErrNone;
}

HelError helExtendHierarchy(HelHandle hierarchyHandle,
		const HelHierarchyParameters *paramsPtr, HelHandle *handle) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	HelHierarchyParameters params;
	if(!readUserObject(paramsPtr, params))
		return kHelErrFault;
	if(params.controllers & ~kHelHierarchyMemoryController)
		return kHelErrIllegalArgs;
	if(!(params.controllers & kHelHierarchyMemoryController) && params.memoryFloor)
		return kHelErrIllegalArgs;

	frg::optional<size_t> memoryFloor;
	if(params.controllers & kHelHierarchyMemoryController)
		memoryFloor = params.memoryFloor >> kPageShift;

	// A tag that fills the entire array is accepted without a terminator.
	size_t tagLen = 0;
	while(tagLen < sizeof(params.tag) && params.tag[tagLen])
		++tagLen;

	frg::string<KernelAlloc> tagStr{params.tag, tagLen, *kernelAlloc};

	auto parentOutcome = this_universe->resolveObject<DescriptorType::hierarchy>(
			hierarchyHandle, kHelRightDerive);
	if(!parentOutcome)
		return translateError(parentOutcome.error());

	auto childOutcome = Hierarchy::extend(std::move(*parentOutcome), std::move(tagStr),
			memoryFloor);
	if(!childOutcome)
		return translateError(childOutcome.error());

	auto handleOutcome = this_universe->attachDescriptor(
		AnyDescriptor::make<DescriptorType::hierarchy>(
			std::move(*childOutcome),
			kHelRightDerive | kHelRightProvision | kHelRightManage
		)
	);
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*handle = *handleOutcome;

	return kHelErrNone;
}

HelError helQueryHierarchy(HelHandle hierarchyHandle, HelHierarchyStats *statsPtr) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto hierarchyOutcome = this_universe->resolveObject<DescriptorType::hierarchy>(
			hierarchyHandle, kHelRightManage);
	if(!hierarchyOutcome)
		return translateError(hierarchyOutcome.error());
	auto hierarchy = std::move(*hierarchyOutcome);

	HelHierarchyStats stats{};
	stats.chargedMemory = hierarchy->chargedMemory();
	stats.chargedSwap = hierarchy->chargedSwap();
	if(auto pressure = queryMemoryPressure(hierarchy->memoryFloor())) {
		stats.stalledFloor = pressure->floor << kPageShift;
		stats.stalledShortfall = pressure->shortfall << kPageShift;
		stats.stalledNanos = pressure->stalledNanos;
	}
	if(!writeUserObject(statsPtr, stats))
		return kHelErrFault;

	return kHelErrNone;
}

HelError helCreateSpace(HelHandle *handle) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto spaceOutcome = AddressSpace::create();
	if(!spaceOutcome)
		return translateError(spaceOutcome.error());

	auto handleOutcome = this_universe->attachDescriptor(
		AnyDescriptor::make<DescriptorType::addressSpace>(
			std::move(*spaceOutcome),
			kHelRightGrant | kHelRightRead | kHelRightWrite | kHelRightAssign | kHelRightProvision
		)
	);
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*handle = *handleOutcome;

	return kHelErrNone;
}

namespace {

std::optional<IommuKind> translateIommuMode(uint32_t mode) {
	switch(mode) {
	case kHelAccessIommuIntelVtd: return IommuKind::intelVtd;
	case kHelAccessIommuAmdVi: return IommuKind::amdVi;
	default: return std::nullopt;
	}
}

// Bounds the number of reserved regions such that a single call cannot exhaust kernel memory.
constexpr size_t maxDmaReservedRegions = 64;

std::optional<SourceId> translateDmaDeviceId(const HelDmaDeviceId &id) {
	if(id.segment > 0xFFFF || id.slot >= 32 || id.function >= 8)
		return std::nullopt;
	return SourceId{static_cast<uint16_t>(id.segment), id.bus, id.slot, id.function};
}

} // namespace

HelError helAccessIommu(HelHandle accessHandle, uint32_t mode, uint64_t base, HelHandle *handle) {
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	// Require the hardware access token to proceed.
	auto accessOutcome = thisUniverse->resolveObject<DescriptorType::token>(accessHandle, kHelRightInvoke);
	if(!accessOutcome)
		return translateError(accessOutcome.error());
	if(accessOutcome->get() != hardwareAccessToken().get())
		return kHelErrIllegalObject;

	auto kind = translateIommuMode(mode);
	if(!kind)
		return kHelErrIllegalArgs;

	// The unit is looked up in the kernel's own DMAR parse: userspace names a unit but it
	// never gets to point a register window at an address that firmware did not report.
	auto iommu = lookupIommu(*kind, base);
	if(!iommu)
		return kHelErrIllegalArgs;

	auto handleOutcome = thisUniverse->attachDescriptor(
		AnyDescriptor::make<DescriptorType::iommu>(std::move(iommu), kHelRightManage)
	);
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*handle = *handleOutcome;

	return kHelErrNone;
}

HelError helCreateDmaSpace(HelHandle iommuHandle, const HelDmaReservedRegion *regions,
		size_t numRegions, uint32_t flags, HelHandle *handle) {
	// There are no flags defined yet.
	if(flags != 0)
		return kHelErrIllegalArgs;
	if(numRegions > maxDmaReservedRegions)
		return kHelErrIllegalArgs;
	// Without an IOMMU there is nothing that could enforce a reserved region.
	if(iommuHandle == kHelNullHandle && numRegions)
		return kHelErrIllegalArgs;

	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	// A null IOMMU creates a space that does not translate.
	smarter::shared_ptr<Iommu> iommu;
	if(iommuHandle != kHelNullHandle) {
		auto iommuOutcome = thisUniverse->resolveObject<DescriptorType::iommu>(iommuHandle,
				kHelRightManage);
		if(!iommuOutcome)
			return translateError(iommuOutcome.error());
		iommu = std::move(*iommuOutcome);
	}

	frg::small_vector<DmaReservedRegion, 4, KernelAlloc> reserved{*kernelAlloc};
	for(size_t i = 0; i < numRegions; i++) {
		HelDmaReservedRegion region;
		if(!readUserObject(regions + i, region))
			return kHelErrFault;
		if(region.flags & ~(kHelDmaRegionRead | kHelDmaRegionWrite))
			return kHelErrIllegalArgs;
		if(!(region.flags & (kHelDmaRegionRead | kHelDmaRegionWrite)))
			return kHelErrIllegalArgs;
		if(!region.size || (region.base & (kPageSize - 1)) || (region.size & (kPageSize - 1)))
			return kHelErrIllegalArgs;
		reserved.push_back(DmaReservedRegion{
			region.base,
			region.size,
			static_cast<bool>(region.flags & kHelDmaRegionRead),
			static_cast<bool>(region.flags & kHelDmaRegionWrite)
		});
	}

	smarter::shared_ptr<DmaSpace, BindableHandle> space;
	if(iommu) {
		auto spaceOutcome = iommu->createDmaSpace({reserved.data(), reserved.size()});
		if(!spaceOutcome)
			return translateError(spaceOutcome.error());
		space = std::move(*spaceOutcome);
	} else {
		auto spaceOutcome = NoopDmaSpace::create();
		if(!spaceOutcome)
			return translateError(spaceOutcome.error());
		space = std::move(*spaceOutcome);
	}

	auto handleOutcome = thisUniverse->attachDescriptor(
		AnyDescriptor::make<DescriptorType::dmaSpace>(
			std::move(space),
			kHelRightGrant | kHelRightProvision
		)
	);
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*handle = *handleOutcome;

	return kHelErrNone;
}

HelError doSubmitBindDmaDevice(HelHandle iommuHandle, HelHandle dmaSpaceHandle,
		const HelDmaDeviceId &userId, smarter::shared_ptr<IpcQueue> queue, uintptr_t context) {
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	auto iommuOutcome = thisUniverse->resolveObject<DescriptorType::iommu>(iommuHandle, kHelRightManage);
	if(!iommuOutcome)
		return translateError(iommuOutcome.error());
	auto iommu = std::move(*iommuOutcome);

	// A null DMA space binds the device in passthrough mode.
	smarter::shared_ptr<DmaSpace, BindableHandle> space;
	if(dmaSpaceHandle != kHelNullHandle) {
		auto spaceOutcome = thisUniverse->resolveObject<DescriptorType::dmaSpace>(dmaSpaceHandle,
				kHelRightGrant);
		if(!spaceOutcome)
			return translateError(spaceOutcome.error());
		space = std::move(*spaceOutcome);
	}

	auto id = translateDmaDeviceId(userId);
	if(!id)
		return kHelErrIllegalArgs;

	// IpcQueue::create() guarantees that a HelSimpleResult fits into a chunk.

	[](smarter::shared_ptr<Iommu> iommu, smarter::shared_ptr<DmaSpace, BindableHandle> space,
			SourceId id, smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
			enable_detached_coroutine) -> void {
		auto outcome = co_await iommu->attachDevice(id, std::move(space));

		HelSimpleResult helResult{.error = kHelErrNone, .reserved = {}};
		if(!outcome)
			helResult.error = translateError(outcome.error());

		QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	}(std::move(iommu), std::move(space), *id, std::move(queue), context,
		enable_detached_coroutine{thisThread->mainWorkQueue().lock()});

	return kHelErrNone;
}

HelError doSubmitUnbindDmaDevice(HelHandle iommuHandle, const HelDmaDeviceId &userId,
		smarter::shared_ptr<IpcQueue> queue, uintptr_t context) {
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	auto iommuOutcome = thisUniverse->resolveObject<DescriptorType::iommu>(iommuHandle, kHelRightManage);
	if(!iommuOutcome)
		return translateError(iommuOutcome.error());
	auto iommu = std::move(*iommuOutcome);

	auto id = translateDmaDeviceId(userId);
	if(!id)
		return kHelErrIllegalArgs;

	// IpcQueue::create() guarantees that a HelSimpleResult fits into a chunk.

	[](smarter::shared_ptr<Iommu> iommu, SourceId id, smarter::shared_ptr<IpcQueue> queue,
			uintptr_t context, enable_detached_coroutine) -> void {
		auto outcome = co_await iommu->detachDevice(id);

		HelSimpleResult helResult{.error = kHelErrNone, .reserved = {}};
		if(!outcome)
			helResult.error = translateError(outcome.error());

		QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	}(std::move(iommu), *id, std::move(queue), context,
		enable_detached_coroutine{thisThread->mainWorkQueue().lock()});

	return kHelErrNone;
}

HelError doSubmitActivateIommu(HelHandle iommuHandle, smarter::shared_ptr<IpcQueue> queue,
		uintptr_t context) {
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	auto iommuOutcome = thisUniverse->resolveObject<DescriptorType::iommu>(iommuHandle, kHelRightManage);
	if(!iommuOutcome)
		return translateError(iommuOutcome.error());
	auto iommu = std::move(*iommuOutcome);

	// IpcQueue::create() guarantees that a HelSimpleResult fits into a chunk.

	[](smarter::shared_ptr<Iommu> iommu, smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
			enable_detached_coroutine) -> void {
		co_await iommu->enableTranslation();

		HelSimpleResult helResult{.error = kHelErrNone, .reserved = {}};
		QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	}(std::move(iommu), std::move(queue), context,
		enable_detached_coroutine{thisThread->mainWorkQueue().lock()});

	return kHelErrNone;
}

HelError helCreateVirtualizedSpace(HelHandle *handle) {
#ifdef __x86_64__
	if(!getCpuData()->haveVirtualization) {
		return kHelErrNoHardwareSupport;
	}
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	smarter::shared_ptr<VirtualizedPageSpace, BindableHandle> vspace;
	if(getGlobalCpuFeatures()->haveVmx) {
		auto vspaceOutcome = thor::vmx::EptSpace::create();
		if(!vspaceOutcome)
			return translateError(vspaceOutcome.error());
		vspace = std::move(*vspaceOutcome);
	} else if(getGlobalCpuFeatures()->haveSvm) {
		auto vspaceOutcome = thor::svm::NptSpace::create();
		if(!vspaceOutcome)
			return translateError(vspaceOutcome.error());
		vspace = std::move(*vspaceOutcome);
	} else {
		return kHelErrNoHardwareSupport;
	}

	auto handleOutcome = this_universe->attachDescriptor(
		AnyDescriptor::make<DescriptorType::virtualizedSpace>(
			std::move(vspace), kHelRightGrant | kHelRightRead | kHelRightWrite | kHelRightAssign
		)
	);
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*handle = *handleOutcome;
	return kHelErrNone;
#elif defined(__riscv) && __riscv_xlen == 64
	if(!getCpuData()->haveVirtualization) {
		return kHelErrNoHardwareSupport;
	}
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto vspaceOutcome = riscv_hypervisor::HypervisorSpace::create();
	if(!vspaceOutcome)
		return translateError(vspaceOutcome.error());
	smarter::shared_ptr<VirtualizedPageSpace, BindableHandle> vspace = std::move(*vspaceOutcome);

	auto handleOutcome = this_universe->attachDescriptor(
		AnyDescriptor::make<DescriptorType::virtualizedSpace>(
			std::move(vspace), kHelRightGrant | kHelRightRead | kHelRightWrite | kHelRightAssign
		)
	);
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*handle = *handleOutcome;
	return kHelErrNone;
#else
	(void)handle;
	return kHelErrNoHardwareSupport;
#endif
}

HelError helCreateVirtualizedCpu(HelHandle handle, HelHandle *out) {
#ifdef __x86_64__
	if(!getCpuData()->haveVirtualization) {
		return kHelErrNoHardwareSupport;
	}
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto vspaceOutcome = this_universe->resolveObject<DescriptorType::virtualizedSpace>(handle, kHelRightAssign);
	if(!vspaceOutcome)
		return translateError(vspaceOutcome.error());
	auto vspace = std::move(*vspaceOutcome);

	smarter::shared_ptr<VirtualizedCpu> vcpu;
	if(getGlobalCpuFeatures()->haveVmx) {
		auto vcpuOutcome = vmx::Vmcs::create(smarter::static_pointer_cast<thor::vmx::EptSpace>(vspace));
		if(!vcpuOutcome)
			return translateError(vcpuOutcome.error());
		vcpu = std::move(*vcpuOutcome);
	} else if(getGlobalCpuFeatures()->haveSvm) {
		auto vcpuOutcome = svm::Vcpu::create(smarter::static_pointer_cast<thor::svm::NptSpace>(vspace));
		if(!vcpuOutcome)
			return translateError(vcpuOutcome.error());
		vcpu = std::move(*vcpuOutcome);
	} else {
		return kHelErrNoHardwareSupport;
	}

	auto handleOutcome = this_universe->attachDescriptor(
		AnyDescriptor::make<DescriptorType::virtualizedCpu>(
			std::move(vcpu), kHelRightRead | kHelRightWrite | kHelRightInvoke | kHelRightSignal
		)
	);
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*out = *handleOutcome;
	return kHelErrNone;
#elif defined(__riscv) && __riscv_xlen == 64
	if(!getCpuData()->haveVirtualization) {
		return kHelErrNoHardwareSupport;
	}
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto vspaceOutcome = this_universe->resolveObject<DescriptorType::virtualizedSpace>(handle, kHelRightAssign);
	if(!vspaceOutcome)
		return translateError(vspaceOutcome.error());
	auto vspace = std::move(*vspaceOutcome);

	auto vcpuOutcome = riscv_hypervisor::Vcpu::create(
			smarter::static_pointer_cast<riscv_hypervisor::HypervisorSpace>(vspace));
	if(!vcpuOutcome)
		return translateError(vcpuOutcome.error());
	smarter::shared_ptr<VirtualizedCpu> vcpu = std::move(*vcpuOutcome);

	auto handleOutcome = this_universe->attachDescriptor(
		AnyDescriptor::make<DescriptorType::virtualizedCpu>(
			std::move(vcpu), kHelRightRead | kHelRightWrite | kHelRightInvoke | kHelRightSignal
		)
	);
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*out = *handleOutcome;
	return kHelErrNone;
#else
	(void)handle;
	(void)out;
	return kHelErrNoHardwareSupport;
#endif
}

HelError helRunVirtualizedCpu(HelHandle handle, const HelVmexitCompletion *completion,
		HelVmexitReason *exitInfo) {
	if(!getCpuData()->haveVirtualization) {
		return kHelErrNoHardwareSupport;
	}
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto vcpuOutcome = this_universe->resolveObject<DescriptorType::virtualizedCpu>(handle, kHelRightInvoke);
	if(!vcpuOutcome)
		return translateError(vcpuOutcome.error());
	auto vcpu = std::move(*vcpuOutcome);

	VirtualizedCpu::UseGuard vcpuGuard{vcpu.get()};
	if(!vcpuGuard)
		return kHelErrIllegalState;

	HelVmexitCompletion kernelCompletion;
	if(completion && !readUserObject(completion, kernelCompletion))
		return kHelErrFault;

	auto runOutcome = vcpu->run(completion ? &kernelCompletion : nullptr);
	if(!runOutcome)
		return translateError(runOutcome.error());

	if(!writeUserObject(exitInfo, runOutcome.value()))
		return kHelErrFault;

	return kHelErrNone;
}

HelError helAssertVirtualizedIrq(HelHandle handle, uint64_t irq, uint8_t level) {
	if(!getCpuData()->haveVirtualization) {
		return kHelErrNoHardwareSupport;
	}
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto vcpuOutcome = this_universe->resolveObject<DescriptorType::virtualizedCpu>(handle, kHelRightSignal);
	if(!vcpuOutcome)
		return translateError(vcpuOutcome.error());
	auto vcpu = std::move(*vcpuOutcome);

	if(!vcpu->assertInterrupt(irq, level))
		return kHelErrIllegalArgs;

	return kHelErrNone;
}

HelError helKickVirtualizedCpu(HelHandle handle) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto vcpuOutcome = this_universe->resolveObject<DescriptorType::virtualizedCpu>(handle, kHelRightSignal);
	if(!vcpuOutcome)
		return translateError(vcpuOutcome.error());
	auto vcpu = std::move(*vcpuOutcome);

	vcpu->kick();
	return kHelErrNone;
}

HelError helGetRandomBytes(void *buffer, size_t wantedSize, size_t *actualSize) {
	char bounceBuffer[128];
	size_t generatedSize = generateRandomBytes(bounceBuffer,
			frg::min(wantedSize, size_t{128}));

	if(!writeUserMemory(buffer, bounceBuffer, generatedSize))
		return kHelErrFault;

	*actualSize = generatedSize;
	return kHelErrNone;
}

namespace {

// Descriptors and flags of a mapping operation, as resolved from the syscall arguments.
struct MapMemoryOperands {
	smarter::shared_ptr<MemorySlice> slice;
	smarter::shared_ptr<VirtualSpace, BindableHandle> space;
	uint32_t mapFlags;
};

std::expected<MapMemoryOperands, Error> resolveMapMemory(HelHandle memory_handle,
		HelHandle space_handle, void *pointer, uint32_t flags) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	uint32_t map_flags = 0;
	if(flags & kHelMapProtRead)
		map_flags |= AddressSpace::kMapProtRead;
	if(flags & kHelMapProtWrite)
		map_flags |= AddressSpace::kMapProtWrite;
	if(flags & kHelMapProtExecute)
		map_flags |= AddressSpace::kMapProtExecute;

	if(flags & kHelMapDontRequireBacking)
		map_flags |= AddressSpace::kMapDontRequireBacking;

	if(flags & kHelMapNoDirtyTracking)
		map_flags |= AddressSpace::kMapNoDirtyTracking;

	if(flags & kHelMapBeyondEnd)
		map_flags |= AddressSpace::kMapBeyondEnd;

	smarter::shared_ptr<MemorySlice> slice;
	smarter::shared_ptr<VirtualSpace, BindableHandle> space;
	bool isVspace = false;
	bool isDmaSpace = false;

	uint32_t requiredRights = kHelRightAssign;
	if (flags & kHelMapProtRead)
		requiredRights |= kHelRightRead;
	if (flags & kHelMapProtWrite)
		requiredRights |= kHelRightWrite;
	if (flags & kHelMapProtExecute)
		requiredRights |= kHelRightExecute;
	// Suppressing dirty tracking allows writes that never cause a writeback.
	if (flags & kHelMapNoDirtyTracking)
		requiredRights |= kHelRightManage;

	smarter::shared_ptr<MemoryView> memory;
	smarter::shared_ptr<IpcQueue> queue;
#ifdef THOR_HAS_KCOV
	smarter::shared_ptr<KcovBuffer> kcov;
#endif
	auto memoryOutcome = this_universe->inspectDescriptor(memory_handle,
			[&](const DescriptorView &desc) -> std::expected<void, Error> {
		if(desc.is<DescriptorType::memorySlice>()) {
			auto sliceOutcome = desc.resolveObject<DescriptorType::memorySlice>(requiredRights);
			if(!sliceOutcome)
				return std::unexpected{sliceOutcome.error()};
			// Slices restrict access to a part of the memory object.
			if(flags & kHelMapBeyondEnd)
				return std::unexpected{Error::illegalArgs};
			slice = std::move(*sliceOutcome);
		}else if(desc.is<DescriptorType::memoryView>()) {
			auto viewOutcome = desc.resolveObject<DescriptorType::memoryView>(requiredRights);
			if(!viewOutcome)
				return std::unexpected{viewOutcome.error()};
			memory = std::move(*viewOutcome);
		}else if(desc.is<DescriptorType::queue>()) {
			auto queueOutcome = desc.resolveObject<DescriptorType::queue>(requiredRights);
			if(!queueOutcome)
				return std::unexpected{queueOutcome.error()};
			queue = std::move(*queueOutcome);
#ifdef THOR_HAS_KCOV
		}else if(desc.is<DescriptorType::kcovBuffer>()) {
			auto kcovOutcome = desc.resolveObject<DescriptorType::kcovBuffer>(requiredRights);
			if(!kcovOutcome)
				return std::unexpected{kcovOutcome.error()};
			kcov = std::move(*kcovOutcome);
#endif
		}else{
			return std::unexpected{Error::badDescriptor};
		}
		return {};
	});
	if(!memoryOutcome)
		return std::unexpected{memoryOutcome.error()};

	if(queue)
		memory = queue->getMemory();
#ifdef THOR_HAS_KCOV
	if(kcov)
		memory = kcov->getMemory();
#endif
	if(memory) {
		auto sliceLength = memory->getLength();
		auto sliceOutcome = MemorySlice::create(std::move(memory), 0, sliceLength);
		if(!sliceOutcome)
			return std::unexpected{sliceOutcome.error()};
		slice = std::move(*sliceOutcome);
	}

	if(space_handle == kHelNullHandle) {
		space = this_thread->getAddressSpace().lock();
	}else{
		auto spaceOutcome = this_universe->inspectDescriptor(space_handle,
				[&](const DescriptorView &desc) -> std::expected<void, Error> {
			if(desc.is<DescriptorType::addressSpace>()) {
				auto addressSpaceOutcome = desc.resolveObject<DescriptorType::addressSpace>(kHelRightGrant);
				if(!addressSpaceOutcome)
					return std::unexpected{addressSpaceOutcome.error()};
				space = std::move(*addressSpaceOutcome);
			} else if(desc.is<DescriptorType::virtualizedSpace>()) {
				auto vspaceOutcome = desc.resolveObject<DescriptorType::virtualizedSpace>(kHelRightGrant);
				if(!vspaceOutcome)
					return std::unexpected{vspaceOutcome.error()};
				isVspace = true;
				space = std::move(*vspaceOutcome);
			} else if(desc.is<DescriptorType::dmaSpace>()) {
				auto dmaOutcome = desc.resolveObject<DescriptorType::dmaSpace>(kHelRightGrant);
				if(!dmaOutcome)
					return std::unexpected{dmaOutcome.error()};
				isVspace = true;
				isDmaSpace = true;
				space = std::move(*dmaOutcome);
			} else {
				return std::unexpected{Error::badDescriptor};
			}
			return {};
		});
		if(!spaceOutcome)
			return std::unexpected{spaceOutcome.error()};
	}

	if(flags & kHelMapFixed) {
		map_flags |= AddressSpace::kMapFixed;
	}else if(flags & kHelMapFixedNoReplace) {
		map_flags |= AddressSpace::kMapFixedNoReplace;
	}else if(flags & kHelMapPreferBottom) {
		map_flags |= AddressSpace::kMapPreferBottom;
	}else if(flags & kHelMapPreferTop) {
		map_flags |= AddressSpace::kMapPreferTop;
	}else if(isDmaSpace) {
		// Devices may not be able to address the entire DMA space.
		map_flags |= AddressSpace::kMapPreferBottom;
	}else{
		map_flags |= AddressSpace::kMapPreferTop;
	}

	if(!isVspace && (map_flags & AddressSpace::kMapFixed) && !pointer)
		return std::unexpected{Error::illegalArgs}; // Non-vspaces aren't allowed to map at NULL

	return MapMemoryOperands{std::move(slice), std::move(space), map_flags};
}

} // namespace

HelError helMapMemory(HelHandle memory_handle, HelHandle space_handle,
		void *pointer, uintptr_t offset, size_t length, uint32_t flags, void **actualPointer) {
	auto operandsOutcome = resolveMapMemory(memory_handle, space_handle,
			pointer, flags);
	if(!operandsOutcome)
		return translateError(operandsOutcome.error());
	auto operands = std::move(*operandsOutcome);

	auto mapResult = Thread::asyncBlockCurrent(
		operands.space->map(operands.slice, (VirtualAddr)pointer, offset, length,
				operands.mapFlags),
		getCurrentThread()->pagingWorkQueue().get()
	);
	if(!mapResult)
		return translateError(mapResult.error());

	*actualPointer = (void *)mapResult.value();
	return kHelErrNone;
}


HelError doSubmitMapMemory(HelHandle memoryHandle, HelHandle spaceHandle,
		smarter::shared_ptr<IpcQueue> queue, void *pointer, uintptr_t offset, size_t length,
		uint32_t flags, uintptr_t context) {
	auto operandsOutcome = resolveMapMemory(memoryHandle, spaceHandle,
			pointer, flags);
	if(!operandsOutcome)
		return translateError(operandsOutcome.error());

	if(!queue->validSize(ipcSourceSize(sizeof(HelPointerResult))))
		return kHelErrQueueTooSmall;

	[](MapMemoryOperands operands, smarter::shared_ptr<IpcQueue> queue,
			VirtualAddr pointer, uintptr_t offset, size_t length, uintptr_t context,
			enable_detached_coroutine) -> void {
		auto mapResult = co_await onExceptionalWq(operands.space->map(
				operands.slice, pointer, offset, length, operands.mapFlags));

		HelPointerResult helResult;
		if(!mapResult) {
			helResult = {.error = translateError(mapResult.error()), .reserved = {},
					.pointer = nullptr};
		}else{
			helResult = {.error = kHelErrNone, .reserved = {},
					.pointer = reinterpret_cast<void *>(mapResult.value())};
		}
		QueueSource ipcSource{&helResult, sizeof(HelPointerResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	}(std::move(*operandsOutcome), std::move(queue),
			reinterpret_cast<VirtualAddr>(pointer), offset, length, context,
			enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});

	return kHelErrNone;
}

HelError doSubmitProtectMemory(HelHandle space_handle, smarter::shared_ptr<IpcQueue> queue,
		void *pointer, size_t length, uint32_t flags, uintptr_t context) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	uint32_t protectFlags = 0;
	if(flags & kHelMapProtRead)
		protectFlags |= AddressSpace::kMapProtRead;
	if(flags & kHelMapProtWrite)
		protectFlags |= AddressSpace::kMapProtWrite;
	if(flags & kHelMapProtExecute)
		protectFlags |= AddressSpace::kMapProtExecute;

	smarter::shared_ptr<AddressSpace, BindableHandle> space;
	if(space_handle == kHelNullHandle) {
		space = this_thread->getAddressSpace().lock();
	}else{
		auto spaceOutcome = this_universe->resolveObject<DescriptorType::addressSpace>(space_handle, kHelRightGrant);
		if(!spaceOutcome)
			return translateError(spaceOutcome.error());
		space = std::move(*spaceOutcome);
	}

	// IpcQueue::create() guarantees that a HelSimpleResult fits into a chunk.

	[](smarter::shared_ptr<Thread> thisThread,
			smarter::shared_ptr<AddressSpace, BindableHandle> space,
			smarter::shared_ptr<IpcQueue> queue,
			VirtualAddr pointer, size_t length,
			uint32_t protectFlags, uintptr_t context,
			enable_detached_coroutine) -> void {
		auto outcome = co_await onExceptionalWq(space->protect(pointer, length, protectFlags));

		HelSimpleResult helResult{
			.error = outcome ? kHelErrNone : translateError(outcome.error()),
			.reserved = {},
		};
		QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	}(this_thread.lock(), std::move(space), std::move(queue), reinterpret_cast<VirtualAddr>(pointer),
			length, protectFlags, context,
			enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});

	return kHelErrNone;
}

namespace {

// Descriptors of an unmapping operation, as resolved from the syscall arguments.
struct UnmapMemoryOperands {
	smarter::shared_ptr<VirtualSpace, BindableHandle> space;
};

std::expected<UnmapMemoryOperands, Error> resolveUnmapMemory(HelHandle space_handle) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	smarter::shared_ptr<VirtualSpace, BindableHandle> space;

	if(space_handle == kHelNullHandle) {
		space = this_thread->getAddressSpace().lock();
	}else{
		auto spaceOutcome = this_universe->inspectDescriptor(space_handle,
				[&](const DescriptorView &desc) -> std::expected<void, Error> {
			if(desc.is<DescriptorType::addressSpace>()) {
				auto addressSpaceOutcome = desc.resolveObject<DescriptorType::addressSpace>(kHelRightGrant);
				if(!addressSpaceOutcome)
					return std::unexpected{addressSpaceOutcome.error()};
				space = std::move(*addressSpaceOutcome);
				return {};
			}else if(desc.is<DescriptorType::virtualizedSpace>()) {
				auto vspaceOutcome = desc.resolveObject<DescriptorType::virtualizedSpace>(kHelRightGrant);
				if(!vspaceOutcome)
					return std::unexpected{vspaceOutcome.error()};
				space = std::move(*vspaceOutcome);
				return {};
			}else if(desc.is<DescriptorType::dmaSpace>()) {
				auto dmaOutcome = desc.resolveObject<DescriptorType::dmaSpace>(kHelRightGrant);
				if(!dmaOutcome)
					return std::unexpected{dmaOutcome.error()};
				space = std::move(*dmaOutcome);
				return {};
			}

			return std::unexpected{Error::badDescriptor};
		});
		if(!spaceOutcome)
			return std::unexpected{spaceOutcome.error()};
	}

	return UnmapMemoryOperands{std::move(space)};
}

} // namespace

HelError helUnmapMemory(HelHandle space_handle, void *pointer, size_t length) {
	auto operandsOutcome = resolveUnmapMemory(space_handle);
	if(!operandsOutcome)
		return translateError(operandsOutcome.error());
	auto operands = std::move(*operandsOutcome);

	auto outcome = Thread::asyncBlockCurrent(
		operands.space->unmap((VirtualAddr)pointer, length),
		getCurrentThread()->pagingWorkQueue().get()
	);
	if(!outcome)
		return translateError(outcome.error());

	return kHelErrNone;
}


HelError doSubmitUnmapMemory(HelHandle spaceHandle, smarter::shared_ptr<IpcQueue> queue,
		void *pointer, size_t length, uintptr_t context) {
	auto operandsOutcome = resolveUnmapMemory(spaceHandle);
	if(!operandsOutcome)
		return translateError(operandsOutcome.error());

	// IpcQueue::create() guarantees that a HelSimpleResult fits into a chunk.

	[](UnmapMemoryOperands operands, smarter::shared_ptr<IpcQueue> queue,
			VirtualAddr pointer, size_t length, uintptr_t context,
			enable_detached_coroutine) -> void {
		auto outcome = co_await onExceptionalWq(operands.space->unmap(pointer, length));

		HelSimpleResult helResult{
			.error = outcome ? kHelErrNone : translateError(outcome.error()),
			.reserved = {},
		};
		QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	}(std::move(*operandsOutcome), std::move(queue),
			reinterpret_cast<VirtualAddr>(pointer), length, context,
			enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});

	return kHelErrNone;
}

HelError doSubmitSynchronizeSpace(HelHandle spaceHandle, smarter::shared_ptr<IpcQueue> queue,
		void *pointer, size_t length, uintptr_t context) {
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	smarter::shared_ptr<AddressSpace, BindableHandle> space;
	if(spaceHandle == kHelNullHandle) {
		space = thisThread->getAddressSpace().lock();
	}else{
		auto spaceOutcome = thisUniverse->resolveObject<DescriptorType::addressSpace>(spaceHandle, kHelRightProvision);
		if(!spaceOutcome)
			return translateError(spaceOutcome.error());
		space = std::move(*spaceOutcome);
	}

	// IpcQueue::create() guarantees that a HelSimpleResult fits into a chunk.

	[] (smarter::shared_ptr<Thread> thisThread,
			smarter::shared_ptr<AddressSpace, BindableHandle> space,
			void *pointer, size_t length,
			smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
			enable_detached_coroutine) -> void {
		auto outcome = co_await onExceptionalWq(space->synchronize((VirtualAddr)pointer, length));

		HelSimpleResult helResult{
			.error = outcome ? kHelErrNone : translateError(outcome.error()),
			.reserved = {},
		};
		QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	}(thisThread.lock(), std::move(space), pointer, length, std::move(queue), context,
		enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});

	return kHelErrNone;
}

HelError helPointerPhysical(HelHandle spaceHandle, const void *pointer, uintptr_t *physical) {
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	smarter::shared_ptr<AddressSpace, BindableHandle> space;
	smarter::shared_ptr<DmaSpace, BindableHandle> dmaSpace;

	if(spaceHandle == kHelNullHandle) {
		space = thisThread->getAddressSpace().lock();
	}else{
		auto spaceOutcome = thisUniverse->inspectDescriptor(spaceHandle,
				[&](const DescriptorView &desc) -> std::expected<void, Error> {
			if(desc.is<DescriptorType::addressSpace>()) {
				auto addressSpaceOutcome = desc.resolveObject<DescriptorType::addressSpace>(kHelRightProvision);
				if(!addressSpaceOutcome)
					return std::unexpected{addressSpaceOutcome.error()};
				space = std::move(*addressSpaceOutcome);
				return {};
			} else if(desc.is<DescriptorType::dmaSpace>()) {
				auto dmaOutcome = desc.resolveObject<DescriptorType::dmaSpace>(kHelRightProvision);
				if(!dmaOutcome)
					return std::unexpected{dmaOutcome.error()};
				dmaSpace = std::move(*dmaOutcome);
				return {};
			}
			return std::unexpected{Error::badDescriptor};
		});
		if(!spaceOutcome)
			return translateError(spaceOutcome.error());
	}

	auto disp = (reinterpret_cast<uintptr_t>(pointer) & (kPageSize - 1));
	auto pageAddress = reinterpret_cast<VirtualAddr>(pointer) - disp;

	frg::expected<Error, PhysicalAddr> physicalOrError;
	if (space) {
		physicalOrError = space->retrievePhysical(pageAddress);
	} else {
		physicalOrError = dmaSpace->retrievePhysical(pageAddress);
	}
	if(!physicalOrError)
		return translateError(physicalOrError.error());

	*physical = physicalOrError.value() + disp;

	return kHelErrNone;
}

HelError doSubmitReadMemory(HelHandle handle, smarter::shared_ptr<IpcQueue> queue,
		uintptr_t address, size_t length, void *buffer, uintptr_t context) {
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	AnyDescriptor descriptor;
	auto wrapper = thisUniverse->getDescriptor(handle);
	if(!wrapper)
		return kHelErrNoDescriptor;
	descriptor = std::move(*wrapper);

	// IpcQueue::create() guarantees that a HelSimpleResult fits into a chunk.

	auto readMemoryView = [] (smarter::shared_ptr<Thread> submitThread,
			smarter::shared_ptr<MemoryView> view,
			uintptr_t address, size_t length, void *buffer,
			smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
			enable_detached_coroutine) -> void {
		// Make sure that the pointer arithmetic below does not overflow.
		uintptr_t limit;
		if(!(frg::safe_int{reinterpret_cast<uintptr_t>(buffer)} + frg::safe_int{length}).into(limit)) {
			HelSimpleResult helResult{.error = kHelErrIllegalArgs, .reserved = {}};
			QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
			co_await queue->submit(&ipcSource, context);
			co_return;
		}
		(void)limit;

		Error error = Error::success;
		{
			char temp[4096]; // TODO: Use a temporarily allocated page?
			size_t progress = 0;
			while(progress < length) {
				auto chunk = frg::min(length - progress, size_t{4096});
				auto copyOutcome = co_await onExceptionalWq(view->copyFrom(address + progress, temp, chunk,
						fetchNone, {}));
				if(!copyOutcome) {
					error = copyOutcome.error();
					break;
				}

				if(!writeUserMemory(reinterpret_cast<char *>(buffer) + progress, temp, chunk)) {
					error = Error::fault;
					break;
				}
				progress += chunk;
			}
		}

		HelSimpleResult helResult{.error = translateError(error), .reserved = {}};
		QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	};

	auto readVirtualSpace = []<typename Space, typename Token> (
			smarter::shared_ptr<Space, Token> space,
			uintptr_t address, size_t length, void *buffer,
			smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
			enable_detached_coroutine) -> void {
		// Make sure that the pointer arithmetic below does not overflow.
		uintptr_t limit;
		if(!(frg::safe_int{reinterpret_cast<uintptr_t>(buffer)} + frg::safe_int{length}).into(limit)) {
			HelSimpleResult helResult{.error = kHelErrIllegalArgs, .reserved = {}};
			QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
			co_await queue->submit(&ipcSource, context);
			co_return;
		}
		(void)limit;

		Error error = Error::success;
		{
			char temp[4096]; // TODO: Use a temporarily allocated page?
			size_t progress = 0;
			while(progress < length) {
				auto chunk = frg::min(length - progress, size_t{4096});

				auto outcome = co_await onExceptionalWq(space->readSpace(address + progress, temp, chunk));
				if(!outcome) {
					error = outcome.error();
					break;
				}

				if(!writeUserMemory(reinterpret_cast<char *>(buffer) + progress, temp, chunk)) {
					error = Error::fault;
					break;
				}
				progress += chunk;
			}
		}

		HelSimpleResult helResult{.error = translateError(error), .reserved = {}};
		QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	};

	if(descriptor.is<DescriptorType::memoryView>()) {
		auto viewOutcome = descriptor.resolveObject<DescriptorType::memoryView>(kHelRightRead);
		if(!viewOutcome)
			return translateError(viewOutcome.error());
		readMemoryView(thisThread.lock(),
				std::move(*viewOutcome), address, length, buffer, std::move(queue), context,
				enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});
	}else if(descriptor.is<DescriptorType::addressSpace>()) {
		auto spaceOutcome = descriptor.resolveObject<DescriptorType::addressSpace>(kHelRightRead);
		if(!spaceOutcome)
			return translateError(spaceOutcome.error());
		readVirtualSpace(
				std::move(*spaceOutcome), address, length, buffer, std::move(queue), context,
				enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});
	}else if(descriptor.is<DescriptorType::thread>()) {
		auto threadOutcome = descriptor.resolveObject<DescriptorType::thread>(kHelRightRead);
		if(!threadOutcome)
			return translateError(threadOutcome.error());
		auto space = (*threadOutcome)->getAddressSpace().lock();
		assert(space);
		readVirtualSpace(
				std::move(space), address, length, buffer, std::move(queue), context,
				enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});
	}else if(descriptor.is<DescriptorType::virtualizedSpace>()) {
		auto vspaceOutcome = descriptor.resolveObject<DescriptorType::virtualizedSpace>(kHelRightRead);
		if(!vspaceOutcome)
			return translateError(vspaceOutcome.error());
		readVirtualSpace(
				std::move(*vspaceOutcome), address, length, buffer, std::move(queue), context,
				enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});
	}else{
		return kHelErrBadDescriptor;
	}

	return kHelErrNone;
}

HelError doSubmitWriteMemory(HelHandle handle, smarter::shared_ptr<IpcQueue> queue,
		uintptr_t address, size_t length, const void *buffer, uintptr_t context) {
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	AnyDescriptor descriptor;
	auto wrapper = thisUniverse->getDescriptor(handle);
	if(!wrapper)
		return kHelErrNoDescriptor;
	descriptor = std::move(*wrapper);

	// IpcQueue::create() guarantees that a HelSimpleResult fits into a chunk.

	auto writeMemoryView = [] (smarter::shared_ptr<Thread> submitThread,
			smarter::shared_ptr<MemoryView> view,
			uintptr_t address, size_t length, const void *buffer,
			smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
			enable_detached_coroutine) -> void {
		// Make sure that the pointer arithmetic below does not overflow.
		uintptr_t limit;
		if(!(frg::safe_int{reinterpret_cast<uintptr_t>(buffer)} + frg::safe_int{length}).into(limit)) {
			HelSimpleResult helResult{.error = kHelErrIllegalArgs, .reserved = {}};
			QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
			co_await queue->submit(&ipcSource, context);
			co_return;
		}
		(void)limit;

		Error error = Error::success;
		{
			char temp[4096]; // TODO: Use a temporarily allocated page?
			size_t progress = 0;
			while(progress < length) {
				auto chunk = frg::min(length - progress, size_t{4096});

				if(!readUserMemory(temp,
						reinterpret_cast<const char *>(buffer) + progress, chunk)) {
					error = Error::fault;
					break;
				}

				auto copyOutcome = co_await onExceptionalWq(view->copyTo(address + progress, temp, chunk,
						fetchNone, {}));
				if(!copyOutcome) {
					error = copyOutcome.error();
					break;
				}
				progress += chunk;
			}
		}

		HelSimpleResult helResult{.error = translateError(error), .reserved = {}};
		QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	};

	auto writeVirtualSpace = []<typename Space, typename Token> (
			smarter::shared_ptr<Space, Token> space,
			uintptr_t address, size_t length, const void *buffer,
			smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
			enable_detached_coroutine) -> void {
		// Make sure that the pointer arithmetic below does not overflow.
		uintptr_t limit;
		if(!(frg::safe_int{reinterpret_cast<uintptr_t>(buffer)} + frg::safe_int{length}).into(limit)) {
			HelSimpleResult helResult{.error = kHelErrIllegalArgs, .reserved = {}};
			QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
			co_await queue->submit(&ipcSource, context);
			co_return;
		}
		(void)limit;

		Error error = Error::success;
		{
			char temp[4096]; // TODO: Use a temporarily allocated page?
			size_t progress = 0;
			while(progress < length) {
				auto chunk = frg::min(length - progress, size_t{4096});

				if(!readUserMemory(temp,
						reinterpret_cast<const char *>(buffer) + progress, chunk)) {
					error = Error::fault;
					break;
				}

				auto outcome = co_await onExceptionalWq(space->writeSpace(address + progress, temp, chunk));
				if(!outcome) {
					error = outcome.error();
					break;
				}
				progress += chunk;
			}
		}

		HelSimpleResult helResult{.error = translateError(error), .reserved = {}};
		QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	};

	if(descriptor.is<DescriptorType::memoryView>()) {
		auto viewOutcome = descriptor.resolveObject<DescriptorType::memoryView>(kHelRightWrite);
		if(!viewOutcome)
			return translateError(viewOutcome.error());
		writeMemoryView(thisThread.lock(),
				std::move(*viewOutcome), address, length, buffer, std::move(queue), context,
				enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});
	}else if(descriptor.is<DescriptorType::addressSpace>()) {
		auto spaceOutcome = descriptor.resolveObject<DescriptorType::addressSpace>(kHelRightWrite);
		if(!spaceOutcome)
			return translateError(spaceOutcome.error());
		writeVirtualSpace(
				std::move(*spaceOutcome), address, length, buffer, std::move(queue), context,
				enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});
	}else if(descriptor.is<DescriptorType::thread>()) {
		auto threadOutcome = descriptor.resolveObject<DescriptorType::thread>(kHelRightWrite);
		if(!threadOutcome)
			return translateError(threadOutcome.error());
		auto space = (*threadOutcome)->getAddressSpace().lock();
		assert(space);
		writeVirtualSpace(
				std::move(space), address, length, buffer, std::move(queue), context,
				enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});
	}else if(descriptor.is<DescriptorType::virtualizedSpace>()) {
		auto vspaceOutcome = descriptor.resolveObject<DescriptorType::virtualizedSpace>(kHelRightWrite);
		if(!vspaceOutcome)
			return translateError(vspaceOutcome.error());
		writeVirtualSpace(
				std::move(*vspaceOutcome), address, length, buffer, std::move(queue), context,
				enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});
	}else{
		return kHelErrBadDescriptor;
	}

	return kHelErrNone;
}

HelError helMemoryInfo(HelHandle handle, size_t *size) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto memoryOutcome = this_universe->resolveObject<DescriptorType::memoryView>(handle, kHelRightNull);
	if(!memoryOutcome)
		return translateError(memoryOutcome.error());
	auto memory = std::move(*memoryOutcome);

	*size = memory->getLength();
	return kHelErrNone;
}

HelError doSubmitManageMemory(HelHandle handle, smarter::shared_ptr<IpcQueue> queue, uintptr_t context) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto memoryOutcome = this_universe->resolveObject<DescriptorType::memoryView>(handle, kHelRightManage);
	if(!memoryOutcome)
		return translateError(memoryOutcome.error());
	auto memory = std::move(*memoryOutcome);

	if(!queue->validSize(ipcSourceSize(sizeof(HelManageResult))))
		return kHelErrQueueTooSmall;

	[](smarter::shared_ptr<IpcQueue> queue,
			smarter::shared_ptr<MemoryView> memory,
			uintptr_t context,
			enable_detached_coroutine) -> void {
		auto resultOrError = co_await memory->pollNotification();

		HelManageResult helResult;
		if(!resultOrError) {
			helResult = HelManageResult{
				translateError(resultOrError.error()), 0, 0, 0
			};
		} else {
			auto result = resultOrError.value();
			int manageRequest = 0;
			switch (result.type) {
				case ManageRequest::null:
					// This should not be returned from pollNotification().
					break;
				case ManageRequest::initialize:
					manageRequest = kHelManageInitialize;
					break;
				case ManageRequest::writeback:
					manageRequest = kHelManageWriteback;
					break;
			}
			assert(manageRequest); // The switch needs to be exhaustive.
			helResult = HelManageResult{
				translateError(Error::success), manageRequest, result.offset, result.size
			};
		}
		QueueSource ipcSource{&helResult, sizeof(HelManageResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	}(std::move(queue), std::move(memory), context,
		enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});

	return kHelErrNone;
}

HelError helUpdateMemory(HelHandle handle, int type,
		uintptr_t offset, size_t length) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto memoryOutcome = this_universe->resolveObject<DescriptorType::memoryView>(handle, kHelRightManage);
	if(!memoryOutcome)
		return translateError(memoryOutcome.error());
	auto memory = std::move(*memoryOutcome);

	Error error;
	switch(type) {
	case kHelManageInitialize:
		error = memory->updateRange(ManageRequest::initialize, offset, length);
		break;
	case kHelManageWriteback:
		error = memory->updateRange(ManageRequest::writeback, offset, length);
		break;
	case kHelUpdateMarkDirty:
		error = memory->markDirtyRange(offset, length);
		break;
	default:
		return kHelErrIllegalArgs;
	}

	if(error == Error::illegalObject)
		return kHelErrUnsupportedOperation;
	return translateError(error);
}

HelError doSubmitLockMemoryView(HelHandle handle, smarter::shared_ptr<IpcQueue> queue,
		uintptr_t offset, size_t size, uintptr_t context) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto memoryOutcome = this_universe->resolveObject<DescriptorType::memoryView>(handle, kHelRightPin);
	if(!memoryOutcome)
		return translateError(memoryOutcome.error());
	auto memory = std::move(*memoryOutcome);

	if(!queue->validSize(ipcSourceSize(sizeof(HelHandleResult))))
		return kHelErrQueueTooSmall;

	[](smarter::weak_ptr<thor::Universe> weakUniverse,
			smarter::shared_ptr<MemoryView> memory,
			smarter::shared_ptr<IpcQueue> queue,
			uintptr_t offset, size_t size,
			uintptr_t context,
			enable_detached_coroutine) -> void {
		MemoryViewLockHandle lockHandle{memory, offset, size};
		lockHandle.acquire();
		if(!lockHandle) {
			// TODO: Return a better error.
			HelHandleResult helResult{.error = kHelErrFault};
			QueueSource ipcSource{&helResult, sizeof(HelHandleResult), nullptr};
			co_await queue->submit(&ipcSource, context);
			co_return;
		}

		// Touch the memory range.
		// TODO: this should be optional (it is only really useful for no-backing mappings).
		auto touchOutcome = co_await onExceptionalWq(memory->touchFullRange(offset, size, fetchRequireMutable, {}));
		if(!touchOutcome) {
			HelHandleResult helResult{.error = translateError(touchOutcome.error())};
			QueueSource ipcSource{&helResult, sizeof(HelHandleResult), nullptr};
			co_await queue->submit(&ipcSource, context);
			co_return;
		}

		// Attach the descriptor.
		auto universe = weakUniverse.lock();
		if (!universe) {
			HelHandleResult helResult{.error = kHelErrThreadTerminated};
			QueueSource ipcSource{&helResult, sizeof(HelHandleResult), nullptr};
			co_await queue->submit(&ipcSource, context);
			co_return;
		}

		auto lockOutcome = NamedMemoryViewLock::create(std::move(lockHandle));
		if(!lockOutcome)
			panicLogger() << "thor: Failed to create memory view lock" << frg::endlog;
		auto handleOutcome = universe->attachDescriptor(
			AnyDescriptor::make<DescriptorType::memoryViewLock>(std::move(*lockOutcome), kHelRightNull)
		);
		if(!handleOutcome) {
			HelHandleResult helResult{.error = translateError(handleOutcome.error())};
			QueueSource ipcSource{&helResult, sizeof(HelHandleResult), nullptr};
			co_await queue->submit(&ipcSource, context);
			co_return;
		}

		HelHandleResult helResult{.error = kHelErrNone, .handle = *handleOutcome};
		QueueSource ipcSource{&helResult, sizeof(HelHandleResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	}(this_universe.lock(), std::move(memory), std::move(queue),
		offset, size, context,
		enable_detached_coroutine{this_thread->mainWorkQueue().lock()});

	return kHelErrNone;
}

HelError helLoadahead(HelHandle handle, uintptr_t offset, size_t length) {
	if (offset & (kPageSize - 1))
		return kHelErrIllegalArgs;
	if (length & (kPageSize - 1))
		return kHelErrIllegalArgs;

	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto memoryOutcome = this_universe->resolveObject<DescriptorType::memoryView>(handle, kHelRightProvision);
	if(!memoryOutcome)
		return translateError(memoryOutcome.error());

/*	auto handle_load = smarter::allocate_shared<AsyncInitiateLoad>(*kernelAlloc,
			NullCompleter(), offset, length);
	{
		// TODO: protect memory object with a guard
		memory->submitInitiateLoad(std::move(handle_load));
	}*/

	return kHelErrNone;
}

std::atomic<unsigned int> globalNextCpu = 0;

HelError helCreateThread(HelHandle hierarchy_handle, HelHandle universe_handle,
		HelHandle space_handle, void *ip, void *sp, uint32_t flags, HelHandle *handle) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	if(flags & ~(kHelThreadStopped))
		return kHelErrIllegalArgs;

	smarter::shared_ptr<Universe> universe;
	if(universe_handle == kHelNullHandle) {
		universe = this_thread->getUniverse().lock();
	}else{
		auto universeOutcome = this_universe->resolveObject<DescriptorType::universe>(universe_handle, kHelRightGrant | kHelRightTake | kHelRightAssign);
		if(!universeOutcome)
			return translateError(universeOutcome.error());
		universe = smarter::rc_policy_downcast<smarter::default_rc_policy>(std::move(*universeOutcome));
	}

	smarter::shared_ptr<AddressSpace, BindableHandle> space;
	if(space_handle == kHelNullHandle) {
		space = this_thread->getAddressSpace().lock();
	}else{
		auto spaceOutcome = this_universe->resolveObject<DescriptorType::addressSpace>(
			space_handle, kHelRightRead | kHelRightWrite | kHelRightAssign
		);
		if(!spaceOutcome)
			return translateError(spaceOutcome.error());
		space = std::move(*spaceOutcome);
	}

	auto hierarchyOutcome = this_universe->resolveObject<DescriptorType::hierarchy>(
		hierarchy_handle, kHelRightProvision
	);
	if(!hierarchyOutcome)
		return translateError(hierarchyOutcome.error());

	AbiParameters params;
	params.ip = (uintptr_t)ip;
	params.sp = (uintptr_t)sp;

	auto threadOutcome = Thread::create(std::move(*hierarchyOutcome), std::move(universe),
			std::move(space), params);
	if(!threadOutcome)
		return translateError(threadOutcome.error());
	auto new_thread = std::move(*threadOutcome);

	// Adding a large prime (coprime to getCpuCount()) should yield a good distribution.
	auto cpuIndex = globalNextCpu.fetch_add(4099, std::memory_order_relaxed) % getCpuCount();
//	infoLogger() << "thor: New thread on CPU #" << cpu << frg::endlog;
	auto *cpu = getCpuData(cpuIndex);
	LoadBalancer::singleton().connect(new_thread.get(), cpu);
	Scheduler::associate(new_thread.get(), &localScheduler.get(cpu));
	Scheduler::resume(new_thread.get());
	if(!(flags & kHelThreadStopped)) {
		if(auto e = Thread::resumeOther(smarter::rc_policy_downcast<smarter::default_rc_policy>(new_thread)); e != Error::success)
			panicLogger() << "thor: Failed to resume new thread" << frg::endlog;
	}

	auto handleOutcome = this_universe->attachDescriptor(
		AnyDescriptor::make<DescriptorType::thread>(
			std::move(new_thread),
			kHelRightRead | kHelRightWrite | kHelRightWait | kHelRightSignal | kHelRightManage
		)
	);
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*handle = *handleOutcome;

	return kHelErrNone;
}

HelError helQueryThreadStats(HelHandle handle, HelThreadStats *user_stats) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	smarter::shared_ptr<Thread> thread;
	if(handle == kHelThisThread) {
		thread = this_thread.lock();
	}else{
		auto threadOutcome = this_universe->resolveObject<DescriptorType::thread>(handle, kHelRightNull);
		if(!threadOutcome)
			return translateError(threadOutcome.error());
		thread = smarter::rc_policy_downcast<smarter::default_rc_policy>(std::move(*threadOutcome));
	}

	HelThreadStats stats;
	memset(&stats, 0, sizeof(HelThreadStats));
	stats.userTime = thread->runTime();

	if(!writeUserObject(user_stats, stats))
		return kHelErrFault;

	return kHelErrNone;
}

HelError helSetPriority(HelHandle handle, int priority) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	smarter::shared_ptr<Thread> thread;
	if(handle == kHelThisThread) {
		thread = this_thread.lock();
	}else{
		auto threadOutcome = this_universe->resolveObject<DescriptorType::thread>(handle, kHelRightManage);
		if(!threadOutcome)
			return translateError(threadOutcome.error());
		thread = smarter::rc_policy_downcast<smarter::default_rc_policy>(std::move(*threadOutcome));
	}

	if(auto e = Thread::setPriorityOther(thread, priority); !e)
		return translateError(e.error());

	return kHelErrNone;
}

HelError helYield() {
	Thread::deferCurrent();

	return kHelErrNone;
}

HelError doSubmitObserve(HelHandle handle, smarter::shared_ptr<IpcQueue> queue,
		uintptr_t context) {
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	auto threadOutcome = thisUniverse->resolveObject<DescriptorType::thread>(handle, kHelRightWait);
	if(!threadOutcome)
		return translateError(threadOutcome.error());
	auto thread = smarter::rc_policy_downcast<smarter::default_rc_policy>(std::move(*threadOutcome));

	if(!queue->validSize(ipcSourceSize(sizeof(HelObserveResult))))
		return kHelErrQueueTooSmall;

	[] (smarter::shared_ptr<Thread> thread,
			smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
			enable_detached_coroutine) -> void {
		auto [error, interrupt] = co_await thread->observe();

		HelObserveResult helResult{translateError(error), 0};
		if(interrupt == kIntrNull) {
			helResult.observation = kHelObserveNull;
		}else if(interrupt == kIntrDivByZero) {
			helResult.observation = kHelObserveDivByZero;
		}else if(interrupt == kIntrRequested) {
			helResult.observation = kHelObserveInterrupt;
		}else if(interrupt == kIntrPanic) {
			helResult.observation = kHelObservePanic;
		}else if(interrupt == kIntrBreakpoint) {
			helResult.observation = kHelObserveBreakpoint;
		}else if(interrupt == kIntrPageFault) {
			helResult.observation = kHelObservePageFault;
		}else if(interrupt == kIntrGeneralFault) {
			helResult.observation = kHelObserveGeneralFault;
		}else if(interrupt == kIntrIllegalInstruction) {
			helResult.observation = kHelObserveIllegalInstruction;
		}else if(interrupt == kIntrKilled) {
			helResult.observation = kHelObserveKill;
		}else if(interrupt >= kIntrSuperCall) {
			helResult.observation = kHelObserveSuperCall + (interrupt - kIntrSuperCall);
		}else{
			thor::panicLogger() << "Unexpected interrupt" << frg::endlog;
			__builtin_unreachable();
		}
		QueueSource ipcSource{&helResult, sizeof(HelObserveResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	}(std::move(thread), std::move(queue), context,
		enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});

	return kHelErrNone;
}

HelError helKillThread(HelHandle handle) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto threadOutcome = this_universe->resolveObject<DescriptorType::thread>(handle, kHelRightManage);
	if(!threadOutcome)
		return translateError(threadOutcome.error());
	auto thread = smarter::rc_policy_downcast<smarter::default_rc_policy>(std::move(*threadOutcome));

	Thread::killOther(thread);

	return kHelErrNone;
}

HelError helInterruptThread(HelHandle handle) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto threadOutcome = this_universe->resolveObject<DescriptorType::thread>(handle, kHelRightSignal);
	if(!threadOutcome)
		return translateError(threadOutcome.error());
	auto thread = smarter::rc_policy_downcast<smarter::default_rc_policy>(std::move(*threadOutcome));

	Thread::interruptOther(thread);

	return kHelErrNone;
}

HelError helResume(HelHandle handle) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto threadOutcome = this_universe->resolveObject<DescriptorType::thread>(handle, kHelRightManage);
	if(!threadOutcome)
		return translateError(threadOutcome.error());
	auto thread = smarter::rc_policy_downcast<smarter::default_rc_policy>(std::move(*threadOutcome));

	return translateError(Thread::resumeOther(thread));
}

HelError helLoadRegisters(HelHandle handle, int set, void *image) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	smarter::shared_ptr<Thread> thread;
	smarter::shared_ptr<VirtualizedCpu> vcpu;
	smarter::shared_ptr<Thread, ActiveHandle> activeThread;
	auto outcome = this_universe->inspectDescriptor(handle,
			[&](const DescriptorView &desc) -> std::expected<void, Error> {
		if(desc.is<DescriptorType::thread>()) {
			auto threadOutcome = desc.resolveObject<DescriptorType::thread>(kHelRightRead);
			if(!threadOutcome)
				return std::unexpected{threadOutcome.error()};
			activeThread = std::move(*threadOutcome);
		} else if(desc.is<DescriptorType::virtualizedCpu>()) {
			auto vcpuOutcome = desc.resolveObject<DescriptorType::virtualizedCpu>(kHelRightRead);
			if(!vcpuOutcome)
				return std::unexpected{vcpuOutcome.error()};
			vcpu = std::move(*vcpuOutcome);
		}else{
			return std::unexpected{Error::badDescriptor};
		}
		return {};
	});
	if(!outcome)
		return translateError(outcome.error());

	if(activeThread)
		thread = smarter::rc_policy_downcast<smarter::default_rc_policy>(activeThread);

	VirtualizedCpu::UseGuard vcpuGuard{vcpu.get()};
	if(vcpu && !vcpuGuard)
		return kHelErrIllegalState;

	if(set == kHelRegsProgram) {
		if(!thread) {
			return kHelErrIllegalArgs;
		}
		uintptr_t regs[2];
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
			regs[0] = *executor->ip();
			regs[1] = *executor->sp();
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
		if(!writeUserArray(reinterpret_cast<uintptr_t *>(image), regs, 2))
			return kHelErrFault;
	}else if(set == kHelRegsGeneral) {
		if(!thread) {
			return kHelErrIllegalArgs;
		}
#if defined(__x86_64__)
		uintptr_t regs[15];
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
			regs[0] = executor->general()->rax;
			regs[1] = executor->general()->rbx;
			regs[2] = executor->general()->rcx;
			regs[3] = executor->general()->rdx;
			regs[4] = executor->general()->rdi;
			regs[5] = executor->general()->rsi;
			regs[6] = executor->general()->r8;
			regs[7] = executor->general()->r9;
			regs[8] = executor->general()->r10;
			regs[9] = executor->general()->r11;
			regs[10] = executor->general()->r12;
			regs[11] = executor->general()->r13;
			regs[12] = executor->general()->r14;
			regs[13] = executor->general()->r15;
			regs[14] = executor->general()->rbp;
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
		if(!writeUserArray(reinterpret_cast<uintptr_t *>(image), regs, 15))
			return kHelErrFault;
#elif defined(__aarch64__)
		uintptr_t regs[31];
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
			for (int i = 0; i < 31; i++)
				regs[i] = executor->general()->x[i];
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
		if(!writeUserArray(reinterpret_cast<uintptr_t *>(image), regs, 31))
			return kHelErrFault;
#elif defined(__riscv) && __riscv_xlen == 64
		uintptr_t regs[30];
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
			regs[0] = executor->general()->x(1);
			// Skip x(2) as it corresponds to sp.
			for (int i = 1; i < 30; i++)
				regs[i] = executor->general()->x(i + 2);
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
		if(!writeUserArray(reinterpret_cast<uintptr_t *>(image), regs, 30))
			return kHelErrFault;
#else
		return kHelErrUnsupportedOperation;
#endif
	}else if(set == kHelRegsThread) {
		if(!thread) {
			return kHelErrIllegalArgs;
		}
#if defined(__x86_64__)
		uintptr_t regs[2];
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
			regs[0] = executor->general()->clientFs;
			regs[1] = executor->general()->clientGs;
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
		if(!writeUserArray(reinterpret_cast<uintptr_t *>(image), regs, 2))
			return kHelErrFault;
#elif defined(__aarch64__)
		uintptr_t regs[1];
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
			regs[0] = executor->general()->tpidr_el0;
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
		if(!writeUserArray(reinterpret_cast<uintptr_t *>(image), regs, 1))
			return kHelErrFault;
#elif defined(__riscv) && __riscv_xlen == 64
		uintptr_t regs[1];
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
			regs[0] = executor->general()->tp();
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
		if(!writeUserArray(reinterpret_cast<uintptr_t *>(image), regs, 1))
			return kHelErrFault;
#else
		return kHelErrUnsupportedOperation;
#endif
	}else if(set == kHelRegsVirtualization) {
		if(!vcpu) {
			return kHelErrIllegalArgs;
		}
#ifdef __x86_64__
		HelX86VirtualizationRegs regs;
		memset(&regs, 0, sizeof(HelX86VirtualizationRegs));
		vcpu->loadRegs(&regs);
		if(!writeUserObject(reinterpret_cast<HelX86VirtualizationRegs *>(image), regs))
			return kHelErrFault;
#elif defined(__riscv) && __riscv_xlen == 64
		HelRiscv64VirtualizationRegs regs;
		memset(&regs, 0, sizeof(HelRiscv64VirtualizationRegs));
		vcpu->loadRegs(&regs);
		if(!writeUserObject(reinterpret_cast<HelRiscv64VirtualizationRegs *>(image), regs))
			return kHelErrFault;
#else
		return kHelErrNoHardwareSupport;
#endif
	}else if(set == kHelRegsVirtualizationBasic) {
		if(!vcpu) {
			return kHelErrIllegalArgs;
		}
#ifdef __x86_64__
		auto x86Vcpu = smarter::static_pointer_cast<X86VirtualizedCpu>(vcpu);
		HelX86VirtualizationBasicRegs regs;
		x86Vcpu->loadBasicRegs(&regs);
		if(!writeUserObject(reinterpret_cast<HelX86VirtualizationBasicRegs *>(image), regs))
			return kHelErrFault;
#else
		return kHelErrNoHardwareSupport;
#endif
	}else if(set == kHelRegsVirtualizationMsrs) {
		if(!vcpu) {
			return kHelErrIllegalArgs;
		}
#ifdef __x86_64__
		auto x86Vcpu = smarter::static_pointer_cast<X86VirtualizedCpu>(vcpu);
		HelX86VirtualizationMsrs msrs;
		memset(&msrs, 0, sizeof(HelX86VirtualizationMsrs));
		x86Vcpu->loadMsrs(&msrs);
		if(!writeUserObject(reinterpret_cast<HelX86VirtualizationMsrs *>(image), msrs))
			return kHelErrFault;
#else
		return kHelErrNoHardwareSupport;
#endif
	}else if(set == kHelRegsSimd) {
		if(!thread)
			return kHelErrIllegalArgs;

		size_t simdSize;
#if defined(__x86_64__)
		simdSize = Executor::determineSimdSize();
#elif defined(__aarch64__)
		simdSize = sizeof(FpRegisters);
#elif defined(__riscv) && __riscv_xlen == 64
		simdSize = Executor::fpStateSize;
#else
		return kHelErrUnsupportedOperation;
#endif

		frg::unique_memory<KernelAlloc> buffer{*kernelAlloc, simdSize};
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
#if defined(__x86_64__)
			memcpy(buffer.data(), executor->_fxState(), simdSize);
#elif defined(__aarch64__)
			memcpy(buffer.data(), executor->fp(), simdSize);
#elif defined(__riscv) && __riscv_xlen == 64
			memcpy(buffer.data(), executor->fpRegisters(), simdSize);
#else
			__builtin_trap(); // Should not be reached due to return above.
#endif
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
		if(!writeUserMemory(image, buffer.data(), simdSize))
			return kHelErrFault;
	}else if(set == kHelRegsSignal) {
		if(!thread) {
			return kHelErrIllegalArgs;
		}
#if defined(__x86_64__)
		uintptr_t regs[19];
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
			regs[0] = executor->general()->r8;
			regs[1] = executor->general()->r9;
			regs[2] = executor->general()->r10;
			regs[3] = executor->general()->r11;
			regs[4] = executor->general()->r12;
			regs[5] = executor->general()->r13;
			regs[6] = executor->general()->r14;
			regs[7] = executor->general()->r15;
			regs[8] = executor->general()->rdi;
			regs[9] = executor->general()->rsi;
			regs[10] = executor->general()->rbp;
			regs[11] = executor->general()->rbx;
			regs[12] = executor->general()->rdx;
			regs[13] = executor->general()->rax;
			regs[14] = executor->general()->rcx;
			regs[15] = *executor->sp();
			regs[16] = *executor->ip();
			regs[17] = *executor->rflags();
			regs[18] = *executor->cs();
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
		if(!writeUserArray(reinterpret_cast<uintptr_t *>(image), regs, 19))
			return kHelErrFault;
#elif defined(__aarch64__)
		uintptr_t regs[35];
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
			regs[0] = executor->general()->far;
			for (int i = 0; i < 31; i++)
				regs[1 + i] = executor->general()->x[i];
			regs[32] = executor->general()->sp;
			regs[33] = executor->general()->elr;
			regs[34] = executor->general()->spsr;
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
		if(!writeUserArray(reinterpret_cast<uintptr_t *>(image), regs, 35))
			return kHelErrFault;
#elif defined(__riscv) && __riscv_xlen == 64
		uintptr_t regs[32];
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
			regs[0] = executor->general()->ip;
			for(int i = 1; i < 32; i++)
				regs[i] = executor->general()->x(i);
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
		if(!writeUserArray(reinterpret_cast<uintptr_t *>(image), regs, 32))
			return kHelErrFault;
#else
		return kHelErrUnsupportedOperation;
#endif
	}else if(set == kHelRegsPageFault) {
		if(!thread)
			return kHelErrIllegalArgs;

		auto infoOutcome = thread->getInterruptInfo();
		if (!infoOutcome)
			return translateError(infoOutcome.error());

		uintptr_t regs[2];
		regs[0] = infoOutcome->offendingAddress;

		switch (infoOutcome->pageFaultType) {
			case thor::PageFaultType::NotMapped:
				regs[1] = kHelPageFaultMapError;
				break;
			case thor::PageFaultType::BadPermissions:
				regs[1] = kHelPageFaultAccessError;
				break;
			case thor::PageFaultType::OutOfMemory:
				regs[1] = kHelPageFaultOutOfMemory;
				break;
			case thor::PageFaultType::NoBacking:
				regs[1] = kHelPageFaultNoBacking;
				break;
			case thor::PageFaultType::None:
				regs[1] = 0;
				break;
			default:
				infoLogger() << "hel: unhandled page fault type " << frg::hex_fmt{std::to_underlying(infoOutcome->pageFaultType)} << frg::endlog;
				regs[1] = 0;
				break;
		}

		if(!writeUserArray(reinterpret_cast<uintptr_t *>(image), regs, 2))
			return kHelErrFault;
	}else{
		return kHelErrIllegalArgs;
	}

	return kHelErrNone;
}

HelError helStoreRegisters(HelHandle handle, int set, const void *image) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	smarter::shared_ptr<Thread> thread;
	smarter::shared_ptr<VirtualizedCpu> vcpu;
	if(handle == kHelThisThread) {
		// FIXME: Properly handle this below.
		thread = this_thread.lock();
	}else{
		smarter::shared_ptr<Thread, ActiveHandle> activeThread;
		auto outcome = this_universe->inspectDescriptor(handle,
				[&](const DescriptorView &desc) -> std::expected<void, Error> {
			if(desc.is<DescriptorType::thread>()) {
				auto threadOutcome = desc.resolveObject<DescriptorType::thread>(kHelRightWrite);
				if(!threadOutcome)
					return std::unexpected{threadOutcome.error()};
				activeThread = std::move(*threadOutcome);
			}else if(desc.is<DescriptorType::virtualizedCpu>()) {
				auto vcpuOutcome = desc.resolveObject<DescriptorType::virtualizedCpu>(kHelRightWrite);
				if(!vcpuOutcome)
					return std::unexpected{vcpuOutcome.error()};
				vcpu = std::move(*vcpuOutcome);
			}else{
				return std::unexpected{Error::badDescriptor};
			}
			return {};
		});
		if(!outcome)
			return translateError(outcome.error());

		if(activeThread)
			thread = smarter::rc_policy_downcast<smarter::default_rc_policy>(activeThread);
	}

	VirtualizedCpu::UseGuard vcpuGuard{vcpu.get()};
	if(vcpu && !vcpuGuard)
		return kHelErrIllegalState;

	if(set == kHelRegsProgram) {
		if(!thread) {
			return kHelErrIllegalArgs;
		}
		uintptr_t regs[2];
		if(!readUserArray(reinterpret_cast<const uintptr_t *>(image), regs, 2))
			return kHelErrFault;
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
			*executor->ip() = regs[0];
			*executor->sp() = regs[1];
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
	}else if(set == kHelRegsGeneral) {
		if(!thread) {
			return kHelErrIllegalArgs;
		}
#if defined(__x86_64__)
		uintptr_t regs[15];
		if(!readUserArray(reinterpret_cast<const uintptr_t *>(image), regs, 15))
			return kHelErrFault;
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
			executor->general()->rax = regs[0];
			executor->general()->rbx = regs[1];
			executor->general()->rcx = regs[2];
			executor->general()->rdx = regs[3];
			executor->general()->rdi = regs[4];
			executor->general()->rsi = regs[5];
			executor->general()->r8 = regs[6];
			executor->general()->r9 = regs[7];
			executor->general()->r10 = regs[8];
			executor->general()->r11 = regs[9];
			executor->general()->r12 = regs[10];
			executor->general()->r13 = regs[11];
			executor->general()->r14 = regs[12];
			executor->general()->r15 = regs[13];
			executor->general()->rbp = regs[14];
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
#elif defined(__aarch64__)
		uintptr_t regs[31];
		if(!readUserArray(reinterpret_cast<const uintptr_t *>(image), regs, 31))
			return kHelErrFault;
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
			for (int i = 0; i < 31; i++)
				executor->general()->x[i] = regs[i];
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
#elif defined(__riscv) && __riscv_xlen == 64
		uintptr_t regs[30];
		if(!readUserArray(reinterpret_cast<const uintptr_t *>(image), regs, 30))
			return kHelErrFault;
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
			executor->general()->x(1) = regs[0];
			// Skip x(2) as it corresponds to sp.
			for (int i = 1; i < 30; i++)
				executor->general()->x(i + 2) = regs[i];
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
#else
		return kHelErrUnsupportedOperation;
#endif
	}else if(set == kHelRegsThread) {
		if(!thread) {
			return kHelErrIllegalArgs;
		}
#if defined(__x86_64__)
		uintptr_t regs[2];
		if(!readUserArray(reinterpret_cast<const uintptr_t *>(image), regs, 2))
			return kHelErrFault;
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
			executor->general()->clientFs = regs[0];
			executor->general()->clientGs = regs[1];
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
#elif defined(__aarch64__)
		uintptr_t regs[1];
		if(!readUserArray(reinterpret_cast<const uintptr_t *>(image), regs, 1))
			return kHelErrFault;
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
			executor->general()->tpidr_el0 = regs[0];
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
#elif defined(__riscv) && __riscv_xlen == 64
		uintptr_t regs[1];
		if(!readUserArray(reinterpret_cast<const uintptr_t *>(image), regs, 1))
			return kHelErrFault;
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
			executor->general()->tp() = regs[0];
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
#else
		return kHelErrUnsupportedOperation;
#endif
	}else if(set == kHelRegsDebug) {
#if 0 // x86_64
		// TODO: If we want to re-enable debug registers on x86_64, we have to validate
		//       that they only affect userspace and not the kernel.
		// FIXME: Make those registers thread-specific.
		uint32_t *reg;
		if(!readUserObject(reinterpret_cast<uint32_t *const *>(image), reg))
			return kHelErrFault;
		breakOnWrite(reg);
#else
		return kHelErrUnsupportedOperation;
#endif
	}else if(set == kHelRegsVirtualization) {
		if(!vcpu) {
			return kHelErrIllegalArgs;
		}
#ifdef __x86_64__
		HelX86VirtualizationRegs regs;
		if(!readUserObject(reinterpret_cast<const HelX86VirtualizationRegs *>(image), regs))
			return kHelErrFault;
		vcpu->storeRegs(&regs);
#elif defined(__riscv) && __riscv_xlen == 64
		HelRiscv64VirtualizationRegs regs;
		if(!readUserObject(reinterpret_cast<const HelRiscv64VirtualizationRegs *>(image), regs))
			return kHelErrFault;
		vcpu->storeRegs(&regs);
#else
		return kHelErrNoHardwareSupport;
#endif
	}else if(set == kHelRegsVirtualizationBasic) {
		if(!vcpu) {
			return kHelErrIllegalArgs;
		}
#ifdef __x86_64__
		auto x86Vcpu = smarter::static_pointer_cast<X86VirtualizedCpu>(vcpu);
		HelX86VirtualizationBasicRegs regs;
		if(!readUserObject(reinterpret_cast<const HelX86VirtualizationBasicRegs *>(image), regs))
			return kHelErrFault;
		x86Vcpu->storeBasicRegs(&regs);
#else
		return kHelErrNoHardwareSupport;
#endif
	}else if(set == kHelRegsVirtualizationMsrs) {
		if(!vcpu) {
			return kHelErrIllegalArgs;
		}
#ifdef __x86_64__
		auto x86Vcpu = smarter::static_pointer_cast<X86VirtualizedCpu>(vcpu);
		HelX86VirtualizationMsrs msrs;
		if(!readUserObject(reinterpret_cast<const HelX86VirtualizationMsrs *>(image), msrs))
			return kHelErrFault;
		if(!x86Vcpu->storeMsrs(&msrs))
			return kHelErrIllegalArgs;
#else
		return kHelErrNoHardwareSupport;
#endif
	}else if(set == kHelRegsSimd) {
		if(!thread)
			return kHelErrIllegalArgs;

		size_t simdSize;
#if defined(__x86_64__)
		simdSize = Executor::determineSimdSize();
#elif defined(__aarch64__)
		simdSize = sizeof(FpRegisters);
#elif defined(__riscv) && __riscv_xlen == 64
		simdSize = Executor::fpStateSize;
#else
		return kHelErrUnsupportedOperation;
#endif

		frg::unique_memory<KernelAlloc> buffer{*kernelAlloc, simdSize};
		if(!readUserMemory(buffer.data(), image, simdSize))
			return kHelErrFault;
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
#if defined(__x86_64__)
			memcpy(executor->_fxState(), buffer.data(), simdSize);
#elif defined(__aarch64__)
			memcpy(executor->fp(), buffer.data(), simdSize);
#elif defined(__riscv) && __riscv_xlen == 64
			memcpy(executor->fpRegisters(), buffer.data(), simdSize);
#else
			__builtin_trap(); // Should not be reached due to return above.
#endif
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
	}else if(set == kHelRegsSignal) {
		if(!thread) {
			return kHelErrIllegalArgs;
		}
#if defined(__x86_64__)
		uintptr_t regs[19];
		if(!readUserArray(reinterpret_cast<const uintptr_t *>(image), regs, 19))
			return kHelErrFault;
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
			executor->general()->r8 = regs[0];
			executor->general()->r9 = regs[1];
			executor->general()->r10 = regs[2];
			executor->general()->r11 = regs[3];
			executor->general()->r12 = regs[4];
			executor->general()->r13 = regs[5];
			executor->general()->r14 = regs[6];
			executor->general()->r15 = regs[7];
			executor->general()->rdi = regs[8];
			executor->general()->rsi = regs[9];
			executor->general()->rbp = regs[10];
			executor->general()->rbx = regs[11];
			executor->general()->rdx = regs[12];
			executor->general()->rax = regs[13];
			executor->general()->rcx = regs[14];
			*executor->sp() = regs[15];
			*executor->ip() = regs[16];

			// Allow modifying the normal non-privileged flags.
			constexpr uintptr_t allowedFlagsMask = 0b1000011000110111111111;
			*executor->rflags() &= ~allowedFlagsMask;
			*executor->rflags() |= regs[17] & allowedFlagsMask;

			// Make sure that the cs is in usermode by or'ing it with 3.
			*executor->cs() = regs[18] | 3;
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
#elif defined(__aarch64__)
		uintptr_t regs[35];
		if(!readUserArray(reinterpret_cast<const uintptr_t *>(image), regs, 35))
			return kHelErrFault;
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
			executor->general()->far = regs[0];
			for (int i = 0; i < 31; i++)
				executor->general()->x[i] = regs[1 + i];
			executor->general()->sp = regs[32];
			executor->general()->elr = regs[33];

			// Allow N, Z, C, V and SS modifications.
			constexpr uintptr_t allowedFlagsMask = 0b1111U << 28 | 1U << 21;
			executor->general()->spsr &= ~allowedFlagsMask;
			executor->general()->spsr |= regs[34] & allowedFlagsMask;
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
#elif defined(__riscv) && __riscv_xlen == 64
		uintptr_t regs[32];
		if(!readUserArray(reinterpret_cast<const uintptr_t *>(image), regs, 32))
			return kHelErrFault;
		auto accessOutcome = thread->accessRegisters([&](Executor *executor) {
			executor->general()->ip = regs[0];
			for(int i = 1; i < 32; i++)
				executor->general()->x(i) = regs[i];
		});
		if(!accessOutcome)
			return translateError(accessOutcome.error());
#else
		return kHelErrUnsupportedOperation;
#endif
	}else {
		return kHelErrIllegalArgs;
	}

	return kHelErrNone;
}

HelError helWriteFsBase(void *pointer) {
#ifdef __x86_64__
	common::x86::wrmsr(common::x86::kMsrIndexFsBase, (uintptr_t)pointer);
	return kHelErrNone;
#else
	(void)pointer;
	return kHelErrUnsupportedOperation;
#endif
}

HelError helReadFsBase(void **pointer) {
#ifdef __x86_64__
	*pointer = (void *)common::x86::rdmsr(common::x86::kMsrIndexFsBase);
	return kHelErrNone;
#else
	(void)pointer;
	return kHelErrUnsupportedOperation;
#endif
}

HelError helWriteGsBase(void *pointer) {
#ifdef __x86_64__
	common::x86::wrmsr(common::x86::kMsrIndexKernelGsBase, (uintptr_t)pointer);
	return kHelErrNone;
#else
	(void)pointer;
	return kHelErrUnsupportedOperation;
#endif
}

HelError helReadGsBase(void **pointer) {
#ifdef __x86_64__
	*pointer = (void *)common::x86::rdmsr(common::x86::kMsrIndexKernelGsBase);
	return kHelErrNone;
#else
	(void)pointer;
	return kHelErrUnsupportedOperation;
#endif
}

HelError helGetClock(uint64_t *counter) {
	*counter = getClockNanos();
	return kHelErrNone;
}

HelError doSubmitAwaitClock(smarter::shared_ptr<IpcQueue> queue, uint64_t counter,
		uintptr_t context, uint64_t cancellationTag) {
	// IpcQueue::create() guarantees that a HelSimpleResult fits into a chunk.

	[](smarter::shared_ptr<IpcQueue> queue, uint64_t counter, uintptr_t context,
			enable_cancellable_coroutine) -> void {
		auto token = co_await get_cancellation_token{};
		bool succeeded = co_await generalTimerEngine()->sleep(counter, token);

		HelError error = succeeded ? kHelErrNone : kHelErrCancelled;
		HelSimpleResult helResult{.error = error, .reserved = {}};
		QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	}(queue, counter, context,
		enable_cancellable_coroutine{getCurrentThread()->mainWorkQueue().lock(),
				queue, cancellationTag});

	return kHelErrNone;
}

HelError helCreateStream(HelHandle *lane1_handle, HelHandle *lane2_handle, uint32_t attach_credentials) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto lanesOutcome = createStream(attach_credentials);
	if(!lanesOutcome)
		return translateError(lanesOutcome.error());
	auto handlesOutcome = this_universe->attachDescriptors(std::array{
		AnyDescriptor::make<DescriptorType::lane>(
			std::move(lanesOutcome->get<0>()), kHelRightInvoke | kHelRightManage
		),
		AnyDescriptor::make<DescriptorType::lane>(
			std::move(lanesOutcome->get<1>()), kHelRightInvoke | kHelRightManage
		)
	});
	if(!handlesOutcome)
		return translateError(handlesOutcome.error());
	auto [lane1, lane2] = *handlesOutcome;
	*lane1_handle = lane1;
	*lane2_handle = lane2;

	return kHelErrNone;
}

// Bounds the per-action kernel state; real chains have fewer than ten actions.
constexpr size_t maxExchangeMsgsActions = 64;

HelError doSubmitExchangeMsgs(HelHandle laneHandle, smarter::shared_ptr<IpcQueue> queue,
		std::span<std::byte> payloadSpan,
		size_t count, uintptr_t context, uint32_t flags) {
	if(flags)
		return kHelErrIllegalArgs;
	if(!count || count > maxExchangeMsgsActions)
		return kHelErrIllegalArgs;

	if(count > payloadSpan.size() / sizeof(HelAction)) {
		infoLogger() << "Bad length for kSubmitExchangeMsgs payload" << frg::endlog;
		return kHelErrBufferTooSmall;
	}

	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	auto laneOutcome = thisUniverse->resolveObject<DescriptorType::lane>(laneHandle, kHelRightInvoke);
	if(!laneOutcome)
		return translateError(laneOutcome.error());
	auto lane = std::move(*laneOutcome);

	struct Item {
		HelAction recipe;
		size_t link;
		StreamNode transmit;
		QueueSource mainSource;
		QueueSource dataSource;
		union {
			HelSimpleResult helSimpleResult;
			HelHandleResult helHandleResult;
			HelCredentialsResult helCredentialsResult;
			HelInlineResultNoFlex helInlineResult;
			HelLengthResult helLengthResult;
		};
	};

	frg::dyn_array<Item, KernelAlloc> items{count, *kernelAlloc};

	// Identifies the root chain on the stack below.
	constexpr size_t noIndex = static_cast<size_t>(-1);

	// Auxiliary stack to compute the list that each item will be linked into.
	frg::small_vector<size_t, 4, KernelAlloc> linkStack{*kernelAlloc};
	linkStack.push_back(noIndex);

	// Read the message items.
	size_t ipcSize = 0;
	size_t numFlows = 0;
	for(size_t i = 0; i < count; i++) {
		HelAction *recipe = &items[i].recipe;
		auto node = &items[i].transmit;

		// Note: this is in-bounds due to the check at function entry.
		memcpy(recipe, payloadSpan.data() + i * sizeof(HelAction), sizeof(HelAction));

		switch(recipe->type) {
			case kHelActionDismiss:
				node->_tag = kTagDismiss;
				ipcSize += ipcSourceSize(sizeof(HelSimpleResult));
				break;
			case kHelActionOffer:
				node->_tag = kTagOffer;
				ipcSize += ipcSourceSize(sizeof(HelHandleResult));
				break;
			case kHelActionAccept:
				node->_tag = kTagAccept;
				ipcSize += ipcSourceSize(sizeof(HelHandleResult));
				break;
			case kHelActionImbueCredentials: {
				std::array<char, 16> creds;

				if(recipe->handle == kHelThisThread) {
					creds = thisThread->credentials();
				} else {
					smarter::shared_ptr<Thread, ActiveHandle> credsThread;
					smarter::shared_ptr<TokenObject> credsToken;
					smarter::shared_ptr<Stream, LanePolicy> credsLane;
					auto credsOutcome = thisUniverse->inspectDescriptor(recipe->handle,
							[&](const DescriptorView &desc) -> std::expected<void, Error> {
						if(desc.is<DescriptorType::thread>()) {
							auto threadOutcome = desc.resolveObject<DescriptorType::thread>(kHelRightNull);
							if(!threadOutcome)
								return std::unexpected{threadOutcome.error()};
							credsThread = std::move(*threadOutcome);
						}else if(desc.is<DescriptorType::token>()) {
							auto tokenOutcome = desc.resolveObject<DescriptorType::token>(kHelRightNull);
							if(!tokenOutcome)
								return std::unexpected{tokenOutcome.error()};
							credsToken = std::move(*tokenOutcome);
						}else if(desc.is<DescriptorType::lane>()) {
							auto laneOutcome = desc.resolveObject<DescriptorType::lane>(kHelRightNull);
							if(!laneOutcome)
								return std::unexpected{laneOutcome.error()};
							credsLane = std::move(*laneOutcome);
						}else{
							return std::unexpected{Error::badDescriptor};
						}
						return {};
					});
					if(!credsOutcome)
						return translateError(credsOutcome.error());

					if(credsThread) {
						creds = credsThread->credentials();
					}else if(credsToken) {
						creds = credsToken->credentials();
					}else{
						auto laneCreds = credsLane->credentials();
						if(!laneCreds)
							return translateError(laneCreds.error());
						creds = *laneCreds;
					}
				}

				node->_tag = kTagImbueCredentials;
				memcpy(node->_inCredentials.data(), creds.data(), creds.size());
				ipcSize += ipcSourceSize(sizeof(HelSimpleResult));
				break;
			}
			case kHelActionExtractCredentials:
				node->_tag = kTagExtractCredentials;
				ipcSize += ipcSourceSize(sizeof(HelCredentialsResult));
				break;
			case kHelActionSendFromBuffer:
				if(recipe->length <= kPageSize) {
					frg::unique_memory<KernelAlloc> buffer(*kernelAlloc, recipe->length);
					if(!readUserMemory(reinterpret_cast<char *>(buffer.data()),
							reinterpret_cast<char *>(recipe->buffer), recipe->length))
						return kHelErrFault;

					node->_tag = kTagSendKernelBuffer;
					node->_inBuffer = std::move(buffer);
				}else{
					node->_tag = kTagSendFlow;
					node->_maxLength = recipe->length;
					++numFlows;
				}
				ipcSize += ipcSourceSize(sizeof(HelSimpleResult));
				break;
			case kHelActionSendFromBufferSg: {
				size_t length = 0;
				frg::small_vector<HelSgItem, 8, KernelAlloc> sgItems{*kernelAlloc};
				auto sglist = reinterpret_cast<HelSgItem *>(recipe->buffer);
				for(size_t j = 0; j < recipe->length; j++) {
					HelSgItem item;
					if(!readUserObject(sglist + j, item))
						return kHelErrFault;
					if (!(frg::safe_int{length} + frg::safe_int{item.length}).into(length))
						return kHelErrIllegalArgs;
					sgItems.push_back(item);
				}

				frg::unique_memory<KernelAlloc> buffer(*kernelAlloc, length);
				size_t offset = 0;
				for(size_t j = 0; j < recipe->length; j++) {
					const auto &item = sgItems[j];
					if(!readUserMemory(reinterpret_cast<char *>(buffer.data()) + offset,
							reinterpret_cast<char *>(item.buffer), item.length))
						return kHelErrFault;
					offset += item.length;
				}

				node->_tag = kTagSendKernelBuffer;
				node->_inBuffer = std::move(buffer);
				ipcSize += ipcSourceSize(sizeof(HelSimpleResult));
				break;
			}
			case kHelActionRecvInline:
				// TODO: For now, we hardcode a size of 128 bytes.
				node->_tag = kTagRecvKernelBuffer;
				node->_maxLength = 128;
				ipcSize += ipcSourceSize(sizeof(HelLengthResult));
				ipcSize += ipcSourceSize(128);
				break;
			case kHelActionRecvToBuffer:
				node->_tag = kTagRecvFlow;
				node->_maxLength = recipe->length;
				++numFlows;
				ipcSize += ipcSourceSize(sizeof(HelLengthResult));
				break;
			case kHelActionPushDescriptor: {
				AnyDescriptor operand;
				auto wrapper = thisUniverse->getDescriptor(recipe->handle);
				if(!wrapper)
					return kHelErrNoDescriptor;
				operand = std::move(*wrapper);

				operand.exposeRights(recipe->rights);

				node->_tag = kTagPushDescriptor;
				node->_inDescriptor = std::move(operand);
				ipcSize += ipcSourceSize(sizeof(HelSimpleResult));
				break;
			}
			case kHelActionPullDescriptor:
				node->_tag = kTagPullDescriptor;
				ipcSize += ipcSourceSize(sizeof(HelHandleResult));
				break;
			default:
				return kHelErrIllegalArgs;
		}

		// Items at the root must be chained.
		if(linkStack.empty())
			return kHelErrIllegalArgs;

		items[i].link = linkStack.back();

		if(!(recipe->flags & kHelItemChain))
			linkStack.pop_back();
		if(recipe->flags & kHelItemAncillary)
			linkStack.push_back(i);
	}

	// All chains must terminate properly.
	if(!linkStack.empty())
		return kHelErrIllegalArgs;

	if(!queue->validSize(ipcSize))
		return kHelErrQueueTooSmall;

	// From this point on, the function must not fail, since we now link our items
	// into intrusive linked lists.

	[](frg::dyn_array<Item, KernelAlloc> items, size_t count,
			smarter::weak_ptr<Universe> weakUniverse,
			smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
			smarter::shared_ptr<Stream, LanePolicy> lane, size_t numFlows, smarter::shared_ptr<Thread> thread,
			enable_detached_coroutine) -> void {
		StreamPacket packet;
		packet.setup(count);

		// Identifies the root chain on the stack below.
		constexpr size_t noIndex = static_cast<size_t>(-1);

		// Now, build up the messages that we submit to the stream.
		StreamList rootChain;
		for(size_t i = 0; i < count; i++) {
			// Setup the packet pointer.
			items[i].transmit._packet = &packet;

			// Link the nodes together.
			auto l = items[i].link;
			if(l == noIndex) {
				rootChain.push_back(&items[i].transmit);
			}else{
				// Add the item to an ancillary list of another item.
				items[l].transmit.ancillaryChain.push_back(&items[i].transmit);
			}
		}

		Stream::transmit(lane, rootChain);

		if(numFlows) {
			// We exit once we processed numFlows-many items.
			// This guarantees that we do not access the closure object after it is freed.
			// Below, we need to ensure that we always complete our own nodes
			// before completing peer nodes.

			// The size of this array must be a power of two.
			frg::array<frg::unique_memory<KernelAlloc>, 2> xferBuffers;

			size_t i = 0;
			size_t seenFlows = 0; // Iterates through flows.
			while(seenFlows < numFlows) {
				assert(i < count);
				auto item = &items[i++];
				auto recipe = &item->recipe;
				auto node = &item->transmit;

				if(!usesFlowProtocol(node->tag()))
					continue;
				++seenFlows;

				co_await node->issueFlow.wait();
				auto peer = node->peerNode;

				// Check for transmission errors (transmission errors or zero-size transfers).
				if(!peer) {
					node->complete();
					continue;
				}

				if(recipe->type == kHelActionSendFromBuffer
						&& node->tag() == kTagSendFlow
						&& peer->tag() == kTagRecvKernelBuffer) {
					frg::unique_memory<KernelAlloc> buffer(*kernelAlloc, recipe->length);

					auto outcome = readUserMemory(buffer.data(), recipe->buffer, recipe->length);
					if(!outcome) {
						// We complete with fault; the remote with success.
						// TODO: it probably makes sense to introduce a "remote fault" error.
						peer->_error = Error::success;
						node->_error = Error::fault;
						peer->complete();
						node->complete();
						continue;
					}

					// Both nodes complete successfully.
					peer->_transmitBuffer = std::move(buffer);
					peer->complete();
					node->complete();
				}else if(recipe->type == kHelActionSendFromBuffer
						&& node->tag() == kTagSendFlow
						&& peer->tag() == kTagRecvFlow) {
					// Empty packets are handled by the generic stream code.
					assert(recipe->length);

					size_t progress = 0;
					size_t numSent = 0;
					size_t numAcked = 0;
					bool lastTransferSent = false;
					// Each iteration of this loop sends one transfer packet (or terminates).
					while(true) {
						bool anyRemoteFault = false;
						while(numSent != numAcked) {
							// If there is anything more to send, we only need to wait until
							// at least one buffer is not in-flight (otherwise, we wait for all).
							if(!lastTransferSent && numSent - numAcked < xferBuffers.size())
								break;
							auto ackPacket = co_await node->flowQueue.async_get();
							assert(ackPacket);
							if(ackPacket->fault)
								anyRemoteFault = true;
							++numAcked;
						}

						if(lastTransferSent) {
							if(anyRemoteFault) {
								node->_error = Error::remoteFault;
							}else{
								node->_error = Error::success;
							}
							break;
						}

						// If we encounter remote faults, we terminate.
						if(anyRemoteFault) {
							// Send the packet (may deallocate the peer!).
							peer->flowQueue.put({ .terminate = true });
							++numSent;

							// Retrieve but ignore all acks.
							assert(numSent > numAcked);
							while(numSent != numAcked) {
								auto ackPacket = co_await node->flowQueue.async_get();
								assert(ackPacket);
								++numAcked;
							}

							node->_error = Error::remoteFault;
							break;
						}

						// Prepare a buffer an send it.
						assert(numSent - numAcked < xferBuffers.size());
						auto &xb = xferBuffers[numSent & (xferBuffers.size() - 1)];
						if(!xb.size())
							xb = frg::unique_memory<KernelAlloc>{*kernelAlloc, 4096};

						auto chunkSize = frg::min(recipe->length - progress, xb.size());
						assert(chunkSize);

						auto outcome = readUserMemory(xb.data(),
								reinterpret_cast<std::byte *>(recipe->buffer) + progress, chunkSize);
						if(!outcome) {
							// Send the packet (may deallocate the peer!).
							peer->flowQueue.put({ .terminate = true, .fault = true });
							++numSent;

							// Retrieve but ignore all acks.
							assert(numSent > numAcked);
							while(numSent != numAcked) {
								auto ackPacket = co_await node->flowQueue.async_get();
								assert(ackPacket);
								++numAcked;
							}

							node->_error = Error::fault;
							break;
						}

						lastTransferSent = (progress + chunkSize == recipe->length);
						// Send the packet (may deallocate the peer!).
						peer->flowQueue.put({
							.data = xb.data(),
							.size = chunkSize,
							.terminate = lastTransferSent
						});
						++numSent;
						progress += chunkSize;
					}

					node->complete();
				}else if(recipe->type == kHelActionRecvToBuffer
						&& peer->tag() == kTagSendKernelBuffer) {
					auto outcome = writeUserMemory(recipe->buffer,
							peer->_inBuffer.data(), peer->_inBuffer.size());
					if(!outcome) {
						// We complete with fault; the remote with success.
						// TODO: it probably makes sense to introduce a "remote fault" error.
						peer->_error = Error::success;
						node->_error = Error::fault;
						peer->complete();
						node->complete();
						continue;
					}

					// Both nodes complete successfully.
					node->_actualLength = peer->_inBuffer.size();
					peer->complete();
					node->complete();
				}else{
					assert(recipe->type == kHelActionRecvToBuffer
							&& peer->tag() == kTagSendFlow);

					size_t progress = 0;
					bool didFault = false;
					// Each iteration of this loop sends one ack packet.
					while(true) {
						auto xferPacket = co_await node->flowQueue.async_get();
						assert(xferPacket);

						if(xferPacket->data && !didFault) {
							// Otherwise, there would have been a transmission error.
							assert(progress + xferPacket->size <= recipe->length);

							auto outcome = writeUserMemory(
									reinterpret_cast<std::byte *>(recipe->buffer) + progress,
									xferPacket->data, xferPacket->size);
							if(outcome) {
								progress += xferPacket->size;
							}else{
								didFault = true;
							}
						}

						if(xferPacket->terminate) {
							if(didFault) {
								// Ack the packet (may deallocate the peer!).
								peer->flowQueue.put({ .terminate = true, .fault = true, });
								node->_error = Error::fault;
							}else{
								// Ack the packet (may deallocate the peer!).
								peer->flowQueue.put({ .terminate = true });
								if(xferPacket->fault) {
									node->_error = Error::remoteFault;
								}else{
									node->_actualLength = progress;
								}
							}

							// This node is finished.
							break;
						}

						// This is the only non-terminating case.
						// Senders should always terminate if they fault.
						assert(!xferPacket->fault);

						// Ack the packet (may deallocate the peer!).
						if(didFault) {
							peer->flowQueue.put({ .fault = true });
						}else{
							peer->flowQueue.put({});
						}
					}

					node->complete();
				}
			}
		}

		co_await packet.completion.wait();

		QueueSource *tail = nullptr;
		auto link = [&] (QueueSource *source) {
			if(tail)
				tail->link = source;
			tail = source;
		};

		for(size_t i = 0; i < count; i++) {
			auto item = &items[i];
			HelAction *recipe = &item->recipe;
			auto node = &item->transmit;

			if(recipe->type == kHelActionDismiss) {
				item->helSimpleResult = {translateError(node->error()), 0};
				item->mainSource.setup(&item->helSimpleResult, sizeof(HelSimpleResult));
				link(&item->mainSource);
			}else if(recipe->type == kHelActionOffer) {
				Error e = node->error();
				HelHandle handle = kHelNullHandle;

				if(e == Error::success
						&& (recipe->flags & kHelItemWantLane)) {
					auto universe = weakUniverse.lock();
					if (!universe) {
						item->helHandleResult = {kHelErrBadDescriptor, 0, handle};
						item->mainSource.setup(&item->helHandleResult, sizeof(HelHandleResult));
						link(&item->mainSource);
						continue;
					}
					assert(universe);

					auto handleOutcome = universe->attachDescriptor(
						AnyDescriptor::make<DescriptorType::lane>(
							node->lane(), kHelRightInvoke | kHelRightManage
						)
					);
					if(handleOutcome)
						handle = *handleOutcome;
					else
						e = handleOutcome.error();
				}

				item->helHandleResult = {translateError(e), 0, handle};
				item->mainSource.setup(&item->helHandleResult, sizeof(HelHandleResult));
				link(&item->mainSource);
			}else if(recipe->type == kHelActionAccept) {
				// TODO: This condition should be replaced. Just test if lane is valid.
				Error e = node->error();
				HelHandle handle = kHelNullHandle;
				if(e == Error::success) {
					auto universe = weakUniverse.lock();
					assert(universe);

					auto handleOutcome = universe->attachDescriptor(
						AnyDescriptor::make<DescriptorType::lane>(
							node->lane(), kHelRightInvoke | kHelRightManage
						)
					);
					if(handleOutcome)
						handle = *handleOutcome;
					else
						e = handleOutcome.error();
				}

				item->helHandleResult = {translateError(e), 0, handle};
				item->mainSource.setup(&item->helHandleResult, sizeof(HelHandleResult));
				link(&item->mainSource);
			}else if(recipe->type == kHelActionImbueCredentials) {
				item->helSimpleResult = {translateError(node->error()), 0};
				item->mainSource.setup(&item->helSimpleResult, sizeof(HelSimpleResult));
				link(&item->mainSource);
			}else if(recipe->type == kHelActionExtractCredentials) {
				item->helCredentialsResult = {.error = translateError(node->error()), .reserved = {}, .credentials = {}};
				memcpy(item->helCredentialsResult.credentials,
						node->credentials().data(), 16);
				item->mainSource.setup(&item->helCredentialsResult,
						sizeof(HelCredentialsResult));
				link(&item->mainSource);
			}else if(recipe->type == kHelActionSendFromBuffer
					|| recipe->type == kHelActionSendFromBufferSg) {
				item->helSimpleResult = {translateError(node->error()), 0};
				item->mainSource.setup(&item->helSimpleResult, sizeof(HelSimpleResult));
				link(&item->mainSource);
			}else if(recipe->type == kHelActionRecvInline) {
				item->helInlineResult = {translateError(node->error()),
						0, node->_transmitBuffer.size()};
				item->mainSource.setup(&item->helInlineResult, sizeof(HelInlineResultNoFlex));
				item->dataSource.setup(node->_transmitBuffer.data(),
						node->_transmitBuffer.size());
				link(&item->mainSource);
				link(&item->dataSource);
			}else if(recipe->type == kHelActionRecvToBuffer) {
				item->helLengthResult = {translateError(node->error()),
						0, node->actualLength()};
				item->mainSource.setup(&item->helLengthResult, sizeof(HelLengthResult));
				link(&item->mainSource);
			}else if(recipe->type == kHelActionPushDescriptor) {
				item->helSimpleResult = {translateError(node->error()), 0};
				item->mainSource.setup(&item->helSimpleResult, sizeof(HelSimpleResult));
				link(&item->mainSource);
			}else if(recipe->type == kHelActionPullDescriptor) {
				// TODO: This condition should be replaced. Just test if lane is valid.
				Error e = Error::success;
				HelHandle handle = kHelNullHandle;
				if(node->error() != Error::success) {
					e = node->error();
				} else {
					auto descriptor = node->descriptor();
					if (!checkRights(descriptor.rights(), recipe->rights)) {
						e = Error::badRights;
					} else {
						auto universe = weakUniverse.lock();
						assert(universe);

						auto handleOutcome = universe->attachDescriptor(std::move(descriptor));
						if(handleOutcome)
							handle = *handleOutcome;
						else
							e = handleOutcome.error();
					}
				}

				item->helHandleResult = {translateError(e), 0, handle};
				item->mainSource.setup(&item->helHandleResult, sizeof(HelHandleResult));
				link(&item->mainSource);
			}else{
				// This cannot happen since we validate recipes at submit time.
				__builtin_trap();
			}
		}

		co_await queue->submit(&items[0].mainSource, context);
	}(std::move(items), count, thisUniverse.lock(), std::move(queue), context,
			lane, numFlows, thisThread.lock(),
			enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});

	return kHelErrNone;
}

HelError helShutdownLane(HelHandle handle) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto laneOutcome = this_universe->resolveObject<DescriptorType::lane>(handle, kHelRightManage);
	if(!laneOutcome)
		return translateError(laneOutcome.error());
	auto lane = std::move(*laneOutcome);

	lane->shutdownLane(laneOf(lane));

	return kHelErrNone;
}

HelError helFutexWait(int *pointer, int expected, int64_t deadline) {
	auto thisThread = getCurrentThread();
	auto space = thisThread->getAddressSpace();
	auto address = reinterpret_cast<uintptr_t>(pointer);

	if(deadline < 0) {
		if(deadline != -1)
			return kHelErrIllegalArgs;

		return translateError(Thread::asyncBlockCurrentInterruptible(
			async::lambda([&](async::cancellation_token ct) {
				return getGlobalFutexRealm()->wait(
					space->globalFutexSpace(), address, expected, ct
				);
			}),
			thisThread->pagingWorkQueue().get()
		));
	}else{
		Error waitErr;
		bool timeout = false;

		Thread::asyncBlockCurrentInterruptible(async::lambda([&](async::cancellation_token ct) {
			return async::race_and_cancel(
			    async::lambda([&](async::cancellation_token cancellation) -> coroutine<void> {
				    waitErr = co_await getGlobalFutexRealm()->wait(
				        space->globalFutexSpace(), address, expected, cancellation
				    );
			    }),
			    async::lambda([&](async::cancellation_token cancellation) -> coroutine<void> {
				    timeout = co_await generalTimerEngine()->sleep(deadline, cancellation);
			    }),
			    async::lambda([ct](async::cancellation_token cancellation) {
				    return async::suspend_indefinitely(ct, cancellation);
			    })
			);
		}), thisThread->pagingWorkQueue().get());

		if (waitErr == Error::cancelled)
			return timeout ? kHelErrTimeout : kHelErrCancelled;

		return translateError(waitErr);
	}

	return kHelErrNone;
}

HelError helFutexWake(int *pointer, unsigned int count) {
	auto thisThread = getCurrentThread();
	auto space = thisThread->getAddressSpace();
	auto address = reinterpret_cast<uintptr_t>(pointer);

	auto result = getGlobalFutexRealm()->wake(space->globalFutexSpace(), address, count);
	if(!result)
		return translateError(result.error());

	return kHelErrNone;
}

HelError helCreateOneshotEvent(HelHandle *handle) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto eventOutcome = OneshotEvent::create();
	if(!eventOutcome)
		return translateError(eventOutcome.error());

	auto handleOutcome = this_universe->attachDescriptor(
			AnyDescriptor::make<DescriptorType::oneshotEvent>(
					std::move(*eventOutcome), kHelRightWait | kHelRightSignal));
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*handle = *handleOutcome;

	return kHelErrNone;
}

HelError helCreateBitsetEvent(HelHandle *handle) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto eventOutcome = BitsetEvent::create();
	if(!eventOutcome)
		return translateError(eventOutcome.error());

	auto handleOutcome = this_universe->attachDescriptor(
			AnyDescriptor::make<DescriptorType::bitsetEvent>(
					std::move(*eventOutcome), kHelRightWait | kHelRightSignal));
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*handle = *handleOutcome;

	return kHelErrNone;
}

HelError helCreateSequencedEvent(HelHandle *waitHandle, HelHandle *raiseHandle) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto endsOutcome = SequencedEvent::create();
	if(!endsOutcome)
		return translateError(endsOutcome.error());

	auto handlesOutcome = this_universe->attachDescriptors(std::array{
			AnyDescriptor::make<DescriptorType::sequencedEvent>(
					std::move(endsOutcome->get<0>()), kHelRightWait),
			AnyDescriptor::make<DescriptorType::sequencedEvent>(
					std::move(endsOutcome->get<1>()), kHelRightSignal)});
	if(!handlesOutcome)
		return translateError(handlesOutcome.error());
	auto [wait, raise] = *handlesOutcome;
	*waitHandle = wait;
	*raiseHandle = raise;

	return kHelErrNone;
}

HelError helRaiseEvent(HelHandle handle) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	smarter::shared_ptr<OneshotEvent> oneshotEvent;
	smarter::shared_ptr<SequencedEvent, TwoPeerPolicy> sequencedEvent;
	smarter::shared_ptr<IrqPin> irqPin;
	auto resolveOutcome = this_universe->inspectDescriptor(handle,
			[&](const DescriptorView &desc) -> std::expected<void, Error> {
		if(desc.is<DescriptorType::oneshotEvent>()) {
			auto eventOutcome = desc.resolveObject<DescriptorType::oneshotEvent>(kHelRightSignal);
			if(!eventOutcome)
				return std::unexpected{eventOutcome.error()};
			oneshotEvent = std::move(*eventOutcome);
		}else if(desc.is<DescriptorType::sequencedEvent>()) {
			auto eventOutcome = desc.resolveObject<DescriptorType::sequencedEvent>(kHelRightSignal);
			if(!eventOutcome)
				return std::unexpected{eventOutcome.error()};
			sequencedEvent = std::move(*eventOutcome);
		}else if(desc.is<DescriptorType::irqPin>()) {
			auto pinOutcome = desc.resolveObject<DescriptorType::irqPin>(kHelRightSignal);
			if(!pinOutcome)
				return std::unexpected{pinOutcome.error()};
			irqPin = std::move(*pinOutcome);
		}else{
			return std::unexpected{Error::badDescriptor};
		}
		return {};
	});
	if(!resolveOutcome)
		return translateError(resolveOutcome.error());

	if(sequencedEvent) {
		// Only the raise capability ever has kHelRightSignal.
		assert(sequencedEvent.policy().peer() == SequencedEvent::raiseEnd);

		auto outcome = sequencedEvent->raise();
		if(!outcome)
			return translateError(outcome.error());
	}else if(irqPin) {
		// Only software pins ever have kHelRightSignal.
		auto *softwarePin = irqPin->asSoftwarePin();
		assert(softwarePin);
		softwarePin->raiseBySoftware();
	}else{
		assert(oneshotEvent);
		auto outcome = oneshotEvent->trigger();
		if(!outcome)
			return translateError(outcome.error());
	}

	return kHelErrNone;
}

HelError helAccessIrq(
	HelHandle accessHandle, uint32_t mode, uint64_t controller, uint64_t index,
	const char *name, HelHandle *handle
) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	// Require the hardware access token to proceed.
	auto accessOutcome = this_universe->resolveObject<DescriptorType::token>(accessHandle, kHelRightInvoke);
	if(!accessOutcome)
		return translateError(accessOutcome.error());
	if (accessOutcome->get() != hardwareAccessToken().get())
		return kHelErrIllegalObject;

	char nameBuffer[kHelIrqNameSize];
	if(mode == kHelAccessIrqAllocateMsi || mode == kHelAccessIrqAllocateSoftware) {
		// These modes do not refer to an IRQ of an existing controller.
		if (controller || index)
			return kHelErrIllegalArgs;
		if (!name)
			return kHelErrIllegalArgs;
		if(!readUserArray(name, nameBuffer, kHelIrqNameSize))
			return kHelErrFault;
	}

	HelRights rights = kHelRightAssign | kHelRightManage;
	smarter::shared_ptr<IrqPin> pin;
	if(mode == kHelAccessIrqByGsi) {
		// kHelAccessIrqByGsi does not take any controller argument.
		if (controller)
			return kHelErrIllegalArgs;
		// GSIs only make sense on ACPI systems.
		if (!acpiRsdpNote->rsdp)
			return kHelErrUnsupportedOperation;
		pin = acpi::getGlobalSystemIrq(index);
	}else if(mode == kHelAccessIrqByPhandle) {
#ifdef THOR_HAS_DTB_SUPPORT
		if(controller > UINT32_MAX)
			return kHelErrOutOfBounds;
		auto *node = getDeviceTreeNodeByPhandle(controller);
		if(!node)
			return kHelErrOutOfBounds;
		auto *irqController = node->getAssociatedIrqController();
		if(!irqController)
			return kHelErrIllegalArgs;
		pin = irqController->resolveIrqIndex(index);
#else
		return kHelErrUnsupportedOperation;
#endif
	}else if(mode == kHelAccessIrqAllocateMsi) {
		// kHelAccessIrqAllocateMsi allocates from the system's default MSI controller.
#ifdef __x86_64__
		pin = allocateApicMsi(frg::string<KernelAlloc>{*kernelAlloc, nameBuffer,
				strnlen(nameBuffer, kHelIrqNameSize)});
#else
		return kHelErrUnsupportedOperation;
#endif
	}else if(mode == kHelAccessIrqAllocateSoftware) {
		auto pinOutcome = SoftwareIrqPin::create(frg::string<KernelAlloc>{*kernelAlloc, nameBuffer,
				strnlen(nameBuffer, kHelIrqNameSize)});
		if(!pinOutcome)
			return translateError(pinOutcome.error());
		pin = std::move(*pinOutcome);
		rights |= kHelRightSignal | kHelRightWait;
	}else{
		return kHelErrIllegalArgs;
	}
	if(!pin)
		return kHelErrOutOfBounds;

	auto handleOutcome = this_universe->attachDescriptor(
			AnyDescriptor::make<DescriptorType::irqPin>(std::move(pin), rights));
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*handle = *handleOutcome;

	return kHelErrNone;
}

HelError helHandleIrq(HelHandle pinHandle, HelHandle *handle) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto pinOutcome = this_universe->resolveObject<DescriptorType::irqPin>(pinHandle,
			kHelRightAssign);
	if(!pinOutcome)
		return translateError(pinOutcome.error());

	auto irqOutcome = GenericIrqObject::create(
			frg::string<KernelAlloc>{*kernelAlloc, "generic-irq-object"});
	if(!irqOutcome)
		return translateError(irqOutcome.error());
	auto irq = std::move(*irqOutcome);
	IrqPin::attachSink(std::move(*pinOutcome), irq.get());

	auto handleOutcome = this_universe->attachDescriptor(
			AnyDescriptor::make<DescriptorType::irq>(std::move(irq), kHelRightWait | kHelRightSignal));
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*handle = *handleOutcome;

	return kHelErrNone;
}

HelError helConfigureIrq(HelHandle pinHandle, uint32_t trigger, uint32_t polarity) {
	TriggerMode triggerMode;
	switch(trigger) {
		case kHelIrqTriggerNull: triggerMode = TriggerMode::null; break;
		case kHelIrqTriggerEdge: triggerMode = TriggerMode::edge; break;
		case kHelIrqTriggerLevel: triggerMode = TriggerMode::level; break;
		default: return kHelErrIllegalArgs;
	}

	Polarity irqPolarity;
	switch(polarity) {
		case kHelIrqPolarityNull: irqPolarity = Polarity::null; break;
		case kHelIrqPolarityHigh: irqPolarity = Polarity::high; break;
		case kHelIrqPolarityLow: irqPolarity = Polarity::low; break;
		default: return kHelErrIllegalArgs;
	}

	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto pinOutcome = this_universe->resolveObject<DescriptorType::irqPin>(pinHandle,
			kHelRightManage);
	if(!pinOutcome)
		return translateError(pinOutcome.error());

	if(auto e = (*pinOutcome)->configure(IrqConfiguration{triggerMode, irqPolarity}); !e)
		return translateError(e.error());

	return kHelErrNone;
}

HelError helQueryMsiInfo(HelHandle pinHandle, HelMsiInfo *info) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto pinOutcome = this_universe->resolveObject<DescriptorType::irqPin>(pinHandle,
			kHelRightManage);
	if(!pinOutcome)
		return translateError(pinOutcome.error());

	auto *msiPin = (*pinOutcome)->asMsiPin();
	if(!msiPin)
		return kHelErrUnsupportedOperation;

	HelMsiInfo outInfo;
	memset(&outInfo, 0, sizeof(HelMsiInfo));
	outInfo.address = msiPin->getMessageAddress();
	outInfo.data = msiPin->getMessageData();

	if(!writeUserObject(info, outInfo))
		return kHelErrFault;

	return kHelErrNone;
}

HelError helAcknowledgeIrq(HelHandle handle, uint32_t flags, uint64_t sequence) {
	if(flags & ~(kHelAckAcknowledge | kHelAckNack | kHelAckKick | kHelAckClear))
		return kHelErrIllegalArgs;

	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto mode = flags & (kHelAckAcknowledge | kHelAckNack | kHelAckKick);
	if(mode != kHelAckAcknowledge && mode != kHelAckNack && mode != kHelAckKick)
		return kHelErrIllegalArgs;

	auto irqOutcome = this_universe->resolveObject<DescriptorType::irq>(handle, kHelRightSignal);
	if(!irqOutcome)
		return translateError(irqOutcome.error());
	auto irq = std::move(*irqOutcome);

	Error error;
	if(mode == kHelAckAcknowledge) {
		error = IrqPin::ackSink(irq.get(), sequence);
	}else if(mode == kHelAckNack) {
		error = IrqPin::nackSink(irq.get(), sequence);
	}else{
 		assert(mode == kHelAckKick);
		error = IrqPin::kickSink(irq.get(), flags & kHelAckClear);
	}

	return translateError(error);
}

HelError doSubmitAwaitPressure(HelHandle hierarchyHandle, smarter::shared_ptr<IpcQueue> queue,
		uint64_t sequence, uintptr_t context, uint64_t cancellationTag) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto hierarchyOutcome = this_universe->resolveObject<DescriptorType::hierarchy>(
			hierarchyHandle, kHelRightManage);
	if(!hierarchyOutcome)
		return translateError(hierarchyOutcome.error());
	auto maxFloor = (*hierarchyOutcome)->memoryFloor();

	if(!queue->validSize(ipcSourceSize(sizeof(HelPressureResult))))
		return kHelErrQueueTooSmall;

	[](size_t maxFloor, smarter::shared_ptr<IpcQueue> queue, uint64_t sequence,
			uintptr_t context, enable_cancellable_coroutine) -> void {
		auto token = co_await get_cancellation_token{};
		auto newSequence = co_await awaitMemoryPressure(maxFloor, sequence, token);

		HelPressureResult helResult{.error = kHelErrNone};
		if(newSequence) {
			helResult.sequence = *newSequence;
		}else{
			helResult.error = translateError(newSequence.error());
		}
		QueueSource ipcSource{&helResult, sizeof(HelPressureResult), nullptr};
		co_await queue->submit(&ipcSource, context);
	}(maxFloor, queue, sequence, context,
		enable_cancellable_coroutine{getCurrentThread()->mainWorkQueue().lock(),
				queue, cancellationTag});

	return kHelErrNone;
}

HelError doSubmitAwaitEvent(HelHandle handle, smarter::shared_ptr<IpcQueue> queue,
		uint64_t sequence, uintptr_t context,
		uint64_t cancellationTag) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	smarter::shared_ptr<IrqObject> irq;
	smarter::shared_ptr<OneshotEvent> oneshotEvent;
	smarter::shared_ptr<BitsetEvent> bitsetEvent;
	smarter::shared_ptr<SequencedEvent, TwoPeerPolicy> sequencedEvent;
	smarter::shared_ptr<IrqPin> irqPin;
	auto outcome = this_universe->inspectDescriptor(handle,
			[&](const DescriptorView &desc) -> std::expected<void, Error> {
		if(desc.is<DescriptorType::irq>()) {
			auto irqOutcome = desc.resolveObject<DescriptorType::irq>(kHelRightWait);
			if(!irqOutcome)
				return std::unexpected{irqOutcome.error()};
			irq = std::move(*irqOutcome);
		}else if(desc.is<DescriptorType::oneshotEvent>()) {
			auto eventOutcome = desc.resolveObject<DescriptorType::oneshotEvent>(kHelRightWait);
			if(!eventOutcome)
				return std::unexpected{eventOutcome.error()};
			oneshotEvent = std::move(*eventOutcome);
		}else if(desc.is<DescriptorType::bitsetEvent>()) {
			auto eventOutcome = desc.resolveObject<DescriptorType::bitsetEvent>(kHelRightWait);
			if(!eventOutcome)
				return std::unexpected{eventOutcome.error()};
			bitsetEvent = std::move(*eventOutcome);
		}else if(desc.is<DescriptorType::sequencedEvent>()) {
			auto eventOutcome = desc.resolveObject<DescriptorType::sequencedEvent>(kHelRightWait);
			if(!eventOutcome)
				return std::unexpected{eventOutcome.error()};
			sequencedEvent = std::move(*eventOutcome);
		}else if(desc.is<DescriptorType::irqPin>()) {
			auto pinOutcome = desc.resolveObject<DescriptorType::irqPin>(kHelRightWait);
			if(!pinOutcome)
				return std::unexpected{pinOutcome.error()};
			irqPin = std::move(*pinOutcome);
		}else{
			return std::unexpected{Error::badDescriptor};
		}
		return {};
	});
	if(!outcome)
		return translateError(outcome.error());

	if(!queue->validSize(ipcSourceSize(sizeof(HelEventResult))))
		return kHelErrQueueTooSmall;

	if(irq) {
		[](smarter::shared_ptr<IrqObject> irq, uint64_t sequence,
				smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
				enable_cancellable_coroutine ecc) -> void {
			auto result = co_await irq->awaitIrq(sequence, ecc.wq.get());

			HelEventResult helResult{
				.error = kHelErrNone,
				.bitset = 0,
				.sequence = 0,
			};
			if(result) {
				helResult.sequence = result.value();
			} else {
				helResult.error = translateError(result.error());
			}
			QueueSource ipcSource{&helResult, sizeof(HelEventResult), nullptr};
			co_await queue->submit(&ipcSource, context);
		}(std::move(irq), sequence, queue, context,
				enable_cancellable_coroutine{this_thread->mainWorkQueue().lock(),
						queue, cancellationTag});
	}else if(oneshotEvent) {
		[](smarter::shared_ptr<OneshotEvent> event, uint64_t sequence,
				smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
				enable_cancellable_coroutine ecc) -> void {
			auto token = co_await get_cancellation_token{};
			auto result = co_await event->awaitEvent(sequence, token, ecc.wq.get());

			HelEventResult helResult{
				.error = translateError(result.error),
				.bitset = result.bitset,
				.sequence = result.sequence,
			};
			QueueSource ipcSource{&helResult, sizeof(HelEventResult), nullptr};
			co_await queue->submit(&ipcSource, context);
		}(std::move(oneshotEvent), sequence, queue, context,
				enable_cancellable_coroutine{this_thread->mainWorkQueue().lock(),
						queue, cancellationTag});
	}else if(sequencedEvent) {
		// Only the wait capability ever has kHelRightWait.
		assert(sequencedEvent.policy().peer() == SequencedEvent::waitEnd);

		[](smarter::shared_ptr<SequencedEvent, TwoPeerPolicy> event, uint64_t sequence,
				smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
				enable_cancellable_coroutine) -> void {
			auto token = co_await get_cancellation_token{};
			auto result = co_await event->awaitEvent(sequence, token);

			HelEventResult helResult{
				.error = kHelErrNone,
				.bitset = 0,
				.sequence = 0,
			};
			if(result) {
				helResult.sequence = result.value();
			} else {
				helResult.error = translateError(result.error());
			}
			QueueSource ipcSource{&helResult, sizeof(HelEventResult), nullptr};
			co_await queue->submit(&ipcSource, context);
		}(std::move(sequencedEvent), sequence, queue, context,
				enable_cancellable_coroutine{this_thread->mainWorkQueue().lock(),
						queue, cancellationTag});
	}else if(irqPin) {
		// Only software pins ever have kHelRightWait.
		assert(irqPin->asSoftwarePin());

		[](smarter::shared_ptr<IrqPin> pin, uint64_t sequence,
				smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
				enable_cancellable_coroutine) -> void {
			auto token = co_await get_cancellation_token{};
			auto result = co_await pin->asSoftwarePin()->awaitEndOfService(sequence, token);

			HelEventResult helResult{
				.error = kHelErrNone,
				.bitset = 0,
				.sequence = 0,
			};
			if(result) {
				helResult.sequence = result.value();
			} else {
				helResult.error = translateError(result.error());
			}
			QueueSource ipcSource{&helResult, sizeof(HelEventResult), nullptr};
			co_await queue->submit(&ipcSource, context);
		}(std::move(irqPin), sequence, queue, context,
				enable_cancellable_coroutine{this_thread->mainWorkQueue().lock(),
						queue, cancellationTag});
	}else{
		assert(bitsetEvent);
		[](smarter::shared_ptr<BitsetEvent> event, uint64_t sequence,
				smarter::shared_ptr<IpcQueue> queue, uintptr_t context,
				enable_cancellable_coroutine ecc) -> void {
			auto token = co_await get_cancellation_token{};
			auto result = co_await event->awaitEvent(sequence, token, ecc.wq.get());

			HelEventResult helResult{
				.error = translateError(result.error),
				.bitset = result.bitset,
				.sequence = result.sequence,
			};
			QueueSource ipcSource{&helResult, sizeof(HelEventResult), nullptr};
			co_await queue->submit(&ipcSource, context);
		}(std::move(bitsetEvent), sequence, queue, context,
				enable_cancellable_coroutine{this_thread->mainWorkQueue().lock(),
						queue, cancellationTag});
	}

	return kHelErrNone;
}

HelError helAutomateIrq(HelHandle handle, uint32_t flags, HelHandle kernlet_handle) {
	if (flags)
		return kHelErrIllegalArgs;

	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto irqOutcome = this_universe->resolveObject<DescriptorType::irq>(handle, kHelRightWait | kHelRightSignal);
	if(!irqOutcome)
		return translateError(irqOutcome.error());
	auto irq = std::move(*irqOutcome);

	auto kernletOutcome = this_universe->resolveObject<DescriptorType::boundKernlet>(kernlet_handle, kHelRightAssign);
	if(!kernletOutcome)
		return translateError(kernletOutcome.error());
	auto kernlet = std::move(*kernletOutcome);

	irq->automate(std::move(kernlet));

	return kHelErrNone;
}

HelError helAccessIo(
	HelHandle accessHandle, const uintptr_t *portArray, size_t numPorts, HelHandle *handle
) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	// Require the hardware access token to proceed.
	auto accessOutcome = this_universe->resolveObject<DescriptorType::token>(accessHandle, kHelRightInvoke);
	if(!accessOutcome)
		return translateError(accessOutcome.error());
	if (accessOutcome->get() != hardwareAccessToken().get())
		return kHelErrIllegalObject;
	// There are only 2^16 I/O ports.
	if(numPorts > 0x10000)
		return kHelErrIllegalArgs;

	auto ioSpaceOutcome = IoSpace::create();
	if(!ioSpaceOutcome)
		return translateError(ioSpaceOutcome.error());
	auto io_space = std::move(*ioSpaceOutcome);
	for(size_t i = 0; i < numPorts; i++) {
		uintptr_t port;
		if(!readUserObject<uintptr_t>(portArray + i, port))
			return kHelErrFault;
		if (auto outcome = io_space->addPort(port); !outcome)
			return translateError(outcome.error());
	}

	auto handleOutcome = this_universe->attachDescriptor(
			AnyDescriptor::make<DescriptorType::io>(std::move(io_space), kHelRightRead | kHelRightWrite | kHelRightAssign));
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*handle = *handleOutcome;

	return kHelErrNone;
}

HelError helEnableIo(HelHandle handle) {
#ifdef THOR_ARCH_SUPPORTS_PIO
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto ioOutcome = this_universe->resolveObject<DescriptorType::io>(handle, kHelRightRead | kHelRightWrite | kHelRightAssign);
	if(!ioOutcome)
		return translateError(ioOutcome.error());
	auto io_space = std::move(*ioOutcome);

	io_space->enableInThread(this_thread);

	return kHelErrNone;
#else
	(void)handle;
	return kHelErrUnsupportedOperation;
#endif
}

HelError helBindKernlet(HelHandle handle, const HelKernletData *data, size_t num_data,
		HelHandle *bound_handle) {
	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	auto kernletOutcome = this_universe->resolveObject<DescriptorType::kernletObject>(handle, kHelRightAssign);
	if(!kernletOutcome)
		return translateError(kernletOutcome.error());
	auto kernlet = std::move(*kernletOutcome);

	auto object = kernlet.get();
	if (num_data != object->numberOfBindParameters())
		return kHelErrIllegalArgs;

	auto boundOutcome = BoundKernlet::create(std::move(kernlet));
	if(!boundOutcome)
		return translateError(boundOutcome.error());
	auto bound = std::move(*boundOutcome);
	for(size_t i = 0; i < object->numberOfBindParameters(); i++) {
		const auto &defn = object->defnOfBindParameter(i);

		HelKernletData d;
		if(!readUserObject(data + i, d))
			return kHelErrFault;

		if(defn.type == KernletParameterType::offset) {
			bound->setupOffsetBinding(i, d.handle);
		}else if(defn.type == KernletParameterType::memoryView) {
			auto memoryOutcome = this_universe->resolveObject<DescriptorType::memoryView>(d.handle, kHelRightAssign);
			if(!memoryOutcome)
				return translateError(memoryOutcome.error());
			auto memory = std::move(*memoryOutcome);

			auto memorySize = memory->getLength();
			if (memorySize > BoundKernlet::windowSize)
				return kHelErrIllegalArgs;

			if(auto e = memory->lockRange(0, memorySize); e != Error::success)
				return translateError(e);

			auto touchOutcome = Thread::asyncBlockCurrent(
					memory->touchFullRange(0, memorySize, fetchSynchronous, {}),
					this_thread->pagingWorkQueue().get());
			if(!touchOutcome) {
				memory->unlockRange(0, memorySize);
				return translateError(touchOutcome.error());
			}

			auto windowOutcome = KernelVirtualMemory::global().tryAllocate(
					BoundKernlet::windowSize);
			if(!windowOutcome) {
				memory->unlockRange(0, memorySize);
				return translateError(windowOutcome.error());
			}
			auto window = reinterpret_cast<char *>(*windowOutcome);

			for(size_t off = 0; off < memorySize; off += kPageSize) {
				auto range = memory->peekRange(off, fetchNone);
				assert(range.physical != PhysicalAddr(-1));
				PageFlags pageFlags = page_access::read;
				if (range.isMutable)
					pageFlags |= page_access::write;
				KernelPageSpace::global().mapSingle4k(reinterpret_cast<uintptr_t>(window + off),
						range.physical, pageFlags, range.cachingMode);
			}

			bound->setupMemoryViewBinding(i, std::move(memory), memorySize, window);
		}else{
			assert(defn.type == KernletParameterType::bitsetEvent);

			auto eventOutcome = this_universe->resolveObject<DescriptorType::bitsetEvent>(d.handle, kHelRightSignal);
			if(!eventOutcome)
				return translateError(eventOutcome.error());
			auto event = std::move(*eventOutcome);

			bound->setupBitsetEventBinding(i, std::move(event));
		}
	}

	auto handleOutcome = this_universe->attachDescriptor(
			AnyDescriptor::make<DescriptorType::boundKernlet>(std::move(bound), kHelRightAssign));
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*bound_handle = *handleOutcome;

	return kHelErrNone;
}

HelError helGetAffinity(HelHandle handle, uint8_t *mask, size_t size, size_t *actualSize) {
	auto maskSize = LbThreadState::affinityMaskSize();
	if(size < maskSize)
		return kHelErrBufferTooSmall;

	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	frg::vector<uint8_t, KernelAlloc> buf{*kernelAlloc};
	buf.resize(maskSize);
	if(handle == kHelThisThread) {
		this_thread->_lbState.getAffinityMask({buf.data(), maskSize});
	}else{
		auto threadOutcome = this_universe->resolveObject<DescriptorType::thread>(handle, kHelRightRead);
		if(!threadOutcome)
			return translateError(threadOutcome.error());
		auto thread = smarter::rc_policy_downcast<smarter::default_rc_policy>(std::move(*threadOutcome));
		thread->_lbState.getAffinityMask({buf.data(), maskSize});
	}

	size_t used_size = size > buf.size() ? buf.size() : size;

	if (!writeUserArray(mask, buf.data(), used_size))
		return kHelErrFault;

	if (actualSize != nullptr)
		if (!writeUserObject<size_t>(actualSize, used_size))
			return kHelErrFault;

	return kHelErrNone;
}

HelError helSetAffinity(HelHandle handle, uint8_t *mask, size_t size) {
	auto maskSize = LbThreadState::affinityMaskSize();
	if (size > maskSize)
		return kHelErrOutOfBounds;

	frg::vector<uint8_t, KernelAlloc> buf{*kernelAlloc};
	buf.resize(maskSize);
	if (!readUserArray(mask, buf.data(), size))
		return kHelErrFault;

	// Reject the padding bits of the last byte; they do not correspond to any CPU.
	auto numCpus = getCpuCount();
	if (numCpus % 8 && (buf[maskSize - 1] >> (numCpus % 8)))
		return kHelErrIllegalArgs;

	if (LbThreadState::findFirstCpu({buf.data(), maskSize}) == static_cast<size_t>(-1)) {
		return kHelErrIllegalArgs;
	}

	auto this_thread = getCurrentThread();
	auto this_universe = this_thread->getUniverse();

	if(handle == kHelThisThread) {
		LoadBalancer::singleton().setAffinity(this_thread.get(), {buf.data(), maskSize});
	} else {
		auto threadOutcome = this_universe->resolveObject<DescriptorType::thread>(handle, kHelRightWrite);
		if(!threadOutcome)
			return translateError(threadOutcome.error());
		auto thread = smarter::rc_policy_downcast<smarter::default_rc_policy>(std::move(*threadOutcome));

		LoadBalancer::singleton().setAffinity(thread.get(), {buf.data(), maskSize});
	}

	return kHelErrNone;
}

HelError helQueryRegisterInfo(int set, HelRegisterInfo *info) {
	HelRegisterInfo outInfo;

	switch (set) {
		case kHelRegsProgram:
			outInfo.setSize = 2 * sizeof(uintptr_t);
			break;

		case kHelRegsGeneral:
#if defined (__x86_64__)
			static_assert(kHelNumGprs == 15);
			outInfo.setSize = 15 * sizeof(uintptr_t);
#elif defined (__aarch64__)
			static_assert(kHelNumGprs == 31);
			outInfo.setSize = 31 * sizeof(uintptr_t);
#elif defined (__riscv) && __riscv_xlen == 64
			static_assert(kHelNumGprs == 30);
			outInfo.setSize = 30 * sizeof(uintptr_t);
#else
#			error Unknown architecture
#endif
			break;

		case kHelRegsThread:
#if defined (__x86_64__)
			outInfo.setSize = 2 * sizeof(uintptr_t);
#elif defined (__aarch64__)
			outInfo.setSize = 1 * sizeof(uintptr_t);
#elif defined (__riscv) && __riscv_xlen == 64
			outInfo.setSize = 1 * sizeof(uintptr_t);
#else
#			error Unknown architecture
#endif
			break;

#if defined (__x86_64__)
		case kHelRegsVirtualization:
			outInfo.setSize = sizeof(HelX86VirtualizationRegs);
			break;
		case kHelRegsVirtualizationMsrs:
			outInfo.setSize = sizeof(HelX86VirtualizationMsrs);
			break;
		case kHelRegsVirtualizationBasic:
			outInfo.setSize = sizeof(HelX86VirtualizationBasicRegs);
			break;
#elif defined (__riscv) && __riscv_xlen == 64
		case kHelRegsVirtualization:
			outInfo.setSize = sizeof(HelRiscv64VirtualizationRegs);
			break;
#endif

		case kHelRegsSimd:
#if defined (__x86_64__)
			outInfo.setSize = Executor::determineSimdSize();
#elif defined (__aarch64__)
			outInfo.setSize = sizeof(FpRegisters);
#elif defined (__riscv) && __riscv_xlen == 64
			outInfo.setSize = Executor::fpStateSize;
#else
#			error Unknown architecture
#endif
			break;

		case kHelRegsSignal:
#if defined (__x86_64__)
			outInfo.setSize = 19 * sizeof(uintptr_t);
#elif defined (__aarch64__)
			outInfo.setSize = 35 * sizeof(uintptr_t);
#elif defined (__riscv) && __riscv_xlen == 64
			// PC + 31 GP registers (X0 is constant zero, no need to save it).
			outInfo.setSize = 32 * sizeof(uintptr_t);
#else
#			error Unknown architecture
#endif
			break;

		default:
			return kHelErrIllegalArgs;
	}

	if (!writeUserObject(info, outInfo))
		return kHelErrFault;

	return kHelErrNone;
}

HelError helGetCurrentCpu(int *cpu) {
	*cpu = getCpuData()->cpuIndex;
	return kHelErrNone;
}

HelError helCreateToken(HelHandle *handle) {
	auto thisThread = getCurrentThread();
	auto thisUniverse = thisThread->getUniverse();

	auto credsOutcome = TokenObject::create();
	if(!credsOutcome)
		return translateError(credsOutcome.error());

	auto handleOutcome = thisUniverse->attachDescriptor(
			AnyDescriptor::make<DescriptorType::token>(std::move(*credsOutcome), kHelRightNull));
	if(!handleOutcome)
		return translateError(handleOutcome.error());
	*handle = *handleOutcome;

	return kHelErrNone;
}

// Called from IpcQueue::processSq() to handle SQ elements.
void thor::submitFromSq(smarter::shared_ptr<IpcQueue> queue, uint32_t opcode,
		std::span<std::byte> sqSpan, uintptr_t context) {
	HelError error;
	switch(opcode) {
	case kHelSubmitCancel: {
		if(sqSpan.size() < sizeof(HelSqCancel)) {
			infoLogger() << "Bad length for kSubmitCancel" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqCancel sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		queue->cancel(sqData.cancellationTag);
		error = kHelErrNone;
		break;
	}
	case kHelSubmitAsyncNop:
		error = doSubmitAsyncNop(queue, context);
		break;
	case kHelSubmitExchangeMsgs: {
		if(sqSpan.size() < sizeof(HelSqExchangeMsgs)) {
			infoLogger() << "Bad length for kSubmitExchangeMsgs" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqExchangeMsgs sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitExchangeMsgs(sqData.lane, queue,
				sqSpan.subspan(sizeof(HelSqExchangeMsgs)),
				sqData.count, context, sqData.flags);
		break;
	}
	case kHelSubmitAwaitClock: {
		if(sqSpan.size() < sizeof(HelSqAwaitClock)) {
			infoLogger() << "Bad length for kSubmitAwaitClock" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqAwaitClock sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitAwaitClock(queue, sqData.counter, context, sqData.cancellationTag);
		break;
	}
	case kHelSubmitAwaitEvent: {
		if(sqSpan.size() < sizeof(HelSqAwaitEvent)) {
			infoLogger() << "Bad length for kHelSubmitAwaitEvent" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqAwaitEvent sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitAwaitEvent(sqData.handle, queue, sqData.sequence, context, sqData.cancellationTag);
		break;
	}
	case kHelSubmitAwaitPressure: {
		if(sqSpan.size() < sizeof(HelSqAwaitPressure)) {
			infoLogger() << "Bad length for kHelSubmitAwaitPressure" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqAwaitPressure sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitAwaitPressure(sqData.hierarchyHandle, queue, sqData.sequence, context,
				sqData.cancellationTag);
		break;
	}
	case kHelSubmitProtectMemory: {
		if(sqSpan.size() < sizeof(HelSqProtectMemory)) {
			infoLogger() << "Bad length for kHelSubmitProtectMemory" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqProtectMemory sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitProtectMemory(sqData.spaceHandle, queue,
				sqData.pointer, sqData.size, sqData.flags, context);
		break;
	}
	case kHelSubmitSynchronizeSpace: {
		if(sqSpan.size() < sizeof(HelSqSynchronizeSpace)) {
			infoLogger() << "Bad length for kHelSubmitSynchronizeSpace" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqSynchronizeSpace sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitSynchronizeSpace(sqData.spaceHandle, queue,
				sqData.pointer, sqData.size, context);
		break;
	}
	case kHelSubmitReadMemory: {
		if(sqSpan.size() < sizeof(HelSqReadMemory)) {
			infoLogger() << "Bad length for kHelSubmitReadMemory" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqReadMemory sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitReadMemory(sqData.handle, queue,
				sqData.address, sqData.length, sqData.buffer, context);
		break;
	}
	case kHelSubmitWriteMemory: {
		if(sqSpan.size() < sizeof(HelSqWriteMemory)) {
			infoLogger() << "Bad length for kHelSubmitWriteMemory" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqWriteMemory sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitWriteMemory(sqData.handle, queue,
				sqData.address, sqData.length, sqData.buffer, context);
		break;
	}
	case kHelSubmitManageMemory: {
		if(sqSpan.size() < sizeof(HelSqManageMemory)) {
			infoLogger() << "Bad length for kHelSubmitManageMemory" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqManageMemory sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitManageMemory(sqData.handle, queue, context);
		break;
	}
	case kHelSubmitLockMemoryView: {
		if(sqSpan.size() < sizeof(HelSqLockMemoryView)) {
			infoLogger() << "Bad length for kHelSubmitLockMemoryView" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqLockMemoryView sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitLockMemoryView(sqData.handle, queue,
				sqData.offset, sqData.size, context);
		break;
	}
	case kHelSubmitObserve: {
		if(sqSpan.size() < sizeof(HelSqObserve)) {
			infoLogger() << "Bad length for kHelSubmitObserve" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqObserve sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitObserve(sqData.handle, queue, context);
		break;
	}
	case kHelSubmitResizeMemory: {
		if(sqSpan.size() < sizeof(HelSqResizeMemory)) {
			infoLogger() << "Bad length for kHelSubmitResizeMemory" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqResizeMemory sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitResizeMemory(sqData.handle, queue, sqData.newSize, context);
		break;
	}
	case kHelSubmitForkMemory: {
		if(sqSpan.size() < sizeof(HelSqForkMemory)) {
			infoLogger() << "Bad length for kHelSubmitForkMemory" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqForkMemory sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitForkMemory(sqData.hierarchyHandle, sqData.handle, queue, context);
		break;
	}
	case kHelSubmitWritebackFence: {
		if(sqSpan.size() < sizeof(HelSqWritebackFence)) {
			infoLogger() << "Bad length for kHelSubmitWritebackFence" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqWritebackFence sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitWritebackFence(sqData.handle, queue, sqData.offset, sqData.size, context);
		break;
	}
	case kHelSubmitInvalidateMemory: {
		if(sqSpan.size() < sizeof(HelSqInvalidateMemory)) {
			infoLogger() << "Bad length for kHelSubmitInvalidateMemory" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqInvalidateMemory sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitInvalidateMemory(sqData.handle, queue, sqData.offset, sqData.size,
				sqData.flags, context);
		break;
	}
	case kHelSubmitAlterMemoryIndirection: {
		if(sqSpan.size() < sizeof(HelSqAlterMemoryIndirection)) {
			infoLogger() << "Bad length for kHelSubmitAlterMemoryIndirection" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqAlterMemoryIndirection sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitAlterMemoryIndirection(sqData.indirectHandle, sqData.memoryHandle, queue,
				sqData.offset, sqData.memoryOffset, sqData.size, context);
		break;
	}
	case kHelSubmitPopulateSpace: {
		if(sqSpan.size() < sizeof(HelSqPopulateSpace)) {
			infoLogger() << "Bad length for kHelSubmitPopulateSpace" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqPopulateSpace sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitPopulateSpace(sqData.handle, queue, sqData.address, sqData.length, context);
		break;
	}
	case kHelSubmitMapMemory: {
		if(sqSpan.size() < sizeof(HelSqMapMemory)) {
			infoLogger() << "Bad length for kHelSubmitMapMemory" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqMapMemory sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitMapMemory(sqData.memoryHandle, sqData.spaceHandle, queue,
				sqData.pointer, sqData.offset, sqData.size, sqData.flags, context);
		break;
	}
	case kHelSubmitUnmapMemory: {
		if(sqSpan.size() < sizeof(HelSqUnmapMemory)) {
			infoLogger() << "Bad length for kHelSubmitUnmapMemory" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqUnmapMemory sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitUnmapMemory(sqData.spaceHandle, queue,
				sqData.pointer, sqData.size, context);
		break;
	}
	case kHelSubmitBindDmaDevice: {
		if(sqSpan.size() < sizeof(HelSqBindDmaDevice)) {
			infoLogger() << "Bad length for kHelSubmitBindDmaDevice" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqBindDmaDevice sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitBindDmaDevice(sqData.iommuHandle, sqData.dmaSpaceHandle, sqData.id,
				queue, context);
		break;
	}
	case kHelSubmitUnbindDmaDevice: {
		if(sqSpan.size() < sizeof(HelSqUnbindDmaDevice)) {
			infoLogger() << "Bad length for kHelSubmitUnbindDmaDevice" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqUnbindDmaDevice sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitUnbindDmaDevice(sqData.iommuHandle, sqData.id, queue, context);
		break;
	}
	case kHelSubmitActivateIommu: {
		if(sqSpan.size() < sizeof(HelSqActivateIommu)) {
			infoLogger() << "Bad length for kHelSubmitActivateIommu" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqActivateIommu sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitActivateIommu(sqData.iommuHandle, queue, context);
		break;
	}
	case kHelSubmitSetSwapRegion: {
		if(sqSpan.size() < sizeof(HelSqSetSwapRegion)) {
			infoLogger() << "Bad length for kHelSubmitSetSwapRegion" << frg::endlog;
			error = kHelErrBufferTooSmall;
			break;
		}
		HelSqSetSwapRegion sqData;
		memcpy(&sqData, sqSpan.data(), sizeof(sqData));
		error = doSubmitSetSwapRegion(sqData.swapHandle, queue, sqData.region,
				sqData.numPages, context);
		break;
	}
	default:
		error = kHelErrIllegalSyscall;
		infoLogger() << "thor: Bad opcode " << opcode << " in submission queue" << frg::endlog;
	}

	if (error) {
		// Right now, we are emitting a CQ element with context set to ~0 on submission failures.
		// TODO: Return the correct context but use the HelElement opcode field to distinguish
		//       submission failures and genuine completions.
		infoLogger() << "thor: Submission failure with error: " << error << frg::endlog;
		[] (smarter::shared_ptr<IpcQueue> queue, HelError error, enable_detached_coroutine) -> void {
			HelSimpleResult helResult{.error = error, .reserved = {}};
			QueueSource ipcSource{&helResult, sizeof(HelSimpleResult), nullptr};
			co_await queue->submit(&ipcSource, ~uintptr_t{0});
		}(std::move(queue), error,
			enable_detached_coroutine{getCurrentThread()->mainWorkQueue().lock()});
	}
}
