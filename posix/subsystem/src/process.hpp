#pragma once

#include <cassert>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <sys/signalfd.h>
#include <unordered_map>
#include <utility>
#include <vector>

#include <async/mutex.hpp>
#include <async/result.hpp>
#include <async/oneshot-event.hpp>
#include <async/recurring-event.hpp>
#include <frg/intrusive.hpp>
#include <core/cancel-events.hpp>
#include <frg/expected.hpp>
#include <frg/intrusive.hpp>
#include <protocols/fs/common.hpp>
#include <protocols/posix/data.hpp>
#include <protocols/posix/supercalls.hpp>
#include <sys/time.h>

#include "device.hpp"
#include "interval-timer.hpp"
#include "vfs.hpp"
#include "procfs.hpp"

struct Generation;
struct PcovContext;
struct Process;
struct ThreadGroup;
struct ProcessGroup;
struct TerminalSession;
struct ControllingTerminalState;

namespace cgroupfs {
struct Membership;
}

typedef int ProcessId;

// Never held across a co_await; signals are issued, bells are raised and procfs entries are
// unlinked after releasing it. The exception is SIGCHLD, which is queued (without raising the
// bell) under it, such that a parent cannot reap a child before the child's SIGCHLD is pending.
// Lock order: processGraphMutex -> Process::taskMutex_ -> {SignalContext,
// ThreadGroup::signalMutex_, the credentials, usage and timer mutexes of a ThreadGroup,
// FileContext, FsContext} -> pidMapMutex. The cgroupfs tree mutex is a leaf lock taken after
// processGraphMutex.
extern std::shared_mutex processGraphMutex;

// Returns the global memory object that reads as zeros.
helix::BorrowedDescriptor getZeroMemory();

HelHandle rootHierarchy();
HelHandle sharedHierarchy();

// This struct holds the process' VMAs.
// TODO: We need a clarification here: Does mmap() keep file descriptions open (e.g. for flock())?
struct VmContext {
	static std::shared_ptr<VmContext> create(helix::UniqueDescriptor hierarchy);

	static async::result<std::shared_ptr<VmContext>> clone(
		helix::UniqueDescriptor hierarchy, std::shared_ptr<VmContext> original
	);

	~VmContext();

	helix::BorrowedDescriptor getHierarchy() {
		return _hierarchy;
	}

	helix::BorrowedDescriptor getSpace() {
		return _space;
	}

	helix::BorrowedDescriptor getUniverse() {
		return _universe;
	}

	HelHandle clientMbusLane() {
		return _clientMbusLane;
	}

	HelHandle clientHierarchyHandle() {
		return _clientHierarchyHandle;
	}

	// TODO: Pass abstract instead of hel flags to this function?
	async::result<frg::expected<Error, void *>> mapFile(uintptr_t hint, helix::UniqueDescriptor memory,
			smarter::shared_ptr<File, FileHandle> file,
			intptr_t offset, size_t size, bool copyOnWrite, uint32_t nativeFlags,
			bool mayWrite = true);

	async::result<std::expected<void *, Error>> remapFile(void *old_pointer, size_t old_size, size_t new_size);

	async::result<std::expected<void, Error>> protectFile(void *pointer, size_t size,
			uint32_t protectionFlags);

	async::result<std::expected<void, Error>> unmapFile(void *pointer, size_t size);

	// Maps memory that posix shares with the process (e.g., the thread page).
	// In contrast to other areas, the area is neither inherited by clone()
	// nor returned by findAreaMemory().
	async::result<void *> mapServerArea(helix::BorrowedDescriptor memory,
			size_t size, uint32_t nativeFlags);

private:
	// Copy-on-write memory object. Areas that were split share it.
	struct CopyMemory {
		helix::UniqueDescriptor descriptor;
		size_t size = 0;
	};

	struct Area {
		bool copyOnWrite;
		// Set for areas of mapServerArea().
		bool serverOwned = false;
		bool mayWrite = true;
		size_t areaSize;
		uint32_t nativeFlags;
		helix::UniqueDescriptor fileView;
		std::shared_ptr<CopyMemory> copyView;
		smarter::shared_ptr<File, FileHandle> file;
		intptr_t offset;
		intptr_t effectiveOffset = 0;
	};

	std::pair<
		std::map<uintptr_t, Area>::iterator,
		std::map<uintptr_t, Area>::iterator
	> splitAreaOn_(uintptr_t addr, size_t size);

	// Removes the areas in a range from the area tree.
	// The caller holds _mutex and drops the files of removed areas after releasing it.
	std::vector<Area> removeAreas_(uintptr_t address, size_t size,
			std::vector<smarter::shared_ptr<File, FileHandle>> &dropped);

	// Discards the private pages of areas that were unmapped and removed from the area tree.
	// This frees memory and ensures that offsets of copy-on-write memory have no modified
	// private pages unless an area covers them. Page faults that race with unmapping can still
	// recreate pages, but only with the contents of the underlying memory.
	async::result<void> discardCopies_(std::vector<Area> removed);

	// Unmaps a page-aligned range and removes its areas.
	// The caller holds _mutex and drops the files of removed areas after releasing it.
	async::result<void> unmapRange_(uintptr_t address, size_t size,
			std::vector<smarter::shared_ptr<File, FileHandle>> &dropped);

	// Grows the range of oldSize bytes at the given displacement into the area.
	// Returns the new address of the range.
	// The caller holds _mutex and drops the files of removed areas after releasing it.
	async::result<std::expected<void *, Error>> growArea_(std::map<uintptr_t, Area>::iterator it,
			size_t displacement, size_t oldSize, size_t newSize,
			std::vector<smarter::shared_ptr<File, FileHandle>> &dropped);

	// Maps the memory of an area and enters the area into the area tree.
	// The caller holds _mutex and drops the files of replaced areas after releasing it.
	async::result<frg::expected<Error, void *>> mapArea_(uintptr_t hint, Area area,
			std::vector<smarter::shared_ptr<File, FileHandle>> &dropped);

	// Creates the universe and attaches the descriptors that do not depend on the thread.
	void createUniverse_();

	helix::UniqueDescriptor _hierarchy;
	helix::UniqueDescriptor _space;
	// Handles are stored in memory, hence the universe is shared exactly like the address space.
	helix::UniqueDescriptor _universe;
	HelHandle _clientMbusLane = kHelNullHandle;
	HelHandle _clientHierarchyHandle = kHelNullHandle;

	// Held across the hel calls that change the address space,
	// such that the area tree stays consistent with the address space.
	async::shared_mutex _mutex;
	// Protected by _mutex.
	std::map<uintptr_t, Area> _areaTree;

public:
	// Copy of an area that remains valid when the area tree changes.
	struct AreaSnapshot {
		uintptr_t baseAddress() const {
			return baseAddress_;
		}

		size_t size() const {
			return size_;
		}

		bool isPrivate() const {
			return copyOnWrite_;
		}

		bool isReadable() const {
			return nativeFlags_ & kHelMapProtRead;
		}

		bool isWritable() const {
			return nativeFlags_ & kHelMapProtWrite;
		}

		bool isExecutable() const {
			return nativeFlags_ & kHelMapProtExecute;
		}

		const smarter::shared_ptr<File, FileHandle> &backingFile() const {
			return file_;
		}

		intptr_t backingFileOffset() const {
			return offset_;
		}

		uintptr_t baseAddress_;
		size_t size_;
		bool copyOnWrite_;
		uint32_t nativeFlags_;
		smarter::shared_ptr<File, FileHandle> file_;
		intptr_t offset_;
	};

	async::result<std::vector<AreaSnapshot>> snapshotAreas();

	// Returns std::nullopt if the area tree is currently being modified.
	std::optional<std::vector<AreaSnapshot>> trySnapshotAreas();

	// The area that contains an address together with the memory object that it maps.
	struct AreaMemory {
		helix::UniqueDescriptor memory;
		uintptr_t baseAddress;
		size_t size;
		// Offset of the area into the memory object.
		intptr_t memoryOffset;
		uint32_t nativeFlags;
	};

	// Returns std::nullopt if no area contains the given address.
	async::result<std::optional<AreaMemory>> findAreaMemory(uintptr_t address);

private:
	std::vector<AreaSnapshot> snapshotAreasLocked_();
};

struct FsContext {
	static std::shared_ptr<FsContext> create();
	static std::shared_ptr<FsContext> clone(std::shared_ptr<FsContext> original);

	ViewPath getRoot();
	ViewPath getWorkingDirectory();
	mode_t getUmask();

	std::expected<void, Error> changeRoot(ViewPath root);
	std::expected<void, Error> changeWorkingDirectory(ViewPath path);
	mode_t setUmask(mode_t mask);

private:
	// Leaf lock; replaced paths are dropped after releasing it.
	std::mutex _mutex;
	// Protected by _mutex.
	ViewPath _root;
	// Protected by _mutex.
	ViewPath _workDir;
	// Protected by _mutex.
	mode_t _umask = 0022;
};

struct UtsContext {
	static constexpr size_t maxNameLength = 64;

	static std::shared_ptr<UtsContext> create();
	static std::shared_ptr<UtsContext> clone(std::shared_ptr<UtsContext> original);

	std::string getHostname();
	std::string getDomainname();

	void setHostname(std::string name);
	void setDomainname(std::string name);

private:
	// Leaf lock.
	std::mutex _mutex;
	// Protected by _mutex.
	std::string _hostname = "";
	// Protected by _mutex.
	std::string _domainname = "(none)";
};

struct FileDescriptor {
	smarter::shared_ptr<File, FileHandle> file;
	bool closeOnExec;
};

struct FileContext;

// Number of file descriptors that fit into the shared file table.
inline constexpr size_t fileTableSize = 1024;
// Size (in bytes) of the shared file table memory region, rounded up to full pages.
inline constexpr size_t fileTableMemorySize =
		(fileTableSize * sizeof(posix::FdSlot) + kHelPageSize - 1) & ~size_t(kHelPageSize - 1);

// The handles of the files of a FileContext, as they are visible in one address space.
struct ClientFileTable {
	friend struct FileContext;

	ClientFileTable(std::shared_ptr<FileContext> fileContext, std::shared_ptr<VmContext> vmContext);

	ClientFileTable(const ClientFileTable &) = delete;

	~ClientFileTable();

	ClientFileTable &operator= (const ClientFileTable &) = delete;

	// Address of the handle table in the address space.
	void *clientAddress() {
		return clientAddress_;
	}

private:
	posix::FdSlot *table_() {
		return reinterpret_cast<posix::FdSlot *>(window_.get());
	}

	// Updates the entry for fd under the seqlock protocol and returns the previous handle.
	HelHandle writeEntry_(int fd, HelHandle handle, uint64_t fdPersonality);

	std::shared_ptr<FileContext> fileContext_;
	std::shared_ptr<VmContext> vmContext_;
	helix::UniqueDescriptor memory_;
	// Contents protected by FileContext::_mutex.
	helix::Mapping window_;
	void *clientAddress_ = nullptr;
};

struct FileContext {
	friend struct ClientFileTable;

public:
	static std::shared_ptr<FileContext> create();
	static std::shared_ptr<FileContext> clone(std::shared_ptr<FileContext> original);

	~FileContext();

	// Makes the files of the context available in an address space.
	static async::result<std::shared_ptr<ClientFileTable>> createClientTable(
			std::shared_ptr<FileContext> context, std::shared_ptr<VmContext> vmContext);

	std::expected<int, Error> attachFile(smarter::shared_ptr<File, FileHandle> file, bool close_on_exec = false, int start_at = 0);

	std::expected<void, Error> attachFile(int fd, smarter::shared_ptr<File, FileHandle> file, bool close_on_exec = false);

	std::optional<FileDescriptor> getDescriptor(int fd);

	Error setDescriptor(int fd, bool close_on_exec);

	smarter::shared_ptr<File, FileHandle> getFile(int fd);

	Error closeFile(int fd);

	void closeOnExec();

	// Returns a copy of the file table.
	std::unordered_map<int, FileDescriptor> snapshotFileTable();

	size_t countOpenDescriptors() {
		std::lock_guard lock{_mutex};
		return _fileTable.size();
	}

	void setFdLimit(uint64_t limit) {
		std::lock_guard lock{_mutex};
		fdLimit_ = std::min(limit, fileTableSize);
	}

	// Releases the record locks that this context owns on a file. Closing any FD of a file has this
	// effect, even if other FDs still refer to the file. Must be called without holding _mutex.
	void releaseRecordLocks(File *file);

private:
	// Sets the handle of a FD in all client tables; the handle is removed if file is null.
	// Called with _mutex held.
	void updateClientTables_(int fd, File *file);

	// Leaf lock; displaced files are dropped after releasing it since that can close them.
	std::mutex _mutex;

	// TODO: replace this by a tree that remembers gaps between keys.
	// Protected by _mutex.
	std::unordered_map<int, FileDescriptor> _fileTable;

	// Protected by _mutex.
	std::vector<ClientFileTable *> clientTables_;

	// Protected by _mutex.
	uint64_t fdLimit_ = fileTableSize;
};

struct UserSignal {
	int pid = 0;
	int uid = 0;
	int code = SI_USER;
	int err_no = 0;
	sigval val = { .sival_ptr = nullptr };
};

struct TimerSignal {
	int timerId = 0;
};

struct ChildSignal {
	int code = 0;
	int pid = 0;
	int uid = 0;
	int status = 0;
	clock_t utime = 0;
	clock_t stime = 0;
};

struct SegfaultSignal {
	uintptr_t offendingAddress = 0;
	bool accessError = false;
	bool mapError = false;
};

struct BusSignal {
	uintptr_t offendingAddress = 0;
};

using SignalInfo = std::variant<
	UserSignal,
	TimerSignal,
	ChildSignal,
	SegfaultSignal,
	BusSignal
>;

using SignalFlags = uint32_t;

inline constexpr SignalFlags signalInfo = (1 << 0);
inline constexpr SignalFlags signalOnce = (1 << 1);
inline constexpr SignalFlags signalReentrant = (1 << 2);
inline constexpr SignalFlags signalOnStack = (1 << 3);
inline constexpr SignalFlags signalNoChildWait = (1 << 4);
inline constexpr SignalFlags signalNoChildStopped = (1 << 5);

struct SignalFlagsView {
	SignalFlags flags;
};

template <>
struct std::formatter<SignalFlagsView> : std::formatter<string_view> {
	auto format(SignalFlagsView f, format_context &ctx) const {
		std::string joined;

		if (f.flags & signalInfo)
			joined += "signalInfo|";
		if (f.flags & signalOnce)
			joined += "signalOnce|";
		if (f.flags & signalReentrant)
			joined += "signalReentrant|";
		if (f.flags & signalOnStack)
			joined += "signalOnStack|";
		if (f.flags & signalNoChildWait)
			joined += "signalNoChildWait|";
		if (f.flags & signalNoChildStopped)
			joined += "signalNoChildStopped|";
		if (joined.empty())
			joined = "none|";

		joined.pop_back(); // Remove trailing '|'
		return std::formatter<string_view>::format(joined, ctx);
	}
};

enum class SignalDisposition {
	none,
	ignore,
	handle
};

template <>
struct std::formatter<SignalDisposition> : std::formatter<string_view> {
	auto format(SignalDisposition d, format_context &ctx) const {
		string_view name = "invalid";
		switch (d) {
			case SignalDisposition::none:
				name = "none";
				break;
			case SignalDisposition::ignore:
				name = "ignore";
				break;
			case SignalDisposition::handle:
				name = "handle";
				break;
		}
		return std::formatter<string_view>::format(name, ctx);
	}
};

struct SignalHandler {
	SignalDisposition disposition;
	SignalFlags flags;
	uint64_t mask;
	uintptr_t handlerIp;
	uintptr_t restorerIp;
};

template <>
struct std::formatter<SignalHandler> : std::formatter<string_view> {
	auto format(const SignalHandler &sh, format_context &ctx) const {
		return std::format_to(
		    ctx.out(),
		    "SignalHandler(disposition={}, flags={}, mask={:#x}, handlerIp={:#x}, "
		    "restorerIp={:#x})",
		    sh.disposition,
		    SignalFlagsView{sh.flags},
		    sh.mask,
		    sh.handlerIp,
		    sh.restorerIp
		);
	}
};

// The bit of signal sn in a 64-bit signal set.
constexpr uint64_t signalBit(int sn) {
	assert(sn >= 1 && sn <= 64);
	return UINT64_C(1) << (sn - 1);
}

struct SignalItem {
	int signalNumber;
	SignalInfo info;
	// ThreadGroup::stopCancelSeq_ at the time the item was dequeued.
	uint64_t stopCancelSeq = 0;
	frg::default_list_hook<SignalItem> hook_;
};

// SIGKILL and SIGSTOP can neither be blocked nor be caught or ignored.
inline constexpr uint64_t unblockableSignals = signalBit(SIGKILL) | signalBit(SIGSTOP);

// Signals whose default action is to stop the process.
inline constexpr uint64_t stopSignals
		= signalBit(SIGSTOP) | signalBit(SIGTSTP) | signalBit(SIGTTIN) | signalBit(SIGTTOU);

using PollSignalResult = std::tuple<uint64_t, uint64_t>;
using CheckSignalResult = std::tuple<uint64_t, uint64_t>;

struct CompileSignalInfo {
	void operator() (const UserSignal &info) const;
	void operator() (const TimerSignal &info) const;
	void operator() (const ChildSignal &info) const;
	void operator() (const SegfaultSignal &info) const;
	void operator() (const BusSignal &info) const;

	siginfo_t *si;
};

struct CompileSignalFdInfo {
	void operator() (const UserSignal &info) const;
	void operator() (const TimerSignal &info) const;
	void operator() (const ChildSignal &info) const;
	void operator() (const SegfaultSignal &info) const;
	void operator() (const BusSignal &info) const;

	signalfd_siginfo *si;
};

// Container for a single queue of pending signals; used at both the thread (`struct Process`)
// and process (`struct ThreadGroup`) level.
struct SignalQueue {
	friend struct Process;
	friend struct ThreadGroup;

private:
	struct SignalSlot {
		uint64_t raiseSeq = 0;

		frg::intrusive_list<
			SignalItem,
			frg::locate_member<
				SignalItem,
				frg::default_list_hook<SignalItem>,
				&SignalItem::hook_>
		> asyncQueue;
	};

	// Must be called with the ThreadGroup's signalMutex_ held. The caller raises signalBell_.
	void issueSignal(int sn, SignalInfo info, uint64_t seq);

	// Puts a signal that was dequeued back to the front of its queue.
	// Must be called with the ThreadGroup's signalMutex_ held. The caller raises signalBell_.
	void requeueSignal(SignalItem *item, uint64_t seq);

	// Must be called with the ThreadGroup's signalMutex_ held.
	void discardSignals(uint64_t mask);

	// Protected by the ThreadGroup's signalMutex_.
	SignalSlot slots_[64];
	async::recurring_event signalBell_;
	// Protected by the ThreadGroup's signalMutex_.
	uint64_t activeSet_ = 0;
};

// Context encapsulating the configuration of signal handling for a thread (`struct Process`).
// Stores signal handler configuration and dispatches signals according to that.
struct SignalContext {
	static std::shared_ptr<SignalContext> create();
	static std::shared_ptr<SignalContext> clone(std::shared_ptr<SignalContext> original);

	void resetHandlers();

	SignalHandler getHandler(int sn);
	SignalHandler changeHandler(int sn, SignalHandler handler);

	// ------------------------------------------------------------------------
	// Signal context manipulation.
	// ------------------------------------------------------------------------

	struct SignalHandling {
		bool killed = false;
		bool stopped = false;
		bool ignored = false;
		SignalHandler handler;
	};

	// Accept a signal and determine the signal disposition.
	// Checks whether a signal is blocked or not happen *before* this function.
	// As this function bumps the signal seq number, only call this exactly once per SignalItem!
	// In a SignalGuard, acceptance happens when a signal is parked in delayedSignal,
	// while the signal handler invocation happens after exiting the SignalGuard.
	SignalHandling acceptSignal(SignalItem *item, Process *process);

	// Returns true if the process was killed.
	async::result<bool> raiseContext(SignalItem *item, Process *process,
			SignalHandling handling);

	async::result<void> acceptSignalAndRaiseContext(SignalItem *item, Process *process,
			bool &killed);

	// Returns true if the process was killed.
	async::result<bool> restoreContext(helix::BorrowedDescriptor thread, Process *process);

private:
	std::mutex _mutex;
	// Protected by _mutex.
	SignalHandler _handlers[64];
};

template <>
struct std::formatter<SignalContext::SignalHandling> : std::formatter<string_view> {
	auto format(const SignalContext::SignalHandling &sh, format_context &ctx) const {
		return std::format_to(
		    ctx.out(),
		    "SignalHandling(killed={}, stopped={}, ignored={}, handler={})",
		    sh.killed,
		    sh.stopped,
		    sh.ignored,
		    sh.handler
		);
	}
};

enum class NotifyType {
	null,
	terminated
};

struct TerminationByExit {
	int code;
};

struct TerminationBySignal {
	int signo;
};

using TerminationState = std::variant<
	std::monostate,
	TerminationByExit,
	TerminationBySignal
>;

struct StoppedBySignal {
	int signo;
};

struct ContinuedBySignal { };

// Stop or continue of a thread group that its parent has not consumed by wait() yet.
using StopStateChange = std::variant<
	std::monostate,
	StoppedBySignal,
	ContinuedBySignal
>;

// State change that wait() reports.
using WaitState = std::variant<
	std::monostate,
	TerminationByExit,
	TerminationBySignal,
	StoppedBySignal,
	ContinuedBySignal
>;

using WaitFlags = uint32_t;
inline constexpr WaitFlags waitNonBlocking = 1;
inline constexpr WaitFlags waitLeaveZombie = 2;
inline constexpr WaitFlags waitExited = 4;
inline constexpr WaitFlags waitStopped = 8;
inline constexpr WaitFlags waitContinued = 16;

struct ResourceUsage {
	uint64_t userTime;
};

// This struct is mainly needed to coordinate the destruction of kernel threads
// and request handelers during exec(). The exec() and terminate() implementations
// use it to wait until all running request handlers are finished.
struct Generation {
	~Generation();

	bool inTermination = false;
	async::cancellation_event cancelServe;
	async::oneshot_event signalsDone;
	async::oneshot_event requestsDone;
};

// --------------------------------------------------------------------------------------
// The 'Process' class.
// --------------------------------------------------------------------------------------

// This struct owns the PID.
// It remains alive until the PID can be recycled.
struct PidHull : std::enable_shared_from_this<PidHull> {
	friend struct ThreadGroup;
	friend struct Process;
	friend struct ProcessGroup;

	PidHull(pid_t pid);

	PidHull(const PidHull &) = delete;

	~PidHull();

	PidHull &operator= (const PidHull &) = delete;

	pid_t getPid() {
		return pid_;
	}

	void initializeThreadGroup(ThreadGroup *tg);
	void initializeProcess(Process *process);
	void initializeProcessGroup(ProcessGroup *group);
	void initializeTerminalSession(TerminalSession *session);

	std::shared_ptr<ThreadGroup> getThreadGroup();
	std::shared_ptr<Process> getProcess();
	std::shared_ptr<ProcessGroup> getProcessGroup();
	std::shared_ptr<TerminalSession> getTerminalSession();

private:
	pid_t pid_;
	std::weak_ptr<ThreadGroup> threadGroup_;
	std::weak_ptr<Process> process_;
	std::weak_ptr<ProcessGroup> processGroup_;
	std::weak_ptr<TerminalSession> terminalSession_;
};

struct Process : std::enable_shared_from_this<Process> {
	friend struct ThreadGroup;
	friend struct ProcessGroup;
	friend struct TerminalSession;
	friend struct ControllingTerminalState;

	static std::shared_ptr<Process> findProcess(ProcessId pid);

	static async::result<std::shared_ptr<ThreadGroup>> init(std::string path);

	// fork() and clone() fail with Error::interrupted if the group of parent is exiting.
	// On success, the caller sets up the registers of the new thread and then calls startServe().
	static async::result<std::expected<std::shared_ptr<Process>, Error>>
	fork(std::shared_ptr<Process> parent);

	static async::result<std::expected<std::shared_ptr<Process>, Error>>
	clone(std::shared_ptr<Process> parent, void *ip, void *sp, posix::superCloneArgs *args);

	static async::result<Error> exec(std::shared_ptr<Process> process,
			std::string path, std::vector<std::string> args, std::vector<std::string> env);

public:
	Process(ThreadGroup *threadGroup, std::shared_ptr<PidHull> tidHull);

	~Process();

	std::shared_ptr<ThreadGroup> getParent();
	PidHull *getPidHull();
	PidHull *getTidHull();
	int pid();
	int tid();

	std::string path() {
		std::lock_guard lock{taskMutex_};
		return _path;
	}

	std::string name() {
		std::lock_guard lock{taskMutex_};
		return _name;
	}

	void setName(std::string name) {
		std::lock_guard lock{taskMutex_};
		_name = name;
	}

	helix::BorrowedLane posixLane() {
		return _posixLane;
	}

	// Only for the thread's own serve tree, which is the only writer of the descriptor, and for the
	// caller of fork() and clone() until it calls startServe() (the new thread has no serve tree
	// before that).
	// Other callers use interruptThread(), killThread(), setAffinity() and getAffinity().
	helix::BorrowedDescriptor threadDescriptor() {
		return _threadDescriptor;
	}

	// These do nothing and return kHelErrThreadTerminated once the thread terminated.
	void interruptThread();
	void killThread();
	HelError setAffinity(uint8_t *mask, size_t size);
	HelError getAffinity(uint8_t *mask, size_t size, size_t *actualSize);

	// As the contexts associated with a process can change (e.g. when unshare() is implemented),
	// those functions return refcounted pointers.
	// They return null once the thread terminated; callers other than the thread's own
	// request handlers have to handle that.
	std::shared_ptr<VmContext> vmContext() {
		std::lock_guard lock{taskMutex_};
		return _vmContext;
	}
	std::shared_ptr<FsContext> fsContext() {
		std::lock_guard lock{taskMutex_};
		return _fsContext;
	}
	std::shared_ptr<FileContext> fileContext() {
		std::lock_guard lock{taskMutex_};
		return _fileContext;
	}
	std::shared_ptr<UtsContext> utsContext() {
		std::lock_guard lock{taskMutex_};
		return _utsContext;
	}
	ThreadGroup *threadGroup() { return tgPointer_.get(); }
	std::shared_ptr<ProcessGroup> pgPointer();

	void setSignalMask(uint64_t mask) {
		_signalMask.store(mask & ~unblockableSignals, std::memory_order_relaxed);
	}

	uint64_t signalMask() {
		return _signalMask.load(std::memory_order_relaxed);
	}

	void issueThreadSignal(int sn, SignalInfo info);
	CheckSignalResult checkSignal();

	async::result<SignalItem *>
	fetchSignal(uint64_t mask, bool nonBlock, async::cancellation_token ct = {});

	SignalItem * tryFetchSignal(uint64_t mask);

	async::result<PollSignalResult>
	pollSignal(uint64_t in_seq, uint64_t mask, async::cancellation_token cancellation = {});

	HelHandle clientPosixLane() { return _clientPosixLane; }
	posix::ThreadPage *clientThreadPage() { return _clientThreadPage; }
	void *clientFileTable() { return _clientFileTable->clientAddress(); }
	void *clientClkTrackerPage() { return _clientClkTrackerPage; }
	void *clientAuxBegin() { return _clientAuxBegin; }
	void *clientAuxEnd() { return _clientAuxEnd; }

	posix::ThreadPage *accessThreadPage() {
		return reinterpret_cast<posix::ThreadPage *>(_threadPageMapping.get());
	}

	// Resumes a thread created by fork(), clone() or exec() and starts serving it. The thread is
	// resumed first: observing a thread that never ran reports an interrupt, upon which the
	// serve() tree would resume the thread itself.
	void startServe();

	void cancelPosixRequest(uint64_t cancelId);

	// Like checkOrRequestSignalRaise() but only check if raising is possible.
	bool checkSignalRaise();

	// Check if signals can currently be raised (via the thread page).
	// If not, request the thread to raise its signals.
	// Preconditon: the thread has to be stopped!
	bool checkOrRequestSignalRaise();

	// Waits while the group is stopped; returns early if the thread is forced to terminate.
	// Threads stop here when they handle the interrupt from initiateStop().
	// This MUST only be called from the Process's observation loop.
	async::result<void> parkWhileStopped();

	// Brackets an unbounded wait that the observation loop performs.
	// The thread is then halted in observation handling, so helInterrupThread() from initiateStop()
	// stays latched until the next resume and the thread would never reach parkWhileStopped().
	// Between the two calls, the thread counts as stopped:
	// it cannot run user code without passing endStoppableWait(), which waits while the group is stopped.
	// Waits that helInterruptThread() does end (in the kernel, or for POSIX requests)
	// and bounded supercall work do not need this; the thread stops through the interrupt observation.
	// These MUST only be called from the Process's observation loop.
	void beginStoppableWait();
	async::result<void> endStoppableWait();

	void dumpRegisters();

	// Called when a process is terminated.
	// This kills the kernel thread that currently corresponds the process
	// and waits for signal and request handling to exit.
	// This MUST only be called from the Process's observation loop.
	// Note that the group is terminated separately as needed: see requestTermination().
	async::result<void> terminate(bool *lastInGroup = nullptr);

	struct WaitResult {
		int pid = 0;
		uid_t uid = 0;
		WaitState state = std::monostate{};
		ResourceUsage stats = {};
	};

	async::result<frg::expected<Error, WaitResult>>
	wait(int pid, WaitFlags flags, async::cancellation_token ct);

	// Callers must hold processGraphMutex.
	bool hasChildLocked(int pid);

	bool isOnAltStack(uint64_t sp) {
		return sp >= _altStackSp && sp <= (_altStackSp + _altStackSize);
	}

	uint64_t altStackSp() {
		return _altStackSp;
	}

	size_t altStackSize() {
		return _altStackSize;
	}

	void setAltStackSp(uint64_t ptr, size_t size) {
		_altStackSp = ptr;
		_altStackSize = size;
	}

	bool isAltStackEnabled() {
		return _altStackEnabled;
	}

	void setAltStackEnabled(bool en) {
		_altStackEnabled = en;
	}

	uint64_t enteredSignalSeq() {
		return _enteredSignalSeq;
	}

	void enterSignal() {
		_enteredSignalSeq++;
	}

	async::result<void> coredump(TerminationState state);

	CancelEventRegistry &cancelEventRegistry() {
		return cancelEventRegistry_;
	}

	helix_ng::CredentialsView credentials() const {
		return {credentials_};
	}

	// Forces terminate() to be called on next kHelObserveInterrupt (kHelObserveKill always does).
	std::atomic<bool> forceTermination = false;
	// Wakes the blocking supercalls, which hold up the observation loop, once termination is forced.
	async::cancellation_event terminationRequested;

#ifdef POSIX_HAS_KCOV
	// Context of the posix thread that runs the serve().
	std::atomic<PcovContext *> pcovContext = nullptr;
#endif

	SignalQueue signalQueue;

	// A signal that was accepted for delivery while the thread was inside a SignalGuard.
	// Signals acceptance must still be evaluated within SignalGuard since non-ignored signals cause
	// in-flight operations to be cancelled with EINTR (even when a SignalGuard is active --
	// SignalGuard regions are libc-internal and unobservable to applications).
	//
	// Conceptually the signal is *delivered* at acceptance time and also the disposition and handling is fixed.
	// Thus, delayedSignal is exempt from SIG_IGN discarding and nothing may drop it
	// (otherwise, we would cause spurious EINTRs).
	//
	// Storing one delayedSignal suffices:
	// only the signal that triggered an EINTR in the current SignalGuard region needs to be buffered.
	// All later signals are queued normally and are drained by the delivery loop at SignalGuard exit.
	SignalItem *delayedSignal = nullptr;
	std::optional<SignalContext::SignalHandling> delayedSignalHandling = std::nullopt;

private:
	// Links a new thread (and, for a new group, the group) into the process graph.
	// Returns false if the group of original is exiting.
	static bool publishChild_(Process *original, std::shared_ptr<Process> process,
			std::shared_ptr<ThreadGroup> newGroup, bool cloneParent);

	std::shared_ptr<PidHull> hull_;
	std::mutex taskMutex_;
	// Protected by taskMutex_.
	std::string _path;
	// Protected by taskMutex_.
	std::string _name;
	helix::UniqueLane _posixLane;
	// The thread descriptor and the contexts are only written by the thread's own serve tree
	// (exec() and terminate(); fork() and clone() before they publish the thread), which reads
	// them without taskMutex_.
	// Protected by taskMutex_.
	helix::UniqueDescriptor _threadDescriptor;
	std::shared_ptr<Generation> _currentGeneration;
	// Protected by taskMutex_.
	std::shared_ptr<VmContext> _vmContext;
	// Protected by taskMutex_.
	std::shared_ptr<FsContext> _fsContext;
	// Protected by taskMutex_.
	std::shared_ptr<FileContext> _fileContext;
	// Protected by taskMutex_.
	std::shared_ptr<UtsContext> _utsContext;
	// Only accessed by the thread's own serve tree.
	std::shared_ptr<ClientFileTable> _clientFileTable;

	// Unlinks /proc/[pid]/task/[tid].
	void unlinkProcfsTask_();

	smarter::shared_ptr<procfs::Link, LinkRc> procfsTaskLink_;

	std::shared_ptr<ThreadGroup> tgPointer_;
	frg::default_list_hook<Process> tgHook_;

	// Set while the thread cannot return to userspace without passing endStoppableWait();
	// checkStopComplete() counts such threads as stopped.
	// Protected by processGraphMutex.
	bool inStoppableWait_ = false;

	helix::UniqueDescriptor _threadPageMemory;
	helix::Mapping _threadPageMapping;

	HelHandle _clientPosixLane = kHelNullHandle;
	posix::ThreadPage *_clientThreadPage;
	void *_clientClkTrackerPage;
	// Pointers to the aux vector in the client.
	void *_clientAuxBegin = nullptr;
	void *_clientAuxEnd = nullptr;

	// Only written by the thread's own serve tree, but read by pts on behalf of the thread.
	std::atomic<uint64_t> _signalMask;

	bool _altStackEnabled = false;
	uint64_t _altStackSp = 0;
	size_t _altStackSize = 0;

	// Used for tracking signals that happened between sigprocmask and
	// a call that resumes on a signal.
	uint64_t _enteredSignalSeq = 0;

	CancelEventRegistry cancelEventRegistry_;
	std::array<char, 16> credentials_{};
};

std::optional<std::shared_ptr<Process>> findProcessWithCredentials(helix_ng::CredentialsView);

// Makes the thread findable by findProcessWithCredentials() until its serve() returns.
// Must be called before the thread is resumed: it can already use files that look it up.
void registerProcessCredentials(Process *process);

struct ThreadGroup : std::enable_shared_from_this<ThreadGroup> {
	friend struct Process;
	friend struct ProcessGroup;
	friend struct ControllingTerminalState;
	friend struct cgroupfs::Membership;

	ThreadGroup(std::shared_ptr<PidHull> hull, ThreadGroup *parent);
	~ThreadGroup();

	static std::shared_ptr<ThreadGroup> init(std::shared_ptr<PidHull> hull);
	// The group is linked into the process graph by Process::fork() or clone().
	static std::shared_ptr<ThreadGroup> create(std::shared_ptr<PidHull> hull);

	PidHull *getHull() const {
		return hull_.get();
	}

	pid_t pid() const {
		return hull_->getPid();
	}

	bool didExecute() {
		return didExecute_;
	}

#ifdef POSIX_HAS_KCOV
	bool usesKcov() {
		return usesKcov_.load(std::memory_order_relaxed);
	}

	void setUsesKcov() {
		usesKcov_.store(true, std::memory_order_relaxed);
	}
#endif

	// Returns null for init and once the group was reaped.
	std::shared_ptr<ThreadGroup> getParent();

	// Returns null once the group was reaped.
	std::shared_ptr<ProcessGroup> pgPointer();

	// Callers must hold processGraphMutex exclusively.
	void associateProcessLocked(std::shared_ptr<Process> process);

	// Claims the termination state and forces all threads of the group to terminate.
	// Returns false if the group is terminating already; otherwise, the caller has to run
	// completeTermination(). A thread of the group calls its own terminate() in between.
	// Cancellation callbacks of the threads run inline, so the caller must not hold any lock.
	bool requestTermination(TerminationState state);

	// Waits until all threads of the group terminated, then hands the children over to init and
	// notifies the parent.
	async::result<void> completeTermination();

	// requestTermination() and completeTermination() for callers that are not threads of the group
	// (anymore).
	async::result<void> terminateGroup(TerminationState state);

	// Terminates the group as SIGKILL does, unless it is terminating already. No thread of the
	// group returns to user mode afterwards; the termination completes in the background.
	// The caller must not hold any lock (see requestTermination()).
	void killGroup();

	bool isReaped() const {
		std::shared_lock lock{processGraphMutex};
		return !leader_;
	}

	// Implements setpgid() for a thread of this group.
	Error setProcessGroupOf(pid_t pid, pid_t pgid);

	// Implements setsid() for a thread of this group. Returns the new session ID.
	std::expected<pid_t, Error> createSession();

	SignalContext *signalContext() { return _signalContext.get(); }
	SignalQueue &signalQueue() { return signalQueue_; }
	std::vector<std::shared_ptr<Process>> threads();

	static std::shared_ptr<ThreadGroup> findThreadGroup(ProcessId pid);
	// Returns all thread groups, including those that are terminating.
	static std::vector<std::shared_ptr<ThreadGroup>> allThreadGroups();
	std::shared_ptr<Process> findThread(pid_t tid);

	Error setUid(uid_t uid);

	Error setResuid(uint64_t ruid, uint64_t euid, uint64_t suid);
	Error setResgid(uint64_t rgid, uint64_t egid, uint64_t sgid);

	Error setReuid(uint64_t ruid, uint64_t euid);

	Error setRegid(uint64_t rgid, uint64_t egid);

	uid_t uid() {
		std::lock_guard lock{credentialsMutex_};
		return _uid;
	}

	Error setEuid(uid_t euid) {
		if(euid < 0) {
			return Error::illegalArguments;
		}
		std::lock_guard lock{credentialsMutex_};
		if(isRootLocked_() || euid == _uid || euid == _euid || euid == _suid) {
			setEffectiveUidLocked_(euid);
			return Error::success;
		}
		return Error::insufficientPermissions;
	}

	uid_t euid() {
		std::lock_guard lock{credentialsMutex_};
		return _euid;
	}

	Error setSuid(uid_t suid) {
		if(suid < 0) {
			return Error::illegalArguments;
		}
		std::lock_guard lock{credentialsMutex_};
		if(isRootLocked_() || suid == _uid || suid == _euid) {
			_suid = suid;
			return Error::success;
		}
		return Error::accessDenied;
	}

	uid_t suid() {
		std::lock_guard lock{credentialsMutex_};
		return _suid;
	}

	Error setGid(gid_t gid);

	gid_t gid() {
		std::lock_guard lock{credentialsMutex_};
		return _gid;
	}

	Error setEgid(gid_t egid) {
		if(egid < 0) {
			return Error::illegalArguments;
		}
		std::lock_guard lock{credentialsMutex_};
		if(isRootLocked_() || egid == _gid || egid == _egid || egid == _sgid) {
			setEffectiveGidLocked_(egid);
			return Error::success;
		}
		return Error::insufficientPermissions;
	}

	gid_t egid() {
		std::lock_guard lock{credentialsMutex_};
		return _egid;
	}

	std::pair<uid_t, gid_t> effectiveIds() {
		std::lock_guard lock{credentialsMutex_};
		return {_euid, _egid};
	}

	protocols::fs::CreationCredentials creationCredentials() {
		std::lock_guard lock{credentialsMutex_};
		return {_euid, _egid, supplementaryGids_};
	}

	std::pair<uid_t, bool> effectiveUidAndSetgidPermission(gid_t gid) {
		std::lock_guard lock{credentialsMutex_};
		if(_euid == 0 || _egid == gid)
			return {_euid, true};
		for(auto supplementary : supplementaryGids_)
			if(supplementary == gid)
				return {_euid, true};
		return {_euid, false};
	}

	Error setSgid(gid_t sgid) {
		if(sgid < 0) {
			return Error::illegalArguments;
		}
		std::lock_guard lock{credentialsMutex_};
		if(isRootLocked_() || _gid == sgid || _egid == sgid) {
			_sgid = sgid;
			return Error::success;
		}
		return Error::accessDenied;
	}

	gid_t sgid() {
		std::lock_guard lock{credentialsMutex_};
		return _sgid;
	}

	bool isRoot() {
		std::lock_guard lock{credentialsMutex_};
		return isRootLocked_();
	}

	std::vector<gid_t> supplementaryGroups() {
		std::lock_guard lock{credentialsMutex_};
		return supplementaryGids_;
	}

	Error setSupplementaryGroups(std::vector<gid_t> list) {
		std::lock_guard lock{credentialsMutex_};
		if(!isRootLocked_())
			return Error::insufficientPermissions;
		supplementaryGids_ = std::move(list);
		return Error::success;
	}

	// Copies credentials and dumpability from the parent thread group.
	void inheritCredentials(ThreadGroup *other);

	// Updates credentials and dumpability when committing exec().
	void setExecCredentials(uid_t euid, gid_t egid, uid_t suid, gid_t sgid,
			const FileStats &executable, const std::optional<FileStats> &interpreter);

	ResourceUsage selfUsage() {
		std::lock_guard lock{usageMutex_};
		return _generationUsage;
	}

	ResourceUsage accumulatedUsage() {
		std::lock_guard lock{usageMutex_};
		return _childrenUsage;
	}

	// procfsLink_ is set before the first thread of the group runs, i.e., before any other thread
	// can call these functions, and it is only cleared when the group is reaped.
	void setProcfsLink(smarter::shared_ptr<procfs::Link, LinkRc> link) {
		procfsLink_ = link;
	}

	smarter::shared_ptr<procfs::Link, LinkRc> procfsLink() const {
		return procfsLink_;
	}

	void setDumpable(bool dumpable) {
		std::lock_guard lock{credentialsMutex_};
		dumpable_ = dumpable;
	}

	std::pair<uid_t, gid_t> procfsOwnerIds(bool publicDirectory) {
		std::lock_guard lock{credentialsMutex_};
		if(publicDirectory || dumpable_)
			return {_euid, _egid};
		return {0, 0};
	}

	std::shared_ptr<const std::atomic<procfs::DirectoryOwner>> procfsDirectoryOwner() const {
		return procfsDirectoryOwner_;
	}

	bool getDumpable() const {
		return dumpable_;
	}

	NotifyType notifyType() const {
		return notifyType_;
	}

	TerminationState terminationState() const {
		std::shared_lock lock{processGraphMutex};
		return _state;
	}

	void issueThreadGroupSignal(int sn, SignalInfo info);

	// Stops the group on behalf of a thread that dequeued a stop signal whose action is to stop.
	// Does nothing if SIGCONT was generated since the signal was dequeued.
	void initiateStop(SignalItem *item, Process *initiator);

	bool isStopped() {
		std::lock_guard lock{signalMutex_};
		return stopSigno_;
	}

	// Reports the stop to the parent once all threads of the group are stopped. Called whenever
	// a thread stops or exits; not for exits that terminate the group.
	void checkStopComplete();

	void setParentDeathSignal(std::optional<int> sig) {
		parentDeathSignal_ = sig.value_or(0);
	}

	async::result<bool> awaitNotifyTypeChange(async::cancellation_token token = {});

	struct IntervalTimer : posix::IntervalTimer {
		IntervalTimer(std::weak_ptr<Process> process, uint64_t initial, uint64_t interval)
			: posix::IntervalTimer(initial, interval), process_{process} {}

		void raise(bool success) override {
			if(!success)
				return;

			auto proc_lock = process_.lock();
			if(proc_lock)
				proc_lock->threadGroup()->issueThreadGroupSignal(SIGALRM, {});
		}

		void expired() override {
		}

	private:
		std::weak_ptr<Process> process_;
	};

	struct PosixTimer;

	struct PosixTimerContext {
		clockid_t clockid;
		// Protected by timerMutex.
		std::shared_ptr<PosixTimer> timer = {};
		std::optional<int> tid = std::nullopt;
		int signo;
	};

	struct PosixTimer : posix::IntervalTimer {
		PosixTimer(std::weak_ptr<Process> proc, std::optional<int> tid,
			int signo, int timerId, uint64_t initial, uint64_t interval)
			: posix::IntervalTimer(initial, interval), process_{proc},
			tid{tid}, signo{signo}, timerId{timerId} {}

		void raise(bool success) override {
			if(!success)
				return;

			if(tid) {
				auto proc = process_.lock();
				if(!proc) {
					cancel();
					expired();
					return;
				}
				proc->threadGroup()->issueThreadGroupSignal(signo, TimerSignal{static_cast<int>(timerId)});
			}
		}

		void expired() override {
			isExpired = true;
		}

	private:
		std::weak_ptr<Process> process_;
		std::optional<int> tid = std::nullopt;
		int signo;
		int timerId;
		std::atomic<bool> isExpired = false;
	};

	// Leaf lock; timers are armed and cancelled after releasing it.
	std::mutex timerMutex;
	// Protected by timerMutex.
	std::shared_ptr<IntervalTimer> realTimer;
	// Protected by timerMutex.
	std::unordered_map<int, std::shared_ptr<PosixTimerContext>> timers;
	// Protected by timerMutex.
	id_allocator<int> timerIdAllocator{};

	void raiseNotifyBell() {
		notifySeq_.fetch_add(1, std::memory_order_release);
		_notifyBell.raise();
	}

private:
	// What retireLocked_() unlinks from a reaped group; finishRetire_() releases it after
	// processGraphMutex is dropped.
	struct Retired {
		std::shared_ptr<ThreadGroup> group;
		std::shared_ptr<ThreadGroup> parent;
		std::shared_ptr<Process> leader;
		smarter::shared_ptr<procfs::Link, LinkRc> procfsLink;
	};

	// Callers must hold processGraphMutex exclusively.
	static Retired retireLocked_(ThreadGroup *group);
	static void finishRetire_(Retired retired);

	// Issues a signal to the queue of the group or to the queue of one of its threads.
	// SIGKILL is not queued but terminates the group, so the caller must not hold any lock.
	void issueSignal_(SignalQueue &queue, int sn, SignalInfo info);

	// Queues SIGCHLD for the parent, which must exist; the caller raises the parent's signal bell.
	// Callers must hold processGraphMutex.
	void queueSigchldLocked_(int code, int status);

	// Records a stop or continue for wait() and queues SIGCHLD unless the parent opted out.
	// Returns the parent (if any); the caller raises its notify and signal bells after unlocking.
	// Callers must hold processGraphMutex exclusively.
	std::shared_ptr<ThreadGroup> reportStopStateChangeLocked_(StopStateChange event);

	// Protected by processGraphMutex.
	ThreadGroup *parent_;
	// The leading thread is kept alive until the thread group is terminated, as we need to expose
	// it via /proc/[pid]/task/[tid].
	// Protected by processGraphMutex.
	std::shared_ptr<Process> leader_;

	std::shared_ptr<PidHull> hull_;

	// Protected by the cgroupfs tree mutex. Retained after the last thread exits.
	smarter::shared_ptr<FsLink, LinkRc> cgroupLink_;

	std::shared_ptr<SignalContext> _signalContext;

	std::atomic<bool> didExecute_ = false;

#ifdef POSIX_HAS_KCOV
	std::atomic<bool> usesKcov_ = false;
#endif

	// Protected by processGraphMutex.
	std::shared_ptr<ProcessGroup> pgPointer_;
	// Protected by processGraphMutex.
	frg::default_list_hook<ThreadGroup> pgHook_;

	// Publish dumpability before the new effective IDs, as Linux commit_creds does.
	void setEffectiveUidLocked_(uid_t uid) {
		if(_euid != uid)
			dumpable_ = false;
		_euid = uid;
		updateProcfsDirectoryOwnerLocked_();
	}

	void setEffectiveGidLocked_(gid_t gid) {
		if(_egid != gid)
			dumpable_ = false;
		_egid = gid;
		updateProcfsDirectoryOwnerLocked_();
	}

	void updateProcfsDirectoryOwnerLocked_() {
		procfsDirectoryOwner_->store({_euid, _egid}, std::memory_order_relaxed);
	}

	bool isRootLocked_() {
		// Without capabilities, privilege follows the effective UID. A real or
		// saved UID of zero only permits the corresponding ID transitions.
		return _euid == 0;
	}

	// Leaf lock.
	std::mutex credentialsMutex_;
	// Protected by credentialsMutex_.
	uid_t _uid;
	// Protected by credentialsMutex_.
	uid_t _euid;
	// Protected by credentialsMutex_.
	uid_t _suid;
	// Protected by credentialsMutex_.
	gid_t _gid;
	// Protected by credentialsMutex_.
	gid_t _egid;
	// Protected by credentialsMutex_.
	gid_t _sgid;

	// Protected by credentialsMutex_.
	std::vector<gid_t> supplementaryGids_;

	// Raised by Process::terminate() after incrementing processTerminationSeq_.
	std::atomic<uint64_t> processTerminationSeq_ = 0;
	async::recurring_event processTerminationEvent_;

	std::mutex usageMutex_;
	// Resource usage accumulated from previous generations.
	// Protected by usageMutex_.
	ResourceUsage _generationUsage = {};
	// Resource usage accumulated from children.
	// Protected by usageMutex_.
	ResourceUsage _childrenUsage = {};

	// The following intrusive queue stores notifications for wait().
	std::atomic<NotifyType> notifyType_ = NotifyType::null;
	async::recurring_event notifyTypeChange_;
	// Protected by processGraphMutex.
	TerminationState _state;
	// Protected by processGraphMutex.
	StopStateChange stopStateChange_;
	// Whether the stop that is in effect was reported to the parent.
	// Protected by processGraphMutex.
	bool stopReported_ = false;

	// Protected by processGraphMutex.
	std::vector<std::shared_ptr<ThreadGroup>> _children;

	// Protected by processGraphMutex.
	frg::default_list_hook<ThreadGroup> notifyHook_;
	// Protected by processGraphMutex.
	frg::intrusive_list<
		ThreadGroup,
		frg::locate_member<ThreadGroup, frg::default_list_hook<ThreadGroup>, &ThreadGroup::notifyHook_>
	> _notifyQueue;
	// Raised by raiseNotifyBell() after incrementing notifySeq_.
	std::atomic<uint64_t> notifySeq_ = 0;
	async::recurring_event _notifyBell;

	smarter::shared_ptr<procfs::Link, LinkRc> procfsLink_;
	// Public procfs directories can outlive the thread group.
	const std::shared_ptr<std::atomic<procfs::DirectoryOwner>> procfsDirectoryOwner_ =
			std::make_shared<std::atomic<procfs::DirectoryOwner>>();

	// Leaf lock; the signal bells are raised after releasing it.
	std::mutex signalMutex_;
	// Protected by signalMutex_.
	uint64_t currentSignalSeq_ = 1;
	// ThreadGroup-wide signal queue for signals with no thread to accept them.
	SignalQueue signalQueue_;
	// Incremented when SIGCONT is generated, which cancels the stops of signals that were
	// dequeued before.
	// Protected by signalMutex_.
	uint64_t stopCancelSeq_ = 0;
	// Signal that stopped the group; zero if the group is not stopped.
	// Protected by signalMutex_.
	int stopSigno_ = 0;
	// Raised after stopSigno_ is cleared.
	async::recurring_event stopBell_;
	// Zero if no signal is requested.
	std::atomic<int> parentDeathSignal_ = 0;

	// equivalent to PR_[SG]ET_DUMPABLE
	std::atomic<bool> dumpable_ = true;

	// Protected by processGraphMutex.
	std::vector<std::shared_ptr<Process>> threads_;
};

// --------------------------------------------------------------------------------------
// Process groups and sessions.
// --------------------------------------------------------------------------------------

struct ProcessGroup : std::enable_shared_from_this<ProcessGroup> {
	friend struct TerminalSession;
	friend struct ControllingTerminalState;

	static std::shared_ptr<ProcessGroup> findProcessGroup(ProcessId pgid);

	ProcessGroup(std::shared_ptr<PidHull> hull);

	~ProcessGroup();

	// Callers must hold processGraphMutex exclusively.
	void reassociateProcessLocked(ThreadGroup *process);

	// Callers must hold processGraphMutex exclusively.
	void dropProcessLocked(ThreadGroup *process);

	void issueSignalToGroup(int sn, SignalInfo info);

	// Callers must hold processGraphMutex.
	bool isOrphanedLocked();

	PidHull *getHull() {
		return hull_.get();
	}

	// The session never changes; the group is unlinked from it once the group becomes empty.
	TerminalSession *getSession() { return sessionPointer_.get(); }

private:
	// Callers must hold processGraphMutex.
	void collectMembersLocked_(std::vector<std::shared_ptr<ThreadGroup>> &members);

	std::shared_ptr<PidHull> hull_;

	// Protected by processGraphMutex.
	frg::intrusive_list<
		ThreadGroup,
		frg::locate_member<
			ThreadGroup,
			frg::default_list_hook<ThreadGroup>,
			&ThreadGroup::pgHook_
		>
	> members_;

	std::shared_ptr<TerminalSession> sessionPointer_;
	// Protected by processGraphMutex.
	frg::default_list_hook<ProcessGroup> sessionHook_;
};

struct TerminalSession : std::enable_shared_from_this<TerminalSession> {
	friend struct ControllingTerminalState;

	TerminalSession(std::shared_ptr<PidHull> hull);

	~TerminalSession();

	pid_t getSessionId();

	// Callers must hold processGraphMutex exclusively.
	static std::shared_ptr<TerminalSession> initializeNewSessionLocked(ThreadGroup *sessionLeader);

	// Callers must hold processGraphMutex exclusively.
	std::shared_ptr<ProcessGroup> spawnProcessGroupLocked(ThreadGroup *groupLeader);

	// Callers must hold processGraphMutex.
	std::shared_ptr<ProcessGroup> getProcessGroupByIdLocked(pid_t id);

	// Callers must hold processGraphMutex exclusively.
	void dropGroupLocked(ProcessGroup *group);

	// Callers must hold processGraphMutex exclusively.
	Error setForegroundGroupLocked(ProcessGroup *group);

	bool hasControllingTerminal();

private:
	std::shared_ptr<PidHull> hull_;

	// Protected by processGraphMutex.
	frg::intrusive_list<
		ProcessGroup,
		frg::locate_member<
			ProcessGroup,
			frg::default_list_hook<ProcessGroup>,
			&ProcessGroup::sessionHook_
		>
	> groups_;

	// Protected by processGraphMutex.
	ProcessGroup *foregroundGroup_ = nullptr;

	// Protected by processGraphMutex.
	ControllingTerminalState *ctsPointer_ = nullptr;
};

struct ControllingTerminalState {
	// Makes this the controlling terminal of the session that process leads (TIOCSCTTY and open()).
	Error assignSessionOf(Process *process, bool makeForeground);

	// Implements TIOCNOTTY.
	Error releaseSessionOf(Process *process);

	// Implement TIOCGPGRP, TIOCSPGRP and TIOCGSID.
	// Fail with notTerminal unless this is the controlling terminal of the process.
	std::expected<pid_t, Error> getForegroundGroupOf(Process *process);
	Error setForegroundGroupOf(Process *process, pid_t pgid);
	std::expected<pid_t, Error> getSessionIdOf(Process *process);

	void issueSignalToForegroundGroup(int sn, SignalInfo info);

	void setDevice(std::weak_ptr<UnixDevice> device);

	// Returns the device of the controlling terminal of the process' session, if any.
	static std::shared_ptr<UnixDevice> getDeviceOf(Process *process);

	// Callers must hold processGraphMutex exclusively.
	void dropSessionLocked(TerminalSession *session);

private:
	// Returns the session if this is the controlling terminal of process.
	// Callers must hold processGraphMutex.
	TerminalSession *sessionOfLocked_(Process *process);

	// Protected by processGraphMutex.
	std::weak_ptr<UnixDevice> device_;
	// Protected by processGraphMutex.
	TerminalSession *associatedSession_ = nullptr;
};
