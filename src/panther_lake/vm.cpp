#include <algorithm>
#include <lil/imports.h>
#include <utility>

#include "src/panther_lake/gt-object.hpp"
#include "src/panther_lake/vm.hpp"

// Linux v7.3: drivers/gpu/drm/xe/xe_vm.c

using namespace ptl::gt;
using tasks::Task;

LilVm::LilVm(LilGt *gt, uint32_t id, bool scratch_pages)
: Executor{gt->lock()},
  gt_{gt},
  id_{id},
  has_scratch_pages_{scratch_pages},
  tables_{*this, gt->page_tables()} {}

LilError LilVm::create(LilGt *gt, LilWq *wq, bool scratch_pages, LilVm **result) {
	if (gt->is_failed())
		return LIL_GT_FAILED;
	TableReservation reservation{gt->page_tables()};
	if (!reservation.add(PageTables::tables_for_root(scratch_pages)))
		return LIL_NO_RESOURCES;
	auto id = gt->add_address_space_id();
	if (!id)
		return LIL_NO_RESOURCES;
	auto vm = new LilVm{gt, *id, scratch_pages};
	if (!vm->init(wq)) {
		delete vm;
		gt->free_address_space_id(*id);
		return LIL_NO_RESOURCES;
	}
	vm->tables_.create(reservation, scratch_pages);
	gt->add_address_space(vm);
	*result = vm;
	return LIL_SUCCESS;
}

bool LilVm::is_valid(const LilBindOp &op) {
	if (op.kind == LIL_UNBIND_BUFFER)
		return true;
	if ((op.address | op.size) % PageTables::page_size || !op.size || op.size > size
	    || op.address > size - op.size)
		return false;
	if (op.kind != LIL_BIND_MEMORY)
		return op.kind == LIL_BIND_NULL || op.kind == LIL_UNBIND;

	uint64_t total = 0;
	for (size_t i = 0; i < op.num_runs; i++) {
		if ((op.runs[i].address | op.runs[i].size) % PageTables::page_size)
			return false;
		total += op.runs[i].size;
	}
	return total == op.size && op.pat_index < 32;
}

size_t LilVm::tables_for(const LilBindOp *ops, size_t count) {
	size_t tables = 0;
	for (size_t i = 0; i < count; i++) {
		switch (ops[i].kind) {
			case LIL_BIND_MEMORY:
			case LIL_BIND_NULL:
				tables += PageTables::max_tables_for(ops[i].size, ops[i].kind == LIL_BIND_NULL);
				break;
			case LIL_UNBIND:
				tables += PageTables::max_tables_for_unmap;
				break;
			case LIL_UNBIND_BUFFER:
				// The ends of what is bound are also the ends of pages.
				break;
		}
	}
	return tables;
}

LilError LilVm::bind(const LilBindOp *ops, size_t count, LilCallback done) {
	if (gt_->is_failed())
		return LIL_GT_FAILED;
	for (size_t i = 0; i < count; i++) {
		if (!is_valid(ops[i]))
			return LIL_UNSUPPORTED;
	}
	TableReservation reservation{gt_->page_tables()};
	if (!reservation.add(tables_for(ops, count)))
		return LIL_NO_RESOURCES;
	bind_reserved(ops, count, reservation, done);
	return LIL_SUCCESS;
}

void LilVm::bind_reserved(
    const LilBindOp *ops, size_t count, TableReservation &reservation, LilCallback done
) {
	auto request = new Request{gt_->page_tables()};
	request->ops = ops;
	request->count = count;
	request->done = done;
	request->reservation.take_over(reservation);
	spawn(execute(request));
}

Task<> LilVm::execute(Request *request) {
	auto holder = co_await mutex_.lock();
	const auto ops = std::span{request->ops, request->count};

	bool working = !gt_->is_failed();
	if (working) {
		Unbound unbound;
		for (const auto &op : ops)
			co_await apply(op, request->reservation, unbound);

		// New entries need no invalidation: the GPU does not remember that nothing was mapped, and
		// it forgets scratch pages before each job.
		if (unbound.stale.start < unbound.stale.end)
			working = co_await release(unbound);
	} else {
		for (const auto &op : ops) {
			if (op.kind == LIL_BIND_MEMORY && op.released.fn)
				finish(op.released, LIL_GT_FAILED);
		}
	}
	finish(request->done, working ? LIL_SUCCESS : LIL_GT_FAILED);
	delete request;
}

Task<> LilVm::apply(const LilBindOp &op, TableReservation &reservation, Unbound &unbound) {
	switch (op.kind) {
		case LIL_BIND_MEMORY: {
			co_await unbind_range(reservation, op.address, op.size, unbound);
			co_await tables_.map(
			    reservation,
			    op.address,
			    {op.runs, op.num_runs},
			    {.pat_index = op.pat_index, .writable = op.writable, .null = false}
			);
			auto mapping = new Mapping;
			mapping->buffer = op.buffer;
			mapping->released = op.released;
			add_range(op.address, op.size, mapping);
			break;
		}
		case LIL_BIND_NULL:
			co_await unbind_range(reservation, op.address, op.size, unbound);
			co_await tables_.map_null(reservation, op.address, op.size);
			add_range(op.address, op.size, nullptr);
			break;
		case LIL_UNBIND:
			co_await unbind_range(reservation, op.address, op.size, unbound);
			break;
		case LIL_UNBIND_BUFFER:
			co_await unbind_buffer(reservation, op.buffer, unbound);
			break;
	}
}

void LilVm::add_range(uint64_t address, uint64_t size, Mapping *mapping) {
	auto range = new Range;
	range->address = address;
	range->size = size;
	range->mapping = mapping;
	if (mapping)
		mapping->num_parts++;
	ranges_.insert(range);
}

Task<> LilVm::unbind_range(
    TableReservation &reservation, uint64_t address, uint64_t size, Unbound &unbound
) {
	const uint64_t end = address + size;
	while (auto range = ranges_.first_ending_after(address)) {
		if (range->address >= end)
			break;
		ranges_.erase(range);

		const uint64_t range_start = range->address;
		const uint64_t range_end = range_start + range->size;
		const uint64_t cut_start = std::max(address, range_start);
		const uint64_t cut_end = std::min(end, range_end);
		co_await tables_.unmap(reservation, cut_start, cut_end - cut_start, unbound.stale);

		if (range_start < cut_start)
			add_range(range_start, cut_start - range_start, range->mapping);
		if (cut_end < range_end)
			add_range(cut_end, range_end - cut_end, range->mapping);
		unbound.ranges.push_back(range);
	}
}

Task<> LilVm::unbind_buffer(TableReservation &reservation, const void *buffer, Unbound &unbound) {
	for (auto range = ranges_.first(); range;) {
		// Nothing else changes the ranges, as the caller holds the mutex.
		auto next = RangeSet<Range>::next(range);
		if (range->mapping && range->mapping->buffer == buffer)
			co_await unbind_range(reservation, range->address, range->size, unbound);
		range = next;
	}
}

Task<bool> LilVm::release(Unbound &unbound) {
	const auto &stale = unbound.stale;
	bool invalidated = co_await gt_->invalidate_address_space(*this, id_, stale.start, stale.end);
	if (invalidated) {
		while (auto table = unbound.stale.tables.pop_front())
			co_await tables_.free(table);
	} else {
		gt_->leak_tables(unbound.stale.tables);
	}
	release_ranges(unbound.ranges, invalidated ? LIL_SUCCESS : LIL_GT_FAILED);
	co_return invalidated;
}

void LilVm::release_ranges(List<Range, &Range::hook> &ranges, LilError status) {
	while (auto range = ranges.pop_front()) {
		auto mapping = range->mapping;
		delete range;
		if (!mapping || --mapping->num_parts)
			continue;
		if (mapping->released.fn)
			finish(mapping->released, status);
		delete mapping;
	}
}

void LilVm::destroy(LilCallback done) {
	destroyed_ = done;
	spawn(destroy_tables());
}

// Linux: xe_vm_close()
Task<> LilVm::destroy_tables() {
	auto holder = co_await mutex_.lock();

	Unbound unbound;
	if (!gt_->is_failed()) {
		TableReservation none{gt_->page_tables()};
		co_await unbind_range(none, 0, size, unbound);
		unbound.stale.start = 0;
		unbound.stale.end = size;
		if (co_await release(unbound)) {
			co_await tables_.destroy();
			destroy_when_idle();
			co_return;
		}
	}

	// The GPU may still have entries of the address space, so that neither the ID nor the tables
	// can be used again.
	destroy_status_ = LIL_GT_FAILED;
	List<Range, &Range::hook> ranges;
	while (auto range = ranges_.first()) {
		ranges_.erase(range);
		ranges.push_back(range);
	}
	release_ranges(ranges, LIL_GT_FAILED);
	PageTableList tables;
	tables_.abandon(tables);
	gt_->leak_tables(tables);
	destroy_when_idle();
}

void LilVm::unlink() { gt_->remove_address_space(this, destroy_status_ == LIL_SUCCESS); }

void LilVm::retire() {
	auto callback = destroyed_;
	auto status = destroy_status_;
	free_work();
	delete this;
	callback.fn(callback.data, status);
}
