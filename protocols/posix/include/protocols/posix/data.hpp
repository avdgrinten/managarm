#pragma once

#include <hel.h>

namespace posix {

struct ThreadPage {
	// Signal delivery protocol between mlibc's SignalGuard and the posix server.
	//   0: No SignalGuard is active. Signals are raised immediately.
	//   1: A SignalGuard is active. Signals must not be raised.
	//   2: A SignalGuard is active. A signal has been accepted but not raised yet.
	//      The SignalGuard's exit path must invoke superSigRaise to enter the signal handler.
	//      While the flag is 2, in-flight cancellable operations must be cancelled so that the
	//      SignalGuard region can end (returning EINTR as appropriate).
	//
	// mlibc stores 1 on SignalGuard entry and atomically exchanges to zero on SignalGuard exit.
	// posix-subsystem performs the 1 -> 2 transition while the thread is interrupted
	// and alerts the queue to cancel waits that have already passed their SignalGuard checks.
	unsigned int globalSignalFlag;
	HelHandle queueHandle;
};

// Personalities of file descriptors, stored in FdSlot::fdPersonality.
// They select how a descriptor's lane has to be talked to (e.g., to disambiguate ioctl requests).
enum FdPersonality {
	fdPersonalityDefault = 1,
	// DRM device of virtio-gpu: driver ioctls are DRM_IOCTL_VIRTGPU_* (see fs.bragi's DrmVirtgpu*).
	fdPersonalityDrmVirtgpu = 2,
	// DRM device of an Intel GPU: driver ioctls are DRM_IOCTL_XE_* (see fs.bragi's DrmXe*).
	fdPersonalityDrmXe = 3,
};

// One entry of the shared file descriptor table. The sequence number acts as a
// seqlock so that readers can observe a consistent descriptor while it is updated.
struct FdSlot {
	uint64_t sequence;
	HelHandle handle;
	uint64_t fdPersonality;
	uint64_t reserved;
};

struct ManagarmProcessData {
	HelHandle posixLane;
	HelHandle mbusLane;
	ThreadPage *threadPage;
	FdSlot *fileTable;
	size_t fileTableSize;
	void *clockTrackerPage;
	HelHandle hierarchyHandle;
};

} // namespace posix
