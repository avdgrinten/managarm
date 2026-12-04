#pragma once

#include <frg/vector.hpp>
#include <frg/variant.hpp>
#include <thor-internal/event.hpp>
#include <thor-internal/memory-view.hpp>
#include <thor-internal/rcu-base.hpp>

namespace thor {

struct BoundKernlet;

enum class KernletParameterType {
	null,
	offset,
	memoryView,
	bitsetEvent
};

struct KernletParameterDefn {
	KernletParameterType type;
	size_t offset;
};

struct KernletObject : RcuProtected {
	// This is only required so that BoundKernlet can access the _entry.
	// TODO: Add a getIrqAutomationEntry() function instead.
	friend struct BoundKernlet;

private:
	struct CtorToken {};

public:
	static std::expected<smarter::shared_ptr<KernletObject>, Error> create(
			void *entry, const frg::vector<KernletParameterType, KernelAlloc> &bind_types);

	KernletObject(CtorToken, void *entry,
			const frg::vector<KernletParameterType, KernelAlloc> &bind_types);

	size_t instanceSize();
	size_t numberOfBindParameters();
	const KernletParameterDefn &defnOfBindParameter(size_t index);

private:
	void *_entry;
	frg::vector<KernletParameterDefn, KernelAlloc> _bindDefns;
	size_t _instanceSize;
};

struct BoundKernlet : RcuProtected {
private:
	struct CtorToken {};

public:
	static std::expected<smarter::shared_ptr<BoundKernlet>, Error> create(
			smarter::shared_ptr<KernletObject> object);

	// Size of the kernel virtual memory window of a bound memory view.
	static constexpr size_t windowSize = 0x10000;

	BoundKernlet(CtorToken, smarter::shared_ptr<KernletObject> object);

	~BoundKernlet();

	KernletObject *object() {
		return _object.get();
	}

	const void *instanceStruct() {
		return _instance;
	}

	void setupOffsetBinding(size_t index, uint32_t offset);
	// Takes ownership of the window (of windowSize bytes) that maps the first size bytes of
	// the memory view. The range must be locked; it is unlocked when the BoundKernlet is destructed.
	void setupMemoryViewBinding(size_t index, smarter::shared_ptr<MemoryView> memory,
			size_t size, void *p);
	void setupBitsetEventBinding(size_t index, smarter::shared_ptr<BitsetEvent> event);

	int invokeIrqAutomation();

private:
	struct MemoryViewBinding {
		smarter::shared_ptr<MemoryView> memory;
		size_t size;
		void *window;
	};

	smarter::shared_ptr<KernletObject> _object;
	char *_instance;
	frg::vector<MemoryViewBinding, KernelAlloc> _memoryViewBindings{*kernelAlloc};
};

void initializeKernletCtl();

} // namespace thor
