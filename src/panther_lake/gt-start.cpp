#include <atomic>
#include <lil/imports.h>
#include <utility>

#include "src/gpu.hpp"
#include "src/panther_lake/gt-object.hpp"
#include "src/panther_lake/ptl.hpp"

// What the GT does once before others can use it, in the order of Linux.

using namespace ptl::gt;
using regs::Engine;
using tasks::Task;

namespace {

constexpr uint64_t millisecond = 1'000'000;

constexpr size_t page_size = 0x1000;

// Linux: xe_gt.c, emit_wa_job() and emit_nop_job()
constexpr uint64_t batch_timeout = 1000 * millisecond;

// Turns on features of the GuC. Linux: abi/guc_actions_abi.h, enum xe_guc_action
constexpr uint32_t enable_features_action = 0x550E;

// The features have no values. Linux: abi/guc_klvs_abi.h, GUC_KLV_OPT_IN_FEATURE_*_KEY
constexpr uint32_t feature_key(uint32_t feature) { return feature << 16 | 0; }

// Lets the GuC tell the type of memory errors.
constexpr uint32_t memory_error_types = feature_key(0x4001);

// Lets the GuC switch away from contexts that wait for a semaphore only if there is another one to
// switch to.
constexpr uint32_t dynamic_switch_inhibit = feature_key(0x4003);

// Frequency control (SLPC) of the GuC. Linux: abi/guc_actions_slpc_abi.h
namespace slpc {

constexpr uint32_t action = 0x3003;

enum class Event : uint8_t {
	Reset = 0,
	QueryTaskState = 5,
	SetParameter = 6,
};

enum class Parameter : uint32_t {
	EnableDcc = 4,
	DisableDcc = 5,
	MinFrequency = 6,
	MaxFrequency = 7,
	Strategies = 26,
	PowerProfile = 27,
};

// The second dword of a request, which has two more.
constexpr uint32_t argument(Event event) { return uint32_t{std::to_underlying(event)} << 8 | 2; }

constexpr uint32_t optimize_for_compute = 1u << 0;
constexpr uint32_t base_profile = 0;

constexpr uint32_t state_running = 3;

struct SharedData {
	uint32_t size;
	uint32_t state;
	uint32_t display_data;
	uint32_t reserved0[29];
	uint32_t task_status;
	// Bytes with the maximal and the minimal frequency, in 50/3 MHz, and two for another domain.
	uint32_t frequencies;
	uint32_t reserved1[2014];
};
static_assert(offsetof(SharedData, task_status) == 128 && sizeof(SharedData) == 8192);

// Linux: xe_guc_pc.c, SLPC_RESET_EXTENDED_TIMEOUT_MS
constexpr uint64_t start_timeout = 1000 * millisecond;
constexpr uint64_t start_poll_interval = 1 * millisecond;
// When to log the frequency after the start.
constexpr uint64_t log_delay = 500 * millisecond;

constexpr unsigned to_mhz(uint8_t ratio) { return (ratio * 50 + 1) / 3; }

uint32_t load(uint32_t &shared) { return std::atomic_ref{shared}.load(); }

} // namespace slpc

} // namespace

void LilGt::start(LilCallback done) {
	starting_ = true;
	spawn(start_up(done));
}

Task<> LilGt::start_up(LilCallback done) {
	spawn(answer_page_faults());

	bool working = co_await record_default_context(Engine::Render)
	               && co_await record_default_context(Engine::Copy0);
	if (working) {
		co_await enable_guc_features();
		working = co_await start_frequency_control()
		          && (!gpu_->gt.compression || co_await set_up_metadata_clears());
	}
	if (!working)
		fail();

	if (is_failed()) {
		// The state is logged first.
		co_await wait(abandoned_);
		starting_ = false;
		finish(done, LIL_GT_FAILED);
		co_return;
	}
	lil_log(NOTICE, "gt: the GuC is running\n");
	starting_ = false;
	started_ = true;
	spawn(watch_queues());
	spawn(log_frequency());
	finish(done, LIL_SUCCESS);
}

// Linux: xe_gt.c, xe_gt_record_default_lrcs(), and xe_guc_ads.c, guc_golden_lrc_populate()
Task<bool> LilGt::record_default_context(Engine engine) {
	std::array<ContextRegister, max_context_registers> registers;
	// Contexts of the copy engine have none that lil has to set.
	const size_t num_registers = engine == Engine::Render ? context_registers(gpu_, registers) : 0;
	const auto used_registers = std::span{registers}.first(num_registers);

	// One batch after the other, each with the space that the engine reads ahead.
	constexpr size_t empty_offset = page_size / 2;
	constexpr size_t max_batch_size = empty_offset - batch_prefetch_size;
	static_assert(max_setup_batch_dwords * sizeof(uint32_t) <= max_batch_size);
	auto batches = data(layout_.recording);
	auto batch_at = [&](size_t offset) {
		return std::span{
		    reinterpret_cast<uint32_t *>(batches + offset), max_batch_size / sizeof(uint32_t)
		};
	};
	memset(batches, 0, layout_.recording.size);
	make_setup_batch(used_registers, batch_at(0));
	make_setup_batch({}, batch_at(empty_offset));

	const auto batch_address = address(layout_.recording);
	if (!co_await save_context(
	        engine, batch_address, static_cast<GpuAddr>(batch_address + empty_offset)
	    ))
		co_return false;
	const auto image = default_context(engine);
	if (!check_default_image(engine, image, used_registers))
		co_return false;

	memcpy(
	    buffers_.ads.data + ptl::guc::default_context_offset(engine), image.data(), image.size()
	);
	// All engines of a class start with the same one.
	if (engine == Engine::Copy0)
		default_contexts_[LIL_ENGINE_COPY8] = image;
	co_return true;
}

// Executes the first batch in a new context, and stores the image of that as the default context.
Task<bool> LilGt::save_context(Engine engine, GpuAddr setup_batch, GpuAddr empty_batch) {
	const auto &memory = layout_.recording_contexts;
	auto first = create_recording_queue(engine, memory[0]);
	LilQueue *second = nullptr;
	bool saved = first && co_await execute_batch(*first, setup_batch);
	if (saved) {
		// The engine saves the first context when it switches to the second one.
		second = create_recording_queue(engine, memory[1]);
		saved = second && co_await execute_batch(*second, empty_batch);
	}

	// An error that the GuC has reported afterwards makes the image useless.
	if (saved && !first->is_banned()) {
		const auto image = first->context().image();
		auto copy = static_cast<uint8_t *>(lil_malloc(image.size()));
		memcpy(copy, image.data(), image.size());
		default_contexts_[std::to_underlying(engine)] = {copy, image.size()};
	} else {
		// This lets the queues go away without the GuC.
		saved = false;
		fail();
	}
	if (first)
		co_await destroy_queue(first);
	if (second)
		co_await destroy_queue(second);
	co_return saved && !is_failed();
}

LilQueue *LilGt::create_recording_queue(Engine engine, const Part &memory) {
	// Earlier queues had the same memory.
	memset(data(memory), 0, memory.size);
	LilDmaRun runs[max_context_runs];
	QueueOptions options{.engine = engine, .memory = memory_of(memory, runs)};
	LilQueue *queue = nullptr;
	return LilQueue::create(this, work_queue(), options, &queue) == LIL_SUCCESS ? queue : nullptr;
}

Task<> LilGt::destroy_queue(LilQueue *queue) {
	Operation operation{*this};
	queue->destroy(operation.callback());
	co_await operation.wait();
}

// Executes a batch and waits until it is done.
Task<bool> LilGt::execute_batch(LilQueue &queue, GpuAddr batch) {
	Operation operation{*this};
	if (queue.submit({.batch = batch, .final_write{}}, operation.callback()) != LIL_SUCCESS)
		co_return false;
	while (!co_await operation.wait_until(lil_get_time_ns() + batch_timeout)) {
		// Each message has a timeout of its own, which tells more about what is wrong.
		if (!queue.is_schedulable())
			continue;
		auto name = engine_name(queue.context().engine());
		if (queue.context().is_done(1))
			lil_log(ERROR, "gt: the interrupt of the %s engine was lost\n", name);
		else
			lil_log(ERROR, "gt: the %s engine does not finish a batch\n", name);
		// This completes the job.
		fail();
		co_await operation.wait();
		co_return false;
	}
	co_return operation.status() == LIL_SUCCESS;
}

// Linux: xe_guc.c, xe_guc_opt_in_features_enable()
Task<> LilGt::enable_guc_features() {
	const uint32_t keys[] = {memory_error_types, dynamic_switch_inhibit};
	memcpy(data(layout_.features), keys, sizeof(keys));
	const uint32_t message[] = {
	    enable_features_action,
	    static_cast<uint32_t>(address(layout_.features)),
	    0,
	    std::size(keys),
	};
	// The channel logs if the GuC rejects this, which is not essential.
	(void)co_await channel_.request(*this, message);
}

// Lets the GuC control the frequency of the GT. Linux: xe_guc_pc.c, xe_guc_pc_start()
Task<bool> LilGt::start_frequency_control() {
	static_assert(sizeof(slpc::SharedData) == 2 * page_size);
	auto shared = reinterpret_cast<slpc::SharedData *>(data(layout_.frequency));
	const auto shared_address = static_cast<uint32_t>(address(layout_.frequency));
	shared->size = sizeof(slpc::SharedData);

	auto send = [](LilGt *gt, slpc::Event event, uint32_t first, uint32_t second) -> Task<bool> {
		const uint32_t message[] = {slpc::action, slpc::argument(event), first, second};
		co_return (co_await gt->channel_.request(*gt, message)).has_value();
	};
	// The channel logs what the GuC rejects; none of the parameters is essential.
	auto set_parameter = [&](slpc::Parameter parameter, uint32_t value) {
		return send(this, slpc::Event::SetParameter, std::to_underlying(parameter), value);
	};

	if (!co_await send(this, slpc::Event::Reset, shared_address, 0))
		co_return false;
	const auto deadline = lil_get_time_ns() + slpc::start_timeout;
	while (slpc::load(shared->state) != slpc::state_running) {
		if (is_failed())
			co_return false;
		if (lil_get_time_ns() >= deadline) {
			lil_log(
			    ERROR,
			    "gt: frequency control does not start (state %u)\n",
			    slpc::load(shared->state)
			);
			co_return false;
		}
		co_await sleep_for(slpc::start_poll_interval);
	}

	// Linux: pc_modify_defaults()
	co_await set_parameter(slpc::Parameter::EnableDcc, 0);
	co_await set_parameter(slpc::Parameter::DisableDcc, 1);

	// The GuC's own limits may only be reachable by overclocking. Linux: pc_adjust_freq_bounds()
	if (!co_await send(this, slpc::Event::QueryTaskState, shared_address, 0))
		co_return false;
	const auto limits = slpc::load(shared->frequencies);
	auto max_frequency = slpc::to_mhz(limits & 0xFF);
	auto min_frequency = slpc::to_mhz(limits >> 8 & 0xFF);
	const auto hardware = co_await read_frequencies();
	if (!hardware)
		co_return false;
	if (max_frequency > hardware->highest) {
		max_frequency = hardware->highest;
		co_await set_parameter(slpc::Parameter::MaxFrequency, hardware->highest);
	}
	if (min_frequency > hardware->highest) {
		min_frequency = hardware->highest;
		co_await set_parameter(slpc::Parameter::MinFrequency, hardware->highest);
	}

	co_await set_parameter(slpc::Parameter::Strategies, slpc::optimize_for_compute);
	co_await set_parameter(slpc::Parameter::PowerProfile, slpc::base_profile);

	lil_log(
	    NOTICE,
	    "gt: frequency control is running, from %u MHz to %u MHz, tasks %#x\n",
	    min_frequency,
	    max_frequency,
	    slpc::load(shared->task_status)
	);
	co_return true;
}

// The GuC changes its tasks with a delay, and the frequency only once the engines are idle.
Task<> LilGt::log_frequency() {
	co_await sleep_for(slpc::log_delay);
	if (is_failed())
		co_return;
	auto shared = reinterpret_cast<slpc::SharedData *>(data(layout_.frequency));
	const uint32_t query[] = {
	    slpc::action,
	    slpc::argument(slpc::Event::QueryTaskState),
	    static_cast<uint32_t>(address(layout_.frequency)),
	    0,
	};
	if (!co_await channel_.request(*this, query))
		co_return;
	const auto f = co_await read_frequencies();
	if (!f)
		co_return;
	lil_log(
	    NOTICE,
	    "gt: running at %u MHz of %u MHz, from %u MHz to %u MHz, tasks %#x\n",
	    f->actual,
	    f->requested,
	    f->lowest,
	    f->highest,
	    slpc::load(shared->task_status)
	);
}
