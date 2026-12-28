#include "src/task.hpp"

namespace tasks {

void detail::PromiseBase::finish(PromiseBase &promise, std::coroutine_handle<> handle) noexcept {
	promise.finished = true;
	if (auto executor = promise.executor) {
		handle.destroy();
		executor->num_tasks_--;
		return;
	}
	if (!promise.starting)
		promise.continuation.resume();
}

bool Executor::init(LilWq *wq) {
	wq_ = wq;
	work_ = lil_create_work(wq, [](void *data) { static_cast<Executor *>(data)->run(); }, this);
	return work_ != nullptr;
}

void Executor::free_work() { lil_free_work(std::exchange(work_, nullptr)); }

void Executor::spawn(Task<> task) {
	auto handle = std::exchange(task.handle_, nullptr);
	auto &promise = handle.promise();
	promise.executor = this;
	num_tasks_++;
	wake(promise.start);
	suspend_always(promise.start, handle, no_deadline);
}

void Executor::wake_locked(Waiter &waiter) {
	switch (waiter.state_) {
		case Waiter::State::Idle:
			waiter.state_ = Waiter::State::Woken;
			break;
		case Waiter::State::Waiting:
			waiter.state_ = Waiter::State::Ready;
			ready_.push_back(&waiter);
			schedule();
			break;
		case Waiter::State::Woken:
		case Waiter::State::Ready:
			break;
	}
}

void Executor::wake(Waiter &waiter) {
	Guard guard{lock_};
	wake_locked(waiter);
}

bool Executor::suspend(Waiter &waiter, std::coroutine_handle<> handle, uint64_t deadline) {
	Guard guard{lock_};
	waiter.timed_out_ = false;
	if (waiter.state_ == Waiter::State::Woken) {
		waiter.state_ = Waiter::State::Idle;
		return false;
	}
	lil_assert(waiter.state_ == Waiter::State::Idle);
	waiter.handle_ = handle;
	waiter.state_ = Waiter::State::Waiting;
	if (deadline != no_deadline) {
		waiter.deadline_ = deadline;
		deadlines_.push_back(&waiter);
	}
	return true;
}

void Executor::suspend_always(Waiter &waiter, std::coroutine_handle<> handle, uint64_t deadline) {
	if (suspend(waiter, handle, deadline))
		return;
	Guard guard{lock_};
	waiter.handle_ = handle;
	waiter.state_ = Waiter::State::Ready;
	ready_.push_back(&waiter);
	schedule();
}

void Executor::take_ready(ReadyList &list) {
	const auto now = lil_get_time_ns();
	Guard guard{lock_};
	for (auto waiter = deadlines_.front(); waiter; waiter = DeadlineList::next(waiter)) {
		if (waiter->state_ != Waiter::State::Waiting || waiter->deadline_ > now)
			continue;
		waiter->timed_out_ = true;
		waiter->state_ = Waiter::State::Ready;
		ready_.push_back(waiter);
	}
	list.splice(ready_);
}

std::coroutine_handle<> Executor::take(Waiter &waiter) {
	if (waiter.deadline_hook_.linked)
		deadlines_.erase(&waiter);
	Guard guard{lock_};
	// Whatever wakes it up from now on counts for the next wait.
	waiter.state_ = Waiter::State::Idle;
	return waiter.handle_;
}

void Executor::run() {
	if (unlinked_)
		return retire();

	process();

	// Tasks that become ready from now on have to wait for the next call.
	ReadyList list;
	take_ready(list);
	while (auto waiter = list.pop_front()) {
		// The waiter is in the frame of the task, which may be gone afterwards.
		auto handle = take(*waiter);
		handle.resume();
	}

	// These may call lil again.
	while (auto completion = finished_.pop_front()) {
		auto callback = completion->callback;
		auto status = completion->status;
		if (completion->owned)
			delete completion;
		callback.fn(callback.data, status);
	}

	if (destroying_ && !num_tasks_) {
		unlink();
		unlinked_ = true;
		schedule();
		return;
	}

	// Whoever has made a task ready since take_ready() has also scheduled the item.
	uint64_t next = no_deadline;
	for (auto waiter = deadlines_.front(); waiter; waiter = DeadlineList::next(waiter)) {
		if (waiter->deadline_ < next)
			next = waiter->deadline_;
	}
	if (next != no_deadline)
		lil_schedule_work(work_, next);
}

void Executor::finish(Completion *completion, LilError status) {
	completion->status = status;
	finished_.push_back(completion);
	schedule();
}

void Executor::finish(LilCallback callback, LilError status) {
	finish(new Completion{callback}, status);
}

Task<Mutex::Holder> Mutex::lock() {
	if (locked_) {
		Request request;
		requests_.push_back(&request);
		// unlock() passes the mutex on.
		co_await executor_.wait(request.waiter);
	}
	locked_ = true;
	co_return Holder{this};
}

void Mutex::unlock() {
	if (auto request = requests_.pop_front())
		executor_.wake(request->waiter);
	else
		locked_ = false;
}

} // namespace tasks
