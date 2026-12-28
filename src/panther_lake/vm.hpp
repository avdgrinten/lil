#pragma once

#include <lil/intel.h>
#include <optional>
#include <stdint.h>

#include "src/list.hpp"
#include "src/panther_lake/engine-context.hpp"
#include "src/panther_lake/page-tables.hpp"
#include "src/panther_lake/ranges.hpp"
#include "src/task.hpp"

// An address space, with the buffers that are bound to it.
struct LilVm final : tasks::Executor {
public:
	static constexpr uint64_t size = uint64_t{1} << ptl::gt::PageTables::address_bits;

	static void *operator new(size_t size) { return lil_malloc(size); }
	static void operator delete(void *vm) { lil_free(vm); }

	static LilError create(LilGt *gt, LilWq *wq, bool scratch_pages, LilVm **vm);

	static size_t tables_for(const LilBindOp *ops, size_t count);

	LilError bind(const LilBindOp *ops, size_t count, LilCallback done);
	// Like bind(), but with tables that the caller has reserved, so that this cannot fail for lack
	// of them.
	void bind_reserved(
	    const LilBindOp *ops, size_t count, ptl::gt::TableReservation &reservation, LilCallback done
	);
	void destroy(LilCallback done);

	uint32_t id() const { return id_; }
	// None of this changes.
	ptl::gt::ContextAddressSpace for_context() const {
		return {
		    .root = tables_.root_entry(),
		    .id = id_,
		    .invalidate_before_jobs = has_scratch_pages_,
		};
	}

	// In the list of all address spaces of the GT.
	ListHook<LilVm> all_hook;

private:
	struct FromPool {
		static void *operator new(size_t size) { return lil_malloc(size); }
		static void operator delete(void *object) { lil_free(object); }
	};

	// Memory of a buffer that one operation has mapped. Parts of it may be unmapped or replaced.
	struct Mapping : FromPool {
		const void *buffer = nullptr;
		LilCallback released{};
		size_t num_parts = 0;
	};

	struct Range : FromPool, ptl::gt::RangeNode<Range> {
		uint64_t address = 0;
		uint64_t size = 0;
		// Null for null pages.
		Mapping *mapping = nullptr;
		ListHook<Range> hook;
	};

	// What is not bound anymore. The GPU may use it until its TLB is invalidated.
	struct Unbound {
		ptl::gt::StaleEntries stale;
		List<Range, &Range::hook> ranges;
	};

	struct Request : FromPool {
		Request(ptl::gt::PageTablePool &pool) : reservation{pool} {}

		const LilBindOp *ops = nullptr;
		size_t count = 0;
		LilCallback done{};
		ptl::gt::TableReservation reservation;
	};

	LilVm(LilGt *gt, uint32_t id, bool scratch_pages);
	~LilVm() = default;

	static bool is_valid(const LilBindOp &op);

	void unlink() override;
	void retire() override;

	tasks::Task<> execute(Request *request);
	tasks::Task<> destroy_tables();

	tasks::Task<>
	apply(const LilBindOp &op, ptl::gt::TableReservation &reservation, Unbound &unbound);
	void add_range(uint64_t address, uint64_t size, Mapping *mapping);
	tasks::Task<> unbind_range(
	    ptl::gt::TableReservation &reservation, uint64_t address, uint64_t size, Unbound &unbound
	);
	tasks::Task<>
	unbind_buffer(ptl::gt::TableReservation &reservation, const void *buffer, Unbound &unbound);
	// Invalidates the TLB for the range and gives back what the GPU does not use anymore; false if
	// that fails.
	tasks::Task<bool> release(Unbound &unbound);
	void release_ranges(List<Range, &Range::hook> &ranges, LilError status);

	LilGt *const gt_;
	const uint32_t id_;
	const bool has_scratch_pages_;
	ptl::gt::PageTables tables_;

	// Held during an operation, until old entries are not used anymore.
	tasks::Mutex mutex_{*this};
	ptl::gt::RangeSet<Range> ranges_;

	LilCallback destroyed_{};
	LilError destroy_status_ = LIL_SUCCESS;
};
