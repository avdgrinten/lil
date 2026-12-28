#include <algorithm>
#include <atomic>
#include <lil/imports.h>
#include <utility>

#include "src/panther_lake/guc-channel.hpp"

// The channel follows Linux's drivers/gpu/drm/xe/xe_guc_ct.c, and the format of the messages is in
// abi/guc_communication_ctb_abi.h and abi/guc_messages_abi.h next to it.

using tasks::Executor;
using tasks::Guard;
using tasks::Task;

namespace {

using ptl::gt::GucChannel;
using MessageType = GucChannel::MessageType;

constexpr uint64_t millisecond = 1'000'000;
constexpr uint64_t second = 1000 * millisecond;

// Linux: guc_ct_send_recv() and guc_ct_send_wait_for_retry()
constexpr uint64_t response_timeout = 1 * second;
constexpr uint64_t write_timeout = 1 * second;
// Linux: xe_guc_submit.c, disable_scheduling_deregister()
constexpr uint64_t event_timeout = 5 * second;
constexpr uint64_t write_poll_interval = 1 * millisecond;
constexpr uint64_t retry_delay = 5 * millisecond;
constexpr unsigned max_tries = 50;

// The header of a message in a ring counts the dwords after it.
constexpr uint32_t size_mask = 0xFF;
constexpr unsigned fence_shift = 16;
constexpr uint16_t fence_mask = 0x7FFF;
// Marks messages without a response, as in Linux.
constexpr uint16_t untracked_fence = 0x8000;

// The first dword of a message.
constexpr uint32_t from_guc = 1u << 31;
constexpr unsigned type_shift = 28;
constexpr uint32_t type_mask = 0b111;
constexpr uint32_t data_mask = 0xFFF'FFFF;
constexpr uint32_t action_mask = 0xFFFF;
constexpr uint32_t error_mask = 0xFFFF;
constexpr unsigned hint_shift = 16;
constexpr uint32_t hint_mask = 0xFFF;

// Linux: abi/guc_actions_abi.h, enum xe_guc_action
enum class Event : uint16_t {
	FlushLog = 0x8003,
	CrashDumpPosted = 0x8004,
	Exception = 0x8005,
};

// Set if the GuC no longer reads or writes a ring, which is no error of its own.
constexpr uint32_t status_disabled = 1u << 3;

MessageType type_of(uint32_t message) {
	return static_cast<MessageType>((message >> type_shift) & type_mask);
}

uint32_t load(uint32_t &shared) { return std::atomic_ref{shared}.load(std::memory_order_acquire); }

void store(uint32_t &shared, uint32_t value) {
	std::atomic_ref{shared}.store(value, std::memory_order_release);
}

} // namespace

namespace ptl::gt {

GucChannel::Ring GucChannel::make_ring(std::span<uint8_t> buffer, size_t ring_offset) {
	lil_assert(buffer.size() > ring_offset);
	auto ring = buffer.subspan(ring_offset);
	return {
	    .descriptor = reinterpret_cast<Descriptor *>(buffer.data()),
	    .dwords = {reinterpret_cast<uint32_t *>(ring.data()), ring.size() / sizeof(uint32_t)},
	};
}

void
GucChannel::start(std::span<uint8_t> requests, std::span<uint8_t> responses, size_t ring_offset) {
	requests_ = make_ring(requests, ring_offset);
	responses_ = make_ring(responses, ring_offset);
	{
		Guard guard{lock_};
		broken_ = false;
	}
	executor_.spawn(write_waiting_messages());
}

Task<> GucChannel::write_waiting_messages() {
	while (true) {
		co_await executor_.wait(writer_);
		while (write_waiting_messages_once())
			co_await executor_.sleep_for(write_poll_interval);
		// Nothing can be sent anymore then.
		if (is_broken())
			co_return;
	}
}

bool GucChannel::is_broken() {
	Guard guard{lock_};
	return broken_;
}

bool GucChannel::write_waiting_messages_once() {
	Guard guard{lock_};
	const auto now = lil_get_time_ns();
	while (!broken_ && !waiting_.empty()) {
		auto message = waiting_.front();
		bool written = try_write_locked(*message);
		if (!written && !broken_ && now - last_progress_ >= write_timeout) {
			// The message may also wait for room for its answer, and the interrupt of others may be
			// lost.
			receive_locked();
			written = !broken_ && try_write_locked(*message);
			if (!written && !broken_)
				mark_broken_locked("the GuC does not read its messages");
		}
		if (!written)
			return !broken_;
		waiting_.erase(message);
		last_progress_ = now;
		if (message->executor)
			message->executor->wake_locked(message->waiter);
	}
	return false;
}

Task<std::optional<uint32_t>>
GucChannel::request(Executor &executor, std::span<const uint32_t> message) {
	lil_assert(!message.empty() && message.size() <= max_message_dwords);
	const unsigned action = message[0] & action_mask;

	for (unsigned tries = 1; tries <= max_tries; tries++) {
		Answer answer{executor, {}};
		Message request{
		    .dwords = message,
		    .type = MessageType::Request,
		    .answer = &answer,
		    .executor = &executor,
		};
		if (!co_await post_and_wait(request, false))
			co_return std::nullopt;

		switch (co_await wait_for_answer(request, response_timeout)) {
			case AnswerState::Broken:
				co_return std::nullopt;
			case AnswerState::Missing:
				lil_log(ERROR, "gt: the GuC does not answer request %#x\n", action);
				mark_broken("the GuC does not answer");
				co_return std::nullopt;
			default:
				break;
		}

		switch (type_of(answer.response)) {
			case MessageType::Success:
				co_return answer.response & data_mask;
			case MessageType::Retry:
				co_await executor.sleep_for(tries * retry_delay);
				continue;
			default:
				lil_log(
				    ERROR,
				    "gt: the GuC rejects request %#x with error %#x, hint %#x\n",
				    action,
				    answer.response & error_mask,
				    (answer.response >> hint_shift) & hint_mask
				);
				co_return std::nullopt;
		}
	}

	lil_log(ERROR, "gt: the GuC keeps postponing request %#x\n", action);
	co_return std::nullopt;
}

Task<bool> GucChannel::send(Executor &executor, std::span<const uint32_t> message, bool urgent) {
	lil_assert(!message.empty() && message.size() <= max_message_dwords);
	Message request{.dwords = message, .executor = &executor};
	co_return co_await post_and_wait(request, urgent);
}

Task<bool> GucChannel::send_for_event(
    Executor &executor,
    std::span<const uint32_t> message,
    std::span<const uint32_t> event,
    MessagePreparation preparation
) {
	lil_assert(!message.empty() && message.size() <= max_message_dwords);
	lil_assert(!event.empty() && event.size() <= max_message_dwords);

	Answer answer{executor, event};
	Message request{
	    .dwords = message,
	    .preparation = preparation,
	    .answer = &answer,
	    .executor = &executor,
	};
	if (!co_await post_and_wait(request, false))
		co_return false;

	auto state = co_await wait_for_answer(request, event_timeout);
	if (state == AnswerState::Missing) {
		lil_log(
		    ERROR,
		    "gt: the GuC does not finish %#x with event %#x\n",
		    message[0] & action_mask,
		    event[0]
		);
		mark_broken("the GuC does not finish an action");
	}
	co_return state == AnswerState::Completed || state == AnswerState::CompletedLate;
}

Task<bool> GucChannel::post_and_wait(Message &message, bool urgent) {
	if (post(message, urgent))
		co_await message.executor->wait(message.waiter);
	co_return is_written(message);
}

bool GucChannel::post(Message &message, bool urgent) {
	Guard guard{lock_};
	post_locked(message, urgent);
	return message.is_waiting();
}

bool GucChannel::is_written(const Message &message) {
	Guard guard{lock_};
	return message.written;
}

void GucChannel::post_locked(Message &message, bool urgent) {
	if (broken_ || message.is_waiting())
		return;
	// New messages must not overtake those that wait.
	if ((urgent || waiting_.empty()) && try_write_locked(message))
		return;
	if (broken_)
		return;
	if (waiting_.empty())
		last_progress_ = lil_get_time_ns();
	if (urgent)
		waiting_.push_front(&message);
	else
		waiting_.push_back(&message);
	executor_.wake_locked(writer_);
}

void GucChannel::withdraw_locked(Message &message) {
	if (message.is_waiting())
		waiting_.erase(&message);
}

bool GucChannel::make_room_locked(size_t num_dwords, size_t answer_dwords) {
	const uint32_t ring_size = requests_.dwords.size();
	// Half of the other ring is for what lil asks for, the rest for other events.
	const size_t max_pending_dwords = responses_.dwords.size() / 2;
	const bool answer_fits =
	    !answer_dwords || pending_dwords_ + answer_dwords <= max_pending_dwords;

	while (true) {
		auto head = load(requests_.descriptor->head);
		if (head >= ring_size) {
			mark_broken_locked("the GuC does not read its messages");
			return false;
		}
		// One dword stays free, as the ring is empty if both offsets are equal.
		auto space = (head + ring_size - requests_.offset - 1) % ring_size;
		if (!answer_fits || space < num_dwords)
			return false;
		if (requests_.offset + num_dwords <= ring_size)
			return true;

		// Messages do not wrap around; the GuC skips zeros.
		for (auto &dword : requests_.dwords.subspan(requests_.offset))
			dword = 0;
		requests_.offset = 0;
		store(requests_.descriptor->tail, 0);
		owner_.notify_guc();
	}
}

bool GucChannel::try_write_locked(Message &message) {
	auto answer = message.answer;
	const size_t num_dwords = message.dwords.size() + 1;
	if (!make_room_locked(num_dwords, answer ? answer->max_dwords() + 1 : 0))
		return false;
	if (message.preparation.fn)
		message.preparation.fn(message.preparation.data);

	uint16_t fence = next_fence_++ & fence_mask;
	if (message.type == MessageType::Request) {
		auto is_used = [&] {
			for (auto a = pending_.front(); a; a = List<Answer, &Answer::hook>::next(a)) {
				if (a->event.empty() && a->fence == fence)
					return true;
			}
			return false;
		};
		while (is_used())
			fence = next_fence_++ & fence_mask;
		answer->fence = fence;
	} else {
		sent_actions_[fence % sent_actions_.size()] = message.dwords[0] & action_mask;
		fence |= untracked_fence;
	}
	if (answer) {
		pending_.push_back(answer);
		pending_dwords_ += answer->max_dwords() + 1;
	}

	auto out = requests_.dwords.subspan(requests_.offset);
	out[0] = uint32_t{fence} << fence_shift | static_cast<uint32_t>(message.dwords.size());
	// The origin of lil is 0.
	for (size_t i = 0; i < message.dwords.size(); i++)
		out[1 + i] = message.dwords[i];
	out[1] |= uint32_t{std::to_underlying(message.type)} << type_shift;
	requests_.offset = (requests_.offset + num_dwords) % requests_.dwords.size();
	store(requests_.descriptor->tail, requests_.offset);
	owner_.notify_guc();

	message.written = true;
	message.written_at = lil_get_time_ns();
	return true;
}

Task<GucChannel::AnswerState>
GucChannel::wait_for_answer(const Message &message, uint64_t timeout) {
	auto &answer = *message.answer;
	auto deadline = message.written_at + timeout;
	while (true) {
		co_await answer.executor.wait_until(answer.waiter, deadline);
		auto state = check_answer(answer);
		if (state == AnswerState::CompletedLate)
			lil_log(WARNING, "gt: the interrupt of the GuC was lost\n");
		if (state != AnswerState::Busy)
			co_return state;
		deadline = lil_get_time_ns() + timeout;
	}
}

GucChannel::AnswerState GucChannel::check_answer(Answer &answer) {
	Guard guard{lock_};
	if (answer.completed)
		return broken_ ? AnswerState::Broken : AnswerState::Completed;

	receive_locked();
	if (broken_)
		return AnswerState::Broken;
	if (answer.completed)
		return AnswerState::CompletedLate;
	if (std::exchange(answer.needs_time, false))
		return AnswerState::Busy;
	pending_.erase(&answer);
	pending_dwords_ -= answer.max_dwords() + 1;
	return AnswerState::Missing;
}

void GucChannel::complete_locked(Answer &answer) {
	pending_.erase(&answer);
	pending_dwords_ -= answer.max_dwords() + 1;
	answer.completed = true;
	answer.executor.wake_locked(answer.waiter);
}

void GucChannel::receive_locked() {
	const uint32_t ring_size = responses_.dwords.size();
	auto descriptor = responses_.descriptor;

	while (!broken_) {
		if (load(descriptor->status) & ~status_disabled)
			return mark_broken_locked("the GuC reports an error in its messages");
		auto tail = load(descriptor->tail);
		if (tail >= ring_size)
			return mark_broken_locked("the GuC's messages end outside of their buffer");
		if (tail == responses_.offset)
			return;

		uint32_t available = (tail + ring_size - responses_.offset) % ring_size;
		auto header = responses_.dwords[responses_.offset];
		uint32_t size = header & size_mask;
		if (!size || size + 1 > available)
			return mark_broken_locked("a message of the GuC has an invalid size");

		// The message may wrap around.
		uint32_t message[max_message_dwords];
		for (uint32_t i = 0; i < size; i++)
			message[i] = responses_.dwords[(responses_.offset + 1 + i) % ring_size];
		responses_.offset = (responses_.offset + 1 + size) % ring_size;
		store(descriptor->head, responses_.offset);

		handle_message_locked(header >> fence_shift, std::span{message}.first(size));
	}
}

void GucChannel::handle_message_locked(uint32_t fence, std::span<const uint32_t> message) {
	if (!(message[0] & from_guc))
		return mark_broken_locked("a message of the GuC claims to be from the driver");

	const auto type = type_of(message[0]);
	switch (type) {
		case MessageType::Event:
			return handle_event_locked(message);
		case MessageType::Busy:
		case MessageType::Retry:
		case MessageType::Failure:
		case MessageType::Success:
			break;
		default:
			return mark_broken_locked("a message of the GuC has an unknown type");
	}

	if (fence & untracked_fence) {
		add_error_locked(
		    Error::Kind::RejectedMessage,
		    {sent_actions_[(fence & fence_mask) % sent_actions_.size()], message[0]}
		);
		return mark_broken_locked("the GuC rejects a message");
	}

	auto answer = pending_.front();
	while (answer && (!answer->event.empty() || answer->fence != fence))
		answer = List<Answer, &Answer::hook>::next(answer);
	if (!answer)
		return add_error_locked(Error::Kind::UnexpectedResponse, {message[0]});
	if (type == MessageType::Busy) {
		answer->needs_time = true;
		return;
	}
	answer->response = message[0];
	complete_locked(*answer);
}

void GucChannel::handle_event_locked(std::span<const uint32_t> message) {
	const auto action = message[0] & action_mask;
	switch (static_cast<Event>(action)) {
		case Event::FlushLog:
			// The log is only read when the GuC fails.
			return;
		case Event::CrashDumpPosted:
		case Event::Exception:
			return mark_broken_locked("the GuC has crashed");
	}

	auto data = message.subspan(1);
	for (auto a = pending_.front(); a; a = List<Answer, &Answer::hook>::next(a)) {
		if (!a->event.empty() && a->event[0] == action
		    && std::equal(a->event.begin() + 1, a->event.end(), data.begin(), data.end()))
			return complete_locked(*a);
	}

	if (!owner_.handle_guc_event(action, data))
		add_error_locked(
		    Error::Kind::UnexpectedEvent,
		    {action,
			 static_cast<uint32_t>(data.size()),
			 data.size() > 0 ? data[0] : 0,
			 data.size() > 1 ? data[1] : 0}
		);
}

void GucChannel::mark_broken(const char *reason) {
	Guard guard{lock_};
	mark_broken_locked(reason);
}

void GucChannel::mark_broken_locked(const char *reason) {
	if (std::exchange(broken_, true))
		return;
	broken_reason_ = reason;

	while (auto answer = pending_.front())
		complete_locked(*answer);
	while (auto message = waiting_.pop_front()) {
		if (message->executor)
			message->executor->wake_locked(message->waiter);
	}
	executor_.wake_locked(writer_);

	executor_.schedule();
	owner_.handle_broken_channel();
}

void GucChannel::add_error_locked(Error::Kind kind, std::array<uint32_t, 4> values) {
	// The first ones say the most, except for why the channel breaks.
	if (num_errors_ < errors_.size())
		errors_[num_errors_++] = {kind, values};
	else if (kind == Error::Kind::RejectedMessage)
		errors_.back() = {kind, values};
	executor_.schedule();
}

void GucChannel::log_errors() {
	std::array<Error, 8> errors;
	size_t count;
	const char *reason = nullptr;
	{
		Guard guard{lock_};
		errors = errors_;
		count = std::exchange(num_errors_, 0);
		if (!broken_logged_ && broken_reason_) {
			reason = broken_reason_;
			broken_logged_ = true;
		}
	}

	for (size_t i = 0; i < count; i++) {
		const auto &v = errors[i].values;
		switch (errors[i].kind) {
			case Error::Kind::RejectedMessage:
				lil_log(ERROR, "gt: the GuC answers %#x with %#x\n", v[0], v[1]);
				break;
			case Error::Kind::UnexpectedResponse:
				lil_log(ERROR, "gt: unexpected response %#x of the GuC\n", v[0]);
				break;
			case Error::Kind::UnexpectedEvent:
				lil_log(
				    ERROR,
				    "gt: unexpected event %#x of the GuC with %u dwords, %#x %#x\n",
				    v[0],
				    v[1],
				    v[2],
				    v[3]
				);
				break;
		}
	}
	if (reason)
		lil_log(ERROR, "gt: %s\n", reason);
}

void GucChannel::log_state() {
	struct {
		uint32_t head, tail, status, offset;
	} states[2];
	size_t num_requests = 0;
	size_t num_events = 0;
	size_t num_waiting = 0;
	{
		Guard guard{lock_};
		for (size_t i = 0; i < 2; i++) {
			const auto &ring = i ? responses_ : requests_;
			auto descriptor = ring.descriptor;
			states[i] = {
			    load(descriptor->head),
			    load(descriptor->tail),
			    load(descriptor->status),
			    ring.offset,
			};
		}
		for (auto a = pending_.front(); a; a = List<Answer, &Answer::hook>::next(a))
			(a->event.empty() ? num_requests : num_events)++;
		for (auto m = waiting_.front(); m; m = List<Message, &Message::hook>::next(m))
			num_waiting++;
	}

	for (size_t i = 0; i < 2; i++)
		lil_log(
		    ERROR,
		    "gt: GuC %s: head %#x, tail %#x, status %#x, lil is at %#x\n",
		    i ? "responses" : "requests",
		    states[i].head,
		    states[i].tail,
		    states[i].status,
		    states[i].offset
		);
	lil_log(
	    ERROR,
	    "gt: %zu requests and %zu events are pending, %zu messages are waiting\n",
	    num_requests,
	    num_events,
	    num_waiting
	);
}

} // namespace ptl::gt
