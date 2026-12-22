#pragma once

namespace thor {

enum class [[nodiscard]] Error {
	success,
	illegalArgs,
	illegalObject,
	illegalState,
	outOfBounds,
	cancelled,
	futexRace,
	bufferTooSmall,
	threadExited,
	transmissionMismatch,
	laneShutdown,
	endOfLane,
	dismissed,
	fault,
	// The address is mapped but the memory object does not provide a page for it.
	noBacking,
	remoteFault,
	noMemory,
	noHardwareSupport,
	alreadyExists,
	badPermissions,
	noDescriptor,
	badDescriptor,
	badRights,
	noHandleSlots,
	deadUniverse,
	rankViolation,
	unsupportedOperation,
	other,
	// Internal error: the remote has violated the IPC protocol.
	hardwareBroken,
	protocolViolation,
	spuriousOperation,
};

} // namespace thor
