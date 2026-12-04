
#include <string.h>

#include <hel.h>
#include <thor-internal/cpu-data.hpp>
#include <thor-internal/ipc-queue.hpp>
#include <thor-internal/thread.hpp>

namespace thor {

// ----------------------------------------------------------------------------
// IpcQueue
// ----------------------------------------------------------------------------

std::expected<smarter::shared_ptr<IpcQueue>, Error>
IpcQueue::create(unsigned int numChunks, size_t chunkSize, unsigned int numSqChunks) {
	// Chunk indices and progress values have to fit into the bit fields of the queue ABI.
	if(chunkSize > kProgressMask)
		return std::unexpected{Error::illegalArgs};
	if(size_t(numChunks) + size_t(numSqChunks) > kNextPresent)
		return std::unexpected{Error::illegalArgs};
	// SQ submission failures are posted as HelSimpleResult elements and cannot be reported otherwise.
	if(sizeof(ElementStruct) + sizeof(HelSimpleResult) > chunkSize)
		return std::unexpected{Error::illegalArgs};

	auto totalChunks = numChunks + numSqChunks;
	auto chunksOffset = (sizeof(QueueStruct) + 63) & ~size_t(63);
	auto reservedPerChunk = (sizeof(ChunkStruct) + chunkSize + 63) & ~size_t(63);
	auto overallSize = chunksOffset + totalChunks * reservedPerChunk;
	if(overallSize > kMaxQueueSize)
		return std::unexpected{Error::illegalArgs};

	auto ptr = allocate_rcu_shared<IpcQueue>(*kernelAlloc, CtorToken{},
			numChunks, chunkSize, numSqChunks);
	ptr->selfPtr = ptr;

	auto memoryOutcome = ImmediateMemory::create(overallSize);
	if(!memoryOutcome)
		return std::unexpected{memoryOutcome.error()};
	ptr->_memory = std::move(*memoryOutcome);
	auto mappingOutcome = ImmediateWindow::create(ptr->_memory);
	if(!mappingOutcome)
		return std::unexpected{mappingOutcome.error()};
	ptr->_mapping = std::move(*mappingOutcome);
	ptr->_chunkOffsets.resize(totalChunks);
	for(unsigned int i = 0; i < totalChunks; ++i)
		ptr->_chunkOffsets[i] = chunksOffset + i * reservedPerChunk;

	// Initialize SQ chunks if configured.
	if(numSqChunks > 0) {
		auto head = ptr->_mapping.access<QueueStruct>(0);

		// Reset all SQ chunks.
		for(unsigned int i = numChunks; i < totalChunks; ++i) {
			auto chunkOffset = ptr->_chunkOffsets[i];
			auto chunkHead = ptr->_mapping.access<ChunkStruct>(chunkOffset);
			chunkHead->next = 0;
			chunkHead->progressFutex = 0;
		}

		// Link SQ chunks together.
		for(unsigned int i = numChunks; i < totalChunks - 1; ++i) {
			auto chunkOffset = ptr->_chunkOffsets[i];
			auto chunkHead = ptr->_mapping.access<ChunkStruct>(chunkOffset);
			chunkHead->next = (i + 1) | kNextPresent;
		}

		// Set sqFirst to point to the first SQ chunk.
		__atomic_store_n(&head->sqFirst, numChunks | kNextPresent, __ATOMIC_RELEASE);

		// Initialize SQ state.
		ptr->_sqCurrentChunk = numChunks;
		ptr->_sqCurrentProgress = 0;
		ptr->_sqTailChunk = totalChunks - 1;
	}
	return ptr;
}

IpcQueue::IpcQueue(CtorToken, unsigned int numChunks, size_t chunkSize, unsigned int numSqChunks)
: _chunkSize{chunkSize}, _chunkOffsets{*kernelAlloc},
		_currentChunk{0}, _currentProgress{0},
		_numCqChunks{numChunks}, _numSqChunks{numSqChunks} { }

void IpcQueue::notifyError() {
	auto head = _mapping.access<QueueStruct>(0);
	auto userNotify = __atomic_fetch_or(&head->userNotify, kUserNotifyError, __ATOMIC_RELEASE);
	if(!(userNotify & kUserNotifyError))
		_userEvent.raise();
}

bool IpcQueue::validSize(size_t size) {
	return sizeof(ElementStruct) + size <= _chunkSize;
}

coroutine<void> IpcQueue::submit(QueueSource *source, uintptr_t context) {
	assert(currentIpl() == ipl::passiveWork);

	size_t length = 0;
	for(const QueueSource *sgSource = source; sgSource; sgSource = sgSource->link)
		length += (sgSource->size + 7) & ~size_t(7);
	// Callers check validSize() up front, except for HelSimpleResult which create() guarantees to fit.
	assert(validSize(length));

	co_await _cqMutex.async_lock();
	frg::unique_lock submitLock{frg::adopt_lock, _cqMutex};

	auto head = _mapping.access<QueueStruct>(0);

	// Get the initial CQ chunk.
	if (!_haveCqChunk) {
		int cqFirst;
		while (true) {
			cqFirst = __atomic_load_n(&head->cqFirst, __ATOMIC_ACQUIRE);
			if (cqFirst & kNextPresent)
				break;
			auto notify = __atomic_load_n(&head->kernelNotify, __ATOMIC_RELAXED);
			if (!(notify & kKernelNotifySupplyCqChunks)) {
				co_await _cqEvent.async_wait_if([&] () -> bool {
					auto n = __atomic_load_n(&head->kernelNotify, __ATOMIC_RELAXED);
					return !(n & kKernelNotifySupplyCqChunks);
				});
			} else {
				__atomic_fetch_and(&head->kernelNotify, ~kKernelNotifySupplyCqChunks, __ATOMIC_ACQUIRE);
			}
		}
		if (!isValidCqChunk(cqFirst & ~kNextPresent)) {
			notifyError();
			co_return;
		}
		_currentChunk = cqFirst & ~kNextPresent;
		_haveCqChunk = true;
	}

	size_t chunkOffset = _chunkOffsets[_currentChunk];
	auto chunkHead = _mapping.access<ChunkStruct>(chunkOffset);

	// Check if we need to move to the next chunk.
	if(static_cast<size_t>(_currentProgress) + sizeof(ElementStruct) + length > _chunkSize) {
		// Mark current chunk as full.
		__atomic_store_n(&chunkHead->progressFutex, _currentProgress | kProgressFull, __ATOMIC_RELEASE);

		// Signal userspace.
		auto userNotifyFull = __atomic_fetch_or(&head->userNotify, kUserNotifyCqProgress, __ATOMIC_RELEASE);
		if(!(userNotifyFull & kUserNotifyCqProgress))
			_userEvent.raise();

		// Wait for next chunk to become available.
		int nextWord;
		while (true) {
			nextWord = __atomic_load_n(&chunkHead->next, __ATOMIC_ACQUIRE);
			if (nextWord & kNextPresent)
				break;
			auto notify = __atomic_load_n(&head->kernelNotify, __ATOMIC_RELAXED);
			if (!(notify & kKernelNotifySupplyCqChunks)) {
				co_await _cqEvent.async_wait_if([&] () -> bool {
					auto n = __atomic_load_n(&head->kernelNotify, __ATOMIC_RELAXED);
					return !(n & kKernelNotifySupplyCqChunks);
				});
			} else {
				__atomic_fetch_and(&head->kernelNotify, ~kKernelNotifySupplyCqChunks, __ATOMIC_ACQUIRE);
			}
		}

		// Mark current chunk as done.
		__atomic_store_n(&chunkHead->progressFutex, _currentProgress | kProgressFull | kProgressDone, __ATOMIC_RELEASE);

		// Signal userspace.
		auto userNotify = __atomic_fetch_or(&head->userNotify, kUserNotifyCqProgress, __ATOMIC_RELEASE);
		if(!(userNotify & kUserNotifyCqProgress))
			_userEvent.raise();

		if (!isValidCqChunk(nextWord & ~kNextPresent)) {
			_haveCqChunk = false;
			notifyError();
			co_return;
		}
		_currentChunk = nextWord & ~kNextPresent;
		_currentProgress = 0;
		chunkOffset = _chunkOffsets[_currentChunk];
		chunkHead = _mapping.access<ChunkStruct>(chunkOffset);
	}

	ElementStruct element{
		.length = static_cast<unsigned int>(length),
		.context = reinterpret_cast<void *>(context),
	};
	auto elementOffset = offsetof(ChunkStruct, buffer) + _currentProgress;
	memcpy(_mapping.bytes_data(chunkOffset + elementOffset), &element, sizeof(ElementStruct));

	size_t sgOffset = sizeof(ElementStruct);
	for(const QueueSource *sgSource = source; sgSource; sgSource = sgSource->link) {
		memcpy(_mapping.bytes_data(chunkOffset + elementOffset + sgOffset),
				sgSource->pointer, sgSource->size);
		sgOffset += (sgSource->size + 7) & ~size_t(7);
	}

	// Advance the chunk's progress.
	__atomic_store_n(
		&chunkHead->progressFutex,
		_currentProgress + sizeof(ElementStruct) + length,
		__ATOMIC_RELEASE
	);

	// Signal userspace.
	auto userNotify = __atomic_fetch_or(&head->userNotify, kUserNotifyCqProgress, __ATOMIC_RELEASE);
	if(!(userNotify & kUserNotifyCqProgress))
		_userEvent.raise();

	_currentProgress += sizeof(ElementStruct) + length;
}

void IpcQueue::processSq() {
	assert(currentIpl() == ipl::passive);

	// Note that we clear kKernelNotifySqProgress only once we have processed all SQ elements;
	// thus, we can skip all logic unless userspace has posted new SQ elements.
	// This is an optimization that is irrelevant for correctness, hence relaxed ordering is enough.
	auto head = _mapping.access<QueueStruct>(0);
	auto notify = __atomic_fetch_and(&head->kernelNotify, ~kKernelNotifySqProgress, __ATOMIC_RELAXED);
	if (!(notify & kKernelNotifySqProgress))
		return;

	if(!_numSqChunks)
		return;

	if (!_sqMutex.try_lock())
		Thread::asyncBlockCurrent(_sqMutex.async_lock(), getCurrentThread()->mainWorkQueue().get());
	frg::unique_lock lock{frg::adopt_lock, _sqMutex};

	// Process SQ elements.
	while(true) {
		auto chunkOffset = _chunkOffsets[_sqCurrentChunk];
		auto chunkHead = _mapping.access<ChunkStruct>(chunkOffset);

		auto progressWord = __atomic_load_n(&chunkHead->progressFutex, __ATOMIC_ACQUIRE);
		auto progress = progressWord & kProgressMask;

		// Process all available elements.
		while(_sqCurrentProgress < static_cast<int>(progress)) {
			if (static_cast<size_t>(_sqCurrentProgress) + sizeof(ElementStruct) > _chunkSize) {
				notifyError();
				return;
			}

			ElementStruct element;
			auto elementOffset = offsetof(ChunkStruct, buffer) + _sqCurrentProgress;
			memcpy(&element, _mapping.bytes_data(chunkOffset + elementOffset), sizeof(ElementStruct));

			if (static_cast<size_t>(_sqCurrentProgress) + sizeof(ElementStruct) + element.length > _chunkSize) {
				notifyError();
				return;
			}

			// Dispatch the SQ element.
			auto dataOffset = chunkOffset + elementOffset + sizeof(ElementStruct);
			submitFromSq(selfPtr.lock(), element.opcode,
					{_mapping.bytes_data(dataOffset), element.length},
					reinterpret_cast<uintptr_t>(element.context));

			_sqCurrentProgress += sizeof(ElementStruct) + element.length;
		}

		// Check if the chunk is done.
		if(progressWord & kProgressDone) {
			auto nextWord = __atomic_load_n(&chunkHead->next, __ATOMIC_ACQUIRE);
			if(!(nextWord & kNextPresent)) {
				break; // No more chunks available.
			}

			// TODO: We could alternatively remember the SQ next pointer out of band
			//       (since it is set by the kernel).
			if (!isValidSqChunk(nextWord & ~kNextPresent)) {
				notifyError();
				return;
			}

			// Recycle the processed chunk by appending it to sqFirst.
			// Reset the chunk first.
			__atomic_store_n(&chunkHead->next, 0, __ATOMIC_RELEASE);
			__atomic_store_n(&chunkHead->progressFutex, 0, __ATOMIC_RELEASE);

			// Link it to the tail of the chain.
			auto tailChunkOffset = _chunkOffsets[_sqTailChunk];
			auto tailChunkHead = _mapping.access<ChunkStruct>(tailChunkOffset);
			__atomic_store_n(&tailChunkHead->next, _sqCurrentChunk | kNextPresent, __ATOMIC_RELEASE);
			_sqTailChunk = _sqCurrentChunk;

			// Signal that chunks have been appended to the SQ.
			auto userNotify = __atomic_fetch_or(&head->userNotify,
					kUserNotifySupplySqChunks, __ATOMIC_RELEASE);
			if(!(userNotify & kUserNotifySupplySqChunks)) {
				_userEvent.raise();
			}

			_sqCurrentChunk = nextWord & ~kNextPresent;
			_sqCurrentProgress = 0;
			continue;
		}

		// Stop if kHelNotifySqProgress is clear.
		// Note that the progressFutex read happens before this (due to acquire on the progressFutex read).
		notify = __atomic_load_n(&head->kernelNotify, __ATOMIC_RELAXED);
		if (!(notify & kKernelNotifySqProgress)) {
			break;
		} else {
			// Otherwise, clear it and check progressFutex again.
			// This happens before the next progressFutex wait due to acquire.
			notify = __atomic_fetch_and(&head->kernelNotify, ~kKernelNotifySqProgress, __ATOMIC_ACQUIRE);
			// Note that no concurrent thread will clear the bit.
			// !(notify & kKernelNotifySqProgress) would be a protocol violation.
		}
	}
}

} // namespace thor

