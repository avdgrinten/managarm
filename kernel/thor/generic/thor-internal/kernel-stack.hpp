#pragma once

#include <expected>
#include <stdint.h>
#include <stddef.h>
#include <utility>
#include <thor-internal/error.hpp>

namespace thor {

struct StackBase {
	void *sp;
};

struct UniqueKernelStack {
	static constexpr size_t kSize = 0xF000;

	// Fails with Error::noMemory if physical or kernel virtual memory is exhausted.
	static std::expected<UniqueKernelStack, Error> make();

	// Like make() but panics on failure. Only for boot-time stacks and kernel fibers.
	static UniqueKernelStack makeInfallible();

	friend void swap(UniqueKernelStack &a, UniqueKernelStack &b) {
		using std::swap;
		swap(a._base, b._base);
	}

	UniqueKernelStack()
	: _base(nullptr) { }

	UniqueKernelStack(const UniqueKernelStack &other) = delete;

	UniqueKernelStack(UniqueKernelStack &&other)
	: UniqueKernelStack() {
		swap(*this, other);
	}

	~UniqueKernelStack();

	UniqueKernelStack &operator= (UniqueKernelStack other) {
		swap(*this, other);
		return *this;
	}

	StackBase base() {
		return StackBase{_base};
	}
	void *basePtr() {
		return _base;
	}
	uintptr_t baseAddress() {
		return reinterpret_cast<uintptr_t>(_base);
	}

	template<typename T, typename... Args>
	T *embed(Args &&... args) {
		// TODO: Do not use a magic number as stack alignment here.
		_base -= (sizeof(T) + 15) & ~size_t{15};
		return new (_base) T{std::forward<Args>(args)...};
	}

	bool contains(void *sp) {
		return uintptr_t(sp) >= uintptr_t(_base) + kSize
				&& uintptr_t(sp) <= uintptr_t(_base);
	}

private:
	explicit UniqueKernelStack(char *base)
	: _base(base) { }

	char *_base;
};

} // namespace thor
