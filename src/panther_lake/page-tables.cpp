#include <algorithm>
#include <atomic>
#include <lil/imports.h>

#include "src/panther_lake/page-tables.hpp"

// Linux v7.3: drivers/gpu/drm/xe/xe_pt.c for the tables, and xe_vm.c for their entries

using tasks::Task;

namespace {

using ptl::gt::PageAttributes;
using ptl::gt::PageTable;
using ptl::gt::PageTables;

// Tables of the lowest level, 0, have entries for pages of 4 KiB. Linux: xe_pci.c, ptl_desc,
// vm_max_level
constexpr unsigned root_level = PageTables::num_levels - 1;
// Entries up to this level can refer to pages instead of tables. Linux: xe_pt.c, MAX_HUGEPTE_LEVEL
constexpr unsigned max_page_level = 2;

// Bits of the entries. Linux: regs/xe_gtt_defs.h
constexpr uint64_t present = 1u << 0;
constexpr uint64_t writable = 1u << 1;
constexpr uint64_t pat_bit0 = 1u << 3;
constexpr uint64_t pat_bit1 = 1u << 4;
constexpr uint64_t pat_bit2 = 1u << 7;
// Entries for large pages have these at bit 7 and at bit 12.
constexpr uint64_t large_page = 1u << 7;
constexpr uint64_t large_pat_bit2 = 1u << 12;
constexpr uint64_t null_page = 1u << 9;
// Without this, atomic operations fault.
constexpr uint64_t atomics_enabled = 1u << 10;
constexpr uint64_t pat_bit4 = uint64_t{1} << 61;
constexpr uint64_t pat_bit3 = uint64_t{1} << 62;

// The GPU does not snoop when it reads tables, so they are uncached for it and for the CPU. Linux:
// xe_vm.c, pde_pat_index()
constexpr uint64_t table_entry_flags = present | writable | pat_bit0 | pat_bit1;

// Linux: xe_pt.c, __xe_pt_empty_pte(), with XE_CACHE_WB
constexpr PageAttributes scratch_attributes{.pat_index = 2, .writable = true, .null = true};

// After how many entries other work can run.
constexpr size_t max_burst = 0x4000;

constexpr unsigned shift_of(unsigned level) { return 12 + 9 * level; }
// The size of what an entry maps.
constexpr uint64_t size_of(unsigned level) { return uint64_t{1} << shift_of(level); }

constexpr size_t index_of(uint64_t address, unsigned level) {
	return (address >> shift_of(level)) % PageTable::num_entries;
}

// Linux: xe_vm.c, xelp_pte_encode_vma(), and xe_pt.c, xe_atomic_for_system()
uint64_t page_entry(uint64_t address, unsigned level, PageAttributes attributes) {
	auto flag = [](bool set, uint64_t bit) { return set ? bit : 0; };
	auto pat = attributes.pat_index;
	return address | present | flag(attributes.writable, writable) | flag(pat & 1, pat_bit0)
	       | flag(pat & 2, pat_bit1) | flag(pat & 4, level ? large_pat_bit2 : pat_bit2)
	       | flag(pat & 8, pat_bit3) | flag(pat & 16, pat_bit4) | flag(level, large_page)
	       | (attributes.null ? null_page : atomics_enabled);
}

// Returns the entry for the first of the pages of the next lower level that a large page consists
// of.
uint64_t smaller_entry(uint64_t entry, unsigned level) {
	lil_assert(level);
	if (level > 1)
		return entry;
	auto smaller = entry & ~(large_page | large_pat_bit2);
	return entry & large_pat_bit2 ? smaller | pat_bit2 : smaller;
}

// Makes sure that the GPU sees earlier writes to tables no later than what follows.
void flush_writes() { asm volatile("sfence" : : : "memory"); }

void set_entry(PageTable &table, size_t index, uint64_t entry) {
	table.num_used += (entry != table.empty_entry) - (table.entries[index] != table.empty_entry);
	table.entries[index] = entry;
	std::atomic_ref{table.mapping[index]}.store(entry, std::memory_order_relaxed);
}

void set_child(PageTable &table, size_t index, PageTable *child) {
	flush_writes();
	set_entry(table, index, child->address | table_entry_flags);
	table.children[index] = child;
}

} // namespace

namespace ptl::gt {

LilError PageTablePool::add(const LilMemory &memory) {
	PageTableList tables;
	size_t count = 0;
	size_t offset = 0;
	for (size_t i = 0; i < memory.num_runs; i++) {
		const auto &run = memory.runs[i];
		if ((run.address | run.size) % PageTables::table_size)
			return LIL_NO_RESOURCES;
	}
	for (size_t i = 0; i < memory.num_runs; i++) {
		const auto &run = memory.runs[i];
		for (uint64_t o = 0; o < run.size; o += PageTables::table_size) {
			auto table = new PageTable{};
			table->address = run.address + o;
			table->mapping =
			    reinterpret_cast<uint64_t *>(static_cast<uint8_t *>(memory.cpu) + offset);
			tables.push_back(table);
			offset += PageTables::table_size;
			count++;
		}
	}

	tasks::Guard guard{lock_};
	spare_.splice(tables);
	num_tables_ += count;
	num_spare_ += count;
	return LIL_SUCCESS;
}

bool PageTablePool::reserve(size_t count) {
	tasks::Guard guard{lock_};
	if (count > num_spare_ - num_reserved_)
		return false;
	num_reserved_ += count;
	return true;
}

void PageTablePool::cancel_reservation(size_t count) {
	tasks::Guard guard{lock_};
	num_reserved_ -= count;
}

PageTable *PageTablePool::take() {
	tasks::Guard guard{lock_};
	num_reserved_--;
	num_spare_--;
	return spare_.pop_front();
}

void PageTablePool::put(PageTable *table) {
	tasks::Guard guard{lock_};
	// Tables that were used last are the most likely ones to be in the CPU's caches.
	spare_.push_front(table);
	num_spare_++;
}

size_t PageTablePool::num_used() {
	tasks::Guard guard{lock_};
	return num_tables_ - num_spare_;
}

bool TableReservation::add(size_t count) {
	if (!pool_.reserve(count))
		return false;
	count_ += count;
	return true;
}

PageTable *TableReservation::take() {
	lil_assert(count_);
	count_--;
	return pool_.take();
}

size_t PageTables::max_tables_for(uint64_t size, bool null) {
	size_t count = 0;
	for (unsigned level = 0; level < root_level; level++) {
		// Null pages are as large as possible, except at both ends.
		bool only_at_ends = null && level < max_page_level;
		count += 2 + (only_at_ends ? 0 : size / size_of(level + 1));
	}
	return count;
}

// Linux: xe_vm.c, xe_vm_create_scratch()
void PageTables::create(TableReservation &reservation, bool scratch_pages) {
	if (scratch_pages) {
		for (unsigned level = 0; level < num_levels; level++) {
			if (level <= max_page_level) {
				empty_entries_[level] = page_entry(0, level, scratch_attributes);
				continue;
			}
			auto table = take_empty(reservation, empty_entries_[level - 1]);
			empty_entries_[level] = table->address | table_entry_flags;
			scratch_tables_.push_back(table);
		}
	}
	root_ = take_table(reservation, root_level);
	flush_writes();
}

uint64_t PageTables::root_entry() const { return root_->address | table_entry_flags; }

PageTable *PageTables::take_empty(TableReservation &reservation, uint64_t empty_entry) {
	auto table = reservation.take();
	if (table->empty_entry != empty_entry) {
		for (size_t i = 0; i < PageTable::num_entries; i++)
			set_entry(*table, i, empty_entry);
		table->empty_entry = empty_entry;
		table->num_used = 0;
		written_ += PageTable::num_entries;
	}
	return table;
}

PageTable *PageTables::take_table(TableReservation &reservation, unsigned level) {
	auto table = take_empty(reservation, empty_entries_[level]);
	if (level) {
		constexpr size_t size = PageTable::num_entries * sizeof(PageTable *);
		table->children = static_cast<PageTable **>(lil_malloc(size));
		memset(table->children, 0, size);
	}
	return table;
}

Task<> PageTables::pace() {
	if (written_ < max_burst)
		co_return;
	written_ = 0;
	co_await executor_.yield();
}

Task<> PageTables::free(PageTable *table) {
	if (table->children) {
		for (size_t i = 0; i < PageTable::num_entries; i++) {
			if (table->children[i])
				co_await free(table->children[i]);
		}
		lil_free(table->children);
		table->children = nullptr;
	}
	written_ += table->num_used;
	for (size_t i = 0; table->num_used; i++) {
		if (table->entries[i] != table->empty_entry)
			set_entry(*table, i, table->empty_entry);
	}
	pool_.put(table);
	co_await pace();
}

Task<> PageTables::map(
    TableReservation &reservation,
    uint64_t address,
    std::span<const LilDmaRun> runs,
    PageAttributes attributes
) {
	lil_assert(!attributes.null);
	for (const auto &run : runs) {
		co_await map_run(reservation, address, run, attributes);
		address += run.size;
	}
	flush_writes();
}

Task<> PageTables::map_null(TableReservation &reservation, uint64_t address, uint64_t size) {
	co_await map_run(
	    reservation,
	    address,
	    {.address = 0, .size = size},
	    {.pat_index = 0, .writable = true, .null = true}
	);
	flush_writes();
}

Task<> PageTables::map_run(
    TableReservation &reservation, uint64_t address, LilDmaRun run, PageAttributes attributes
) {
	lil_assert(!((address | run.address | run.size) % page_size));
	lil_assert(address + run.size <= uint64_t{1} << address_bits);

	while (run.size) {
		// Null pages have no address that would have to be aligned.
		auto alignment = attributes.null ? address : address | run.address;
		unsigned page_level = max_page_level;
		while (page_level && (alignment % size_of(page_level) || run.size < size_of(page_level)))
			page_level--;

		auto table = root_;
		for (unsigned level = root_level; level > page_level; level--) {
			auto index = index_of(address, level);
			if (!table->children[index]) {
				lil_assert(table->entries[index] == table->empty_entry);
				set_child(*table, index, take_table(reservation, level - 1));
			}
			table = table->children[index];
		}

		// The following pages often belong to the same table.
		auto index = index_of(address, page_level);
		auto size = size_of(page_level);
		const auto first = index;
		do {
			lil_assert(table->entries[index] == table->empty_entry);
			set_entry(
			    *table, index, page_entry(attributes.null ? 0 : run.address, page_level, attributes)
			);
			address += size;
			run.address += size;
			run.size -= size;
			index++;
		} while (index < PageTable::num_entries && run.size >= size && page_level == 0);
		written_ += index - first;
		co_await pace();
	}
}

Task<> PageTables::unmap(
    TableReservation &reservation, uint64_t address, uint64_t size, StaleEntries &stale
) {
	lil_assert(!((address | size) % page_size));
	lil_assert(address + size <= uint64_t{1} << address_bits);

	co_await clear(reservation, *root_, root_level, 0, address, address + size, stale);
	flush_writes();
}

Task<> PageTables::clear(
    TableReservation &reservation,
    PageTable &table,
    unsigned level,
    uint64_t base,
    uint64_t start,
    uint64_t end,
    StaleEntries &stale
) {
	const auto size = size_of(level);
	for (size_t index = (start - base) / size; base + index * size < end; index++) {
		if (table.entries[index] == table.empty_entry)
			continue;

		const auto entry_start = base + index * size;
		const auto entry_end = entry_start + size;
		auto add_stale = [&] {
			stale.start = std::min(stale.start, entry_start);
			stale.end = std::max(stale.end, entry_end);
		};
		if (start > entry_start || end < entry_end) {
			if (!table.children[index]) {
				split(reservation, table, level, index);
				add_stale();
			}
			auto &child = *table.children[index];
			co_await clear(
			    reservation,
			    child,
			    level - 1,
			    entry_start,
			    std::max(start, entry_start),
			    std::min(end, entry_end),
			    stale
			);
			if (child.num_used)
				continue;
		}

		set_entry(table, index, table.empty_entry);
		add_stale();
		if (level && table.children[index])
			stale.tables.push_back(std::exchange(table.children[index], nullptr));
		written_++;
	}
	co_await pace();
}

// The GPU may use the page meanwhile, which is fine, as both variants map the same memory. Linux
// has to wait until the address space is idle, as it unmaps the page first.
void
PageTables::split(TableReservation &reservation, PageTable &table, unsigned level, size_t index) {
	auto child = take_table(reservation, level - 1);
	const auto entry = smaller_entry(table.entries[index], level);
	const auto size = entry & null_page ? 0 : size_of(level - 1);
	for (size_t i = 0; i < PageTable::num_entries; i++)
		set_entry(*child, i, entry + i * size);
	set_child(table, index, child);
	written_ += PageTable::num_entries;
}

Task<> PageTables::destroy() {
	co_await free(std::exchange(root_, nullptr));
	while (auto table = scratch_tables_.pop_front())
		co_await free(table);
}

void PageTables::abandon(PageTableList &tables) {
	tables.push_back(std::exchange(root_, nullptr));
	tables.splice(scratch_tables_);
}

} // namespace ptl::gt
