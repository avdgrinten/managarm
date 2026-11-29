#include <signal.h>
#include <stdio.h>
#include <optional>
#include <print>
#include <utility>
#include <variant>

#include <async/algorithm.hpp>
#include <async/basic.hpp>
#include <async/oneshot-event.hpp>
#include <hel-syscalls.h>
#include <hel.h>
#include <helix/ipc.hpp>
#include <helix/timer.hpp>

#include "oom.hpp"
#include "process.hpp"

namespace {

// Time for which an allocation must be stalled before we kill a process.
// Memory that is freed concurrently (e.g., by exiting processes) can end the stall.
constexpr uint64_t stallGraceNs = 1'000'000'000;
// Time that we wait for a victim to terminate before we look for another one.
constexpr uint64_t killTimeoutNs = 5'000'000'000;

struct Victim {
	std::shared_ptr<ThreadGroup> group;
	std::string path;
	size_t chargedBytes;
};

// Picks the process that has the most memory charged to it.
// CoW pages are charged to both sides of a fork(), so a fresh child weighs as much as its parent.
std::optional<Victim> selectVictim() {
	std::optional<Victim> victim;

	for(auto &group : ThreadGroup::allThreadGroups()) {
		// Groups that are terminating already are about to free their memory.
		if(group->pid() == 1
				|| !std::holds_alternative<std::monostate>(group->terminationState()))
			continue;

		// Threads that terminated do not have a context anymore.
		std::shared_ptr<Process> thread;
		std::shared_ptr<VmContext> vmContext;
		for(auto &candidate : group->threads()) {
			vmContext = candidate->vmContext();
			if(vmContext) {
				thread = candidate;
				break;
			}
		}
		if(!vmContext)
			continue;

		HelHierarchyStats stats;
		HEL_CHECK(helQueryHierarchy(vmContext->getHierarchy().getHandle(), &stats));
		auto chargedBytes = stats.chargedMemory + stats.chargedSwap;
		if(!victim || chargedBytes > victim->chargedBytes)
			victim = Victim{group, thread->path(), chargedBytes};
	}

	return victim;
}

async::detached killGroup(std::shared_ptr<ThreadGroup> group,
		std::shared_ptr<async::oneshot_event> done) {
	co_await group->terminateGroup(TerminationBySignal{SIGKILL});
	done->raise();
}

// Kills processes until the kernel does not stall on allocations of POSIX processes anymore.
async::result<void> resolveStall() {
	bool loggedNoVictim = false;

	while(true) {
		HelHierarchyStats stats;
		HEL_CHECK(helQueryHierarchy(rootHierarchy(), &stats));
		if(!stats.stalledShortfall)
			co_return;
		if(stats.stalledNanos < stallGraceNs) {
			co_await helix_ng::sleepFor(stallGraceNs - stats.stalledNanos);
			continue;
		}

		auto victim = selectVictim();
		if(!victim) {
			if(!std::exchange(loggedNoVictim, true)) {
				std::println("posix: Out of memory: no process to kill, shortfall {} KiB"
						" at floor {} KiB",
						stats.stalledShortfall >> 10, stats.stalledFloor >> 10);
				fflush(stdout);
			}
			// The kernel does not repeat its report, so we need to look for new processes here.
			co_await helix_ng::sleepFor(stallGraceNs);
			continue;
		}
		std::println("posix: Out of memory: killing process {} ({}), {} KiB charged,"
				" shortfall {} KiB at floor {} KiB",
				victim->group->pid(), victim->path, victim->chargedBytes >> 10,
				stats.stalledShortfall >> 10, stats.stalledFloor >> 10);
		fflush(stdout);

		// Termination waits for all threads of the group, but threads that wait for memory
		// within the kernel do not terminate.
		auto done = std::make_shared<async::oneshot_event>();
		killGroup(std::move(victim->group), done);
		co_await async::race_and_cancel(
			async::lambda([&](async::cancellation_token c) -> async::result<void> {
				co_await helix_ng::sleepFor(killTimeoutNs, c);
			}),
			async::lambda([&](async::cancellation_token c) -> async::result<void> {
				co_await done->wait(c);
			})
		);

		// The kernel frees the memory of the victim asynchronously.
		co_await helix_ng::sleepFor(stallGraceNs);
	}
}

} // anonymous namespace

async::detached serveMemoryPressure() {
	uint64_t sequence = 0;

	while(true) {
		// The kernel reports each stalled allocation only once; resolveStall() polls from there on.
		auto result = co_await helix_ng::awaitPressure(
				helix::BorrowedDescriptor{rootHierarchy()}, sequence);
		HEL_CHECK(result.error());
		sequence = result.sequence();

		co_await resolveStall();
	}
}
