#pragma once

#include <frg/manual_box.hpp>
#include <frg/span.hpp>
#include <frg/vector.hpp>
#include <thor-internal/address-space.hpp>
#include <thor-internal/coroutine.hpp>
#include <thor-internal/kernel-heap.hpp>
#include <stddef.h>

namespace thor {

// Firmware description that an IOMMU was discovered from. Also determines the meaning of the
// register base that identifies the unit.
enum class IommuKind {
	intelVtd,
	amdVi,
};

// Identifies the requester that a device issues DMA requests as.
struct SourceId {
	uint16_t segment;
	uint8_t bus;
	uint8_t slot;
	uint8_t function;
};

// Range of physical memory that a DMA space identity-maps.
struct DmaReservedRegion {
	uint64_t base;
	uint64_t size;
	bool readable;
	bool writable;
};

struct Iommu;

// A page space used specifically for DMA.
struct DmaSpace : VirtualSpace, RcuProtected {
	// Non-null iff an IOMMU translates this space.
	virtual Iommu *iommu() {
		return nullptr;
	}

protected:
	DmaSpace(VirtualOperations *ops)
	: VirtualSpace{ops} {
		faultless_ = true;
	}
};

struct Iommu : RcuProtected {
	Iommu(IommuKind kind, uint64_t registerBase, size_t id)
	: kind_{kind}, registerBase_{registerBase}, id_{id} {}

	IommuKind kind() const {
		return kind_;
	}

	uint64_t registerBase() const {
		return registerBase_;
	}

	size_t id() const {
		return id_;
	}

	// Creates a DMA space (i.e., one IOMMU domain) that this IOMMU translates. The reserved
	// regions are identity-mapped and taken out of the range that the space allocates from.
	virtual std::expected<smarter::shared_ptr<DmaSpace, BindableHandle>, Error>
	createDmaSpace(frg::span<const DmaReservedRegion> regions) = 0;

	// Attaches a device to a DMA space. A null space attaches the device in passthrough mode.
	// The device keeps the space alive until it is detached or attached to another space.
	virtual coroutine<std::expected<void, Error>>
	attachDevice(SourceId source, smarter::shared_ptr<DmaSpace, BindableHandle> space) = 0;

	// Detaches a device such that its DMA requests are blocked again.
	virtual coroutine<std::expected<void, Error>> detachDevice(SourceId source) = 0;

	// Enables translation. Until this is called, the unit is transparent and every requester
	// DMAs untranslated. Succeeds if translation is already enabled.
	virtual coroutine<void> enableTranslation() = 0;

private:
	const IommuKind kind_;
	const uint64_t registerBase_;
	const size_t id_;
};

// Registry of the IOMMUs that the kernel discovered from firmware. It is populated during boot
// and read-only afterwards.
void registerIommu(smarter::shared_ptr<Iommu> iommu);
smarter::shared_ptr<Iommu> lookupIommu(IommuKind kind, uint64_t registerBase);

struct NoopDmaSpace final : DmaSpace {
private:
	struct CtorToken {};

public:
	NoopDmaSpace(CtorToken) : DmaSpace(&ops_) {}

	static std::expected<smarter::shared_ptr<NoopDmaSpace, BindableHandle>, Error> create() {
		auto ptr = allocate_rcu_shared<NoopDmaSpace>(*kernelAlloc, CtorToken{});
		ptr->selfPtr = ptr;
		// The first page is never handed out.
		ptr->setupInitialHole(kPageSize, (1UL << 39) - kPageSize);
		return constructHandle(std::move(ptr));
	}

	struct NoopVirtualOperations final : VirtualOperations {
		void retire(RetireNode *node) override;

		bool submitShootdown(ShootNode *node) override;

		frg::expected<Error, PagesAffected> mapPresentPages(
		    VirtualAddr va,
		    MemoryView *view,
		    uintptr_t offset,
		    size_t size,
		    PageFlags flags,
		    CachingMode mode,
		    RevokeBatch &batch,
		    PageMagazine &tables
		) override;

		frg::expected<Error, PagesAffected>
		restrictPages(VirtualAddr va, size_t size, PageFlags flags, RevokeBatch &batch) override;

		frg::expected<Error, PagesAffected> faultPage(
		    VirtualAddr va,
		    MemoryView *view,
		    uintptr_t offset,
		    FetchFlags fetchFlags,
		    PageFlags flags,
		    CachingMode mode,
		    RevokeBatch &batch,
		    PageMagazine &tables
		) override;

		frg::expected<Error, PagesAffected>
		cleanPages(VirtualAddr va, size_t size, RevokeBatch &batch) override;

		frg::expected<Error, PagesAffected>
		unmapPages(VirtualAddr va, size_t size, RevokeBatch &batch) override;

		frg::expected<Error, PagesAffected>
		agePages(VirtualAddr va, size_t size, bool vacate, RevokeBatch &batch) override;
	};

private:
	NoopVirtualOperations ops_{};
};

}
