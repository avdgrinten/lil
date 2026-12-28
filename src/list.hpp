#pragma once

#include <lil/imports.h>

// Lists of objects that have the pointers themselves, so that they do not allocate memory.

template <typename T>
struct ListHook {
	T *previous = nullptr;
	T *next = nullptr;
	bool linked = false;
};

// Each object can be in one list per hook.
template <typename T, ListHook<T> T::*Hook>
class List {
public:
	List() = default;
	List(const List &) = delete;
	List &operator=(const List &) = delete;

	bool empty() const { return !first_; }
	T *front() const { return first_; }
	static T *next(const T *object) { return (object->*Hook).next; }

	void push_back(T *object) {
		auto &hook = object->*Hook;
		lil_assert(!hook.linked);
		hook = {.previous = last_, .next = nullptr, .linked = true};
		(last_ ? (last_->*Hook).next : first_) = object;
		last_ = object;
	}

	void push_front(T *object) {
		auto &hook = object->*Hook;
		lil_assert(!hook.linked);
		hook = {.previous = nullptr, .next = first_, .linked = true};
		(first_ ? (first_->*Hook).previous : last_) = object;
		first_ = object;
	}

	void erase(T *object) {
		auto &hook = object->*Hook;
		lil_assert(hook.linked);
		(hook.previous ? (hook.previous->*Hook).next : first_) = hook.next;
		(hook.next ? (hook.next->*Hook).previous : last_) = hook.previous;
		hook = {};
	}

	// Returns null if the list is empty.
	T *pop_front() {
		auto object = first_;
		if (object)
			erase(object);
		return object;
	}

	// Moves all objects of the other list to the end of this one.
	void splice(List &other) {
		while (auto object = other.pop_front())
			push_back(object);
	}

private:
	T *first_ = nullptr;
	T *last_ = nullptr;
};
