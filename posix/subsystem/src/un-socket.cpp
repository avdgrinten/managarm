
#include <async/cancellation.hpp>
#include <cstddef>
#include <cstring>
#include <format>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <iostream>
#include <mutex>
#include <print>

#include <asm-generic/socket.h>
#include <linux/sockios.h>
#include <async/recurring-event.hpp>
#include <core/clock.hpp>
#include <core/dispatch.hpp>
#include <core/time.hpp>
#include <bragi/helpers-std.hpp>
#include <protocols/fs/common.hpp>
#include <helix/dispatcher-pool.hpp>
#include <helix/ipc.hpp>
#include <helix/timer.hpp>
#include "fs.bragi.hpp"
#include "un-socket.hpp"
#include "pidfd.hpp"
#include "process.hpp"
#include "vfs.hpp"

namespace {

constexpr int shutdownRead = 1;
constexpr int shutdownWrite = 2;

}

namespace un_socket {

static constexpr bool logSockets = false;

// Like Linux's default SOMAXCONN.
// TODO: Honor the backlog that is passed to listen(). Also, SO_PEERCRED should report the credentials of
//       the process that calls listen(), not bind(). The protocol does not transfer either to listen() yet.
static constexpr size_t maxBacklog = 4096;

struct OpenFile;

// A single lock for all un-sockets avoids ordering the locks of the two sockets that
// connect(), accept(), socketpair() and close touch.
// Leaf lock: bells are raised, signals issued and packets (which can carry files) dropped
// after releasing it.
std::mutex unSocketMutex;

// This map associates bound sockets with FS nodes.
// Sockets remove their entries when they are closed; they keep the node alive until then.
// Protected by unSocketMutex.
std::map<FsNode *, OpenFile *> globalBindMap;
// Protected by unSocketMutex.
std::unordered_map<std::string, OpenFile *> abstractSocketsBindMap;

std::array<int, 3> supportedSocketTypes = {
	SOCK_STREAM,
	SOCK_DGRAM,
	SOCK_SEQPACKET,
};

struct Packet {
	// Sender process information.
	int senderPid;
	unsigned int senderUid;
	unsigned int senderGid;

	struct timeval recvTimestamp;

	// The actual octet data that the packet consists of.
	std::vector<char> buffer;

	std::vector<smarter::shared_ptr<File, FileHandle>> files;

	size_t offset = 0;
};

struct OpenFile : FileWithDefaults {
	enum class State {
		null,
		listening,
		connected,
		remoteShutDown,
		closed
	};

	enum class NameType {
		unnamed,
		path,
		abstract
	};

	// Waits for the timeout; sets timedOut unless c is cancelled first.
	static async::result<void> raceTimeout(std::optional<timeval> timeout, bool &timedOut,
			async::cancellation_token c) {
		if(auto deadline = helix::deadlineAfter(timeout.transform(core::timevalToNanos)); deadline) {
			co_await helix::sleepUntil(*deadline, c);
		} else {
			co_await async::suspend_indefinitely(c);
		}
		if(!c.is_cancellation_requested())
			timedOut = true;
	};

public:
	// Must be called with unSocketMutex held. The caller raises both bells after unlocking.
	static void connectPair(OpenFile *a, OpenFile *b) {
		assert(a->_currentState == State::null);
		assert(b->_currentState == State::null);
		a->_remote = b->weakFile();
		b->_remote = a->weakFile();
		a->_currentState = State::connected;
		b->_currentState = State::connected;

		// Like Linux, SO_PEERCRED reports the credentials at the time of connect(), even after the peer is closed.
		a->_peerCreds = b->_ownerCreds();
		b->_peerCreds = a->_ownerCreds();
	}

	// Must be called with unSocketMutex held.
	struct ucred _ownerCreds() {
		return {.pid = _ownerPid, .uid = static_cast<uid_t>(_ownerUid), .gid = static_cast<gid_t>(_ownerGid)};
	}

	static void serve(smarter::shared_ptr<OpenFile> file) {
//TODO:		assert(!file->_passthrough);

		helix::UniqueLane lane;
		std::tie(lane, file->_passthrough) = helix::createStream();
		helix::DispatcherPool::global().detach(protocols::fs::servePassthrough(std::move(lane),
				smarter::shared_ptr<File>{file}, &File::fileOperations, file->_cancelServe));
	}

	OpenFile(CreationOwnership owner, Process *credentialProcess, bool nonBlock = false,
			int32_t socktype = SOCK_STREAM, bool socketpair = false)
	: FileWithDefaults{FileKind::unknown,  StructName::get("un-socket"), nullptr,
		SpecialLink::makeSpecialLink(VfsType::socket, 0777, owner),
			File::defaultPipeLikeSeek}, _currentState{State::null},
			_currentSeq{1}, _inSeq{0}, _ownerPid{0}, _ownerUid{0}, _ownerGid{0},
			_passCreds{false}, nonBlock_{nonBlock},
			_sockpath{}, _nameType{NameType::unnamed}, _isInherited{false}, creationOwnership_{owner}, socktype_{socktype}, socketpair_{socketpair}, listen_{false} {
		if(credentialProcess) {
			_ownerPid = credentialProcess->pid();
			_ownerUid = credentialProcess->threadGroup()->uid();
			_ownerGid = credentialProcess->threadGroup()->gid();
		}
	}

	void handleClose() override {
		if(logSockets)
			std::cout << "posix: Closing socket \e[1;34m" << structName() << "\e[0m" << std::endl;

		// Dropped after releasing the mutex: packets can carry files, whose disposal can
		// close other sockets.
		std::deque<Packet> packets;
		// Same for connections that were not accepted; dropping them hangs up their peers.
		std::deque<smarter::shared_ptr<File, FileHandle>> unaccepted;
		std::shared_ptr<MountView> bindMount;
		smarter::shared_ptr<FsNode> bindNode;
		std::vector<smarter::shared_ptr<OpenFile>> wake;
		{
			std::lock_guard lock{unSocketMutex};
			if (!_isInherited && _nameType == NameType::abstract) {
				auto it = abstractSocketsBindMap.find(_sockpath);
				assert(it != abstractSocketsBindMap.end() && it->second == this);
				abstractSocketsBindMap.erase(it);
			}
			if(_bindNode) {
				auto it = globalBindMap.find(_bindNode.get());
				assert(it != globalBindMap.end() && it->second == this);
				globalBindMap.erase(it);
				bindNode = std::move(_bindNode);
				bindMount = std::move(_bindMount);
			}

			if(_currentState == State::connected) {
				// Datagram sockets connect() one-way; only tear down mutual connections.
				if(auto rf = remote(); rf && rf->remote().get() == this) {
					if(logSockets)
						std::cout << "posix: Remote \e[1;34m" << rf->structName() << "\e[0m" << std::endl;
					rf->_currentState = State::remoteShutDown;
					// getpeername() still works after we are closed.
					rf->_closedPeerNameType = _nameType;
					rf->_closedPeerSockpath = _sockpath;
					if(socktype_ != SOCK_DGRAM)
						rf->_hupSeq = ++rf->_currentSeq;
					rf->_remote = {};
					wake.push_back(std::move(rf));
				}
			}
			_remote = {};

			unaccepted = std::move(_acceptQueue);
			_acceptQueue.clear();

			packets = std::move(_recvQueue);
			_recvQueue.clear();

			_currentState = State::closed;
		}

		for(auto &socket : wake)
			socket->_statusBell.raise();
		_statusBell.raise();
		_cancelServe.cancel();
	}

public:
	async::result<std::expected<size_t, Error>>
	readSome(Process *, void *data, size_t max_length, async::cancellation_token ct) override {
		std::optional<timeval> timeout;
		{
			std::lock_guard lock{unSocketMutex};
			auto rf = remote();
			if(socktype_ == SOCK_STREAM && _recvQueue.empty() && (_currentState == State::remoteShutDown
					|| (rf && rf->shutdownFlags_ & shutdownWrite)))
				co_return std::unexpected{Error::eof};
			if(socktype_ == SOCK_STREAM && _currentState != State::connected && _currentState != State::remoteShutDown)
				co_return std::unexpected{Error::notConnected};
			timeout = receiveTimeout_;
		}

		if(logSockets)
			std::cout << "posix: Read from socket \e[1;34m" << structName() << "\e[0m" << std::endl;

		while(true) {
			// Dropped after releasing the mutex.
			std::optional<Packet> consumed;
			std::optional<size_t> length;
			{
				std::lock_guard lock{unSocketMutex};
				if(!_recvQueue.empty()) {
					auto packet = &_recvQueue.front();
					if(socktype_ == SOCK_STREAM) {
						length = std::min(packet->buffer.size() - packet->offset, max_length);
						memcpy(data, packet->buffer.data() + packet->offset, *length);
						packet->offset += *length;
						if(packet->offset == packet->buffer.size()) {
							consumed = std::move(*packet);
							_recvQueue.pop_front();
						}
					} else {
						assert(!packet->offset);
						// Like Linux, the excess bytes of a packet that does not fit are discarded.
						length = std::min(packet->buffer.size(), max_length);
						memcpy(data, packet->buffer.data(), *length);
						consumed = std::move(*packet);
						_recvQueue.pop_front();
					}
				}else{
					if(_atEof())
						co_return std::unexpected{Error::eof};

					if(nonBlock_) {
						if(logSockets)
							std::cout << "posix: UNIX socket would block" << std::endl;
						co_return std::unexpected{Error::wouldBlock};
					}

					if(shutdownFlags_ & shutdownRead)
						co_return std::unexpected{Error::eof};
				}
			}
			if(length)
				co_return *length;

			if(ct.is_cancellation_requested())
				co_return std::unexpected{Error::interrupted};

			bool timedOut = false;
			co_await async::race_and_cancel(
				[&](async::cancellation_token c) {
					return raceTimeout(timeout, timedOut, c);
				},
				async::lambda([&](async::cancellation_token c) -> async::result<void> {
					co_await _waitWhile([&] {
						return _recvQueue.empty() && !_atEof();
					}, c);
				}),
				async::lambda([&](async::cancellation_token c) -> async::result<void> {
					co_await async::suspend_indefinitely(c, ct);
				})
			);

			// Retry if a packet (or EOF) arrived, even if the wait was cancelled.
			// Also retry if a concurrent reader took the packet that woke us up.
			bool ready;
			{
				std::lock_guard lock{unSocketMutex};
				ready = !_recvQueue.empty() || _atEof();
			}
			if(ready)
				continue;
			if(ct.is_cancellation_requested())
				co_return std::unexpected{Error::interrupted};
			if(timedOut)
				co_return std::unexpected{Error::wouldBlock};
		}
	}

	async::result<frg::expected<Error, size_t>>
	writeAll(Process *process, const void *data, size_t length) override {
		assert(process);

		if(logSockets)
			std::cout << "posix: Write to socket \e[1;34m" << structName() << "\e[0m" << std::endl;

		Packet packet;
		packet.senderPid = process->pid();
		packet.senderUid = process->threadGroup()->uid();
		packet.senderGid = process->threadGroup()->gid();
		packet.buffer.resize(length);
		memcpy(packet.buffer.data(), data, length);
		packet.offset = 0;
		auto now = clk::getRealtime();
		TIMESPEC_TO_TIMEVAL(&packet.recvTimestamp, &now);

		smarter::shared_ptr<OpenFile> rf;
		{
			std::lock_guard lock{unSocketMutex};
			if(_currentState != State::connected)
				co_return Error::notConnected;
			if(!(shutdownFlags_ & shutdownWrite)) {
				rf = remote();
				if(!rf || rf->_currentState == State::closed)
					co_return Error::notConnected;
				rf->_recvQueue.push_back(std::move(packet));
				rf->_inSeq = ++rf->_currentSeq;
			}
		}

		if(!rf) {
			process->issueThreadSignal(SIGPIPE, {});
			co_return Error::brokenPipe;
		}
		rf->_statusBell.raise();
		co_return length;
	}

	async::result<protocols::fs::RecvResult>
	recvMsg(Process *process, uint32_t flags, void *data, size_t max_length,
			void *, size_t, size_t max_ctrl_length) override {
		if((flags & ~(MSG_DONTWAIT | MSG_CMSG_CLOEXEC | MSG_NOSIGNAL | MSG_TRUNC | MSG_PEEK))) {
			std::cout << "posix: Unimplemented flag in un-socket " << std::hex << flags << std::dec << " for pid: " << process->pid() << std::endl;
		}

		std::optional<timeval> timeout;
		{
			std::lock_guard lock{unSocketMutex};
			if(socktype_ == SOCK_STREAM && _currentState != State::connected && _currentState != State::remoteShutDown)
				co_return protocols::fs::Error::notConnected;
			if(flags & MSG_OOB) {
				if(socktype_ == SOCK_SEQPACKET && _currentState != State::connected
						&& _currentState != State::remoteShutDown)
					co_return protocols::fs::Error::notConnected;
				co_return protocols::fs::Error::notSupported;
			}
			timeout = receiveTimeout_;
		}

		if(logSockets)
			std::cout << "posix: Recv from socket \e[1;34m" << structName() << "\e[0m" << std::endl;

		// The files are attached after releasing the mutex.
		std::optional<Packet> consumed;
		std::vector<smarter::shared_ptr<File, FileHandle>> files;
		bool hasFiles = false;
		bool passCreds;
		bool timestamp;
		struct ucred creds;
		memset(&creds, 0, sizeof(struct ucred));
		struct timeval recvTimestamp;
		uint32_t reply_flags = 0;
		size_t returned_length = 0;
		while(true) {
			bool haveData = false;
			{
				std::lock_guard lock{unSocketMutex};
				if(!_recvQueue.empty()) {
					haveData = true;
					auto packet = &_recvQueue.front();
					passCreds = _passCreds;
					timestamp = timestamp_;
					creds.pid = packet->senderPid;
					creds.uid = packet->senderUid;
					creds.gid = packet->senderGid;
					recvTimestamp = packet->recvTimestamp;

					if(!packet->files.empty() && !packet->offset) {
						hasFiles = true;
						if(flags & MSG_PEEK) {
							files = packet->files;
						}else{
							files = std::move(packet->files);
							packet->files.clear();
						}
					}

					// datagram packets are always read from their beginning, so offsets are illegal
					assert(!packet->offset || socktype_ == SOCK_STREAM);
					auto data_length = packet->buffer.size() - packet->offset;
					auto chunk = std::min(packet->buffer.size() - packet->offset, max_length);
					memcpy(data, packet->buffer.data() + packet->offset, chunk);

					if(socktype_ == SOCK_STREAM) {
						returned_length = chunk;
						if(!(flags & MSG_PEEK)) {
							packet->offset += chunk;
							if(packet->offset == packet->buffer.size()) {
								consumed = std::move(*packet);
								_recvQueue.pop_front();
							}
						}
					} else {
						returned_length = (flags & MSG_TRUNC) ? data_length : chunk;
						if(!(flags & MSG_PEEK)) {
							consumed = std::move(*packet);
							_recvQueue.pop_front();
						}
					}

					if(data_length != returned_length && socktype_ != SOCK_STREAM)
						reply_flags |= MSG_TRUNC;
				}else{
					if(_atEof())
						co_return protocols::fs::RecvData{{}, 0, 0, 0};

					if((flags & MSG_DONTWAIT) || nonBlock_) {
						if(logSockets)
							std::cout << "posix: UNIX socket would block" << std::endl;
						co_return protocols::fs::Error::wouldBlock;
					}

					if(shutdownFlags_ & shutdownRead)
						co_return protocols::fs::RecvData{{}, 0, 0, 0};
				}
			}
			if(haveData)
				break;

			bool timedOut = false;
			co_await async::race_and_cancel(
				[&](async::cancellation_token c) { return raceTimeout(timeout, timedOut, c); },
				[&](async::cancellation_token c) -> async::result<void> {
					co_await _waitWhile([&] {
						return _recvQueue.empty() && !_atEof();
					}, c);
				}
			);

			// Retry if a packet (or EOF) arrived, or if a concurrent reader took the packet
			// that woke us up.
			bool ready;
			{
				std::lock_guard lock{unSocketMutex};
				ready = !_recvQueue.empty() || _atEof();
			}
			if(!ready && timedOut)
				co_return protocols::fs::Error::wouldBlock;
		}

		protocols::fs::CtrlBuilder ctrl{max_ctrl_length};

		if(passCreds) {
			auto truncated = ctrl.message(SOL_SOCKET, SCM_CREDENTIALS, sizeof(struct ucred));
			if(truncated)
				reply_flags |= MSG_CTRUNC;
			else
				ctrl.write(creds);
		}

		if(timestamp) {
			auto truncated = ctrl.message(SOL_SOCKET, SCM_TIMESTAMP, sizeof(struct timeval));
			if(!truncated)
				ctrl.write(recvTimestamp);
		}

		if(hasFiles) {
			auto [truncated, payload_len] = ctrl.message_truncated(SOL_SOCKET, SCM_RIGHTS, sizeof(int) * files.size(), sizeof(int));
			assert(!(payload_len % sizeof(int)));
			// The receiving thread may have exited in the meantime.
			auto fileContext = process->fileContext();
			for(auto &file : files) {
				if(truncated && payload_len < sizeof(int))
					break;

				if(fileContext) {
					ctrl.write<int>(
						fileContext->attachFile(std::move(file), flags & MSG_CMSG_CLOEXEC)
						.value_or(-1));
				}else{
					ctrl.write<int>(-1);
				}

				if(truncated)
					payload_len -= sizeof(int);
			}

			if(truncated)
				reply_flags |= MSG_CTRUNC;
		}

		co_return protocols::fs::RecvData{ctrl.buffer(), returned_length, 0, reply_flags};
	}

	async::result<frg::expected<protocols::fs::Error, size_t>>
	sendMsg(Process *process, uint32_t flags, const void *data, size_t max_length,
			const void *addr_ptr, size_t addr_length,
			std::vector<smarter::shared_ptr<File, FileHandle>> files, struct ucred ucreds) override {
		if(flags & ~(MSG_DONTWAIT | MSG_NOSIGNAL | MSG_OOB)) {
			std::cout << "posix: Unimplemented sendMsg() flag in un-socket " << std::hex << flags << std::dec << " for pid: " << process->pid() << std::endl;
		}

		// Like Linux built without CONFIG_AF_UNIX_OOB.
		if(flags & MSG_OOB) {
			std::lock_guard lock{unSocketMutex};
			if(socktype_ == SOCK_SEQPACKET && _currentState != State::connected
					&& _currentState != State::remoteShutDown)
				co_return protocols::fs::Error::notConnected;
			co_return protocols::fs::Error::notSupported;
		}

		bool shutDown;
		{
			std::lock_guard lock{unSocketMutex};
			shutDown = shutdownFlags_ & shutdownWrite;
		}
		if(shutDown) {
			if(!(flags & MSG_NOSIGNAL))
				process->issueThreadSignal(SIGPIPE, {});
			co_return protocols::fs::Error::brokenPipe;
		}

		// Resolve path addresses before taking the mutex.
		std::optional<std::string> abstractPath;
		smarter::shared_ptr<FsNode> pathNode;
		if(socktype_ == SOCK_DGRAM && addr_length != 0) {
			if(addr_length > sizeof(struct sockaddr_un))
				co_return protocols::fs::Error::illegalArguments;
			struct sockaddr_un sa;
			memcpy(&sa, addr_ptr, addr_length);

			std::string path;

			if(addr_length <= offsetof(struct sockaddr_un, sun_path)) {
				co_return protocols::fs::Error::illegalArguments;
			} else if(sa.sun_path[0] == '\0') {
				path.resize(addr_length - sizeof(sa.sun_family) - 1);
				memcpy(path.data(), sa.sun_path + 1, addr_length - sizeof(sa.sun_family) - 1);
				abstractPath = std::move(path);
			} else {
				path.resize(strnlen(sa.sun_path, addr_length - offsetof(sockaddr_un, sun_path)));
				memcpy(path.data(), sa.sun_path, strnlen(sa.sun_path, addr_length - offsetof(sockaddr_un, sun_path)));
				PathResolver resolver;
				auto fsContext = process->fsContext();
				if(!fsContext)
					co_return protocols::fs::Error::noSuchProcess;
				resolver.setup(fsContext->getRoot(),
						fsContext->getWorkingDirectory(), std::move(path), process);
				auto resolveResult = co_await resolver.resolve();
				if(!resolveResult) {
					co_return resolveResult.error();
				}
				assert(resolveResult);
				if(!resolver.currentLink())
					co_return protocols::fs::Error::fileNotFound;
				pathNode = resolver.currentLink()->getTarget();
			}
		}

		if(logSockets)
			std::cout << "posix: Send to socket \e[1;34m" << structName() << "\e[0m" << std::endl;

		auto senderPid = process->pid();
		auto senderUid = process->threadGroup()->uid();
		auto senderGid = process->threadGroup()->gid();

		Packet packet;
		packet.buffer.resize(max_length);
		memcpy(packet.buffer.data(), data, max_length);
		packet.offset = 0;
		auto now = clk::getRealtime();
		TIMESPEC_TO_TIMEVAL(&packet.recvTimestamp, &now);

		smarter::shared_ptr<OpenFile> remote;
		bool sigpipe = false;
		{
			std::lock_guard lock{unSocketMutex};

			if(shutdownFlags_ & shutdownWrite) {
				sigpipe = !(flags & MSG_NOSIGNAL);
			} else if(socktype_ == SOCK_STREAM || socktype_ == SOCK_SEQPACKET) {
				if(addr_length != 0 && _currentState == State::connected) {
					co_return protocols::fs::Error::alreadyConnected;
				}

				if(_currentState == State::remoteShutDown)
					co_return protocols::fs::Error::brokenPipe;

				if(_currentState != State::connected)
					co_return protocols::fs::Error::notConnected;

				remote = this->remote();
				if(!remote)
					co_return protocols::fs::Error::notConnected;
			} else if(socktype_ == SOCK_DGRAM) {
				if(addr_length == 0) {
					remote = this->remote();
					if(!remote) {
						// While returning ENOTCONN is not what the man page makes you believe
						// should happen here, this is what Linux does. Linux does not return
						// EDESTADDRREQ for unix sockets, even datagram ones. Make it make sense.
						// A peer that was destructed since we connected refuses, like a closed one.
						if(_currentState == State::connected)
							co_return protocols::fs::Error::connectionRefused;
						co_return protocols::fs::Error::notConnected;
					}
				} else if(abstractPath) {
					auto it = abstractSocketsBindMap.find(*abstractPath);
					if(it == abstractSocketsBindMap.end())
						co_return protocols::fs::Error::connectionRefused;
					remote = it->second->sharedFromThis();
				} else {
					// Lookup the socket associated with the node.
					auto it = globalBindMap.find(pathNode.get());
					if(it == globalBindMap.end())
						co_return protocols::fs::Error::connectionRefused;
					remote = it->second->sharedFromThis();
				}
			}

			if(remote) {
				// The peer may have been closed since we connected to it.
				if(remote->_currentState == State::closed)
					co_return protocols::fs::Error::connectionRefused;

				// The receiver can only enable SO_PASSCRED after accept(), so always attach credentials before that.
				auto attached = protocols::fs::utils::handleSoPasscred(remote->_passCreds || remote->_awaitsAccept,
						ucreds, senderPid, senderUid, senderGid);
				// Like Linux, report the overflow IDs instead of root if the receiver enables SO_PASSCRED too late.
				if(!attached && !ucreds.pid && !ucreds.uid && !ucreds.gid)
					ucreds = {.pid = 0, .uid = 65534, .gid = 65534};

				// We ignore MSG_DONTWAIT here as we never block anyway.

				// TODO: Add permission checking for ucred related items
				packet.senderPid = ucreds.pid;
				packet.senderUid = ucreds.uid;
				packet.senderGid = ucreds.gid;
				packet.files = std::move(files);

				remote->_recvQueue.push_back(std::move(packet));
				remote->_inSeq = ++remote->_currentSeq;
			}
		}

		if(!remote) {
			if(sigpipe)
				process->issueThreadSignal(SIGPIPE, {});
			co_return protocols::fs::Error::brokenPipe;
		}
		remote->_statusBell.raise();

		co_return max_length;
	}

	async::result<protocols::fs::Error> listen() override {
		if(socktype_ == SOCK_DGRAM)
			co_return protocols::fs::Error::notSupported;
		std::lock_guard lock{unSocketMutex};
		if(_currentState == State::connected || _currentState == State::remoteShutDown)
			co_return protocols::fs::Error::illegalArguments;
		if(_nameType == NameType::unnamed)
			co_return protocols::fs::Error::destAddrRequired;
		listen_ = true;
		co_return protocols::fs::Error::none;
	}

	async::result<frg::expected<Error, AcceptResult>> accept(Process *) override {
		smarter::shared_ptr<File, FileHandle> file;
		while(!file) {
			std::optional<timeval> timeout;
			{
				std::lock_guard lock{unSocketMutex};
				if(!listen_)
					co_return Error::illegalArguments;
				if(_acceptQueue.empty() && nonBlock_) {
					if(logSockets)
						std::cout << "posix: UNIX socket would block on accept" << std::endl;
					co_return Error::wouldBlock;
				}
				timeout = receiveTimeout_;
			}

			bool timedOut = false;
			co_await async::race_and_cancel(
				[&](async::cancellation_token c) { return raceTimeout(timeout, timedOut, c); },
				[&](async::cancellation_token c) -> async::result<void> {
					co_await _waitWhile([&] {
						return _acceptQueue.empty();
					}, c);
				}
			);

			std::lock_guard lock{unSocketMutex};
			// Concurrent accept()s are woken up by the same connector; the others retry.
			if(_acceptQueue.empty()) {
				if(timedOut)
					co_return Error::wouldBlock;
				continue;
			}

			file = std::move(_acceptQueue.front());
			_acceptQueue.pop_front();
			static_cast<OpenFile *>(file.get())->_awaitsAccept = false;
		}

		// Wake up connectors that wait for room in the accept queue.
		_statusBell.raise();
		OpenFile::serve(static_cast<OpenFile *>(file.get())->sharedFromThis());
		co_return std::move(file);
	}

	async::result<frg::expected<Error, PollWaitResult>>
	pollWait(Process *, uint64_t past_seq, int mask,
			async::cancellation_token cancellation) override {
		int edges = 0;
		uint64_t sequence;

		while(true) {
			{
				std::lock_guard lock{unSocketMutex};
				assert(past_seq <= _currentSeq);
				if (_currentState == State::closed)
					co_return Error::fileClosed;
				sequence = _currentSeq;

				// Listening sockets cannot be written to; otherwise, for now
				// making sockets always writable is sufficient.
				edges = 0;
				if (!listen_)
					edges |= EPOLLOUT | EPOLLWRNORM | EPOLLWRBAND;
				if (socktype_ == SOCK_STREAM || socktype_ == SOCK_SEQPACKET) {
					if (_hupSeq > past_seq)
						edges |= EPOLLHUP | EPOLLIN | EPOLLRDNORM;
				}

				if (_inSeq > past_seq)
					edges |= EPOLLIN | EPOLLRDNORM;

				if (_rdhupSeq > past_seq)
					edges |= EPOLLIN | EPOLLRDNORM | EPOLLRDHUP;

				if (shutdownFlags_ & shutdownRead)
					edges |= EPOLLRDHUP;
			}

			if (edges & mask)
				break;

			auto waitResult = co_await _statusBell.async_wait_if([&] {
				std::lock_guard lock{unSocketMutex};
				return _currentState != State::closed && _currentSeq == sequence;
			}, cancellation);
			if (!waitResult)
				break;
		}

		// std::println("posix: pollWait({}, {}) on \e[1;34m{}\e[0m returns ({}, {})",
		// 	past_seq, mask, structName(), sequence, edges & mask);

		co_return PollWaitResult(sequence, edges & mask);
	}

	async::result<frg::expected<Error, PollStatusResult>>
	pollStatus(Process *) override {
		std::lock_guard lock{unSocketMutex};
		int events = 0;
		if(!listen_)
			events |= EPOLLOUT | EPOLLWRNORM | EPOLLWRBAND;
		if(socktype_ == SOCK_STREAM || socktype_ == SOCK_SEQPACKET) {
			if(_currentState == State::remoteShutDown)
				events |= EPOLLHUP | EPOLLIN | EPOLLRDNORM;
		}
		if(!_acceptQueue.empty() || !_recvQueue.empty())
			events |= EPOLLIN | EPOLLRDNORM;
		if(auto rf = remote(); socktype_ != SOCK_DGRAM && rf && rf->shutdownFlags_ & shutdownWrite)
			events |= EPOLLIN | EPOLLRDNORM | EPOLLRDHUP;
		if(shutdownFlags_ & shutdownRead)
			events |= EPOLLRDHUP;

		co_return PollStatusResult{_currentSeq, events};
	}

	async::result<protocols::fs::Error>
	bind(Process *process, const void *addr_ptr, size_t addr_length) override {
		if(addr_length <= offsetof(struct sockaddr_un, sun_path)
				|| addr_length > sizeof(struct sockaddr_un)) {
			co_return protocols::fs::Error::illegalArguments;
		}

		// Like Linux, sockets can only be bound once (accepted sockets inherit their name).
		// handleClose() relies on this to remove the bind map entries; it has to run after us.
		{
			std::lock_guard lock{unSocketMutex};
			if(!isOpen() || _nameType != NameType::unnamed)
				co_return protocols::fs::Error::illegalArguments;
		}

		// Create a new socket node in the FS.
		struct sockaddr_un sa;
		memcpy(&sa, addr_ptr, addr_length);
		std::string path;
		NameType nameType;

		if(sa.sun_path[0] == '\0') {
			path.resize(addr_length - sizeof(sa.sun_family) - 1);
			memcpy(path.data(), sa.sun_path + 1, addr_length - sizeof(sa.sun_family) - 1);
			nameType = NameType::abstract;
		} else {
			path.resize(strnlen(sa.sun_path, addr_length - offsetof(sockaddr_un, sun_path)));
			memcpy(path.data(), sa.sun_path, strnlen(sa.sun_path, addr_length - offsetof(sockaddr_un, sun_path)));
			nameType = NameType::path;
		}
		if(logSockets)
			std::cout << "posix: Bind to " << path << std::endl;

		// Connected peers see these through SO_PEERCRED.
		auto ownerPid = process->pid();
		auto ownerUid = process->threadGroup()->uid();
		auto ownerGid = process->threadGroup()->gid();

		if (nameType == NameType::abstract) {
			std::lock_guard lock{unSocketMutex};
			// A concurrent bind() or close of this socket may have completed since the check above.
			if(!isOpen() || _nameType != NameType::unnamed)
				co_return protocols::fs::Error::illegalArguments;
			auto res = abstractSocketsBindMap.emplace(path, this);
			if(!res.second)
				co_return protocols::fs::Error::addressInUse;
			_nameType = nameType;
			_sockpath = std::move(path);
			_ownerPid = ownerPid;
			_ownerUid = ownerUid;
			_ownerGid = ownerGid;
			co_return protocols::fs::Error::none;
		} else {
			auto sockpath = path;
			PathResolver resolver;
			auto fsContext = process->fsContext();
			if(!fsContext)
				co_return protocols::fs::Error::noSuchProcess;
			resolver.setup(fsContext->getRoot(),
					fsContext->getWorkingDirectory(), std::move(path), process);
			// Like Linux, report an existing path as EADDRINUSE rather than EEXIST.
			auto resolveResult = co_await resolver.resolve(resolvePrefix | resolveCreatesNonDirectory);
			if(!resolveResult) {
				if(resolveResult.error() == protocols::fs::Error::alreadyExists)
					co_return protocols::fs::Error::addressInUse;
				co_return resolveResult.error();
			}
			assert(resolveResult);
			if(!resolver.currentLink())
				co_return protocols::fs::Error::fileNotFound;
			if(!resolver.hasComponent())
				co_return protocols::fs::Error::addressInUse;

			MountWriteHold writeHold{resolver.currentView()};
			if(!writeHold)
				co_return protocols::fs::Error::readOnlyFilesystem;

			auto parentLink = resolver.currentLink();
			auto nodeResult = co_await parentLink->getTarget()->mksocket(parentLink.get(), process,
					resolver.nextComponent(), 0666, fsContext->getUmask());
			if(!nodeResult) {
				if(nodeResult.error() == Error::alreadyExists)
					co_return protocols::fs::Error::addressInUse;
				co_return nodeResult.error() | protocols::fs::toFsProtoError;
			}
			assert(nodeResult);
			auto node = nodeResult.value();
			std::lock_guard lock{unSocketMutex};
			// A concurrent bind() or close of this socket may have completed while we suspended.
			if(!isOpen() || _nameType != NameType::unnamed)
				co_return protocols::fs::Error::illegalArguments;
			// Associate the current socket with the node.
			auto res = globalBindMap.insert({node->getTarget().get(), this});
			if(!res.second)
				co_return protocols::fs::Error::addressInUse;
			_bindNode = node->getTarget();
			_bindMount = resolver.currentView();
			_nameType = nameType;
			_sockpath = std::move(sockpath);
			_ownerPid = ownerPid;
			_ownerUid = ownerUid;
			_ownerGid = ownerGid;
			co_return protocols::fs::Error::none;
		}
	}

	async::result<protocols::fs::Error>
	connect(Process *process, const void *addr_ptr, size_t addr_length) override {
		if (addr_length > sizeof(struct sockaddr_un) || addr_length < sizeof(sa_family_t))
			co_return protocols::fs::Error::illegalArguments;

		// Resolve the socket node in the FS.
		struct sockaddr_un sa;
		memcpy(&sa, addr_ptr, addr_length);
		std::string path;

		if (sa.sun_family == AF_UNSPEC) {
			// POSIX 1003.1-2024: If the sa_family member of address is AF_UNSPEC,
			// the socket's peer address shall be reset.
			// Like on Linux, this only works for datagram sockets.
			if(socktype_ != SOCK_DGRAM)
				co_return protocols::fs::Error::illegalArguments;
			std::lock_guard lock{unSocketMutex};
			// A concurrent close wins; closed sockets must stay closed.
			if(_currentState == State::closed)
				co_return protocols::fs::Error::illegalArguments;
			_currentState = State::null;
			_remote = {};
			co_return protocols::fs::Error::none;
		} else if(sa.sun_family != AF_UNIX) {
			co_return protocols::fs::Error::illegalArguments;
		}

		if(addr_length <= offsetof(struct sockaddr_un, sun_path)) {
			co_return protocols::fs::Error::illegalArguments;
		} else if(sa.sun_path[0] == '\0') {
			path.resize(addr_length - sizeof(sa.sun_family) - 1);
			memcpy(path.data(), sa.sun_path + 1, addr_length - sizeof(sa.sun_family) - 1);
		} else {
			path.resize(strnlen(sa.sun_path, addr_length - offsetof(sockaddr_un, sun_path)));
			memcpy(path.data(), sa.sun_path, strnlen(sa.sun_path, addr_length - offsetof(sockaddr_un, sun_path)));
		}

		if(logSockets)
			std::cout << "posix: Connect to " << path << std::endl;

		{
			std::lock_guard lock{unSocketMutex};
			// Like Linux, connected stream sockets cannot be connected again, even after the peer closed.
			if(socktype_ != SOCK_DGRAM && (_currentState == State::connected
					|| _currentState == State::remoteShutDown))
				co_return protocols::fs::Error::alreadyConnected;
		}

		smarter::shared_ptr<FsNode> node;
		if (sa.sun_path[0] != '\0') {
			PathResolver resolver;
			auto fsContext = process->fsContext();
			if(!fsContext)
				co_return protocols::fs::Error::noSuchProcess;
			resolver.setup(fsContext->getRoot(),
					fsContext->getWorkingDirectory(), path, process);
			auto resolveResult = co_await resolver.resolve();
			if(!resolveResult) {
				co_return resolveResult.error();
			}
			assert(resolveResult);
			if(!resolver.currentLink())
				co_return protocols::fs::Error::fileNotFound;
			node = resolver.currentLink()->getTarget();
		}

		struct ucred creds{
			.pid = process->pid(),
			.uid = process->threadGroup()->uid(),
			.gid = process->threadGroup()->gid(),
		};

		smarter::shared_ptr<OpenFile> server;
		{
			std::lock_guard lock{unSocketMutex};

			// Lookup the socket associated with the address.
			if(!node) {
				auto it = abstractSocketsBindMap.find(path);
				if(it == abstractSocketsBindMap.end())
					co_return protocols::fs::Error::connectionRefused;
				server = it->second->sharedFromThis();
			}else{
				auto it = globalBindMap.find(node.get());
				if(it == globalBindMap.end())
					co_return protocols::fs::Error::connectionRefused;
				server = it->second->sharedFromThis();
			}
		}
		co_return co_await _connectTo(std::move(server), creds);
	}

private:
	// Connects to a bound socket.
	async::result<protocols::fs::Error> _connectTo(smarter::shared_ptr<OpenFile> server, struct ucred creds) {
		// TODO: Linux returns EPROTOTYPE if the address is a path. The protocol has no error for that yet.
		if(server->socktype_ != socktype_)
			co_return protocols::fs::Error::connectionRefused;

		if(socktype_ == SOCK_DGRAM) {
			std::lock_guard lock{unSocketMutex};
			// A concurrent close wins; closed sockets must stay closed.
			if(_currentState == State::closed)
				co_return protocols::fs::Error::illegalArguments;
			if(server->_currentState == State::closed)
				co_return protocols::fs::Error::connectionRefused;

			_remote = server->weakFile();
			// POSIX 1003.1-2024: Note that despite no connection being made, the term "connected"
			// is used to describe a connectionless-mode socket for which a peer address has been set.
			_currentState = State::connected;

			// connect(2)ing on a datagram socket just sets the address to which datagrams
			// are sent by default; the remote remains untouched.
			co_return protocols::fs::Error::none;
		}

		// Like Linux, create the socket that accept() returns now, such that connect() does not wait for accept().
		// Declared outside of the critical section since dropping the handle takes unSocketMutex.
		auto peer = smarter::make_shared<OpenFile>(server->creationOwnership_, nullptr, false, server->socktype_);
		peer->setupWeakFile(peer);
		auto peerFile = peer.get();
		auto peerHandle = File::constructHandle(std::move(peer));

		bool timedOut = false;
		while(true) {
			std::optional<timeval> timeout;
			{
				std::lock_guard lock{unSocketMutex};
				// A concurrent close wins; closed sockets must stay closed.
				if(_currentState == State::closed || listen_)
					co_return protocols::fs::Error::illegalArguments;
				if(_currentState != State::null)
					co_return protocols::fs::Error::alreadyConnected;
				if(server->_currentState == State::closed || !server->listen_)
					co_return protocols::fs::Error::connectionRefused;

				// Like Linux, one more connection than the backlog fits.
				if(server->_acceptQueue.size() <= maxBacklog) {
					peerFile->_sockpath = server->_sockpath;
					peerFile->_nameType = server->_nameType;
					peerFile->_isInherited = true;
					peerFile->_passCreds = server->_passCreds;
					peerFile->_ownerPid = server->_ownerPid;
					peerFile->_ownerUid = server->_ownerUid;
					peerFile->_ownerGid = server->_ownerGid;
					peerFile->_awaitsAccept = true;
					// Only set these on success: they are visible to peers if we are a listening socket.
					_ownerPid = creds.pid;
					_ownerUid = creds.uid;
					_ownerGid = creds.gid;
					connectPair(this, peerFile);

					server->_acceptQueue.push_back(std::move(peerHandle));
					server->_inSeq = ++server->_currentSeq;
					break;
				}

				if(nonBlock_ || timedOut)
					co_return protocols::fs::Error::wouldBlock;
				timeout = sendTimeout_;
			}

			// TODO: This should be interrupted by signals.
			co_await async::race_and_cancel(
				async::lambda([&](async::cancellation_token c) { return raceTimeout(timeout, timedOut, c); }),
				async::lambda([&](async::cancellation_token c) -> async::result<void> {
					co_await server->_waitWhile([&] {
						return server->_acceptQueue.size() > maxBacklog
								&& server->_currentState != State::closed;
					}, c);
				})
			);
		}
		server->_statusBell.raise();
		co_return protocols::fs::Error::none;
	}

	// Waits until cond() (which is evaluated with unSocketMutex held) becomes false.
	// The bell is also raised for other reasons, so a single wake-up is not enough.
	template<typename Cond>
	async::result<void> _waitWhile(Cond cond, async::cancellation_token c) {
		auto locked = [&] {
			std::lock_guard lock{unSocketMutex};
			return cond();
		};
		while(locked()) {
			if(!co_await _statusBell.async_wait_if(locked, c))
				co_return;
		}
	}

	// Whether reads return EOF once the receive queue is empty.
	// Must be called with unSocketMutex held.
	bool _atEof() {
		if(socktype_ == SOCK_DGRAM)
			return false;
		if(_currentState == State::remoteShutDown || (shutdownFlags_ & shutdownRead))
			return true;
		auto rf = remote();
		return rf && (rf->shutdownFlags_ & shutdownWrite);
	}

	// Returns the peer, or null if there is none.
	// Must be called with unSocketMutex held.
	smarter::shared_ptr<OpenFile> remote() {
		auto file = _remote.lock();
		if(!file)
			return nullptr;
		return smarter::static_pointer_cast<OpenFile>(std::move(file));
	}

	smarter::shared_ptr<OpenFile> sharedFromThis() {
		return smarter::static_pointer_cast<OpenFile>(weakFile().lock());
	}

public:

	async::result<protocols::fs::Error> shutdown(int how) override {
		smarter::shared_ptr<OpenFile> rf;
		{
			std::lock_guard lock{unSocketMutex};
			if(_currentState != State::connected && _currentState != State::remoteShutDown)
				co_return protocols::fs::Error::notConnected;

			if(how == SHUT_RD) {
				shutdownFlags_ |= shutdownRead;
			} else if(how == SHUT_WR) {
				shutdownFlags_ |= shutdownWrite;
			} else if(how == SHUT_RDWR) {
				shutdownFlags_ |= shutdownRead | shutdownWrite;
			} else {
				std::println("posix: unexpected how={} for un-socket shutdown", how);
				co_return protocols::fs::Error::illegalArguments;
			}

			// pollWait() reports EPOLLRDHUP from the flags but only waits on the sequence.
			if(shutdownFlags_ & shutdownRead)
				++_currentSeq;
			// Like on Linux, the peer of a connection reads EOF once we stop writing.
			if(how != SHUT_RD && socktype_ != SOCK_DGRAM) {
				rf = remote();
				if(rf)
					rf->_rdhupSeq = ++rf->_currentSeq;
			}
		}

		_statusBell.raise();
		if(rf)
			rf->_statusBell.raise();

		co_return protocols::fs::Error::none;
	}

	helix::BorrowedDescriptor getPassthroughLane() override {
		return _passthrough;
	}

	async::result<void> setFileFlags(int flags) override {
		if(flags & ~O_NONBLOCK) {
			std::cout << std::format("posix: setFileFlags on socket \e[1;34m{}\e[0m called with unknown flags {:x}\n",
					structName(), flags & ~O_NONBLOCK);
			co_return;
		}
		if(flags & O_NONBLOCK)
			nonBlock_ = true;
		else
			nonBlock_ = false;
		co_return;
	}

	async::result<int> getFileFlags() override {
		int flags = O_RDWR;
		if(nonBlock_)
			flags |= O_NONBLOCK;
		co_return flags;
	}

	async::result<frg::expected<protocols::fs::Error>> getSocketOption(Process *process,
			int layer, int number, std::vector<char> &optbuf) override {
		if(layer == SOL_SOCKET && number == SO_PROTOCOL) {
			int protocol = 0;
			memcpy(optbuf.data(), &protocol, std::min(optbuf.size(), sizeof(protocol)));
		} else if(layer == SOL_SOCKET && number == SO_DOMAIN) {
			int domain = AF_UNIX;
			memcpy(optbuf.data(), &domain, std::min(optbuf.size(), sizeof(domain)));
		} else if(layer == SOL_SOCKET && number == SO_PEERCRED) {
			struct ucred creds;

			// man page:
			// "The use of this option is possible only for connected AF_UNIX stream sockets
			// and for AF_UNIX stream and datagram socket pairs created using socketpair(2)."
			{
				std::lock_guard lock{unSocketMutex};
				if(socktype_ != SOCK_DGRAM || socketpair_) {
					creds = _peerCreds;
				} else {
					creds.pid = 0;
					creds.uid = -1;
					creds.gid = -1;
				}
			}

			memcpy(optbuf.data(), &creds, std::min(optbuf.size(), sizeof(creds)));
		} else if(layer == SOL_SOCKET && number == SO_TYPE) {
			int type = socktype_;
			memcpy(optbuf.data(), &type, std::min(optbuf.size(), sizeof(type)));
		} else if(layer == SOL_SOCKET && number == SO_ACCEPTCONN) {
			int listen;
			{
				std::lock_guard lock{unSocketMutex};
				listen = listen_;
			}
			memcpy(optbuf.data(), &listen, std::min(optbuf.size(), sizeof(listen)));
		} else if(layer == SOL_SOCKET && number == SO_PEERPIDFD) {
			pid_t pid;
			{
				std::lock_guard lock{unSocketMutex};
				pid = _peerCreds.pid;
			}
			int result = 0;

			if(!pid) {
				result = -ENODATA;
			} else {
				auto remoteProc = ThreadGroup::findThreadGroup(pid);

				if(remoteProc) {
					auto pidfd = createPidfdFile(remoteProc->weak_from_this(), false);
					if(auto fileContext = process->fileContext(); fileContext)
						result = fileContext->attachFile(pidfd).value_or(-EMFILE);
					else
						result = -ESRCH;
				} else {
					result = -ENODATA;
				}
			}

			memcpy(optbuf.data(), &result, std::min(optbuf.size(), sizeof(result)));
		} else {
			printf("posix un-socket: unhandled getsockopt layer %d number %d\n", layer, number);
			co_return protocols::fs::Error::invalidProtocolOption;
		}

		co_return {};
	}

	async::result<frg::expected<protocols::fs::Error>> setSocketOption(int layer,
			int number, std::vector<char> optbuf) override {
		std::lock_guard lock{unSocketMutex};
		if(layer == SOL_SOCKET && number == SO_PASSCRED) {
			if(optbuf.size() >= sizeof(int))
				_passCreds = *reinterpret_cast<int *>(optbuf.data());
		} else if(layer == SOL_SOCKET && number == SO_TIMESTAMP) {
			if(optbuf.size() != sizeof(int))
				co_return protocols::fs::Error::illegalArguments;

			int val = *reinterpret_cast<int *>(optbuf.data());

			timestamp_ = (val != 0);
		} else if(layer == SOL_SOCKET && number == SO_RCVTIMEO) {
			if(optbuf.size() < sizeof(timeval))
				co_return protocols::fs::Error::illegalArguments;

			receiveTimeout_ = *reinterpret_cast<timeval *>(optbuf.data());

			if(!receiveTimeout_->tv_sec && !receiveTimeout_->tv_usec)
				receiveTimeout_ = std::nullopt;
		} else if(layer == SOL_SOCKET && number == SO_SNDTIMEO) {
			if(optbuf.size() < sizeof(timeval))
				co_return protocols::fs::Error::illegalArguments;

			sendTimeout_ = *reinterpret_cast<timeval *>(optbuf.data());

			if(!sendTimeout_->tv_sec && !sendTimeout_->tv_usec)
				sendTimeout_ = std::nullopt;
		} else {
			std::cout << std::format("un-socket: unknown setsockopt 0x{:x}\n", number);
			co_return protocols::fs::Error::illegalArguments;
		}

		co_return {};
	}

	struct HandleIoctl {
		async::result<std::expected<void, DispatchError>> operator()(
				managarm::fs::GenericIoctlRequest &&req, helix::BorrowedDescriptor conversation,
				bragi::preamble, OpenFile *self) {
			managarm::fs::GenericIoctlReply resp;

			switch(req.command()) {
				case FIONREAD: {
					resp.set_error(managarm::fs::Errors::SUCCESS);

					std::lock_guard lock{unSocketMutex};
					if(self->_currentState != State::connected && self->_currentState != State::remoteShutDown) {
						resp.set_error(managarm::fs::Errors::NOT_CONNECTED);
					} else if(self->_recvQueue.empty()) {
						resp.set_fionread_count(0);
					} else {
						auto packet = &self->_recvQueue.front();
						resp.set_fionread_count(packet->buffer.size() - packet->offset);
					}
					break;
				}
				case SIOCATMARK: {
					// Unix sockets do not support out-of-band data, so we are never at the mark.
					resp.set_error(managarm::fs::Errors::SUCCESS);
					resp.set_result(0);
					break;
				}
				default: {
					if(!isTerminalIoctl(req.command()))
						std::cout << "posix: invalid ioctl 0x"
							<< std::hex << req.command() << std::dec
							<< " for un-socket" << std::endl;

					auto [dismissResult] = co_await helix_ng::exchangeMsgs(
						conversation,
						helix_ng::dismiss()
					);
					FRG_CO_TRY(checkClientIpc(dismissResult.error()));
					co_return {};
				}
			}

			auto ser = resp.SerializeAsString();
			auto [send_resp] = co_await helix_ng::exchangeMsgs(
				conversation,
				helix_ng::sendBuffer(ser.data(), ser.size())
			);
			FRG_CO_TRY(checkClientIpc(send_resp.error()));
			co_return {};
		}
	};

	async::result<void>
	ioctl(Process *, uint32_t, helix_ng::RecvInlineResult msg, helix::UniqueLane conversation) override {
		(void)co_await dispatchRequest<
			managarm::fs::GenericIoctlRequest
		>(conversation, std::move(msg), HandleIoctl{}, this);
	}

private:
	// Must be called with unSocketMutex held.
	static size_t getNameFor(NameType nameType, const std::string &sockpath, void *addrPtr, size_t maxAddrLength) {
		sockaddr_un sa;
		size_t outSize = offsetof(sockaddr_un, sun_path) + sockpath.size() + 1;

		memset(&sa, 0, sizeof(struct sockaddr_un));
		sa.sun_family = AF_UNIX;

		switch (nameType) {
			case NameType::unnamed:
				outSize = sizeof(sa_family_t);
				break;
			case NameType::abstract:
				sa.sun_path[0] = '\0';
				memcpy(sa.sun_path + 1, sockpath.data(),
						std::min(sizeof(sa.sun_path) - 1, sockpath.size()));
				break;
			case NameType::path:
				strncpy(sa.sun_path, sockpath.data(), sizeof(sa.sun_path));
				break;
		}

		auto destSize = std::min(sizeof(sockaddr_un), maxAddrLength);
		memcpy(addrPtr, &sa, destSize);

		return outSize;
	}

public:
	async::result<frg::expected<protocols::fs::Error, size_t>>
	peername(void *addrPtr, size_t maxAddrLength) override {
		std::lock_guard lock{unSocketMutex};
		if (_currentState == State::remoteShutDown)
			co_return getNameFor(_closedPeerNameType, _closedPeerSockpath, addrPtr, maxAddrLength);
		if (_currentState != State::connected) {
			co_return protocols::fs::Error::notConnected;
		}

		auto rf = remote();
		if (!rf)
			co_return protocols::fs::Error::notConnected;
		co_return getNameFor(rf->_nameType, rf->_sockpath, addrPtr, maxAddrLength);
	}

	async::result<frg::expected<protocols::fs::Error, size_t>> sockname(void *addrPtr, size_t maxAddrLength) override {
		std::lock_guard lock{unSocketMutex};
		co_return getNameFor(_nameType, _sockpath, addrPtr, maxAddrLength);
	}

private:
	helix::UniqueLane _passthrough;
	async::cancellation_event _cancelServe;

	// Protected by unSocketMutex.
	State _currentState;

	// Status management for poll().
	// The bell is raised after releasing unSocketMutex.
	async::recurring_event _statusBell;
	// Protected by unSocketMutex.
	uint64_t _currentSeq;
	// Protected by unSocketMutex.
	uint64_t _hupSeq = 0;
	// Sequence number of the peer's shutdown(SHUT_WR). Protected by unSocketMutex.
	uint64_t _rdhupSeq = 0;
	// Protected by unSocketMutex.
	uint64_t _inSeq;

	// Sockets that are already connected and that accept() returns.
	// Protected by unSocketMutex.
	std::deque<smarter::shared_ptr<File, FileHandle>> _acceptQueue;

	// Whether we are in the _acceptQueue of another socket.
	// Protected by unSocketMutex.
	bool _awaitsAccept = false;

	// The actual receive queue of the socket.
	// Protected by unSocketMutex.
	std::deque<Packet> _recvQueue;

	// Protected by unSocketMutex.
	int _ownerPid;
	// Protected by unSocketMutex.
	int _ownerUid;
	// Protected by unSocketMutex.
	int _ownerGid;

	// Credentials of the peer at the time of connect().
	// Protected by unSocketMutex.
	struct ucred _peerCreds{.pid = 0, .uid = static_cast<uid_t>(-1), .gid = static_cast<gid_t>(-1)};

	// Name of the peer if it is already closed.
	// Protected by unSocketMutex.
	NameType _closedPeerNameType = NameType::unnamed;
	// Protected by unSocketMutex.
	std::string _closedPeerSockpath;

	// For connected sockets, this is the socket we are connected to.
	// Protected by unSocketMutex.
	smarter::weak_ptr<File> _remote;

	// Socket options.
	// Protected by unSocketMutex.
	bool _passCreds;
	// Protected by unSocketMutex.
	bool timestamp_ = false;
	std::atomic<bool> nonBlock_;

	// Protected by unSocketMutex.
	std::string _sockpath;

	// Protected by unSocketMutex.
	std::shared_ptr<MountView> _bindMount;

	// Node that we are bound to, keeps our globalBindMap key alive.
	// Protected by unSocketMutex.
	smarter::shared_ptr<FsNode> _bindNode;

	// Protected by unSocketMutex.
	NameType _nameType;

	// Protected by unSocketMutex.
	bool _isInherited;

	// Immutable.
	CreationOwnership creationOwnership_;

	// Immutable.
	int32_t socktype_;

	// Immutable.
	bool socketpair_;

	// Protected by unSocketMutex.
	bool listen_;

	// Protected by unSocketMutex.
	std::optional<timeval> receiveTimeout_;
	// Protected by unSocketMutex.
	std::optional<timeval> sendTimeout_;

	// Protected by unSocketMutex.
	int shutdownFlags_ = 0;
};

std::expected<smarter::shared_ptr<File, FileHandle>, Error>
createSocketFile(Process *process, bool nonBlock, int32_t socktype) {
	if(std::ranges::find(supportedSocketTypes, socktype) == std::end(supportedSocketTypes)) [[unlikely]]
		return std::unexpected{Error::unsupportedSocketType};

	auto file = smarter::make_shared<OpenFile>(creationOwnership(process), nullptr, nonBlock, socktype);
	file->setupWeakFile(file);
	OpenFile::serve(file);
	return File::constructHandle(std::move(file));
}

std::array<smarter::shared_ptr<File, FileHandle>, 2> createSocketPair(Process *process, bool nonBlock, int32_t socktype) {
	auto owner = creationOwnership(process);
	auto file0 = smarter::make_shared<OpenFile>(owner, process, nonBlock, socktype, true);
	auto file1 = smarter::make_shared<OpenFile>(owner, process, nonBlock, socktype, true);
	file0->setupWeakFile(file0);
	file1->setupWeakFile(file1);
	OpenFile::serve(file0);
	OpenFile::serve(file1);
	{
		std::lock_guard lock{unSocketMutex};
		OpenFile::connectPair(file0.get(), file1.get());
	}
	return {File::constructHandle(std::move(file0)), File::constructHandle(std::move(file1))};
}

} // namespace un_socket

