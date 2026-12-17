#include <frg/container_of.hpp>
#include <thor-internal/address-space.hpp>
#include <thor-internal/iommu.hpp>
#include <thor-internal/ipl.hpp>
#include <thor-internal/rcu.hpp>
#include <thor-internal/stream.hpp>
#include <thor-internal/thread.hpp>
#include <thor-internal/universe.hpp>

namespace thor {

namespace {
	constexpr bool logCleanup = false;

	template<typename Node>
	frg::unique_ptr<Node, KernelAlloc> allocateNode() {
		static_assert(sizeof(Node) <= Allocator::maxInfallibleSize);
		auto memory = kernelAlloc->allocate(sizeof(Node));
		return frg::unique_ptr<Node, KernelAlloc>{*kernelAlloc, new (memory) Node{}};
	}
}

template<>
AnyDescriptor AnyDescriptor::make<DescriptorType::universe>(
		smarter::shared_ptr<Universe, AttachableHandle> ptr, uint32_t rights) {
	static_assert(IsRcuProtected<Universe>);
	assert(ptr);

	AnyDescriptor descriptor;
	descriptor.type_ = DescriptorType::universe;
	descriptor.rights_ = rights;
	descriptor.object_ = ptr.get();
	descriptor.ctr_ = &ptr->attachableCtr_;
	ptr.release();
	return descriptor;
}

template<>
AnyDescriptor AnyDescriptor::make<DescriptorType::thread>(
		smarter::shared_ptr<Thread, ActiveHandle> ptr, uint32_t rights) {
	static_assert(IsRcuProtected<Thread>);
	assert(ptr);

	AnyDescriptor descriptor;
	descriptor.type_ = DescriptorType::thread;
	descriptor.rights_ = rights;
	descriptor.object_ = ptr.get();
	descriptor.ctr_ = &ptr->_activeCtr;
	ptr.release();
	return descriptor;
}

template<>
AnyDescriptor AnyDescriptor::make<DescriptorType::addressSpace>(
		smarter::shared_ptr<AddressSpace, BindableHandle> ptr, uint32_t rights) {
	static_assert(IsRcuProtected<AddressSpace>);
	assert(ptr);

	AnyDescriptor descriptor;
	descriptor.type_ = DescriptorType::addressSpace;
	descriptor.rights_ = rights;
	descriptor.object_ = ptr.get();
	descriptor.ctr_ = &ptr->_bindableCtr;
	ptr.release();
	return descriptor;
}

template<>
AnyDescriptor AnyDescriptor::make<DescriptorType::virtualizedSpace>(
		smarter::shared_ptr<VirtualizedPageSpace, BindableHandle> ptr, uint32_t rights) {
	static_assert(IsRcuProtected<VirtualizedPageSpace>);
	assert(ptr);

	AnyDescriptor descriptor;
	descriptor.type_ = DescriptorType::virtualizedSpace;
	descriptor.rights_ = rights;
	descriptor.object_ = ptr.get();
	descriptor.ctr_ = &ptr->_bindableCtr;
	ptr.release();
	return descriptor;
}

template<>
AnyDescriptor AnyDescriptor::make<DescriptorType::dmaSpace>(
		smarter::shared_ptr<DmaSpace, BindableHandle> ptr, uint32_t rights) {
	static_assert(IsRcuProtected<DmaSpace>);
	assert(ptr);

	AnyDescriptor descriptor;
	descriptor.type_ = DescriptorType::dmaSpace;
	descriptor.rights_ = rights;
	descriptor.object_ = ptr.get();
	descriptor.ctr_ = &ptr->_bindableCtr;
	ptr.release();
	return descriptor;
}

template<>
smarter::shared_ptr<DmaSpace, BindableHandle>
AnyDescriptor::adopt_<DescriptorType::dmaSpace>(void *object, uint8_t, smarter::counter *) {
	auto space = static_cast<DmaSpace *>(object);
	return smarter::shared_ptr<DmaSpace, BindableHandle>{
		smarter::adopt_rc, space, BindableHandle{space}
	};
}

void AnyDescriptor::releaseOnZero_() {
	switch(type_) {
	case DescriptorType::universe: {
		auto universe = static_cast<Universe *>(object_);
		universe->dispose();
		universe->selfPtr_.policy().decrement();
		break;
	}
	case DescriptorType::thread: {
		auto thread = static_cast<Thread *>(object_);
		thread->dispose();
		thread->self.policy().decrement();
		break;
	}
	case DescriptorType::addressSpace: {
		auto space = static_cast<AddressSpace *>(object_);
		space->dispose();
		space->selfPtr.policy().decrement();
		break;
	}
	case DescriptorType::virtualizedSpace: {
		auto space = static_cast<VirtualizedPageSpace *>(object_);
		space->dispose();
		space->selfPtr.policy().decrement();
		break;
	}
	case DescriptorType::dmaSpace: {
		auto space = static_cast<DmaSpace *>(object_);
		space->dispose();
		space->selfPtr.policy().decrement();
		break;
	}
	case DescriptorType::lane:
	case DescriptorType::sequencedEvent: {
		static_cast<TwoPeerObject *>(object_)->handlePeersZero(static_cast<int>(extra_));
		break;
	}
	default: {
		// All remaining descriptor types hold a reference through the meta object's counter.
		smarter::meta_object_base::from_ctr(ctr_)->finalize();
		break;
	}
	}
}

std::expected<smarter::shared_ptr<Universe, AttachableHandle>, Error>
Universe::create(uint64_t depth) {
	auto ptr = allocate_rcu_shared<Universe>(*kernelAlloc, CtorToken{}, depth);
	ptr->selfPtr_ = ptr;

	// The AttachableHandles own one reference to the Universe until dispose() is done.
	auto universe = ptr.get();
	universe->attachableCtr_.setup(smarter::adopt_rc, 1);
	ptr.release();
	return smarter::shared_ptr<Universe, AttachableHandle>{
		smarter::adopt_rc, universe, AttachableHandle{universe}
	};
}

Universe::Universe(CtorToken, uint64_t depth)
: depth_{depth} { }

auto Universe::slotAt_(uint32_t index) -> Slot * {
	auto mid = top_[index >> (midShift + leafShift)].load(std::memory_order_relaxed);
	auto leaf = mid->leaves[(index >> leafShift) & (midSize - 1)].load(std::memory_order_relaxed);
	return &leaf->slots[index & (leafSize - 1)];
}

void Universe::setLink_(Slot *slot, uint32_t next) {
	auto value = slot->state.load(std::memory_order_relaxed);
	slot->state.store((value & ~slotIndexMask) | next, std::memory_order_relaxed);
}

std::expected<Handle, Error> Universe::attachDescriptor(AnyDescriptor descriptor) {
	Handle handle;
	FRG_TRY(attachDescriptors_({&descriptor, 1}, {&handle, 1}));
	return handle;
}

// On failure, the caller drops the descriptors after the locks are released.
std::expected<void, Error> Universe::attachDescriptors_(std::span<AnyDescriptor> descriptors,
		std::span<Handle> handles) {
	assert(descriptors.size() == handles.size());

	// This check guarantees that universes cannot keep each other open in a cycle.
	for(auto &descriptor : descriptors) {
		if(!descriptor.is<DescriptorType::universe>())
			continue;
		if(static_cast<Universe *>(descriptor.raw_object())->depth_ <= depth_)
			return std::unexpected{Error::rankViolation};
	}

	// Nodes are allocated without holding locks such that the allocation can block for memory.
	frg::unique_ptr<Mid, KernelAlloc> mid{*kernelAlloc};
	frg::unique_ptr<Leaf, KernelAlloc> leaf{*kernelAlloc};
	while(true) {
		Backing backing;
		{
			auto irqLock = frg::guard(&irqMutex());
			auto guard = frg::guard(&lock_);

			if(closed_)
				return std::unexpected{Error::deadUniverse};
			backing = FRG_TRY(backSlots_(descriptors.size(), mid, leaf));
			if(backing == Backing::complete) {
				for(size_t i = 0; i < descriptors.size(); ++i)
					handles[i] = attachLocked_(descriptors[i]);
				return {};
			}
		}

		// A missing mid node implies that the leaf below it is also missing.
		if(backing == Backing::needsMid)
			mid = allocateNode<Mid>();
		if(!leaf)
			leaf = allocateNode<Leaf>();
	}
}

auto Universe::backSlots_(size_t n, frg::unique_ptr<Mid, KernelAlloc> &mid,
		frg::unique_ptr<Leaf, KernelAlloc> &leaf) -> std::expected<Backing, Error> {
	// Only slots that cannot be taken from the free list need to be opened.
	size_t numFree = 0;
	for(auto index = freeHead_; numFree < n && index != nilIndex; ) {
		++numFree;
		if(index == freeTail_)
			break;
		index = static_cast<uint32_t>(
				slotAt_(index)->state.load(std::memory_order_relaxed) & slotIndexMask);
	}
	auto numFresh = n - numFree;
	if(numFresh > (size_t{1} << slotIndexBits) - numSlots_)
		return std::unexpected{Error::noHandleSlots};

	while(numSlots_ + numFresh > capacity_) {
		auto leafIndex = capacity_ >> leafShift;
		auto &midLink = top_[leafIndex >> midShift];
		auto installedMid = midLink.load(std::memory_order_relaxed);
		if(!installedMid) {
			if(!mid)
				return Backing::needsMid;
			installedMid = mid.release();
			midLink.store(installedMid, std::memory_order_release);
		}
		if(!leaf)
			return Backing::needsLeaf;
		installedMid->leaves[leafIndex & (midSize - 1)]
				.store(leaf.release(), std::memory_order_release);
		capacity_ += leafSize;
	}
	return Backing::complete;
}

Handle Universe::attachLocked_(AnyDescriptor &descriptor) {
	assert(descriptor.type() != DescriptorType::none);

	Slot *slot;
	uint32_t index;
	if(freeHead_ != nilIndex) {
		index = freeHead_;
		slot = slotAt_(index);
		if(freeHead_ == freeTail_) {
			freeHead_ = nilIndex;
			freeTail_ = nilIndex;
		}else{
			freeHead_ = static_cast<uint32_t>(
					slot->state.load(std::memory_order_relaxed) & slotIndexMask);
		}
	}else{
		assert(numSlots_ < capacity_);
		index = static_cast<uint32_t>(numSlots_++);
		slot = slotAt_(index);
	}

	auto generation = (slot->state.load(std::memory_order_relaxed) & ~invalidMarker)
			>> slotIndexBits;
	auto handle = (generation << slotIndexBits) | index;
	slot->object = descriptor.raw_object();
	slot->ctr = descriptor.raw_ctr();
	slot->type = descriptor.type();
	slot->extra = descriptor.raw_extra();
	slot->rights = descriptor.rights();
	// The slot takes ownership of the descriptor's reference.
	descriptor.release();
	slot->state.store(handle, std::memory_order_release);
	return static_cast<Handle>(handle);
}

frg::optional<AnyDescriptor> Universe::detachDescriptor(Handle handle) {
	if(handle <= 0)
		return frg::null_opt;
	auto h = static_cast<uint64_t>(handle);

	auto irqLock = frg::guard(&irqMutex());
	auto guard = frg::guard(&lock_);

	auto slot = slotFor_(h);
	if(!slot || slot->state.load(std::memory_order_relaxed) != h)
		return frg::null_opt;

	AnyDescriptor descriptor{smarter::adopt_rc, slot->type, slot->extra, slot->rights,
			slot->object, slot->ctr};

	auto generation = h >> slotIndexBits;
	auto index = static_cast<uint32_t>(h & slotIndexMask);
	if(generation + 1 == (uint64_t{1} << generationBits)) {
		// The slot's possible generations are exhausted. It is never reused.
		slot->state.store(invalidMarker | h, std::memory_order_relaxed);
	}else{
		slot->state.store(invalidMarker | ((generation + 1) << slotIndexBits),
				std::memory_order_relaxed);
		if(pendingTail_ != nilIndex) {
			setLink_(slotAt_(pendingTail_), index);
		} else {
			pendingHead_ = index;
		}
		pendingTail_ = index;
		if(!rcuInFlight_) {
			retiringHead_ = pendingHead_;
			retiringTail_ = pendingTail_;
			pendingHead_ = nilIndex;
			pendingTail_ = nilIndex;
			rcuInFlight_ = true;
			// The reference is dropped by recycleRcu_() once the last batch drains.
			selfPtr_.policy().increment();
			submitRcu(this, &recycleRcu_);
		}
	}

	// The caller releases the returned descriptor without holding the lock.
	return descriptor;
}

Universe::~Universe() {
	if(logCleanup)
		debugLogger() << "thor: Universe is deallocated" << frg::endlog;

	// sweepRcu_() already released all descriptors.
	assert(closed_);

	for(auto &midLink : top_) {
		auto mid = midLink.load(std::memory_order_relaxed);
		if(!mid)
			continue;
		for(auto &leafLink : mid->leaves)
			frg::destruct(*kernelAlloc, leafLink.load(std::memory_order_relaxed));
		frg::destruct(*kernelAlloc, mid);
	}
}

void Universe::dispose() {
	if(logCleanup)
		debugLogger() << "thor: Universe is closed after no more handles keep it open" << frg::endlog;

	{
		auto irqLock = frg::guard(&irqMutex());
		auto guard = frg::guard(&lock_);

		closed_ = true;
	}

	// Release the descriptors from an RCU callback (and not from this function)
	// such that nested universes are not released recursively.
	// The reference is dropped by sweepRcu_().
	selfPtr_.policy().increment();
	submitRcu(&sweepRcuNode_, &sweepRcu_);
}

void Universe::sweepRcu_(RcuCallable *base) {
	auto self = frg::container_of(base, &Universe::sweepRcuNode_);

	// numSlots_ does not change anymore since closed_ was set before this callback was submitted.
	for(uint32_t i = 0; i < self->numSlots_; ++i) {
		AnyDescriptor descriptor;
		{
			auto irqLock = frg::guard(&irqMutex());
			auto guard = frg::guard(&self->lock_);

			auto slot = self->slotAt_(i);
			auto h = slot->state.load(std::memory_order_relaxed);
			if(h & invalidMarker)
				continue;

			descriptor = AnyDescriptor{smarter::adopt_rc, slot->type, slot->extra, slot->rights,
					slot->object, slot->ctr};
			// The slot is never reused.
			slot->state.store(invalidMarker | h, std::memory_order_relaxed);
		}

		// Note that the descriptor is released outside of the locks.
	}

	// May destroy the Universe; must not hold lock_ here.
	self->selfPtr_.policy().decrement();
}

// Runs after a grace period has passed since the retiring batch was closed.
void Universe::recycleRcu_(RcuCallable *base) {
	auto self = static_cast<Universe *>(base);

	bool resubmit;
	{
		auto irqLock = frg::guard(&irqMutex());
		auto guard = frg::guard(&self->lock_);

		if(self->freeTail_ != nilIndex) {
			self->setLink_(self->slotAt_(self->freeTail_), self->retiringHead_);
		} else {
			self->freeHead_ = self->retiringHead_;
		}
		self->freeTail_ = self->retiringTail_;
		self->retiringHead_ = nilIndex;
		self->retiringTail_ = nilIndex;

		resubmit = self->pendingHead_ != nilIndex;
		if(resubmit) {
			self->retiringHead_ = self->pendingHead_;
			self->retiringTail_ = self->pendingTail_;
			self->pendingHead_ = nilIndex;
			self->pendingTail_ = nilIndex;
		} else {
			self->rcuInFlight_ = false;
		}
	}
	if(resubmit) {
		submitRcu(self, &recycleRcu_);
	} else {
		// May destroy the Universe; must not hold lock_ here.
		self->selfPtr_.policy().decrement();
	}
}

} // namespace thor
