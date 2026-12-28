#include <lil/imports.h>

#include "src/gpu.hpp"
#include "src/panther_lake/gt-object.hpp"
#include "src/panther_lake/ptl.hpp"

// Bans queues whose jobs do not get done. This compares the queues of an engine with each other, so
// it belongs to the GT. It is the one part that looks at the state of other objects.
//
// Linux v7.3: drivers/gpu/drm/xe/xe_guc_submit.c, check_timeout()

using namespace ptl::gt;
using regs::Engine;
using tasks::Guard;
using tasks::Task;

namespace {

using Queues = List<LilQueue, &LilQueue::active_hook>;

// For how long the engine may execute a job. Linux: xe_hw_engine.c, hw_engine_init_early()
constexpr uint64_t job_timeout_seconds = 5;
constexpr uint64_t watch_interval = 1'000'000'000;
// How often in a row nothing may happen.
constexpr unsigned max_stalls = 5;

} // namespace

Task<> LilGt::watch_queues() {
	while (!is_failed()) {
		if (!has_active_queues()) {
			co_await wait(watchdog_);
			continue;
		}
		co_await sleep_for(watch_interval);
		for (auto engine : regs::all<Engine, generation>)
			co_await check_queues(engine);
	}
}

bool LilGt::has_active_queues() {
	Guard guard{lock()};
	for (const auto &queues : active_queues_) {
		if (!queues.empty())
			return true;
	}
	return false;
}

bool LilGt::needs_clock(Engine engine) {
	Guard guard{lock()};
	const auto &queues = active_queues_[std::to_underlying(engine)];
	for (auto queue = queues.front(); queue; queue = Queues::next(queue)) {
		if (!queue->is_banned_locked() && !queue->context().saved_runtime())
			return true;
	}
	return false;
}

Task<> LilGt::check_queues(Engine engine) {
	if (!needs_clock(engine)) {
		check_queues(engine, false);
		co_return;
	}

	auto holder = co_await wake_mutex_.lock();
	bool awake = co_await set_awake(true);
	if (awake)
		num_wake_failures_ = 0;
	else if (++num_wake_failures_ >= max_stalls)
		fail("the GT does not wake up");
	check_queues(engine, awake);
	co_await set_awake(false);
}

// A context that does not run may have to wait for others, so it only counts as stuck if nothing
// else runs on its engine either.
void LilGt::check_queues(Engine engine, bool awake) {
	const int64_t timeout = job_timeout_seconds * gpu_->gt.timestamp_khz * 1000;

	Guard guard{lock()};
	const auto &queues = active_queues_[std::to_underlying(engine)];
	bool progress = false;

	auto runtime_of = [&](const EngineContext &context) -> std::optional<uint64_t> {
		if (auto runtime = context.saved_runtime())
			return runtime;
		if (!awake)
			return std::nullopt;
		LilEngineClocks clocks;
		read_engine_clocks(gpu_, engine, clocks);
		// The engine may have switched to another context before its clock was read.
		if (auto runtime = context.saved_runtime())
			return runtime;
		return clocks.context_runtime;
	};

	for (auto queue = queues.front(); queue; queue = Queues::next(queue)) {
		const auto &context = queue->context();
		auto &watched = queue->watched;
		watched.stalled = false;
		if (queue->is_banned_locked()) {
			progress = true;
			continue;
		}
		auto runtime = runtime_of(context);
		if (!runtime) {
			// It has been switched to only now, or the GT does not wake up.
			progress = true;
			continue;
		}
		// Neither a lost interrupt nor what happened meanwhile is a reason to ban the queue.
		const auto job = queue->first_pending_job_locked();
		if (context.is_done(job)) {
			queue->schedule();
			progress = true;
			continue;
		}

		if (job != watched.job)
			watched.first_runtime = *runtime;
		if (job != watched.job || *runtime != watched.runtime) {
			watched.job = job;
			watched.runtime = *runtime;
			watched.num_stalls = 0;
			progress = true;
		} else {
			watched.num_stalls++;
			watched.stalled = true;
		}

		// A context may also hang before its job starts. The result is negative if the job has
		// started after the runtime was read.
		auto start = context.has_started(job) ? context.runtime_at_start()
		                                      : static_cast<uint32_t>(watched.first_runtime);
		if (static_cast<int32_t>(static_cast<uint32_t>(*runtime) - start) >= timeout) {
			queue->request_ban_locked(BanReason::TooLong, 0, job);
			watched.stalled = false;
			progress = true;
		}
	}

	// Those that wait for their turn are the least likely ones to be the reason.
	for (bool started : {true, false}) {
		for (auto queue = queues.front(); queue; queue = Queues::next(queue)) {
			auto &watched = queue->watched;
			if (!watched.stalled || queue->context().has_started(watched.job) != started)
				continue;
			watched.stalled = false;
			if (progress) {
				watched.num_stalls = 0;
			} else if (watched.num_stalls >= max_stalls) {
				queue->request_ban_locked(BanReason::NoProgress, 0, watched.job);
				progress = true;
			}
		}
	}
}
