#pragma once

#include "process.hpp"

// Serves GDB for a process that is halted in its observation loop and returns once ct is
// cancelled. Only one server runs at a time; further callers only wait for the cancellation.
async::result<void> runGdbServer(Process *process, async::cancellation_token ct);
