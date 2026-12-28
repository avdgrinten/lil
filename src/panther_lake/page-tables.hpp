#pragma once

#include <array>
#include <lil/intel.h>
#include <optional>
#include <span>
#include <stddef.h>
#include <stdint.h>

#include "src/list.hpp"
#include "src/task.hpp"

namespace ptl::gt {

struct PageAttributes {
	uint8_t pat_index = 0;
	bool writable = true;
	// Reads return zeros and writes have no effect; there is no memory behind the page.
	bool null = false;
};

struct PageTable {
	static constexpr size_t num_entries = 512;

	static void *operator new(size_t size) { return lil_malloc(size); }
	static void operator delete(void *table) { lil_free(table); }

	ListHook<PageTable> hook;
	uint64_t address = 0;
	// Uncached, so that only the copy below is read.
	uint64_t *mapping = nullptr;
	uint64_t entries[num_entries]{};
	// What entries are where nothing is mapped.
	uint64_t empty_entry = 0;
	size_t num_used = 0;
	// The tables that the entries refer to. Null at the lowest level.
	PageTable **children = nullptr;
};

using PageTableList = List<PageTable, &PageTable::hook>;

// What changes of page tables leave behind.
struct StaleEntries {
	// The part of the address space for which the GPU may remember old entries. If the entry for a
	// table or for a large page has changed, this includes all that it had mapped. Linux: xe_pt.c,
	// xe_pt_update_ops_rfence_interval()
	uint64_t start = ~uint64_t{0};
	uint64_t end = 0;
	// The tables that are not needed anymore. They must not be freed before the GPU has forgotten
	// the entries.
	PageTableList tables;
};

// The memory of page tables, which is reused but never given back. All address spaces share it. Can
// be used from anywhere.
class PageTablePool {
public:
	explicit PageTablePool(LilLock *lock) : lock_{lock} {}

	// Takes memory for more tables, which is zeroed and write-combined.
	LilError add(const LilMemory &memory);

	// Keeps that many tables for the caller, which has to take or to give back all of them; false
	// if there are not enough.
	bool reserve(size_t count);
	void cancel_reservation(size_t count);

	// Returns one of the reserved tables, all of whose entries are empty_entry of the table.
	PageTable *take();
	// Takes back a table whose entries are all empty.
	void put(PageTable *table);

	// How many tables are in use, without those that are only reserved.
	size_t num_used();

private:
	LilLock *const lock_;

	// Protected by the lock.
	PageTableList spare_;
	size_t num_tables_ = 0;
	size_t num_spare_ = 0;
	size_t num_reserved_ = 0;
};

// Some tables that a PageTablePool keeps for one operation.
class TableReservation {
public:
	static void *operator new(size_t size) { return lil_malloc(size); }
	static void operator delete(void *reservation) { lil_free(reservation); }

	explicit TableReservation(PageTablePool &pool) : pool_{pool} {}
	~TableReservation() { pool_.cancel_reservation(count_); }

	TableReservation(const TableReservation &) = delete;
	TableReservation &operator=(const TableReservation &) = delete;

	// False if there are not enough tables.
	bool add(size_t count);
	PageTable *take();
	// Takes the tables that another one has reserved.
	void take_over(TableReservation &other) { count_ += std::exchange(other.count_, 0); }

private:
	PageTablePool &pool_;
	size_t count_ = 0;
};

// The page tables of an address space. All addresses and sizes are multiples of the page size. No
// two calls may overlap. The GPU can use the tables all the time, but it may use old entries until
// its TLB is invalidated.
class PageTables {
public:
	static constexpr unsigned address_bits = 48;
	static constexpr unsigned num_levels = 5;
	static constexpr uint64_t page_size = 0x1000;
	static constexpr size_t table_size = PageTable::num_entries * sizeof(uint64_t);

	// How many tables map() or map_null() can take for that size. This includes those that unmap()
	// takes for the same range before.
	static size_t max_tables_for(uint64_t size, bool null);
	// How many tables unmap() can take: at each end of the range, a large page may have to become a
	// table, and one of the pages in that another one.
	static constexpr size_t max_tables_for_unmap = 4;
	// How many tables create() takes.
	static constexpr size_t tables_for_root(bool scratch_pages) { return scratch_pages ? 3 : 1; }

	// The executor is that of the tasks that change the tables.
	PageTables(tasks::Executor &executor, PageTablePool &pool) : executor_{executor}, pool_{pool} {}

	PageTables(const PageTables &) = delete;
	PageTables &operator=(const PageTables &) = delete;

	// Has to be called first, but not by a task. With scratch pages, everything that is not mapped
	// consists of null pages. The GPU remembers these, so that it does not see new mappings before
	// its TLB is invalidated.
	void create(TableReservation &reservation, bool scratch_pages);

	// What the root would be as an entry of another table.
	uint64_t root_entry() const;

	// Maps memory at address, where nothing is mapped yet.
	tasks::Task<>
	map(TableReservation &reservation,
	    uint64_t address,
	    std::span<const LilDmaRun> runs,
	    PageAttributes attributes);
	// Like map(), but with null pages. The attributes are those of null pages as well.
	tasks::Task<> map_null(TableReservation &reservation, uint64_t address, uint64_t size);

	// Adds the old entries to stale.
	tasks::Task<>
	unmap(TableReservation &reservation, uint64_t address, uint64_t size, StaleEntries &stale);

	// Gives a table back that the GPU does not access anymore, with all tables below it.
	tasks::Task<> free(PageTable *table);

	// Gives up all tables. The GPU must not use the address space anymore.
	tasks::Task<> destroy();
	// Moves the root and all other tables that nothing refers to into the list, instead of
	// destroy().
	void abandon(PageTableList &tables);

private:
	tasks::Task<> map_run(
	    TableReservation &reservation, uint64_t address, LilDmaRun run, PageAttributes attributes
	);
	// Clears the entries for the addresses from start to end in a table that maps those from base
	// on.
	tasks::Task<> clear(
	    TableReservation &reservation,
	    PageTable &table,
	    unsigned level,
	    uint64_t base,
	    uint64_t start,
	    uint64_t end,
	    StaleEntries &stale
	);
	// Replaces a large page by a table with smaller ones.
	void split(TableReservation &reservation, PageTable &table, unsigned level, size_t index);
	PageTable *take_table(TableReservation &reservation, unsigned level);
	// Returns a table with that empty entry.
	PageTable *take_empty(TableReservation &reservation, uint64_t empty_entry);

	// Lets other work run after many entries.
	tasks::Task<> pace();

	tasks::Executor &executor_;
	PageTablePool &pool_;
	PageTable *root_ = nullptr;
	// What empty entries are, by the level of the table.
	std::array<uint64_t, num_levels> empty_entries_{};
	// What empty entries of the upper levels refer to: tables that only have empty entries.
	PageTableList scratch_tables_;
	// How many entries have been written since other work could run.
	size_t written_ = 0;
};

} // namespace ptl::gt
