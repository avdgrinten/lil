#pragma once

// The registers of the interrupts that the GT raises. They can be accessed while the GT sleeps.
//
// PTL: Linux v7.3, drivers/gpu/drm/xe/regs/xe_irq_regs.h, unless a register says otherwise

#include <array>
#include <stdint.h>

#include "regs/base.hpp"

namespace regs {

// The two registers for the units that can raise interrupts, with 32 units each.
enum class InterruptBank : uint8_t { Bank0, Bank1 };

template <>
struct IndexValues<InterruptBank> {
	static constexpr IndexValue values[] = {{"bank 0", PTL}, {"bank 1", PTL}};
};

// The enable registers of the units of both GTs. Each has a half for each of two classes of units.
//
// PTL: xe_irq.c, gt_irq_reset()
enum class InterruptEnable : uint8_t { Engines = 0, Guc = 2 };

template <>
struct IndexValues<InterruptEnable> {
	static constexpr IndexValue values[] = {
	    {"engines", PTL},
	    {"0x190034", PTL},
	    {"GuC", PTL},
	    {"0x19003C", PTL},
	    {"0x190040", PTL},
	    {"0x190044", PTL},
	    {"0x190048", PTL},
	};
};

// Their mask registers. Each has a half for each of two units.
//
// PTL: xe_irq.c, gt_irq_reset()
enum class InterruptMask : uint8_t { Render = 0, Copy0 = 1, Guc = 7, Copy8 = 16 };

template <>
struct IndexValues<InterruptMask> {
	static constexpr IndexValue values[] = {
	    {"render", PTL},
	    {"BCS0", PTL},
	    {"0x1900A8", PTL},
	    {"0x1900AC", PTL},
	    {"0x1900D0", PTL},
	    {"0x1900D4", PTL},
	    {"0x1900E4", PTL},
	    {"GuC", PTL},
	    {"0x1900EC", PTL},
	    {"0x1900F0", PTL},
	    {"0x1900F4", PTL},
	    {"0x190100", PTL},
	    {"0x190104", PTL},
	    {"0x190110", PTL},
	    {"0x190114", PTL},
	    {"0x190118", PTL},
	    {"BCS8", PTL},
	};
};

// The interrupts of pcode and of the graphics unit.
//
// PTL: PCU_IRQ_OFFSET and GU_MISC_IRQ_OFFSET
enum class OtherInterrupt : uint8_t { Pcode, GraphicsUnit };

template <>
struct IndexValues<OtherInterrupt> {
	static constexpr IndexValue values[] = {{"pcode", PTL}, {"graphics unit", PTL}};
};

} // namespace regs

namespace regs::interrupts {

// The top level. It has to be disabled and enabled again around handling an interrupt. Writing the
// other bits clears them.
//
// PTL: DG1_MSTR_TILE_INTR
struct TOP_INTERRUPTS : Register<TOP_INTERRUPTS> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0x190008);

	struct Enable : Field<bool, bit(31)> {};
	struct Tile0 : Field<bool, bit(0)> {};

	using fields = FieldList<Enable, Tile0>;
};

// Which part of the GPU raised the interrupt; writing the bits clears them.
//
// PTL: GFX_MSTR_IRQ
struct TILE_INTERRUPTS : Register<TILE_INTERRUPTS> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0x190010);

	// A bit per InterruptBank.
	struct Gt : Field<uint8_t, bits(1, 0)> {};

	using fields = FieldList<Gt>;
};

// Which units of the GT raised interrupts; writing the bits clears them.
//
// PTL: GT_INTR_DW()
struct GT_INTERRUPTS : Register<GT_INTERRUPTS> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = per<InterruptBank>(0x190018).stride(4);
};

// Selects a unit, by its bit in GT_INTERRUPTS, for INTERRUPT_IDENTITY.
//
// PTL: IIR_REG_SELECTOR()
struct INTERRUPT_SELECTOR : Register<INTERRUPT_SELECTOR> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = per<InterruptBank>(0x190070).stride(4);
};

// Which unit was selected and what it reports. Writing it back clears that.
//
// PTL: INTR_IDENTITY_REG()
struct INTERRUPT_IDENTITY : Register<INTERRUPT_IDENTITY> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = per<InterruptBank>(0x190060).stride(4);

	struct Valid : Field<bool, bit(31)> {};
	struct Instance : Field<uint8_t, bits(25, 20)> {};
	struct Class : Field<uint8_t, bits(18, 16)> {};
	struct Events : Field<uint16_t, bits(15, 0)> {};

	using fields = FieldList<Valid, Instance, Class, Events>;
};

// PTL: RENDER_COPY_INTR_ENABLE and GUC_SG_INTR_ENABLE, among others. The render engine is the upper
// class of the engines, and all copy engines are the lower one. The GuC of the main GT is the upper
// one of its register.
struct INTERRUPT_ENABLE : Register<INTERRUPT_ENABLE> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = per<InterruptEnable>(0x190030).stride(4);

	struct Upper : Field<uint16_t, bits(31, 16)> {};
	struct Lower : Field<uint16_t, bits(15, 0)> {};

	using fields = FieldList<Upper, Lower>;
};

// The events that are not reported.
//
// PTL: RCS0_RSVD_INTR_MASK, BCS_RSVD_INTR_MASK, GUC_SG_INTR_MASK and XEHPC_BCS7_BCS8_INTR_MASK,
// among others. Each of these units is the upper one.
struct INTERRUPT_MASK : Register<INTERRUPT_MASK> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = per<InterruptMask>({
	    0x190090,
	    0x1900A0,
	    0x1900A8,
	    0x1900AC,
	    0x1900D0,
	    0x1900D4,
	    0x1900E4,
	    0x1900E8,
	    0x1900EC,
	    0x1900F0,
	    0x1900F4,
	    0x190100,
	    0x190104,
	    0x190110,
	    0x190114,
	    0x190118,
	    0x19011C,
	});

	struct Upper : Field<uint16_t, bits(31, 16)> {};
	struct Lower : Field<uint16_t, bits(15, 0)> {};

	using fields = FieldList<Upper, Lower>;
};

// PTL: xe_irq.c, IMR()
struct OTHER_INTERRUPT_MASK : Register<OTHER_INTERRUPT_MASK> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = per<OtherInterrupt>(0x444E4).stride(0x10);
};

// Writing the bits clears them.
//
// PTL: xe_irq.c, IIR()
struct OTHER_INTERRUPT_STATUS : Register<OTHER_INTERRUPT_STATUS> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = per<OtherInterrupt>(0x444E8).stride(0x10);
};

// PTL: xe_irq.c, IER()
struct OTHER_INTERRUPT_ENABLE : Register<OTHER_INTERRUPT_ENABLE> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = per<OtherInterrupt>(0x444EC).stride(0x10);
};

// Enables the interrupts of the display engine as a whole.
//
// PTL: i915/display/intel_display_regs.h, GEN11_DISPLAY_INT_CTL
struct DISPLAY_INTERRUPTS : Register<DISPLAY_INTERRUPTS> {
	static constexpr Gens gens = PTL;
	static constexpr auto addresses = at(0x44200);
};

static_assert(check<
              TOP_INTERRUPTS,
              TILE_INTERRUPTS,
              GT_INTERRUPTS,
              INTERRUPT_SELECTOR,
              INTERRUPT_IDENTITY,
              INTERRUPT_ENABLE,
              INTERRUPT_MASK,
              OTHER_INTERRUPT_MASK,
              OTHER_INTERRUPT_STATUS,
              OTHER_INTERRUPT_ENABLE,
              DISPLAY_INTERRUPTS>());

} // namespace regs::interrupts
