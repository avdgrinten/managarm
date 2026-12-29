#pragma once

#include <expected>
#include <initializer_list>
#include <print>
#include <source_location>

#include <hel.h>

#include <core/logging.hpp>

enum class [[nodiscard]] ServerIpcError {
	serverGone, ///< The server closed the lane or the conversation (e.g. since it exited)
	notSupported, ///< The server dismissed the request
	cancelled, ///< Our own end of the lane was shut down
	protocolViolation, ///< The server violated the IPC protocol
};

//! Checks the result of an IPC action on a conversation that we offered to a server.
//!
//! This is the counterpart of checkClientIpc() for the calling side.
//! Errors that the server can provoke are returned as ServerIpcError (and logged if the server
//! violated the protocol). All other errors are bugs in the caller and panic.
inline std::expected<void, ServerIpcError>
checkServerIpc(HelError error, std::source_location loc = std::source_location::current()) {
	switch(error) {
	case kHelErrNone:
		return {};
	case kHelErrEndOfLane:
		return std::unexpected{ServerIpcError::serverGone};
	case kHelErrDismissed:
		return std::unexpected{ServerIpcError::notSupported};
	case kHelErrLaneShutdown:
		return std::unexpected{ServerIpcError::cancelled};
	case kHelErrTransmissionMismatch:
	case kHelErrBufferTooSmall:
	case kHelErrRemoteFault:
	// The server pushed a descriptor with fewer rights than we pull.
	case kHelErrBadRights:
		std::println("{}:{}: IPC error from server: {}",
				loc.file_name(), loc.line(), _helErrorString(error));
		return std::unexpected{ServerIpcError::protocolViolation};
	default:
		logPanic("{}:{}: Unexpected IPC error: {}",
				loc.file_name(), loc.line(), _helErrorString(error));
	}
}

//! Checks the results of several IPC actions of the same conversation.
//!
//! Errors must be passed in the order of the actions: the first failure determines the result
//! since later actions often only fail as a consequence of it.
inline std::expected<void, ServerIpcError>
checkServerIpc(std::initializer_list<HelError> errors,
		std::source_location loc = std::source_location::current()) {
	for(auto error : errors) {
		if(auto res = checkServerIpc(error, loc); !res)
			return res;
	}
	return {};
}
