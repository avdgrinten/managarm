#include <algorithm>
#include <atomic>
#include <cassert>
#include <immintrin.h>
#include <utility>

#include <core/process-data.hpp>
#include <hel-syscalls.h>
#include <hel.h>
#include <helix/timer.hpp>

#include "page-tables.hpp"

// Linux v7.3: drivers/gpu/drm/xe/xe_pt.c for the tables, and xe_vm.c for their entries

namespace {

// Tables of the lowest level, 0, have entries for pages of 4 KiB. Linux: xe_pci.c, ptl_desc,
// vm_max_level
constexpr unsigned int rootLevel = PageTables::numLevels - 1;
// Entries up to this level can refer to pages instead of tables. Linux: xe_pt.c, MAX_HUGEPTE_LEVEL
constexpr unsigned int maxPageLevel = 2;

constexpr size_t tableSize = PageTable::numEntries * sizeof(uint64_t);
constexpr size_t chunkSize = 0x10000;

// Bits of the entries. Linux: regs/xe_gtt_defs.h
constexpr uint64_t present = 1u << 0;
constexpr uint64_t writable = 1u << 1;
constexpr uint64_t patBit0 = 1u << 3;
constexpr uint64_t patBit1 = 1u << 4;
constexpr uint64_t patBit2 = 1u << 7;
// Entries for large pages have these at bit 7 and at bit 12.
constexpr uint64_t largePage = 1u << 7;
constexpr uint64_t largePatBit2 = 1u << 12;
constexpr uint64_t nullPage = 1u << 9;
// Without this, atomic operations fault.
constexpr uint64_t atomicsEnabled = 1u << 10;
constexpr uint64_t patBit4 = uint64_t{1} << 61;
constexpr uint64_t patBit3 = uint64_t{1} << 62;

// The GPU does not snoop when it reads tables, so they are uncached for it and for the CPU. Linux:
// xe_vm.c, pde_pat_index()
constexpr uint64_t tableEntryFlags = present | writable | patBit0 | patBit1;

// Linux: xe_pt.c, __xe_pt_empty_pte(), with XE_CACHE_WB
constexpr PageAttributes scratchAttributes{.patIndex = 2, .null = true};

constexpr unsigned int shiftOf(unsigned int level) { return 12 + 9 * level; }
// The size of what an entry maps.
constexpr uint64_t sizeOf(unsigned int level) { return uint64_t{1} << shiftOf(level); }

constexpr size_t indexOf(uint64_t address, unsigned int level) {
	return (address >> shiftOf(level)) % PageTable::numEntries;
}

// Linux: xe_vm.c, xelp_pte_encode_vma(), and xe_pt.c, xe_atomic_for_system()
uint64_t pageEntry(uint64_t address, unsigned int level, PageAttributes attributes) {
	auto flag = [](bool set, uint64_t bit) { return set ? bit : 0; };
	auto pat = attributes.patIndex;
	return address | present | flag(attributes.writable, writable) | flag(pat & 1, patBit0)
	       | flag(pat & 2, patBit1) | flag(pat & 4, level ? largePatBit2 : patBit2)
	       | flag(pat & 8, patBit3) | flag(pat & 16, patBit4) | flag(level, largePage)
	       | (attributes.null ? nullPage : atomicsEnabled);
}

// Returns the entry for the first of the pages of the next lower level that a large page consists
// of.
uint64_t smallerEntry(uint64_t entry, unsigned int level) {
	assert(level);
	if (level > 1)
		return entry;
	auto smaller = entry & ~(largePage | largePatBit2);
	return entry & largePatBit2 ? smaller | patBit2 : smaller;
}

// Lets the server handle events while it writes many entries. Without this, nothing else would run,
// as resuming a coroutine takes precedence.
class Pacer {
public:
	async::result<void> wrote(size_t numEntries) {
		written_ += numEntries;
		if (written_ < maxBurst)
			co_return;
		written_ = 0;
		co_await helix::sleepFor(1);
	}

private:
	static constexpr size_t maxBurst = 0x4000;

	size_t written_ = 0;
};

// Shared by all address spaces, as many short changes in a row add up as well.
Pacer pacer;

// Makes sure that the GPU sees earlier writes to tables no later than what follows.
void flushWrites() { _mm_sfence(); }

void setEntry(PageTable &table, size_t index, uint64_t entry) {
	table.numUsed += (entry != table.emptyEntry) - (table.entries[index] != table.emptyEntry);
	table.entries[index] = entry;
	std::atomic_ref{table.mapping[index]}.store(entry, std::memory_order_relaxed);
}

void setChild(PageTable &table, size_t index, std::unique_ptr<PageTable> child) {
	flushWrites();
	setEntry(table, index, child->address | tableEntryFlags);
	table.children[index] = std::move(child);
}

} // namespace

async::result<std::unique_ptr<PageTable>> PageTablePool::allocate(uint64_t emptyEntry) {
	while (free_.empty())
		co_await addChunk();
	auto table = std::move(free_.back());
	free_.pop_back();
	if (table->emptyEntry != emptyEntry) {
		for (size_t i = 0; i < PageTable::numEntries; i++)
			setEntry(*table, i, emptyEntry);
		table->emptyEntry = emptyEntry;
		table->numUsed = 0;
		co_await pacer.wrote(PageTable::numEntries);
	}
	co_return table;
}

async::result<void> PageTablePool::free(std::unique_ptr<PageTable> table) {
	for (auto &child : table->children) {
		if (child)
			co_await free(std::move(child));
	}
	table->children.clear();
	co_await pacer.wrote(table->numUsed);
	for (size_t i = 0; table->numUsed; i++) {
		if (table->entries[i] != table->emptyEntry)
			setEntry(*table, i, table->emptyEntry);
	}
	free_.push_back(std::move(table));
}

async::result<void> PageTablePool::addChunk() {
	HelHandle handle;
	HEL_CHECK(helAllocateMemory(
	    core::getProcessHierarchy(), chunkSize, kHelAllocWriteCombine, nullptr, &handle
	));
	Chunk chunk{.memory = helix::UniqueDescriptor{handle}, .pages = {}};
	chunk.pages = realm_.importMemory(helix::BorrowedDescriptor{chunk.memory}, 0, chunkSize);
	auto view = chunk.pages.view();
	co_await space_.ensure_mapped(view);

	for (size_t offset = 0; offset < chunkSize; offset += tableSize) {
		auto table = std::make_unique<PageTable>();
		table->address = space_.iova_of(view.subview(offset, tableSize));
		table->mapping =
		    reinterpret_cast<uint64_t *>(static_cast<std::byte *>(view.data()) + offset);
		free_.push_back(std::move(table));
		numTables_++;
	}
	chunks_.push_back(std::move(chunk));
}

PageTables::PageTables(PageTablePool &pool) : pool_{&pool} {}

uint64_t PageTables::maxTablesFor(uint64_t size, bool null) {
	uint64_t count = 0;
	for (unsigned int level = 0; level < rootLevel; level++) {
		// Null pages are as large as possible, except at both ends.
		bool onlyAtEnds = null && level < maxPageLevel;
		count += 2 + (onlyAtEnds ? 0 : size / sizeOf(level + 1));
	}
	return count;
}

// Linux: xe_vm.c, xe_vm_create_scratch()
async::result<PageTables> PageTables::create(PageTablePool &pool, bool scratchPages) {
	PageTables tables{pool};
	if (scratchPages) {
		for (unsigned int level = 0; level < numLevels; level++) {
			if (level <= maxPageLevel) {
				tables.emptyEntries_[level] = pageEntry(0, level, scratchAttributes);
				continue;
			}
			auto table = co_await pool.allocate(tables.emptyEntries_[level - 1]);
			tables.emptyEntries_[level] = table->address | tableEntryFlags;
			tables.scratchTables_.push_back(std::move(table));
		}
	}
	tables.root_ = co_await tables.allocateTable(rootLevel);
	flushWrites();
	co_return tables;
}

uint64_t PageTables::rootEntry() const { return root_->address | tableEntryFlags; }

async::result<std::unique_ptr<PageTable>> PageTables::allocateTable(unsigned int level) {
	auto table = co_await pool_->allocate(emptyEntries_[level]);
	if (level)
		table->children.resize(PageTable::numEntries);
	co_return table;
}

async::result<void>
PageTables::map(uint64_t address, std::span<const MemoryRun> runs, PageAttributes attributes) {
	assert(!attributes.null);
	for (auto run : runs) {
		co_await mapRun(address, run, attributes);
		address += run.size;
	}
	flushWrites();
}

async::result<void> PageTables::mapNull(uint64_t address, uint64_t size) {
	co_await mapRun(address, {.address = 0, .size = size}, {.null = true});
	flushWrites();
}

async::result<void> PageTables::mapRun(uint64_t address, MemoryRun run, PageAttributes attributes) {
	assert(!((address | run.address | run.size) % pageSize));
	assert(address + run.size <= uint64_t{1} << addressBits);

	while (run.size) {
		// Null pages have no address that would have to be aligned.
		auto alignment = attributes.null ? address : address | run.address;
		unsigned int pageLevel = maxPageLevel;
		while (pageLevel && (alignment % sizeOf(pageLevel) || run.size < sizeOf(pageLevel)))
			pageLevel--;

		auto table = root_.get();
		for (unsigned int level = rootLevel; level > pageLevel; level--) {
			auto index = indexOf(address, level);
			if (!table->children[index]) {
				assert(table->entries[index] == table->emptyEntry);
				setChild(*table, index, co_await allocateTable(level - 1));
			}
			table = table->children[index].get();
		}

		// The following pages often belong to the same table.
		auto index = indexOf(address, pageLevel);
		auto size = sizeOf(pageLevel);
		const auto first = index;
		do {
			assert(table->entries[index] == table->emptyEntry);
			setEntry(
			    *table, index, pageEntry(attributes.null ? 0 : run.address, pageLevel, attributes)
			);
			address += size;
			run.address += size;
			run.size -= size;
			index++;
		} while (index < PageTable::numEntries && run.size >= size && pageLevel == 0);
		co_await pacer.wrote(index - first);
	}
}

async::result<void> PageTables::unmap(uint64_t address, uint64_t size, StaleEntries &stale) {
	assert(!((address | size) % pageSize));
	assert(address + size <= uint64_t{1} << addressBits);

	co_await clear(*root_, rootLevel, 0, address, address + size, stale);
	flushWrites();
}

async::result<void> PageTables::clear(
    PageTable &table,
    unsigned int level,
    uint64_t base,
    uint64_t start,
    uint64_t end,
    StaleEntries &stale
) {
	const auto size = sizeOf(level);
	size_t numCleared = 0;
	for (size_t index = (start - base) / size; base + index * size < end; index++) {
		if (table.entries[index] == table.emptyEntry)
			continue;

		const auto entryStart = base + index * size;
		const auto entryEnd = entryStart + size;
		auto addStale = [&] {
			stale.start = std::min(stale.start, entryStart);
			stale.end = std::max(stale.end, entryEnd);
		};
		if (start > entryStart || end < entryEnd) {
			if (!table.children[index]) {
				co_await split(table, level, index);
				addStale();
			}
			auto &child = *table.children[index];
			co_await clear(
			    child,
			    level - 1,
			    entryStart,
			    std::max(start, entryStart),
			    std::min(end, entryEnd),
			    stale
			);
			if (child.numUsed)
				continue;
		}

		setEntry(table, index, table.emptyEntry);
		addStale();
		if (level && table.children[index])
			stale.tables.push_back(std::move(table.children[index]));
		numCleared++;
	}
	co_await pacer.wrote(numCleared);
}

// The GPU may use the page meanwhile, which is fine, as both variants map the same memory. Linux
// has to wait until the address space is idle, as it unmaps the page first.
async::result<void> PageTables::split(PageTable &table, unsigned int level, size_t index) {
	auto child = co_await allocateTable(level - 1);
	const auto entry = smallerEntry(table.entries[index], level);
	const auto size = entry & nullPage ? 0 : sizeOf(level - 1);
	for (size_t i = 0; i < PageTable::numEntries; i++)
		setEntry(*child, i, entry + i * size);
	setChild(table, index, std::move(child));
	co_await pacer.wrote(PageTable::numEntries);
}

async::result<void> PageTables::destroy() {
	co_await pool_->free(std::move(root_));
	for (auto &table : scratchTables_)
		co_await pool_->free(std::move(table));
}
