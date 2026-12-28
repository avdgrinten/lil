#include <bit>
#include <lil/imports.h>
#include <utility>

#include "regs/gt-interrupts.hpp"
#include "src/gpu.hpp"
#include "src/panther_lake/gt-interrupts.hpp"
#include "src/panther_lake/ptl.hpp"

using namespace regs::interrupts;
using regs::Engine;
using regs::get;
using regs::InterruptBank;
using regs::InterruptEnable;
using regs::InterruptMask;
using regs::OtherInterrupt;

namespace {

// Linux polls for the identity of an interrupt for 100 us as well: xe_irq.c, gt_engine_identity()
constexpr uint64_t identity_timeout_ns = 100'000;

constexpr uint32_t all = ~uint32_t{0};

// Linux: xe_hw_engine_types.h, enum xe_engine_class, and xe_irq_regs.h, OTHER_GUC_INSTANCE
constexpr uint8_t render_class = 0;
constexpr uint8_t copy_class = 3;
constexpr uint8_t other_class = 4;
constexpr uint8_t guc_instance = 0;

// The GuC has written a message. Linux: xe_guc_regs.h, GUC_INTR_GUC2HOST
constexpr uint16_t guc_message_event = 1u << 15;
// A command requested the interrupt. Linux: GT_MI_USER_INTERRUPT
constexpr uint16_t user_event = 1u << 0;

template <typename Reg, Generation G>
constexpr regs::Value<Reg, G> raw(uint32_t value) {
	return regs::Value<Reg, G>{value};
}

// Linux: xe_irq.c, gt_irq_handler() and gt_engine_identity()
template <Generation G>
void read_bank(regs::Mmio<G> mmio, InterruptBank bank, ptl::gt::InterruptReport &report) {
	auto pending = regs::read<GT_INTERRUPTS>(mmio, bank);
	for (auto left = pending.raw(); left; left &= left - 1) {
		const uint32_t unit = left & -left;
		regs::write<INTERRUPT_SELECTOR>(mmio, bank, raw<INTERRUPT_SELECTOR, G>(unit));

		const auto start = lil_get_time_ns();
		auto identity = regs::read<INTERRUPT_IDENTITY>(mmio, bank);
		while (!get<INTERRUPT_IDENTITY::Valid>(identity)
		       && lil_get_time_ns() - start < identity_timeout_ns)
			identity = regs::read<INTERRUPT_IDENTITY>(mmio, bank);
		if (!get<INTERRUPT_IDENTITY::Valid>(identity)) {
			report.units_without_identity[std::to_underlying(bank)] |= unit;
			continue;
		}
		regs::write<INTERRUPT_IDENTITY>(mmio, bank, identity);

		const auto unit_class = get<INTERRUPT_IDENTITY::Class>(identity);
		const auto instance = get<INTERRUPT_IDENTITY::Instance>(identity);
		const auto events = get<INTERRUPT_IDENTITY::Events>(identity);
		if (unit_class == other_class && instance == guc_instance)
			report.guc_message |= (events & guc_message_event) != 0;
		if (!(events & user_event))
			continue;
		if (unit_class == render_class)
			report.jobs_done[LIL_ENGINE_RENDER] = true;
		else if (unit_class == copy_class)
			report.jobs_done[instance ? LIL_ENGINE_COPY8 : LIL_ENGINE_COPY0] = true;
	}
	// The messages and the progress of the jobs are only read afterwards, so that whatever happens
	// now raises an interrupt.
	regs::write<GT_INTERRUPTS>(mmio, bank, pending);
}

} // namespace

namespace ptl::gt {

// Linux: xe_irq.c, xe_irq_reset() and xe_irq_postinstall(), and xe_guc.c, guc_enable_irq()
template <Generation G>
    requires GenIn<G, regs::PTL>
void reset_interrupts(GpuImpl<G> *gpu) {
	auto mmio = gpu->mmio();

	regs::write<TOP_INTERRUPTS>(mmio, raw<TOP_INTERRUPTS, G>(0));
	regs::write<TOP_INTERRUPTS>(mmio, regs::read<TOP_INTERRUPTS>(mmio));
	for (auto units : regs::all<InterruptEnable, G>)
		regs::write<INTERRUPT_ENABLE>(mmio, units, raw<INTERRUPT_ENABLE, G>(0));
	for (auto units : regs::all<InterruptMask, G>)
		regs::write<INTERRUPT_MASK>(mmio, units, raw<INTERRUPT_MASK, G>(all));
	regs::write<DISPLAY_INTERRUPTS>(mmio, raw<DISPLAY_INTERRUPTS, G>(0));
	for (auto unit : regs::all<OtherInterrupt, G>) {
		regs::write<OTHER_INTERRUPT_MASK>(mmio, unit, raw<OTHER_INTERRUPT_MASK, G>(all));
		regs::write<OTHER_INTERRUPT_ENABLE>(mmio, unit, raw<OTHER_INTERRUPT_ENABLE, G>(0));
		// A second interrupt may be waiting behind the first one.
		for (int i = 0; i < 2; i++) {
			regs::write<OTHER_INTERRUPT_STATUS>(mmio, unit, raw<OTHER_INTERRUPT_STATUS, G>(all));
			(void)regs::read<OTHER_INTERRUPT_STATUS>(mmio, unit);
		}
	}
	regs::write<TILE_INTERRUPTS>(mmio, raw<TILE_INTERRUPTS, G>(all));

	constexpr uint16_t none = 0xFFFF;
	regs::write<INTERRUPT_ENABLE>(
	    mmio, InterruptEnable::Guc, INTERRUPT_ENABLE::Upper{guc_message_event}
	);
	regs::write<INTERRUPT_MASK>(
	    mmio,
	    InterruptMask::Guc,
	    INTERRUPT_MASK::Upper{static_cast<uint16_t>(~guc_message_event)},
	    INTERRUPT_MASK::Lower{none}
	);

	// Linux: xe_irq.c, xe_irq_enable_hwe()
	constexpr uint16_t all_but_user = static_cast<uint16_t>(~user_event);
	regs::write<INTERRUPT_ENABLE>(
	    mmio,
	    InterruptEnable::Engines,
	    INTERRUPT_ENABLE::Upper{user_event},
	    INTERRUPT_ENABLE::Lower{user_event}
	);
	for (auto unit : {InterruptMask::Render, InterruptMask::Copy0})
		regs::write<INTERRUPT_MASK>(
		    mmio, unit, INTERRUPT_MASK::Upper{all_but_user}, INTERRUPT_MASK::Lower{none}
		);
	// Linux does not distinguish the units of this one.
	regs::write<INTERRUPT_MASK>(
	    mmio,
	    InterruptMask::Copy8,
	    INTERRUPT_MASK::Upper{all_but_user},
	    INTERRUPT_MASK::Lower{all_but_user}
	);
}

// Linux: xe_irq.c, dg1_irq_handler()
template <Generation G>
    requires GenIn<G, regs::PTL>
InterruptReport read_interrupts(GpuImpl<G> *gpu) {
	auto mmio = gpu->mmio();
	InterruptReport report;

	regs::write<TOP_INTERRUPTS>(mmio, raw<TOP_INTERRUPTS, G>(0));
	auto top = regs::read<TOP_INTERRUPTS>(mmio);
	regs::write<TOP_INTERRUPTS>(mmio, top);
	if (!get<TOP_INTERRUPTS::Tile0>(top))
		return report;

	auto tile = regs::read<TILE_INTERRUPTS>(mmio);
	regs::write<TILE_INTERRUPTS>(mmio, tile);
	auto banks = get<TILE_INTERRUPTS::Gt>(tile);
	for (auto bank : regs::all<InterruptBank, G>) {
		if (banks >> std::to_underlying(bank) & 1)
			read_bank(mmio, bank, report);
	}
	if (!banks) {
		report.unexpected = tile.raw();
		report.has_unexpected = true;
	}
	return report;
}

template <Generation G>
    requires GenIn<G, regs::PTL>
void enable_interrupts(GpuImpl<G> *gpu) {
	regs::write<TOP_INTERRUPTS>(gpu->mmio(), TOP_INTERRUPTS::Enable{true});
}

template void reset_interrupts(GpuImpl<Generation::PantherLake> *);
template InterruptReport read_interrupts(GpuImpl<Generation::PantherLake> *);
template void enable_interrupts(GpuImpl<Generation::PantherLake> *);

} // namespace ptl::gt
