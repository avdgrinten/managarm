#pragma once

// ----------------------------------------------------------------
// Range allocator.
// ----------------------------------------------------------------

#include <assert.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <algorithm>
#include <optional>
#include <set>

struct range_allocator {
private:
	struct node {
		uint64_t off;
		unsigned int ord;

		friend bool operator< (const node &u, const node &v) {
			if(u.ord != v.ord)
				return u.ord < v.ord;
			return u.off < v.off;
		}
	};

	static unsigned int clz(unsigned long x) {
		return __builtin_clzl(x);
	}

public:
	static unsigned int round_order(size_t size) {
		assert(size >= 1);
		if(size == 1)
			return 0;
		return CHAR_BIT * sizeof(size_t) - clz(size - 1);
	}

	// Allocates from the 2^order bytes at base, which has to be a multiple of that size.
	range_allocator(unsigned int order, unsigned int granularity, uint64_t base = 0)
	: _order{order}, _granularity{granularity} {
		assert(!(base & ((uint64_t(1) << order) - 1)));
		_nodes.insert(node{base, order});
	}

	uint64_t allocate(size_t size) {
		return allocate_order(std::max(_granularity, round_order(size)));
	}

	// Like allocate(), but returns std::nullopt if no free range is large enough.
	std::optional<uint64_t> try_allocate(size_t size) {
		auto order = std::max(_granularity, round_order(size));
		if(_nodes.lower_bound(node{0, order}) == _nodes.end())
			return std::nullopt;
		return allocate_order(order);
	}

	uint64_t allocate_order(unsigned int order) {
		assert(order >= _granularity);

		auto it = _nodes.lower_bound(node{0, order});
		assert(it != _nodes.end());

		auto offset = it->off;

		while(it->ord != order) {
			assert(it->ord > order);
			auto high = _nodes.insert(it,
					node{it->off + (uint64_t(1) << (it->ord - 1)), it->ord - 1});
			auto low = _nodes.insert(high, node{it->off, it->ord - 1});
			_nodes.erase(it);
			it = low;
		}
		_nodes.erase(it);

		return offset;
	}

	void free(uint64_t offset, size_t size) {
		return free_order(offset, std::max(_granularity, round_order(size)));
	}

	void free_order(uint64_t offset, unsigned int order) {
		assert(order >= _granularity);

		// Merge with the buddy while it is free.
		while(order < _order) {
			auto buddy = _nodes.find(node{offset ^ (uint64_t(1) << order), order});
			if(buddy == _nodes.end())
				break;
			_nodes.erase(buddy);
			offset &= ~(uint64_t(1) << order);
			order++;
		}
		_nodes.insert(node{offset, order});
	}

private:
	std::set<node> _nodes;
	unsigned int _order;
	unsigned int _granularity;
};

