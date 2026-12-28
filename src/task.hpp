#pragma once

#include <coroutine>
#include <lil/imports.h>
#include <lil/intel.h>
#include <optional>
#include <stddef.h>
#include <stdint.h>
#include <utility>

#include "src/list.hpp"

// Coroutines for sequences that wait, on top of the work items of the kernel.
//
// Each object that waits has an Executor. All of its tasks run on the LilWq of the executor, one at
// a time, so that they need no lock for the state of the object. That may change at every co_await,
// however, as other tasks run meanwhile. A lock is only taken in plain functions, never in a
// coroutine, which cannot be suspended with the lock held then.
//
// Tasks are not cancelled. Whatever they wait for has to complete, possibly with an error.

namespace tasks {

class Executor;

// Holds a LilLock.
class Guard {
public:
	explicit Guard(LilLock *lock) : lock_{lock}, state_{lil_lock(lock)} {}
	~Guard() { lil_unlock(lock_, state_); }

	Guard(const Guard &) = delete;
	Guard &operator=(const Guard &) = delete;

private:
	LilLock *lock_;
	uintptr_t state_;
};

// What a suspended task waits for. It can be used again after each wait.
class Waiter {
public:
	Waiter() = default;
	Waiter(const Waiter &) = delete;
	Waiter &operator=(const Waiter &) = delete;

private:
	friend class Executor;

	enum class State : uint8_t {
		Idle,
		// It has been woken up without a task that waits: the next wait ends at once.
		Woken,
		Waiting,
		// It is in a list of tasks to resume.
		Ready,
	};

	ListHook<Waiter> ready_hook_;
	ListHook<Waiter> deadline_hook_;
	std::coroutine_handle<> handle_;
	uint64_t deadline_ = 0;
	State state_ = State::Idle;
	bool timed_out_ = false;
};

namespace detail {

struct PromiseBase {
	// What waits for the task. Null for those that were spawned.
	std::coroutine_handle<> continuation;
	// Of a task that was spawned.
	Executor *executor = nullptr;
	Waiter start;
	// Whether the task still runs within the co_await that has started it.
	bool starting = false;
	bool finished = false;

	static void *operator new(size_t size) { return lil_malloc(size); }
	static void operator delete(void *frame) { lil_free(frame); }

	std::suspend_always initial_suspend() const noexcept { return {}; }

	struct FinalAwaiter {
		bool await_ready() const noexcept { return false; }
		template <typename Promise>
		void await_suspend(std::coroutine_handle<Promise> handle) const noexcept {
			finish(handle.promise(), handle);
		}
		void await_resume() const noexcept {}
	};
	FinalAwaiter final_suspend() const noexcept { return {}; }

	// The task is suspended for the last time, and may be gone afterwards.
	static void finish(PromiseBase &promise, std::coroutine_handle<> handle) noexcept;

	void unhandled_exception() const noexcept { lil_panic("exception in a task"); }
};

template <typename T>
struct Promise : PromiseBase {
	std::optional<T> result;

	auto get_return_object() { return std::coroutine_handle<Promise>::from_promise(*this); }
	void return_value(T value) { result.emplace(std::move(value)); }
	T take() { return std::move(*result); }
};

template <>
struct Promise<void> : PromiseBase {
	auto get_return_object() { return std::coroutine_handle<Promise>::from_promise(*this); }
	void return_void() {}
	void take() {}
};

} // namespace detail

// A coroutine that starts when it is awaited or spawned. Only one of both can happen, once.
template <typename T = void>
class [[nodiscard]] Task {
public:
	using promise_type = detail::Promise<T>;

	Task(std::coroutine_handle<promise_type> handle) : handle_{handle} {}
	Task(Task &&other) : handle_{std::exchange(other.handle_, nullptr)} {}
	Task &operator=(Task &&) = delete;
	~Task() {
		if (handle_)
			handle_.destroy();
	}

	// If the task ends without waiting, its caller just goes on. The stack does not grow with the
	// number of tasks that are awaited one after the other, with any compiler.
	bool await_ready() const { return false; }
	bool await_suspend(std::coroutine_handle<> caller) {
		auto &promise = handle_.promise();
		promise.continuation = caller;
		promise.starting = true;
		handle_.resume();
		promise.starting = false;
		return !promise.finished;
	}
	T await_resume() { return handle_.promise().take(); }

private:
	friend class Executor;

	std::coroutine_handle<promise_type> handle_;
};

// The callback of an operation that is done. An executor calls it once no task is running.
struct Completion {
	Completion() = default;
	explicit Completion(LilCallback callback) : callback{callback} {}
	Completion(const Completion &) = delete;
	Completion &operator=(const Completion &) = delete;

	static void *operator new(size_t size) { return lil_malloc(size); }
	static void operator delete(void *completion) { lil_free(completion); }

	ListHook<Completion> hook;
	LilCallback callback{};
	LilError status = LIL_SUCCESS;
	// Whether the executor deletes this before it calls the callback.
	bool owned = true;
};

// Runs the tasks of an object. Unless a function says otherwise, it is called on the LilWq, or
// serialized with it by the kernel.
class Executor {
public:
	// The lock protects the list of tasks to resume. It usually also protects what other objects do
	// with this one.
	explicit Executor(LilLock *lock) : lock_{lock} {}

	Executor(const Executor &) = delete;
	Executor &operator=(const Executor &) = delete;

	// False if that fails. The executor must not be used then.
	bool init(LilWq *wq);

	LilLock *lock() const { return lock_; }
	LilWq *work_queue() const { return wq_; }

	// Starts a task, but not before the caller returns to the kernel.
	void spawn(Task<> task);

	// Resumes the task that waits, or the next one to do so, from the LilWq. Can be called from
	// anywhere. The first variant is for callers that hold the lock.
	void wake_locked(Waiter &waiter);
	void wake(Waiter &waiter);

	// Lets process() be called soon. Can be called from anywhere, also with the lock held.
	void schedule() { lil_schedule_work(work_, 0); }

	struct [[nodiscard]] WaitAwaiter {
		Executor *executor;
		Waiter *waiter;
		uint64_t deadline;

		bool await_ready() const { return false; }
		bool await_suspend(std::coroutine_handle<> handle) const {
			return executor->suspend(*waiter, handle, deadline);
		}
		bool await_resume() const { return !waiter->timed_out_; }
	};

	static constexpr uint64_t no_deadline = ~uint64_t{0};

	// Waits until the waiter is woken up; false if the deadline comes first. Whoever wakes it up
	// may still know the waiter then.
	WaitAwaiter wait_until(Waiter &waiter, uint64_t deadline) { return {this, &waiter, deadline}; }
	WaitAwaiter wait(Waiter &waiter) { return {this, &waiter, no_deadline}; }

	struct [[nodiscard]] SleepAwaiter {
		Executor *executor;
		// 0 only lets other work run.
		uint64_t deadline;
		Waiter waiter;

		bool await_ready() const { return false; }
		void await_suspend(std::coroutine_handle<> handle) {
			if (!deadline)
				executor->wake(waiter);
			executor->suspend_always(waiter, handle, deadline);
		}
		void await_resume() const {}
	};

	SleepAwaiter sleep_until(uint64_t deadline) { return {this, deadline, {}}; }
	SleepAwaiter sleep_for(uint64_t duration) { return sleep_until(lil_get_time_ns() + duration); }
	// Lets other work of the kernel run.
	SleepAwaiter yield() { return {this, 0, {}}; }

	// Calls the callback of the completion once no task is running.
	void finish(Completion *completion, LilError status);
	void finish(LilCallback callback, LilError status);

protected:
	~Executor() = default;

	// Looks at what others have left behind. Called before the tasks run.
	virtual void process() {}

	// Destroys the object, without which nothing may use it: once all tasks have ended, unlink() is
	// called, then retire() from another call of the work item, as an interrupt may have scheduled
	// that before. retire() has to free the executor.
	void destroy_when_idle() {
		destroying_ = true;
		schedule();
	}
	// Removes the object from wherever others find it.
	virtual void unlink() {}
	virtual void retire() {}

	bool has_tasks() const { return num_tasks_ != 0; }

	// Frees the work item. Only for retire(), and for objects that have never been used.
	void free_work();

private:
	friend struct detail::PromiseBase;

	using ReadyList = List<Waiter, &Waiter::ready_hook_>;
	using DeadlineList = List<Waiter, &Waiter::deadline_hook_>;

	void run();
	// Returns whether the task has to be suspended.
	bool suspend(Waiter &waiter, std::coroutine_handle<> handle, uint64_t deadline);
	// Like suspend(), but a waiter that is woken up already goes to the end of the list.
	void suspend_always(Waiter &waiter, std::coroutine_handle<> handle, uint64_t deadline);
	void take_ready(ReadyList &list);
	std::coroutine_handle<> take(Waiter &waiter);

	LilLock *const lock_;
	LilWq *wq_ = nullptr;
	LilWork *work_ = nullptr;

	// Protected by the lock.
	ReadyList ready_;
	// Those that wait with a deadline, also if they are woken up but not resumed yet.
	DeadlineList deadlines_;
	List<Completion, &Completion::hook> finished_;
	size_t num_tasks_ = 0;
	bool destroying_ = false;
	bool unlinked_ = false;
};

// Lets one task of an object after the other do something, in the order in which they ask for it.
class Mutex {
public:
	explicit Mutex(Executor &executor) : executor_{executor} {}

	// Holds the mutex.
	class [[nodiscard]] Holder {
	public:
		explicit Holder(Mutex *mutex) : mutex_{mutex} {}
		Holder(Holder &&other) : mutex_{std::exchange(other.mutex_, nullptr)} {}
		Holder &operator=(Holder &&) = delete;
		~Holder() {
			if (mutex_)
				mutex_->unlock();
		}

	private:
		Mutex *mutex_;
	};

	Task<Holder> lock();

private:
	struct Request {
		ListHook<Request> hook;
		Waiter waiter;
	};

	void unlock();

	Executor &executor_;
	bool locked_ = false;
	List<Request, &Request::hook> requests_;
};

} // namespace tasks
