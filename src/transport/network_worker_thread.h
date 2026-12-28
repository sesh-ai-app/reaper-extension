// The Network Worker's thread (task 41.4, requirements 1.2, 22.1, 29.9, 29.11, design
// "Network Worker" and "Plugin Entry").
//
// The loop in transport/network_worker.h is everything the worker does. This is the
// thread it does it on: started once at load, stopped once at teardown step two. It is
// the only thread the extension starts (requirement 22.1). The Socket.IO io thread and
// CEF's threads belong to those libraries.
//
// ---------------------------------------------------------------------------
// Stopping, in order
//
//   1. Cancel the token exchange through the completion slot. An exchange that is
//      pending blocks the worker inside `wait_for_completion`, waiting on a CEF callback.
//      Cancelling first completes it as a transport failure at once, so the worker comes
//      back to its loop and the join below does not wait out the 15-second timeout. The
//      cancel is sticky, so an exchange the worker begins after it also completes at
//      once (requirement 29.9).
//   2. Post the shut down item. Posting it closes the inbox under the inbox's lock, so
//      every later post, a late close notification from the io thread or a token
//      exchange completion from CEF's UI thread, is dropped there and reaches no
//      component (requirement 29.11). The worker handles the items queued before it,
//      then shuts the Transport Client down and leaves its loop.
//   3. Join. This is the only time the main thread waits on the worker (requirement
//      22.1), and steps 1 and 2 are what make the wait short.
//
// The loop's own shut down handler cancels the exchange again. That is harmless, since
// the cancel is idempotent, and it is still needed: the handler is what the suite drives
// without a thread.
//
// `stop` is idempotent, and safe when `start` was never called or failed. Without a
// thread it still cancels and posts, so the inbox is closed and nothing posted later
// reaches a component that is about to be destroyed. The destructor calls `stop`, so a
// wrapper destroyed without one does not destroy a joinable `std::thread`, which would
// call `std::terminate` inside REAPER.
//
// ---------------------------------------------------------------------------
// An exception does not leave the thread
//
// An exception escaping a `std::thread`'s function calls `std::terminate`, which would
// take REAPER down. So the thread catches it, writes one line, and runs the loop again.
// The item that threw is lost, and the next pass carries on with the next one.
//
// It gives up, and ends the thread, in two cases. When the inbox is closed, teardown has
// begun and nothing is left worth handling. When the loop threw again without having
// taken an item since the previous exception, the fault is in the scheduled work at the
// start of every pass, and running again would only repeat it as fast as the processor
// allows. After giving up, posts are queued and never handled until `stop` closes the
// inbox, and `stop` still returns: the join finds a thread that has already ended.
//
// ---------------------------------------------------------------------------
// The log from this thread
//
// `ExtensionLog` is main-thread only: it holds a sink and two plain counters. The worker
// does not write to it. Its log writer goes to the sink function directly, and that
// function must be safe to call from any thread. The production sink is
// `write_log_line_to_standard_error` in `plugin_entry.cpp`, which builds the whole line
// first and writes it with one `fputs` and an `fflush`. The C library locks the stream
// for each of those calls, so a line from the worker and a line from the main thread
// never interleave, and no lock or queue of the extension's own is needed.
//
// A queue drained by the tick was the alternative. It would be a seventh lock-protected
// channel, and requirement 22.1 fixes the number at six. A lock around `ExtensionLog`
// was the other, and it buys nothing over the stream's own lock except the counters.
// If the sink is ever replaced by one that is not safe off the main thread, such as a
// page in the panel, this choice has to be made again, and requirement 22.1 with it.
//
// ---------------------------------------------------------------------------
// Why a template, and what the `.cpp` is for
//
// The suite starts and stops a real thread through this header, over the loop with
// recorders behind it (tests/transport/network_worker_thread_test.cpp). The production
// instantiation is declared `extern` below and compiled once, in
// network_worker_thread.cpp, which is therefore the one translation unit in the
// extension that starts a thread.

#ifndef SESH_AI_TRANSPORT_NETWORK_WORKER_THREAD_H
#define SESH_AI_TRANSPORT_NETWORK_WORKER_THREAD_H

#include <auth/token_exchange_completion_slot.h>
#include <transport/network_worker.h>
#include <transport/network_worker_inbox.h>
#include <transport/network_worker_inbox_items.h>

#include <atomic>
#include <cstddef>
#include <exception>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

namespace sesh_ai::transport {

	enum class network_worker_start_outcome {
		started,

		// `start` was already called and the thread is running. Nothing changed.
		already_started,

		// `stop` was already called. A stopped worker is not restarted: its inbox is
		// closed, and the components behind it have been shut down.
		refused_after_stop,

		// The operating system refused the thread. Nothing runs, and `stop` is still
		// safe. The extension then loads with no connection.
		thread_creation_failed,
	};

	enum class network_worker_stop_outcome {
		// The exchange was cancelled, the shut down item posted, and the thread joined.
		joined,

		// The exchange was cancelled and the shut down item posted, and there was no
		// thread to join, because `start` was never called or failed.
		stopped_without_thread,

		// `stop` was already called. Nothing was done.
		already_stopped,
	};

	inline constexpr std::string_view describe_network_worker_start_outcome(network_worker_start_outcome outcome)
	{
		switch (outcome) {
			case network_worker_start_outcome::started:
				return "started";
			case network_worker_start_outcome::already_started:
				return "already started";
			case network_worker_start_outcome::refused_after_stop:
				return "refused after stop";
			case network_worker_start_outcome::thread_creation_failed:
				return "thread creation failed";
		}

		return "unknown";
	}

	inline constexpr std::string_view describe_network_worker_stop_outcome(network_worker_stop_outcome outcome)
	{
		switch (outcome) {
			case network_worker_stop_outcome::joined:
				return "joined";
			case network_worker_stop_outcome::stopped_without_thread:
				return "stopped without thread";
			case network_worker_stop_outcome::already_stopped:
				return "already stopped";
		}

		return "unknown";
	}

	// `LoopType` needs `run()`, `has_shut_down()`, and `handled_item_count()`, which
	// `NetworkWorkerLoop` has. `InboxType` needs `post` taking a `ShutDownItem` and
	// `is_closed()`. `CompletionSlotType` needs `cancel_for_teardown()`.
	//
	// Every member function is called on the main thread, and the destructor too. The
	// loop, the inbox, and the completion slot are held by reference and must outlive
	// this object, or at least its `stop`.
	template <typename LoopType, typename InboxType, typename CompletionSlotType>
	class NetworkWorkerThread {
	public:
		NetworkWorkerThread(
			LoopType& loop,
			InboxType& inbox,
			CompletionSlotType& completion_slot,
			network_worker_log_writer write_log_line
		);

		~NetworkWorkerThread();

		// One thread, owned here. Neither copying nor moving it means anything.
		NetworkWorkerThread(const NetworkWorkerThread&) = delete;
		NetworkWorkerThread& operator=(const NetworkWorkerThread&) = delete;
		NetworkWorkerThread(NetworkWorkerThread&&) = delete;
		NetworkWorkerThread& operator=(NetworkWorkerThread&&) = delete;

		// Load. Starts the thread, which runs the loop until it handles the shut down item.
		network_worker_start_outcome start();

		// Teardown step two. Cancel, post shut down, join, in that order (see the file
		// comment). Idempotent.
		network_worker_stop_outcome stop();

		// Started and not yet stopped. The thread may still have given up after an
		// exception; `has_abandoned_loop` says so.
		bool is_running() const { return thread_.joinable(); }

		bool has_stopped() const { return has_stopped_; }

		// True once the thread ended after an exception rather than at the shut down
		// item. Safe from any thread.
		bool has_abandoned_loop() const { return has_abandoned_loop_.load(); }

	private:
		// The thread's function. Never lets an exception out.
		void run_loop_on_this_thread();

		void write_log(std::string_view line)
		{
			if (!write_log_line_) {
				return;
			}

			try {
				write_log_line_(line);
			} catch (...) {
				// A sink that throws loses its line, and nothing else.
			}
		}

		LoopType& loop_;
		InboxType& inbox_;
		CompletionSlotType& completion_slot_;
		network_worker_log_writer write_log_line_;

		std::thread thread_;
		bool has_stopped_ = false;
		std::atomic<bool> has_abandoned_loop_{false};
	};

	template <typename LoopType, typename InboxType, typename CompletionSlotType>
	NetworkWorkerThread<LoopType, InboxType, CompletionSlotType>::NetworkWorkerThread(
		LoopType& loop,
		InboxType& inbox,
		CompletionSlotType& completion_slot,
		network_worker_log_writer write_log_line
	)
		: loop_{loop},
		inbox_{inbox},
		completion_slot_{completion_slot},
		write_log_line_{std::move(write_log_line)}
	{
	}

	template <typename LoopType, typename InboxType, typename CompletionSlotType>
	NetworkWorkerThread<LoopType, InboxType, CompletionSlotType>::~NetworkWorkerThread()
	{
		stop();
	}

	template <typename LoopType, typename InboxType, typename CompletionSlotType>
	network_worker_start_outcome NetworkWorkerThread<LoopType, InboxType, CompletionSlotType>::start()
	{
		if (has_stopped_) {
			return network_worker_start_outcome::refused_after_stop;
		}

		if (thread_.joinable()) {
			return network_worker_start_outcome::already_started;
		}

		try {
			thread_ = std::thread{[this] { run_loop_on_this_thread(); }};
		} catch (const std::system_error& error) {
			std::string line{"Did not start the Network Worker: the thread could not be created ("};

			line.append(error.what());
			line.append("). Sesh AI will not sign in or connect this launch.");
			write_log(line);

			return network_worker_start_outcome::thread_creation_failed;
		}

		return network_worker_start_outcome::started;
	}

	template <typename LoopType, typename InboxType, typename CompletionSlotType>
	network_worker_stop_outcome NetworkWorkerThread<LoopType, InboxType, CompletionSlotType>::stop()
	{
		if (has_stopped_) {
			return network_worker_stop_outcome::already_stopped;
		}

		has_stopped_ = true;

		// Step 1, before anything waits on the worker.
		completion_slot_.cancel_for_teardown();

		// Step 2. Dropped if the inbox is already closed, which is the same outcome.
		inbox_.post(ShutDownItem{});

		if (!thread_.joinable()) {
			return network_worker_stop_outcome::stopped_without_thread;
		}

		// Step 3.
		thread_.join();

		return network_worker_stop_outcome::joined;
	}

	template <typename LoopType, typename InboxType, typename CompletionSlotType>
	void NetworkWorkerThread<LoopType, InboxType, CompletionSlotType>::run_loop_on_this_thread()
	{
		// No exception yet. The largest value is never a real item count.
		std::size_t handled_item_count_at_last_exception = std::numeric_limits<std::size_t>::max();

		while (true) {
			std::string failure;

			try {
				loop_.run();

				return;
			} catch (const std::exception& error) {
				failure = error.what();
			} catch (...) {
				failure = "an exception that is not a std::exception";
			}

			if (loop_.has_shut_down()) {
				return;
			}

			std::string line{"The Network Worker caught an exception while handling its work ("};

			line.append(failure);
			line.append(")");

			const std::size_t handled_item_count = loop_.handled_item_count();

			if (inbox_.is_closed()) {
				line.append(". Teardown has begun, so the worker has stopped.");
				write_log(line);
				has_abandoned_loop_.store(true);

				return;
			}

			if (handled_item_count == handled_item_count_at_last_exception) {
				line.append(
					", again before taking another item. The worker has stopped, and Sesh AI will not "
					"sign in or connect until REAPER is restarted."
				);
				write_log(line);
				has_abandoned_loop_.store(true);

				return;
			}

			handled_item_count_at_last_exception = handled_item_count;
			line.append(". The item being handled was dropped, and the worker carries on.");
			write_log(line);
		}
	}

	// The production thread (task 45.2). Compiled in network_worker_thread.cpp.
	using ProductionNetworkWorkerThread =
		NetworkWorkerThread<ProductionNetworkWorkerLoop, NetworkWorkerInbox, auth::TokenExchangeCompletionSlot>;

	extern template class NetworkWorkerThread<
		ProductionNetworkWorkerLoop,
		NetworkWorkerInbox,
		auth::TokenExchangeCompletionSlot>;

}

#endif
