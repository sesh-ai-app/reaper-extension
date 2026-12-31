// The Network Worker inbox's queue: one FIFO under one lock, with a blocking wait.
//
// The Network Worker is the only thread that calls into the Transport Client, the
// Token Manager, and the Envelope Codec (requirement 29.1). Every other thread that
// needs one of them posts an item here instead: the Socket.IO io thread with socket
// events, the main thread with outbound envelopes and sign-in commands, and the CEF
// UI thread with token exchange completions (requirement 22.1). What the items are
// is in transport/network_worker_inbox_items.h. This file is only the queue, so the
// suite can exercise it with an item type it fully controls and without the JSON
// dependency the real items need.
//
// One queue for every producer, rather than one per producer. Each producer's items
// then come out in the order that producer posted them, and the worker takes them
// one at a time, so requirement 29.2's ordering holds without the worker having to
// merge anything.
//
// Unlike `ConcurrentQueue` in transport/queue_pair.h, this one blocks. That queue's
// consumer is REAPER's main thread, which must never wait. This one's consumer is the
// Network Worker, whose whole job between items is to wait: until an item arrives or
// until the earliest scheduled time passes, whichever is first (requirement 29.3).
// So there is a condition variable here, and the wait and the take are separate
// calls. The worker acts on every time already past before it takes the next item
// (see the Network Worker in the design), and a wait that returned the item would
// make it handle the item first.
//
// Closing. An item for which `ClosesInbox` answers true, the shut-down item in
// production, closes the inbox in the same critical section that queues it. From
// then on every post is dropped here, under the lock, and the dropped item is
// destroyed without reaching anything (requirement 29.11). Items queued before the
// closing item are still taken in order, and the worker leaves its loop when it
// reaches the closing item. A late close notification from the io thread, or a token
// exchange completion from the CEF UI thread, therefore needs no check of its own
// against a Transport Client or Token Manager that is already gone.
//
// Not bounded, for the same reason as `ConcurrentQueue`. `size()` is there for
// whoever needs the number.

#ifndef SESH_AI_TRANSPORT_NETWORK_WORKER_INBOX_H
#define SESH_AI_TRANSPORT_NETWORK_WORKER_INBOX_H

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>

namespace sesh_ai::transport {

	// What a post did with its item.
	enum class inbox_post_outcome {
		queued,

		// The inbox was already closed. The item was destroyed and reached nothing.
		dropped_after_close,
	};

	// `ClosesInbox` is a default-constructible callable taking `const Item&` and
	// answering whether posting that item closes the inbox.
	template <typename Item, typename ClosesInbox>
	class ClosableInbox {
	public:
		using ItemType = Item;
		using time_point = std::chrono::steady_clock::time_point;

		ClosableInbox() = default;

		// Shared by four threads; neither copying nor moving it means anything.
		ClosableInbox(const ClosableInbox&) = delete;
		ClosableInbox& operator=(const ClosableInbox&) = delete;
		ClosableInbox(ClosableInbox&&) = delete;
		ClosableInbox& operator=(ClosableInbox&&) = delete;

		// Safe from any thread. Never blocks for longer than the lock is held.
		inbox_post_outcome post(Item item)
		{
			{
				const std::lock_guard<std::mutex> lock{mutex_};

				if (is_closed_) {
					return inbox_post_outcome::dropped_after_close;
				}

				if (ClosesInbox{}(item)) {
					is_closed_ = true;
				}

				items_.push_back(std::move(item));

				// Notified under the lock. The worker may destroy the inbox once it has
				// taken the closing item, and a notify after unlocking could then touch
				// a condition variable that no longer exists.
				item_posted_.notify_one();
			}

			return inbox_post_outcome::queued;
		}

		// The Network Worker's wait. Returns true as soon as an item is pending, at once
		// if one already is. Returns false when the deadline passes with none, or when
		// the inbox is closed and empty, since nothing can arrive after that. With no
		// deadline it waits for an item alone, with no timeout.
		//
		// A deadline already past returns at once, so a time that passed while the
		// previous item was being handled costs no wait.
		bool wait_for_item(std::optional<time_point> deadline)
		{
			std::unique_lock<std::mutex> lock{mutex_};

			const auto item_pending_or_closed = [this] { return !items_.empty() || is_closed_; };

			if (deadline.has_value()) {
				item_posted_.wait_until(lock, *deadline, item_pending_or_closed);
			} else {
				item_posted_.wait(lock, item_pending_or_closed);
			}

			return !items_.empty();
		}

		// The oldest item, or nothing when the inbox is empty. Never blocks for longer
		// than the lock is held.
		std::optional<Item> try_take()
		{
			const std::lock_guard<std::mutex> lock{mutex_};

			if (items_.empty()) {
				return std::nullopt;
			}

			Item item{std::move(items_.front())};
			items_.pop_front();

			return item;
		}

		bool is_closed() const
		{
			const std::lock_guard<std::mutex> lock{mutex_};
			return is_closed_;
		}

		// A snapshot, true only at the moment it was taken.
		std::size_t size() const
		{
			const std::lock_guard<std::mutex> lock{mutex_};
			return items_.size();
		}

	private:
		mutable std::mutex mutex_;
		std::condition_variable item_posted_;
		std::deque<Item> items_;
		bool is_closed_ = false;
	};

}

#endif
