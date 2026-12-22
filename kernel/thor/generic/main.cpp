#include <algorithm>
#include <elf.h>
#include <frg/array.hpp>
#include <frg/cmdline.hpp>
#include <frg/string.hpp>
#include <hel.h>
#include <initgraph.hpp>
#include <thor-internal/arch-generic/cpu.hpp>
#include <thor-internal/arch-generic/timer.hpp>
#include <thor-internal/arch/paging.hpp>
#include <thor-internal/arch/system.hpp>
#include <thor-internal/cpu-state.hpp>
#include <thor-internal/debug.hpp>
#include <thor-internal/elf-notes.hpp>
#include <thor-internal/fiber.hpp>
#include <thor-internal/framebuffer/fb.hpp>
#include <thor-internal/irq.hpp>
#include <thor-internal/kcov.hpp>
#include <thor-internal/kerncfg.hpp>
#include <thor-internal/kernel-log.hpp>
#include <thor-internal/kernlet.hpp>
#include <thor-internal/load-balancing.hpp>
#include <thor-internal/main.hpp>
#include <thor-internal/module.hpp>
#include <thor-internal/physical.hpp>
#include <thor-internal/profile.hpp>
#include <thor-internal/random.hpp>
#include <thor-internal/servers.hpp>
#include <thor-internal/smbios/smbios.hpp>
#include <thor-internal/thread.hpp>
#include <thor-internal/traps.hpp>

namespace thor {

static constexpr bool logInitialization = false;
static constexpr bool logEveryPageFault = false;
static constexpr bool logUnhandledPageFaults = false;
static constexpr bool logEveryIrq = false;
static constexpr bool logOtherFaults = false;
static constexpr bool logEverySyscall = false;

bool debugToSerial = false;
bool debugToBochs = false;

frg::manual_box<InitrdImage> initrdImage;
MfsDirectory *mfsRoot;

void setupDebugging();

extern "C" void frg_panic(const char *cstring) {
	panicLogger() << "frg: Panic! " << cstring << frg::endlog;
}

extern ManagarmElfNote<Initrd> initrdNote;
THOR_DEFINE_ELF_NOTE(initrdNote){elf_note_type::initrd, {}};

extern ManagarmElfNote<CommandLine> commandLineNote;
THOR_DEFINE_ELF_NOTE(commandLineNote){elf_note_type::commandLine, {}};

frg::string_view getKernelCmdline() {
	return frg::string_view{reinterpret_cast<const char *>(commandLineNote->ptr)};
}

using InitializerPtr = void (*)();
extern "C" InitializerPtr __init_array_start[];
extern "C" InitializerPtr __init_array_end[];

// This function performs early initialization.
// It is called *before* running global constructors.
extern "C" void thorInitialize() {
	initializeArchitecture();

	if(debugOptionsNote->flags & eirDebugSerial)
		debugToSerial = true;
	if(debugOptionsNote->flags & eirDebugBochs)
		debugToBochs = true;
	setupDebugging();

	initializeBootFb(framebufferNote->fbAddress, framebufferNote->fbPitch,
			framebufferNote->fbWidth, framebufferNote->fbHeight,
			framebufferNote->fbBpp, framebufferNote->fbType,
			reinterpret_cast<void *>(framebufferNote->fbEarlyWindow));

	infoLogger() << "Starting Thor" << frg::endlog;

#ifdef THOR_KASAN
	infoLogger() << "thor: Using KASAN" << frg::endlog;
#endif

	KernelPageSpace::initialize();

	physicalAllocator.initialize();
	auto region = reinterpret_cast<EirRegion *>(physicalMemoryNote->regionInfo);
	for(size_t i = 0; i < physicalMemoryNote->numRegions; i++)
		physicalAllocator->bootstrapRegion(region[i].address, region[i].order,
				region[i].numRoots, reinterpret_cast<int8_t *>(region[i].buddyTree));
	infoLogger() << "thor: Number of available pages: "
			<< physicalAllocator->numFreePages() << frg::endlog;

	// Size of the reserve for contiguous allocations; rounded up to whole buddy roots.
	size_t contigReserveMib = 16;
	frg::array args = {
		frg::option{"thor.contig-reserve", frg::as_number(contigReserveMib)},
	};
	frg::parse_arguments(getKernelCmdline(), args);
	physicalAllocator->assignRootClasses(contigReserveMib << 20);

	kernelAlloc.initialize();

	infoLogger() << "thor: Basic memory management is ready" << frg::endlog;

	runCpuDataInitializers();
	initializeAsidContext(getCpuData());
}

extern "C" void thorRunConstructors() {
	infoLogger() << "There are "
			<< (__init_array_end - __init_array_start) << " constructors" << frg::endlog;
	for(InitializerPtr *p = __init_array_start; p != __init_array_end; ++p)
			(*p)();
}

// GlobalInitEngine implementation.

static constexpr bool printDotAnnotations = false;

void GlobalInitEngine::onRealizeNode(initgraph::Node *node) {
	if(node->type() == initgraph::NodeType::stage) {
		infoLogger() << "thor: Registering stage " << node->displayName()
				<< frg::endlog;
	}else if(node->type() == initgraph::NodeType::task) {
		infoLogger() << "thor: Registering task " << node->displayName()
				<< frg::endlog;
	}

	if(printDotAnnotations) {
		if(node->type() == initgraph::NodeType::stage) {
			infoLogger() << "thor, initgraph.dot: n" << node
					<< " [label=\"" << node->displayName() << "\", shape=box];" << frg::endlog;
		}else if(node->type() == initgraph::NodeType::task) {
			infoLogger() << "thor, initgraph.dot: n" << node
					<< " [label=\"" << node->displayName() << "\"];" << frg::endlog;
		}
	}
}

void GlobalInitEngine::onRealizeEdge(initgraph::Edge *edge) {
	if(printDotAnnotations)
		infoLogger() << "thor, initgraph.dot: n" << edge->source()
				<< " -> n" << edge->target() << ";" << frg::endlog;
}

void GlobalInitEngine::preActivate(initgraph::Node *node) {
	if(node->type() == initgraph::NodeType::task)
		infoLogger() << "thor: Running task " << node->displayName()
				<< frg::endlog;
}

void GlobalInitEngine::postActivate(initgraph::Node *node) {
	if(node->type() == initgraph::NodeType::stage)
		infoLogger() << "thor: Reached stage " << node->displayName()
				<< frg::endlog;
}

void GlobalInitEngine::reportUnreached(initgraph::Node *node) {
	if(node->type() == initgraph::NodeType::stage)
		infoLogger() << "thor: Initialization stage "
				<< node->displayName() << " could not be reached" << frg::endlog;
}

void GlobalInitEngine::onUnreached() {
	panicLogger() << "thor: There are initialization nodes"
			" that could not be reached (circular dependencies?)" << frg::endlog;
}

constinit GlobalInitEngine globalInitEngine;

initgraph::Stage *getTaskingAvailableStage() {
	static initgraph::Stage s{&globalInitEngine, "tasking-available"};
	return &s;
}

// Since we boot on a fiber, fibers must be available before we enter tasking mode.
initgraph::Edge fibersTaskingEdge{
	getFibersAvailableStage(),
	getTaskingAvailableStage()
};

extern "C" void thorMain() {
	infoLogger() << "thor: Entering main function" << frg::endlog;

	// Run the initgraph tasks that we need for tasking.
	globalInitEngine.run(getTaskingAvailableStage());

	initializeRandom();

	if(logInitialization)
		infoLogger() << "thor: Bootstrap processor initialized successfully."
				<< frg::endlog;

	// This has to be done after the scheduler is available.
	if(debugOptionsNote->flags & eirDebugKernelProfile)
		wantKernelProfile = true;
	initializeProfile();

	KernelFiber::run([=] () mutable {
		// Run all other initgraph tasks.
		globalInitEngine.run();

		transitionBootFb();

		smbios::publish();

		// Parse the initrd image.
		mfsRoot = frg::construct<MfsDirectory>(*kernelAlloc);
		{
			auto initrdBase = initrdNote->physicalBase;
			auto initrdLength = initrdNote->length;

			auto initrdMisalign = initrdBase & (kPageSize - 1);
			initrdBase &= ~(kPageSize - 1);
			initrdLength += initrdMisalign;

			auto initrdMemory = HardwareMemory::create(initrdBase,
				frg::align_up(initrdLength, kPageSize), CachingMode::null);
			if(!initrdMemory)
				panicLogger() << "thor: Failed to create initrd memory" << frg::endlog;
			initrdImage.initialize(std::move(*initrdMemory), initrdMisalign, initrdNote->length);

			auto base = static_cast<const char *>(KernelVirtualMemory::global().allocate(
					initrdLength));
			for(size_t pg = 0; pg < initrdLength; pg += kPageSize)
				KernelPageSpace::global().mapSingle4k(reinterpret_cast<VirtualAddr>(base) + pg,
				initrdBase + pg, 0, CachingMode::null);

			base += initrdMisalign;

			struct Header {
				char magic[6];
				char inode[8];
				char mode[8];
				char uid[8];
				char gid[8];
				char numLinks[8];
				char mtime[8];
				char fileSize[8];
				char devMajor[8];
				char devMinor[8];
				char rdevMajor[8];
				char rdevMinor[8];
				char nameSize[8];
				char check[8];
			};

			constexpr uint32_t type_mask = 0170000;
			constexpr uint32_t regular_type = 0100000;
			constexpr uint32_t directory_type = 0040000;

			auto parseHex = [] (const char *c, int n) {
				uint32_t v = 0;
				for(int i = 0; i < n; i++) {
					uint32_t d;
					if(*c >= 'a' && *c <= 'f') {
						d = *c++ - 'a' + 10;
					}else if(*c >= 'A' && *c <= 'F') {
						d = *c++ - 'A' + 10;
					}else if(*c >= '0' && *c <= '9') {
						d = *c++ - '0';
					}else{
						panicLogger() << "Unexpected character 0x" << frg::hex_fmt(*c)
								<< " in CPIO header" << frg::endlog;
						__builtin_unreachable();
					}
					v = (v << 4) | d;
				}
				return v;
			};

			auto p = base;
			auto limit = base + initrdNote->length;
			while(true) {
				Header header;
				assert(p + sizeof(Header) <= limit);
				memcpy(&header, p, sizeof(Header));

				auto magic = parseHex(header.magic, 6);
				assert(magic == 0x070701 || magic == 0x070702);

				auto mode = parseHex(header.mode, 8);
				auto name_size = parseHex(header.nameSize, 8);
				auto file_size = parseHex(header.fileSize, 8);
				auto data = p + ((sizeof(Header) + name_size + 3) & ~uint32_t{3});

				frg::string_view path{p + sizeof(Header), name_size - 1};
				if(path == "TRAILER!!!")
					break;

				MfsMetadata metadata{mode & 07777, parseHex(header.uid, 8), parseHex(header.gid, 8)};
				MfsDirectory *dir = mfsRoot;
				const char *it = path.data();
				const char *end = path.data() + path.size();
				while(true) {
					auto slash = std::find(it, end, '/');
					if(slash == end)
						break;

					auto segment = path.sub_string(it - path.data(), slash - it);
					auto child = dir->getTarget(segment);
					assert(child);
					assert(child->type == MfsType::directory);
					it = slash + 1;
					dir = static_cast<MfsDirectory *>(child);
				}

				if((mode & type_mask) == directory_type) {
					infoLogger() << "thor: initrd directory " << path << frg::endlog;

					auto name = frg::string<KernelAlloc>{*kernelAlloc,
							path.sub_string(it - path.data(), end - it)};
					dir->link(frg::string<KernelAlloc>{*kernelAlloc, std::move(name)},
							frg::construct<MfsDirectory>(*kernelAlloc, metadata));
				}else{
					assert((mode & type_mask) == regular_type);
	//				if(logInitialization)
						debugLogger() << "thor: initrd file " << path << frg::endlog;

					auto memoryOutcome = AllocatedMemory::create(rootHierarchy(),
							(file_size + (kPageSize - 1)) & ~size_t{kPageSize - 1});
					if(!memoryOutcome)
						panicLogger() << "thor: Failed to create memory" << frg::endlog;
					auto memory = std::move(*memoryOutcome);
					auto copyOutcome = KernelFiber::asyncBlockCurrent(memory->copyTo(0,
							data, file_size, fetchNone, {}));
					assert(copyOutcome);

					auto name = frg::string<KernelAlloc>{*kernelAlloc,
							path.sub_string(it - path.data(), end - it)};
					dir->link(std::move(name), frg::construct<MfsRegular>(*kernelAlloc,
							std::move(memory), file_size, metadata));
				}

				p = data + ((file_size + 3) & ~uint32_t{3});
			}
		}

		if(logInitialization)
			infoLogger() << "thor: Modules are set up successfully."
					<< frg::endlog;


#ifdef THOR_HAS_KCOV
		enableKcovHooks();
#endif

		// Launch initial user space programs.
		initializeKerncfg();
		initializeSvrctl();
		KernelFiber::asyncBlockCurrent(initPosixEmulation());
		infoLogger() << "thor: Launching user space." << frg::endlog;
		KernelFiber::asyncBlockCurrent(runMbus());
		initializeKernletCtl();
		KernelFiber::asyncBlockCurrent(runServerFromInitrd("usr/lib/managarm/server/freya.bin"));
		KernelFiber::asyncBlockCurrent(runServerFromInitrd("usr/lib/managarm/server/sif.bin"));
		KernelFiber::asyncBlockCurrent(runServerFromInitrd("usr/lib/managarm/server/swapserver.bin"));
		KernelFiber::asyncBlockCurrent(runServerFromInitrd("usr/lib/managarm/server/dmalog.bin"));
		KernelFiber::asyncBlockCurrent(runServerFromInitrd("usr/lib/managarm/server/kernletcc.bin"));
		KernelFiber::asyncBlockCurrent(runServerFromInitrd("usr/lib/managarm/server/posix-devserver.bin"));
		KernelFiber::asyncBlockCurrent(runServerFromInitrd("usr/lib/managarm/server/clocktracker.bin"));
		KernelFiber::asyncBlockCurrent(runServerFromInitrd("usr/lib/managarm/server/netserver.bin"));
		KernelFiber::asyncBlockCurrent(runServerFromInitrd("usr/lib/managarm/server/posix-subsystem.bin"));
		KernelFiber::asyncBlockCurrent(runServerFromInitrd("usr/lib/managarm/server/tty-virtio-console.bin"));
	});

	resumeWorkQueueFibers(getCpuData());

	infoLogger() << "thor: Entering initilization fiber." << frg::endlog;
	LoadBalancer::singleton().setOnline(getCpuData());
	setRcuOnline(getCpuData());
	setCpuState(getCpuData(), CpuState::online);
	auto *scheduler = &localScheduler.get();
	scheduler->update();
	scheduler->forceReschedule(false);
	scheduler->commitReschedule();
}

void handlePageFault(FaultImageAccessor image, uintptr_t address, Word errorCode) {
	assert(currentIpl() == ipl::exceptional);

	auto logFault = [&] {
		auto msg = infoLogger();
		msg << "thor: Page fault at " << (void *)address
				<< ", faulting ip: " << (void *)*image.ip() << "\n";
		msg << "Errors:";
		if(errorCode & kPfUser) {
			msg << " (User)";
		}else{
			msg << " (Supervisor)";
		}
		if(errorCode & kPfAccess) {
			msg << " (Access violation)";
		}else{
			msg << " (Page not present)";
		}
		if(errorCode & kPfWrite) {
			msg << " (Write)";
		}else if(errorCode & kPfInstruction) {
			msg << " (Instruction fetch)";
		}else{
			msg << " (Read)";
		}
		msg << frg::endlog;
	};

	if (!(errorCode & kPfUser) && inHigherHalf(address)) {
		KernelPageSpace::Cursor cursor{&KernelPageSpace::global(), address};

		auto ptePtr = cursor.getPtePtr();
		if (!ptePtr) {
			logFault();
			panicLogger() << "thor: Attempt to access unmapped kernel memory at "
					<< (void *)address << frg::endlog;
		}

		auto pte = __atomic_load_n(ptePtr, __ATOMIC_RELAXED);

		PageFlags flags = page_access::read;
		if (errorCode & kPfWrite)
			flags |= page_access::write;
		if (errorCode & kPfInstruction)
			flags |= page_access::execute;

		if (!KernelCursorPolicy::ptePageCanAccess(pte, flags)) {
			logFault();
			panicLogger() << "thor: Attempt to access kernel memory at "
					<< (void *)address << frg::endlog;
		}

		return;
	}

	smarter::borrowed_ptr<Thread> this_thread = getCurrentThread();
	assert(this_thread.get());

	auto address_space = this_thread->getAddressSpace();
	assert(!(errorCode & kPfBadTable));

	if(logEveryPageFault)
		logFault();

	// Panic on SMAP violations.
	if(!image.inUserMode()) {
		assert(!(errorCode & kPfUser));

		if(!image.allowUserPages()) {
			if(!logEveryPageFault)
				logFault();
			panicLogger() << "thor: SMAP fault." << frg::endlog;
		}
	}else{
		assert(errorCode & kPfUser);
	}

	// Try to handle the page fault.
	uint32_t flags = AddressSpace::kFaultSynchronous;
	if(errorCode & kPfWrite)
		flags |= AddressSpace::kFaultWrite;
	if(errorCode & kPfInstruction)
		flags |= AddressSpace::kFaultExecute;

	auto wq = this_thread->pagingWorkQueue();
	// Interrupts, kills and termination cancel waits for memory, such that threads that cannot make
	// progress can still be killed. The fault is taken again if the thread resumes.
	// System calls cannot be restarted, hence faults in the kernel are only cancelled by kills and
	// termination (after which the thread never returns to user mode); the user access then fails.
	auto handledError = Thread::asyncBlockCurrentInterruptible(
		[&] (async::cancellation_token ct) {
			return address_space->handleFault(address, flags, ct);
		},
		wq.get(),
		image.inUserMode() ? Condition{0} : condition::interrupt
	);
	if(!handledError && handledError.error() == Error::cancelled && image.inUserMode())
		return;
	// if the page fault was handled, return.
	if(handledError)
		return;

	// If we get here, the page fault could not be handled.

	if(logUnhandledPageFaults) {
		infoLogger() << "thor: Unhandled page fault"
				<< " at " << (void *)address
				<< ", faulting ip: " << (void *)*image.ip() << frg::endlog;
		logFault();
	}

	// Let the UAR error out if it is active.
	// Otherwise, panic on page faults in the kernel.
	// We must *not* save the state via interruptCurrent() if the exception is in the kernel.
	if(!image.inUserMode()) {
		if(handleUserAccessFault(address, errorCode & kPfWrite, image))
			return;

		if(!logEveryPageFault)
			logFault();
		panicLogger() << "thor: Page fault in kernel, at " << (void *)address
				<< ", faulting ip: " << (void *)*image.ip() << frg::endlog;
	}

	// Otherwise, interrupt the current thread.
	if(this_thread->flags & Thread::kFlagServer) {
		if(!logEveryPageFault)
			logFault();
		urgentLogger() << "thor: Page fault in server, at " << (void *)address
				<< ", faulting ip: " << (void *)*image.ip() << frg::endlog;
	}

	InterruptInfo info {
		address
	};

	switch(handledError.error()) {
		case Error::fault: info.pageFaultType = PageFaultType::NotMapped; break;
		case Error::badPermissions: info.pageFaultType = PageFaultType::BadPermissions; break;
		case Error::noMemory: info.pageFaultType = PageFaultType::OutOfMemory; break;
		case Error::noBacking: info.pageFaultType = PageFaultType::NoBacking; break;
		default:
			info.pageFaultType = PageFaultType::None;
			infoLogger() << "thor: unhandled page fault error 0x" << frg::hex_fmt{std::to_underlying(handledError.error())} << frg::endlog;
			break;
	}

	Thread::interruptCurrent(Interrupt::kIntrPageFault, image, info);
}

void handleOtherFault(FaultImageAccessor image, Interrupt fault) {
	assert(currentIpl() == ipl::exceptional);
	smarter::borrowed_ptr<Thread> this_thread = getCurrentThread();

	const char *name;
	switch(fault) {
	case kIntrDivByZero: name = "div-by-zero"; break;
	case kIntrBreakpoint: name = "breakpoint"; break;
	case kIntrGeneralFault: name = "general"; break;
	case kIntrIllegalInstruction: name = "illegal-instruction"; break;
	default:
		panicLogger() << "Unexpected fault code" << frg::endlog;
	}

	// We must *not* save the state via interruptCurrent() if the exception is in the kernel.
	if(!image.inUserMode()) {
		panicLogger() << "thor: Unhandled " << name << " fault in kernel"
				<< ", faulting ip: " << (void *)*image.ip() << frg::endlog;
	}

	if(logOtherFaults)
		infoLogger() << "thor: Unhandled " << name << " fault"
				<< ", faulting ip: " << (void *)*image.ip() << frg::endlog;

	if(this_thread->flags & Thread::kFlagServer) {
		urgentLogger() << "thor: " << name << " fault in server.\n"
				<< "Last ip: " << (void *)*image.ip() << frg::endlog;
		// TODO: Trigger a more-specific interrupt.
		Thread::interruptCurrent(kIntrPanic, image, {});
	}else{
		Thread::interruptCurrent(fault, image, {});
	}
}

void handleIrq(IrqImageAccessor, IrqPin *irq) {
	assert(!intsAreEnabled());
	assert(irq);
	auto cpuData = getCpuData();

	if(logEveryIrq)
		infoLogger() << "thor: IRQ " << irq->name() << frg::endlog;

	irq->raise();

	// Inject IRQ timing entropy into the PRNG accumulator.
	// Since we track the sequence number per CPU, we also include the CPU number.
	uint64_t tsc = getRawTimestampCounter();
	uint8_t entropy[6];
	entropy[0] = irq->hash(); // We may want to use more than 8 bits here.
	entropy[1] = cpuData->cpuIndex;
	entropy[2] = tsc & 0xFF; // Assumption: only the low 32 bits contain entropy.
	entropy[3] = (tsc >> 8) & 0xFF;
	entropy[4] = (tsc >> 16) & 0xFF;
	entropy[5] = (tsc >> 24) & 0xFF;
	injectEntropy(entropySrcIrqs, cpuData->irqEntropySeq++, entropy, 6);
}

void handleSyscall(SyscallImageAccessor image) {
	smarter::borrowed_ptr<Thread> this_thread = getCurrentThread();
	auto cpuData = getCpuData();
	if(logEverySyscall && *image.number() != kHelCallLog)
		infoLogger() << this_thread.get() << " on CPU " << cpuData->cpuIndex
				<< " syscall #" << *image.number() << frg::endlog;

	// TODO: The return in this code path prevents us from checking for signals!
	if(*image.number() >= kHelCallSuper) {
		Thread::interruptCurrent(static_cast<Interrupt>(kIntrSuperCall
				+ (*image.number() - kHelCallSuper)), image, {});
		return;
	}

	Word arg0 = *image.in0();
	Word arg1 = *image.in1();
	Word arg2 = *image.in2();
	Word arg3 = *image.in3();
	Word arg4 = *image.in4();
	Word arg5 = *image.in5();

	switch(*image.number()) {
	case kHelCallLog: {
		*image.error() = helLog((HelLogSeverity)arg0, (const char *)arg1, (size_t)arg2);
	} break;
	case kHelCallPanic: {
		Thread::interruptCurrent(kIntrPanic, image, {});
	} break;

	case kHelCallNop: {
		*image.error() = helNop();
	} break;
	case kHelCallSubmitAsyncNop: {
		*image.error() = helSubmitAsyncNop((HelHandle)arg0, (uintptr_t)arg1);
	} break;

	case kHelCallCreateUniverse: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helCreateUniverse(&handle);
		*image.out0() = handle;
	} break;
	case kHelCallTransferDescriptor: {
		HelHandle out_handle = kHelNullHandle;
		*image.error() = helTransferDescriptor(
			(HelHandle)arg0,
			(HelHandle)arg1,
			(uint32_t)arg2,
			(uint32_t)arg3,
			(uint32_t)arg4,
			&out_handle);
		*image.out0() = out_handle;
	} break;
	case kHelCallDescriptorInfo: {
		*image.error() = helDescriptorInfo((HelHandle)arg0, (HelDescriptorInfo *)arg1);
	} break;
	case kHelCallGetCredentials: {
		*image.error() = helGetCredentials((HelHandle)arg0, (uint32_t)arg1, (char *)arg2);
	} break;
	case kHelCallCloseDescriptor: {
		*image.error() = helCloseDescriptor((HelHandle)arg0, (HelHandle)arg1);
	} break;
	case kHelCallObtainHandle: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helObtainHandle((int)arg0, &handle);
		*image.out0() = handle;
	} break;

	case kHelCallCreateQueue: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helCreateQueue((const HelQueueParameters *)arg0, &handle);
		*image.out0() = handle;
	} break;
	case kHelCallDriveQueue: {
		*image.error() = helDriveQueue((HelHandle)arg0, (uint32_t)arg1, (uint32_t)arg2);
	} break;
	case kHelCallAlertQueue: {
		*image.error() = helAlertQueue((HelHandle)arg0);
	} break;

	case kHelCallAllocateMemory: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helAllocateMemory((HelHandle)arg0, (size_t)arg1, (uint32_t)arg2,
				(const HelAllocRestrictions *)arg3, &handle);
		*image.out0() = handle;
	} break;
	case kHelCallCreateKcovBuffer: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helCreateKcovBuffer((size_t)arg0, &handle);
		*image.out0() = handle;
	} break;
	case kHelCallEnableCoverage: {
		*image.error() = helEnableCoverage((HelHandle)arg0, (HelHandle)arg1, (uint32_t)arg2);
	} break;
	case kHelCallDisableCoverage: {
		*image.error() = helDisableCoverage((HelHandle)arg0);
	} break;
	case kHelCallCreateManagedMemory: {
		HelHandle backing_handle = kHelNullHandle;
		HelHandle frontal_handle = kHelNullHandle;
		*image.error() = helCreateManagedMemory((HelHandle)arg0, (size_t)arg1, (uint32_t)arg2,
				&backing_handle, &frontal_handle);
		*image.out0() = backing_handle;
		*image.out1() = frontal_handle;
	} break;
	case kHelCallCreateSwapSpace: {
		HelHandle backing_handle = kHelNullHandle;
		HelHandle swap_handle = kHelNullHandle;
		*image.error() = helCreateSwapSpace((HelHandle)arg0, (uint32_t)arg1,
				&backing_handle, &swap_handle);
		*image.out0() = backing_handle;
		*image.out1() = swap_handle;
	} break;
	case kHelCallAllocateSwappableMemory: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helAllocateSwappableMemory((HelHandle)arg0, (HelHandle)arg1,
				(size_t)arg2, (uint32_t)arg3, &handle);
		*image.out0() = handle;
	} break;
	case kHelCallCopyOnWrite: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helCopyOnWrite((HelHandle)arg0, (HelHandle)arg1, (HelHandle)arg2,
				(uintptr_t)arg3, (size_t)arg4, &handle);
		*image.out0() = handle;
	} break;
	case kHelCallAccessPhysical: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helAccessPhysical((HelHandle)arg0, (uintptr_t)arg1, (size_t)arg2, (uint32_t)arg3, &handle);
		*image.out0() = handle;
	} break;
	case kHelCallCreateIndirectMemory: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helCreateIndirectMemory((size_t)arg0, &handle);
		*image.out0() = handle;
	} break;
	case kHelCallCreateSliceView: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helCreateSliceView((HelHandle)arg0, (uintptr_t)arg1, (size_t)arg2,
				(uint32_t)arg3, &handle);
		*image.out0() = handle;
	} break;
	case kHelCallCreateSpace: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helCreateSpace(&handle);
		*image.out0() = handle;
	} break;
	case kHelCallExtendHierarchy: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helExtendHierarchy(
			(HelHandle)arg0,
			(const HelHierarchyParameters *)arg1,
			&handle
		);
		*image.out0() = handle;
	} break;
	case kHelCallQueryHierarchy: {
		*image.error() = helQueryHierarchy((HelHandle)arg0, (HelHierarchyStats *)arg1);
	} break;
	case kHelCallCreateDmaSpace: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helCreateDmaSpace((HelHandle)arg0,
				(const HelDmaReservedRegion *)arg1, (size_t)arg2, (uint32_t)arg3, &handle);
		*image.out0() = handle;
	} break;
	case kHelCallAccessIommu: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helAccessIommu((HelHandle)arg0, (uint32_t)arg1, (uint64_t)arg2, &handle);
		*image.out0() = handle;
	} break;
	case kHelCallConfigureIrq: {
		*image.error() = helConfigureIrq((HelHandle)arg0, (uint32_t)arg1, (uint32_t)arg2);
	} break;
	case kHelCallMapMemory: {
		void *actual_pointer = nullptr;
		*image.error() = helMapMemory((HelHandle)arg0, (HelHandle)arg1,
				(void *)arg2, (uintptr_t)arg3, (size_t)arg4, (uint32_t)arg5, &actual_pointer);
		*image.out0() = (Word)actual_pointer;
	} break;
	case kHelCallUnmapMemory: {
		*image.error() = helUnmapMemory((HelHandle)arg0, (void *)arg1, (size_t)arg2);
	} break;
	case kHelCallPointerPhysical: {
		uintptr_t physical = 0;
		*image.error() = helPointerPhysical((HelHandle)arg0, (void *)arg1, &physical);
		*image.out0() = physical;
	} break;
	case kHelCallMemoryInfo: {
		size_t size = 0;
		*image.error() = helMemoryInfo((HelHandle)arg0, &size);
		*image.out0() = size;
	} break;
	case kHelCallUpdateMemory: {
		*image.error() = helUpdateMemory((HelHandle)arg0, (int)arg1,
				(uintptr_t)arg2, (size_t)arg3);
	} break;
	case kHelCallLoadahead: {
		*image.error() = helLoadahead((HelHandle)arg0, (uintptr_t)arg1, (size_t)arg2);
	} break;
	case kHelCallCreateVirtualizedSpace: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helCreateVirtualizedSpace(&handle);
		*image.out0() = handle;
	} break;
	case kHelCallCreateVirtualizedCpu: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helCreateVirtualizedCpu((HelHandle)arg0, &handle);
		*image.out0() = handle;
		break;
	}
	case kHelCallRunVirtualizedCpu: {
		*image.error() = helRunVirtualizedCpu((HelHandle)arg0,
				(const HelVmexitCompletion *)arg1, (HelVmexitReason *)arg2);
		break;
	}
	case kHelCallAssertVirtualizedIrq: {
		*image.error() = helAssertVirtualizedIrq((HelHandle)arg0, (uint64_t)arg1, (uint8_t)arg2);
		break;
	}
	case kHelCallKickVirtualizedCpu: {
		*image.error() = helKickVirtualizedCpu((HelHandle)arg0);
		break;
	}
	case kHelCallGetRandomBytes: {
		size_t actualSize = 0;
		*image.error() = helGetRandomBytes((void *)arg0, (size_t)arg1, &actualSize);
		*image.out0() = actualSize;
	} break;
	case kHelCallCreateThread: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helCreateThread((HelHandle)arg0, (HelHandle)arg1,
				(HelHandle)arg2, (void *)arg3, (void *)arg4, (uint32_t)arg5, &handle);
		*image.out0() = handle;
	} break;
	case kHelCallQueryThreadStats: {
		*image.error() = helQueryThreadStats((HelHandle)arg0, (HelThreadStats *)arg1);
	} break;
	case kHelCallSetPriority: {
		*image.error() = helSetPriority((HelHandle)arg0, (int)arg1);
	} break;
	case kHelCallYield: {
		*image.error() = helYield();
	} break;
	case kHelCallKillThread: {
		*image.error() = helKillThread((HelHandle)arg0);
	} break;
	case kHelCallInterruptThread: {
		*image.error() = helInterruptThread((HelHandle)arg0);
	} break;
	case kHelCallResume: {
		*image.error() = helResume((HelHandle)arg0);
	} break;
	case kHelCallLoadRegisters: {
		*image.error() = helLoadRegisters((HelHandle)arg0, (int)arg1, (void *)arg2);
	} break;
	case kHelCallStoreRegisters: {
		*image.error() = helStoreRegisters((HelHandle)arg0, (int)arg1, (const void *)arg2);
	} break;
	case kHelCallWriteFsBase: {
		*image.error() = helWriteFsBase((void *)arg0);
	} break;
	case kHelCallReadFsBase: {
		void *pointer = nullptr;
		*image.error() = helReadFsBase(&pointer);
		*image.out0() = (Word)pointer;
	} break;
	case kHelCallWriteGsBase: {
		*image.error() = helWriteGsBase((void *)arg0);
	} break;
	case kHelCallReadGsBase: {
		void *pointer = nullptr;
		*image.error() = helReadGsBase(&pointer);
		*image.out0() = (Word)pointer;
	} break;
	case kHelCallGetClock: {
		uint64_t counter = 0;
		*image.error() = helGetClock(&counter);
		*image.out0() = counter;
	} break;
	case kHelCallCreateStream: {
		HelHandle lane1 = kHelNullHandle;
		HelHandle lane2 = kHelNullHandle;
		*image.error() = helCreateStream(&lane1, &lane2, (uint32_t) arg0);
		*image.out0() = lane1;
		*image.out1() = lane2;
	} break;
	case kHelCallShutdownLane: {
		*image.error() = helShutdownLane((HelHandle)arg0);
	} break;

	case kHelCallFutexWait: {
		*image.error() = helFutexWait((int *)arg0, (int)arg1, (int64_t)arg2);
	} break;
	case kHelCallFutexWake: {
		*image.error() = helFutexWake((int *)arg0, (unsigned int)arg1);
	} break;

	case kHelCallCreateOneshotEvent: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helCreateOneshotEvent(&handle);
		*image.out0() = handle;
	} break;
	case kHelCallCreateBitsetEvent: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helCreateBitsetEvent(&handle);
		*image.out0() = handle;
	} break;
	case kHelCallCreateSequencedEvent: {
		HelHandle waitHandle = kHelNullHandle;
		HelHandle raiseHandle = kHelNullHandle;
		*image.error() = helCreateSequencedEvent(&waitHandle, &raiseHandle);
		*image.out0() = waitHandle;
		*image.out1() = raiseHandle;
	} break;
	case kHelCallRaiseEvent: {
		*image.error() = helRaiseEvent((HelHandle)arg0);
	} break;
	case kHelCallAccessIrq: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helAccessIrq((HelHandle)arg0, (uint32_t)arg1, (uint64_t)arg2, (uint64_t)arg3,
				(const char *)arg4, &handle);
		*image.out0() = handle;
	} break;
	case kHelCallHandleIrq: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helHandleIrq((HelHandle)arg0, &handle);
		*image.out0() = handle;
	} break;
	case kHelCallAcknowledgeIrq: {
		*image.error() = helAcknowledgeIrq((HelHandle)arg0, (uint32_t)arg1, (uint64_t)arg2);
	} break;
	case kHelCallAutomateIrq: {
		*image.error() = helAutomateIrq((HelHandle)arg0, (uint32_t)arg1, (HelHandle)arg2);
	} break;
	case kHelCallQueryMsiInfo: {
		*image.error() = helQueryMsiInfo((HelHandle)arg0, (HelMsiInfo *)arg1);
	} break;

	case kHelCallAccessIo: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helAccessIo((HelHandle)arg0, (uintptr_t *)arg1, (size_t)arg2, &handle);
		*image.out0() = handle;
	} break;
	case kHelCallEnableIo: {
		*image.error() = helEnableIo((HelHandle)arg0);
	} break;

	case kHelCallBindKernlet: {
		HelHandle bound_handle = kHelNullHandle;
		*image.error() = helBindKernlet((HelHandle)arg0, (const HelKernletData *)arg1,
				(size_t)arg2, &bound_handle);
		*image.out0() = bound_handle;
	} break;

	case kHelCallGetAffinity: {
		*image.error() = helGetAffinity((HelHandle)arg0, (uint8_t *)arg1, (size_t)arg2, (size_t*)arg3);
	} break;
	case kHelCallSetAffinity: {
		*image.error() = helSetAffinity((HelHandle)arg0, (uint8_t *)arg1, (size_t)arg2);
	} break;
	case kHelCallGetCurrentCpu: {
		int cpu = 0;
		*image.error() = helGetCurrentCpu(&cpu);
		*image.out0() = (Word)cpu;
	} break;

	case kHelCallQueryRegisterInfo: {
		*image.error() = helQueryRegisterInfo((int)arg0, (HelRegisterInfo *)arg1);
	} break;

	case kHelCallCreateToken: {
		HelHandle handle = kHelNullHandle;
		*image.error() = helCreateToken(&handle);
		*image.out0() = handle;
	} break;

	default:
		*image.error() = kHelErrIllegalSyscall;
	}

	Thread::handleConditions(image);
}

} // namespace thor
