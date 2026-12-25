#pragma once

#include <functional>
#include <map>
#include <memory>
#include <stdint.h>
#include <variant>
#include <vector>

#include <async/mutex.hpp>
#include <async/result.hpp>
#include <core/drm/core.hpp>

#include "engine-context.hpp"
#include "page-tables.hpp"

// Changes of an address space. All addresses, offsets and sizes are multiples of the page size.
// Both ways to bind replace what was bound to the range before.
struct BindMemory {
	uint64_t address;
	uint64_t size;
	std::shared_ptr<drm_core::BufferObject> bo;
	uint64_t offset;
	PageAttributes attributes;
};
struct BindNull {
	uint64_t address;
	uint64_t size;
};
struct Unbind {
	uint64_t address;
	uint64_t size;
};
struct UnbindBuffer {
	std::shared_ptr<drm_core::BufferObject> bo;
};
using BindOperation = std::variant<BindMemory, BindNull, Unbind, UnbindBuffer>;

// An address space of a client. It keeps the buffers alive that are bound to it.
class AddressSpace {
public:
	static constexpr uint64_t size = uint64_t{1} << PageTables::addressBits;

	struct Operations {
		// Returns where the memory of a part of the buffer is.
		std::function<
		    std::vector<MemoryRun>(drm_core::BufferObject &bo, uint64_t offset, uint64_t size)>
		    memoryRuns;
		// Makes the GPU forget the entries from start to end; false if that fails.
		std::function<async::result<bool>(uint32_t id, uint64_t start, uint64_t end)> invalidate;
		// Takes buffers that the GPU may still access, as an invalidation has failed.
		std::function<void(std::vector<std::shared_ptr<drm_core::BufferObject>> buffers)> leak;
	};

	static async::result<std::unique_ptr<AddressSpace>>
	create(uint32_t id, PageTablePool &pool, Operations operations, bool scratchPages);

	uint32_t id() const { return id_; }
	ContextAddressSpace forContext() const {
		return {.root = tables_.rootEntry(), .id = id_, .invalidateBeforeJobs = hasScratchPages_};
	}

	// Applies the operations in order. The jobs that start once this returns use the result.
	async::result<void> bind(std::vector<BindOperation> operations);

	// Unbinds everything, once no context uses the address space anymore. Returns false if the GPU
	// may still have entries of it, so that the ID cannot be used again.
	async::result<bool> destroy();

private:
	struct Range {
		uint64_t size;
		// Null for null pages.
		std::shared_ptr<drm_core::BufferObject> bo;
		uint64_t offset;
	};

	// What is not bound anymore. The GPU may use it until its TLB is invalidated.
	struct Unbound {
		StaleEntries stale;
		std::vector<std::shared_ptr<drm_core::BufferObject>> buffers;
	};

	AddressSpace(
	    uint32_t id,
	    PageTablePool &pool,
	    PageTables tables,
	    Operations operations,
	    bool scratchPages
	);

	async::result<void> apply(BindMemory &operation, Unbound &unbound);
	async::result<void> apply(BindNull &operation, Unbound &unbound);
	async::result<void> apply(Unbind &operation, Unbound &unbound);
	async::result<void> apply(UnbindBuffer &operation, Unbound &unbound);

	async::result<void> unbindRange(uint64_t address, uint64_t size, Unbound &unbound);
	// Invalidates the TLB for the range and frees what the GPU does not use anymore; false if that
	// fails.
	async::result<bool> release(Unbound &unbound);

	const uint32_t id_;
	PageTablePool &pool_;
	PageTables tables_;
	Operations operations_;
	const bool hasScratchPages_;

	// Held during bind(), until old entries are not used anymore.
	async::mutex mutex_;
	// By the address.
	std::map<uint64_t, Range> ranges_;
};
