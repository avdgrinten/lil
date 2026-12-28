#include <lil/imports.h>
#include <utility>

#include "src/panther_lake/exec-queue.hpp"
#include "src/panther_lake/gt-object.hpp"

// Linux v7.3: drivers/gpu/drm/xe/xe_guc_submit.c

using namespace ptl::gt;
using regs::Engine;
using tasks::Guard;
using tasks::Task;

namespace {

// Linux: abi/guc_actions_abi.h, enum xe_guc_action
enum class Action : uint32_t {
	Schedule = 0x1000,
	SetScheduling = 0x1001,
	SetSchedulingDone = 0x1002,
	UpdatePolicies = 0x100B,
	RegisterContext = 0x4502,
	DeregisterContext = 0x4503,
	DeregisterContextDone = 0x4600,
};

// Linux: abi/guc_scheduler_abi.h
constexpr uint32_t registered_by_driver = 1u << 0;
constexpr uint32_t class_of(Engine engine) { return engine == Engine::Render ? 0 : 3; }
// The engine of the class, as write_ads() numbers them for the GuC.
constexpr uint32_t instance_mask(Engine engine) {
	return engine == Engine::Copy8 ? 1u << 1 : 1u << 0;
}
// Linux: xe_guc_submit.c, xe_exec_queue_prio_to_guc[]
constexpr uint32_t guc_priority(QueuePriority priority) {
	switch (priority) {
		case QueuePriority::Low:
			return 3;
		case QueuePriority::Normal:
			return 2;
		case QueuePriority::Internal:
			return 0;
	}
	std::unreachable();
}

// Linux: abi/guc_klvs_abi.h, GUC_CONTEXT_POLICIES_KLV_ID_*
enum class Policy : uint32_t {
	Timeslice = 0x2001,
	PreemptionTimeout = 0x2002,
	Priority = 0x2003,
	Frequency = 0x2005,
};

// The upper half of the dword before the value of a policy; the lower one is its size in dwords.
constexpr uint32_t policy_key(Policy policy) { return std::to_underlying(policy) << 16 | 1; }

// Linux: xe_hw_engine.c, hw_engine_init_early(), and Kconfig.profile
constexpr uint32_t timeslice_us = 1'000;
constexpr uint32_t preemption_timeout_us = 640'000;
// Linux: xe_guc_submit.c, set_min_preemption_timeout()
constexpr uint32_t min_preemption_timeout_us = 1;

} // namespace

LilQueue::LilQueue(
    LilGt *gt, uint16_t id, GpuAddr address, size_t image_size, const QueueOptions &options
)
: Executor{gt->lock()},
  gt_{gt},
  id_{id},
  address_{address},
  context_{
      options.engine,
      {static_cast<uint8_t *>(options.memory.cpu), EngineContext::memory_size(image_size)},
      address,
      image_size,
      gt->default_context(options.engine),
      options.address_space,
      options.disable_state_cache_perf_fix
  },
  priority_{options.priority},
  announcement_dwords_{std::to_underlying(Action::Schedule), id},
  announcement_{.dwords = announcement_dwords_} {}

LilError LilQueue::create(LilGt *gt, LilWq *wq, const QueueOptions &options, LilQueue **result) {
	if (gt->is_failed())
		return LIL_GT_FAILED;

	const size_t image_size = ptl::guc::context_size(options.engine);
	const size_t size = EngineContext::memory_size(image_size);
	auto id = gt->add_queue_id();
	if (!id)
		return LIL_NO_RESOURCES;
	auto address = gt->map_context(options.memory, size);
	auto queue = address
	                 ? new LilQueue{gt, static_cast<uint16_t>(*id), *address, image_size, options}
	                 : nullptr;
	if (!queue || !queue->init(wq)) {
		if (address) {
			gt->unmap_context(*address, size);
			gt->free_gtt_address(*address, size);
		}
		delete queue;
		gt->free_queue_id(*id);
		return LIL_NO_RESOURCES;
	}

	gt->set_queue(queue, *id);
	queue->spawn(queue->control());
	*result = queue;
	return LIL_SUCCESS;
}

// ---- jobs

// Linux: submit_exec_queue()
LilError LilQueue::submit(const Job &job, LilCallback done) {
	bool rejected;
	{
		Guard guard{lock()};
		rejected = banned_ || gt_->is_failed_locked();
	}
	if (rejected) {
		// The callbacks of earlier jobs come first.
		rejected_.push_back(new tasks::Completion{done});
		schedule();
		return LIL_SUCCESS;
	}
	if (num_pending_ >= EngineContext::max_pending_jobs)
		return LIL_BUSY;

	auto pending = new PendingJob{done};
	pending->number = context_.emit_job(job);
	pending_.push_back(pending);
	num_pending_++;
	publish_jobs();
	// The GuC may still have to handle an earlier announcement, with which the engine gets to this
	// job already. The interrupt only finds queues that are active.
	context_.publish_jobs();

	// The first job also gets the context scheduled. While the GuC changes that, the engine may
	// have read the end of the ring already, so that these jobs are announced afterwards.
	if (is_schedulable()) {
		announce();
	} else {
		unannounced_ = true;
		wake(changed_);
	}
	return LIL_SUCCESS;
}

void LilQueue::announce() {
	Guard guard{lock()};
	// If the message still waits, it covers this job as well.
	gt_->channel().post_locked(announcement_);
}

void LilQueue::withdraw_announcement() {
	Guard guard{lock()};
	gt_->channel().withdraw_locked(announcement_);
}

void LilQueue::publish_jobs() {
	Guard guard{lock()};
	auto first = static_cast<PendingJob *>(pending_.front());
	if (first)
		first_pending_job_ = first->number;
	gt_->set_queue_active_locked(this, context_.engine(), first != nullptr);
}

void LilQueue::finish_completed_jobs() {
	bool changed = false;
	while (auto job = static_cast<PendingJob *>(pending_.front())) {
		if (!context_.is_done(job->number))
			break;
		pending_.erase(job);
		num_pending_--;
		finish(job, LIL_SUCCESS);
		changed = true;
	}
	if (changed)
		publish_jobs();
}

void LilQueue::finish_all_jobs(LilError status) {
	while (auto job = pending_.pop_front())
		finish(job, status);
	num_pending_ = 0;
	publish_jobs();
}

void LilQueue::process() {
	finish_completed_jobs();

	BanRequest request;
	bool failed;
	{
		Guard guard{lock()};
		request = std::exchange(ban_request_, {});
		failed = gt_->is_failed_locked();
	}
	// The next job has done nothing wrong if the one that was meant is done.
	auto first = static_cast<PendingJob *>(pending_.front());
	const bool applies = request.reason != BanReason::None
	                     && (!request.job || (first && first->number == *request.job));
	if (failed) {
		if (!std::exchange(failure_handled_, true)) {
			// This may be why the GT has failed.
			if (applies)
				log_ban(request.reason, request.detail);
			log_state();
			finish_all_jobs(LIL_GT_FAILED);
			wake(changed_);
		}
	} else if (applies) {
		ban(request.reason, request.detail);
	}

	if (pending_.empty()) {
		while (auto job = rejected_.pop_front())
			finish(job, failed ? LIL_GT_FAILED : LIL_BANNED);
	}
	if (destroying_ && pending_.empty())
		wake(changed_);
}

// ---- bans

void LilQueue::request_ban_locked(BanReason reason, uint32_t detail, std::optional<uint32_t> job) {
	if (banned_)
		return;
	// A request without a condition counts more than one with it.
	if (ban_request_.reason != BanReason::None && !ban_request_.job)
		return;
	ban_request_ = {.reason = reason, .detail = detail, .job = job};
	// Without a condition, others can rely on the ban right away.
	banned_ = !job;
	schedule();
}

bool LilQueue::is_banned() {
	Guard guard{lock()};
	return banned_;
}

void LilQueue::ban(BanReason reason, uint32_t detail) {
	{
		Guard guard{lock()};
		banned_ = true;
	}
	if (std::exchange(aborting_, true))
		return;
	if (reason != BanReason::Requested) {
		log_ban(reason, detail);
		log_state();
	}
	wake(changed_);
}

void LilQueue::log_ban(BanReason reason, uint32_t detail) {
	const char *description = nullptr;
	switch (reason) {
		case BanReason::None:
		case BanReason::Requested:
			return;
		case BanReason::EngineReset:
			description = "the GuC has reset its engine because of it";
			break;
		case BanReason::MemoryError:
			description = "it has accessed an address that is not mapped";
			break;
		case BanReason::TooLong:
			description = "its job runs for too long";
			break;
		case BanReason::NoProgress:
			description = "neither its job nor any other one makes progress";
			break;
	}
	if (reason == BanReason::MemoryError && detail != unknown_memory_error)
		lil_log(
		    ERROR, "gt: queue %u is banned, as %s (error type %#x)\n", id_, description, detail
		);
	else
		lil_log(ERROR, "gt: queue %u is banned, as %s\n", id_, description);
}

// Linux: guc_exec_queue_timedout_job()
Task<> LilQueue::abort_jobs() {
	// The GuC does not know the context anymore by the time that a message which waits is written.
	withdraw_announcement();
	unannounced_ = false;

	if (scheduled_) {
		// The GuC resets the engine if the context does not let go of it.
		const uint32_t policy[] = {
		    std::to_underlying(Action::UpdatePolicies),
		    id_,
		    policy_key(Policy::PreemptionTimeout),
		    min_preemption_timeout_us,
		};
		// If this fails, so has the GT, and process() finishes the jobs.
		if (!co_await gt_->channel().send(*this, policy) || !co_await set_scheduling(false))
			co_return;
	}
	finish_completed_jobs();
	finish_all_jobs(LIL_BANNED);
	jobs_aborted_ = true;
	// For the jobs that were rejected.
	schedule();
}

// ---- from the registration until the end

Task<> LilQueue::control() {
	bool working = co_await start();
	while (working && !gt_->is_failed()) {
		if (aborting_ && !jobs_aborted_) {
			co_await abort_jobs();
		} else if (unannounced_ && !is_banned()) {
			unannounced_ = false;
			if (scheduled_)
				announce();
			else
				co_await set_scheduling(true);
		} else if (destroying_ && !pending_.empty()) {
			ban(BanReason::Requested, 0);
		} else if (destroying_ && rejected_.empty()) {
			working = co_await stop();
			break;
		} else {
			co_await wait(changed_);
		}
	}

	if (!working || gt_->is_failed()) {
		// The engine may still access the memory of the context, whose addresses are not used
		// again.
		destroy_status_ = LIL_GT_FAILED;
		while (!destroying_ || !pending_.empty() || !rejected_.empty())
			co_await wait(changed_);
	}
	destroy_when_idle();
}

// Linux: register_exec_queue() and init_policies()
Task<bool> LilQueue::start() {
	// Without this, the GuC and the engine may use old entries of the GTT.
	if (!co_await gt_->invalidate_gtt(*this))
		co_return false;

	const auto descriptor = context_.descriptor();
	const uint32_t registration[] = {
	    std::to_underlying(Action::RegisterContext),
	    registered_by_driver,
	    id_,
	    class_of(context_.engine()),
	    instance_mask(context_.engine()),
	    // The queue of work items, which only contexts of several engines have.
	    0,
	    0,
	    0,
	    0,
	    0,
	    static_cast<uint32_t>(descriptor),
	    static_cast<uint32_t>(descriptor >> 32),
	};
	const uint32_t policies[] = {
	    std::to_underlying(Action::UpdatePolicies),
	    id_,
	    policy_key(Policy::Priority),
	    guc_priority(priority_),
	    policy_key(Policy::Timeslice),
	    timeslice_us,
	    policy_key(Policy::PreemptionTimeout),
	    preemption_timeout_us,
	    policy_key(Policy::Frequency),
	    0,
	};
	auto &channel = gt_->channel();
	co_return co_await channel.send(*this, registration) && co_await channel.send(*this, policies);
}

Task<bool> LilQueue::set_scheduling(bool enable) {
	scheduled_ = enable;
	changing_scheduling_ = true;
	const uint32_t message[] = {std::to_underlying(Action::SetScheduling), id_, enable};
	const uint32_t event[] = {std::to_underlying(Action::SetSchedulingDone), id_, enable};
	bool done = co_await gt_->channel().send_for_event(*this, message, event);
	changing_scheduling_ = false;
	co_return done;
}

// Linux: disable_scheduling_deregister() and deregister_exec_queue()
Task<bool> LilQueue::stop() {
	withdraw_announcement();
	if (scheduled_ && !co_await set_scheduling(false))
		co_return false;
	const uint32_t message[] = {std::to_underlying(Action::DeregisterContext), id_};
	const uint32_t event[] = {std::to_underlying(Action::DeregisterContextDone), id_};
	if (!co_await gt_->channel().send_for_event(*this, message, event))
		co_return false;

	const size_t size = EngineContext::memory_size(context_.image().size());
	gt_->unmap_context(address_, size);
	if (!co_await gt_->invalidate_gtt(*this))
		co_return false;
	gt_->free_gtt_address(address_, size);
	co_return true;
}

void LilQueue::destroy(LilCallback done) {
	destroyed_ = done;
	destroying_ = true;
	wake(changed_);
}

void LilQueue::unlink() {
	withdraw_announcement();
	gt_->remove_queue(this, id_, destroy_status_ == LIL_SUCCESS);
}

void LilQueue::retire() {
	auto callback = destroyed_;
	auto status = destroy_status_;
	free_work();
	delete this;
	callback.fn(callback.data, status);
}

void LilQueue::log_state() {
	lil_log(
	    ERROR,
	    "gt: queue %u of the %s engine has %zu pending jobs and is %s%s\n",
	    id_,
	    engine_name(context_.engine()),
	    num_pending_,
	    scheduled_ ? "scheduled" : "not scheduled",
	    is_banned() ? ", but banned" : ""
	);
	context_.log_state();
}
