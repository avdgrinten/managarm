#pragma once

#include <atomic>
#include <expected>
#include <optional>

#include <async/basic.hpp>
#include <async/mutex.hpp>
#include <async/oneshot-event.hpp>
#include <async/recurring-event.hpp>
#include <frg/container_of.hpp>
#include <frg/expected.hpp>
#include <thor-internal/coroutine.hpp>
#include <thor-internal/memory-view.hpp>
#include <thor-internal/mm-rc.hpp>
#include <thor-internal/rcu.hpp>
#include <thor-internal/rcu-base.hpp>

namespace thor {

struct GlobalFutex {
	GlobalFutex(FutexIdentity id, PhysicalAddr physical)
	: id_{id}, physical_{physical} {
		assert(!(physical & (sizeof(int) - 1)));
	}

	FutexIdentity getIdentity() {
		return id_;
	}

	unsigned int read() {
		PageAccessor accessor{physical_ & ~(kPageSize - 1)};
		auto offset = physical_ & (kPageSize - 1);
		auto accessPtr = reinterpret_cast<unsigned int *>(
				reinterpret_cast<std::byte *>(accessor.get()) + offset);
		return __atomic_load_n(accessPtr, __ATOMIC_RELAXED);
	}

private:
	FutexIdentity id_;
	PhysicalAddr physical_;
};

struct VirtualSpace;

struct PagesAffected {
	ptrdiff_t rssIncrease{0};
	ptrdiff_t rssDecrease{0};
	// Number of bytes that were scanned by agePages().
	ptrdiff_t scanned{0};
	// Whether any page had its access rights revoked.
	// This covers all of:
	// - pages that are unmapped (and thus also pages that are remapped)
	// - pages that have their permission restricted
	// - pages that have their dirty bits cleared
	bool anyRevoked{false};

	PagesAffected &operator+=(const PagesAffected &other) {
		rssIncrease += other.rssIncrease;
		rssDecrease += other.rssDecrease;
		scanned += other.scanned;
		anyRevoked |= other.anyRevoked;
		return *this;
	}
};

// Collects pages that are cleaned and/or unmapped and holds them until shootdown completes.
// Each entry owns a use count of its page.
struct RevokeBatch {
	RevokeBatch(uintptr_t *entries, size_t capacity, bool trackDirty)
	: entries_{entries}, capacity_{capacity}, trackDirty_{trackDirty} { }

	bool empty() {
		return count_ == 0;
	}

	bool full() {
		return count_ == capacity_;
	}

	// Called by page table operations that stop early because the batch is full.
	void suspendAt(VirtualAddr va) {
		suspendedAt_ = va;
	}

	std::optional<VirtualAddr> suspendedAt() {
		return suspendedAt_;
	}

	// Records an unmapped page table entry; the batch takes over its use count.
	void recordUnmapped(PhysicalAddr physical, bool dirty) {
		assert(!full());
		auto descriptor = globalPfnDb().find(physical);
		// Frames that are not cache pages need no notification.
		if(!descriptor || !descriptor->isCachePage())
			return;
		append_(descriptor->cachePagePtr(), dirty && trackDirty_);
	}

	// Records the dirty bit of a page table entry that stays mapped.
	// The batch takes a use count of its own to keep the page alive until release().
	// Requires the PTE update to happen in the same RCU critical section as recordDirty();
	// see CachePage::useCount.
	void recordDirty(PhysicalAddr physical) {
		assert(currentIpl() >= ipl::noSchedule);
		assert(!full());
		if(!trackDirty_)
			return;
		auto descriptor = globalPfnDb().find(physical);
		// Frames that are not cache pages need no notification.
		if(!descriptor || !descriptor->isCachePage())
			return;
		incrementUses(*descriptor);
		append_(descriptor->cachePagePtr(), true);
	}

	// Performs the held back notifications.
	void release() {
		for(size_t i = 0; i < count_; ++i) {
			auto page = reinterpret_cast<CachePage *>(entries_[i] & ~dirtyBit);
			if(entries_[i] & dirtyBit)
				markDirty(PfnDescriptor::cachePage(page));
			decrementUses(PfnDescriptor::cachePage(page));
		}
		count_ = 0;
		suspendedAt_ = std::nullopt;
	}

private:
	void append_(CachePage *page, bool dirty) {
		auto bits = reinterpret_cast<uintptr_t>(page);
		assert(!(bits & dirtyBit));
		entries_[count_++] = bits | (dirty ? dirtyBit : 0);
	}

	static constexpr uintptr_t dirtyBit = 1;

	uintptr_t *entries_;
	size_t capacity_;
	size_t count_ = 0;
	bool trackDirty_;
	std::optional<VirtualAddr> suspendedAt_;
};

// Default number of pages that revokePages() releases per shootdown.
inline constexpr size_t revokeBatchSize = 512;

inline CachingMode determineCachingMode(CachingMode physicalRangeCaching,
		CachingMode requested) {
	// check if an override caching mode was requested
	if(requested != CachingMode::null) {
		// allow overriding UC with WC or WB
		if ((requested == CachingMode::writeCombine || requested == CachingMode::writeBack)
		    && (physicalRangeCaching == CachingMode::uncached
		        || physicalRangeCaching == CachingMode::mmio
		        || physicalRangeCaching == CachingMode::mmioNonPosted)) {
			return requested;
		}
		infoLogger() << frg::fmt(
		    "thor: denied overriding caching mode {} to {}",
		    std::to_underlying(physicalRangeCaching),
		    std::to_underlying(requested)
		) << frg::endlog;
	}

	// otherwise, return the caching mode from the physical range
	return physicalRangeCaching;
}

template<typename Cursor, typename PageSpace>
frg::expected<Error, PagesAffected> mapPresentPagesByCursor(PageSpace *ps, VirtualAddr va,
		MemoryView *view, uintptr_t offset, size_t size, PageFlags flags, CachingMode mode,
		RevokeBatch &batch, PageMagazine &tables, typename Cursor::PolicyType policy) {
	assert(!(va & (kPageSize - 1)));
	assert(!(offset & (kPageSize - 1)));
	assert(!(size & (kPageSize - 1)));
	// At least one access bit is always set; see VirtualOperations.
	assert(flags & (page_access::read | page_access::write | page_access::execute));

	PagesAffected affected{};
	Cursor c{ps, va, policy};
	while(c.virtualAddress() < va + size) {
		if(batch.full()) {
			batch.suspendAt(c.virtualAddress());
			break;
		}
		auto progress = c.virtualAddress() - va;
		PhysicalRange physicalRange;
		{
			// Keeps the page from being reclaimed until we hold a use count;
			// see CachePage::useCount.
			ScheduleGuard rcuGuard;
			physicalRange = view->peekRange(offset + progress, fetchNone);
			if(physicalRange.physical != PhysicalAddr(-1)) {
				if(auto descriptor = globalPfnDb().find(physicalRange.physical))
					incrementUses(*descriptor);
			}
		}
		if(physicalRange.physical == PhysicalAddr(-1)) {
			c.advance4k();
			continue;
		}
		assert(!(physicalRange.physical & (kPageSize - 1)));

		auto effectiveFlags = flags;
		if (!physicalRange.isMutable)
			effectiveFlags &= ~page_access::write;
		auto mapOutcome = c.map4k(physicalRange.physical, effectiveFlags,
			determineCachingMode(physicalRange.cachingMode, mode), tables);
		// Mapping present pages is optional, so stop early instead of failing.
		if(!mapOutcome) {
			if(auto descriptor = globalPfnDb().find(physicalRange.physical))
				decrementUses(*descriptor);
			break;
		}
		auto [status, oldPhysical] = *mapOutcome;
		affected.rssIncrease += kPageSize;
		if(status & page_status::present) {
			batch.recordUnmapped(oldPhysical, status & page_status::dirty);
			affected.rssDecrease += kPageSize;
			affected.anyRevoked = true;
		}
		c.advance4k();
	}
	return affected;
}

template<typename Cursor, typename PageSpace>
frg::expected<Error, PagesAffected> mapPresentPagesByCursor(PageSpace *ps, VirtualAddr va,
		MemoryView *view, uintptr_t offset, size_t size, PageFlags flags, CachingMode mode,
		RevokeBatch &batch, PageMagazine &tables) {
	return mapPresentPagesByCursor<Cursor>(ps, va, view, offset, size, flags, mode, batch,
			tables, typename Cursor::PolicyType{});
}

template<typename Cursor, typename PageSpace>
frg::expected<Error, PagesAffected> restrictPagesByCursor(PageSpace *ps, VirtualAddr va,
		size_t size, PageFlags flags, RevokeBatch &batch, typename Cursor::PolicyType policy) {
	assert(!(va & (kPageSize - 1)));
	assert(!(size & (kPageSize - 1)));
	// At least one access bit is always set; see VirtualOperations.
	assert(flags & (page_access::read | page_access::write | page_access::execute));

	PagesAffected affected{};
	Cursor c{ps, va, policy};
	while(c.findPresent(va + size)) {
		if(batch.full()) {
			batch.suspendAt(c.virtualAddress());
			break;
		}
		// The dirty bit is handed to the batch in the same RCU critical section; see RevokeBatch::recordDirty().
		ScheduleGuard rcuGuard;
		auto [status, physical, restricted] = c.restrict4k(flags);
		if((status & page_status::present) && (status & page_status::dirty)) {
			batch.recordDirty(physical);
			affected.anyRevoked = true;
		}
		if(restricted)
			affected.anyRevoked = true;
		c.advance4k();
	}
	return affected;
}

template<typename Cursor, typename PageSpace>
frg::expected<Error, PagesAffected> restrictPagesByCursor(PageSpace *ps, VirtualAddr va,
		size_t size, PageFlags flags, RevokeBatch &batch) {
	return restrictPagesByCursor<Cursor>(ps, va, size, flags, batch,
			typename Cursor::PolicyType{});
}

template<typename Cursor, typename PageSpace>
frg::expected<Error, PagesAffected> faultPageByCursor(PageSpace *ps, VirtualAddr va,
		MemoryView *view, uintptr_t offset, FetchFlags fetchFlags, PageFlags flags, CachingMode mode,
		RevokeBatch &batch, PageMagazine &tables, typename Cursor::PolicyType policy) {
	assert(!(va & (kPageSize - 1)));
	assert(!(offset & (kPageSize - 1)));
	// At least one access bit is always set; see VirtualOperations.
	assert(flags & (page_access::read | page_access::write | page_access::execute));
	assert(!batch.full());

	PagesAffected affected{};
	Cursor c{ps, va, policy};

	PhysicalRange physicalRange;
	{
		// Keeps the page from being reclaimed until we hold a use count;
		// see CachePage::useCount.
		ScheduleGuard rcuGuard;
		physicalRange = view->peekRange(offset, fetchFlags);
		if(physicalRange.physical == PhysicalAddr(-1))
			return Error::fault;
		if(auto descriptor = globalPfnDb().find(physicalRange.physical))
			incrementUses(*descriptor);
	}

	auto effectiveFlags = flags;
	if (!physicalRange.isMutable)
		effectiveFlags &= ~page_access::write;
	auto remapOutcome = c.remap4k(physicalRange.physical, effectiveFlags,
		determineCachingMode(physicalRange.cachingMode, mode), tables);
	if(!remapOutcome) {
		if(auto descriptor = globalPfnDb().find(physicalRange.physical))
			decrementUses(*descriptor);
		return remapOutcome.error();
	}
	auto [status, oldPhysical] = *remapOutcome;
	if(status & page_status::present) {
		batch.recordUnmapped(oldPhysical, status & page_status::dirty);
		affected.rssDecrease += kPageSize;
		affected.anyRevoked = true;
	}
	affected.rssIncrease += kPageSize;

	return affected;
}

template<typename Cursor, typename PageSpace>
frg::expected<Error, PagesAffected> faultPageByCursor(PageSpace *ps, VirtualAddr va,
		MemoryView *view, uintptr_t offset, FetchFlags fetchFlags, PageFlags flags, CachingMode mode,
		RevokeBatch &batch, PageMagazine &tables) {
	return faultPageByCursor<Cursor>(ps, va, view, offset, fetchFlags, flags, mode, batch,
			tables, typename Cursor::PolicyType{});
}

template<typename Cursor, typename PageSpace>
frg::expected<Error, PagesAffected> cleanPagesByCursor(PageSpace *ps, VirtualAddr va, size_t size,
		RevokeBatch &batch, typename Cursor::PolicyType policy) {
	assert(!(va & (kPageSize - 1)));
	assert(!(size & (kPageSize - 1)));

	PagesAffected affected{};
	Cursor c{ps, va, policy};
	while(c.findDirty(va + size)) {
		if(batch.full()) {
			batch.suspendAt(c.virtualAddress());
			break;
		}
		// The dirty bit is handed to the batch in the same RCU critical section; see RevokeBatch::recordDirty().
		ScheduleGuard rcuGuard;
		auto [status, physical] = c.clean4k();
		if((status & page_status::present) && (status & page_status::dirty)) {
			batch.recordDirty(physical);
			affected.anyRevoked = true;
		}
		c.advance4k();
	}
	return affected;
}

template<typename Cursor, typename PageSpace>
frg::expected<Error, PagesAffected> cleanPagesByCursor(PageSpace *ps, VirtualAddr va, size_t size,
		RevokeBatch &batch) {
	return cleanPagesByCursor<Cursor>(ps, va, size, batch, typename Cursor::PolicyType{});
}

template<typename Cursor, typename PageSpace>
frg::expected<Error, PagesAffected> unmapPagesByCursor(PageSpace *ps, VirtualAddr va, size_t size,
		RevokeBatch &batch, typename Cursor::PolicyType policy) {
	assert(!(va & (kPageSize - 1)));
	assert(!(size & (kPageSize - 1)));

	PagesAffected affected{};
	Cursor c{ps, va, policy};
	while(c.findPresent(va + size)) {
		if(batch.full()) {
			batch.suspendAt(c.virtualAddress());
			break;
		}
		auto [status, physical] = c.unmap4k();
		if(status & page_status::present) {
			batch.recordUnmapped(physical, status & page_status::dirty);
			affected.rssDecrease += kPageSize;
			affected.anyRevoked = true;
		}

		c.advance4k();
	}
	return affected;
}

template<typename Cursor, typename PageSpace>
frg::expected<Error, PagesAffected> unmapPagesByCursor(PageSpace *ps, VirtualAddr va, size_t size,
		RevokeBatch &batch) {
	return unmapPagesByCursor<Cursor>(ps, va, size, batch, typename Cursor::PolicyType{});
}

template<typename Cursor, typename PageSpace>
frg::expected<Error, PagesAffected> agePagesByCursor(PageSpace *ps, VirtualAddr va, size_t size,
		bool vacate, RevokeBatch &batch, typename Cursor::PolicyType policy) {
	assert(!(va & (kPageSize - 1)));
	assert(!(size & (kPageSize - 1)));

	PagesAffected affected{};
	Cursor c{ps, va, policy};
	while(c.findPresent(va + size)) {
		if(batch.full()) {
			batch.suspendAt(c.virtualAddress());
			break;
		}
		affected.scanned += kPageSize;
		auto [status, physical, unmapped] = c.age4k(vacate);
		if(unmapped) {
			batch.recordUnmapped(physical, status & page_status::dirty);
			affected.rssDecrease += kPageSize;
			affected.anyRevoked = true;
		}
		c.advance4k();
	}
	return affected;
}

template<typename Cursor, typename PageSpace>
frg::expected<Error, PagesAffected> agePagesByCursor(PageSpace *ps, VirtualAddr va, size_t size,
		bool vacate, RevokeBatch &batch) {
	return agePagesByCursor<Cursor>(ps, va, size, vacate, batch,
			typename Cursor::PolicyType{});
}

struct VirtualOperations {
	virtual void retire(RetireNode *node) = 0;

	virtual bool submitShootdown(ShootNode *node) = 0;

	// The page table operations below record revoked cache pages in the RevokeBatch
	// and stop early (see RevokeBatch::suspendAt()) once it is full.
	// Use revokePages() to drive them.

	// mapPresentPages() and faultPage() take missing page tables from the PageMagazine or
	// allocate them without blocking. If that fails, faultPage() returns Error::noMemory and sets
	// PageMagazine::wanted, while mapPresentPages() stops early.

	// Precondition: flags has at least one access bit (read/write/execute) set.
	virtual frg::expected<Error, PagesAffected> mapPresentPages(VirtualAddr va, MemoryView *view,
			uintptr_t offset, size_t size, PageFlags flags, CachingMode mode,
			RevokeBatch &batch, PageMagazine &tables) = 0;

	// Restricts the permissions of present pages; the caching mode of a page is preserved.
	// Precondition: flags has at least one access bit (read/write/execute) set.
	virtual frg::expected<Error, PagesAffected> restrictPages(VirtualAddr va,
			size_t size, PageFlags flags, RevokeBatch &batch) = 0;

	// Precondition: flags has at least one access bit (read/write/execute) set.
	virtual frg::expected<Error, PagesAffected> faultPage(VirtualAddr va, MemoryView *view,
			uintptr_t offset, FetchFlags fetchFlags, PageFlags flags, CachingMode mode,
			RevokeBatch &batch, PageMagazine &tables) = 0;

	virtual frg::expected<Error, PagesAffected> cleanPages(VirtualAddr va, size_t size,
			RevokeBatch &batch) = 0;

	virtual frg::expected<Error, PagesAffected> unmapPages(VirtualAddr va, size_t size,
			RevokeBatch &batch) = 0;

	virtual frg::expected<Error, PagesAffected> agePages(VirtualAddr va, size_t size, bool vacate,
			RevokeBatch &batch) = 0;

	// ----------------------------------------------------------------------------------
	// Sender boilerplate for retire()
	// ----------------------------------------------------------------------------------

	template<typename R>
	struct RetireOperation final : private RetireNode {
		RetireOperation(VirtualOperations *self, R receiver)
		: self_{self}, receiver_{std::move(receiver)} { }

		void start() {
			auto wq = workQueueFromEnv(async::execution::get_env(receiver_));
			RetireNode::wq_ = wq;
			Worklet::setup([] (Worklet *base) {
				auto op = static_cast<RetireOperation *>(base);
				async::execution::set_value(op->receiver_);
			});
			self_->retire(this);
		}

	private:
		VirtualOperations *self_;
		R receiver_;
	};

	struct RetireSender {
		using value_type = void;

		template<typename R>
		RetireOperation<R> connect(R receiver) {
			return {self, std::move(receiver)};
		}

		async::sender_awaiter<RetireSender> operator co_await() {
			return {*this};
		}

		VirtualOperations *self;
	};

	RetireSender retire() {
		return {this};
	}

	// ----------------------------------------------------------------------------------
	// Sender boilerplate for shootdown()
	// ----------------------------------------------------------------------------------

	template<typename R>
	struct ShootdownOperation;

	struct [[nodiscard]] ShootdownSender {
		using value_type = void;

		template<typename R>
		friend ShootdownOperation<R>
		connect(ShootdownSender sender, R receiver) {
			return {sender, std::move(receiver)};
		}

		VirtualOperations *self;
		VirtualAddr address;
		size_t size;
	};

	ShootdownSender shootdown(VirtualAddr address, size_t size) {
		return {this, address, size};
	}

	template<typename R>
	struct ShootdownOperation {
		struct Node : ShootNode, RcuCallable {
			ShootdownOperation *op;
		};

		ShootdownOperation(ShootdownSender s, R receiver)
		: s_{s}, receiver_{std::move(receiver)} { }

		ShootdownOperation(const ShootdownOperation &) = delete;

		ShootdownOperation &operator= (const ShootdownOperation &) = delete;

		void start() {
			auto wq = workQueueFromEnv(async::execution::get_env(receiver_));
			auto node = frg::construct<Node>(*kernelAlloc);
			node->address = s_.address;
			node->size = s_.size;
			node->wq_ = wq;
			node->op = this;
			node->Worklet::setup([] (Worklet *base) {
				auto w = static_cast<Node *>(base);
				auto op = w->op;
				submitRcu(w, [] (RcuCallable *r) {
					frg::destruct(*kernelAlloc, static_cast<Node *>(r));
				});
				async::execution::set_value(op->receiver_);
			});
			if(s_.self->submitShootdown(node)) {
				frg::destruct(*kernelAlloc, node);
				return async::execution::set_value(receiver_);
			}
		}

	private:
		ShootdownSender s_;
		R receiver_;
	};

	friend async::sender_awaiter<ShootdownSender>
	operator co_await(ShootdownSender sender) {
		return {sender};
	}

protected:
	~VirtualOperations() = default;

	// ----------------------------------------------------------------------------------
};

// Runs one of the page table operations of VirtualOperations over the given range.
// Each batch of (at most Capacity) revoked page table entries is shot down before its pages are released.
// op is invoked as op(VirtualAddr va, size_t size, RevokeBatch &batch).
template<size_t Capacity = revokeBatchSize, typename F>
coroutine<frg::expected<Error, PagesAffected>> revokePages(VirtualOperations *ops,
		VirtualAddr va, size_t size, bool trackDirty, F op) {
	PagesAffected total{};
	uintptr_t storage[Capacity];
	RevokeBatch batch{storage, Capacity, trackDirty};
	auto end = va + size;
	VirtualAddr cur = va;
	while(cur < end) {
		auto outcome = op(cur, end - cur, batch);
		if(!outcome) {
			assert(batch.empty());
			co_return outcome.error();
		}
		auto next = batch.suspendedAt().value_or(end);
		assert(next > cur);
		if(outcome.value().anyRevoked)
			co_await ops->shootdown(cur, next - cur);
		batch.release();
		total += outcome.value();
		cur = next;
	}
	co_return total;
}

struct Hole {
	Hole(VirtualAddr address, size_t length)
	: _address{address}, _length{length}, largestHole{0} { }

	VirtualAddr address() const {
		return _address;
	}

	size_t length() const {
		return _length;
	}

	frg::rbtree_hook treeNode;

private:
	VirtualAddr _address;
	size_t _length;

public:
	// Largest hole in the subtree of this node.
	size_t largestHole;
};

enum MappingFlags : uint32_t {
	null = 0,

	permissionMask = 0x70,
	protRead = 0x10,
	protWrite = 0x20,
	protExecute = 0x40,

	dontRequireBacking = 0x100,
	// PTE dirty bits of this mapping are discarded instead of dirtying the underlying pages.
	noDirtyTracking = 0x200,
	// The mapping (after a split: each fragment) holds MemoryView::lockRange() on its view range.
	// Fragments unlock their own subranges. This only balances because view ranges of mappings
	// are page-aligned (map() offsets and split points are) and views count locks per page.
	// TODO: Splitting is unsound once a view locks a large page as a unit.
	holdsLock = 0x400
};

struct TouchVirtualResult {
	PhysicalRange range;
	bool spurious;
};

enum class MappingState {
	null,
	active,
	zombie,
	retired
};

// Mappings are freed via RCU since EvictionQueue traverses its observers under RCU.
struct Mapping final : MemoryObserver {
	Mapping(
		smarter::shared_ptr<VirtualSpace> owner,
		VirtualAddr address,
		size_t length,
		smarter::shared_ptr<MemorySlice> view,
		uintptr_t offset,
		MappingFlags flags
	);

	Mapping(const Mapping &) = delete;

	~Mapping();

	Mapping &operator= (const Mapping &) = delete;

	void protect(MappingFlags flags);

	// Drops the MappingFlags::holdsLock lock (marking written pages dirty); nothing may be mapped.
	void releaseLock();

	bool tracksDirty() const {
		return !(flags.load(std::memory_order_relaxed) & MappingFlags::noDirtyTracking);
	}

	smarter::borrowed_ptr<Mapping> selfPtr;

	uint32_t compilePageFlags();

	coroutine<void> evict(EvictMode mode, uintptr_t offset, size_t size) override;

	const smarter::shared_ptr<VirtualSpace> owner;
	const VirtualAddr address;
	const size_t length;
	const smarter::shared_ptr<MemorySlice> slice;
	const smarter::shared_ptr<MemoryView> view;
	const size_t viewOffset;

	// Protected against writes by _consistencyMutex.
	// May be read without holding any mutex.
	std::atomic<MappingFlags> flags;
	// Protected against writes by _consistencyMutex.
	// May be read without holding any mutex.
	std::atomic<MappingState> state{MappingState::null};

	// Protected by _snapshotMutex.
	frg::rbtree_hook treeNode;

	// Code paths MUST perform an exposeRcu barrier() after they cause page
	// permission to be narrowed (or pages to become invalid) but before this
	// change is actually committed.
	// In particular:
	// * Code that handles an eviction (i.e., evict()) needs to do a barrier() before unmapping
	//   the pages via unmapPages().
	// * Code that reduces the permission bits of a mapping.
	//   This needs to call barrier() before restricting permissions in the page tables
	//   via restrictPages() or unmapPages().
	// * Code that moves a mapping out of MappingState::active.
	//   This needs to call barrier() before unmap
	//
	// This gurantees that exposeRcu critical sections can rely on pages returned from peekRange()
	// to remain valid with permissions determined by the mappings flags that are
	// read during the exposeRcu critical section.
	// The same applies for pages that are already mapped into page tables.
	// However, exposeRcu does not prevent the reclamation of cache pages without use counts:
	// that requires an RCU critical section; see CachePage::useCount.
	LocalRcuEngine exposeRcu;

	// The following code paths MUST be protected by a revokeRcu critical section:
	// * Code that narrows page permissions (via VirtualOperations::restrictPages()).
	// * Code that unmaps pages entirely (via VirtualOperations::unmapPages()).
	// In both cases, the revokeRcu critical section MUST cover both the
	// page tables changes and the shootdown.
	//
	// This guarantees that a revokeRcu barrier() waits for all prior
	// permission revocation and associated shootdown to complete.
	LocalRcuEngine revokeRcu;
};

struct HoleLess {
	bool operator() (const Hole &a, const Hole &b) {
		return a.address() < b.address();
	}
};

struct HoleAggregator;

using HoleTree = frg::rbtree<
	Hole,
	&Hole::treeNode,
	HoleLess,
	HoleAggregator
>;

struct HoleAggregator {
	static bool aggregate(Hole *node);
	static bool check_invariant(HoleTree &tree, Hole *node);
};

struct MappingLess {
	bool operator() (const Mapping &a, const Mapping &b) {
		return a.address < b.address;
	}
};

using MappingTree = frg::rbtree<
	Mapping,
	&Mapping::treeNode,
	MappingLess
>;

struct VirtualSpace {
	friend struct Mapping;

public:
	typedef uint32_t MapFlags;
	enum : MapFlags {
		kMapFixed = 0x01,
		kMapPreferBottom = 0x02,
		kMapPreferTop = 0x04,
		kMapProtRead = 0x08,
		kMapProtWrite = 0x10,
		kMapProtExecute = 0x20,
		kMapPopulate = 0x200,
		kMapDontRequireBacking = 0x400,
		kMapFixedNoReplace = 0x800,
		kMapNoDirtyTracking = 0x1000,
		kMapBeyondEnd = 0x2000
	};

	enum FaultFlags : uint32_t {
		kFaultWrite = (1 << 1),
		kFaultExecute = (1 << 2),
		// The faulting thread is blocked until handleFault() completes; see fetchSynchronous.
		kFaultSynchronous = (1 << 3)
	};

	template<typename T>
	static smarter::shared_ptr<T, BindableHandle>
	constructHandle(smarter::shared_ptr<T> ptr) {
		auto space = ptr.get();
		space->_bindableCtr.setup(smarter::adopt_rc, 1);
		ptr.release();
		return smarter::shared_ptr<T, BindableHandle>{smarter::adopt_rc, space, BindableHandle{space}};
	}

	VirtualSpace(VirtualOperations *ops);

	~VirtualSpace();

	// Called when the BindableHandle refcount becomes zero.
	void dispose();

	void retire();

	void setupInitialHole(VirtualAddr address, size_t size);

	coroutine<frg::expected<Error, VirtualAddr>>
	map(smarter::borrowed_ptr<MemorySlice> view,
			VirtualAddr address, size_t offset, size_t length, uint32_t flags);

	coroutine<frg::expected<Error>>
	protect(VirtualAddr address, size_t length, uint32_t flags);

	coroutine<frg::expected<Error>>
	synchronize(VirtualAddr address, size_t length);

	coroutine<frg::expected<Error>>
	populate(VirtualAddr address, size_t length);

	coroutine<frg::expected<Error>>
	unmap(VirtualAddr address, size_t length);

	coroutine<frg::expected<Error>>
	handleFault(VirtualAddr address, uint32_t flags, async::cancellation_token ct);

	// Returns a snapshot. Unless the page is locked, it can be evicted or reclaimed afterwards.
	// Fails if the page is not present.
	frg::expected<Error, PhysicalAddr> retrievePhysical(VirtualAddr address);

	// Call before the space is shared. Spaces that never age are left out of the working set goal.
	void startAging();

	size_t rss() {
		auto value = rss_.load(std::memory_order_relaxed);
		return (value > 0) ? value : 0;
	}

	// ----------------------------------------------------------------------------------
	// Read/write support.
	// ----------------------------------------------------------------------------------

	// These functions transfer as much data as possible and only fail if nothing was transferred,
	// so that retrying at the end of a partial transfer reports the error that stopped it.
	coroutine<std::expected<size_t, Error>> readPartialSpace(uintptr_t address, void *buffer, size_t size);
	coroutine<std::expected<size_t, Error>> writePartialSpace(uintptr_t address, const void *buffer, size_t size);

	coroutine<std::expected<void, Error>> readSpace(uintptr_t address, void *buffer, size_t size);
	coroutine<std::expected<void, Error>> writeSpace(uintptr_t address, const void *buffer, size_t size);

	// ----------------------------------------------------------------------------------
	// GlobalFutex support.
	// ----------------------------------------------------------------------------------

	struct GlobalFutexSpace {
		template<typename F>
		coroutine<frg::expected<Error>> withFutex(uintptr_t address, F &&f,
				async::cancellation_token ct) {
			assert(currentIpl() == ipl::exceptionalWork);

			if (address & (sizeof(int) - 1))
				co_return Error::illegalArgs;

			while (true) {
				smarter::shared_ptr<Mapping> mapping;
				{
					auto irqLock = frg::guard(&irqMutex());
					auto spaceGuard = frg::guard(&self->_snapshotMutex);
					mapping = self->_findMapping(address);
				}
				if(!mapping)
					co_return Error::fault;

				auto offset = address - mapping->address;
				auto alignedOffset = offset & ~(kPageSize - 1);
				auto offsetMisalign = offset & (kPageSize - 1);

				auto id = futexIdentity(mapping.get(), offset);

				// Lock exposeRcu to prevent page eviction.
				{
					LocalRcuEngine::Guard exposeGuard{mapping->exposeRcu};
					// Prevents page reclamation; see CachePage::useCount.
					ScheduleGuard rcuGuard;

					// Complete the operation if the memory page is available.
					auto physicalRange = mapping->view->peekRange(mapping->viewOffset + alignedOffset, fetchNone);
					if(physicalRange.physical != PhysicalAddr(-1)) {
						// GlobalFutex::read() accesses the page through the physical window. The window
						// does not cover hardware memory, and it may not be coherent with memory types
						// other than write-back.
						auto descriptor = globalPfnDb().find(physicalRange.physical);
						if(physicalRange.cachingMode != CachingMode::null
								|| (descriptor && descriptor->isHardware()))
							co_return Error::illegalObject;
						f(GlobalFutex{id, physicalRange.physical + offsetMisalign});
						co_return {};
					}
				}

				// Otherwise, try to make the page available.
				// Futex syscalls block the calling thread.
				FRG_CO_TRY(co_await mapping->view->touchRange(
					mapping->viewOffset + alignedOffset, kPageSize, fetchSynchronous, ct
				));
			}
		}

		std::expected<FutexIdentity, Error> resolveFutex(uintptr_t address) {
			if (address & (sizeof(int) - 1))
				return std::unexpected{Error::illegalArgs};

			smarter::shared_ptr<Mapping> mapping;
			{
				auto irqLock = frg::guard(&irqMutex());
				auto spaceGuard = frg::guard(&self->_snapshotMutex);
				mapping = self->_findMapping(address);
			}
			if(!mapping)
				return std::unexpected{Error::fault};

			return futexIdentity(mapping.get(), address - mapping->address);
		}

		static FutexIdentity futexIdentity(Mapping *mapping, uintptr_t offset) {
			// TODO: We may want to resolve the page to a (owner MemoryView, offset) pair
			//       to handle futexes behind IndirectMemory.
			//       However, we do not have any futexes on IndirectMemory right now.
			return FutexIdentity{
				.spaceQualifier = reinterpret_cast<uintptr_t>(mapping->view.get()),
				.localAddress = mapping->viewOffset + offset,
			};
		}

		VirtualSpace *self;
	};
	static_assert(FutexSpace<GlobalFutexSpace>);

	GlobalFutexSpace globalFutexSpace() {
		return {this};
	}

	// ----------------------------------------------------------------------------------

	smarter::borrowed_ptr<VirtualSpace> selfPtr;

	smarter::counter _bindableCtr;

protected:
	// Set by spaces whose consumers cannot take page faults (DMA); mappings lock against reclaim.
	bool faultless_ = false;

private:
	// Allocates a new mapping of the given length somewhere in the address space.
	// Callers must hold _consistencyMutex exclusively.
	frg::expected<Error, VirtualAddr> _allocate(size_t length, MapFlags flags);

	// Callers must hold _consistencyMutex exclusively.
	frg::expected<Error, VirtualAddr> _allocateAt(VirtualAddr address, size_t length);

	// Callers must hold _snapshotMutex, or _consistencyMutex (shared or exclusive).
	smarter::shared_ptr<Mapping> _findMapping(VirtualAddr address);

	// Callers must hold _snapshotMutex, or _consistencyMutex (shared or exclusive).
	bool _areMappingsInRange(VirtualAddr address, VirtualAddr length);

	// Splits some memory range from a hole mapping.
	// Callers must hold _consistencyMutex exclusively.
	void _splitHole(Hole *hole, VirtualAddr offset, VirtualAddr length);

	// Desired working set size of the process.
	// This is a soft limit, we will (asynchronously) unmap pages once we are above this limit.
	ptrdiff_t workingSetGoal_();

	// Updates rss_ and agingTurnover_.
	void notifyRss_(const PagesAffected &affected);

	coroutine<void> runAgingLoop();

	// Returns true if the aging code should continue scanning accessed bits.
	bool shouldContinueAging_();

	// Potentially splits mappings into two parts at (address) and (address + size).
	// Returns the start and end mappings that are within the specified range.
	// Callers must hold _consistencyMutex exclusively.
	coroutine<frg::tuple<Mapping *, Mapping *>> _splitMappings(uintptr_t address, size_t size);

	// Used in conjunction with _splitMappings.
	// Unmaps and removes all mappings between start and end that fall within the specified range.
	// Returns whether shootdown needs to be performed (any of the mappings got unmapped).
	// Callers must hold _consistencyMutex exclusively.
	coroutine<void> _unmapMappings(VirtualAddr address, size_t length, Mapping *start, Mapping *end);

	VirtualOperations *_ops;

	// _consistencyMutex MUST be taken while:
	// * Mappings are added.
	// * Mappings are removed.
	// * The flags of mappings are modified.
	// In case of mapping removal and mapping flag change, the mutex must be held until the
	// page tables are changed, shootdown is complete (and the eviction loop is exited, if applicable).
	async::shared_mutex _consistencyMutex;

	// Protects _mappings against writes on code paths that do not take _consistencyMutex
	// (see the contract on _mappings below).
	frg::ticket_spinlock _snapshotMutex;

	// Protected by _consistencyMutex.
	HoleTree _holes;

	// Protected by _consistencyMutex.
	// Protected against writes by _snapshotMutex.
	// More specifically:
	// - Readers can either take _consistencyMutex (either shared or exclusively),
	//   or they can only take _snapshotMutex (either mutex is sufficient).
	// - Writers must take _consistencyMutex exclusively first, then take _snapshotMutex.
	MappingTree _mappings;

	std::atomic<ptrdiff_t> rss_;

	// Number of pages faulted minus number of pages scanned by aging.
	// This is used by shouldContinueAging_().
	std::atomic<ptrdiff_t> agingTurnover_{0};
	// Raise once shouldContinueAging_() becomes true.
	async::recurring_event agingEvent_;
	// Whether startAging() was called.
	bool aging_ = false;
	async::cancellation_event cancelAging_;
	async::oneshot_event agingDoneEvent_;
};

struct AddressSpace final : VirtualSpace, RcuProtected {
	friend struct Mapping;

private:
	struct CtorToken {};

public:
	struct Operations final : VirtualOperations {
		Operations(AddressSpace *space)
		: space_{space} { }

		void retire(RetireNode *node) override {
			return space_->pageSpace_.retire(node);
		}

		bool submitShootdown(ShootNode *node) override {
			return space_->pageSpace_.submitShootdown(node);
		}

		frg::expected<Error, PagesAffected> mapPresentPages(VirtualAddr va, MemoryView *view,
				uintptr_t offset, size_t size, PageFlags flags, CachingMode mode,
				RevokeBatch &batch, PageMagazine &tables) override {
			return mapPresentPagesByCursor<ClientPageSpace::Cursor>(&space_->pageSpace_,
					va, view, offset, size, flags, mode, batch, tables);
		}

		frg::expected<Error, PagesAffected> restrictPages(VirtualAddr va,
				size_t size, PageFlags flags, RevokeBatch &batch) override {
			return restrictPagesByCursor<ClientPageSpace::Cursor>(&space_->pageSpace_,
					va, size, flags, batch);
		}

		frg::expected<Error, PagesAffected> faultPage(VirtualAddr va, MemoryView *view,
				uintptr_t offset, FetchFlags fetchFlags, PageFlags flags, CachingMode mode,
				RevokeBatch &batch, PageMagazine &tables) override {
			return faultPageByCursor<ClientPageSpace::Cursor>(&space_->pageSpace_,
					va, view, offset, fetchFlags, flags, mode, batch, tables);
		}

		frg::expected<Error, PagesAffected> cleanPages(VirtualAddr va, size_t size,
				RevokeBatch &batch) override {
			return cleanPagesByCursor<ClientPageSpace::Cursor>(&space_->pageSpace_,
					va, size, batch);
		}

		frg::expected<Error, PagesAffected> unmapPages(VirtualAddr va, size_t size,
				RevokeBatch &batch) override {
			return unmapPagesByCursor<ClientPageSpace::Cursor>(&space_->pageSpace_,
					va, size, batch);
		}

		frg::expected<Error, PagesAffected> agePages(VirtualAddr va, size_t size, bool vacate,
				RevokeBatch &batch) override {
			return agePagesByCursor<ClientPageSpace::Cursor>(&space_->pageSpace_,
					va, size, vacate, batch);
		}

	private:
		AddressSpace *space_;
	};

public:
	static std::expected<smarter::shared_ptr<AddressSpace, BindableHandle>, Error> create() {
		// Note: RCU also ensures that freeing happens on a work queue even though
		//       the refcount may be decremented in IRQ context.
		auto ptr = allocate_rcu_shared<AddressSpace>(Allocator{}, CtorToken{});
		ptr->selfPtr = ptr;
		ptr->setupInitialHole(kPageSize, (UINT64_C(1) << getLowerHalfBits()) - kPageSize);
		ptr->startAging();
		return constructHandle(std::move(ptr));
	}

	static void activate(smarter::shared_ptr<AddressSpace, BindableHandle> space);

	AddressSpace(CtorToken);

	~AddressSpace();

	FutexRealm localFutexRealm;

	bool updatePageAccess(VirtualAddr address, PageFlags flags) {
		return pageSpace_.updatePageAccess(address, flags);
	}

private:
	Operations ops_;
	ClientPageSpace pageSpace_;
};
// Assert that VirtualSpace::dispose() does not count as a dispose() hook for allocate_rcu_shared().
static_assert(!HasDispose<AddressSpace>);

struct MemoryViewLockHandle {
	friend void swap(MemoryViewLockHandle &a, MemoryViewLockHandle &b) {
		using std::swap;
		swap(a._view, b._view);
		swap(a._offset, b._offset);
		swap(a._size, b._size);
		swap(a._active, b._active);
	}

	MemoryViewLockHandle() = default;

	MemoryViewLockHandle(smarter::shared_ptr<MemoryView> view, uintptr_t offset, size_t size)
	: _view{view}, _offset{offset}, _size{size}, _active{false} { }

	MemoryViewLockHandle(const MemoryViewLockHandle &) = delete;

	MemoryViewLockHandle(MemoryViewLockHandle &&other)
	: MemoryViewLockHandle{} {
		swap(*this, other);
	}

	~MemoryViewLockHandle();

	MemoryViewLockHandle &operator= (MemoryViewLockHandle other) {
		swap(*this, other);
		return *this;
	}

	explicit operator bool () {
		return _active;
	}

	void acquire() {
		assert(!_active);

		auto err = _view->lockRange(_offset, _size);
		if(err != Error::success)
			return;
		_active = true;
	}

private:
	smarter::shared_ptr<MemoryView> _view = nullptr;
	uintptr_t _offset = 0;
	size_t _size = 0;
	bool _active = false;
};

struct NamedMemoryViewLock : RcuProtected {
private:
	struct CtorToken {};

public:
	static std::expected<smarter::shared_ptr<NamedMemoryViewLock>, Error> create(
			MemoryViewLockHandle handle) {
		auto ptr = allocate_rcu_shared<NamedMemoryViewLock>(*kernelAlloc, CtorToken{},
				std::move(handle));
		return ptr;
	}

	NamedMemoryViewLock(CtorToken, MemoryViewLockHandle handle)
	: _handle{std::move(handle)} { }

	NamedMemoryViewLock(const NamedMemoryViewLock &) = delete;

	~NamedMemoryViewLock();

	NamedMemoryViewLock &operator= (const NamedMemoryViewLock &) = delete;

	// Releases the lock; otherwise, it would stay in place until the RCU grace period ends.
	void finalizeBeforeRcu();

private:
	MemoryViewLockHandle _handle;
};

void initializeReclaim();

inline void BindableHandle::increment() const {
	_space->_bindableCtr.increment();
}

inline void BindableHandle::decrement() const {
	if(_space->_bindableCtr.decrement_and_check_if_zero()) {
		_space->dispose();
		_space->selfPtr.policy().decrement();
	}
}

} // namespace thor
