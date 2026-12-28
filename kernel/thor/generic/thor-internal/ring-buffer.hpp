#pragma once

#include <stdint.h>
#include <stddef.h>

#include <async/recurring-event.hpp>
#include <frg/span.hpp>
#include <frg/tuple.hpp>
#include <frg/utility.hpp>
#include <thor-internal/cpu-data.hpp>

namespace thor {

struct LogRingBuffer {
	LogRingBuffer(uintptr_t storage, size_t size)
	: ringSize_{size}, buffer_{reinterpret_cast<char *>(storage)} {
		assert(ringSize_ && (ringSize_ & (ringSize_ - 1)) == 0);
	}

	auto wait(uint64_t deqPtr) {
		return event_.async_wait_if([=, this] () -> bool {
			return headPtr_.load(std::memory_order_relaxed) == deqPtr;
		});
	}

	// Rejects dequeue pointers that cannot be record boundaries (unaligned or beyond the head).
	bool isPlausibleDequeuePtr(uint64_t deqPtr) {
		return !(deqPtr & (recordAlign - 1)) && deqPtr <= headPtr_.load(std::memory_order_acquire);
	}

	// Enqueues a single record that consists of the concatenation of the pieces.
	void enqueue(frg::span<const frg::span<const char>> pieces, bool suppressWakeup = false) {
		size_t recordSize = 0;
		for(size_t i = 0; i < pieces.size(); ++i)
			recordSize += pieces[i].size();

		{
			auto irqLock = frg::guard(&thor::irqMutex());
			auto lock = frg::guard(&mutex_);

			assert(effectiveSize(recordSize) <= ringSize_);

			auto enqPtr = headPtr_.load(std::memory_order_relaxed);

			// Compute the invalidated part of the ring buffer.
			auto invalPtr = tailPtr_.load(std::memory_order_relaxed);
			while(invalPtr + ringSize_ < enqPtr + headerSize + recordSize) {
				assert(invalPtr < enqPtr);
				auto tailOffset = invalPtr & (ringSize_ - 1);
				// Alignment guarantees that the header fits contiguously.
				assert(!(tailOffset > ringSize_ - headerSize));

				size_t tailSize;
				memcpy(&tailSize, buffer_ + tailOffset, sizeof(size_t));
				assert(tailSize <= ringSize_);

				invalPtr += effectiveSize(tailSize);
			}

			// Invalidate the ring *before* writing to it.
			assert(!(invalPtr & (recordAlign - 1)));
			tailPtr_.store(invalPtr, std::memory_order_release);
			std::atomic_thread_fence(std::memory_order_release);

			// Copy to the ring.
			auto recordOffset = enqPtr & (ringSize_ - 1);
			// Alignment guarantees that the header fits contiguously.
			assert(!(recordOffset > ringSize_ - headerSize));

			memcpy(buffer_ + recordOffset, &recordSize, sizeof(size_t));
			auto offset = recordOffset + headerSize;
			for(size_t i = 0; i < pieces.size(); ++i) {
				auto p = pieces[i].data();
				auto pieceSize = pieces[i].size();
				auto preWrapSize = frg::min(ringSize_ - offset, pieceSize);
				memcpy(buffer_ + offset, p, preWrapSize);
				memcpy(buffer_, p + preWrapSize, pieceSize - preWrapSize);
				offset = (offset + pieceSize) & (ringSize_ - 1);
			}

			// Commit the operation *after* writing to the ring.
			auto commitPtr = enqPtr + effectiveSize(recordSize);
			headPtr_.store(commitPtr, std::memory_order_release);
		}

		if(!suppressWakeup)
			event_.raise();
	}

	void enqueue(const void *data, size_t recordSize, bool suppressWakeup = false) {
		frg::span<const char> piece{reinterpret_cast<const char *>(data), recordSize};
		enqueue({&piece, 1}, suppressWakeup);
	}

	void enqueue(char c) {
		enqueue(&c, 1);
	}

	frg::tuple<bool, uint64_t, uint64_t, size_t>
	dequeueAt(uint64_t deqPtr, void *data, size_t maxSize) {
		auto p = reinterpret_cast<char *>(data);

	tryAgain:
		// Find a valid position to dequeue from.
		// Synchronize with the producer since the head that we load below must not be before the tail.
		auto beforePtr = tailPtr_.load(std::memory_order_acquire);
		if(deqPtr < beforePtr)
			deqPtr = beforePtr;

		auto validPtr = headPtr_.load(std::memory_order_acquire);
		if(deqPtr == validPtr)
			return {false, deqPtr, deqPtr, 0};
		assert(deqPtr < validPtr);

		// Copy from the ring.
		auto recordOffset = deqPtr & (ringSize_ - 1);
		// Alignment guarantees that the header fits contiguously.
		assert(!(recordOffset > ringSize_ - headerSize));

		size_t recordSize;
		memcpy(&recordSize, buffer_ + recordOffset, sizeof(size_t));
		// Alignment guarantees that the header fits contiguously.
		if(recordSize > ringSize_ - headerSize)
			goto tryAgain;
		auto chunkSize = frg::min(recordSize, maxSize);
		auto preWrapSize = frg::min(ringSize_ - (recordOffset + headerSize), chunkSize);
		memcpy(p, buffer_ + recordOffset + sizeof(size_t), preWrapSize);
		memcpy(p + preWrapSize, buffer_, chunkSize - preWrapSize);

		// Validate the data *after* copying.
		std::atomic_thread_fence(std::memory_order_acquire);
		auto afterPtr = tailPtr_.load(std::memory_order_relaxed);
		if(deqPtr < afterPtr)
			goto tryAgain;

		size_t newPtr = deqPtr + effectiveSize(recordSize);
		return {true, deqPtr, newPtr, chunkSize};
	}

private:
	static constexpr size_t headerSize = sizeof(size_t);
	static constexpr size_t recordAlign = sizeof(size_t);

	size_t effectiveSize(size_t recordSize) {
		return (headerSize + recordSize + recordAlign - 1) & ~(recordAlign - 1);
	}

	frg::ticket_spinlock mutex_;

	// This allows consumers to wait until new records arrive.
	async::recurring_event event_;

	size_t ringSize_;
	char *buffer_;
	std::atomic<uint64_t> tailPtr_{0};
	std::atomic<uint64_t> headPtr_{0};
};

struct SingleContextRecordRing {
	void enqueue(const void *data, size_t recordSize) {
		auto ringSize = size_t{1} << shift_;
		auto p = reinterpret_cast<const char *>(data);
		assert(effectiveSize(recordSize) <= ringSize);

		auto enqPtr = headPtr_.load(std::memory_order_relaxed);

		// Compute the invalidated part of the ring buffer.
		auto invalPtr = tailPtr_.load(std::memory_order_relaxed);
		while(invalPtr + ringSize < enqPtr + headerSize + recordSize) {
			assert(invalPtr < enqPtr);
			auto tailOffset = invalPtr & (ringSize - 1);
			// Alignment guarantees that the header fits contiguously.
			assert(!(tailOffset > ringSize - headerSize));

			size_t tailSize;
			memcpy(&tailSize, buffer_ + tailOffset, sizeof(size_t));
			assert(tailSize <= ringSize);

			invalPtr += effectiveSize(tailSize);
		}

		// Invalidate the ring *before* writing to it.
		assert(!(invalPtr & (recordAlign - 1)));
		tailPtr_.store(invalPtr, std::memory_order_release);

		// Copy to the ring.
		auto recordOffset = enqPtr & (ringSize - 1);
		// Alignment guarantees that the header fits contiguously.
		assert(!(recordOffset > ringSize - headerSize));

		memcpy(buffer_ + recordOffset, &recordSize, sizeof(size_t));
		auto preWrapSize = frg::min(ringSize - (recordOffset + headerSize), recordSize);
		memcpy(buffer_ + recordOffset + sizeof(size_t), p, preWrapSize);
		memcpy(buffer_, p + preWrapSize, recordSize - preWrapSize);

		// Commit the operation *after* writing to the ring.
		auto commitPtr = enqPtr + effectiveSize(recordSize);
		headPtr_.store(commitPtr, std::memory_order_release);
	}

	frg::tuple<bool, uint64_t, uint64_t, size_t>
	dequeueAt(uint64_t deqPtr, void *data, size_t maxSize) {
		auto ringSize = size_t{1} << shift_;
		auto p = reinterpret_cast<char *>(data);

	tryAgain:
		// Find a valid position to dequeue from.
		auto beforePtr = tailPtr_.load(std::memory_order_relaxed);
		if(deqPtr < beforePtr)
			deqPtr = beforePtr;

		auto validPtr = headPtr_.load(std::memory_order_acquire);
		if(deqPtr == validPtr)
			return {false, deqPtr, deqPtr, 0};
		assert(deqPtr < validPtr);

		// Copy from the ring.
		auto recordOffset = deqPtr & (ringSize - 1);
		// Alignment guarantees that the header fits contiguously.
		assert(!(recordOffset > ringSize - headerSize));

		size_t recordSize;
		memcpy(&recordSize, buffer_ + recordOffset, sizeof(size_t));
		// Alignment guarantees that the header fits contiguously.
		if(recordSize > ringSize - headerSize)
			goto tryAgain;
		auto chunkSize = frg::min(recordSize, maxSize);
		auto preWrapSize = frg::min(ringSize - (recordOffset + headerSize), chunkSize);
		memcpy(p, buffer_ + recordOffset + sizeof(size_t), preWrapSize);
		memcpy(p + preWrapSize, buffer_, chunkSize - preWrapSize);

		// Validate the data *after* copying.
		auto afterPtr = tailPtr_.load(std::memory_order_acquire);
		if(deqPtr < afterPtr)
			goto tryAgain;

		size_t newPtr = deqPtr + effectiveSize(recordSize);
		return {true, deqPtr, newPtr, chunkSize};
	}

	uint64_t peekHeadPtr() {
		return headPtr_.load(std::memory_order_relaxed);
	}

private:
	static constexpr size_t headerSize = sizeof(size_t);
	static constexpr size_t recordAlign = sizeof(size_t);

	size_t effectiveSize(size_t recordSize) {
		return (headerSize + recordSize + recordAlign - 1) & ~(recordAlign - 1);
	}

	int shift_ = 16;
	char buffer_[1 << 16];
	std::atomic<uint64_t> tailPtr_{0};
	std::atomic<uint64_t> headPtr_{0};
};

struct ReentrantRecordRing {
	void enqueue(const void *data, size_t recordSize) {
		auto ringSize = size_t{1} << shift_;
		auto p = reinterpret_cast<const char *>(data);
		auto tailRef = std::atomic_ref{tailPtr_};
		auto headRef = std::atomic_ref{headPtr_};
		assert(effectiveSize(recordSize) <= ringSize);

		auto tryEnqueue = [&] () -> bool {
			IseqTransaction iseqTx;

			auto enqPtr = headRef.load(std::memory_order_relaxed);

			// Compute the invalidated part of the ring buffer.
			auto invalPtr = tailRef.load(std::memory_order_relaxed);
			while(invalPtr + ringSize < enqPtr + headerSize + recordSize) {
				assert(invalPtr < enqPtr);
				auto tailOffset = invalPtr & (ringSize - 1);
				// Alignment guarantees that the header fits contiguously.
				assert(!(tailOffset > ringSize - headerSize));

				size_t tailSize;
				// TODO: This does not necessarily need iseq semantics,
				//       but we need to validate the data by checking that the transaction was not interrupted
				//       (otherwise, it could have been overwritten by garbage).
				if(!iseqCopyWeak(&tailSize, buffer_ + tailOffset, sizeof(size_t)))
					return false;
				assert(tailSize <= ringSize);

				invalPtr += effectiveSize(tailSize);
			}

			// Invalidate the ring *before* writing to it.
			assert(!(invalPtr & (recordAlign - 1)));
			std::atomic_thread_fence(std::memory_order_release);
			if (!iseqStore64(&tailPtr_, invalPtr))
				return false;
			std::atomic_thread_fence(std::memory_order_release);

			// Copy to the ring.
			auto recordOffset = enqPtr & (ringSize - 1);
			// Alignment guarantees that the header fits contiguously.
			assert(!(recordOffset > ringSize - headerSize));

			if(!iseqCopyWeak(buffer_ + recordOffset, &recordSize, sizeof(size_t)))
				return false;
			auto preWrapSize = frg::min(ringSize - (recordOffset + headerSize), recordSize);
			if(!iseqCopyWeak(buffer_ + recordOffset + sizeof(size_t), p, preWrapSize))
				return false;
			if(!iseqCopyWeak(buffer_, p + preWrapSize, recordSize - preWrapSize))
				return false;

			// Commit the operation *after* writing to the ring.
			auto commitPtr = enqPtr + effectiveSize(recordSize);
			std::atomic_thread_fence(std::memory_order_release);
			if (!iseqStore64(&headPtr_, commitPtr))
				return false;

			return true;
		};

		while(!tryEnqueue())
			;
	}

	uint64_t peekHeadPtr() {
		return std::atomic_ref{headPtr_}.load(std::memory_order_relaxed);
	}

	frg::tuple<bool, uint64_t, uint64_t, size_t>
	dequeueAt(uint64_t deqPtr, void *data, size_t maxSize) {
		auto ringSize = size_t{1} << shift_;
		auto p = reinterpret_cast<char *>(data);
		auto tailRef = std::atomic_ref{tailPtr_};
		auto headRef = std::atomic_ref{headPtr_};

	tryAgain:
		// Find a valid position to dequeue from.
		// Synchronize with the producer since the head that we load below must not be before the tail.
		auto beforePtr = tailRef.load(std::memory_order_acquire);
		if(deqPtr < beforePtr)
			deqPtr = beforePtr;

		auto validPtr = headRef.load(std::memory_order_acquire);
		if(deqPtr == validPtr)
			return {false, deqPtr, deqPtr, 0};
		assert(deqPtr < validPtr);

		// Copy from the ring.
		auto recordOffset = deqPtr & (ringSize - 1);
		// Alignment guarantees that the header fits contiguously.
		assert(!(recordOffset > ringSize - headerSize));

		size_t recordSize;
		memcpy(&recordSize, buffer_ + recordOffset, sizeof(size_t));
		// Alignment guarantees that the header fits contiguously.
		if(recordSize > ringSize - headerSize)
			goto tryAgain;
		auto chunkSize = frg::min(recordSize, maxSize);
		auto preWrapSize = frg::min(ringSize - (recordOffset + headerSize), chunkSize);
		memcpy(p, buffer_ + recordOffset + sizeof(size_t), preWrapSize);
		memcpy(p + preWrapSize, buffer_, chunkSize - preWrapSize);

		// Validate the data *after* copying.
		std::atomic_thread_fence(std::memory_order_acquire);
		auto afterPtr = tailRef.load(std::memory_order_relaxed);
		if(deqPtr < afterPtr)
			goto tryAgain;

		size_t newPtr = deqPtr + effectiveSize(recordSize);
		return {true, deqPtr, newPtr, chunkSize};
	}

private:
	static constexpr size_t headerSize = sizeof(size_t);
	static constexpr size_t recordAlign = sizeof(size_t);

	size_t effectiveSize(size_t recordSize) {
		return (headerSize + recordSize + recordAlign - 1) & ~(recordAlign - 1);
	}

	int shift_ = 16;
	char buffer_[1 << 16]{};
	// tailPtr_ and headPtr_ may be modified by reentrant contexts. Access through atomic_ref.
	uint64_t tailPtr_{0};
	uint64_t headPtr_{0};
};

} // namespace thor
