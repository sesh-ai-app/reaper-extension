// The Network Worker's thread (task 41.4, requirements 1.2, 22.1, 29.9, 29.11).
//
// These cases start and stop a real thread. The loop it runs is the production loop over
// the real components with recorders behind them (network_worker_test_doubles.h). The
// one seam that differs from those tests is the inbox wait, which here is the inbox's own
// blocking wait with no deadline, so the thread sleeps between items instead of spinning.
// Nothing scheduled is under test here, so no deadline is needed.
//
// The recorders are not thread-safe. Each case reads what the worker wrote only after
// `stop` has joined it, or before `start`, which is what makes those reads safe.
#if __has_include(<nlohmann/json.hpp>)
#include <atomic>
#include <chrono>
#include <cstddef>
#include <future>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "network_worker_test_doubles.h"

#include <auth/token_exchange_completion_slot.h>
#include <auth/token_manager.h>
#include <transport/network_worker.h>
#include <transport/network_worker_inbox.h>
#include <transport/network_worker_inbox_items.h>
#include <transport/network_worker_thread.h>

using sesh_ai::auth::token_endpoint_request;
using sesh_ai::auth::token_endpoint_response;
using sesh_ai::auth::token_exchange_completion;
using sesh_ai::auth::token_exchange_completion_source;
using sesh_ai::auth::token_exchange_identifier;
using sesh_ai::auth::TokenExchangeCompletionSlot;
using sesh_ai::tests::NetworkWorkerHarness;
using sesh_ai::tests::TestNetworkWorkerLoop;
using sesh_ai::transport::BeginSignInItem;
using sesh_ai::transport::inbox_post_outcome;
using sesh_ai::transport::network_worker_start_outcome;
using sesh_ai::transport::network_worker_stop_outcome;
using sesh_ai::transport::network_worker_time_point;
using sesh_ai::transport::NetworkWorkerInbox;
using sesh_ai::transport::NetworkWorkerSettings;
using sesh_ai::transport::NetworkWorkerThread;
using sesh_ai::transport::SignOutItem;

namespace {

	// A second loop over the harness's components, with the inbox's own blocking wait.
	// The harness's loop is never run in these cases once this one exists.
	struct ThreadedWorker {
		explicit ThreadedWorker(NetworkWorkerHarness& harness)
			: loop{
				harness.inbox,
				harness.transport_client,
				harness.token_manager,
				harness.envelope_codec,
				harness.inbound_queue,
				harness.sign_in_slot,
				harness.completion_slot,
				make_settings(harness)
			},
			thread{loop, harness.inbox, harness.completion_slot, [this](std::string_view line) { log_lines.emplace_back(line); }}
		{
		}

		NetworkWorkerSettings make_settings(NetworkWorkerHarness& harness)
		{
			NetworkWorkerSettings settings;

			settings.write_log_line = [this](std::string_view line) { log_lines.emplace_back(line); };
			settings.read_clock = harness.clock.reader();
			settings.wait_for_inbox = [&harness](std::optional<network_worker_time_point>) {
				harness.inbox.wait_for_item(std::nullopt);
			};

			return settings;
		}

		// Written on the worker; read only after the join.
		std::vector<std::string> log_lines;

		TestNetworkWorkerLoop loop;
		NetworkWorkerThread<TestNetworkWorkerLoop, NetworkWorkerInbox, TokenExchangeCompletionSlot> thread;
	};

	// A loop whose every run throws, for the exception guard.
	class AlwaysThrowingLoop {
	public:
		void run()
		{
			run_count.fetch_add(1);
			throw std::runtime_error{"scripted failure"};
		}

		bool has_shut_down() const { return false; }

		std::size_t handled_item_count() const { return 0; }

		std::atomic<int> run_count{0};
	};

}

TEST_CASE("Network Worker thread: stop while a token exchange is pending returns without waiting out the timeout", "[transport][network_worker_thread]")
{
	NetworkWorkerHarness harness;

	// The sign-in begins on the main thread, through the harness's own loop, before the
	// thread exists, so the state nonce can be read back without a race.
	harness.post(BeginSignInItem{});
	harness.run_until_inbox_is_empty();

	const std::string redirect = NetworkWorkerHarness::redirect_url(
		harness.presented_state_nonce(), std::string{"example-code"}, std::nullopt
	);

	// The exchange behaves as the CEF Token Endpoint does: begin an exchange in the slot
	// and wait on it. Nothing ever answers it except the teardown cancel.
	std::promise<void> exchange_pending;
	std::optional<token_exchange_completion_source> accepted_source;

	harness.token_endpoint.respond = [&](const token_endpoint_request&) {
		const token_exchange_identifier identifier = harness.completion_slot.begin_exchange();

		exchange_pending.set_value();

		token_exchange_completion completion = harness.completion_slot.wait_for_completion(identifier);

		accepted_source = completion.source;

		return std::move(completion.response);
	};

	ThreadedWorker worker{harness};

	REQUIRE(worker.thread.start() == network_worker_start_outcome::started);
	REQUIRE(worker.thread.is_running());

	harness.post_redirect(redirect);

	REQUIRE(exchange_pending.get_future().wait_for(std::chrono::seconds{5}) == std::future_status::ready);

	const auto stop_started = std::chrono::steady_clock::now();
	const network_worker_stop_outcome stopped = worker.thread.stop();
	const auto stop_duration = std::chrono::steady_clock::now() - stop_started;

	CHECK(stopped == network_worker_stop_outcome::joined);
	CHECK_FALSE(worker.thread.is_running());
	CHECK(stop_duration < std::chrono::seconds{5});

	REQUIRE(accepted_source.has_value());
	CHECK(*accepted_source == token_exchange_completion_source::teardown_cancel);
	CHECK(worker.loop.has_shut_down());
	CHECK_FALSE(worker.thread.has_abandoned_loop());
	CHECK(harness.token_endpoint.authorization_code_grant_count() == 1);
}

TEST_CASE("Network Worker thread: a post after stop is dropped and reaches no component", "[transport][network_worker_thread]")
{
	NetworkWorkerHarness harness;
	ThreadedWorker worker{harness};

	REQUIRE(worker.thread.start() == network_worker_start_outcome::started);
	REQUIRE(worker.thread.stop() == network_worker_stop_outcome::joined);

	const std::size_t handled_before = worker.loop.handled_item_count();
	const std::size_t events_before = harness.record.events.size();

	CHECK(harness.inbox.post(SignOutItem{}) == inbox_post_outcome::dropped_after_close);
	CHECK(harness.inbox.post(BeginSignInItem{}) == inbox_post_outcome::dropped_after_close);
	CHECK(harness.inbox.size() == 0);
	CHECK(worker.loop.handled_item_count() == handled_before);
	CHECK(harness.record.events.size() == events_before);

	// Only the shut down item was handled.
	CHECK(handled_before == 1);
}

TEST_CASE("Network Worker thread: stop is idempotent and safe without a start", "[transport][network_worker_thread]")
{
	NetworkWorkerHarness harness;
	ThreadedWorker worker{harness};

	CHECK(worker.thread.stop() == network_worker_stop_outcome::stopped_without_thread);
	CHECK(harness.inbox.is_closed());
	CHECK(worker.thread.stop() == network_worker_stop_outcome::already_stopped);
	CHECK(worker.thread.start() == network_worker_start_outcome::refused_after_stop);
	CHECK_FALSE(worker.thread.is_running());

	// The cancel is sticky, so an exchange begun after teardown completes at once.
	const token_exchange_identifier identifier = harness.completion_slot.begin_exchange();

	CHECK(harness.completion_slot.wait_for_completion(identifier).source == token_exchange_completion_source::teardown_cancel);
}

TEST_CASE("Network Worker thread: a second start while running changes nothing", "[transport][network_worker_thread]")
{
	NetworkWorkerHarness harness;
	ThreadedWorker worker{harness};

	REQUIRE(worker.thread.start() == network_worker_start_outcome::started);
	CHECK(worker.thread.start() == network_worker_start_outcome::already_started);
	CHECK(worker.thread.stop() == network_worker_stop_outcome::joined);
}

TEST_CASE("Network Worker thread: an exception does not leave the thread, and a repeat without progress ends it", "[transport][network_worker_thread]")
{
	NetworkWorkerInbox inbox;
	TokenExchangeCompletionSlot completion_slot;
	AlwaysThrowingLoop loop;
	std::vector<std::string> log_lines;

	NetworkWorkerThread<AlwaysThrowingLoop, NetworkWorkerInbox, TokenExchangeCompletionSlot> thread{
		loop, inbox, completion_slot, [&log_lines](std::string_view line) { log_lines.emplace_back(line); }
	};

	REQUIRE(thread.start() == network_worker_start_outcome::started);

	const auto give_up_by = std::chrono::steady_clock::now() + std::chrono::seconds{5};

	while (!thread.has_abandoned_loop() && std::chrono::steady_clock::now() < give_up_by) {
		std::this_thread::sleep_for(std::chrono::milliseconds{1});
	}

	REQUIRE(thread.has_abandoned_loop());
	CHECK(thread.stop() == network_worker_stop_outcome::joined);

	// Run once, resumed once, then given up on because no item was taken in between.
	CHECK(loop.run_count.load() == 2);
	REQUIRE(log_lines.size() == 2);
	CHECK(log_lines[0].find("scripted failure") != std::string::npos);
	CHECK(log_lines[0].find("carries on") != std::string::npos);
	CHECK(log_lines[1].find("has stopped") != std::string::npos);
}

#endif
