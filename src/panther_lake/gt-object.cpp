#include <algorithm>
#include <bit>
#include <lil/imports.h>
#include <new>
#include <utility>

#include "regs/guc.hpp"
#include "src/gpu.hpp"
#include "src/panther_lake/gt-interrupts.hpp"
#include "src/panther_lake/gt-object.hpp"
#include "src/panther_lake/ptl.hpp"

using namespace ptl::gt;
using regs::Engine;
using tasks::Guard;
using tasks::Task;

namespace {

constexpr size_t page_size = 0x1000;

// The offset of what follows a part.
constexpr size_t page_align(size_t size) { return (size + page_size - 1) & ~(page_size - 1); }

// How often page faults of an address space are logged.
constexpr uint64_t fault_log_interval = 1'000'000'000;

// How often the registers are read while a domain wakes up.
constexpr uint64_t wake_poll_interval = 10'000;

// Linux: xe_pagefault.c, xe_pagefault_entry_size() and xe_pagefault_queue_init(), which has 8 for
// each execution unit and engine
constexpr size_t page_faults_per_unit = 8;

// Linux: abi/guc_actions_abi.h, enum xe_guc_action
enum class Action : uint32_t {
	ContextReset = 0x1008,
	EngineFailure = 0x1009,
	MemoryError = 0x6000,
	PageFault = 0x6002,
	PageFaultResponse = 0x6003,
	Invalidate = 0x7000,
	InvalidateDone = 0x7001,
	StateCaptured = 0x8002,
};

// Stands for the context in events that the GuC cannot attribute to one. Linux:
// abi/guc_scheduler_abi.h, GUC_ID_UNKNOWN
constexpr uint32_t unknown_context = 0xFFFF'FFFF;

// Invalidation of the TLB through the GuC: what to invalidate. The bits from 8 on are 0, so that
// the GuC waits for the accesses that use the old entries. Linux: abi/guc_actions_abi.h
constexpr uint32_t invalidate_range = 1;
constexpr uint32_t invalidate_guc = 3;
constexpr uint32_t flush_caches = 1u << 31;

struct Invalidation {
	uint32_t *last_number;
	// The second dword of both is the number.
	uint32_t message[7];
	uint32_t event[2];

	// The numbers have to be in the order of the messages.
	static void set_number(void *data) {
		auto self = static_cast<Invalidation *>(data);
		// 0 is not a valid number.
		if (!++*self->last_number)
			++*self->last_number;
		self->message[1] = self->event[1] = *self->last_number;
	}
};

size_t total_size(const LilMemory &memory) {
	size_t size = 0;
	for (size_t i = 0; i < memory.num_runs; i++)
		size += memory.runs[i].size;
	return size;
}

bool is_usable(const LilMemory &memory, size_t size) {
	for (size_t i = 0; i < memory.num_runs; i++) {
		if ((memory.runs[i].address | memory.runs[i].size) % page_size)
			return false;
	}
	return memory.cpu && total_size(memory) >= size;
}

} // namespace

// ---- memory

GtMemoryLayout::GtMemoryLayout(const guc::FirmwareInfo &info, size_t firmware_size) {
	guc::set_buffer_sizes(info, firmware_size, buffers);

	auto add = [&](Part &part, size_t part_size) {
		part = {.offset = size, .size = part_size};
		size += page_align(part_size);
	};
	add(firmware, buffers.firmware.size);
	add(ads, buffers.ads.size);
	add(log, buffers.log.size);
	add(hwconfig, buffers.hwconfig.size);
	add(requests, buffers.requests.size);
	add(responses, buffers.responses.size);
	for (size_t i = 0; i < LIL_NUM_ENGINES; i++)
		add(engine_status[i], buffers.engine_status[i].size);
	add(frequency, 2 * page_size);
	add(recording, page_size);
	add(features, page_size);
	global_size = size;

	auto context = [](LilEngine engine) {
		return EngineContext::memory_size(guc::context_size(static_cast<Engine>(engine)));
	};
	for (auto &part : recording_contexts)
		add(part, std::max(context(LIL_ENGINE_RENDER), context(LIL_ENGINE_COPY0)));
	add(clear_context, context(LIL_ENGINE_COPY8));
	add(clear_batch, clear_batch_size);
}

LilMemory LilGt::memory_of(const Part &part, std::span<LilDmaRun> runs) const {
	size_t count = 0;
	size_t offset = 0;
	for (const auto &run : coherent_runs_) {
		auto start = std::max(offset, part.offset);
		auto end = std::min(offset + run.size, part.offset + page_align(part.size));
		if (start < end)
			runs[count++] = {.address = run.address + (start - offset), .size = end - start};
		offset += run.size;
	}
	return {.cpu = data(part), .runs = runs.data(), .num_runs = count};
}

LilError LilGt::memory_sizes(const void *firmware, size_t size, LilGtMemorySizes *sizes) {
	auto info = ptl::guc::parse_firmware(firmware, size);
	if (!info)
		return LIL_UNSUPPORTED;
	GtMemoryLayout layout{*info, size};
	*sizes = {
	    .coherent = layout.size,
	    .fault_queues = layout.buffers.fault_queues.size,
	    .context{},
	    .page_tables = metadata_clear_tables(),
	};
	for (size_t i = 0; i < LIL_NUM_ENGINES; i++)
		sizes->context[i] =
		    EngineContext::memory_size(ptl::guc::context_size(static_cast<Engine>(i)));
	return LIL_SUCCESS;
}

LilGt::LilGt(
    GtGpu *gpu, LilLock *lock, const ptl::guc::FirmwareInfo &firmware, const LilGtOptions &options
)
: Executor{lock},
  gpu_{gpu},
  firmware_{firmware},
  firmware_data_{options.firmware},
  layout_{firmware, options.firmware_size},
  scratch_page_{options.scratch_page},
  failed_callback_{options.failed},
  coherent_{static_cast<uint8_t *>(options.coherent.cpu)},
  channel_{*this, *this},
  page_tables_{lock},
  wake_mutex_{*this},
  clears_{.mutex = tasks::Mutex{*this}} {}

LilError LilGt::create(GtGpu *gpu, LilWq *wq, const LilGtOptions &options, LilGt **result) {
	if ((gpu->gtt_size / 8) * page_size < uint64_t{gtt_base} + gtt_range_size) {
		lil_log(ERROR, "gt: the GTT is too small\n");
		return LIL_UNSUPPORTED;
	}
	auto info = ptl::guc::parse_firmware(options.firmware, options.firmware_size);
	if (!info)
		return LIL_UNSUPPORTED;
	GtMemoryLayout layout{*info, options.firmware_size};
	if (!is_usable(options.coherent, layout.size)
	    || !is_usable(options.fault_queues, layout.buffers.fault_queues.size)
	    || options.fault_queues.num_runs != 1) {
		lil_log(ERROR, "gt: the memory for the GuC is missing or too small\n");
		return LIL_NO_RESOURCES;
	}

	auto lock = lil_create_lock();
	if (!lock)
		return LIL_NO_RESOURCES;
	auto gt = new LilGt{gpu, lock, *info, options};
	if (!gt->init(wq)) {
		delete gt;
		lil_free_lock(lock);
		return LIL_NO_RESOURCES;
	}

	auto copy = [](auto count, auto value) {
		auto objects = static_cast<decltype(value) *>(lil_malloc(count * sizeof(value)));
		for (size_t i = 0; i < count; i++)
			new (&objects[i]) decltype(value){value};
		return std::span{objects, count};
	};
	gt->coherent_runs_ = copy(options.coherent.num_runs, LilDmaRun{});
	for (size_t i = 0; i < options.coherent.num_runs; i++)
		gt->coherent_runs_[i] = options.coherent.runs[i];

	const auto &topology = gpu->gt.topology;
	size_t num_units = LIL_NUM_ENGINES;
	for (size_t i = 0; i < topology.geometry_dss.size(); i++)
		num_units += std::popcount(topology.geometry_dss[i] | topology.compute_dss[i])
		             * std::popcount(topology.eus);
	constexpr uint32_t no_fault[PageFault::num_dwords] = {};
	gt->page_faults_ = copy(num_units * page_faults_per_unit, PageFault{std::span{no_fault}});

	// Nothing else uses the addresses yet, so that there is room.
	auto map_all = [&](const LilMemory &memory, size_t size, uint8_t pat_index) {
		GpuAddr address = 0;
		{
			Guard guard{gt->lock()};
			address = *gt->gtt_addresses_.allocate(size);
		}
		gt->map(memory, size, address, pat_index);
		return address;
	};
	gt->global_address_ = map_all(options.coherent, layout.global_size, pat_coherent);

	auto &buffers = gt->buffers_;
	auto set = [&](ptl::guc::Buffer &buffer, const Part &part) {
		buffer = {.data = gt->data(part), .address = gt->address(part), .size = part.size};
	};
	set(buffers.firmware, layout.firmware);
	set(buffers.ads, layout.ads);
	set(buffers.log, layout.log);
	set(buffers.hwconfig, layout.hwconfig);
	set(buffers.requests, layout.requests);
	set(buffers.responses, layout.responses);
	for (size_t i = 0; i < LIL_NUM_ENGINES; i++)
		set(buffers.engine_status[i], layout.engine_status[i]);
	const size_t fault_queues_size = layout.buffers.fault_queues.size;
	buffers.fault_queues = {
	    .data = static_cast<uint8_t *>(options.fault_queues.cpu),
	    .address = map_all(options.fault_queues, fault_queues_size, pat_uncached),
	    .size = fault_queues_size,
	};
	buffers.fault_queues_dma = options.fault_queues.runs[0].address;

	*result = gt;
	return LIL_SUCCESS;
}

LilError LilGt::load() {
	memcpy(buffers_.firmware.data, firmware_data_, buffers_.firmware.size);
	firmware_data_ = nullptr;
	size_t hwconfig_size = 0;
	auto error = ptl::guc::load(gpu_, firmware_, buffers_, &hwconfig_size);
	if (error != LIL_SUCCESS) {
		lil_log(ERROR, "gt: the GuC does not start\n");
		dump_guc_log();
		Guard guard{lock()};
		failed_ = true;
		return error;
	}
	hwconfig_ = buffers_.hwconfig.bytes().first(hwconfig_size);

	reset_interrupts(gpu_);
	channel_.start(buffers_.requests.bytes(), buffers_.responses.bytes(), ptl::guc::ring_offset);
	return LIL_SUCCESS;
}

void LilGt::map(const LilMemory &memory, size_t size, GpuAddr address, uint8_t pat_index) {
	size_t offset = 0;
	for (size_t i = 0; i < memory.num_runs; i++) {
		const auto &run = memory.runs[i];
		for (uint64_t o = 0; o < run.size && offset < size; o += page_size, offset += page_size)
			gpu_->gtt_map(run.address + o, static_cast<GpuAddr>(address + offset), pat_index);
	}
}

std::optional<GpuAddr> LilGt::map_context(const LilMemory &memory, size_t size) {
	if (!is_usable(memory, size))
		return std::nullopt;
	std::optional<uint32_t> address;
	{
		Guard guard{lock()};
		address = gtt_addresses_.allocate(size);
	}
	if (address)
		map(memory, size, *address, pat_coherent);
	return address;
}

void LilGt::unmap_context(GpuAddr address, size_t size) {
	for (size_t offset = 0; offset < size; offset += page_size)
		gpu_->gtt_map(scratch_page_, static_cast<GpuAddr>(address + offset), pat_coherent);
}

void LilGt::free_gtt_address(GpuAddr address, size_t size) {
	Guard guard{lock()};
	gtt_addresses_.free(address, size);
}

// Linux: xe_ggtt.c, xe_ggtt_invalidate(), and xe_guc_tlb_inval.c, send_tlb_inval_ggtt()
Task<bool> LilGt::invalidate_gtt(Executor &executor) {
	// Without a read, the GuC may still see the old entries on Lunar Lake.
	regs::posting_read<regs::guc::VF_CAPABILITIES>(gpu_->mmio());
	co_return co_await invalidate_tlb(executor, invalidate_guc, {});
}

// Linux: xe_guc_tlb_inval.c, send_tlb_inval_ppgtt() and normalize_invalidation_range()
Task<bool>
LilGt::invalidate_address_space(Executor &executor, uint32_t id, uint64_t start, uint64_t end) {
	// The GuC takes ranges of 2^n pages that are aligned to their size, but none between 2 MiB and
	// 16 MiB.
	constexpr unsigned page_shift = 12;
	unsigned shift = page_shift;
	while ((start >> shift) != ((end - 1) >> shift))
		shift++;
	if (shift >= 21)
		shift = std::max(shift, 24u);
	start = start >> shift << shift;

	const uint32_t range[] = {
	    id,
	    static_cast<uint32_t>(start),
	    static_cast<uint32_t>(start >> 32),
	    shift - page_shift,
	};
	co_return co_await invalidate_tlb(executor, invalidate_range, range);
}

Task<bool>
LilGt::invalidate_tlb(Executor &executor, uint32_t what, std::span<const uint32_t> range) {
	Invalidation invalidation{
	    .last_number = &last_invalidation_,
	    .message = {std::to_underlying(Action::Invalidate), 0, what | flush_caches},
	    .event = {std::to_underlying(Action::InvalidateDone), 0},
	};
	lil_assert(3 + range.size() <= std::size(invalidation.message));
	std::copy(range.begin(), range.end(), invalidation.message + 3);
	co_return co_await channel_.send_for_event(
	    executor,
	    std::span{invalidation.message}.first(3 + range.size()),
	    invalidation.event,
	    {.fn = Invalidation::set_number, .data = &invalidation}
	);
}

// ---- what belongs to the GT

std::optional<uint32_t> LilGt::add_queue_id() {
	Guard guard{lock()};
	return queue_ids_.allocate();
}

void LilGt::free_queue_id(uint32_t id) {
	Guard guard{lock()};
	queue_ids_.free(id);
}

void LilGt::set_queue(LilQueue *queue, uint32_t id) {
	Guard guard{lock()};
	queues_by_id_[id] = queue;
	queues_.push_back(queue);
}

void LilGt::remove_queue(LilQueue *queue, uint32_t id, bool free_id) {
	Guard guard{lock()};
	queues_by_id_[id] = nullptr;
	queues_.erase(queue);
	if (free_id)
		queue_ids_.free(id);
}

std::optional<uint32_t> LilGt::add_address_space_id() {
	Guard guard{lock()};
	return address_space_ids_.allocate();
}

void LilGt::free_address_space_id(uint32_t id) {
	Guard guard{lock()};
	address_space_ids_.free(id);
}

void LilGt::add_address_space(LilVm *vm) {
	Guard guard{lock()};
	address_spaces_.push_back(vm);
}

void LilGt::remove_address_space(LilVm *vm, bool free_id) {
	Guard guard{lock()};
	address_spaces_.erase(vm);
	if (!free_id)
		return;
	address_space_ids_.free(vm->id());
	// The next address space with that ID is another one.
	if (logged_fault_space_ == vm->id())
		logged_fault_space_ = 0;
}

void LilGt::leak_tables(PageTableList &tables) {
	Guard guard{lock()};
	leaked_tables_.splice(tables);
}

void LilGt::set_queue_active_locked(LilQueue *queue, Engine engine, bool active) {
	auto &queues = active_queues_[std::to_underlying(engine)];
	if (active == queue->active_hook.linked)
		return;
	if (active) {
		queues.push_back(queue);
		wake_locked(watchdog_);
	} else {
		queues.erase(queue);
	}
}

// ---- interrupts and events

void LilGt::notify_guc() {
	regs::write<regs::guc::GUC_HOST_INTERRUPT>(
	    gpu_->mmio(), regs::Value<regs::guc::GUC_HOST_INTERRUPT, generation>{}
	);
}

void LilGt::handle_interrupt() {
	auto report = read_interrupts(gpu_);

	Guard guard{lock()};
	report_.has_unexpected_interrupt |= report.has_unexpected;
	report_.unexpected_interrupt |= report.unexpected;
	bool log = report.has_unexpected;
	for (size_t bank = 0; bank < report.units_without_identity.size(); bank++) {
		report_.units_without_identity[bank] |= report.units_without_identity[bank];
		log |= report.units_without_identity[bank] != 0;
	}
	if (log)
		schedule();

	// The interrupt does not tell which queues have finished jobs.
	for (size_t engine = 0; engine < LIL_NUM_ENGINES; engine++) {
		if (!report.jobs_done[engine])
			continue;
		using Queues = List<LilQueue, &LilQueue::active_hook>;
		for (auto q = active_queues_[engine].front(); q; q = Queues::next(q)) {
			if (q->context().is_done(q->first_pending_job_locked()))
				q->schedule();
		}
	}
	if (report.guc_message)
		channel_.receive_locked();
}

void LilGt::rearm_interrupt() { enable_interrupts(gpu_); }

// Linux: xe_guc_ct.c, process_g2h_msg(), and the handlers in xe_guc_submit.c
bool LilGt::handle_guc_event(uint32_t action, std::span<const uint32_t> data) {
	// Bans the queue because of which the GuC has sent the event. The ban itself also makes the GuC
	// reset the engine.
	auto ban_affected = [&](BanReason reason, uint32_t detail) {
		auto queue = data[0] < max_queues ? queues_by_id_[data[0]] : nullptr;
		if (!queue)
			return false;
		queue->request_ban_locked(reason, detail);
		return true;
	};

	switch (static_cast<Action>(action)) {
		case Action::StateCaptured:
			// The GuC has no registers to capture.
			return true;
		case Action::ContextReset:
			return !data.empty() && ban_affected(BanReason::EngineReset, 0);
		case Action::MemoryError:
			if (data.empty())
				return false;
			if (data[0] == unknown_context) {
				// Linux does not reset anything either.
				report_.unknown_memory_error = true;
				schedule();
				return true;
			}
			return ban_affected(
			    BanReason::MemoryError, data.size() < 2 ? unknown_memory_error : data[1]
			);
		case Action::PageFault:
			if (data.size() != PageFault::num_dwords)
				return false;
			if (num_page_faults_ == page_faults_.size()) {
				channel_.mark_broken_locked("there are too many page faults");
				return true;
			}
			page_faults_[(first_page_fault_ + num_page_faults_++) % page_faults_.size()] =
			    PageFault{data.first<PageFault::num_dwords>()};
			wake_locked(page_fault_);
			return true;
		case Action::EngineFailure:
			if (data.size() != 3)
				return false;
			report_.engine_failure = {data[0], data[1], data[2]};
			report_.has_engine_failure = true;
			channel_.mark_broken_locked(nullptr);
			return true;
		default:
			return false;
	}
}

void LilGt::process() {
	log_report();
	channel_.log_errors();

	if (!is_failed() || std::exchange(failure_handled_, true))
		return;
	lil_log(ERROR, "gt: the GPU can only be used for the display from now on\n");
	spawn(abandon());
}

void LilGt::log_report() {
	Report report;
	{
		Guard guard{lock()};
		report = std::exchange(report_, {});
	}

	// The firmware may raise it all the time.
	if (report.has_unexpected_interrupt && !std::exchange(unexpected_interrupt_logged_, true))
		lil_log(WARNING, "gt: unexpected interrupt %#x\n", report.unexpected_interrupt);
	for (unsigned bank = 0; bank < report.units_without_identity.size(); bank++) {
		if (report.units_without_identity[bank])
			lil_log(
			    WARNING,
			    "gt: interrupts %#x of bank %u have no identity\n",
			    report.units_without_identity[bank],
			    bank
			);
	}
	if (report.unknown_memory_error)
		lil_log(ERROR, "gt: something has accessed an address that is not mapped\n");
	if (report.has_engine_failure)
		lil_log(
		    ERROR,
		    "gt: the GuC cannot reset engine %u of class %u: %#x\n",
		    report.engine_failure[1],
		    report.engine_failure[0],
		    report.engine_failure[2]
		);
}

// The engine waits for the response. As the fault is not resolved, it reports a memory error then,
// which bans the queue.
Task<> LilGt::answer_page_faults() {
	while (!is_failed()) {
		auto fault = next_page_fault();
		if (!fault) {
			co_await wait(page_fault_);
			continue;
		}
		if (should_log(*fault))
			lil_log(
			    ERROR,
			    "gt: page fault: %s %#llx in address space %u\n",
			    fault->is_atomic()  ? "atomic access to"
				: fault->is_write() ? "write to"
				                    : "read of",
			    static_cast<unsigned long long>(fault->address()),
			    fault->address_space()
			);

		const auto response = fault->rejection();
		const uint32_t message[] = {
		    std::to_underlying(Action::PageFaultResponse), response[0], response[1]
		};
		co_await channel_.send(*this, message, true);
	}
}

std::optional<PageFault> LilGt::next_page_fault() {
	Guard guard{lock()};
	if (!num_page_faults_)
		return std::nullopt;
	auto fault = page_faults_[first_page_fault_];
	first_page_fault_ = (first_page_fault_ + 1) % page_faults_.size();
	num_page_faults_--;
	return fault;
}

bool LilGt::should_log(const PageFault &fault) {
	Guard guard{lock()};
	const auto now = lil_get_time_ns();
	// Many threads may fault at once. Prefetches may touch any address.
	if (fault.is_prefetch()
	    || (fault.address_space() == logged_fault_space_
	        && now - logged_fault_time_ < fault_log_interval))
		return false;
	logged_fault_space_ = fault.address_space();
	logged_fault_time_ = now;
	return true;
}

// ---- failures

bool LilGt::is_failed() {
	Guard guard{lock()};
	return failed_;
}

void LilGt::fail(const char *reason) { channel_.mark_broken(reason); }

void LilGt::handle_broken_channel() {
	failed_ = true;
	for (auto queue = queues_.front(); queue; queue = decltype(queues_)::next(queue))
		queue->schedule();
	for (auto vm = address_spaces_.front(); vm; vm = decltype(address_spaces_)::next(vm))
		vm->schedule();
	wake_locked(page_fault_);
	wake_locked(watchdog_);
	schedule();
}

// Linux: xe_guc_pc.c, xe_guc_pc_fini_hw()
Task<> LilGt::abandon() {
	{
		auto holder = co_await wake_mutex_.lock();
		co_await set_awake(true);
		ptl::guc::log_state(gpu_);
		ptl::guc::begin_lowest_frequency_request(gpu_);
		co_await sleep_for(ptl::guc::frequency_request_us * 1000);
		ptl::guc::end_frequency_request(gpu_);
		co_await set_awake(false);
	}
	channel_.log_state();
	dump_guc_log();

	// During the start, or if that is still to come, start_up() reports the failure.
	wake(abandoned_);
	if (!starting_ && started_ && failed_callback_.fn)
		finish(failed_callback_, LIL_GT_FAILED);
}

void LilGt::dump_guc_log() const {
	// Only Intel can decode the events, so the last ones have to do.
	constexpr size_t line_size = 8 * sizeof(uint32_t);
	constexpr size_t events_offset = 0x1000;
	constexpr size_t events_size = 0x10000;
	constexpr size_t max_dump_size = 16 * line_size;

	const auto log = buffers_.log.data;
	auto dump = [&](const char *name, size_t offset, size_t size) {
		for (size_t line = offset; line < offset + size; line += line_size) {
			uint32_t d[8];
			memcpy(d, log + line, line_size);
			lil_log(
			    ERROR,
			    "gt: GuC %s %05zx: %08x %08x %08x %08x %08x %08x %08x %08x\n",
			    name,
			    line,
			    d[0],
			    d[1],
			    d[2],
			    d[3],
			    d[4],
			    d[5],
			    d[6],
			    d[7]
			);
		}
	};

	// The states of the buffers for events, crash dumps and captured registers. The fourth dword
	// is where the GuC writes the next event.
	dump("log state", 0, 4 * line_size);
	uint32_t write_offset;
	memcpy(&write_offset, log + 3 * sizeof(uint32_t), sizeof(uint32_t));
	auto end = std::min((size_t{write_offset} + line_size - 1) & ~(line_size - 1), events_size);
	auto size = std::min(end, max_dump_size);
	dump("log event", events_offset + end - size, size);
}

// ---- registers

Task<bool> LilGt::set_awake(bool awake) {
	bool acknowledged = true;
	for (auto domain : regs::all<regs::ForceWakeDomain, generation>)
		request_wake(gpu_, domain, awake);
	for (auto domain : regs::all<regs::ForceWakeDomain, generation>) {
		const auto deadline = lil_get_time_ns() + wake_timeout_us * 1000;
		uint32_t ack = 0;
		while (!is_wake_acknowledged(gpu_, domain, awake, ack)) {
			if (lil_get_time_ns() >= deadline) {
				log_missing_acknowledgement(domain, awake, ack);
				acknowledged = false;
				break;
			}
			co_await sleep_for(wake_poll_interval);
		}
	}
	co_return acknowledged;
}

LilError LilGt::read_clocks(LilEngine engine, LilEngineClocks *result, LilCallback done) {
	if (engine >= LIL_NUM_ENGINES)
		return LIL_UNSUPPORTED;
	if (is_failed())
		return LIL_GT_FAILED;
	spawn(read_clocks(static_cast<Engine>(engine), result, done));
	return LIL_SUCCESS;
}

Task<> LilGt::read_clocks(Engine engine, LilEngineClocks *result, LilCallback done) {
	auto holder = co_await wake_mutex_.lock();
	bool awake = co_await set_awake(true);
	if (awake)
		read_engine_clocks(gpu_, engine, *result);
	co_await set_awake(false);
	finish(done, awake ? LIL_SUCCESS : LIL_TIMEOUT);
}

Task<std::optional<ptl::guc::Frequencies>> LilGt::read_frequencies() {
	auto holder = co_await wake_mutex_.lock();
	std::optional<ptl::guc::Frequencies> frequencies;
	if (co_await set_awake(true))
		frequencies = ptl::guc::frequencies(gpu_);
	co_await set_awake(false);
	co_return frequencies;
}
