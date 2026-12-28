#pragma once

#include <lil/imports.h>
#include <stddef.h>
#include <stdint.h>
#include <utility>

namespace ptl::gt {

// A set of ranges that do not overlap, in the order of their addresses. T has the members address
// and size and is derived from RangeNode<T>. This is a treap: a search tree that is also a heap of
// random priorities, which keeps it balanced.
template <typename T>
struct RangeNode {
	T *parent = nullptr;
	T *left = nullptr;
	T *right = nullptr;
	uint32_t priority = 0;
};

template <typename T>
class RangeSet {
public:
	RangeSet() = default;
	RangeSet(const RangeSet &) = delete;
	RangeSet &operator=(const RangeSet &) = delete;

	void insert(T *range) {
		// Xorshift. Linux: lib/random32.c has better ones, but this only has to be irregular.
		random_ ^= random_ << 13;
		random_ ^= random_ >> 17;
		random_ ^= random_ << 5;
		range->left = range->right = range->parent = nullptr;
		range->priority = random_;

		auto link = &root_;
		while (*link) {
			range->parent = *link;
			link = range->address < (*link)->address ? &(*link)->left : &(*link)->right;
		}
		*link = range;
		while (range->parent && range->parent->priority < range->priority)
			rotate_up(range);
	}

	void erase(T *range) {
		while (range->left || range->right) {
			auto left = range->left;
			auto right = range->right;
			rotate_up(!right || (left && left->priority > right->priority) ? left : right);
		}
		link_of(range) = nullptr;
		range->parent = nullptr;
	}

	// Returns the first range that ends after the address, or null.
	T *first_ending_after(uint64_t address) const {
		T *found = nullptr;
		for (auto range = root_; range;) {
			if (range->address + range->size > address) {
				found = range;
				range = range->left;
			} else {
				range = range->right;
			}
		}
		return found;
	}

	T *first() const { return first_ending_after(0); }

	// Returns null for the last one.
	static T *next(T *range) {
		if (range->right) {
			range = range->right;
			while (range->left)
				range = range->left;
			return range;
		}
		while (range->parent && range->parent->right == range)
			range = range->parent;
		return range->parent;
	}

private:
	T *&link_of(T *range) {
		auto parent = range->parent;
		if (!parent)
			return root_;
		return parent->left == range ? parent->left : parent->right;
	}

	// Swaps a range with its parent.
	void rotate_up(T *range) {
		auto parent = range->parent;
		link_of(parent) = range;
		range->parent = parent->parent;
		parent->parent = range;
		// What is between both changes sides.
		auto &inner = parent->left == range ? range->right : range->left;
		auto &old = parent->left == range ? parent->left : parent->right;
		old = inner;
		if (inner)
			inner->parent = parent;
		inner = parent;
	}

	T *root_ = nullptr;
	uint32_t random_ = 0x9E37'79B9;
};

} // namespace ptl::gt
