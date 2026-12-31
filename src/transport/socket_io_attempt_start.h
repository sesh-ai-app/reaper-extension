// How `SocketIoConnection::open` starts one attempt, including when the previous
// connection has not finished closing.
//
// Requirement 17.6 asks for one reconnection with no backoff after `expired_token`.
// The server sends `error:authentication` and then drops the socket, and the Network
// Worker passes the code on as soon as it decodes the envelope, so `open` is usually
// called while the old transport is still open. The library's `connect` does nothing
// while a transport is open. `open` used to close it and return false, and the
// Transport Client then backed off 500 ms.
//
// The close cannot simply be followed by the connect on the io thread.
// `sio::client::connect` joins the library's network thread, which is the io thread,
// when the previous connection is closing or closed, so calling it there would join
// the thread from itself. It is called from the Network Worker, as it always was, and
// the Network Worker waits for the posted close to run first:
//
//   1. If the transport is open, the close is posted to the io thread and the caller
//      waits until it has run. The library's `close` marks the client closing at once,
//      so the `connect` that follows joins the closing loop and then connects, instead
//      of finding a transport open and doing nothing.
//   2. The handshake's preparation is posted, behind the close.
//   3. `connect` is called. It blocks until the old loop has ended, which the
//      certificate patch's timer change keeps to the length of the WebSocket close
//      (DEPENDENCIES.md, "The connection timer"), and starts the new one.
//
// The result is one attempt, reported through the SocketEventReceiver like any other.
// The close was requested, so the old connection's own close reports nothing. If the
// server's DISCONNECT got there first, the old connection reported one drop before
// the new attempt can report anything, and the Network Worker ignores exactly that
// one (network_worker.h, "Requirement 17.6").
//
// Two ways the wait ends early:
//
//   - The transport stopped being open without the close having run. The server
//     closed it and the library's loop ended before reaching the posted work, which
//     then waits for the next loop. That is not a problem: the close and the
//     preparation run, in that order, at the start of the loop `connect` begins, and
//     the close finds nothing open. So the attempt goes ahead.
//   - `close_wait_limit` passed with the transport still open. The io loop is running
//     whenever a transport is open, so this should not happen. If it does, the
//     attempt is reported as not started, which backs off as `open` used to, rather
//     than blocking the Network Worker without limit.
//
// "Is the transport open" is `sio::client::opened`, which reads the library's
// connection state from the calling thread. `open` read it the same way before this
// change; the library offers nothing better.
//
// Kept apart from transport_client.cpp so that the Catch2 suite, which builds no
// Socket.IO client, can run it over a fake one.
#ifndef SESH_AI_TRANSPORT_SOCKET_IO_ATTEMPT_START_H
#define SESH_AI_TRANSPORT_SOCKET_IO_ATTEMPT_START_H

#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <utility>

namespace sesh_ai::transport {

	// The default bound on waiting for a posted close. A WebSocket close takes one
	// round trip; this is reached only if the io loop is not running a posted item.
	inline constexpr std::chrono::milliseconds socket_io_close_wait_limit{5000};

	// How often the wait checks whether the transport closed under it. The posted
	// close ending the wait wakes it at once; this only bounds how long the rarer
	// ending, a loop that ended first, takes to notice.
	inline constexpr std::chrono::milliseconds socket_io_close_wait_poll_interval{10};

	// The library operations an attempt needs, as the thread that calls `open` sees
	// them. `close_at_request` and `prepare_handshake` are posted, so they must hold
	// everything they use and must not throw. The other three are called on the
	// calling thread.
	struct SocketIoAttemptSteps {
		std::function<bool()> transport_is_open;
		std::function<void(std::function<void()>)> post_to_io_thread;
		std::function<void()> close_at_request;
		std::function<void()> prepare_handshake;
		std::function<void()> connect;
	};

	// True when the attempt was started. False only when a close of the previous
	// transport did not run within `close_wait_limit`, in which case nothing of this
	// attempt was posted and `connect` was not called.
	inline bool start_socket_io_attempt(
		SocketIoAttemptSteps steps,
		std::chrono::milliseconds close_wait_limit = socket_io_close_wait_limit,
		std::chrono::milliseconds poll_interval = socket_io_close_wait_poll_interval
	)
	{
		if (steps.transport_is_open()) {
			// Shared, because the posted work may outlive this call: it can wait for
			// the next loop, or run after the wait gave up.
			const std::shared_ptr<std::promise<void>> close_has_run = std::make_shared<std::promise<void>>();
			std::future<void> close_has_run_future = close_has_run->get_future();

			steps.post_to_io_thread(
				[close_at_request = std::move(steps.close_at_request), close_has_run]() noexcept {
					try {
						close_at_request();
					} catch (...) {
					}

					try {
						close_has_run->set_value();
					} catch (...) {
					}
				}
			);

			const std::chrono::steady_clock::time_point give_up_at =
				std::chrono::steady_clock::now() + close_wait_limit;

			// A promise destroyed without running, because the executor went first,
			// also makes the future ready. The `connect` after it then finds the client
			// in whatever state teardown left.
			while (close_has_run_future.wait_for(poll_interval) != std::future_status::ready) {
				if (!steps.transport_is_open()) {
					break;
				}

				if (std::chrono::steady_clock::now() >= give_up_at) {
					return false;
				}
			}
		}

		steps.post_to_io_thread(std::move(steps.prepare_handshake));
		steps.connect();

		return true;
	}

}

#endif
