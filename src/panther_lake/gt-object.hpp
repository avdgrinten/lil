#pragma once

#include <array>
#include <lil/intel.h>
#include <optional>
#include <span>
#include <stdint.h>

#include "src/base.hpp"
#include "src/panther_lake/exec-queue.hpp"
#include "src/panther_lake/gt-allocators.hpp"
#include "src/panther_lake/gt.hpp"
#include "src/panther_lake/guc-channel.hpp"
#include "src/panther_lake/guc.hpp"
#include "src/panther_lake/page-fault.hpp"
#include "src/panther_lake/page-tables.hpp"
#include "src/panther_lake/vm.hpp"
#include "src/task.hpp"

// The GT at run time: LilGt, which owns what queues and address spaces share. gt.hpp has what works
// without it.
//
// Its lock protects everything whose comment says so, also for the queues and address spaces. An
// object never touches the state of another one that is not protected: it leaves a request there
// and schedules the work item of that object.

namespace ptl::gt {

inline constexpr auto generation = Generation::PantherLake;
using GtGpu = GpuImpl<generation>;

// The PAT indices of GTT entries, see LilGpu::vmem_map().
inline constexpr uint8_t pat_coherent = 2;
inline constexpr uint8_t pat_uncached = 3;

// The IDs of contexts are those that the GuC knows. It could have up to 65534 (Linux:
// abi/guc_scheduler_abi.h, GUC_ID_MAX).
inline constexpr uint32_t max_queues = 8192;
// The GPU has 20 bits for it (Linux: xe_device_types.h, XE_MAX_ASID). Contexts without an address
// space use 0.
inline constexpr uint32_t max_address_spaces = 8192;

// The part of the GTT for the GuC and the engines. The GuC reaches neither the lowest 8 MiB nor
// anything from 0xFEE00000 on, and scanout has everything below 2 GiB.
inline constexpr uint32_t gtt_base = 0x8000'0000;
inline constexpr size_t gtt_range_size = 0x4000'0000;

// The size of the batch that clears metadata, and how many page tables lil needs for its own
// address space.
inline constexpr size_t clear_batch_size = 0x4000;
size_t metadata_clear_tables();

// Contexts of lil itself take at most that many pages.
inline constexpr size_t max_context_runs = 16;

// What a task waits for if it starts an operation itself. The callback points to this object, so
// that it has to exist until the operation is done.
class Operation {
public:
	explicit Operation(tasks::Executor &executor) : executor_{executor} {}
	Operation(const Operation &) = delete;
	Operation &operator=(const Operation &) = delete;

	LilCallback callback() {
		auto fn = [](void *data, LilError status) {
			auto self = static_cast<Operation *>(data);
			self->status_ = status;
			self->executor_.wake(self->waiter_);
		};
		return {.fn = fn, .data = this};
	}

	auto wait() { return executor_.wait(waiter_); }
	auto wait_until(uint64_t deadline) { return executor_.wait_until(waiter_, deadline); }

	LilError status() const { return status_; }

private:
	tasks::Executor &executor_;
	tasks::Waiter waiter_;
	LilError status_ = LIL_SUCCESS;
};

// The memory that the user of lil provides for the GT itself, in this order. Offsets and sizes are
// in bytes. All parts start at a page.
struct GtMemoryLayout {
	struct Part {
		size_t offset = 0;
		size_t size = 0;
	};

	explicit GtMemoryLayout(const guc::FirmwareInfo &firmware, size_t firmware_size);

	// Mapped in the GTT as a whole.
	guc::Buffers buffers;
	Part firmware, ads, log, hwconfig, requests, responses;
	std::array<Part, LIL_NUM_ENGINES> engine_status;
	// What the GuC shares about its control of the frequency.
	Part frequency;
	// The batches that record the default contexts, and the features of the GuC to turn on.
	Part recording, features;
	size_t global_size = 0;

	// The contexts of queues, which map them on their own: two to record the default ones, which
	// all engines use one after the other, and that for clearing metadata.
	std::array<Part, 2> recording_contexts;
	Part clear_context;
	// Mapped in an address space.
	Part clear_batch;

	size_t size = 0;
};

} // namespace ptl::gt

struct LilGt final : tasks::Executor, ptl::gt::GucChannel::Owner {
public:
	static void *operator new(size_t size) { return lil_malloc(size); }
	static void operator delete(void *gt) { lil_free(gt); }

	static LilError memory_sizes(const void *firmware, size_t size, LilGtMemorySizes *sizes);
	static LilError create(ptl::gt::GtGpu *gpu, LilWq *wq, const LilGtOptions &options, LilGt **gt);

	LilError load();
	std::span<const uint8_t> hwconfig() const { return hwconfig_; }
	const ptl::guc::FirmwareInfo::Version &submission_version() const {
		return firmware_.submission_version;
	}
	void start(LilCallback done);

	void handle_interrupt();
	void rearm_interrupt();

	LilError read_clocks(LilEngine engine, LilEngineClocks *result, LilCallback done);
	LilError clear_metadata(const LilDmaRun *runs, size_t num_runs, LilCallback done);

	ptl::gt::GtGpu *gpu() const { return gpu_; }
	ptl::gt::GucChannel &channel() { return channel_; }
	ptl::gt::PageTablePool &page_tables() { return page_tables_; }

	bool is_failed();
	bool is_failed_locked() const { return failed_; }
	// Marks the GT as unusable, lets everything that waits fail and logs the state. The reason is
	// for the log.
	void fail(const char *reason = nullptr);

	// Which image contexts of the engine start with; empty until it is recorded.
	std::span<const uint8_t> default_context(regs::Engine engine) const {
		return default_contexts_[std::to_underlying(engine)];
	}

	// Maps memory of queues in the GTT, for which has_started() holds. The GuC and the engines use
	// the new entries once invalidate_gtt() is done.
	std::optional<GpuAddr> map_context(const LilMemory &memory, size_t size);
	void unmap_context(GpuAddr address, size_t size);
	void free_gtt_address(GpuAddr address, size_t size);
	// Returns false if the GT has failed. The executor is that of the task.
	tasks::Task<bool> invalidate_gtt(tasks::Executor &executor);
	// Makes the engines use the current entries for a part of an address space.
	tasks::Task<bool>
	invalidate_address_space(tasks::Executor &executor, uint32_t id, uint64_t start, uint64_t end);

	// Returns the ID.
	std::optional<uint32_t> add_queue_id();
	void free_queue_id(uint32_t id);
	void set_queue(LilQueue *queue, uint32_t id);
	// Forgets the queue. The ID can only be used again if the GuC has forgotten it as well.
	void remove_queue(LilQueue *queue, uint32_t id, bool free_id);
	std::optional<uint32_t> add_address_space_id();
	void free_address_space_id(uint32_t id);
	void add_address_space(LilVm *vm);
	void remove_address_space(LilVm *vm, bool free_id);
	// Keeps tables that the GPU may still use after a failure.
	void leak_tables(ptl::gt::PageTableList &tables);

	// The queue has pending jobs or none, with the lock held.
	void set_queue_active_locked(LilQueue *queue, regs::Engine engine, bool active);

private:
	using Part = ptl::gt::GtMemoryLayout::Part;

	// What the GuC or an interrupt has reported and what is not logged yet.
	struct Report {
		uint32_t unexpected_interrupt = 0;
		bool has_unexpected_interrupt = false;
		std::array<uint32_t, 2> units_without_identity{};
		bool unknown_memory_error = false;
		// The class, the instance and the reason.
		std::array<uint32_t, 3> engine_failure{};
		bool has_engine_failure = false;
	};

	LilGt(
	    ptl::gt::GtGpu *gpu,
	    LilLock *lock,
	    const ptl::guc::FirmwareInfo &firmware,
	    const LilGtOptions &options
	);
	~LilGt() = default;

	// ---- memory
	uint8_t *data(const Part &part) const { return coherent_ + part.offset; }
	GpuAddr address(const Part &part) const {
		return static_cast<GpuAddr>(global_address_ + part.offset);
	}
	// The runs of a part, in the array that has room for all of them.
	LilMemory memory_of(const Part &part, std::span<LilDmaRun> runs) const;
	void map(const LilMemory &memory, size_t size, GpuAddr address, uint8_t pat_index);
	tasks::Task<bool>
	invalidate_tlb(tasks::Executor &executor, uint32_t what, std::span<const uint32_t> range);

	// ---- events
	void process() override;
	void notify_guc() override;
	bool handle_guc_event(uint32_t action, std::span<const uint32_t> data) override;
	void handle_broken_channel() override;
	void log_report();
	// Tells the GuC that lil does not resolve page faults.
	tasks::Task<> answer_page_faults();
	std::optional<ptl::gt::PageFault> next_page_fault();
	bool should_log(const ptl::gt::PageFault &fault);

	// ---- start-up
	tasks::Task<> start_up(LilCallback done);
	// The steps return false if the GT fails.
	tasks::Task<bool> record_default_context(regs::Engine engine);
	tasks::Task<bool> save_context(regs::Engine engine, GpuAddr setup_batch, GpuAddr empty_batch);
	tasks::Task<bool> execute_batch(LilQueue &queue, GpuAddr batch);
	LilQueue *create_recording_queue(regs::Engine engine, const Part &memory);
	tasks::Task<> destroy_queue(LilQueue *queue);
	tasks::Task<> enable_guc_features();
	tasks::Task<bool> start_frequency_control();
	// Logs the frequency of the GT and what the GuC does about it.
	tasks::Task<> log_frequency();
	tasks::Task<bool> set_up_metadata_clears();

	tasks::Task<> clear_metadata(
	    std::span<const LilDmaRun> runs,
	    uint64_t size,
	    ptl::gt::TableReservation *tables,
	    LilCallback done
	);

	// ---- registers of the GT, which has to be awake for them
	// Wakes the GT up or lets it sleep again, while the caller holds wake_mutex_. False if it does
	// not wake up.
	tasks::Task<bool> set_awake(bool awake);
	tasks::Task<> read_clocks(regs::Engine engine, LilEngineClocks *result, LilCallback done);
	tasks::Task<std::optional<ptl::guc::Frequencies>> read_frequencies();

	// ---- failures
	tasks::Task<> abandon();
	// Logs what the GuC has logged.
	void dump_guc_log() const;

	// ---- the watchdog, which bans queues whose jobs do not get done
	tasks::Task<> watch_queues();
	bool has_active_queues();
	tasks::Task<> check_queues(regs::Engine engine);
	// Whether the clock of the engine is needed, as it executes one of the contexts.
	bool needs_clock(regs::Engine engine);
	void check_queues(regs::Engine engine, bool awake);

	ptl::gt::GtGpu *const gpu_;
	const ptl::guc::FirmwareInfo firmware_;
	const void *firmware_data_;
	const ptl::gt::GtMemoryLayout layout_;
	const uint64_t scratch_page_;
	const LilCallback failed_callback_;

	uint8_t *coherent_;
	// Copies of what the options contain.
	std::span<LilDmaRun> coherent_runs_;
	ptl::guc::Buffers buffers_;
	GpuAddr global_address_ = 0;
	std::span<const uint8_t> hwconfig_;
	std::array<std::span<const uint8_t>, LIL_NUM_ENGINES> default_contexts_{};

	ptl::gt::GucChannel channel_;
	ptl::gt::PageTablePool page_tables_;

	// Held from the request to wake up until the GT may sleep again.
	tasks::Mutex wake_mutex_;
	// How often in a row the GT did not wake up for the watchdog.
	unsigned num_wake_failures_ = 0;

	bool starting_ = false;
	bool started_ = false;
	bool failure_handled_ = false;
	bool unexpected_interrupt_logged_ = false;
	// Woken up once the state of a GT that has failed is logged.
	tasks::Waiter abandoned_;

	struct {
		// Held during a clear, as there is only one batch and one range of addresses.
		tasks::Mutex mutex;
		LilVm *vm = nullptr;
		LilQueue *queue = nullptr;
	} clears_;

	// Everything below is protected by the lock.

	bool failed_ = false;
	Report report_;
	uint32_t last_invalidation_ = 0;

	ptl::gt::IdAllocator<0, ptl::gt::max_queues> queue_ids_;
	ptl::gt::IdAllocator<1, ptl::gt::max_address_spaces> address_space_ids_;
	ptl::gt::GttAllocator<ptl::gt::gtt_base, ptl::gt::gtt_range_size> gtt_addresses_;

	std::array<LilQueue *, ptl::gt::max_queues> queues_by_id_{};
	List<LilQueue, &LilQueue::all_hook> queues_;
	List<LilVm, &LilVm::all_hook> address_spaces_;
	std::array<List<LilQueue, &LilQueue::active_hook>, LIL_NUM_ENGINES> active_queues_;
	// Woken up when a queue becomes active.
	tasks::Waiter watchdog_;
	ptl::gt::PageTableList leaked_tables_;

	// The page faults without an answer. An engine waits for the answers, so that there are not
	// many.
	std::span<ptl::gt::PageFault> page_faults_;
	size_t first_page_fault_ = 0;
	size_t num_page_faults_ = 0;
	tasks::Waiter page_fault_;
	// The address space of the last page fault that was logged, and when that was.
	uint32_t logged_fault_space_ = 0;
	uint64_t logged_fault_time_ = 0;
};
