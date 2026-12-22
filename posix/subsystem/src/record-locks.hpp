#pragma once

#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <vector>

#include <async/cancellation.hpp>
#include <async/result.hpp>
#include <async/sequenced-event.hpp>
#include <sys/types.h>

#include "file.hpp"

// Largest offset that can be locked; locks up to this offset also cover all data that is appended.
inline constexpr int64_t recordLockMaxOffset = std::numeric_limits<int64_t>::max();

struct RecordLock {
	// FileContext or (for OFD locks) File. Only used to compare for identity.
	const void *owner;
	// Reported by F_GETLK; -1 for OFD locks.
	pid_t pid;
	bool exclusive;
	int64_t first;
	// Inclusive.
	int64_t last;
};

// Byte range locks of a file (i.e., the locks taken by fcntl(F_SETLK) and fcntl(F_OFD_SETLK)).
struct RecordLockManager {
	// Returns the first lock that conflicts with the given one.
	std::optional<RecordLock> test(const RecordLock &request);

	// Replaces all locks of the owner in the range.
	// If wait is false, fails with Error::wouldBlock on conflicts.
	async::result<Error> lock(RecordLock request, bool wait, async::cancellation_token ct = {});

	// As this can resume waiters inline, it must be called without holding any locks.
	void unlock(const void *owner, int64_t first = 0, int64_t last = recordLockMaxOffset);

private:
	const RecordLock *findConflict_(const RecordLock &request);
	// Removes the range from the owner's locks. Returns false if there was nothing to remove.
	bool carve_(const void *owner, int64_t first, int64_t last);

	std::mutex mutex_;
	// Raised whenever a waiter may be able to make progress.
	async::sequenced_event unlockEvent_;

	// Sorted by RecordLock::first. Locks of the same owner never overlap.
	// Protected by mutex_.
	std::vector<RecordLock> locks_;
};
