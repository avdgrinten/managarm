#include <signal.h>
#include <print>

#include "observations.hpp"
#include "ostrace.hpp"

#include <frg/scope_exit.hpp>
#include <protocols/posix/data.hpp>
#include <protocols/posix/supercalls.hpp>

#include "debug-options.hpp"

namespace {

void alertRemoteQueue(Process *self) {
	HelHandle handle;
	auto err = helTransferDescriptor(
	    self->accessThreadPage()->queueHandle,
	    self->vmContext()->getUniverse().getHandle(),
	    kHelTransferDescriptorIn,
		kHelRightSignal,
		kHelRightSignal,
	    &handle
	);

	if (err == kHelErrNone) {
		if (int alertErr = helAlertQueue(handle); alertErr != kHelErrNone)
			std::println(
				"posix: unexpected error {} for helAlertQueue(queueHandle)",
		    	_helErrorString(alertErr)
			);
		HEL_CHECK(helCloseDescriptor(kHelThisUniverse, handle));
	} else if (err != kHelErrNoDescriptor) {
		// We ignore kHelErrNoDescriptor because a thread might not (yet) have set up a queue,
		// but might have received a signal (e.g. via pthread_kill).
		std::println(
		    "posix: unexpected error {} for helTransferDescriptor(queueHandle)",
		    _helErrorString(err)
		);
	}
}

// Accept pending signals. Either handle them or park the accepted signal in delayedSignal.
// See the delayedSignal's comment in the Process class for the rationale.
async::result<bool> handlePendingSignalsFromObservation(Process *self) {
	if constexpr (logSignals)
		std::println("posix: checking if we should raise pending signals; delayedSignal={}", bool(self->delayedSignal));

	while (true) {
		// Signals that arrive while the group is stopped stay pending until it is continued.
		co_await self->parkWhileStopped();
		// Resuming from a supercall does not handle the latched interrupt, so terminate here.
		if (self->forceTermination) {
			co_await self->terminate();
			co_return false;
		}

		if (self->delayedSignal) {
			// A delayedSignal is handled by superSigRaise before calling into this function.
			// For other observations, if there is a delayedSignal, we cannot accept other signals
			// until the delayedSignal has been handled.
			co_return true;
		}

		auto active =
		    co_await self->fetchSignal(~self->signalMask(), true);
		if constexpr (logSignals)
			std::println("posix: active SignalItem={}", bool(active));

		if (!active)
			co_return true;

		auto handling = self->threadGroup()->signalContext()->acceptSignal(active, self);
		if constexpr (logSignals)
			std::println("posix: signal={} handling={}", active->signalNumber, handling);

		if (handling.stopped) {
			// Like ignored signals, stops are not observable by the thread, hence the global signal
			// flag does not apply.
			self->threadGroup()->initiateStop(active, self);
			delete active;
			continue;
		}

		if (handling.ignored) {
			co_await self->threadGroup()->signalContext()->raiseContext(active, self, handling);
			continue;
		}

		if (self->checkOrRequestSignalRaise()) {
			if constexpr (logSignals)
				std::println("posix: raising signal");
			bool killed = co_await self->threadGroup()->signalContext()->raiseContext(
			    active, self, handling
			);
			if (killed)
				co_return false;
			// Continue dequeuing signals here until only blocked signals remain.
		} else {
			if constexpr (logSignals)
				std::println("posix: making signal delayed");
			// checkOrRequestSignalRaise() has set globalSignalFlag to 2.
			// The alert wakes a wait that already passed its globalSignalFlag check.
			alertRemoteQueue(self);
			self->delayedSignal = active;
			self->delayedSignalHandling = handling;
			co_return true;
		}
	}
}

} // namespace

async::result<void> observeThread(std::shared_ptr<Process> self,
		std::shared_ptr<Generation> generation) {
	auto thread = self->threadDescriptor();

	while(true) {
		if(generation->inTermination)
			break;

		helix::Observe observe;
		auto &&submit = helix::submitObserve(thread, &observe,
				helix::Dispatcher::global());
		co_await submit.async_wait();

		// Usually, we should terminate via the generation->inTermination check above.
		if(observe.error() == kHelErrThreadTerminated) {
			std::cout << "\e[31m" "posix: Thread terminated unexpectedly" "\e[39m" << std::endl;
			co_return;
		}

		HEL_CHECK(observe.error());

		protocols::ostrace::Timer timer;

		frg::scope_exit traceOnExit{[&] {
			if(posix::ostContext.isActive()) {
				posix::ostContext.emit(
					posix::ostEvtObservation,
					posix::ostAttrRequest(observe.observation()),
					posix::ostAttrTime(timer.elapsed())
				);
			}
		}};

		if(observe.observation() == kHelObserveSuperCall + posix::superAnonAllocate) {
			uintptr_t gprs[kHelNumGprs];
			HEL_CHECK(helLoadRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
			size_t size = gprs[kHelRegArg0];

			void *address = (co_await self->vmContext()->mapFile(0,
					{}, nullptr,
					0, size, true, kHelMapProtRead | kHelMapProtWrite)).unwrap();

			gprs[kHelRegError] = kHelErrNone;
			gprs[kHelRegOut0] = reinterpret_cast<uintptr_t>(address);
			HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
			HEL_CHECK(helResume(thread.getHandle()));
		}else if(observe.observation() == kHelObserveSuperCall + posix::superAnonDeallocate) {
			uintptr_t gprs[kHelNumGprs];
			HEL_CHECK(helLoadRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));

			auto result = co_await self->vmContext()->unmapFile(
					reinterpret_cast<void *>(gprs[kHelRegArg0]), gprs[kHelRegArg1]);

			gprs[kHelRegError] = result ? kHelErrNone : kHelErrIllegalArgs;
			gprs[kHelRegOut0] = 0;
			HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
			HEL_CHECK(helResume(thread.getHandle()));
		}else if(observe.observation() == kHelObserveSuperCall + posix::superGetProcessData) {
			auto vmContext = self->vmContext();
			posix::ManagarmProcessData data = {
				self->clientPosixLane(),
				vmContext->clientMbusLane(),
				self->clientThreadPage(),
				static_cast<posix::FdSlot *>(self->clientFileTable()),
				fileTableSize,
				self->clientClkTrackerPage(),
				vmContext->clientHierarchyHandle(),
			};

			if(logRequests)
				std::cout << "posix: GET_PROCESS_DATA supercall" << std::endl;
			uintptr_t gprs[kHelNumGprs];
			HEL_CHECK(helLoadRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
			auto writeSize = std::min(gprs[kHelRegArg1], sizeof(posix::ManagarmProcessData));
			auto storeData = co_await helix_ng::writeMemory(thread, gprs[kHelRegArg0],
					writeSize, &data);
			HEL_CHECK(storeData.error());
			gprs[kHelRegError] = kHelErrNone;
			HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
			HEL_CHECK(helResume(thread.getHandle()));
		}else if(observe.observation() == kHelObserveSuperCall + posix::superFork) {
			if(logRequests)
				std::cout << "posix: fork supercall" << std::endl;
			auto forkResult = co_await Process::fork(self);
			if(!forkResult) {
				// The group is exiting; completeTermination() waits for this thread.
				assert(forkResult.error() == Error::interrupted);
				co_await self->terminate();
				break;
			}
			auto child = forkResult.value();

			// Copy registers from the current thread to the new one.
			auto new_thread = child->threadDescriptor().getHandle();
			uintptr_t pcrs[2], gprs[kHelNumGprs], thrs[2];
			HEL_CHECK(helLoadRegisters(thread.getHandle(), kHelRegsProgram, &pcrs));
			HEL_CHECK(helLoadRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
			HEL_CHECK(helLoadRegisters(thread.getHandle(), kHelRegsThread, &thrs));

			HEL_CHECK(helStoreRegisters(new_thread, kHelRegsProgram, &pcrs));
			HEL_CHECK(helStoreRegisters(new_thread, kHelRegsThread, &thrs));

			// Setup post supercall registers in both threads and finally resume the threads.
			gprs[kHelRegError] = kHelErrNone;
			gprs[kHelRegOut0] = child->pid();
			HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));

			gprs[kHelRegOut0] = 0;
			HEL_CHECK(helStoreRegisters(new_thread, kHelRegsGeneral, &gprs));

			HEL_CHECK(helResume(thread.getHandle()));
			child->startServe();
		}else if(observe.observation() == kHelObserveSuperCall + posix::superClone) {
			if(logRequests)
				std::cout << "posix: clone supercall" << std::endl;
			uintptr_t gprs[kHelNumGprs];
			HEL_CHECK(helLoadRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));

			void *ip = reinterpret_cast<void *>(gprs[kHelRegArg0]);
			void *sp = reinterpret_cast<void *>(gprs[kHelRegArg1]);

			posix::superCloneArgs args{};
			if (gprs[kHelRegArg2]) {
				auto loadArgs = co_await helix_ng::readMemory(self->vmContext()->getSpace(),
						gprs[kHelRegArg2], sizeof(args), &args);
				HEL_CHECK(loadArgs.error());
			}

			auto cloneResult = co_await Process::clone(self, ip, sp, &args);
			if(!cloneResult && cloneResult.error() == Error::interrupted) {
				// The group is exiting; completeTermination() waits for this thread.
				co_await self->terminate();
				break;
			}

			gprs[kHelRegError] = kHelErrNone;

			if (cloneResult) {
				gprs[kHelRegOut0] = static_cast<uintptr_t>(managarm::posix::Errors::SUCCESS);
				gprs[kHelRegOut1] = cloneResult.value()->tid();
			} else {
				gprs[kHelRegOut0] = static_cast<uintptr_t>(cloneResult.error() | toPosixProtoError);
			}
			HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));

			HEL_CHECK(helResume(thread.getHandle()));
			if (cloneResult)
				cloneResult.value()->startServe();
		}else if(observe.observation() == kHelObserveSuperCall + posix::superExecve) {
			if(logRequests)
				std::cout << "posix: execve supercall" << std::endl;
			uintptr_t gprs[kHelNumGprs];
			HEL_CHECK(helLoadRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));

			std::string path;
			path.resize(gprs[kHelRegArg1]);
			auto loadPath = co_await helix_ng::readMemory(self->vmContext()->getSpace(),
					gprs[kHelRegArg0], gprs[kHelRegArg1], path.data());
			HEL_CHECK(loadPath.error());

			std::string args_area;
			args_area.resize(gprs[kHelRegArg3]);
			auto loadArgs = co_await helix_ng::readMemory(self->vmContext()->getSpace(),
					gprs[kHelRegArg2], gprs[kHelRegArg3], args_area.data());
			HEL_CHECK(loadArgs.error());

			std::string env_area;
			env_area.resize(gprs[kHelRegArg5]);
			auto loadEnv = co_await helix_ng::readMemory(self->vmContext()->getSpace(),
					gprs[kHelRegArg4], gprs[kHelRegArg5], env_area.data());
			HEL_CHECK(loadEnv.error());

			if(logRequests || logPaths)
				std::cout << "posix: execve path: " << path << std::endl;

			// Parse both the arguments and the environment areas.
			size_t k;

			// Linux faults on strings that run past the readable area; do the same for unterminated areas.
			bool unterminated = false;

			std::vector<std::string> args;
			k = 0;
			while(k < args_area.size()) {
				auto d = args_area.find(char(0), k);
				if(d == std::string::npos) {
					unterminated = true;
					break;
				}
				args.push_back(args_area.substr(k, d - k));
//				std::cout << "arg: " << args.back() << std::endl;
				k = d + 1;
			}

			std::vector<std::string> env;
			k = 0;
			while(k < env_area.size()) {
				auto d = env_area.find(char(0), k);
				if(d == std::string::npos) {
					unterminated = true;
					break;
				}
				env.push_back(env_area.substr(k, d - k));
//				std::cout << "env: " << env.back() << std::endl;
				k = d + 1;
			}

			if(unterminated) {
				gprs[kHelRegError] = kHelErrNone;
				gprs[kHelRegOut0] = EFAULT;
				HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
				HEL_CHECK(helResume(thread.getHandle()));
				continue;
			}

			auto error = co_await Process::exec(self,
					path, std::move(args), std::move(env));
			if(error == Error::success) {
				// Continue
			}else if(error == Error::noSuchFile) {
				gprs[kHelRegError] = kHelErrNone;
				gprs[kHelRegOut0] = ENOENT;
				HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));

				HEL_CHECK(helResume(thread.getHandle()));
			}else if(error == Error::badExecutable || error == Error::eof) {
				gprs[kHelRegError] = kHelErrNone;
				gprs[kHelRegOut0] = ENOEXEC;
				HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));

				HEL_CHECK(helResume(thread.getHandle()));
			}else {
				// Unhandled error, log and bubble up EIO
				std::cout << "posix: exec: unhandled error from Process::exec, we got: " << (int)error << std::endl;
				gprs[kHelRegError] = kHelErrNone;
				gprs[kHelRegOut0] = EIO;
				HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));

				HEL_CHECK(helResume(thread.getHandle()));
			}
		}else if(observe.observation() == kHelObserveSuperCall + posix::superExit) {
			if(logRequests)
				std::cout << "posix: EXIT supercall" << std::endl;

			uintptr_t gprs[kHelNumGprs];
			HEL_CHECK(helLoadRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
			auto code = gprs[kHelRegArg0];

			// Claimed before terminate(), such that a termination that is requested meanwhile cannot
			// replace the exit code.
			auto tg = self->threadGroup();
			bool claimed = tg->requestTermination(TerminationByExit{static_cast<int>(code & 0xFF)});
			co_await self->terminate();
			if (claimed)
				co_await tg->completeTermination();
		}else if(observe.observation() == kHelObserveSuperCall + posix::superThreadExit) {
			if(logRequests)
				std::cout << "posix: THREAD_EXIT supercall" << std::endl;

			uintptr_t gprs[kHelNumGprs];
			HEL_CHECK(helLoadRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
			auto code = gprs[kHelRegArg0];

			bool lastInGroup;
			co_await self->terminate(&lastInGroup);
			if (lastInGroup)
				co_await self->threadGroup()->terminateGroup(TerminationByExit{static_cast<int>(code & 0xFF)});
			else
				self->threadGroup()->checkStopComplete();
		}else if(observe.observation() == kHelObserveSuperCall + posix::superSigMask) {
			if(logRequests)
				std::cout << "posix: SIG_MASK supercall" << std::endl;

			uintptr_t gprs[kHelNumGprs];
			HEL_CHECK(helLoadRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
			auto mode = gprs[kHelRegArg0];
			auto mask = gprs[kHelRegArg1];

			int err = 0;
			uint64_t former = self->signalMask();
			if(mode == SIG_SETMASK) {
				self->setSignalMask(mask);
			}else if(mode == SIG_BLOCK) {
				self->setSignalMask(former | mask);
			}else if(mode == SIG_UNBLOCK) {
				self->setSignalMask(former & ~mask);
			}else{
				err = EINVAL;
			}

			gprs[kHelRegError] = 0;
			gprs[kHelRegOut0] = err;
			gprs[kHelRegOut1] = former;
			gprs[kHelRegOut2] = self->enteredSignalSeq();
			HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));

			if (!co_await handlePendingSignalsFromObservation(self.get()))
				break;

			HEL_CHECK(helResume(thread.getHandle()));
		}else if(observe.observation() == kHelObserveSuperCall + posix::superSigRaise) {
			if(logRequests || logSignals)
				std::cout << "posix: SIG_RAISE supercall" << std::endl;

			uintptr_t gprs[kHelNumGprs];
			HEL_CHECK(helLoadRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));

			gprs[kHelRegError] = 0;
			HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));

			if(!self->checkSignalRaise())
				std::cout << "\e[33m" "posix: Ignoring global signal flag "
						"in SIG_RAISE supercall" "\e[39m" << std::endl;
			bool killed = false;

			if(self->delayedSignal) {
				killed = co_await self->threadGroup()->signalContext()->raiseContext(self->delayedSignal, self.get(), *self->delayedSignalHandling);
				self->delayedSignal = nullptr;
				self->delayedSignalHandling = std::nullopt;
			} else {
				std::println("posix: userspace misbehavior, superSigRaise called without available signal");
			}

			// After raising delayedSignal, drain the signal queue so that signals that arrived
			// during the SignalGuard (including fatal ones) are handled at this dispatch point.
			if(!killed && !co_await handlePendingSignalsFromObservation(self.get()))
				killed = true;

			if(killed)
				break;
			HEL_CHECK(helResume(thread.getHandle()));
		}else if(observe.observation() == kHelObserveSuperCall + posix::superSigRestore) {
			if(logRequests || logSignals)
				std::cout << "posix: SIG_RESTORE supercall" << std::endl;

			if(co_await self->threadGroup()->signalContext()->restoreContext(thread, self.get()))
				break;

			if (!co_await handlePendingSignalsFromObservation(self.get()))
				break;

			HEL_CHECK(helResume(thread.getHandle()));
		}else if(observe.observation() == kHelObserveSuperCall + posix::superSigKill) {
			if(logRequests || logSignals)
				std::cout << "posix: SIG_KILL supercall" << std::endl;

			uintptr_t gprs[kHelNumGprs];
			HEL_CHECK(helLoadRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
			auto mode = posix::SuperKillMode(gprs[kHelRegArg0]);

			gprs[kHelRegError] = 0;
			gprs[kHelRegOut0] = 0;

			if (mode != posix::SuperKillMode::Kill && mode != posix::SuperKillMode::QueueInfo) {
				gprs[kHelRegOut0] = EINVAL;
				HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
				HEL_CHECK(helResume(thread.getHandle()));
				continue;
			}

			auto tgid = (intptr_t) gprs[kHelRegArg1];
			auto tid = (intptr_t) gprs[kHelRegArg2];

			UserSignal si;
			int sn = 0;

			if (mode == posix::SuperKillMode::Kill) {
				sn = gprs[kHelRegArg3];

				si.pid = self->pid();
				si.uid = self->threadGroup()->uid();
				si.code = tid ? SI_TKILL : SI_USER;
			} else {
				assert(mode == posix::SuperKillMode::QueueInfo);

				siginfo_t info{};
				auto load = co_await helix_ng::readMemory(
					self->vmContext()->getSpace(), gprs[kHelRegArg3], sizeof(info), &info
				);
				HEL_CHECK(load.error());

				if (tgid != self->pid()) {
					// These restrictions only apply if the signal is sent to any other process.
					if (info.si_code >= 0 || info.si_code == SI_TKILL) {
						gprs[kHelRegOut0] = EPERM;
						HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
						HEL_CHECK(helResume(thread.getHandle()));
						continue;
					}
				}

				sn = info.si_signo;
				si.code = info.si_code;
				si.err_no = info.si_errno;
				si.pid = info.si_pid;
				si.uid = info.si_uid;
				si.val = info.si_value;
			}

			std::shared_ptr<ProcessGroup> targetProcessGroup;
			std::shared_ptr<ThreadGroup> targetThreadGroup;
			std::shared_ptr<Process> targetThread;

			if (!tgid) {
				if(logSignals)
					std::println("posix: SIG_KILL on PGRP {} (self)", self->pid());
				targetProcessGroup = self->pgPointer();
				if (!targetProcessGroup) {
					gprs[kHelRegOut0] = ESRCH;
					HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
					HEL_CHECK(helResume(thread.getHandle()));
					continue;
				}
			} else if (tgid == -1) {
				std::println("posix: SIG_KILL(-1) is ignored!");
				gprs[kHelRegOut0] = EPERM;
				HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
				HEL_CHECK(helResume(thread.getHandle()));
				continue;
			} else if (tgid > 0) {
				targetThreadGroup = ThreadGroup::findThreadGroup(tgid);
				if (!targetThreadGroup) {
					gprs[kHelRegOut0] = ESRCH;
					HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
					HEL_CHECK(helResume(thread.getHandle()));
					continue;
				}

				if (tid) {
					targetThread = targetThreadGroup->findThread(tid);
					if (!targetThread) {
						gprs[kHelRegOut0] = ESRCH;
						HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
						HEL_CHECK(helResume(thread.getHandle()));
						continue;
					}
				}
			} else {
				if(logSignals)
					std::println("posix: SIG_KILL on PGRP {} (self)", -tgid);
				targetProcessGroup = ProcessGroup::findProcessGroup(-tgid);
				if (!targetProcessGroup) {
					gprs[kHelRegOut0] = ESRCH;
					HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
					HEL_CHECK(helResume(thread.getHandle()));
					continue;
				}
			}

			if(sn < 0 || sn > 64) {
				gprs[kHelRegOut0] = EINVAL;
				HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
				HEL_CHECK(helResume(thread.getHandle()));
				continue;
			}

			HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));

			if(sn) {
				if(targetProcessGroup) {
					targetProcessGroup->issueSignalToGroup(sn, si);
				} else if (targetThread) {
					targetThread->issueThreadSignal(sn, si);
				} else {
					targetThreadGroup->issueThreadGroupSignal(sn, si);
				}
			}

			// If the process signalled itself, we should process the signal before resuming.
			if (!co_await handlePendingSignalsFromObservation(self.get()))
				break;

			HEL_CHECK(helResume(thread.getHandle()));
		}else if(observe.observation() == kHelObserveSuperCall + posix::superSigAltStack) {
			// sigaltstack is implemented as a supercall because it
			// needs to access the thread's registers.

			if(logRequests || logSignals)
				std::cout << "posix: SIGALTSTACK supercall" << std::endl;

			uintptr_t gprs[kHelNumGprs];
			uintptr_t pcrs[2];
			HEL_CHECK(helLoadRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
			HEL_CHECK(helLoadRegisters(thread.getHandle(), kHelRegsProgram, &pcrs));

			auto ss = gprs[kHelRegArg0];
			auto oss = gprs[kHelRegArg1];

			if (oss) {
				stack_t st{};
				st.ss_sp = reinterpret_cast<void *>(self->altStackSp());
				st.ss_size = self->altStackSize();
				st.ss_flags = (self->isOnAltStack(pcrs[kHelRegSp]) ? SS_ONSTACK : 0)
						| (self->isAltStackEnabled() ? 0 : SS_DISABLE);

				auto store = co_await helix_ng::writeMemory(self->vmContext()->getSpace(),
						oss, sizeof(stack_t), &st);
				HEL_CHECK(store.error());
			}

			int error = 0;

			if (ss) {
				stack_t st{};

				auto load = co_await helix_ng::readMemory(self->vmContext()->getSpace(),
						ss, sizeof(stack_t), &st);
				HEL_CHECK(load.error());

				if (st.ss_flags & ~SS_DISABLE) {
					error = EINVAL;
				} else if (self->isOnAltStack(pcrs[kHelRegSp])) {
					error = EPERM;
				} else {
					self->setAltStackSp(reinterpret_cast<uint64_t>(st.ss_sp), st.ss_size);
					self->setAltStackEnabled(!(st.ss_flags & SS_DISABLE));
				}
			}

			gprs[kHelRegError] = 0;
			gprs[kHelRegOut0] = error;
			HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
			HEL_CHECK(helResume(thread.getHandle()));
		}else if(observe.observation() == kHelObserveSuperCall + posix::superSigSuspend) {
			if(logRequests || logSignals)
				std::cout << "posix: SIGSUSPEND supercall" << std::endl;

			uintptr_t gprs[kHelNumGprs];
			HEL_CHECK(helLoadRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));

			auto seq = gprs[kHelRegArg0];

			if (seq == self->enteredSignalSeq()) {
				auto check = self->checkSignal();

				if (!std::get<1>(check)) {
					self->beginStoppableWait();
					co_await self->pollSignal(std::get<0>(check), ~self->signalMask(),
							self->terminationRequested);
					co_await self->endStoppableWait();
				}
			}

			// Resuming from a supercall does not handle the latched interrupt, so terminate here.
			if (self->forceTermination) {
				co_await self->terminate();
				break;
			}

			gprs[kHelRegError] = 0;
			HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));

			if (!co_await handlePendingSignalsFromObservation(self.get()))
				break;

			HEL_CHECK(helResume(thread.getHandle()));
		}else if(observe.observation() == kHelObserveSuperCall + posix::superGetTid){
			if(logRequests)
				std::cout << "posix: GET_TID supercall" << std::endl;

			uintptr_t gprs[kHelNumGprs];
			HEL_CHECK(helLoadRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));

			gprs[kHelRegError] = 0;
			gprs[kHelRegOut0] = self->tid();
			HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
			HEL_CHECK(helResume(thread.getHandle()));
		}else if(observe.observation() == kHelObserveSuperCall + posix::superSigGetPending) {
			if(logRequests)
				std::cout << "posix: SIG_GET_PENDING supercall" << std::endl;

			uintptr_t gprs[kHelNumGprs];
			HEL_CHECK(helLoadRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));

			gprs[kHelRegError] = 0;
			auto [_, active] = self->checkSignal();
			gprs[kHelRegOut0] = active & self->signalMask();
			HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
			HEL_CHECK(helResume(thread.getHandle()));
		}else if(observe.observation() == kHelObserveSuperCall + posix::superSigTimedWait) {
			if(logRequests)
				std::cout << "posix: SIG_TIMED_WAIT supercall" << std::endl;

			uintptr_t gprs[kHelNumGprs];
			HEL_CHECK(helLoadRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));

			auto mask = gprs[kHelRegArg0] & ~unblockableSignals;
			auto timeout = gprs[kHelRegArg1];
			auto infoPtr = gprs[kHelRegArg2];

			gprs[kHelRegError] = 0;
			gprs[kHelRegOut0] = EAGAIN;
			gprs[kHelRegOut1] = 0;

			// fetchSignal() dequeues the item, so we own it.
			std::unique_ptr<SignalItem> check{co_await self->fetchSignal(mask, true)};
			if(check) {
				if(infoPtr) {
					siginfo_t siginfo{};
					siginfo.si_signo = check->signalNumber;
					std::visit(CompileSignalInfo{&siginfo}, check->info);
					auto store = co_await helix_ng::writeMemory(
						self->vmContext()->getSpace(),
						infoPtr, sizeof(siginfo_t), &siginfo);
					HEL_CHECK(store.error());
				}

				gprs[kHelRegOut0] = 0;
				gprs[kHelRegOut1] = check->signalNumber;
			} else if(timeout) {
				std::unique_ptr<SignalItem> item;

				self->beginStoppableWait();
				co_await async::race_and_cancel(
					async::lambda([&](async::cancellation_token c) -> async::result<void> {
						if(timeout != UINT64_MAX) {
							co_await helix_ng::sleepFor(timeout, c);
						} else {
							co_await async::suspend_indefinitely(c);
						}
					}),
					async::lambda([&](async::cancellation_token c) -> async::result<void> {
						item.reset(co_await self->fetchSignal(mask, false, c));
					}),
					async::lambda([&](async::cancellation_token c) -> async::result<void> {
						co_await async::suspend_indefinitely(c, self->terminationRequested);
					})
				);
				co_await self->endStoppableWait();

				if(item) {
					if(infoPtr) {
						siginfo_t siginfo{};
						std::visit(CompileSignalInfo{&siginfo}, item->info);
						auto store = co_await helix_ng::writeMemory(
							self->vmContext()->getSpace(),
							infoPtr, sizeof(siginfo_t), &siginfo);
						HEL_CHECK(store.error());
					}

					gprs[kHelRegOut0] = 0;
					gprs[kHelRegOut1] = item->signalNumber;
				}
			}

			// Resuming from a supercall does not handle the latched interrupt, so terminate here.
			if (self->forceTermination) {
				co_await self->terminate();
				break;
			}

			HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
			HEL_CHECK(helResume(thread.getHandle()));
		}else if(observe.observation() == kHelObserveSuperCall + posix::superCancel) {
			uintptr_t gprs[kHelNumGprs];
			HEL_CHECK(helLoadRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));

			auto cancelId = gprs[kHelRegArg0];

			self->cancelPosixRequest(cancelId);

			gprs[kHelRegError] = 0;

			HEL_CHECK(helStoreRegisters(thread.getHandle(), kHelRegsGeneral, &gprs));
			HEL_CHECK(helResume(thread.getHandle()));
		}else if(observe.observation() == kHelObserveKill) {
			co_await self->terminate();
			break;
		}else if(observe.observation() == kHelObserveInterrupt) {
			// std::println("Process {} ({}) was interrupted forceTermination={}", self->name(), self->pid(), self->forceTermination);
			if (self->forceTermination) {
				co_await self->terminate();
				break;
			}

			if (!co_await handlePendingSignalsFromObservation(self.get()))
				break;
			HEL_CHECK(helResume(thread.getHandle()));
		}else if(observe.observation() == kHelObservePanic) {
			printf("\e[35mposix: User space panic in process %s\e[39m\n", self->path().c_str());
			fflush(stdout);

			auto item = new SignalItem;
			item->signalNumber = SIGABRT;
			if(!self->checkSignalRaise())
				std::cout << "\e[33m" "posix: Ignoring global signal flag "
						"during synchronous user space panic" "\e[39m" << std::endl;
			bool killed;
			co_await self->threadGroup()->signalContext()->acceptSignalAndRaiseContext(item, self.get(), killed);
			if(killed)
				break;
			HEL_CHECK(helResume(thread.getHandle()));
		}else if(observe.observation() == kHelObserveBreakpoint) {
			printf("\e[35mposix: Breakpoint in process %s\e[39m\n", self->path().c_str());
			fflush(stdout);

			auto item = new SignalItem;
			item->signalNumber = SIGTRAP;
			if(!self->checkSignalRaise())
				std::cout << "\e[33m" "posix: Ignoring global signal flag "
						"during synchronous SIGTRAP" "\e[39m" << std::endl;
			bool killed;
			co_await self->threadGroup()->signalContext()->acceptSignalAndRaiseContext(item, self.get(), killed);
			if(killed)
				break;
			HEL_CHECK(helResume(thread.getHandle()));
		}else if(observe.observation() == kHelObservePageFault) {
			if(logPageFaults) {
				printf("\e[31mposix: Page fault in process %s\n", self->path().c_str());
				self->dumpRegisters();
				printf("\e[39m");
				fflush(stdout);
			}

			uintptr_t gprs[2];
			HEL_CHECK(helLoadRegisters(thread.getHandle(), kHelRegsPageFault, &gprs));

			auto item = new SignalItem;
			if(gprs[1] == kHelPageFaultOutOfMemory) {
				std::println("\e[31mposix: Out of memory during page fault in process {}\e[39m",
						self->path());
				item->signalNumber = SIGKILL;
			}else if(gprs[1] == kHelPageFaultNoBacking) {
				item->signalNumber = SIGBUS;
				item->info = BusSignal{gprs[0]};
			}else{
				item->signalNumber = SIGSEGV;
				item->info = SegfaultSignal{
				    gprs[0],
				    (gprs[1] == kHelPageFaultAccessError),
				    (gprs[1] == kHelPageFaultMapError),
				};
			}
			if(!self->checkSignalRaise())
				std::cout << "\e[33m" "posix: Ignoring global signal flag "
						"during synchronous SIGSEGV" "\e[39m" << std::endl;
			bool killed;
			co_await self->threadGroup()->signalContext()->acceptSignalAndRaiseContext(item, self.get(), killed);
			if(killed)
				break;
			HEL_CHECK(helResume(thread.getHandle()));
		}else if(observe.observation() == kHelObserveGeneralFault) {
			printf("\e[31mposix: General fault in process %s\e[39m\n", self->path().c_str());
			fflush(stdout);

			auto item = new SignalItem;
			item->signalNumber = SIGSEGV;
			if(!self->checkSignalRaise())
				std::cout << "\e[33m" "posix: Ignoring global signal flag "
						"during synchronous SIGSEGV" "\e[39m" << std::endl;
			bool killed;
			co_await self->threadGroup()->signalContext()->acceptSignalAndRaiseContext(item, self.get(), killed);
			if(killed)
				break;
			HEL_CHECK(helResume(thread.getHandle()));
		}else if(observe.observation() == kHelObserveIllegalInstruction) {
			printf("\e[31mposix: Illegal instruction in process %s\e[39m\n", self->path().c_str());
			fflush(stdout);

			auto item = new SignalItem;
			item->signalNumber = SIGILL;
			if(!self->checkSignalRaise())
				std::cout << "\e[33m" "posix: Ignoring global signal flag "
						"during synchronous SIGILL" "\e[39m" << std::endl;
			bool killed;
			co_await self->threadGroup()->signalContext()->acceptSignalAndRaiseContext(item, self.get(), killed);
			if(killed)
				break;
			HEL_CHECK(helResume(thread.getHandle()));
		}else if(observe.observation() == kHelObserveDivByZero) {
			printf("\e[31mposix: Divide by zero in process %s\e[39m\n", self->path().c_str());
			fflush(stdout);

			auto item = new SignalItem;
			item->signalNumber = SIGFPE;
			if(!self->checkSignalRaise())
				std::cout << "\e[33m" "posix: Ignoring global signal flag "
						"during synchronous SIGFPE" "\e[39m" << std::endl;
			bool killed;
			co_await self->threadGroup()->signalContext()->acceptSignalAndRaiseContext(item, self.get(), killed);
			if(killed)
				break;
			HEL_CHECK(helResume(thread.getHandle()));
		}else{
			printf("\e[31mposix: Unexpected observation in process %s\e[39m\n", self->path().c_str());
			fflush(stdout);

			auto item = new SignalItem;
			item->signalNumber = SIGILL;
			if(!self->checkSignalRaise())
				std::cout << "\e[33m" "posix: Ignoring global signal flag "
						"during synchronous SIGILL" "\e[39m" << std::endl;
			bool killed;
			co_await self->threadGroup()->signalContext()->acceptSignalAndRaiseContext(item, self.get(), killed);
			if(killed)
				break;
			HEL_CHECK(helResume(thread.getHandle()));
		}
	}
}
