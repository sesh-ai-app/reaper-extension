// Starting a Socket.IO attempt while the previous connection is still closing.
//
// Requirement 17.6: after `expired_token` the extension makes one reconnection attempt
// with no backoff. The server drops the socket after sending the code, so the attempt
// is usually requested while the old transport is still open, and
// `SocketIoConnection::open` used to answer that with false, which the Transport Client
// treats as a failed attempt and backs off 500 ms. transport/socket_io_attempt_start.h
// is the sequence `open` now runs. It is tested here over a fake library with an io
// thread of its own, because the Catch2 suite builds no Socket.IO client.
//
// The fake keeps the two library behaviours the sequence depends on: posted work runs
// on the io thread only while a connection loop is running, and the library's close
// marks the transport as no longer open as soon as it is called.
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <auth/secret_string.h>
#include <transport/socket_io_attempt_start.h>
#include <transport/transport_client.h>

using sesh_ai::auth::secret_string;
using sesh_ai::transport::AccessTokenSource;
using sesh_ai::transport::ConnectionStatePresenter;
using sesh_ai::transport::HandshakeAuth;
using sesh_ai::transport::ProjectContextSnapshotPublisher;
using sesh_ai::transport::SecureEndpoint;
using sesh_ai::transport::SocketConnection;
using sesh_ai::transport::SocketIoAttemptSteps;
using sesh_ai::transport::TransportClient;
using sesh_ai::transport::connection_state;
using sesh_ai::transport::connection_status;
using sesh_ai::transport::producer_action;
using sesh_ai::transport::secure_endpoint_for_host;
using sesh_ai::transport::start_socket_io_attempt;
using sesh_ai::transport::token_refresh_outcome;

namespace {

	// The library as `start_socket_io_attempt` sees it, with a real second thread
	// standing in for the io thread.
	class FakeSocketIoLibrary {
	public:
		FakeSocketIoLibrary()
			: io_thread_{[this] { run_io_thread(); }}
		{
		}

		~FakeSocketIoLibrary()
		{
			{
				const std::lock_guard<std::mutex> lock{mutex_};
				is_stopping_ = true;
			}

			work_available_.notify_all();
			io_thread_.join();
		}

		FakeSocketIoLibrary(const FakeSocketIoLibrary&) = delete;
		FakeSocketIoLibrary& operator=(const FakeSocketIoLibrary&) = delete;

		// The transport is open and its loop is running, as after an accepted
		// handshake.
		void open_transport_with_loop_running()
		{
			const std::lock_guard<std::mutex> lock{mutex_};
			is_transport_open_ = true;
			is_loop_running_ = true;
		}

		// The library's connection state still read as open at the first check,
		// but the loop ended before reaching any posted work: the server closed the
		// transport just then.
		void open_transport_whose_loop_ends_before_the_close_runs()
		{
			const std::lock_guard<std::mutex> lock{mutex_};
			is_transport_open_ = true;
			is_loop_running_ = false;
			transport_closes_after_first_read_ = true;
		}

		// Open, with a loop that never runs posted work. Not something the library
		// does; it is what the wait's limit exists for.
		void open_transport_with_loop_stuck()
		{
			const std::lock_guard<std::mutex> lock{mutex_};
			is_transport_open_ = true;
			is_loop_running_ = false;
		}

		SocketIoAttemptSteps steps()
		{
			SocketIoAttemptSteps attempt_steps;

			attempt_steps.transport_is_open = [this] { return read_transport_is_open(); };
			attempt_steps.post_to_io_thread = [this](std::function<void()> work) { post(std::move(work)); };
			attempt_steps.close_at_request = [this] { close_at_request(); };
			attempt_steps.prepare_handshake = [this] { record("prepare handshake"); };
			attempt_steps.connect = [this] { connect(); };

			return attempt_steps;
		}

		// Blocks until the io thread has run everything it can run.
		void wait_until_posted_work_has_run()
		{
			std::unique_lock<std::mutex> lock{mutex_};
			io_thread_idle_.wait(lock, [this] {
				return !is_running_work_ && (queued_work_.empty() || !is_loop_running_);
			});
		}

		std::vector<std::string> events()
		{
			const std::lock_guard<std::mutex> lock{mutex_};
			return events_;
		}

		std::size_t queued_work_count()
		{
			const std::lock_guard<std::mutex> lock{mutex_};
			return queued_work_.size();
		}

		std::size_t count_of(const std::string& event)
		{
			const std::vector<std::string> recorded = events();
			return static_cast<std::size_t>(std::count(recorded.begin(), recorded.end(), event));
		}

		std::ptrdiff_t position_of(const std::string& event)
		{
			const std::vector<std::string> recorded = events();
			const auto found = std::find(recorded.begin(), recorded.end(), event);
			return found == recorded.end() ? -1 : found - recorded.begin();
		}

	private:
		bool read_transport_is_open()
		{
			const std::lock_guard<std::mutex> lock{mutex_};
			const bool is_open = is_transport_open_;

			if (transport_closes_after_first_read_) {
				transport_closes_after_first_read_ = false;
				is_transport_open_ = false;
			}

			return is_open;
		}

		void post(std::function<void()> work)
		{
			{
				const std::lock_guard<std::mutex> lock{mutex_};
				queued_work_.push_back(std::move(work));
			}

			work_available_.notify_all();
		}

		// Like `sio::client::close`: the client stops reading as open at once.
		void close_at_request()
		{
			record("close");

			const std::lock_guard<std::mutex> lock{mutex_};
			is_transport_open_ = false;
		}

		// Like `sio::client::connect`: it starts a loop, which runs whatever was
		// posted while none was running.
		void connect()
		{
			record("connect");

			{
				const std::lock_guard<std::mutex> lock{mutex_};
				is_loop_running_ = true;
			}

			work_available_.notify_all();
		}

		void record(std::string event)
		{
			const std::lock_guard<std::mutex> lock{mutex_};
			events_.push_back(std::move(event));
		}

		void run_io_thread()
		{
			std::unique_lock<std::mutex> lock{mutex_};

			while (true) {
				work_available_.wait(lock, [this] {
					return is_stopping_ || (is_loop_running_ && !queued_work_.empty());
				});

				if (is_stopping_) {
					return;
				}

				std::function<void()> work = std::move(queued_work_.front());
				queued_work_.pop_front();
				is_running_work_ = true;
				lock.unlock();
				work();
				lock.lock();
				is_running_work_ = false;
				io_thread_idle_.notify_all();
			}
		}

		std::mutex mutex_;
		std::condition_variable work_available_;
		std::condition_variable io_thread_idle_;
		std::deque<std::function<void()>> queued_work_;
		std::vector<std::string> events_;
		bool is_transport_open_ = false;
		bool is_loop_running_ = false;
		bool transport_closes_after_first_read_ = false;
		bool is_running_work_ = false;
		bool is_stopping_ = false;

		// Last, so it starts after everything it reads is constructed.
		std::thread io_thread_;
	};

	// `SocketIoConnection::open` over the fake: the same sequence, without the
	// library.
	class FakeLibrarySocketConnection final : public SocketConnection {
	public:
		explicit FakeLibrarySocketConnection(FakeSocketIoLibrary& library)
			: library_{library}
		{
		}

		bool open(const SecureEndpoint&, const HandshakeAuth&) override
		{
			++open_count;

			return start_socket_io_attempt(library_.steps());
		}

		void close() override {}

		void send_envelope(std::string, std::string) override {}

		std::size_t open_count = 0;

	private:
		FakeSocketIoLibrary& library_;
	};

	class StaticAccessTokenSource final : public AccessTokenSource {
	public:
		std::optional<secret_string> current_access_token() override
		{
			return secret_string{"example-access-token"};
		}

		token_refresh_outcome refresh_access_token() override
		{
			token_refresh_outcome outcome;
			outcome.succeeded = true;
			return outcome;
		}
	};

	class AcceptingSnapshotPublisher final : public ProjectContextSnapshotPublisher {
	public:
		bool publish_project_context_snapshot() override { return true; }
	};

	class IgnoringStatePresenter final : public ConnectionStatePresenter {
	public:
		void present_connection_status(const connection_status&) override {}
	};

}

TEST_CASE("an attempt with no transport open posts the preparation and connects once", "[transport][socket_io_attempt_start]")
{
	FakeSocketIoLibrary library;

	CHECK(start_socket_io_attempt(library.steps()));

	library.wait_until_posted_work_has_run();

	CHECK(library.count_of("close") == 0);
	CHECK(library.count_of("connect") == 1);
	CHECK(library.count_of("prepare handshake") == 1);
}

TEST_CASE("a transport still open is closed on the io thread before the one connect", "[transport][socket_io_attempt_start]")
{
	FakeSocketIoLibrary library;
	library.open_transport_with_loop_running();

	CHECK(start_socket_io_attempt(library.steps()));

	library.wait_until_posted_work_has_run();

	CHECK(library.count_of("close") == 1);
	CHECK(library.count_of("connect") == 1);
	CHECK(library.count_of("prepare handshake") == 1);

	// The connect came after the close had run, so the library's connect joins the
	// closing loop rather than finding a transport open and doing nothing.
	CHECK(library.position_of("close") < library.position_of("connect"));
}

TEST_CASE("a loop that ended before the posted close ran does not hold up the attempt", "[transport][socket_io_attempt_start]")
{
	FakeSocketIoLibrary library;
	library.open_transport_whose_loop_ends_before_the_close_runs();

	// Generous, so that a pass here means the wait noticed the transport had closed
	// rather than running out.
	const auto started_at = std::chrono::steady_clock::now();
	CHECK(start_socket_io_attempt(library.steps(), std::chrono::seconds{30}));
	CHECK(std::chrono::steady_clock::now() - started_at < std::chrono::seconds{5});

	library.wait_until_posted_work_has_run();

	CHECK(library.count_of("connect") == 1);

	// The close waited for the loop the connect started, and ran there ahead of the
	// preparation.
	REQUIRE(library.count_of("close") == 1);
	REQUIRE(library.count_of("prepare handshake") == 1);
	CHECK(library.position_of("close") < library.position_of("prepare handshake"));
}

TEST_CASE("a close that never runs gives up within the limit and starts nothing", "[transport][socket_io_attempt_start]")
{
	FakeSocketIoLibrary library;
	library.open_transport_with_loop_stuck();

	CHECK_FALSE(start_socket_io_attempt(library.steps(), std::chrono::milliseconds{50}, std::chrono::milliseconds{5}));

	CHECK(library.count_of("connect") == 0);

	// Only the close is queued. Nothing of the attempt was posted behind it.
	CHECK(library.queued_work_count() == 1);
}

TEST_CASE("expired_token while the old transport is open is one reconnection with no backoff", "[transport][socket_io_attempt_start]")
{
	FakeSocketIoLibrary library;
	FakeLibrarySocketConnection socket_connection{library};
	StaticAccessTokenSource access_token_source;
	AcceptingSnapshotPublisher snapshot_publisher;
	IgnoringStatePresenter state_presenter;
	TransportClient client{
		*secure_endpoint_for_host("sesh.example"),
		socket_connection,
		access_token_source,
		snapshot_publisher,
		state_presenter
	};

	REQUIRE(client.connect());
	library.wait_until_posted_work_has_run();
	client.on_connected();
	REQUIRE(client.state() == connection_state::connected);

	// The server has sent `error:authentication` and not yet dropped the socket.
	library.open_transport_with_loop_running();

	client.on_disconnected("expired_token");

	library.wait_until_posted_work_has_run();

	// One attempt, started now, with nothing scheduled behind it.
	CHECK(socket_connection.open_count == 2);
	CHECK(library.count_of("connect") == 2);
	CHECK(library.count_of("close") == 1);
	CHECK_FALSE(client.time_until_reconnection().has_value());
	CHECK(client.state() == connection_state::reconnecting);
	CHECK(client.status().required_producer_action == producer_action::none);
}
