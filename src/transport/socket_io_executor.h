// The `io_context` the Socket.IO client runs on, and the one way onto its thread.
//
// Task 35.1 found that `sio::socket::emit` is not safe to call from any thread but the
// library's io thread (DEPENDENCIES.md, "What the pinned commit does with TLS and
// threads"). The library accepts an `io_context` through `sio::client_options`, and
// whoever owns that `io_context` can post work that runs on the io thread. This class is
// that owner. `SocketIoConnection` constructs the client with `io_context()` and posts
// every send, close, and handshake preparation through `post`.
//
// It is its own translation unit because asio is. The pinned asio, 1.11, names
// `std::result_of`, which C++20 removed, and the extension is compiled as C++20 for
// CEF's sake. socket_io_executor.cpp is the only file in the extension that includes
// asio, and CMakeLists.txt gives that one file asio's include directory and the
// definitions that put `result_of` back. Nothing else is compiled with them, and this
// header includes no asio.
//
// Three rules from 35.1 apply to what is posted here:
//
//   - The `io_context` must outlive the client. `SocketIoConnection` declares this
//     object before the client, so it is destroyed after it.
//   - Work posted while no connection loop is running waits for the next `connect`,
//     which starts one. Anything posted has to be correct when it runs late, so a
//     posted send checks the connection when it runs, not when it was posted.
//   - Work still queued when this object is destroyed is destroyed without running.

#ifndef SESH_AI_TRANSPORT_SOCKET_IO_EXECUTOR_H
#define SESH_AI_TRANSPORT_SOCKET_IO_EXECUTOR_H

#include <functional>
#include <memory>

// asio's own type, named here without including asio. sio_client.h forward-declares it
// the same way for `sio::client_options::io_context`.
namespace asio {
	class io_context;
}

namespace sesh_ai::transport {

	class SocketIoExecutor final {
	public:
		SocketIoExecutor();
		~SocketIoExecutor();

		SocketIoExecutor(const SocketIoExecutor&) = delete;
		SocketIoExecutor& operator=(const SocketIoExecutor&) = delete;
		SocketIoExecutor(SocketIoExecutor&&) = delete;
		SocketIoExecutor& operator=(SocketIoExecutor&&) = delete;

		// For `sio::client_options::io_context`.
		asio::io_context* io_context() const;

		// Runs `work` on the io thread, in the order posted. Safe from any thread. Never
		// runs it on the calling thread, even when that is the io thread.
		void post(std::function<void()> work);

	private:
		std::unique_ptr<asio::io_context> io_context_;
	};

}

#endif
