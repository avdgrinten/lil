#pragma once

#include <stdint.h>

// The commands of the engines that lil itself uses.
//
// Linux v7.3: drivers/gpu/drm/xe/instructions/xe_mi_commands.h, unless a command says otherwise

namespace ptl::gt::commands {

constexpr uint32_t mi(uint32_t opcode) { return opcode << 23; }

// Commands with a length store the number of their dwords less 2.
constexpr uint32_t mi(uint32_t opcode, uint32_t num_dwords) {
	return mi(opcode) | (num_dwords - 2);
}

inline constexpr uint32_t noop = mi(0x00);
inline constexpr uint32_t user_interrupt = mi(0x02);
// Lets another context preempt this one here.
inline constexpr uint32_t arb_check = mi(0x05);
// Whether other contexts can preempt this one.
inline constexpr uint32_t disable_preemption = mi(0x08);
inline constexpr uint32_t enable_preemption = mi(0x08) | 1u << 0;
inline constexpr uint32_t batch_end = mi(0x0A);

// Stops the engine from parsing commands ahead of the one that it executes. Linux: xe_ring_ops.c,
// preparser_disable()
constexpr uint32_t disable_preparser(bool disable) {
	return arb_check | 1u << 8 | (disable ? 1 : 0);
}

// Loads registers with constants; followed by pairs of address and value.
constexpr uint32_t load_registers(uint32_t count) { return mi(0x22, 2 * count + 1); }
// The addresses are relative to the registers of the engine.
inline constexpr uint32_t load_engine_registers = 1u << 19;
// The images of contexts have this (MI_LRI_FORCE_POSTED); Linux does not say what it does.
inline constexpr uint32_t load_posted = 1u << 12;

// Copies a register; followed by the source and the destination.
inline constexpr uint32_t copy_register = mi(0x2A, 3);
inline constexpr uint32_t copy_to_engine_register = 1u << 19;
inline constexpr uint32_t copy_from_engine_register = 1u << 18;

// Writes a register of the engine, whose address is relative to the engine, to the GTT; followed by
// the register and the address in two dwords.
inline constexpr uint32_t store_engine_register_gtt = mi(0x24, 4) | 1u << 22 | 1u << 19;

// Writes a dword to the GTT; followed by the address in two dwords and the value.
inline constexpr uint32_t store_dword_gtt = mi(0x20, 4) | 1u << 22;

// Writes a qword to the address space of the context; followed by the address and the value, in two
// dwords each.
inline constexpr uint32_t store_qword = mi(0x20, 5) | 1u << 21;

// Executes a batch; followed by the address in two dwords. The address is one in the GTT, unless
// the command has the flag.
inline constexpr uint32_t batch_start = mi(0x31, 3);
inline constexpr uint32_t batch_in_address_space = 1u << 8;

// Calculates with the general purpose registers of the engine; followed by the operations. Linux:
// instructions/xe_alu_commands.h
constexpr uint32_t math(uint32_t num_operations) { return mi(0x1A, num_operations + 1); }

namespace alu {

enum class Operand : uint32_t {
	Reg0 = 0x00,
	Reg1 = 0x01,
	Reg2 = 0x02,
	SourceA = 0x20,
	SourceB = 0x21,
	Accumulator = 0x31,
};

constexpr uint32_t
operation(uint32_t opcode, Operand first = Operand::Reg0, Operand second = Operand::Reg0) {
	return opcode << 20 | static_cast<uint32_t>(first) << 10 | static_cast<uint32_t>(second);
}

constexpr uint32_t load(Operand to, Operand from) { return operation(0x080, to, from); }
constexpr uint32_t load_inverted(Operand to, Operand from) { return operation(0x480, to, from); }
constexpr uint32_t store(Operand to, Operand from) { return operation(0x180, to, from); }
// Both calculate Accumulator from SourceA and SourceB.
inline constexpr uint32_t bit_and = operation(0x102);
inline constexpr uint32_t bit_or = operation(0x103);

} // namespace alu

// Flushes what the copy engine has written; followed by an address in two dwords and a value, which
// are 0 unless a flag needs them.
namespace flush {

inline constexpr uint32_t command = mi(0x26, 4);
// Writes the value, as a dword, once the flush is done.
inline constexpr uint32_t write_dword = 1u << 14;
// Also flushes the metadata of compressed memory.
inline constexpr uint32_t metadata = 1u << 16;
inline constexpr uint32_t invalidate_tlb = 1u << 18;
// A flag in the lower half of the address, which is one in the GTT then.
inline constexpr uint32_t gtt = 1u << 2;

} // namespace flush

// Lets the copy engine copy the metadata of compressed memory; followed by the source and the
// destination, in two dwords each. Linux: instructions/xe_gpu_commands.h, XY_CTRL_SURF_COPY_BLT
namespace copy_metadata {

inline constexpr uint32_t command = 0x2u << 29 | 0x48u << 22 | (5 - 2);
// The source is memory with the new metadata as its contents, instead of memory that has it.
inline constexpr uint32_t from_contents = 1u << 21;
// For how many pages of 4 KiB to copy the metadata.
inline constexpr uint32_t max_pages = 1024;
constexpr uint32_t pages(uint32_t count) { return (count - 1) << 9; }
// The MOCS entry for the accesses, in the upper half of both addresses.
constexpr uint32_t mocs(uint32_t index) { return index << 28; }

} // namespace copy_metadata

// Flushes and invalidates caches of the render engine, and writes a value once that is done;
// followed by the second group of flags, the address in two dwords and the value in two dwords.
// Linux: instructions/xe_gpu_commands.h, PIPE_CONTROL_* and PIPE_CONTROL0_*
namespace pipe_control {

inline constexpr uint32_t command = 0x3u << 29 | 0x3u << 27 | 0x2u << 24 | (6 - 2);

// Flags in the command itself.
inline constexpr uint32_t flush_untyped_dataport = 1u << 11;
inline constexpr uint32_t invalidate_l3_read_only = 1u << 10;
inline constexpr uint32_t flush_hdc_pipeline = 1u << 9;

// Flags of the second group.
inline constexpr uint32_t invalidate_commands = 1u << 29;
inline constexpr uint32_t flush_tiles = 1u << 28;
// The address is one in the GTT.
inline constexpr uint32_t gtt = 1u << 24;
// The address is an offset in the status page of the context.
inline constexpr uint32_t status_page = 1u << 21;
inline constexpr uint32_t stall_commands = 1u << 20;
inline constexpr uint32_t invalidate_tlb = 1u << 18;
inline constexpr uint32_t write_qword = 1u << 14;
inline constexpr uint32_t flush_render_targets = 1u << 12;
inline constexpr uint32_t invalidate_instructions = 1u << 11;
inline constexpr uint32_t invalidate_textures = 1u << 10;
inline constexpr uint32_t flush = 1u << 7;
inline constexpr uint32_t flush_data = 1u << 5;
inline constexpr uint32_t invalidate_vertices = 1u << 4;
inline constexpr uint32_t invalidate_constants = 1u << 3;
inline constexpr uint32_t invalidate_state = 1u << 2;
inline constexpr uint32_t flush_depth = 1u << 0;

} // namespace pipe_control

} // namespace ptl::gt::commands
