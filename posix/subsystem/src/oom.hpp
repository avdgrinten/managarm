#pragma once

#include <async/basic.hpp>

// Kills processes when the kernel stalls on allocations of POSIX processes (i.e., out of memory).
async::detached serveMemoryPressure();
