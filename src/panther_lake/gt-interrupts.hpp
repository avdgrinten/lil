#pragma once

#include <array>
#include <stdint.h>

#include "regs/gt.hpp"
#include "src/base.hpp"

namespace ptl::gt {

// What an interrupt of the GPU reports.
struct InterruptReport {
	// The GuC has sent messages.
	bool guc_message = false;
	// Jobs of an engine are done, by regs::Engine.
	std::array<bool, LIL_NUM_ENGINES> jobs_done{};

	// What makes no sense; each as the value of a register, or 0. The interrupts of a tile without
	// one of the GT:
	uint32_t unexpected = 0;
	bool has_unexpected = false;
	// The units, by their bits and the bank, that do not tell what they are:
	std::array<uint32_t, 2> units_without_identity{};
};

// Turns off all interrupts, whatever the firmware has enabled or left pending, and then lets the
// GuC and the engines raise theirs. They do not reach the kernel before enable_interrupts().
template <Generation G>
    requires GenIn<G, regs::PTL>
void reset_interrupts(GpuImpl<G> *gpu);

// Disables the top level and reads out and clears what is pending. Does not sleep, log or take
// locks, so that it can be called from an interrupt handler.
template <Generation G>
    requires GenIn<G, regs::PTL>
InterruptReport read_interrupts(GpuImpl<G> *gpu);

// Enables the top level. If something is pending, the GPU raises the next interrupt at once.
template <Generation G>
    requires GenIn<G, regs::PTL>
void enable_interrupts(GpuImpl<G> *gpu);

} // namespace ptl::gt
