#pragma once

#include <async/result.hpp>
#include <string>

#include "reactor.hpp"

// Starts NVMe-oF once the network link to the NVMe-oF server is up.
// netserver is the mbus ID of netserver, server is the address of the NVMe-oF server.
async::result<void> startNvmeOf(Reactor &reactor, std::string netserver, std::string server);
