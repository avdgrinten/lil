#pragma once

#include <array>
#include <span>
#include <stddef.h>
#include <stdint.h>

namespace ptl::gt {

// A page fault, as the GuC describes it.
//
// Linux v7.3: drivers/gpu/drm/xe/xe_guc_fwif.h, struct xe_guc_pagefault_desc and struct
// xe_guc_pagefault_reply, and xe_guc_pagefault.c
class PageFault {
public:
	static constexpr size_t num_dwords = 4;

	constexpr explicit PageFault(std::span<const uint32_t, num_dwords> dwords)
	: dwords_{dwords[0], dwords[1], dwords[2], dwords[3]} {}

	// The ID of the address space.
	constexpr uint32_t address_space() const { return dwords_[1] >> 12; }
	constexpr uint64_t address() const {
		return uint64_t{dwords_[3]} << 32 | (dwords_[2] & ~uint32_t{0xFFF});
	}
	constexpr bool is_write() const { return (dwords_[2] & 0x3) == 1; }
	constexpr bool is_atomic() const { return (dwords_[2] & 0x3) == 2; }
	// Whether nothing depends on the result.
	constexpr bool is_prefetch() const { return dwords_[2] >> 11 & 1; }

	// The data of the response which says that the fault is not resolved.
	constexpr std::array<uint32_t, 2> rejection() const {
		constexpr uint32_t valid = 1u << 0;
		// Linux calls this bit PFR_SUCCESS, but sets it if there was an error.
		constexpr uint32_t unresolved = 1u << 1;
		constexpr uint32_t fault_response = 1u << 10;

		const uint32_t function = dwords_[2] >> 4 & 0x3F;
		const uint32_t engine_instance = dwords_[0] >> 19 & 0x3F;
		const uint32_t engine_class = dwords_[0] >> 25 & 0x7;
		// Means nothing to lil.
		const uint32_t cookie = dwords_[0] >> 28 | (dwords_[1] & 0xFFF) << 4;
		return {
		    valid | unresolved | fault_response | address_space() << 12,
		    function | uint32_t{is_prefetch()} << 6 | engine_instance << 7 | engine_class << 13
		        | cookie << 16,
		};
	}

private:
	std::array<uint32_t, num_dwords> dwords_{};
};

} // namespace ptl::gt
