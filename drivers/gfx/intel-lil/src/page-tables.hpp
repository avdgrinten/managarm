#pragma once

#include <array>
#include <memory>
#include <span>
#include <stddef.h>
#include <stdint.h>
#include <vector>

#include <arch/dma_pool.hpp>
#include <async/result.hpp>
#include <helix/memory.hpp>

// A piece of memory that is contiguous for the GPU.
struct MemoryRun {
	uint64_t address;
	uint64_t size;
};

struct PageAttributes {
	uint8_t patIndex = 0;
	bool writable = true;
	// Reads return zeros and writes have no effect; there is no memory behind the page.
	bool null = false;
};

struct PageTable {
	static constexpr size_t numEntries = 512;

	uint64_t address = 0;
	// Uncached, so that only the copy below is read.
	uint64_t *mapping = nullptr;
	std::array<uint64_t, numEntries> entries{};
	// What entries are where nothing is mapped.
	uint64_t emptyEntry = 0;
	size_t numUsed = 0;
	// The tables that the entries refer to. Empty at the lowest level.
	std::vector<std::unique_ptr<PageTable>> children;
};

// What changes of page tables leave behind.
struct StaleEntries {
	// The part of the address space for which the GPU may remember old entries. If the entry for a
	// table or for a large page has changed, this includes all that it had mapped. Linux: xe_pt.c,
	// xe_pt_update_ops_rfence_interval()
	uint64_t start = ~uint64_t{0};
	uint64_t end = 0;
	// The tables that are not needed anymore. They must not be freed before the GPU has forgotten
	// the entries.
	std::vector<std::unique_ptr<PageTable>> tables;
};

// The memory of page tables, which is reused but never given back.
class PageTablePool {
public:
	PageTablePool(arch::dma_realm &realm, arch::dma_space &space) : realm_{realm}, space_{space} {}

	// Returns a table whose entries are all empty.
	async::result<std::unique_ptr<PageTable>> allocate(uint64_t emptyEntry);
	// Takes back a table that the GPU does not access anymore, with all tables below it.
	async::result<void> free(std::unique_ptr<PageTable> table);

	size_t numUsed() const { return numTables_ - free_.size(); }

private:
	struct Chunk {
		helix::UniqueDescriptor memory;
		arch::imported_dma_buffer pages;
	};

	async::result<void> addChunk();

	arch::dma_realm &realm_;
	arch::dma_space &space_;
	std::vector<Chunk> chunks_;
	size_t numTables_ = 0;
	std::vector<std::unique_ptr<PageTable>> free_;
};

// The page tables of an address space. All addresses and sizes are multiples of the page size. No
// two calls may overlap. The GPU can use the tables all the time, but it may use old entries until
// its TLB is invalidated.
class PageTables {
public:
	static constexpr unsigned int addressBits = 48;
	static constexpr unsigned int numLevels = 5;
	static constexpr uint64_t pageSize = 0x1000;

	// How many tables a call of map() or mapNull() for that size can allocate.
	static uint64_t maxTablesFor(uint64_t size, bool null);

	// With scratch pages, everything that is not mapped consists of null pages. The GPU remembers
	// these, so that it does not see new mappings before its TLB is invalidated.
	static async::result<PageTables> create(PageTablePool &pool, bool scratchPages);

	// What the root would be as an entry of another table.
	uint64_t rootEntry() const;

	// Maps memory at address, where nothing is mapped yet.
	async::result<void>
	map(uint64_t address, std::span<const MemoryRun> runs, PageAttributes attributes);
	// Like map(), but with null pages. The attributes are those of null pages as well.
	async::result<void> mapNull(uint64_t address, uint64_t size);

	// Adds the old entries to stale.
	async::result<void> unmap(uint64_t address, uint64_t size, StaleEntries &stale);

	// Gives up all tables. The GPU must not use the address space anymore.
	async::result<void> destroy();

private:
	explicit PageTables(PageTablePool &pool);

	async::result<void> mapRun(uint64_t address, MemoryRun run, PageAttributes attributes);
	// Clears the entries for the addresses from start to end in a table that maps those from base
	// on.
	async::result<void> clear(
	    PageTable &table,
	    unsigned int level,
	    uint64_t base,
	    uint64_t start,
	    uint64_t end,
	    StaleEntries &stale
	);
	// Replaces a large page by a table with smaller ones.
	async::result<void> split(PageTable &table, unsigned int level, size_t index);
	async::result<std::unique_ptr<PageTable>> allocateTable(unsigned int level);

	PageTablePool *pool_;
	std::unique_ptr<PageTable> root_;
	// What empty entries are, by the level of the table.
	std::array<uint64_t, numLevels> emptyEntries_{};
	// What empty entries of the upper levels refer to: tables that only have empty entries.
	std::vector<std::unique_ptr<PageTable>> scratchTables_;
};
