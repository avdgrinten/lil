#pragma once

#include <lil/intel.h>
#include <optional>
#include <stdint.h>

#include "src/list.hpp"
#include "src/panther_lake/engine-context.hpp"
#include "src/panther_lake/guc-channel.hpp"
#include "src/task.hpp"

namespace ptl::gt {

// The highest one is only for lil itself.
enum class QueuePriority : uint8_t { Low, Normal, Internal };

enum class BanReason : uint8_t {
	None,
	// By the user of lil.
	Requested,
	EngineReset,
	// The detail is the type of the error, or unknown_memory_error.
	MemoryError,
	TooLong,
	NoProgress,
};

// The GuC does not know what kind of memory error it was. Linux: abi/guc_actions_abi.h,
// XE_GUC_CAT_ERR_TYPE_INVALID
inline constexpr uint32_t unknown_memory_error = 0xDEAD'BEEF;

struct QueueOptions {
	regs::Engine engine = regs::Engine::Render;
	std::optional<ContextAddressSpace> address_space{};
	QueuePriority priority = QueuePriority::Normal;
	bool disable_state_cache_perf_fix = false;
	LilMemory memory{};
};

} // namespace ptl::gt

// A context that the GuC schedules, and its jobs.
//
// One task, control(), sends all messages about the queue except for the announcements of jobs, as
// several senders could overtake each other while they wait for room in the channel.
struct LilQueue final : tasks::Executor {
public:
	static void *operator new(size_t size) { return lil_malloc(size); }
	static void operator delete(void *queue) { lil_free(queue); }

	static LilError
	create(LilGt *gt, LilWq *wq, const ptl::gt::QueueOptions &options, LilQueue **queue);

	LilError submit(const ptl::gt::Job &job, LilCallback done);
	void ban() { ban(ptl::gt::BanReason::Requested, 0); }
	void destroy(LilCallback done);

	const ptl::gt::EngineContext &context() const { return context_; }
	// Whether the GuC has confirmed that it schedules the context.
	bool is_schedulable() const { return scheduled_ && !changing_scheduling_; }

	// Can be called from anywhere.
	bool is_banned();

	// Used by others, with the lock of the GT held.

	// Lets the queue be banned soon. With a job, only if that is still the first one that is not
	// done.
	void request_ban_locked(
	    ptl::gt::BanReason reason, uint32_t detail, std::optional<uint32_t> job = {}
	);
	bool is_banned_locked() const { return banned_; }
	// Only for queues in the list of active ones.
	uint32_t first_pending_job_locked() const { return first_pending_job_; }

	// Of the queues that exist, and of those of an engine that have pending jobs.
	ListHook<LilQueue> all_hook;
	ListHook<LilQueue> active_hook;

	// What the watchdog has seen last: the first pending job, for how long the engine had executed
	// the context then and when it saw the job for the first time, and how often in a row nothing
	// has changed.
	struct {
		uint32_t job = 0;
		uint64_t runtime = 0;
		uint64_t first_runtime = 0;
		unsigned num_stalls = 0;
		// Whether nothing has changed this time.
		bool stalled = false;
	} watched;

private:
	struct PendingJob : tasks::Completion {
		using Completion::Completion;

		uint32_t number = 0;
	};

	struct BanRequest {
		ptl::gt::BanReason reason = ptl::gt::BanReason::None;
		uint32_t detail = 0;
		std::optional<uint32_t> job;
	};

	LilQueue(
	    LilGt *gt,
	    uint16_t id,
	    GpuAddr address,
	    size_t image_size,
	    const ptl::gt::QueueOptions &options
	);
	~LilQueue() = default;

	void process() override;
	void unlink() override;
	void retire() override;

	// From the registration until the queue is destroyed.
	tasks::Task<> control();
	// Makes the context known to the GuC; false if that fails.
	tasks::Task<bool> start();
	// Lets the GuC schedule the context or not.
	tasks::Task<bool> set_scheduling(bool enable);
	// Takes the context away from the engine, whatever that executes, and aborts all jobs.
	tasks::Task<> abort_jobs();
	// Makes the GuC forget the context, so that nothing accesses its memory anymore.
	tasks::Task<bool> stop();

	void ban(ptl::gt::BanReason reason, uint32_t detail);
	void log_ban(ptl::gt::BanReason reason, uint32_t detail);
	// Tells the GuC that there are new jobs.
	void announce();
	void withdraw_announcement();

	void finish_completed_jobs();
	void finish_all_jobs(LilError status);
	// Tells others what the first and the last pending job are.
	void publish_jobs();

	void log_state();

	LilGt *const gt_;
	const uint16_t id_;
	const GpuAddr address_;
	ptl::gt::EngineContext context_;
	const ptl::gt::QueuePriority priority_;

	List<tasks::Completion, &tasks::Completion::hook> pending_;
	size_t num_pending_ = 0;
	// Jobs that the ring did not get, as the queue is banned or the GT has failed.
	List<tasks::Completion, &tasks::Completion::hook> rejected_;

	// Wakes up control().
	tasks::Waiter changed_;
	// Whether the GuC schedules the context, which it does after set_scheduling().
	bool scheduled_ = false;
	bool changing_scheduling_ = false;
	// Whether there are jobs that the GuC may not know about.
	bool unannounced_ = false;
	// Whether control() has to abort the jobs, or has done so.
	bool aborting_ = false;
	bool jobs_aborted_ = false;
	bool failure_handled_ = false;
	bool destroying_ = false;
	LilCallback destroyed_{};
	LilError destroy_status_ = LIL_SUCCESS;

	// Protected by the lock of the GT.
	uint32_t announcement_dwords_[2];
	ptl::gt::GucChannel::Message announcement_;
	BanRequest ban_request_;
	bool banned_ = false;
	uint32_t first_pending_job_ = 0;
};
