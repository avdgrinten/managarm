#include <algorithm>
#include <async/mutex.hpp>
#include <atomic>
#include <bragi/helpers-all.hpp>
#include <bragi/helpers-frigg.hpp>
#include <frg/span.hpp>
#include <frg/string.hpp>
#include <fs.frigg_bragi.hpp>
#include <posix.frigg_bragi.hpp>
#include <thor-internal/coroutine.hpp>
#include <thor-internal/debug.hpp>
#include <thor-internal/fiber.hpp>
#include <thor-internal/gdbserver.hpp>
#include <thor-internal/load-balancing.hpp>
#include <thor-internal/module.hpp>
#include <thor-internal/random.hpp>
#include <thor-internal/servers.hpp>
#include <thor-internal/stream.hpp>
#include <protocols/posix/data.hpp>
#include <protocols/posix/supercalls.hpp>
#include <protocols/svrctl/supercalls.hpp>

#define __MLIBC_ABI_ONLY
#include <fcntl.h>
#include <sys/mman.h>
#undef __MLIBC_ABI_ONLY

namespace thor {

extern frg::manual_box<smarter::shared_ptr<Stream, LanePolicy>> mbusClient;

coroutine<bool> createMfsFile(frg::string_view path, const void *buffer, size_t size,
		MfsRegular **out);

static MfsRegular *urandomNode = nullptr;

// Tails of POSIX requests carry paths of up to PATH_MAX bytes, plus the tail's framing.
constexpr size_t maxPosixTailSize = 2 * kPageSize;

// Number of slots in the file table that is shared with emulated POSIX processes.
constexpr size_t fileTableSlots = 1024;
constexpr size_t fileTableBytes =
    frg::align_up(fileTableSlots * sizeof(::posix::FdSlot), kPageSize);

coroutine<void> runService(
	managarm::svrctl::Description<KernelAlloc> desc,
	smarter::shared_ptr<Stream, LanePolicy> controlLane,
	smarter::shared_ptr<Hierarchy> hierarchy,
	smarter::shared_ptr<Universe, AttachableHandle> universe,
	smarter::shared_ptr<Thread, ActiveHandle> thread
);

struct OpenFile {
	OpenFile()
	: isTerminal{false} { };

	bool isTerminal;
	// Number of fds that refer to this file. Once it drops to zero, clientLane is dropped,
	// such that the file's request loop sees endOfLane and destructs the file.
	size_t numFds = 0;
	smarter::shared_ptr<Stream, LanePolicy> clientLane;
	// The initrd node that backs this file, if any.
	MfsNode *mfsNode = nullptr;
};

struct StdioFile : OpenFile {
	StdioFile() {
		isTerminal = true;
	}
};

namespace stdio {
	// Longer lines are split.
	constexpr size_t maxStdioLineSize = 1024;

	coroutine<void> runStdioRequests(StdioFile *file, smarter::shared_ptr<Stream, LanePolicy> lane) {
		frg::string<KernelAlloc> lineBuffer{*kernelAlloc};

		while(true) {
			auto [acceptError, conversation] = co_await accept(lane);
			if(acceptError == Error::endOfLane)
				break;
			if(acceptError != Error::success) {
				infoLogger() << "thor: Could not accept stdio lane" << frg::endlog;
				co_return;
			}
			auto [reqError, reqBuffer] = co_await recvBuffer(conversation, maxBragiHeadSize);
			if(reqError != Error::success) {
				infoLogger() << "thor: Could not receive stdio request" << frg::endlog;
				co_return;
			}

			auto preamble = bragi::read_preamble(reqBuffer);
			if (preamble.error()) {
				infoLogger() << "thor: failed to decode preamble" << frg::endlog;
				co_return;
			}

			if(preamble.id() == managarm::fs::WriteRequest<KernelAlloc>::message_id) {
				auto [credsError, credentials] = co_await extractCredentials(conversation);
				if(credsError != Error::success) {
					infoLogger() << "thor: Could not receive stdio credentials"
							<< frg::endlog;
					co_return;
				}
				// TODO: Bound this once clients split large writes; mlibc treats failed writes as fatal.
				auto [dataError, dataBuffer] = co_await recvBuffer(conversation, SIZE_MAX);
				if(dataError != Error::success) {
					infoLogger() << "thor: Could not receive stdio data" << frg::endlog;
					co_return;
				}

				for(size_t i = 0; i < dataBuffer.size(); i++) {
					auto c = reinterpret_cast<char *>(dataBuffer.data())[i];
					if(c == '\n') {
						infoLogger() << lineBuffer << frg::endlog;
						lineBuffer.resize(0);
					}else{
						lineBuffer += c;
						if(lineBuffer.size() >= maxStdioLineSize) {
							infoLogger() << lineBuffer << frg::endlog;
							lineBuffer.resize(0);
						}
					}
				}

				managarm::fs::SvrResponse<KernelAlloc> resp(*kernelAlloc);
				resp.set_error(managarm::fs::Errors::SUCCESS);
				resp.set_size(dataBuffer.size());

				frg::string<KernelAlloc> ser(*kernelAlloc);
				resp.SerializeToString(&ser);
				frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
				memcpy(respBuffer.data(), ser.data(), ser.size());
				auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
				// TODO: improve error handling here.
				assert(respError == Error::success);
			}else if(preamble.id() == managarm::fs::CntRequest<KernelAlloc>::message_id) {
				managarm::fs::CntRequest<KernelAlloc> req(*kernelAlloc);
				req.ParseFromArray(reqBuffer.data(), reqBuffer.size());

				if(req.req_type() == managarm::fs::CntReqType::SEEK_REL) {
					managarm::fs::SvrResponse<KernelAlloc> resp(*kernelAlloc);
					resp.set_error(managarm::fs::Errors::SEEK_ON_PIPE);

					frg::string<KernelAlloc> ser(*kernelAlloc);
					resp.SerializeToString(&ser);
					frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
					memcpy(respBuffer.data(), ser.data(), ser.size());
					auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
					// TODO: improve error handling here.
					assert(respError == Error::success);
				}else{
					urgentLogger() << "thor: Illegal request type " << (int32_t)req.req_type()
							<< " for kernel provided stdio file" << frg::endlog;

					auto dismissError = co_await dismiss(conversation);
					// TODO: improve error handling here.
					assert(dismissError == Error::success);
				}
			}else{
				urgentLogger() << "thor: Illegal request ID " << preamble.id()
						<< " for kernel provided stdio file" << frg::endlog;

				auto dismissError = co_await dismiss(conversation);
				// TODO: improve error handling here.
				assert(dismissError == Error::success);
			}
		}

		frg::destruct(*kernelAlloc, file);
	}

} // namespace stdio

namespace initrd {
	// Reads return at most this many bytes; clients handle short reads.
	constexpr size_t maxReadSize = 32 * 1024;

	struct OpenRegular : OpenFile {
		OpenRegular(MfsRegular *module)
		: module(module), offset(0) {
			mfsNode = module;
		}

		MfsRegular *module;
		size_t offset;
	};

	struct OpenDirectory : OpenFile {
		OpenDirectory(MfsDirectory *node)
		: node{node}, index(0) {
			mfsNode = node;
		}

		MfsDirectory *node;
		size_t index;
	};

	// ----------------------------------------------------
	// initrd file handling.
	// ----------------------------------------------------

	coroutine<void> runRegularRequests(OpenRegular *file, smarter::shared_ptr<Stream, LanePolicy> lane) {
		while(true) {
			auto [acceptError, conversation] = co_await accept(lane);
			if(acceptError == Error::endOfLane)
				break;
			if(acceptError != Error::success) {
				infoLogger() << "thor: Could not accept regular lane" << frg::endlog;
				co_return;
			}
			auto [reqError, reqBuffer] = co_await recvBuffer(conversation, maxBragiHeadSize);
			if(reqError != Error::success) {
				infoLogger() << "thor: Could not receive regular request" << frg::endlog;
				co_return;
			}

			auto preamble = bragi::read_preamble(reqBuffer);
			if(preamble.error()) {
				infoLogger() << "thor: failed to decode preamble" << frg::endlog;
				co_return;
			}

			if(preamble.id() == managarm::fs::ReadRequest<KernelAlloc>::message_id) {
				auto req = bragi::parse_head_only<managarm::fs::ReadRequest>(
						reqBuffer, *kernelAlloc);
				if(!req) {
					infoLogger() << "thor: Could not parse regular request" << frg::endlog;
					co_return;
				}

				auto [credsError, credentials] = co_await extractCredentials(conversation);
				if(credsError != Error::success) {
					infoLogger() << "thor: Could not receive stdio credentials"
							<< frg::endlog;
					co_return;
				}

				frg::unique_memory<KernelAlloc> dataBuffer{*kernelAlloc,
						frg::min(frg::min(req->size(), maxReadSize), file->offset < file->module->size()
							? file->module->size() - file->offset : size_t{0})};
				auto copyOutcome = co_await file->module->getMemory()->copyFrom(file->offset,
					dataBuffer.data(), dataBuffer.size(), fetchNone, {});
				assert(copyOutcome);
				file->offset += dataBuffer.size();

				managarm::fs::SvrResponse<KernelAlloc> resp(*kernelAlloc);
				resp.set_error(managarm::fs::Errors::SUCCESS);

				frg::string<KernelAlloc> ser(*kernelAlloc);
				resp.SerializeToString(&ser);
				frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
				memcpy(respBuffer.data(), ser.data(), ser.size());
				auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
				// TODO: improve error handling here.
				assert(respError == Error::success);

				auto dataError = co_await sendBuffer(conversation, std::move(dataBuffer));
				// TODO: improve error handling here.
				assert(dataError == Error::success);
			}else if(preamble.id() == managarm::fs::CntRequest<KernelAlloc>::message_id) {
				managarm::fs::CntRequest<KernelAlloc> req(*kernelAlloc);
				req.ParseFromArray(reqBuffer.data(), reqBuffer.size());

				if(req.req_type() == managarm::fs::CntReqType::SEEK_ABS) {
					file->offset = req.rel_offset();

					managarm::fs::SvrResponse<KernelAlloc> resp(*kernelAlloc);
					resp.set_error(managarm::fs::Errors::SUCCESS);

					frg::string<KernelAlloc> ser(*kernelAlloc);
					resp.SerializeToString(&ser);
					frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
					memcpy(respBuffer.data(), ser.data(), ser.size());
					auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
					// TODO: improve error handling here.
					assert(respError == Error::success);
				}else if(req.req_type() == managarm::fs::CntReqType::MMAP) {
					managarm::fs::SvrResponse<KernelAlloc> resp(*kernelAlloc);
					resp.set_error(managarm::fs::Errors::SUCCESS);

					frg::string<KernelAlloc> ser(*kernelAlloc);
					resp.SerializeToString(&ser);
					frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
					memcpy(respBuffer.data(), ser.data(), ser.size());
					auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
					// TODO: improve error handling here.
					assert(respError == Error::success);

					auto memoryError = co_await pushDescriptor(conversation,
						AnyDescriptor::make<DescriptorType::memoryView>(
							file->module->getMemory(), kHelRightRead | kHelRightAssign | kHelRightProvision | kHelRightPin | kHelRightFence
						)
					);
					// TODO: improve error handling here.
					assert(memoryError == Error::success);
				}else{
					urgentLogger() << "thor: Illegal request type " << (int32_t)req.req_type()
							<< " for kernel provided regular file" << frg::endlog;

					auto dismissError = co_await dismiss(conversation);
					// TODO: improve error handling here.
					assert(dismissError == Error::success);
				}
			}else{
				urgentLogger() << "thor: Illegal request ID " << preamble.id()
						<< " for kernel provided regular file" << frg::endlog;

				auto dismissError = co_await dismiss(conversation);
				// TODO: improve error handling here.
				assert(dismissError == Error::success);
			}

		}

		frg::destruct(*kernelAlloc, file);
	}

	coroutine<void> runDirectoryRequests(OpenDirectory *file, smarter::shared_ptr<Stream, LanePolicy> lane) {
		while(true) {
			auto [acceptError, conversation] = co_await accept(lane);
			if(acceptError == Error::endOfLane)
				break;
			if(acceptError != Error::success) {
				infoLogger() << "thor: Could not accept directory lane" << frg::endlog;
				co_return;
			}
			auto [reqError, reqBuffer] = co_await recvBuffer(conversation, maxBragiHeadSize);
			if(reqError != Error::success) {
				infoLogger() << "thor: Could not receive directory request" << frg::endlog;
				co_return;
			}

			auto preamble = bragi::read_preamble(reqBuffer);
			if(preamble.error()) {
				infoLogger() << "thor: Could not decode directory request preamble" << frg::endlog;
				co_return;
			}

			if(preamble.id() == managarm::fs::ReadEntriesRequest<KernelAlloc>::message_id) {
				if(file->index < file->node->numEntries()) {
					auto entry = file->node->getEntry(file->index);

					managarm::fs::ReadEntriesResponse<KernelAlloc> resp(*kernelAlloc);
					resp.set_error(managarm::fs::Errors::SUCCESS);
					resp.set_path(entry.name);
					if(entry.node->type == MfsType::directory) {
						resp.set_file_type(managarm::fs::FileType::DIRECTORY);
					}else{
						assert(entry.node->type == MfsType::regular);
						resp.set_file_type(managarm::fs::FileType::REGULAR);
					}

					file->index++;

					frg::unique_memory<KernelAlloc> respHeadBuffer{*kernelAlloc,
						resp.head_size};
					frg::unique_memory<KernelAlloc> respTailBuffer{*kernelAlloc,
						resp.size_of_tail()};

					bragi::write_head_tail(resp, respHeadBuffer, respTailBuffer);

					auto respHeadError = co_await sendBuffer(conversation, std::move(respHeadBuffer));
					if (respHeadError != Error::success) {
						infoLogger() << "thor: Could not send ReadEntriesResponse head" << frg::endlog;
						co_return;
					}

					auto respTailError = co_await sendBuffer(conversation, std::move(respTailBuffer));
					if (respTailError != Error::success) {
						infoLogger() << "thor: Could not send ReadEntriesResponse tail" << frg::endlog;
						co_return;
					}
				}else{
					managarm::fs::ReadEntriesResponse<KernelAlloc> resp(*kernelAlloc);
					resp.set_error(managarm::fs::Errors::END_OF_FILE);

					frg::unique_memory<KernelAlloc> respHeadBuffer{*kernelAlloc,
						resp.head_size};
					frg::unique_memory<KernelAlloc> respTailBuffer{*kernelAlloc,
						resp.size_of_tail()};

					bragi::write_head_tail(resp, respHeadBuffer, respTailBuffer);

					auto respHeadError = co_await sendBuffer(conversation, std::move(respHeadBuffer));
					if (respHeadError != Error::success) {
						infoLogger() << "thor: Could not send ReadEntriesResponse head" << frg::endlog;
						co_return;
					}

					auto respTailError = co_await sendBuffer(conversation, std::move(respTailBuffer));
					if (respTailError != Error::success) {
						infoLogger() << "thor: Could not send ReadEntriesResponse tail" << frg::endlog;
						co_return;
					}
				}
			}else{
				urgentLogger() << "thor: Illegal request with message ID " << preamble.id()
						<< " for kernel provided directory file" << frg::endlog;

				auto dismissError = co_await dismiss(conversation);
				// TODO: improve error handling here.
				assert(dismissError == Error::success);
			}
		}

		frg::destruct(*kernelAlloc, file);
	}
} // namepace initrd

namespace urandom {
	struct OpenUrandom : OpenFile { };

	coroutine<void> runUrandomRequests(OpenUrandom *file, smarter::shared_ptr<Stream, LanePolicy> lane) {
		while(true) {
			auto [acceptError, conversation] = co_await accept(lane);
			if(acceptError == Error::endOfLane)
				break;
			if(acceptError != Error::success) {
				infoLogger() << "thor: Could not accept urandom lane" << frg::endlog;
				co_return;
			}
			auto [reqError, reqBuffer] = co_await recvBuffer(conversation, maxBragiHeadSize);
			if(reqError != Error::success) {
				infoLogger() << "thor: Could not receive urandom request" << frg::endlog;
				co_return;
			}

			auto preamble = bragi::read_preamble(reqBuffer);
			if(preamble.error()) {
				infoLogger() << "thor: failed to decode preamble" << frg::endlog;
				co_return;
			}

			if(preamble.id() == managarm::fs::ReadRequest<KernelAlloc>::message_id) {
				auto req = bragi::parse_head_only<managarm::fs::ReadRequest>(
						reqBuffer, *kernelAlloc);
				if(!req) {
					infoLogger() << "thor: Could not parse urandom request" << frg::endlog;
					co_return;
				}

				auto [credsError, credentials] = co_await extractCredentials(conversation);
				if(credsError != Error::success) {
					infoLogger() << "thor: Could not receive urandom credentials"
							<< frg::endlog;
					co_return;
				}

				// Short reads are legal; this bounds the allocation and is always filled completely.
				frg::unique_memory<KernelAlloc> dataBuffer{*kernelAlloc,
						frg::min(req->size(), size_t{4096})};
				generateRandomBytes(dataBuffer.data(), dataBuffer.size());

				managarm::fs::SvrResponse<KernelAlloc> resp(*kernelAlloc);
				resp.set_error(managarm::fs::Errors::SUCCESS);

				frg::string<KernelAlloc> ser(*kernelAlloc);
				resp.SerializeToString(&ser);
				frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
				memcpy(respBuffer.data(), ser.data(), ser.size());
				auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
				// TODO: improve error handling here.
				assert(respError == Error::success);

				auto dataError = co_await sendBuffer(conversation, std::move(dataBuffer));
				// TODO: improve error handling here.
				assert(dataError == Error::success);
			}else{
				urgentLogger() << "thor: Illegal request ID " << preamble.id()
						<< " for kernel provided urandom file" << frg::endlog;

				auto dismissError = co_await dismiss(conversation);
				// TODO: improve error handling here.
				assert(dismissError == Error::success);
			}
		}

		frg::destruct(*kernelAlloc, file);
	}
} // namespace urandom

namespace posix {
	struct ThreadInfo {
		smarter::shared_ptr<Thread, ActiveHandle> thread;
		uint64_t tid;
		Handle posixHandle;
	};

	// ----------------------------------------------------
	// POSIX server.
	// ----------------------------------------------------

	struct Process {
		Process(frg::string<KernelAlloc> name)
		: _name{std::move(name)}, openFiles(*kernelAlloc) {
			auto memoryOutcome = AllocatedMemory::create(rootHierarchy(), fileTableBytes);
			if(!memoryOutcome)
				panicLogger() << "thor: Failed to create memory" << frg::endlog;
			fileTableMemory = std::move(*memoryOutcome);
		}

		coroutine<void> setupAddressSpace(smarter::shared_ptr<Thread, ActiveHandle> thread) {
			auto viewOutcome = MemorySlice::create(fileTableMemory, 0, fileTableBytes);
			if(!viewOutcome)
				panicLogger() << "thor: Failed to create memory slice" << frg::endlog;
			auto view = std::move(*viewOutcome);
			auto result = co_await thread->getAddressSpace()->map(std::move(view),
					0, 0, fileTableBytes,
					AddressSpace::kMapPreferTop | AddressSpace::kMapProtRead);
			assert(result);
			clientFileTable = result.value();
		}

		coroutine<void> runPosixRequests(ThreadInfo info, smarter::shared_ptr<Stream, LanePolicy> posixLane);
		coroutine<void> runObserveLoop(ThreadInfo info);

		frg::string_view name() {
			return _name;
		}

		ThreadInfo &attachThread(smarter::shared_ptr<Thread, ActiveHandle> thread) {
			auto posixStreamOutcome = createStream();
			if(!posixStreamOutcome)
				panicLogger() << "thor: Failed to create stream" << frg::endlog;
			auto posixStream = std::move(*posixStreamOutcome);
			auto posixHandleOutcome = thread->getUniverse()->attachDescriptor(
					AnyDescriptor::make<DescriptorType::lane>(std::move(posixStream.get<1>()), kHelRightInvoke));
			if(!posixHandleOutcome)
				panicLogger() << "thor: Failed to attach POSIX lane" << frg::endlog;
			Handle posixHandle = *posixHandleOutcome;

			ThreadInfo info {
				.thread = thread,
				.tid = nextTid_++,
				.posixHandle = posixHandle,
			};

			spawnOnWorkQueue(*kernelAlloc, WorkQueue::generalQueue().lock(),
				runPosixRequests(info, std::move(posixStream.get<0>())));
			spawnOnWorkQueue(*kernelAlloc, WorkQueue::generalQueue().lock(),
				runObserveLoop(info));

			return _thread.push_back(std::move(info));
		}

		void attachControl(smarter::shared_ptr<Thread, ActiveHandle> thread, smarter::shared_ptr<Stream, LanePolicy> lane) {
			auto handleOutcome = thread->getUniverse()->attachDescriptor(
					AnyDescriptor::make<DescriptorType::lane>(lane, kHelRightInvoke));
			if(!handleOutcome)
				panicLogger() << "thor: Failed to attach control lane" << frg::endlog;
			controlHandle = *handleOutcome;
		}

		void attachHierarchy(smarter::shared_ptr<Thread, ActiveHandle> thread,
				smarter::shared_ptr<Hierarchy> hierarchy) {
			this->hierarchy = hierarchy;
			auto handleOutcome = thread->getUniverse()->attachDescriptor(
				AnyDescriptor::make<DescriptorType::hierarchy>(
					std::move(hierarchy), kHelRightDerive | kHelRightProvision
				)
			);
			if(!handleOutcome)
				panicLogger() << "thor: Failed to attach hierarchy" << frg::endlog;
			hierarchyHandle = *handleOutcome;
		}

		void attachMbus(smarter::shared_ptr<Thread, ActiveHandle> thread) {
			auto handleOutcome = thread->getUniverse()->attachDescriptor(
					AnyDescriptor::make<DescriptorType::lane>(*mbusClient, kHelRightInvoke));
			if(!handleOutcome)
				panicLogger() << "thor: Failed to attach mbus lane" << frg::endlog;
			mbusHandle = *handleOutcome;
		}

		// Updates a slot of the client's file table and returns the handle that was stored before.
		// Clients read slots locklessly; the seqlock (odd while updating) keeps them consistent.
		// Must be called with fileTableMutex held.
		coroutine<Handle> writeFileSlot(int fd, Handle handle, uint64_t fdPersonality) {
			auto offset = sizeof(::posix::FdSlot) * fd;

			::posix::FdSlot slot;
			auto readOutcome = co_await fileTableMemory->copyFrom(offset,
					&slot, sizeof(slot), fetchNone, {});
			assert(readOutcome);
			auto replaced = slot.handle;
			auto seq = slot.sequence;

			uint64_t oddSeq = seq + 1;
			auto beginOutcome = co_await fileTableMemory->copyTo(
					offset + offsetof(::posix::FdSlot, sequence),
					&oddSeq, sizeof(oddSeq), fetchNone, {});
			assert(beginOutcome);
			std::atomic_thread_fence(std::memory_order_release);

			slot.handle = handle;
			slot.fdPersonality = fdPersonality;
			slot.reserved = 0;
			auto dataOutcome = co_await fileTableMemory->copyTo(
					offset + offsetof(::posix::FdSlot, handle),
					&slot.handle, sizeof(slot) - offsetof(::posix::FdSlot, handle),
					fetchNone, {});
			assert(dataOutcome);
			std::atomic_thread_fence(std::memory_order_release);

			uint64_t evenSeq = seq + 2;
			auto endOutcome = co_await fileTableMemory->copyTo(
					offset + offsetof(::posix::FdSlot, sequence),
					&evenSeq, sizeof(evenSeq), fetchNone, {});
			assert(endOutcome);

			co_return replaced;
		}

		// Returns the file that fd refers to, or nullptr if fd is not open.
		// Must be called with fileTableMutex held; the file may be destructed once it is released.
		OpenFile *lookupFile(int fd) {
			if(fd < 0 || static_cast<size_t>(fd) >= openFiles.size())
				return nullptr;
			return openFiles[fd];
		}

		coroutine<int> attachFile(smarter::shared_ptr<Thread, ActiveHandle> thread, OpenFile *file) {
			auto handleOutcome = thread->getUniverse()->attachDescriptor(
					AnyDescriptor::make<DescriptorType::lane>(file->clientLane, kHelRightInvoke));
			if(!handleOutcome)
				panicLogger() << "thor: Failed to attach file lane" << frg::endlog;
			Handle handle = *handleOutcome;

			co_await fileTableMutex.async_lock();
			frg::unique_lock lock{frg::adopt_lock, fileTableMutex};

			int fd = std::ranges::distance(openFiles.begin(),
					std::ranges::find(openFiles, nullptr));
			if(static_cast<size_t>(fd) >= fileTableSlots)
				panicLogger() << "thor: File table of " << _name
						<< " is full (" << fileTableSlots << " slots)" << frg::endlog;
			if(fd == (int)openFiles.size())
				openFiles.push(file);
			else
				openFiles[fd] = file;
			file->numFds++;

			co_await writeFileSlot(fd, handle, ::posix::fdPersonalityDefault);
			co_return fd;
		}

		// Returns false if fd is not open.
		coroutine<bool> closeFile(smarter::shared_ptr<Thread, ActiveHandle> thread, int fd) {
			smarter::shared_ptr<Stream, LanePolicy> lane;
			frg::optional<AnyDescriptor> descriptor;
			{
				co_await fileTableMutex.async_lock();
				frg::unique_lock lock{frg::adopt_lock, fileTableMutex};

				auto file = lookupFile(fd);
				if(!file)
					co_return false;

				auto handle = co_await writeFileSlot(fd, kHelNullHandle, 0);
				openFiles[fd] = nullptr;
				descriptor = thread->getUniverse()->detachDescriptor(handle);

				assert(file->numFds);
				if(!--file->numFds)
					lane = std::move(file->clientLane);
			}
			// Dropping the last reference to the client lane ends the file's request loop,
			// which then destructs the file. Hence, the file must not be accessed after this.
			descriptor = frg::null_opt;
			lane = nullptr;
			co_return true;
		}

		frg::string<KernelAlloc> _name;
		frg::vector<ThreadInfo, KernelAlloc> _thread{*kernelAlloc};

		uint64_t nextTid_ = 1;

		smarter::shared_ptr<Hierarchy> hierarchy;
		Handle hardwareAccessHandle{kHelNullHandle};
		Handle mbusHandle;
		Handle controlHandle;
		Handle hierarchyHandle;
		// Keeps the universe of the threads open.
		smarter::shared_ptr<Universe, AttachableHandle> universe;
		// Protects openFiles and the contents of fileTableMemory.
		async::mutex fileTableMutex;
		frg::vector<OpenFile *, KernelAlloc> openFiles;
		smarter::shared_ptr<AllocatedMemory> fileTableMemory;
		VirtualAddr clientFileTable;
	};

	coroutine<void> Process::runPosixRequests(ThreadInfo info, smarter::shared_ptr<Stream, LanePolicy> posixLane) {
		while(true) {
			auto [acceptError, conversation] = co_await accept(posixLane);
			if(acceptError != Error::success) {
				infoLogger() << "thor: Could not accept POSIX lane" << frg::endlog;
				co_return;
			}
			auto [reqError, reqBuffer] = co_await recvBuffer(conversation, maxBragiHeadSize);
			if(reqError != Error::success) {
				infoLogger() << "thor: Could not receive POSIX request" << frg::endlog;
				co_return;
			}

			auto preamble = bragi::read_preamble(reqBuffer);
			assert(!preamble.error());

			if(preamble.id() == bragi::message_id<managarm::posix::SigactionRequest>) {
				auto req = bragi::parse_head_only<managarm::posix::SigactionRequest>(
					reqBuffer, *kernelAlloc
				);
				if (!req) {
					infoLogger() << "thor: Could not parse POSIX request" << frg::endlog;
					co_return;
				}

				managarm::posix::SigactionResponse<KernelAlloc> resp(*kernelAlloc);
				resp.set_error(managarm::posix::Errors::ILLEGAL_REQUEST);

				frg::string<KernelAlloc> ser(*kernelAlloc);
				resp.SerializeToString(&ser);
				frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
				memcpy(respBuffer.data(), ser.data(), ser.size());
				auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
				// TODO: improve error handling here.
				assert(respError == Error::success);
			}else if(preamble.id() == bragi::message_id<managarm::posix::VmProtectRequest>) {
				auto req = bragi::parse_head_only<managarm::posix::VmProtectRequest>(
						reqBuffer, *kernelAlloc);
				if(!req) {
					infoLogger() << "thor: Could not parse POSIX request" << frg::endlog;
					co_return;
				}

				if(req->mode() & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) {
					managarm::posix::VmProtectResponse<KernelAlloc> resp(*kernelAlloc);
					resp.set_error(managarm::posix::Errors::ILLEGAL_ARGUMENTS);

					frg::string<KernelAlloc> ser(*kernelAlloc);
					resp.SerializeToString(&ser);
					frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
					memcpy(respBuffer.data(), ser.data(), ser.size());
					auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
					// TODO: improve error handling here.
					assert(respError == Error::success);
					continue;
				}

				uint32_t native_flags = 0;
				if(req->mode() & PROT_READ)
					native_flags |= VirtualizedPageSpace::kMapProtRead;
				if(req->mode() & PROT_WRITE)
					native_flags |= VirtualizedPageSpace::kMapProtWrite;
				if(req->mode() & PROT_EXEC)
					native_flags |= VirtualizedPageSpace::kMapProtExecute;

				// Like mprotect(), round the size up to whole pages.
				size_t alignedSize = (req->size() + (kPageSize - 1)) & ~(kPageSize - 1);

				auto space = info.thread->getAddressSpace();
				auto result = co_await space->protect(
					req->address(), alignedSize, native_flags);

				managarm::posix::VmProtectResponse<KernelAlloc> resp(*kernelAlloc);
				if(!result) {
					assert(result.error() == Error::illegalArgs);
					resp.set_error(managarm::posix::Errors::ILLEGAL_ARGUMENTS);
				}else{
					resp.set_error(managarm::posix::Errors::SUCCESS);
				}

				frg::string<KernelAlloc> ser(*kernelAlloc);
				resp.SerializeToString(&ser);
				frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
				memcpy(respBuffer.data(), ser.data(), ser.size());
				auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
				// TODO: improve error handling here.
				assert(respError == Error::success);
			}else if(preamble.id() == bragi::message_id<managarm::posix::OpenAtRequest>) {
				auto [tailError, tailBuffer] = co_await recvBuffer(conversation, maxPosixTailSize);
				if(tailError != Error::success) {
					infoLogger() << "thor: Could not receive POSIX tail" << frg::endlog;
					co_return;
				}

				auto req = bragi::parse_head_tail<managarm::posix::OpenAtRequest>(
						reqBuffer, tailBuffer, *kernelAlloc);
				if(!req) {
					infoLogger() << "thor: Could not parse POSIX request" << frg::endlog;
					co_return;
				}
				if(req->fd() != -100) {
					infoLogger() << "thor: OpenAt does not support dirfds" << frg::endlog;
					co_return;
				}

				auto module = resolveModule(req->path());
				if(!module) {
					managarm::posix::OpenAtResponse<KernelAlloc> resp(*kernelAlloc);
					resp.set_error(managarm::posix::Errors::FILE_NOT_FOUND);

					frg::string<KernelAlloc> ser(*kernelAlloc);
					resp.SerializeToString(&ser);
					frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
					memcpy(respBuffer.data(), ser.data(), ser.size());
					auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
					// TODO: improve error handling here.
					assert(respError == Error::success);
					continue;
				}

				if(module == urandomNode) {
					auto streamOutcome = createStream();
					if(!streamOutcome)
						panicLogger() << "thor: Failed to create stream" << frg::endlog;
					auto stream = std::move(*streamOutcome);
					auto file = frg::construct<urandom::OpenUrandom>(*kernelAlloc);
					file->clientLane = std::move(stream.get<1>());

					spawnOnWorkQueue(*kernelAlloc, WorkQueue::generalQueue().lock(),
							runUrandomRequests(file, std::move(stream.get<0>())));

					auto fd = co_await attachFile(info.thread, file);

					managarm::posix::OpenAtResponse<KernelAlloc> resp(*kernelAlloc);
					resp.set_error(managarm::posix::Errors::SUCCESS);
					resp.set_fd(fd);

					frg::string<KernelAlloc> ser(*kernelAlloc);
					resp.SerializeToString(&ser);
					frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
					memcpy(respBuffer.data(), ser.data(), ser.size());
					auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
					// TODO: improve error handling here.
					assert(respError == Error::success);
					continue;
				}

				if(module->type == MfsType::directory) {
					auto streamOutcome = createStream();
					if(!streamOutcome)
						panicLogger() << "thor: Failed to create stream" << frg::endlog;
					auto stream = std::move(*streamOutcome);
					auto file = frg::construct<initrd::OpenDirectory>(*kernelAlloc,
							static_cast<MfsDirectory *>(module));
					file->clientLane = std::move(stream.get<1>());

					spawnOnWorkQueue(*kernelAlloc, WorkQueue::generalQueue().lock(),
							runDirectoryRequests(file, std::move(stream.get<0>())));

					auto fd = co_await attachFile(info.thread, file);

					managarm::posix::OpenAtResponse<KernelAlloc> resp(*kernelAlloc);
					resp.set_error(managarm::posix::Errors::SUCCESS);
					resp.set_fd(fd);

					frg::string<KernelAlloc> ser(*kernelAlloc);
					resp.SerializeToString(&ser);
					frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
					memcpy(respBuffer.data(), ser.data(), ser.size());
					auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
					// TODO: improve error handling here.
					assert(respError == Error::success);
				}else{
					assert(module->type == MfsType::regular);

					auto streamOutcome = createStream();
					if(!streamOutcome)
						panicLogger() << "thor: Failed to create stream" << frg::endlog;
					auto stream = std::move(*streamOutcome);
					auto file = frg::construct<initrd::OpenRegular>(*kernelAlloc,
							static_cast<MfsRegular *>(module));
					file->clientLane = std::move(stream.get<1>());

					spawnOnWorkQueue(*kernelAlloc, WorkQueue::generalQueue().lock(),
							runRegularRequests(file, std::move(stream.get<0>())));

					auto fd = co_await attachFile(info.thread, file);

					managarm::posix::OpenAtResponse<KernelAlloc> resp(*kernelAlloc);
					resp.set_error(managarm::posix::Errors::SUCCESS);
					resp.set_fd(fd);

					frg::string<KernelAlloc> ser(*kernelAlloc);
					resp.SerializeToString(&ser);
					frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
					memcpy(respBuffer.data(), ser.data(), ser.size());
					auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
					// TODO: improve error handling here.
					assert(respError == Error::success);
				}
			}else if(preamble.id() == bragi::message_id<managarm::posix::FstatAtRequest>) {
				auto [tailError, tailBuffer] = co_await recvBuffer(conversation, maxPosixTailSize);
				if(tailError != Error::success) {
					infoLogger() << "thor: Could not receive POSIX tail" << frg::endlog;
					co_return;
				}

				auto req = bragi::parse_head_tail<managarm::posix::FstatAtRequest>(
					reqBuffer, tailBuffer, *kernelAlloc);
				if(!req) {
					infoLogger() << "thor: Could not parse POSIX request" << frg::endlog;
					co_return;
				}

				MfsNode *module = nullptr;
				bool byFd = (req->flags() & AT_EMPTY_PATH) && req->path().empty();
				if(byFd) {
					co_await fileTableMutex.async_lock();
					frg::unique_lock lock{frg::adopt_lock, fileTableMutex};
					if(auto file = lookupFile(req->fd()); file)
						module = file->mfsNode;
				}else{
					module = resolveModule(req->path());
				}
				if(!module) {
					if(byFd) {
						infoLogger() << "thor: cannot stat fd " << req->fd() << frg::endlog;
					}else{
						infoLogger() << "thor: cannot stat file " << req->path() << frg::endlog;
					}
					managarm::posix::FstatAtResponse resp(*kernelAlloc);
					resp.set_error(managarm::posix::Errors::FILE_NOT_FOUND);

					frg::string<KernelAlloc> ser(*kernelAlloc);
					resp.SerializeToString(&ser);
					frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
					memcpy(respBuffer.data(), ser.data(), ser.size());
					auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
					if(respError != Error::success) {
						infoLogger() << "thor: Could not send POSIX response" << frg::endlog;
						co_return;
					}
					continue;
				}

				managarm::posix::FstatAtResponse resp(*kernelAlloc);
				resp.set_error(managarm::posix::Errors::SUCCESS);
				if(module->type == MfsType::directory) {
					resp.set_file_type(managarm::posix::FileType::FT_DIRECTORY);
				}else{
					assert(module->type == MfsType::regular);
					resp.set_file_type(managarm::posix::FileType::FT_REGULAR);
					resp.set_file_size(static_cast<MfsRegular *>(module)->size());
				}
				resp.set_fs_inode(module->inodeNumber);
				resp.set_mode(module->metadata.mode);
				resp.set_uid(module->metadata.uid);
				resp.set_gid(module->metadata.gid);

				frg::string<KernelAlloc> ser(*kernelAlloc);
				resp.SerializeToString(&ser);
				frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
				memcpy(respBuffer.data(), ser.data(), ser.size());
				auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
				if(respError != Error::success) {
					infoLogger() << "thor: Could not send POSIX response" << frg::endlog;
					co_return;
				}
			}else if(preamble.id() == bragi::message_id<managarm::posix::IsTtyRequest>) {
				auto req = bragi::parse_head_only<managarm::posix::IsTtyRequest>(
						reqBuffer, *kernelAlloc);
				if(!req) {
					infoLogger() << "thor: Could not parse POSIX request" << frg::endlog;
					co_return;
				}

				frg::optional<bool> isTerminal;
				{
					co_await fileTableMutex.async_lock();
					frg::unique_lock lock{frg::adopt_lock, fileTableMutex};
					if(auto file = lookupFile(req->fd()); file)
						isTerminal = file->isTerminal;
				}

				managarm::posix::IsTtyResponse<KernelAlloc> resp(*kernelAlloc);
				if(isTerminal) {
					resp.set_error(managarm::posix::Errors::SUCCESS);
					resp.set_mode(*isTerminal ? 1 : 0);
				}else{
					resp.set_error(managarm::posix::Errors::NO_SUCH_FD);
				}

				frg::string<KernelAlloc> ser(*kernelAlloc);
				resp.SerializeToString(&ser);
				frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
				memcpy(respBuffer.data(), ser.data(), ser.size());
				auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
				// TODO: improve error handling here.
				assert(respError == Error::success);
			}else if(preamble.id() == bragi::message_id<managarm::posix::CloseRequest>) {
				auto req = bragi::parse_head_only<managarm::posix::CloseRequest>(
						reqBuffer, *kernelAlloc);
				if(!req) {
					infoLogger() << "thor: Could not parse POSIX request" << frg::endlog;
					co_return;
				}

				bool closed = co_await closeFile(info.thread, req->fd());

				managarm::posix::CloseResponse<KernelAlloc> resp(*kernelAlloc);
				resp.set_error(closed ? managarm::posix::Errors::SUCCESS
						: managarm::posix::Errors::NO_SUCH_FD);

				frg::string<KernelAlloc> ser(*kernelAlloc);
				resp.SerializeToString(&ser);
				frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
				memcpy(respBuffer.data(), ser.data(), ser.size());
				auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
				// TODO: improve error handling here.
				assert(respError == Error::success);
			}else if(preamble.id() == bragi::message_id<managarm::posix::VmMapRequest>) {
				auto req = bragi::parse_head_only<managarm::posix::VmMapRequest>(
						reqBuffer, *kernelAlloc);
				if(!req) {
					infoLogger() << "thor: Could not parse POSIX request" << frg::endlog;
					co_return;
				}

				if(!req->size()) {
					managarm::posix::VmMapResponse<KernelAlloc> resp(*kernelAlloc);
					resp.set_error(managarm::posix::Errors::ILLEGAL_ARGUMENTS);

					frg::string<KernelAlloc> ser(*kernelAlloc);
					resp.SerializeToString(&ser);
					frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
					memcpy(respBuffer.data(), ser.data(), ser.size());
					auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
					// TODO: improve error handling here.
					assert(respError == Error::success);
					continue;
				}

				uint32_t protFlags = 0;
				if(req->mode() & PROT_READ)
					protFlags |= AddressSpace::kMapProtRead;
				if(req->mode() & PROT_WRITE)
					protFlags |= AddressSpace::kMapProtWrite;
				if(req->mode() & PROT_EXEC)
					protFlags |= AddressSpace::kMapProtExecute;
				if(req->flags() & MAP_FIXED) // MAP_FIXED.
					protFlags |= AddressSpace::kMapFixed;
				else
					protFlags |= AddressSpace::kMapPreferTop;

				if (req->flags() & ~(MAP_ANONYMOUS | MAP_FIXED | MAP_PRIVATE)) {
					managarm::posix::VmMapResponse<KernelAlloc> resp(*kernelAlloc);
					resp.set_error(managarm::posix::Errors::ILLEGAL_ARGUMENTS);

					frg::string<KernelAlloc> ser(*kernelAlloc);
					resp.SerializeToString(&ser);
					frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
					memcpy(respBuffer.data(), ser.data(), ser.size());
					auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
					// TODO: improve error handling here.
					assert(respError == Error::success);

					continue;
				}

				smarter::shared_ptr<MemoryView> fileMemory;
				if(req->flags() & MAP_ANONYMOUS) { // MAP_ANONYMOUS.
					if(req->flags() & MAP_PRIVATE) { // MAP_PRIVATE.
						fileMemory = getZeroMemory();
					}else{
						auto memoryOutcome = AllocatedMemory::create(hierarchy,
								req->size());
						if(!memoryOutcome)
							panicLogger() << "thor: Failed to create memory" << frg::endlog;
						fileMemory = std::move(*memoryOutcome);
					}
				}else{
					{
						co_await fileTableMutex.async_lock();
						frg::unique_lock lock{frg::adopt_lock, fileTableMutex};
						if(auto abstractFile = lookupFile(req->fd()); abstractFile) {
							auto moduleFile = static_cast<initrd::OpenRegular *>(abstractFile);
							fileMemory = moduleFile->module->getMemory();
						}
					}
					if(!fileMemory) {
						managarm::posix::VmMapResponse<KernelAlloc> resp(*kernelAlloc);
						resp.set_error(managarm::posix::Errors::NO_SUCH_FD);

						frg::string<KernelAlloc> ser(*kernelAlloc);
						resp.SerializeToString(&ser);
						frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
						memcpy(respBuffer.data(), ser.data(), ser.size());
						auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
						// TODO: improve error handling here.
						assert(respError == Error::success);
						continue;
					}
				}

				smarter::shared_ptr<MemorySlice> slice;
				if(req->flags() & MAP_PRIVATE) { // MAP_PRIVATE.
					auto cowOutcome = CopyOnWriteMemory::create(hierarchy, nullptr,
							std::move(fileMemory), req->rel_offset(), req->size());
					if(!cowOutcome)
						panicLogger() << "thor: Failed to create copy-on-write memory" << frg::endlog;
					auto sliceOutcome = MemorySlice::create(
							std::move(*cowOutcome), 0, req->size());
					if(!sliceOutcome)
						panicLogger() << "thor: Failed to create memory slice" << frg::endlog;
					slice = std::move(*sliceOutcome);
				}else{
					assert(!"TODO: implement shared mappings");
				}

				auto space = info.thread->getAddressSpace();
				auto mapResult = co_await space->map(std::move(slice),
						req->address_hint(), 0, req->size(), protFlags);
				// TODO: improve error handling here.
				assert(mapResult);

				managarm::posix::VmMapResponse<KernelAlloc> resp(*kernelAlloc);
				resp.set_error(managarm::posix::Errors::SUCCESS);
				resp.set_offset(mapResult.value());

				frg::string<KernelAlloc> ser(*kernelAlloc);
				resp.SerializeToString(&ser);
				frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
				memcpy(respBuffer.data(), ser.data(), ser.size());
				auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
				// TODO: improve error handling here.
				assert(respError == Error::success);
			}else if(preamble.id() == bragi::message_id<managarm::posix::GetPidRequest>) {
				auto req = bragi::parse_head_only<managarm::posix::GetPidRequest>(
						reqBuffer, *kernelAlloc);
				if(!req) {
					infoLogger() << "thor: Could not parse POSIX request" << frg::endlog;
					co_return;
				}

				managarm::posix::GetPidResponse<KernelAlloc> resp(*kernelAlloc);
				resp.set_error(managarm::posix::Errors::SUCCESS);
				resp.set_pid(info.tid);

				frg::string<KernelAlloc> ser(*kernelAlloc);
				resp.SerializeToString(&ser);
				frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
				memcpy(respBuffer.data(), ser.data(), ser.size());
				auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
				if(respError != Error::success) {
					infoLogger() << "thor: Could not send POSIX response" << frg::endlog;
					co_return;
				}
			}else if(preamble.id() == bragi::message_id<managarm::posix::EpollCallRequest>) {
				auto [tailError, tailBuffer] = co_await recvBuffer(conversation, maxPosixTailSize);
				if(tailError != Error::success) {
					infoLogger() << "thor: Could not receive POSIX tail" << frg::endlog;
					co_return;
				}

				// Rust calls poll() during program startup.
				managarm::posix::EpollCallResponse<KernelAlloc> resp(*kernelAlloc);
				resp.set_error(managarm::posix::Errors::ILLEGAL_ARGUMENTS);

				frg::unique_memory<KernelAlloc> respHeadBuffer{*kernelAlloc,
					resp.head_size};
				frg::unique_memory<KernelAlloc> respTailBuffer{*kernelAlloc,
					resp.size_of_tail()};

				bragi::write_head_tail(resp, respHeadBuffer, respTailBuffer);

				auto respHeadError = co_await sendBuffer(conversation, std::move(respHeadBuffer));
				if (respHeadError != Error::success) {
					infoLogger() << "thor: Could not send EpollCallResponse head" << frg::endlog;
					co_return;
				}

				auto respTailError = co_await sendBuffer(conversation, std::move(respTailBuffer));
				if (respTailError != Error::success) {
					infoLogger() << "thor: Could not send EpollCallResponse tail" << frg::endlog;
					co_return;
				}
			}else if(preamble.id() == bragi::message_id<managarm::posix::FdGetFlagsRequest>) {
				auto req = bragi::parse_head_only<managarm::posix::FdGetFlagsRequest>(
					reqBuffer, *kernelAlloc
				);
				if (!req) {
					infoLogger() << "thor: Could not parse POSIX request" << frg::endlog;
					co_return;
				}

				managarm::posix::FdGetFlagsResponse<KernelAlloc> resp(*kernelAlloc);
				resp.set_error(managarm::posix::Errors::ILLEGAL_REQUEST);

				frg::string<KernelAlloc> ser(*kernelAlloc);
				resp.SerializeToString(&ser);
				frg::unique_memory<KernelAlloc> respBuffer{*kernelAlloc, ser.size()};
				memcpy(respBuffer.data(), ser.data(), ser.size());
				auto respError = co_await sendBuffer(conversation, std::move(respBuffer));
				// TODO: improve error handling here.
				assert(respError == Error::success);
			}else{
				infoLogger() << "thor: Illegal POSIX request type "
						<< preamble.id() << frg::endlog;

				auto dismissError = co_await dismiss(conversation);
				// TODO: improve error handling here.
				assert(dismissError == Error::success);
			}
		}
	}

	coroutine<void> Process::runObserveLoop(ThreadInfo info) {
		while(true) {
			auto [error, interrupt] = co_await info.thread->observe();
			assert(error == Error::success);

			if(interrupt == kIntrPanic) {
				// Do nothing and stop observing.
				// TODO: Make sure the server is destructed here.
				urgentLogger() << "thor: Panic in server "
						<< name().data() << frg::endlog;
				launchGdbServer(info.thread, _name, WorkQueue::generalQueue());
				break;
			}else if(interrupt == kIntrPageFault) {
				// Do nothing and stop observing.
				// TODO: Make sure the server is destructed here.
				urgentLogger() << "thor: Fault in server "
						<< name().data() << frg::endlog;
				launchGdbServer(info.thread, _name, WorkQueue::generalQueue());
				break;
			}else if(interrupt == kIntrSuperCall + ::posix::superAnonAllocate) { // ANON_ALLOCATE.
				uintptr_t size;
				auto readOutcome = info.thread->accessRegisters([&](Executor *executor) {
					size = *executor->arg0();
				});
				if(!readOutcome)
					panicLogger() << "thor: Failed to access server registers" << frg::endlog;
				auto cowOutcome = CopyOnWriteMemory::create(hierarchy, nullptr,
						getZeroMemory(), 0, size);
				if(!cowOutcome)
					panicLogger() << "thor: Failed to create copy-on-write memory" << frg::endlog;
				auto sliceOutcome = MemorySlice::create(std::move(*cowOutcome), 0, size);
				if(!sliceOutcome)
					panicLogger() << "thor: Failed to create memory slice" << frg::endlog;
				auto slice = std::move(*sliceOutcome);

				auto space = info.thread->getAddressSpace();
				auto mapResult = co_await space->map(std::move(slice),
						0, 0, size,
						AddressSpace::kMapPreferTop | AddressSpace::kMapProtRead
						| AddressSpace::kMapProtWrite);
				// TODO: improve error handling here.
				assert(mapResult);

				auto writeOutcome = info.thread->accessRegisters([&](Executor *executor) {
					*executor->result0() = kHelErrNone;
					*executor->result1() = mapResult.value();
				});
				if(!writeOutcome)
					panicLogger() << "thor: Failed to access server registers" << frg::endlog;
				if(auto e = Thread::resumeOther(smarter::rc_policy_downcast<smarter::default_rc_policy>(info.thread)); e != Error::success)
					panicLogger() << "thor: Failed to resume server" << frg::endlog;
			}else if(interrupt == kIntrSuperCall + ::posix::superAnonDeallocate) { // ANON_FREE.
				uintptr_t address;
				uintptr_t size;
				auto readOutcome = info.thread->accessRegisters([&](Executor *executor) {
					address = *executor->arg0();
					size = *executor->arg1();
				});
				if(!readOutcome)
					panicLogger() << "thor: Failed to access server registers" << frg::endlog;
				auto space = info.thread->getAddressSpace();
				auto unmapOutcome = co_await space->unmap(address, size);

				auto writeOutcome = info.thread->accessRegisters([&](Executor *executor) {
					if(!unmapOutcome) {
						assert(unmapOutcome.error() == Error::illegalArgs);
						*executor->result0() = kHelErrIllegalArgs;
					}else{
						*executor->result0() = kHelErrNone;
					}
					*executor->result1() = 0;
				});
				if(!writeOutcome)
					panicLogger() << "thor: Failed to access server registers" << frg::endlog;
				if(auto e = Thread::resumeOther(smarter::rc_policy_downcast<smarter::default_rc_policy>(info.thread)); e != Error::success)
					panicLogger() << "thor: Failed to resume server" << frg::endlog;
			}else if(interrupt == kIntrSuperCall + ::posix::superGetProcessData) {
				uintptr_t dataAddr;
				size_t dataSize;
				auto readOutcome = info.thread->accessRegisters([&](Executor *executor) {
					dataAddr = *executor->arg0();
					dataSize = *executor->arg1();
				});
				if(!readOutcome)
					panicLogger() << "thor: Failed to access server registers" << frg::endlog;

				::posix::ManagarmProcessData data = {
					info.posixHandle,
					mbusHandle,
					nullptr,
					reinterpret_cast<::posix::FdSlot *>(clientFileTable),
					fileTableSlots,
					nullptr,
					hierarchyHandle,
				};

				auto writeSize = frg::min(dataSize, sizeof(::posix::ManagarmProcessData));
				auto outcome = co_await info.thread->getAddressSpace()->writeSpace(
						dataAddr, &data, writeSize);
				auto writeOutcome = info.thread->accessRegisters([&](Executor *executor) {
					if(!outcome) {
						*executor->result0() = kHelErrFault;
					}else{
						*executor->result0() = kHelErrNone;
					}
				});
				if(!writeOutcome)
					panicLogger() << "thor: Failed to access server registers" << frg::endlog;
				if(auto e = Thread::resumeOther(smarter::rc_policy_downcast<smarter::default_rc_policy>(info.thread)); e != Error::success)
					panicLogger() << "thor: Failed to resume server" << frg::endlog;
			}else if(interrupt == kIntrSuperCall + ::protocols::svrctl::superGetServerData) {
				uintptr_t dataAddr;
				size_t dataSize;
				auto readOutcome = info.thread->accessRegisters([&](Executor *executor) {
					dataAddr = *executor->arg0();
					dataSize = *executor->arg1();
				});
				if(!readOutcome)
					panicLogger() << "thor: Failed to access server registers" << frg::endlog;

				::protocols::svrctl::ManagarmServerData data = {
					.hardwareAccess = hardwareAccessHandle,
					.controlLane = controlHandle,
				};

				auto outcome = co_await info.thread->getAddressSpace()->writeSpace(
					dataAddr,
					&data,
					frg::min(dataSize, sizeof(::protocols::svrctl::ManagarmServerData))
				);
				auto writeOutcome = info.thread->accessRegisters([&](Executor *executor) {
					if(!outcome) {
						*executor->result0() = kHelErrFault;
					}else{
						*executor->result0() = kHelErrNone;
					}
				});
				if(!writeOutcome)
					panicLogger() << "thor: Failed to access server registers" << frg::endlog;
				if(auto e = Thread::resumeOther(smarter::rc_policy_downcast<smarter::default_rc_policy>(info.thread)); e != Error::success)
					panicLogger() << "thor: Failed to resume server" << frg::endlog;
			}else if(interrupt == kIntrSuperCall + ::protocols::svrctl::superGetInitrdData) {
				uintptr_t dataAddr;
				size_t dataSize;
				auto readOutcome = info.thread->accessRegisters([&](Executor *executor) {
					dataAddr = *executor->arg0();
					dataSize = *executor->arg1();
				});
				if(!readOutcome)
					panicLogger() << "thor: Failed to access server registers" << frg::endlog;

				auto handleOutcome = info.thread->getUniverse()->attachDescriptor(
					AnyDescriptor::make<DescriptorType::memoryView>(
						initrdImage->memory, kHelRightRead | kHelRightAssign
					)
				);
				if(!handleOutcome)
					panicLogger() << "thor: Failed to attach initrd memory" << frg::endlog;

				::protocols::svrctl::ManagarmInitrdData data = {
					.memory = *handleOutcome,
					.offset = initrdImage->offset,
					.size = initrdImage->size,
				};

				auto outcome = co_await info.thread->getAddressSpace()->writeSpace(
					dataAddr,
					&data,
					frg::min(dataSize, sizeof(::protocols::svrctl::ManagarmInitrdData))
				);
				auto writeOutcome = info.thread->accessRegisters([&](Executor *executor) {
					if(!outcome) {
						*executor->result0() = kHelErrFault;
					}else{
						*executor->result0() = kHelErrNone;
					}
				});
				if(!writeOutcome)
					panicLogger() << "thor: Failed to access server registers" << frg::endlog;
				if(auto e = Thread::resumeOther(smarter::rc_policy_downcast<smarter::default_rc_policy>(info.thread)); e != Error::success)
					panicLogger() << "thor: Failed to resume server" << frg::endlog;
			}else if(interrupt == kIntrSuperCall + ::posix::superSigMask) { // sigprocmask.
				auto accessOutcome = info.thread->accessRegisters([&](Executor *executor) {
					*executor->result0() = kHelErrNone;
					*executor->result1() = 0;
				});
				if(!accessOutcome)
					panicLogger() << "thor: Failed to access server registers" << frg::endlog;
				if(auto e = Thread::resumeOther(smarter::rc_policy_downcast<smarter::default_rc_policy>(info.thread)); e != Error::success)
					panicLogger() << "thor: Failed to resume server" << frg::endlog;
			}else if(interrupt == kIntrSuperCall + ::posix::superGetTid) {
				auto accessOutcome = info.thread->accessRegisters([&](Executor *executor) {
					*executor->result0() = kHelErrNone;
					*executor->result1() = info.tid;
				});
				if(!accessOutcome)
					panicLogger() << "thor: Failed to access server registers" << frg::endlog;
				if(auto e = Thread::resumeOther(smarter::rc_policy_downcast<smarter::default_rc_policy>(info.thread)); e != Error::success)
					panicLogger() << "thor: Failed to resume server" << frg::endlog;
			}else if(interrupt == kIntrSuperCall + ::posix::superClone) {
				uintptr_t argIp;
				uintptr_t argSp;
				auto readOutcome = info.thread->accessRegisters([&](Executor *executor) {
					argIp = *executor->arg0();
					argSp = *executor->arg1();
				});
				if(!readOutcome)
					panicLogger() << "thor: Failed to access server registers" << frg::endlog;

				AbiParameters params;
				params.ip = argIp;
				params.sp = argSp;
				params.argument = 0;

				auto threadOutcome = Thread::create(info.thread->getHierarchy().lock(),
						info.thread->getUniverse().lock(), info.thread->getAddressSpace().lock(),
						params);
				if(!threadOutcome)
					panicLogger() << "thor: Failed to create thread" << frg::endlog;
				auto new_thread = std::move(*threadOutcome);
				new_thread->flags |= Thread::kFlagServer;

#if defined(__riscv) && __riscv_xlen == 64
				// gp points to the executable's small data area and is only ever computed by
				// crt0, hence the new thread has to inherit it from the calling thread.
				uintptr_t argGp;
				auto readGpOutcome = info.thread->accessRegisters([&](Executor *executor) {
					argGp = executor->general()->gp();
				});
				if(!readGpOutcome)
					panicLogger() << "thor: Failed to access server registers" << frg::endlog;
				auto writeGpOutcome = new_thread->accessRegisters([&](Executor *executor) {
					executor->general()->gp() = argGp;
				});
				if(!writeGpOutcome)
					panicLogger() << "thor: Failed to access server registers" << frg::endlog;
#endif

				// see helCreateThread for the reasoning here
				new_thread.policy().increment();
				new_thread.policy().increment();

				LoadBalancer::singleton().connect(new_thread.get(), getCpuData());
				Scheduler::associate(new_thread.get(), &localScheduler.get());
				Scheduler::resume(new_thread.get());

				if(auto e = Thread::resumeOther(smarter::rc_policy_downcast<smarter::default_rc_policy>(new_thread)); e != Error::success)
					panicLogger() << "thor: Failed to resume server" << frg::endlog;

				// Attach after resumeOther() to ensure that we do not see the initial interrupt.
				auto new_info = attachThread(new_thread);

				auto writeOutcome = info.thread->accessRegisters([&](Executor *executor) {
					*executor->result0() = kHelErrNone;
					// The POSIX error; zero is managarm::posix::Errors::SUCCESS.
					*executor->result1() = 0;
					*executor->result2() = new_info.tid;
				});
				if(!writeOutcome)
					panicLogger() << "thor: Failed to access server registers" << frg::endlog;

				if(auto e = Thread::resumeOther(smarter::rc_policy_downcast<smarter::default_rc_policy>(info.thread)); e != Error::success)
					panicLogger() << "thor: Failed to resume server" << frg::endlog;
			}else if(interrupt == kIntrSuperCall + ::posix::superExit) {
				break;
			}else if(interrupt == kIntrSuperCall + ::posix::superThreadExit) {
				break;
			}else if(interrupt == kIntrSuperCall + ::posix::superSigKill) {
				urgentLogger() << "thor: Signal sent by server "
						<< name().data() << frg::endlog;
				launchGdbServer(info.thread, _name, WorkQueue::generalQueue());
				break;
			}else{
				panicLogger() << "thor: Unexpected observation "
						<< (uint32_t)interrupt << frg::endlog;
			}
		}
	}
} // namepace posix

coroutine<void> initPosixEmulation() {
	co_await createMfsFile("/dev/urandom", nullptr, 0, &urandomNode);
}

coroutine<void> runService(managarm::svrctl::Description<KernelAlloc> desc,
		smarter::shared_ptr<Stream, LanePolicy> controlLane,
		smarter::shared_ptr<Hierarchy> hierarchy,
		smarter::shared_ptr<Universe, AttachableHandle> universe,
		smarter::shared_ptr<Thread, ActiveHandle> thread) {
	auto stdioStreamOutcome = createStream();
	if(!stdioStreamOutcome)
		panicLogger() << "thor: Failed to create stream" << frg::endlog;
	auto stdioStream = std::move(*stdioStreamOutcome);
	auto stdioFile = frg::construct<StdioFile>(*kernelAlloc);
	stdioFile->clientLane = std::move(stdioStream.get<1>());

	spawnOnWorkQueue(*kernelAlloc, WorkQueue::generalQueue().lock(),
			stdio::runStdioRequests(stdioFile, stdioStream.get<0>()));

	bool hasHardwareAccess = std::any_of(
		desc.owned_tokens().begin(),
		desc.owned_tokens().end(),
		[] (auto &token) {
			return token.identifier() == "access:thor.hardware";
		}
	);

	auto process = frg::construct<posix::Process>(*kernelAlloc, desc.exec());
	process->universe = std::move(universe);
	co_await process->setupAddressSpace(thread);
	if (hasHardwareAccess) {
		auto handleOutcome = thread->getUniverse()->attachDescriptor(
			AnyDescriptor::make<DescriptorType::token>(hardwareAccessToken(), kHelRightInvoke)
		);
		if(!handleOutcome)
			panicLogger() << "thor: Failed to attach hardware access token" << frg::endlog;
		process->hardwareAccessHandle = *handleOutcome;
	}
	process->attachControl(thread, std::move(controlLane));
	process->attachHierarchy(thread, std::move(hierarchy));
	process->attachMbus(thread);
	co_await process->attachFile(thread, stdioFile);
	co_await process->attachFile(thread, stdioFile);
	co_await process->attachFile(thread, stdioFile);
	process->attachThread(std::move(thread));
}

} // namespace thor
