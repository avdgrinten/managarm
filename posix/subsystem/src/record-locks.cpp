#include <algorithm>

#include "record-locks.hpp"

std::optional<RecordLock> RecordLockManager::test(const RecordLock &request) {
	std::lock_guard guard{mutex_};
	if(auto conflict = findConflict_(request))
		return *conflict;
	return std::nullopt;
}

// TODO: Detect deadlocks and return EDEADLK, like Linux does for locks that are owned by processes.
async::result<Error> RecordLockManager::lock(RecordLock request, bool wait,
		async::cancellation_token ct) {
	while(true) {
		uint64_t seenSequence;
		bool conflict;
		bool replaced = false;
		{
			std::lock_guard guard{mutex_};

			// TODO: Use async::sequenced_event::current_sequence() once it exists.
			seenSequence = unlockEvent_.next_sequence() - 1;

			conflict = findConflict_(request);
			if(!conflict) {
				replaced = carve_(request.owner, request.first, request.last);

				// Coalesce with adjacent locks.
				std::erase_if(locks_, [&](const RecordLock &lock) {
					if(lock.owner != request.owner || lock.exclusive != request.exclusive)
						return false;
					if(lock.last < request.first && lock.last + 1 == request.first) {
						request.first = lock.first;
						return true;
					}
					if(request.last < lock.first && request.last + 1 == lock.first) {
						request.last = lock.last;
						return true;
					}
					return false;
				});

				locks_.insert(std::ranges::upper_bound(locks_, request.first, {},
						&RecordLock::first), request);
			}
		}

		if(!conflict) {
			// Replacing an exclusive lock by a shared one unblocks waiters.
			if(replaced)
				unlockEvent_.raise();
			co_return Error::success;
		}

		if(!wait)
			co_return Error::wouldBlock;

		co_await unlockEvent_.async_wait(seenSequence, ct);
		if(ct.is_cancellation_requested())
			co_return Error::interrupted;
	}
}

void RecordLockManager::unlock(const void *owner, int64_t first, int64_t last) {
	bool removed;
	{
		std::lock_guard guard{mutex_};
		removed = carve_(owner, first, last);
	}
	if(removed)
		unlockEvent_.raise();
}

const RecordLock *RecordLockManager::findConflict_(const RecordLock &request) {
	for(auto &lock : locks_) {
		if(lock.owner == request.owner)
			continue;
		if(lock.last < request.first || request.last < lock.first)
			continue;
		if(lock.exclusive || request.exclusive)
			return &lock;
	}
	return nullptr;
}

bool RecordLockManager::carve_(const void *owner, int64_t first, int64_t last) {
	auto affected = [&](const RecordLock &lock) {
		return lock.owner == owner && first <= lock.last && lock.first <= last;
	};
	if(std::ranges::none_of(locks_, affected))
		return false;

	std::vector<RecordLock> remaining;
	remaining.reserve(locks_.size() + 1);
	for(auto &lock : locks_) {
		if(!affected(lock)) {
			remaining.push_back(lock);
			continue;
		}
		if(lock.first < first) {
			remaining.push_back(lock);
			remaining.back().last = first - 1;
		}
		if(last < lock.last) {
			remaining.push_back(lock);
			remaining.back().first = last + 1;
		}
	}
	std::ranges::stable_sort(remaining, {}, &RecordLock::first);
	locks_ = std::move(remaining);
	return true;
}
