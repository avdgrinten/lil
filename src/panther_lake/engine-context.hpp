#pragma once

#include <lil/intel.h>
#include <optional>
#include <span>
#include <stddef.h>
#include <stdint.h>

#include "regs/gt.hpp"
#include "src/panther_lake/gt.hpp"

namespace ptl::gt {

// The size of the command that clears metadata, and for how much memory it does so at most.
inline constexpr size_t metadata_clear_dwords = 5;
inline constexpr uint64_t max_metadata_clear_part = 0x40'0000;

// Builds the batch that a context without a default image executes first, to set the registers that
// all other contexts are supposed to inherit. Returns its size in dwords; batch has to have room
// for max_setup_batch_dwords.
size_t make_setup_batch(std::span<const ContextRegister> registers, std::span<uint32_t> batch);

// Steering and reading, changing and writing the register take 25 dwords, and resetting what these
// have used takes 11 with the end of the batch.
inline constexpr size_t max_setup_batch_dwords = max_context_registers * 25 + 11;

// Builds the batch with which the copy engine clears the metadata of compressed memory, so that the
// memory is not compressed anymore. There have to be null pages at zeros. Returns the size in
// dwords.
size_t make_metadata_clear_batch(
    uint64_t address, uint64_t size, uint64_t zeros, std::span<uint32_t> batch
);
// For how much memory a batch of that size can do so.
constexpr uint64_t max_metadata_clear_size(size_t batch_size) {
	return (batch_size / sizeof(uint32_t) - 1) / metadata_clear_dwords * max_metadata_clear_part;
}

const char *engine_name(regs::Engine engine);

// Checks whether the engine has saved its state in the image, and logs which of the registers do
// not have their values there.
bool check_default_image(
    regs::Engine engine, std::span<const uint8_t> image, std::span<const ContextRegister> registers
);

// How many bytes the copy engines may read beyond the end of a batch. The render engine may read
// up to 4 KiB, but lil's batches for it are in the GTT, where that does no harm. Linux: xe_bb.c,
// bb_prefetch(), and Mesa: src/intel/dev/intel_device_info.c
inline constexpr size_t batch_prefetch_size = 1024;

// The address space in which a context executes its batches.
struct ContextAddressSpace {
	// What the root of its page tables would be as an entry of another table.
	uint64_t root = 0;
	// Tells the address space apart from others in the TLB.
	uint32_t id = 0;
	// Whether each job has to invalidate the TLB first.
	bool invalidate_before_jobs = false;
};

struct Job {
	struct Write {
		uint64_t address;
		uint64_t value;
	};

	// The address of the batch, in the address space of the context or, if that has none, in the
	// GTT.
	uint64_t batch = 0;
	// A qword that the job writes to the address space of the context once the batch is done.
	std::optional<Write> final_write;
};

// The memory of a context of an engine: its ring of jobs, the image in which the engine
// saves its state, and the progress of the jobs. This does not involve the GuC.
class EngineContext {
public:
	// How many jobs the ring has room for.
	static constexpr size_t max_pending_jobs = 64;

	// How much memory a context with an image of that size takes.
	static size_t memory_size(size_t image_size);

	// The memory is zeroed, coherent and mapped at address in the GTT. The context starts with the
	// state in default_image, or with an undefined one if that is empty. Without an address space,
	// it can only access the GTT.
	EngineContext(
	    regs::Engine engine,
	    std::span<uint8_t> memory,
	    GpuAddr address,
	    size_t image_size,
	    std::span<const uint8_t> default_image,
	    std::optional<ContextAddressSpace> address_space,
	    bool disable_state_cache_perf_fix = false
	);

	regs::Engine engine() const { return engine_; }

	// How the GuC and the engine refer to the context.
	uint64_t descriptor() const;

	// Appends the job and returns its number. No more than max_pending_jobs may be pending
	// afterwards. The engine cannot see the job before publish_jobs().
	uint32_t emit_job(const Job &job);
	void publish_jobs();

	bool has_started(uint32_t number) const;
	bool is_done(uint32_t number) const;

	// For how long the engine has executed the context, in ticks of its clock. Without a value
	// while it does so, as only the engine itself knows then.
	std::optional<uint64_t> saved_runtime() const;
	// The lower half of the runtime when the last job started.
	uint32_t runtime_at_start() const;

	// What the engine has saved when it last switched to another context.
	std::span<const uint8_t> image() const;

	void log_state() const;

private:
	// The largest job with its padding, in dwords.
	static constexpr size_t max_job_dwords = 40;

	// The commands of a job, before they go to the ring.
	struct Commands {
		uint32_t dwords[max_job_dwords];
		size_t count = 0;

		void emit(auto... values);
	};

	// Written by the jobs. Each takes a qword.
	struct Progress {
		uint32_t completed;
		uint32_t reserved0;
		uint32_t started;
		uint32_t reserved1;
		uint32_t runtime_at_start;
		uint32_t reserved2;
	};

	void write_initial_registers();
	// Writes the batch that the engine executes whenever it has switched to the context.
	void write_switch_batch();
	uint32_t *registers() const;
	uint32_t get_register(size_t dword) const;
	void set_register(size_t dword, uint32_t value);

	static void emit_pipe_control(
	    Commands &commands, uint32_t flags0, uint32_t flags1, uint32_t address, uint32_t value
	);
	// Makes the batch of a job see what the CPU has written.
	void emit_render_invalidation(Commands &commands) const;
	// Makes the batch see changes of the address space, and reports that the job has started.
	void emit_copy_invalidation(Commands &commands, uint32_t number) const;
	// Makes what the batch has written visible, and reports that the job is done.
	void emit_render_completion(Commands &commands, const Job &job, uint32_t number) const;
	void emit_copy_completion(Commands &commands, const Job &job, uint32_t number) const;

	// Writes to the ring, padded to a qword, but does not tell the engine.
	void write_ring(std::span<const uint32_t> commands);
	Progress *progress() const;
	uint32_t progress_address(size_t offset) const;

	regs::Engine engine_;
	std::span<uint8_t> memory_;
	GpuAddr address_;
	size_t image_size_;
	bool has_address_space_;
	bool invalidate_before_jobs_;
	// Where the next command goes, in bytes from the start of the ring.
	uint32_t tail_ = 0;
	uint32_t last_job_ = 0;
};

} // namespace ptl::gt
