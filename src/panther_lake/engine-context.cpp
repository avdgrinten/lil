#include <algorithm>
#include <atomic>
#include <iterator>
#include <lil/imports.h>
#include <utility>

#include "src/panther_lake/engine-context.hpp"
#include "src/panther_lake/gpu-commands.hpp"
#include "src/panther_lake/gt-caching.hpp"

// Linux v7.3: drivers/gpu/drm/xe/xe_lrc.c for the memory of a context, and xe_ring_ops.c for jobs.

using regs::Engine;

namespace {

constexpr size_t page_size = 0x1000;

// The parts of the memory: the ring, the image, the page of Progress and the one with the batch
// that the engine executes when it switches to the context.
constexpr size_t ring_size = 0x4000;
constexpr size_t image_offset = ring_size;

// The image starts with the context's status page. The part from this offset on is free. Linux:
// xe_lrc.h, LRC_PPHWSP_FLUSH_INVAL_SCRATCH_ADDR
constexpr uint32_t status_scratch_offset = 0x34 * 4;

// Where the registers of the engines start. Linux: regs/xe_engine_regs.h
constexpr uint32_t render_base = 0x2000;
constexpr uint32_t copy_base = 0x22000;
constexpr uint32_t steering_register = render_base + 0xCC;
// Has the bit that turns off an optimization of the state cache for which Mesa needs more flushes.
// Linux: regs/xe_gt_regs.h, COMMON_SLICE_CHICKEN3
constexpr uint32_t slice_register = 0x7304;
constexpr uint32_t disable_state_cache_perf_fix_bit = 1u << 13;
constexpr uint32_t steering_enable = 1u << 30;
constexpr unsigned steering_group_shift = 23;
constexpr unsigned steering_instance_shift = 16;
// Counts while the engine executes the context, which saves it. Relative to the engine, like those
// that follow.
constexpr uint32_t runtime_register = 0x3A8;
constexpr uint32_t general_register(uint32_t n) { return 0x600 + 8 * n; }

// The registers that a context starts with follow the status page, as commands that load them. The
// engine expects each at its place. Linux: xe_lrc.c, XE2_CTX_COMMON, xe2_rcs_offsets and
// xe2_bcs_offsets
struct RegisterBlock {
	// The place of the command, in dwords.
	size_t dword;
	bool posted;
	std::span<const uint16_t> registers;
};

constexpr uint16_t ring_registers[] = {
    0x244, // CTXT_SR_CTL
    0x034, // RING_BUFFER_HEAD
    0x030, // RING_BUFFER_TAIL
    0x038, // RING_BUFFER_START
    0x03C, // RING_BUFFER_CONTROL
    0x168, // BB_ADDR_UDW
    0x140, // BB_ADDR
    0x110, // BB_STATE
    0x1C0, // BB_PER_CTX_PTR
    0x1C4, // RCS_INDIRECT_CTX
    0x1C8, // RCS_INDIRECT_CTX_OFFSET
    0x180, // CCID
    0x2B4, // SEMAPHORE_TOKEN
    0x120, // PRT_BB_STATE
    0x124, // PRT_BB_STATE_UDW
};
constexpr uint16_t address_space_registers[] = {
    0x3A8, // CTX_TIMESTAMP
    0x3AC, // CTX_TIMESTAMP_UDW
    0x108, // INDIRECT_RING_STATE
    0x284, // unused
    0x280, // CS_ACC_CTR_THOLD
    0x27C, // CS_CTX_SYS_PASID
    0x278, // CS_CTX_ASID
    0x274, // PTBP_UDW
    0x270, // PTBP_LDW
};
constexpr uint16_t scheduling_registers[] = {
    0x5A8, // CONTEXT_SCHEDULING_ATTRIBUTES
    0x5AC, // PREEMPTION_STATUS
};
constexpr uint16_t power_registers[] = {
    0x0C8, // R_PWR_CLK_STATE
};
constexpr uint16_t copy_registers[] = {
    0x200, // BCS_SWCTRL
    0x204, // BLIT_CCTL
};
constexpr RegisterBlock render_blocks[] = {
    {0x01, true, ring_registers},
    {0x21, true, address_space_registers},
    {0x36, true, scheduling_registers},
    {0x41, false, power_registers},
};
constexpr RegisterBlock copy_blocks[] = {
    {0x01, true, ring_registers},
    {0x21, true, address_space_registers},
    {0x41, true, copy_registers},
};

struct EngineLayout {
	// Where the registers of the engine start.
	uint32_t base;
	std::span<const RegisterBlock> blocks;
	// The dword after the last block.
	size_t registers_end;
};

constexpr EngineLayout render_layout{render_base, render_blocks, 0x44};
// Also for BCS8, as the addresses in an image are relative to the engine.
constexpr EngineLayout copy_layout{copy_base, copy_blocks, 0x46};

const EngineLayout &layout_of(Engine engine) {
	return engine == Engine::Render ? render_layout : copy_layout;
}

// The dwords with the values of registers in these blocks. Linux: regs/xe_lrc_layout.h
constexpr size_t context_control = 0x03;
constexpr size_t ring_head = 0x05;
constexpr size_t ring_tail = 0x07;
constexpr size_t ring_start = 0x09;
constexpr size_t ring_control = 0x0B;
constexpr size_t switch_batch = 0x13;
constexpr size_t runtime_low = 0x23;
constexpr size_t runtime_high = 0x25;
constexpr size_t address_space_id = 0x2F;
constexpr size_t page_tables_high = 0x31;
constexpr size_t page_tables_low = 0x33;

// Bits of these registers.
constexpr uint32_t restore_inhibit = 1u << 0;
// Whether the engine stays with the context while that waits for a semaphore.
constexpr uint32_t semaphore_switch_inhibit = 1u << 3;
constexpr uint32_t ring_valid = 1u << 0;
constexpr uint32_t switch_batch_valid = 1u << 0;

// Stands in the image for the lower half of a runtime that only the engine knows. Linux: xe_lrc.h,
// XE_LRC_CTX_TIMESTAMP_ACTIVE
constexpr uint32_t runtime_active = 1;

// Bits of the descriptor.
constexpr uint64_t descriptor_valid = 1u << 0;
constexpr uint64_t descriptor_legacy_64bit = 3u << 3;
// LRC_PRIVILEGE, which Linux says to mean this instead.
constexpr uint64_t descriptor_address_space = 1u << 8;

constexpr uint32_t enable_masked(uint32_t bits) { return bits << 16 | bits; }

constexpr uint32_t low(uint64_t value) { return static_cast<uint32_t>(value); }
constexpr uint32_t high(uint64_t value) { return static_cast<uint32_t>(value >> 32); }

uint32_t load(uint32_t &shared) { return std::atomic_ref{shared}.load(std::memory_order_acquire); }

} // namespace

namespace ptl::gt {

// Linux: xe_gt.c, emit_wa_job()
size_t make_setup_batch(std::span<const ContextRegister> registers, std::span<uint32_t> batch) {
	using namespace commands;
	using enum alu::Operand;

	size_t count = 0;
	auto emit = [&](auto... dwords) {
		lil_assert(count + sizeof...(dwords) <= batch.size());
		((batch[count++] = dwords), ...);
	};

	bool uses_math = false;
	bool uses_steering = false;
	for (const auto &r : registers) {
		if (r.masked) {
			emit(load_registers(1), r.address, r.mask << 16 | r.value);
			continue;
		}

		uses_math = true;
		if (r.replicated) {
			uses_steering = true;
			emit(
			    load_registers(1),
			    steering_register,
			    steering_enable | uint32_t{r.group} << steering_group_shift
			        | uint32_t{r.instance} << steering_instance_shift
			);
		}
		emit(copy_register | copy_to_engine_register, r.address, general_register(0));
		emit(
		    load_registers(2) | load_engine_registers,
		    general_register(1),
		    r.mask,
		    general_register(2),
		    r.value
		);
		emit(
		    math(8),
		    alu::load(SourceA, Reg0),
		    alu::load_inverted(SourceB, Reg1),
		    alu::bit_and,
		    alu::store(Reg0, Accumulator),
		    alu::load(SourceA, Reg0),
		    alu::load(SourceB, Reg2),
		    alu::bit_or,
		    alu::store(Reg0, Accumulator)
		);
		emit(copy_register | copy_from_engine_register, general_register(0), r.address);
	}

	// The default image is not supposed to have what the calculations leave behind.
	if (uses_math)
		emit(
		    load_registers(3) | load_engine_registers,
		    general_register(0),
		    0u,
		    general_register(1),
		    0u,
		    general_register(2),
		    0u
		);
	if (uses_steering)
		emit(load_registers(1), steering_register, 0u);

	emit(batch_end);
	return count;
}

// Linux: xe_migrate.c, emit_copy_ccs()
size_t make_metadata_clear_batch(
    uint64_t address, uint64_t size, uint64_t zeros, std::span<uint32_t> batch
) {
	using namespace commands;
	static_assert(max_metadata_clear_part == copy_metadata::max_pages * page_size);
	lil_assert(size <= max_metadata_clear_size(batch.size_bytes()));

	size_t count = 0;
	for (uint64_t offset = 0; offset < size; offset += max_metadata_clear_part) {
		const auto part = std::min(size - offset, max_metadata_clear_part);
		const auto to = address + offset;
		const uint32_t command[metadata_clear_dwords] = {
		    copy_metadata::command | copy_metadata::from_contents
		        | copy_metadata::pages(part / page_size),
		    low(zeros),
		    high(zeros) | copy_metadata::mocs(mocs_uncached),
		    low(to),
		    high(to) | copy_metadata::mocs(mocs_uncached),
		};
		for (auto dword : command)
			batch[count++] = dword;
	}
	batch[count++] = batch_end;
	return count;
}

const char *engine_name(Engine engine) {
	return regs::IndexValues<Engine>::values[std::to_underlying(engine)].name;
}

bool check_default_image(
    Engine engine, std::span<const uint8_t> image, std::span<const ContextRegister> registers
) {
	const size_t size = (image.size() - page_size) / sizeof(uint32_t);
	auto state = [&](size_t dword) {
		uint32_t value;
		memcpy(&value, image.data() + page_size + dword * sizeof(uint32_t), sizeof(value));
		return value;
	};

	// lil has only written the registers at the start.
	size_t num_saved = 0;
	for (size_t i = layout_of(engine).registers_end + 1; i < size; i++)
		num_saved += state(i) != 0;
	lil_log(
	    NOTICE,
	    "gt: the default context of the %s engine has %zu dwords of state\n",
	    engine_name(engine),
	    num_saved
	);
	// All rings start at 0, and there is always a job.
	if (!state(ring_head)) {
		lil_log(ERROR, "gt: the %s engine does not save its state\n", engine_name(engine));
		return false;
	}

	// The engine saves registers as commands that load them.
	for (const auto &r : registers) {
		bool found = false;
		for (size_t i = 0; i + 1 < size; i++)
			found |= state(i) == r.address && (state(i + 1) & r.mask) == r.value;
		if (!found)
			lil_log(
			    WARNING,
			    "gt: the default context does not have %#x & %#x = %#x\n",
			    r.address,
			    r.mask,
			    r.value
			);
	}
	return true;
}

void EngineContext::Commands::emit(auto... values) {
	lil_assert(count + sizeof...(values) <= std::size(dwords));
	((dwords[count++] = values), ...);
}

size_t EngineContext::memory_size(size_t image_size) {
	// The ring also has the first commands of the context, and never gets full.
	static_assert((max_pending_jobs + 1) * max_job_dwords * sizeof(uint32_t) < ring_size);
	return image_offset + image_size + 2 * page_size;
}

// Linux: xe_lrc.c, xe_lrc_ctx_init(). There is no indirect context, as none of the workarounds in
// it applies.
EngineContext::EngineContext(
    Engine engine,
    std::span<uint8_t> memory,
    GpuAddr address,
    size_t image_size,
    std::span<const uint8_t> default_image,
    std::optional<ContextAddressSpace> address_space,
    bool disable_state_cache_perf_fix
)
: engine_{engine},
  memory_{memory},
  address_{address},
  image_size_{image_size},
  has_address_space_{address_space.has_value()},
  invalidate_before_jobs_{address_space && address_space->invalidate_before_jobs} {
	lil_assert(memory.size() >= memory_size(image_size));
	lil_assert(!(address % page_size));
	// The copy engines have no state cache.
	lil_assert(engine == Engine::Render || !disable_state_cache_perf_fix);

	if (default_image.empty()) {
		write_initial_registers();
	} else {
		lil_assert(default_image.size() == image_size);
		// The status page stays empty.
		memcpy(
		    memory.data() + image_offset + page_size,
		    default_image.data() + page_size,
		    image_size - page_size
		);
	}

	set_register(ring_start, address);
	set_register(ring_head, 0);
	set_register(ring_tail, 0);
	set_register(ring_control, (ring_size - page_size) | ring_valid);
	set_register(runtime_low, 0);
	set_register(runtime_high, 0);
	if (address_space) {
		set_register(page_tables_high, high(address_space->root));
		set_register(page_tables_low, low(address_space->root));
		set_register(address_space_id, address_space->id);
	}

	const uint32_t first[] = {commands::enable_preemption};
	write_ring(first);
	if (disable_state_cache_perf_fix) {
		const uint32_t disable[] = {
		    commands::load_registers(1),
		    slice_register,
		    enable_masked(disable_state_cache_perf_fix_bit),
		};
		write_ring(disable);
	}
	write_switch_batch();
}

// Linux: xe_lrc.c, setup_utilization_wa()
void EngineContext::write_switch_batch() {
	using namespace commands;

	const uint32_t registers = address_ + image_offset + page_size;
	const uint32_t batch[] = {
	    store_dword_gtt,
	    registers + static_cast<uint32_t>(runtime_low * sizeof(uint32_t)),
	    0,
	    runtime_active,
	    store_dword_gtt,
	    registers + static_cast<uint32_t>(runtime_high * sizeof(uint32_t)),
	    0,
	    0,
	    batch_end,
	};
	const size_t offset = image_offset + image_size_ + page_size;
	memcpy(memory_.data() + offset, batch, sizeof(batch));
	set_register(switch_batch, (address_ + static_cast<uint32_t>(offset)) | switch_batch_valid);
}

// Linux: xe_lrc.c, set_offsets() and set_context_control()
void EngineContext::write_initial_registers() {
	using namespace commands;

	const auto &layout = layout_of(engine_);
	for (const auto &block : layout.blocks) {
		set_register(
		    block.dword,
		    load_registers(block.registers.size()) | load_engine_registers
		        | (block.posted ? load_posted : 0)
		);
		for (size_t i = 0; i < block.registers.size(); i++)
			set_register(block.dword + 1 + 2 * i, layout.base + block.registers[i]);
	}
	set_register(layout.registers_end, batch_end | 1u << 0);

	set_register(context_control, enable_masked(semaphore_switch_inhibit | restore_inhibit));
}

uint64_t EngineContext::descriptor() const {
	return descriptor_valid | descriptor_legacy_64bit
	       | (has_address_space_ ? descriptor_address_space : 0)
	       | (uint64_t{address_} + image_offset);
}

uint32_t EngineContext::emit_job(const Job &job) {
	using namespace commands;
	const uint32_t number = ++last_job_;

	Commands commands;
	commands.emit(
	    store_engine_register_gtt,
	    runtime_register,
	    progress_address(offsetof(Progress, runtime_at_start)),
	    0u
	);
	if (engine_ != Engine::Render && invalidate_before_jobs_) {
		emit_copy_invalidation(commands, number);
	} else {
		if (engine_ == Engine::Render)
			emit_render_invalidation(commands);
		commands.emit(store_dword_gtt, progress_address(offsetof(Progress, started)), 0u, number);
	}
	commands.emit(
	    batch_start | (has_address_space_ ? batch_in_address_space : 0),
	    low(job.batch),
	    high(job.batch)
	);

	// Nothing may come between the end of the job and the write that reports it.
	commands.emit(disable_preemption);
	if (engine_ == Engine::Render)
		emit_render_completion(commands, job, number);
	else
		emit_copy_completion(commands, job, number);
	commands.emit(user_interrupt, enable_preemption, arb_check);

	write_ring(std::span{commands.dwords}.first(commands.count));
	return number;
}

void EngineContext::publish_jobs() { set_register(ring_tail, tail_); }

void EngineContext::emit_pipe_control(
    Commands &commands, uint32_t flags0, uint32_t flags1, uint32_t address, uint32_t value
) {
	commands.emit(commands::pipe_control::command | flags0, flags1, address, 0u, value, 0u);
}

// Linux: xe_ring_ops.c, __emit_job_gen12_render_compute()
void EngineContext::emit_render_invalidation(Commands &commands) const {
	using namespace commands;
	commands.emit(disable_preparser(true));
	emit_pipe_control(
	    commands,
	    pipe_control::invalidate_l3_read_only,
	    pipe_control::invalidate_commands | pipe_control::invalidate_instructions
	        | pipe_control::invalidate_textures | pipe_control::invalidate_vertices
	        | pipe_control::invalidate_constants | pipe_control::invalidate_state
	        | (invalidate_before_jobs_ ? pipe_control::invalidate_tlb : 0)
	        | pipe_control::write_qword | pipe_control::status_page | pipe_control::stall_commands,
	    status_scratch_offset,
	    0
	);
	commands.emit(disable_preparser(false));
}

void
EngineContext::emit_render_completion(Commands &commands, const Job &job, uint32_t number) const {
	using namespace commands;
	emit_pipe_control(
	    commands,
	    pipe_control::flush_hdc_pipeline | pipe_control::flush_untyped_dataport,
	    pipe_control::flush_tiles | pipe_control::flush_render_targets | pipe_control::flush_depth
	        | pipe_control::flush_data | pipe_control::flush | pipe_control::stall_commands,
	    0,
	    0
	);
	if (job.final_write) {
		lil_assert(has_address_space_);
		auto [address, value] = *job.final_write;
		commands.emit(store_qword, low(address), high(address), low(value), high(value));
	}
	emit_pipe_control(
	    commands,
	    0,
	    pipe_control::gtt | pipe_control::write_qword | pipe_control::flush
	        | pipe_control::stall_commands,
	    progress_address(offsetof(Progress, completed)),
	    number
	);
}

// Linux: xe_ring_ops.c, __emit_job_gen12_simple()
void EngineContext::emit_copy_invalidation(Commands &commands, uint32_t number) const {
	using namespace commands;
	commands.emit(disable_preparser(true));
	commands.emit(
	    flush::command | flush::write_dword | flush::invalidate_tlb,
	    progress_address(offsetof(Progress, started)) | flush::gtt,
	    0u,
	    number
	);
	commands.emit(disable_preparser(false));
}

// Linux: xe_ring_ops.c, __emit_job_gen12_simple(), but with the metadata of compressed memory, as
// in emit_migration_job_gen12()
void
EngineContext::emit_copy_completion(Commands &commands, const Job &job, uint32_t number) const {
	using namespace commands;
	if (job.final_write) {
		lil_assert(has_address_space_);
		auto [address, value] = *job.final_write;
		commands.emit(flush::command, 0u, 0u, 0u);
		commands.emit(store_qword, low(address), high(address), low(value), high(value));
	}
	commands.emit(
	    flush::command | flush::write_dword | flush::metadata,
	    progress_address(offsetof(Progress, completed)) | flush::gtt,
	    0u,
	    number
	);
}

bool EngineContext::has_started(uint32_t number) const {
	return static_cast<int32_t>(load(progress()->started) - number) >= 0;
}

bool EngineContext::is_done(uint32_t number) const {
	return static_cast<int32_t>(load(progress()->completed) - number) >= 0;
}

std::optional<uint64_t> EngineContext::saved_runtime() const {
	// The engine writes one half after the other, so the upper one may not belong to the mark.
	auto high = get_register(runtime_high);
	auto low = get_register(runtime_low);
	if (low == runtime_active)
		return std::nullopt;
	return uint64_t{high} << 32 | low;
}

uint32_t EngineContext::runtime_at_start() const { return load(progress()->runtime_at_start); }

std::span<const uint8_t> EngineContext::image() const {
	return memory_.subspan(image_offset, image_size_);
}

void EngineContext::log_state() const {
	lil_log(
	    ERROR,
	    "gt: context %#x: job %u is the last one, %u has started, %u is done; the saved ring is at "
	    "%#x from %#x to %#x\n",
	    static_cast<unsigned>(address_ + image_offset),
	    last_job_,
	    load(progress()->started),
	    load(progress()->completed),
	    get_register(ring_start),
	    get_register(ring_head),
	    get_register(ring_tail)
	);
}

uint32_t *EngineContext::registers() const {
	return reinterpret_cast<uint32_t *>(memory_.data() + image_offset + page_size);
}

uint32_t EngineContext::get_register(size_t dword) const {
	return std::atomic_ref{registers()[dword]}.load();
}

void EngineContext::set_register(size_t dword, uint32_t value) {
	std::atomic_ref{registers()[dword]}.store(value, std::memory_order_release);
}

// Linux: xe_lrc.c, xe_lrc_write_ring()
void EngineContext::write_ring(std::span<const uint32_t> commands) {
	auto ring = reinterpret_cast<uint32_t *>(memory_.data());
	auto write = [&](uint32_t dword) {
		ring[tail_ / sizeof(uint32_t)] = dword;
		tail_ = (tail_ + sizeof(uint32_t)) % ring_size;
	};
	for (auto dword : commands)
		write(dword);
	if (commands.size() % 2)
		write(commands::noop);
}

EngineContext::Progress *EngineContext::progress() const {
	return reinterpret_cast<Progress *>(memory_.data() + image_offset + image_size_);
}

uint32_t EngineContext::progress_address(size_t offset) const {
	return static_cast<uint32_t>(address_ + image_offset + image_size_ + offset);
}

} // namespace ptl::gt
