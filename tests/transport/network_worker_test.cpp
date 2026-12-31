// The Network Worker loop: examples from the design's testing table (task 41.8,
// requirements 17.6, 17.11, 17.15, 28.5, 29.4, 29.5, 29.6, 29.8).
//
// Each case drives the loop over the real components with recorders behind them
// (tests/transport/network_worker_test_doubles.h), one pass at a time, with a clock that
// moves only when the case moves it. The properties are in
// network_worker_property_test.cpp; these are the specific cases the testing table names,
// plus the order of one pass and the shut down item.
#if __has_include(<nlohmann/json.hpp>)

#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include "network_worker_test_doubles.h"

#include <auth/token_manager.h>
#include <entry/extension_settings.h>
#include <transport/network_worker.h>
#include <transport/network_worker_inbox_items.h>
#include <transport/transport_client.h>
#include <ui/bridge_publishers.h>
#include <ui/sign_in_view.h>

using sesh_ai::auth::authentication_state;
using sesh_ai::entry::SettingProblem;
using sesh_ai::entry::SettingProblemKind;
using sesh_ai::tests::NetworkWorkerHarness;
using sesh_ai::tests::successful_token_response;
using sesh_ai::transport::BeginSignInItem;
using sesh_ai::transport::CertificateRefusedItem;
using sesh_ai::transport::InboundEnvelopeTextItem;
using sesh_ai::transport::OutboundEnvelopeItem;
using sesh_ai::transport::ShutDownItem;
using sesh_ai::transport::SignOutItem;
using sesh_ai::transport::SocketConnectedItem;
using sesh_ai::transport::SocketDisconnectedItem;
using sesh_ai::transport::connection_state;
using sesh_ai::transport::inbox_post_outcome;
using sesh_ai::transport::producer_action;
using sesh_ai::transport::sign_in_abandonment_delay;
using sesh_ai::ui::SignInNavigationKind;
using sesh_ai::ui::SignInViewState;

namespace {

	// Signed in, and the handshake the sign-in started was accepted.
	void sign_in_and_connect(NetworkWorkerHarness& harness)
	{
		harness.sign_in();
		harness.accept_handshake();

		REQUIRE(harness.token_manager.state() == authentication_state::signed_in);
		REQUIRE(harness.transport_client.state() == connection_state::connected);
	}

	std::vector<SettingProblem> one_setting_problem()
	{
		SettingProblem problem;

		problem.kind = SettingProblemKind::missing;
		problem.setting_name = sesh_ai::entry::server_host_setting_name;

		return {problem};
	}

}

// ---------------------------------------------------------------------------
// Requirement 29.4 — what fails validation goes nowhere
// ---------------------------------------------------------------------------

TEST_CASE("inbound text that fails to decode or validate pushes nothing onto the inbound queue", "[transport][network_worker]")
{
	NetworkWorkerHarness harness;

	sign_in_and_connect(harness);

	nlohmann::json invalid_payload = nlohmann::json::object();
	invalid_payload["invalid"] = true;

	harness.post(InboundEnvelopeTextItem{"this is not JSON"});
	harness.post(InboundEnvelopeTextItem{NetworkWorkerHarness::inbound_envelope_text("stream:error", invalid_payload, "request-1")});
	harness.run_until_inbox_is_empty();

	CHECK(harness.inbound_queue.drain().empty());
	CHECK(harness.log_lines_containing("Refused an inbound").size() == 2);

	// Refused as requirement 4.3 says: answered with an error, once per refusal.
	CHECK(harness.record.count_of("socket send error:validation") == 2);
}

TEST_CASE("an outbound envelope that fails validation is not emitted, and the log names its type", "[transport][network_worker]")
{
	NetworkWorkerHarness harness;

	sign_in_and_connect(harness);

	harness.post(OutboundEnvelopeItem{NetworkWorkerHarness::outbound_envelope("state:prompt", "request-1", true)});
	harness.run_until_inbox_is_empty();

	CHECK(harness.socket_connection.sent_envelope_types.empty());

	const std::vector<std::string> lines = harness.log_lines_containing("Did not send an outbound state:prompt envelope");

	REQUIRE(lines.size() == 1);
	CHECK(lines.front().find("the test marked this payload invalid") != std::string::npos);
}

TEST_CASE("a valid outbound envelope is encoded and emitted while connected", "[transport][network_worker]")
{
	NetworkWorkerHarness harness;

	sign_in_and_connect(harness);

	harness.post(OutboundEnvelopeItem{NetworkWorkerHarness::outbound_envelope("state:prompt", "request-1")});
	harness.run_until_inbox_is_empty();

	REQUIRE(harness.socket_connection.sent_envelope_texts.size() == 1);

	const nlohmann::json sent = nlohmann::json::parse(harness.socket_connection.sent_envelope_texts.front());

	CHECK(sent.at("type") == "state:prompt");
	CHECK(sent.at("requestId") == "request-1");
}

// ---------------------------------------------------------------------------
// Requirement 29.5 — the code reaches the Transport Client before the UI
// ---------------------------------------------------------------------------

TEST_CASE("error:authentication passes payload.code to on_disconnected before the envelope is pushed", "[transport][network_worker]")
{
	NetworkWorkerHarness harness;

	sign_in_and_connect(harness);

	nlohmann::json payload = nlohmann::json::object();
	payload["code"] = "duplicate_client_type";

	harness.post(InboundEnvelopeTextItem{NetworkWorkerHarness::inbound_envelope_text("error:authentication", payload)});
	harness.run_until_inbox_is_empty();

	// The code was classified: a duplicate holds for the producer and closes the socket.
	CHECK(harness.transport_client.is_holding_for_session_conflict());

	const std::size_t close_index = harness.record.index_of("socket close");
	const std::size_t push_index = harness.record.index_of("inbound push error:authentication");

	REQUIRE(push_index < harness.record.events.size());
	CHECK(close_index < push_index);

	const std::vector<sesh_ai::transport::InboundEnvelope> pushed = harness.inbound_queue.drain();

	REQUIRE(pushed.size() == 1);
	CHECK(pushed.front().payload.at("code") == "duplicate_client_type");
}

// ---------------------------------------------------------------------------
// Requirement 29.6 — no envelope is replayed into a later connection
// ---------------------------------------------------------------------------

TEST_CASE("an envelope while disconnected or reconnecting is dropped with one line and never emitted", "[transport][network_worker]")
{
	NetworkWorkerHarness harness;

	// Disconnected: never connected at all.
	harness.post(OutboundEnvelopeItem{NetworkWorkerHarness::outbound_envelope("state:prompt", "while-disconnected")});
	harness.run_until_inbox_is_empty();

	CHECK(harness.log_lines_containing("Dropped an outbound state:prompt envelope").size() == 1);

	sign_in_and_connect(harness);

	// Reconnecting: the socket dropped and a reconnection is scheduled.
	harness.post(SocketDisconnectedItem{});
	harness.run_until_inbox_is_empty();

	REQUIRE(harness.transport_client.state() == connection_state::reconnecting);

	harness.post(OutboundEnvelopeItem{NetworkWorkerHarness::outbound_envelope("state:prompt", "while-reconnecting")});
	harness.run_until_inbox_is_empty();

	CHECK(harness.log_lines_containing("Dropped an outbound state:prompt envelope").size() == 2);

	// The reconnection is made and accepted, and nothing waiting is sent into it.
	harness.clock.advance(std::chrono::minutes{1});
	harness.run_pass();
	harness.accept_handshake();

	REQUIRE(harness.transport_client.state() == connection_state::connected);
	CHECK(harness.socket_connection.sent_envelope_texts.empty());
}

// ---------------------------------------------------------------------------
// Requirement 29.8 — no connection without a usable token
// ---------------------------------------------------------------------------

TEST_CASE("no connect while the Token Manager holds no usable token, and connect once a sign-in completes", "[transport][network_worker]")
{
	NetworkWorkerHarness harness;

	// Signed out: time passes and socket events arrive, and nothing opens a socket.
	harness.post(SocketDisconnectedItem{});
	harness.post(SignOutItem{});
	harness.run_until_inbox_is_empty();
	harness.clock.advance(std::chrono::hours{1});
	harness.run_pass();

	CHECK(harness.socket_connection.open_count() == 0);

	// A sign-in whose exchange fails holds no token either.
	harness.post(BeginSignInItem{});
	harness.run_until_inbox_is_empty();
	harness.post_redirect(NetworkWorkerHarness::redirect_url(harness.presented_state_nonce(), std::string{"code"}, std::nullopt));
	harness.run_until_inbox_is_empty();

	REQUIRE(harness.token_manager.state() == authentication_state::failed);
	CHECK(harness.socket_connection.open_count() == 0);

	// A sign-in that completes with tokens connects, once.
	harness.sign_in();

	REQUIRE(harness.token_manager.state() == authentication_state::signed_in);
	CHECK(harness.socket_connection.open_count() == 1);
	CHECK(harness.socket_connection.presented_tokens.front() == sesh_ai::tests::example_access_token);
}

// ---------------------------------------------------------------------------
// Requirement 17.6 — one reconnection attempt for an expired token, with no delay
// ---------------------------------------------------------------------------

TEST_CASE("expired_token then the close notification schedules exactly one attempt with no delay", "[transport][network_worker]")
{
	NetworkWorkerHarness harness;

	sign_in_and_connect(harness);

	REQUIRE(harness.socket_connection.open_count() == 1);

	harness.token_endpoint.scripted_responses.push_back(
		successful_token_response(3600, sesh_ai::tests::example_rotated_access_token)
	);

	nlohmann::json payload = nlohmann::json::object();
	payload["code"] = "expired_token";

	harness.post(InboundEnvelopeTextItem{NetworkWorkerHarness::inbound_envelope_text("error:authentication", payload)});
	harness.run_pass();

	// The retry was made in that same pass, with the refreshed token and no delay.
	REQUIRE(harness.socket_connection.open_count() == 2);
	CHECK(harness.socket_connection.presented_tokens.back() == sesh_ai::tests::example_rotated_access_token);

	// The drop's own close notification schedules nothing more.
	harness.post(SocketDisconnectedItem{});
	harness.run_until_inbox_is_empty();

	CHECK(harness.socket_connection.open_count() == 2);
	CHECK_FALSE(harness.transport_client.time_until_reconnection().has_value());

	harness.clock.advance(std::chrono::minutes{5});
	harness.run_pass();

	CHECK(harness.socket_connection.open_count() == 2);

	// The producer sees reconnecting and no error.
	CHECK(harness.transport_client.state() == connection_state::reconnecting);
	CHECK(harness.transport_client.status().required_producer_action == producer_action::none);

	// The next connection's drop is a drop again.
	harness.accept_handshake();
	harness.post(SocketDisconnectedItem{});
	harness.run_until_inbox_is_empty();

	CHECK(harness.transport_client.time_until_reconnection().has_value());
}

// ---------------------------------------------------------------------------
// Connection lines — one per change, host only, no token
// ---------------------------------------------------------------------------

TEST_CASE("the worker writes one line when the socket connects, drops, and has a reconnection scheduled", "[transport][network_worker]")
{
	NetworkWorkerHarness harness;
	sign_in_and_connect(harness);

	const std::vector<std::string> connected = harness.log_lines_containing("Connected to the server");
	REQUIRE(connected.size() == 1);
	CHECK(connected.front() == "Connected to the server at sesh-ai.example.invalid.");

	harness.post(SocketDisconnectedItem{});
	harness.run_until_inbox_is_empty();

	const std::vector<std::string> disconnected = harness.log_lines_containing("Disconnected from the server");
	REQUIRE(disconnected.size() == 1);
	CHECK(disconnected.front() == "Disconnected from the server at sesh-ai.example.invalid: network_or_timeout.");

	const std::vector<std::string> scheduled = harness.log_lines_containing("Scheduled a reconnection");
	REQUIRE(scheduled.size() == 1);
	const std::string expected_delay =
		" in " + std::to_string(harness.transport_client.status().reconnection_delay.count()) + " ms ";
	CHECK(scheduled.front().find(expected_delay) != std::string::npos);
	CHECK(scheduled.front().find("consecutive failed attempts: 1") != std::string::npos);

	// Passes that change nothing write nothing more.
	harness.run_pass();
	harness.run_pass();
	CHECK(harness.log_lines_containing("Scheduled a reconnection").size() == 1);
	CHECK(harness.log_lines_containing("Disconnected from the server").size() == 1);

	// The reconnection comes due, its handshake starts, and the server accepts it.
	harness.clock.advance(std::chrono::minutes{5});
	harness.run_pass();
	harness.accept_handshake();
	CHECK(harness.log_lines_containing("Connected to the server").size() == 2);

	for (const std::string& line : harness.log_lines) {
		CAPTURE(line);
		CHECK(line.find(sesh_ai::tests::example_access_token) == std::string::npos);
	}
}

TEST_CASE("a disconnect for an expired token names the server's code and schedules nothing", "[transport][network_worker]")
{
	NetworkWorkerHarness harness;
	sign_in_and_connect(harness);

	harness.token_endpoint.scripted_responses.push_back(
		successful_token_response(3600, sesh_ai::tests::example_rotated_access_token)
	);

	nlohmann::json payload = nlohmann::json::object();
	payload["code"] = "expired_token";
	harness.post(InboundEnvelopeTextItem{NetworkWorkerHarness::inbound_envelope_text("error:authentication", payload)});
	harness.run_until_inbox_is_empty();

	const std::vector<std::string> disconnected = harness.log_lines_containing("Disconnected from the server");
	REQUIRE(disconnected.size() == 1);
	CHECK(disconnected.front()
		== "Disconnected from the server at sesh-ai.example.invalid: invalid_or_expired_token (server code expired_token).");
	CHECK(harness.log_lines_containing("Scheduled a reconnection").empty());

	for (const std::string& line : harness.log_lines) {
		CAPTURE(line);
		CHECK(line.find(sesh_ai::tests::example_access_token) == std::string::npos);
		CHECK(line.find(sesh_ai::tests::example_rotated_access_token) == std::string::npos);
	}
}

// ---------------------------------------------------------------------------
// Requirement 17.11 — the 10-minute deadline
// ---------------------------------------------------------------------------

TEST_CASE("the sign-in deadline is the clock reading at begin_sign_in plus 10 minutes", "[transport][network_worker]")
{
	NetworkWorkerHarness harness;

	harness.clock.advance(std::chrono::milliseconds{1234});

	const auto begun_at = harness.clock.now();

	harness.post(BeginSignInItem{});
	harness.run_until_inbox_is_empty();

	REQUIRE(harness.token_manager.state() == authentication_state::awaiting_redirect);
	REQUIRE(harness.loop.sign_in_deadline().has_value());
	CHECK(*harness.loop.sign_in_deadline() == begun_at + sign_in_abandonment_delay);

	// And the pass ended waiting for it.
	REQUIRE_FALSE(harness.waits.empty());
	CHECK(harness.waits.back() == begun_at + sign_in_abandonment_delay);
}

TEST_CASE("a redirect handled one second after the deadline is not exchanged", "[transport][network_worker]")
{
	NetworkWorkerHarness harness;

	harness.token_endpoint.scripted_responses.push_back(successful_token_response());
	harness.post(BeginSignInItem{});
	harness.run_until_inbox_is_empty();

	const std::string nonce = harness.presented_state_nonce();

	harness.clock.advance(sign_in_abandonment_delay + std::chrono::seconds{1});
	harness.post_redirect(NetworkWorkerHarness::redirect_url(nonce, std::string{"example-code"}, std::nullopt));
	harness.run_until_inbox_is_empty();

	CHECK(harness.token_endpoint.received_requests.empty());
	CHECK(harness.token_manager.state() == authentication_state::signed_out);
	CHECK_FALSE(harness.loop.sign_in_deadline().has_value());
	CHECK(harness.socket_connection.open_count() == 0);

	// The abandonment came before the redirect was handled, and dismissed the page.
	CHECK(harness.record.index_of("login page dismiss") < harness.record.events.size());
}

TEST_CASE("a redirect handled one second before the deadline is exchanged", "[transport][network_worker]")
{
	NetworkWorkerHarness harness;

	harness.token_endpoint.scripted_responses.push_back(successful_token_response());
	harness.post(BeginSignInItem{});
	harness.run_until_inbox_is_empty();

	harness.clock.advance(sign_in_abandonment_delay - std::chrono::seconds{1});
	harness.post_redirect(NetworkWorkerHarness::redirect_url(harness.presented_state_nonce(), std::string{"example-code"}, std::nullopt));
	harness.run_until_inbox_is_empty();

	CHECK(harness.token_endpoint.authorization_code_grant_count() == 1);
	CHECK(harness.token_manager.state() == authentication_state::signed_in);
	CHECK_FALSE(harness.loop.sign_in_deadline().has_value());
}

// ---------------------------------------------------------------------------
// Requirement 17.15 — a redirect with no sign-in pending
// ---------------------------------------------------------------------------

TEST_CASE("a redirect while signed in leaves signed_in and returns the panel to the application", "[transport][network_worker]")
{
	NetworkWorkerHarness harness;

	sign_in_and_connect(harness);

	const std::size_t requests_before = harness.token_endpoint.received_requests.size();

	// Drained so the assertion below is about this redirect.
	harness.sign_in_slot.take_pending_navigation();

	harness.post_redirect(NetworkWorkerHarness::redirect_url(std::string{"any-state"}, std::string{"a-code-from-a-link"}, std::nullopt));
	harness.run_until_inbox_is_empty();

	CHECK(harness.token_endpoint.received_requests.size() == requests_before);
	CHECK(harness.token_manager.state() == authentication_state::signed_in);
	CHECK(harness.transport_client.state() == connection_state::connected);

	const std::optional<sesh_ai::ui::PendingSignInNavigation> navigation = harness.sign_in_slot.take_pending_navigation();

	REQUIRE(navigation.has_value());
	CHECK(navigation->kind == SignInNavigationKind::return_to_application);
}

// ---------------------------------------------------------------------------
// Requirement 28.5 — a setting problem starts nothing
// ---------------------------------------------------------------------------

TEST_CASE("with a setting problem reported, no begin_sign_in and no connect", "[transport][network_worker]")
{
	NetworkWorkerHarness harness{one_setting_problem()};

	harness.post(BeginSignInItem{});
	harness.post(BeginSignInItem{});
	harness.run_until_inbox_is_empty();
	harness.clock.advance(std::chrono::hours{1});
	harness.run_pass();

	CHECK(harness.login_page.presented_urls.empty());
	CHECK(harness.record.count_of("login page present") == 0);
	CHECK(harness.token_manager.state() == authentication_state::signed_out);
	CHECK(harness.socket_connection.open_count() == 0);
	CHECK(harness.log_lines_containing("Did not start a sign-in: Sesh AI is not configured").size() == 2);

	const std::optional<sesh_ai::ui::SignInView> view = harness.sign_in_slot.take_pending_view();

	REQUIRE(view.has_value());
	CHECK(view->state == SignInViewState::not_configured);
}

// ---------------------------------------------------------------------------
// The worker's own gate on begin sign-in (requirements 17.10, 28.5)
// ---------------------------------------------------------------------------

TEST_CASE("begin sign-in is refused unless the Token Manager is signed_out or failed", "[transport][network_worker]")
{
	NetworkWorkerHarness harness;

	harness.post(BeginSignInItem{});
	harness.post(BeginSignInItem{});
	harness.run_until_inbox_is_empty();

	// The second one raced the first and found awaiting_redirect.
	CHECK(harness.login_page.presented_urls.size() == 1);
	CHECK(harness.log_lines_containing("the Token Manager is awaiting_redirect").size() == 1);

	harness.post(SignOutItem{});
	harness.post(BeginSignInItem{});
	harness.run_until_inbox_is_empty();

	CHECK(harness.login_page.presented_urls.size() == 2);
}

// ---------------------------------------------------------------------------
// One pass, and the sign-in view
// ---------------------------------------------------------------------------

TEST_CASE("each pass handles at most one item and waits only when the inbox is empty", "[transport][network_worker]")
{
	NetworkWorkerHarness harness;

	harness.post(CertificateRefusedItem{"first"});
	harness.post(CertificateRefusedItem{"second"});

	harness.run_pass();

	CHECK(harness.log_lines == std::vector<std::string>{"first"});
	CHECK(harness.waits.empty());

	harness.run_pass();

	CHECK(harness.log_lines == std::vector<std::string>{"first", "second"});

	// Nothing is scheduled while signed out and disconnected, so the wait has no timeout.
	REQUIRE(harness.waits.size() == 1);
	CHECK_FALSE(harness.waits.front().has_value());
}

TEST_CASE("the sign-in view is published when it changes and not otherwise", "[transport][network_worker]")
{
	NetworkWorkerHarness harness;

	harness.run_pass();

	std::optional<sesh_ai::ui::SignInView> view = harness.sign_in_slot.take_pending_view();

	REQUIRE(view.has_value());
	CHECK(view->state == SignInViewState::signed_out);

	harness.post(CertificateRefusedItem{"nothing to do with sign-in"});
	harness.run_pass();

	CHECK_FALSE(harness.sign_in_slot.take_pending_view().has_value());

	harness.post(BeginSignInItem{});
	harness.run_pass();

	view = harness.sign_in_slot.take_pending_view();

	REQUIRE(view.has_value());
	CHECK(view->state == SignInViewState::awaiting_sign_in);

	// A cancel on the login page shows the cancelled reason.
	harness.post_redirect(NetworkWorkerHarness::redirect_url(harness.presented_state_nonce(), std::nullopt, std::string{"access_denied"}));
	harness.run_pass();

	view = harness.sign_in_slot.take_pending_view();

	REQUIRE(view.has_value());
	CHECK(view->state == SignInViewState::failed);
	REQUIRE(view->failure_reason.has_value());
	CHECK(view->failure_reason->failure == sesh_ai::auth::sign_in_failure::cancelled_or_refused);
}

TEST_CASE("shut down cancels the token exchange, shuts the Transport Client down, and ends the loop", "[transport][network_worker]")
{
	NetworkWorkerHarness harness;

	sign_in_and_connect(harness);

	harness.post(ShutDownItem{});

	CHECK_FALSE(harness.run_pass());
	CHECK(harness.loop.has_shut_down());
	CHECK(harness.transport_client.has_shut_down());

	// The completion slot was cancelled: an exchange begun now completes at once.
	const auto identifier = harness.completion_slot.begin_exchange();

	CHECK(harness.completion_slot.wait_for_completion(identifier).source
		== sesh_ai::auth::token_exchange_completion_source::teardown_cancel);

	// A late post is dropped by the closed inbox and no later pass does anything.
	CHECK(harness.inbox.post(SocketConnectedItem{}) == inbox_post_outcome::dropped_after_close);
	CHECK_FALSE(harness.run_pass());
}

#endif
