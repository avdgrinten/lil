#include <algorithm>
#include <lil/imports.h>

#include "src/panther_lake/gt-object.hpp"

// Memory that the engines access through a PAT index with compression has metadata (CCS) that says
// how it is compressed. The metadata belongs to the physical memory and only the engines can access
// it, so new buffers have that of whoever used their pages before, until the copy engine clears it.
//
// Linux v7.3: drivers/gpu/drm/xe/xe_migrate.c

using namespace ptl::gt;
using regs::Engine;
using tasks::Task;

namespace {

// Uncached, with compression. Linux: xe_pat.c, XE_CACHE_NONE_COMPRESSION
constexpr uint8_t pat_compressed = 12;

// The address space of the copy engine: null pages, the batch and the memory that is cleared.
constexpr uint64_t zeros_address = uint64_t{1} << 30;
constexpr uint64_t zeros_size = uint64_t{1} << 30;
constexpr uint64_t batch_address = uint64_t{2} << 30;
constexpr uint64_t clear_address = uint64_t{1} << 40;

// How much memory a batch can clear.
constexpr size_t max_batch_size = clear_batch_size - batch_prefetch_size;
constexpr uint64_t max_clear_size = max_metadata_clear_size(max_batch_size);

// The batch consists of 4 pages, which do not have to follow each other.
constexpr size_t max_batch_runs = clear_batch_size / PageTables::page_size;

// The changes that set the address space up.
void fill_setup_ops(std::span<LilBindOp, 2> ops, const LilMemory &batch) {
	ops[0] = {};
	ops[0].kind = LIL_BIND_NULL;
	ops[0].address = zeros_address;
	ops[0].size = zeros_size;
	ops[1] = {};
	ops[1].kind = LIL_BIND_MEMORY;
	ops[1].address = batch_address;
	ops[1].size = clear_batch_size;
	ops[1].runs = batch.runs;
	ops[1].num_runs = batch.num_runs;
	ops[1].pat_index = pat_coherent;
	ops[1].writable = true;
}

} // namespace

size_t ptl::gt::metadata_clear_tables() {
	LilBindOp ops[2];
	fill_setup_ops(ops, {});
	return PageTables::tables_for_root(false) + LilVm::tables_for(ops, std::size(ops));
}

Task<bool> LilGt::set_up_metadata_clears() {
	if (LilVm::create(this, work_queue(), false, &clears_.vm) != LIL_SUCCESS) {
		lil_log(ERROR, "gt: there are not enough page tables\n");
		co_return false;
	}
	LilDmaRun batch_runs[max_batch_runs];
	LilBindOp ops[2];
	fill_setup_ops(ops, memory_of(layout_.clear_batch, batch_runs));
	Operation bind{*this};
	if (clears_.vm->bind(ops, std::size(ops), bind.callback()) != LIL_SUCCESS)
		co_return false;
	co_await bind.wait();
	if (bind.status() != LIL_SUCCESS)
		co_return false;

	// Others cannot use this engine. The priority is needed nevertheless: if several of their
	// queues wait for the other copy engine, the GuC does not get to a queue of the same priority
	// here.
	LilDmaRun context_runs[max_context_runs];
	QueueOptions options{
	    .engine = Engine::Copy8,
	    .address_space = clears_.vm->for_context(),
	    .priority = QueuePriority::Internal,
	    .memory = memory_of(layout_.clear_context, context_runs),
	};
	co_return LilQueue::create(this, work_queue(), options, &clears_.queue) == LIL_SUCCESS;
}

LilError LilGt::clear_metadata(const LilDmaRun *runs, size_t num_runs, LilCallback done) {
	uint64_t size = 0;
	for (size_t i = 0; i < num_runs; i++) {
		if ((runs[i].address | runs[i].size) % PageTables::page_size)
			return LIL_UNSUPPORTED;
		size += runs[i].size;
	}
	if (!size || size > LilVm::size - clear_address)
		return LIL_UNSUPPORTED;
	if (is_failed())
		return LIL_GT_FAILED;
	if (!clears_.queue)
		return LIL_UNSUPPORTED;

	auto tables = new TableReservation{page_tables_};
	if (!tables->add(PageTables::max_tables_for(size, false))) {
		delete tables;
		return LIL_NO_RESOURCES;
	}
	spawn(clear_metadata({runs, num_runs}, size, tables, done));
	return LIL_SUCCESS;
}

// Linux: xe_migrate_clear()
Task<> LilGt::clear_metadata(
    std::span<const LilDmaRun> runs, uint64_t size, TableReservation *tables, LilCallback done
) {
	auto holder = co_await clears_.mutex.lock();

	LilBindOp op{};
	op.kind = LIL_BIND_MEMORY;
	op.address = clear_address;
	op.size = size;
	op.runs = runs.data();
	op.num_runs = runs.size();
	op.buffer = &clears_;
	op.pat_index = pat_compressed;
	op.writable = true;
	{
		Operation bind{*this};
		clears_.vm->bind_reserved(&op, 1, *tables, bind.callback());
		co_await bind.wait();
	}
	delete tables;

	auto batch = std::span{
	    reinterpret_cast<uint32_t *>(data(layout_.clear_batch)), max_batch_size / sizeof(uint32_t)
	};
	bool cleared = !is_failed();
	for (uint64_t offset = 0; cleared && offset < size; offset += max_clear_size) {
		make_metadata_clear_batch(
		    clear_address + offset, std::min(size - offset, max_clear_size), zeros_address, batch
		);
		Operation job{*this};
		cleared = clears_.queue->submit({.batch = batch_address, .final_write{}}, job.callback())
		          == LIL_SUCCESS;
		if (!cleared)
			break;
		co_await job.wait();
		cleared = job.status() == LIL_SUCCESS;
	}
	if (!cleared) {
		// This is not the fault of whoever owns the memory.
		lil_log(ERROR, "gt: the copy engine does not clear metadata\n");
		fail();
	}

	// If the GT has failed, the engine may still access the memory.
	LilBindOp unbind{};
	unbind.kind = LIL_UNBIND_BUFFER;
	unbind.buffer = &clears_;
	TableReservation none{page_tables_};
	Operation unbound{*this};
	clears_.vm->bind_reserved(&unbind, 1, none, unbound.callback());
	co_await unbound.wait();
	finish(done, cleared && unbound.status() == LIL_SUCCESS ? LIL_SUCCESS : LIL_GT_FAILED);
}
