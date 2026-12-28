#pragma once

#include <array>
#include <optional>
#include <span>
#include <stddef.h>
#include <stdint.h>

#include "src/list.hpp"
#include "src/task.hpp"

namespace ptl::gt {

// Completes a message right before it is written, with the lock held. This is for numbers that the
// GuC expects in ascending order.
struct MessagePreparation {
	void (*fn)(void *data) = nullptr;
	void *data = nullptr;
};

// Exchanges messages with the GuC through a pair of ring buffers. Tasks of all objects of the GT
// use it. The lock of the GT protects everything; functions whose names end with _locked are called
// with the lock held, and all others without it.
class GucChannel {
public:
	// What the channel belongs to. All of this is called with the lock held, possibly from an
	// interrupt handler.
	class Owner {
	public:
		// Tells the GuC about new messages.
		virtual void notify_guc() = 0;
		// Handles an event that no send_for_event() waits for: the action and its data. Returns
		// whether the event makes sense.
		virtual bool handle_guc_event(uint32_t action, std::span<const uint32_t> data) = 0;
		// Called once, when the channel breaks.
		virtual void handle_broken_channel() = 0;

	protected:
		~Owner() = default;
	};

	// Linux: abi/guc_communication_ctb_abi.h
	static constexpr size_t max_message_dwords = 255;

	enum class MessageType : uint8_t {
		Request = 0,
		Event = 1,
		// A request that the GuC only responds to if it fails.
		FastRequest = 2,
		Busy = 3,
		Retry = 5,
		Failure = 6,
		Success = 7,
	};

	// What a task expects the GuC to send: a response, or an event if that is not empty. This is
	// separate from the Waiter, as an answer may still come after the task has stopped waiting.
	struct Answer {
		Answer(tasks::Executor &executor, std::span<const uint32_t> event)
		: executor{executor},
		  event{event} {}

		size_t max_dwords() const { return event.empty() ? max_message_dwords : event.size(); }

		tasks::Executor &executor;
		tasks::Waiter waiter;
		ListHook<Answer> hook;
		// The action and its data.
		std::span<const uint32_t> event;
		uint16_t fence = 0;
		bool completed = false;
		// The first dword of the response.
		uint32_t response = 0;
		// Whether the GuC has asked for patience since the last timeout.
		bool needs_time = false;
	};

	// A message to the GuC, which waits in a list until there is room for it. Both the message and
	// what it points to have to stay valid until then.
	struct Message {
		std::span<const uint32_t> dwords;
		MessageType type = MessageType::FastRequest;
		MessagePreparation preparation{};
		Answer *answer = nullptr;
		// What to wake up once the message is written, or if the channel breaks before.
		tasks::Executor *executor = nullptr;
		tasks::Waiter waiter{};
		ListHook<Message> hook{};
		bool written = false;
		uint64_t written_at = 0;

		bool is_waiting() const { return hook.linked; }
	};

	// The executor is that of the owner.
	GucChannel(tasks::Executor &executor, Owner &owner)
	: executor_{executor},
	  owner_{owner},
	  lock_{executor.lock()} {}

	// Each buffer has a descriptor at its start and a ring from ring_offset on. Without this, the
	// channel is broken.
	void start(std::span<uint8_t> requests, std::span<uint8_t> responses, size_t ring_offset);

	// Sends a request, whose first dword is the action, and returns the data of the response; no
	// value if the GuC rejects the request or the channel is broken. The executor is that of the
	// task.
	tasks::Task<std::optional<uint32_t>>
	request(tasks::Executor &executor, std::span<const uint32_t> message);

	// Sends a message without a response; false if the channel is broken. It breaks if the GuC
	// rejects the message. Urgent messages are sent before all others that wait.
	tasks::Task<bool>
	send(tasks::Executor &executor, std::span<const uint32_t> message, bool urgent = false);

	// Like send(), but also waits for the event, i.e. its action and its data, with which the GuC
	// reports that it is done.
	tasks::Task<bool> send_for_event(
	    tasks::Executor &executor,
	    std::span<const uint32_t> message,
	    std::span<const uint32_t> event,
	    MessagePreparation preparation = {}
	);

	// Writes the message or puts it into the list of those that wait, unless it is there already.
	void post_locked(Message &message, bool urgent = false);
	// Takes the message off that list, if it is there.
	void withdraw_locked(Message &message);

	// Handles all messages of the GuC. To be called when it raises its interrupt.
	void receive_locked();

	// Fails all requests from now on.
	void mark_broken(const char *reason);
	void mark_broken_locked(const char *reason);

	bool is_broken();
	bool is_broken_locked() const { return broken_; }

	// Logs what has gone wrong since the last call. The executor of the owner is scheduled whenever
	// there is something to log.
	void log_errors();
	void log_state();

private:
	// Shared with the GuC. Offsets count dwords.
	struct Descriptor {
		uint32_t head;
		uint32_t tail;
		uint32_t status;
		uint32_t reserved[13];
	};

	struct Ring {
		Descriptor *descriptor = nullptr;
		std::span<uint32_t> dwords;
		// The end that lil moves: the tail for requests and the head for responses.
		uint32_t offset = 0;
	};

	struct Error {
		enum class Kind : uint8_t { RejectedMessage, UnexpectedResponse, UnexpectedEvent };

		Kind kind;
		std::array<uint32_t, 4> values;
	};

	enum class AnswerState {
		Completed,
		// The interrupt was lost.
		CompletedLate,
		Busy,
		Missing,
		Broken,
	};

	static Ring make_ring(std::span<uint8_t> buffer, size_t ring_offset);

	// Writes the messages that wait whenever there is room. The GuC does not tell when it has read
	// one. Linux polls as well: xe_guc_ct.c, guc_ct_send_wait_for_retry()
	tasks::Task<> write_waiting_messages();
	// Writes as many as possible; false if there are no more.
	bool write_waiting_messages_once();

	// Waits until the message is written; false if the channel breaks before.
	tasks::Task<bool> post_and_wait(Message &message, bool urgent);
	bool post(Message &message, bool urgent);
	bool is_written(const Message &message);

	// Waits for the answer to a message that is written.
	tasks::Task<AnswerState> wait_for_answer(const Message &message, uint64_t timeout);
	// Looks for the answer once more after a timeout. If it is not there, it is not expected
	// anymore, unless the GuC has asked for patience.
	AnswerState check_answer(Answer &answer);

	// Whether a message with that many dwords fits, and what the GuC answers. May skip the end of
	// the ring.
	bool make_room_locked(size_t num_dwords, size_t answer_dwords);
	bool try_write_locked(Message &message);

	void handle_message_locked(uint32_t fence, std::span<const uint32_t> message);
	void handle_event_locked(std::span<const uint32_t> message);
	void complete_locked(Answer &answer);
	void add_error_locked(Error::Kind kind, std::array<uint32_t, 4> values);

	tasks::Executor &executor_;
	Owner &owner_;
	LilLock *const lock_;

	Ring requests_;
	Ring responses_;

	// Those that wait for room, and when one of them was written last or the list was empty.
	List<Message, &Message::hook> waiting_;
	uint64_t last_progress_ = 0;
	tasks::Waiter writer_;

	List<Answer, &Answer::hook> pending_;
	size_t pending_dwords_ = 0;
	uint16_t next_fence_ = 0;
	// The actions of the last messages without a response, by their number, to report failures.
	std::array<uint16_t, 64> sent_actions_{};

	std::array<Error, 8> errors_{};
	size_t num_errors_ = 0;
	const char *broken_reason_ = nullptr;
	bool broken_ = true;
	bool broken_logged_ = false;
};

} // namespace ptl::gt
