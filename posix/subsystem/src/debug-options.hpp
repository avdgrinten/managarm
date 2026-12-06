#pragma once

namespace {
	constexpr bool logRequests = false;
	constexpr bool logPaths = false;
	constexpr bool logSignals = false;
	constexpr bool logCleanup = false;
	constexpr bool logPageFaults = false;

	constexpr bool dumpCores = false;
}

// Set by posix.debug-faults on the kernel command line before posix-init starts.
extern bool debugFaults;
