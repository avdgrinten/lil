#pragma once

#include <lil/imports.h>
#include <optional>
#include <stddef.h>
#include <stdint.h>

// Allocators that do not allocate memory themselves, so that they can be used with a lock held.

namespace ptl::gt {

// A bit per object, which is set if the object is in use.
template <size_t N>
class Bitmap {
public:
	bool get(size_t index) const { return words_[index / 64] >> (index % 64) & 1; }

	void set(size_t index, bool value) {
		auto bit = uint64_t{1} << (index % 64);
		words_[index / 64] = value ? words_[index / 64] | bit : words_[index / 64] & ~bit;
	}

	// Whether all objects from index on are free.
	bool is_free(size_t index, size_t count) const {
		for (size_t i = index; i < index + count;) {
			if (!(i % 64) && index + count - i >= 64) {
				if (words_[i / 64])
					return false;
				i += 64;
			} else if (get(i++)) {
				return false;
			}
		}
		return true;
	}

private:
	uint64_t words_[(N + 63) / 64]{};
};

// Hands out numbers from First to End - 1, the lowest ones first.
template <uint32_t First, uint32_t End>
class IdAllocator {
public:
	std::optional<uint32_t> allocate() {
		for (uint32_t id = First; id < End; id++) {
			if (used_.get(id))
				continue;
			used_.set(id, true);
			return id;
		}
		return std::nullopt;
	}

	void free(uint32_t id) {
		lil_assert(used_.get(id));
		used_.set(id, false);
	}

private:
	Bitmap<End> used_;
};

// Hands out addresses of the GTT from Base on, for whole pages. Sizes are rounded up to powers of
// two, and the addresses are aligned to that.
template <uint32_t Base, size_t Size>
class GttAllocator {
public:
	static constexpr size_t page_size = 0x1000;

	std::optional<uint32_t> allocate(size_t size) {
		auto count = pages(size);
		for (size_t i = 0; i + count <= Size / page_size; i += count) {
			if (!used_.is_free(i, count))
				continue;
			mark(i, count, true);
			return static_cast<uint32_t>(Base + i * page_size);
		}
		return std::nullopt;
	}

	void free(uint32_t address, size_t size) {
		mark((address - Base) / page_size, pages(size), false);
	}

private:
	static size_t pages(size_t size) {
		size_t count = 1;
		while (count * page_size < size)
			count *= 2;
		return count;
	}

	void mark(size_t index, size_t count, bool used) {
		for (size_t i = index; i < index + count; i++)
			used_.set(i, used);
	}

	Bitmap<Size / page_size> used_;
};

} // namespace ptl::gt
