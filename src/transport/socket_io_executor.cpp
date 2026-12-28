// The asio half of transport/socket_io_executor.h. See that header for why this is the
// only translation unit in the extension that includes asio.

#include <transport/socket_io_executor.h>

#include <asio/io_context.hpp>
#include <asio/post.hpp>

#include <utility>

namespace sesh_ai::transport {

	SocketIoExecutor::SocketIoExecutor()
		: io_context_{std::make_unique<asio::io_context>()}
	{
	}

	SocketIoExecutor::~SocketIoExecutor() = default;

	asio::io_context* SocketIoExecutor::io_context() const
	{
		return io_context_.get();
	}

	void SocketIoExecutor::post(std::function<void()> work)
	{
		asio::post(*io_context_, std::move(work));
	}

}
