#include <algorithm>
#include <cassert>
#include <iterator>
#include <utility>

#include <frg/mutex.hpp>

#include "address-space.hpp"

// Linux v7.3: drivers/gpu/drm/xe/xe_vm.c

AddressSpace::AddressSpace(
    uint32_t id, PageTablePool &pool, PageTables tables, Operations operations, bool scratchPages
)
: id_{id},
  pool_{pool},
  tables_{std::move(tables)},
  operations_{std::move(operations)},
  hasScratchPages_{scratchPages} {}

async::result<std::unique_ptr<AddressSpace>>
AddressSpace::create(uint32_t id, PageTablePool &pool, Operations operations, bool scratchPages) {
	auto tables = co_await PageTables::create(pool, scratchPages);
	co_return std::unique_ptr<AddressSpace>{
	    new AddressSpace{id, pool, std::move(tables), std::move(operations), scratchPages}
	};
}

async::result<void> AddressSpace::bind(std::vector<BindOperation> operations) {
	co_await mutex_.async_lock();
	frg::unique_lock lock{frg::adopt_lock, mutex_};

	Unbound unbound;
	for (auto &operation : operations)
		co_await std::visit([&](auto &o) { return apply(o, unbound); }, operation);

	// New entries need no invalidation: the GPU does not remember that nothing was mapped, and it
	// forgets scratch pages before each job.
	if (unbound.stale.start < unbound.stale.end)
		co_await release(unbound);
}

// Linux: xe_vm_close()
async::result<bool> AddressSpace::destroy() {
	co_await mutex_.async_lock();
	frg::unique_lock lock{frg::adopt_lock, mutex_};

	Unbound unbound;
	co_await unbindRange(0, size, unbound);
	unbound.stale.start = 0;
	unbound.stale.end = size;
	if (!co_await release(unbound))
		co_return false;
	co_await tables_.destroy();
	co_return true;
}

async::result<bool> AddressSpace::release(Unbound &unbound) {
	if (!co_await operations_.invalidate(id_, unbound.stale.start, unbound.stale.end)) {
		// The memory of the tables stays with the pool, which does not reuse it.
		operations_.leak(std::move(unbound.buffers));
		co_return false;
	}
	for (auto &table : unbound.stale.tables)
		co_await pool_.free(std::move(table));
	co_return true;
}

async::result<void> AddressSpace::apply(BindMemory &operation, Unbound &unbound) {
	co_await unbindRange(operation.address, operation.size, unbound);
	auto runs = operations_.memoryRuns(*operation.bo, operation.offset, operation.size);
	co_await tables_.map(operation.address, runs, operation.attributes);
	ranges_.emplace(
	    operation.address,
	    Range{.size = operation.size, .bo = std::move(operation.bo), .offset = operation.offset}
	);
}

async::result<void> AddressSpace::apply(BindNull &operation, Unbound &unbound) {
	co_await unbindRange(operation.address, operation.size, unbound);
	co_await tables_.mapNull(operation.address, operation.size);
	ranges_.emplace(operation.address, Range{.size = operation.size, .bo = nullptr, .offset = 0});
}

async::result<void> AddressSpace::apply(Unbind &operation, Unbound &unbound) {
	co_await unbindRange(operation.address, operation.size, unbound);
}

async::result<void> AddressSpace::apply(UnbindBuffer &operation, Unbound &unbound) {
	std::vector<std::pair<uint64_t, uint64_t>> bound;
	for (const auto &[address, range] : ranges_) {
		if (range.bo == operation.bo)
			bound.emplace_back(address, range.size);
	}
	for (auto [address, size] : bound)
		co_await unbindRange(address, size, unbound);
}

async::result<void> AddressSpace::unbindRange(uint64_t address, uint64_t size, Unbound &unbound) {
	const uint64_t end = address + size;

	auto it = ranges_.upper_bound(address);
	if (it != ranges_.begin() && std::prev(it)->first + std::prev(it)->second.size > address)
		--it;
	while (it != ranges_.end() && it->first < end) {
		const uint64_t rangeStart = it->first;
		auto range = std::move(it->second);
		it = ranges_.erase(it);

		const uint64_t rangeEnd = rangeStart + range.size;
		const uint64_t cutStart = std::max(address, rangeStart);
		const uint64_t cutEnd = std::min(end, rangeEnd);
		co_await tables_.unmap(cutStart, cutEnd - cutStart, unbound.stale);

		if (rangeStart < cutStart)
			ranges_.emplace(
			    rangeStart,
			    Range{.size = cutStart - rangeStart, .bo = range.bo, .offset = range.offset}
			);
		if (cutEnd < rangeEnd)
			ranges_.emplace(
			    cutEnd,
			    Range{
			        .size = rangeEnd - cutEnd,
			        .bo = range.bo,
			        .offset = range.offset + (cutEnd - rangeStart)
			    }
			);
		if (range.bo)
			unbound.buffers.push_back(std::move(range.bo));
	}
}
