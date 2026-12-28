// The Network Worker loop's properties (tasks 41.5, 41.6, 41.7).
//
// Property 32: Network Worker — one owner, ordered handling.
// Property 33: Network Worker — the next wake is the earliest deadline.
// Property 37: Sign-in — a code is exchanged only for the pending sign-in.
//
// Each is driven through the loop over the real components and the recorders in
// tests/transport/network_worker_test_doubles.h. Catch2 in this build has no generator
// library, so the inputs come from a deterministically seeded xorshift source, the one
// the rest of the suite uses (`DeterministicBytes`, tests/daw/alias_store_test.cpp), and
// each property states its corpus guard so it cannot pass vacuously.
#if __has_include(<nlohmann/json.hpp>)

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include "network_worker_test_doubles.h"

#include <auth/pkce.h>
#include <auth/token_manager.h>
#include <transport/network_worker.h>
#include <transport/network_worker_inbox_items.h>
#include <transport/transport_client.h>

using sesh_ai::auth::authentication_state;
using sesh_ai::auth::token_endpoint_request;
using sesh_ai::auth::token_endpoint_response;
using sesh_ai::auth::token_grant;
using sesh_ai::tests::NetworkWorkerHarness;
using sesh_ai::tests::successful_token_response;
using sesh_ai::transport::BeginSignInItem;
using sesh_ai::transport::CertificateRefusedItem;
using sesh_ai::transport::HandshakeRejectedItem;
using sesh_ai::transport::InboundEnvelopeTextItem;
using sesh_ai::transport::NetworkWorkerInboxItem;
using sesh_ai::transport::OutboundEnvelopeItem;
using sesh_ai::transport::ShutDownItem;
using sesh_ai::transport::SignOutItem;
using sesh_ai::transport::SocketConnectedItem;
using sesh_ai::transport::SocketDisconnectedItem;
using sesh_ai::transport::TokenExchangeCompletionItem;
using sesh_ai::transport::connection_state;
using sesh_ai::transport::inbox_post_outcome;
using sesh_ai::transport::network_worker_time_point;
using sesh_ai::transport::reconnection_delay_for_attempt;
using sesh_ai::transport::sign_in_abandonment_delay;

namespace {

	class DeterministicBytes {
	public:
		explicit DeterministicBytes(std::uint32_t seed)
			: state_{seed == 0 ? 0x9e3779b9u : seed}
		{
		}

		std::uint32_t next()
		{
			state_ ^= state_ << 13;
			state_ ^= state_ >> 17;
			state_ ^= state_ << 5;

			return state_;
		}

		std::size_t below(std::size_t bound) { return bound == 0 ? 0 : next() % bound; }

	private:
		std::uint32_t state_;
	};

	void sign_in_and_connect(NetworkWorkerHarness& harness)
	{
		harness.sign_in();
		harness.accept_handshake();

		REQUIRE(harness.transport_client.state() == connection_state::connected);
	}

	// The `requestId` of each envelope text, in order.
	std::vector<std::string> request_identifiers_of(const std::vector<std::string>& envelope_texts)
	{
		std::vector<std::string> identifiers;

		for (const std::string& text : envelope_texts) {
			const nlohmann::json document = nlohmann::json::parse(text);

			if (document.contains("requestId")) {
				identifiers.push_back(document.at("requestId").get<std::string>());
			}
		}

		return identifiers;
	}

	std::vector<std::string> numbered(const std::string& prefix, std::size_t count)
	{
		std::vector<std::string> names;

		for (std::size_t index = 0; index < count; ++index) {
			names.push_back(prefix + std::to_string(index));
		}

		return names;
	}

}

// ---------------------------------------------------------------------------
// Property 32: Network Worker — one owner, ordered handling
//
// *For any* interleaving of inbox items from the Socket.IO io thread, the main thread,
// and the CEF UI thread, the Transport Client, Token Manager, and Envelope Codec are
// called only from the worker loop, each item is handled to completion before the next
// begins, and items from one producer are handled in the order that producer posted
// them. *For any* item posted after the worker has been stopped, none of the three is
// called.
//
// **Validates: Requirements 29.1, 29.2, 29.11**
//
// Three real threads post concurrently, so the interleaving is whatever the scheduler
// makes it. The loop runs on the test thread. Every recorder behind the three
// components notes the thread it was called on, which must be the test thread; each
// pass handles exactly one item while any are pending; and each producer's items are
// seen in its own order: the io thread's envelopes on the inbound queue and its log
// items in the log, the main thread's envelopes on the socket. After shut down the same
// threads post every kind of item again, each post is dropped, and no recorder moves.
// ---------------------------------------------------------------------------

TEST_CASE("Property 32: one owner, ordered handling", "[transport][network_worker][property]")
{
	std::size_t total_items_handled = 0;

	for (std::uint32_t seed = 1; seed <= 40; ++seed) {
		DeterministicBytes bytes{seed};
		NetworkWorkerHarness harness;

		sign_in_and_connect(harness);

		const std::thread::id worker_thread = std::this_thread::get_id();
		const std::size_t io_item_count = 1 + bytes.below(30);
		const std::size_t main_item_count = 1 + bytes.below(30);
		const std::size_t cef_item_count = bytes.below(10);

		std::vector<std::string> expected_inbound;
		std::vector<std::string> expected_certificate_lines;

		for (std::size_t index = 0; index < io_item_count; ++index) {
			if (index % 2 == 0) {
				expected_inbound.push_back("io-" + std::to_string(index));
			} else {
				expected_certificate_lines.push_back("io-certificate-" + std::to_string(index));
			}
		}

		const std::size_t items_before = harness.loop.handled_item_count();
		const std::size_t log_lines_before = harness.log_lines.size();
		harness.socket_connection.sent_envelope_texts.clear();

		{
			std::thread io_thread{[&harness, io_item_count] {
				nlohmann::json payload = nlohmann::json::object();
				payload["message"] = "from the io thread";

				for (std::size_t index = 0; index < io_item_count; ++index) {
					if (index % 2 == 0) {
						harness.post(InboundEnvelopeTextItem{NetworkWorkerHarness::inbound_envelope_text(
							"stream:error", payload, "io-" + std::to_string(index)
						)});
					} else {
						harness.post(CertificateRefusedItem{"io-certificate-" + std::to_string(index)});
					}
				}
			}};

			std::thread main_thread{[&harness, main_item_count] {
				for (std::size_t index = 0; index < main_item_count; ++index) {
					harness.post(OutboundEnvelopeItem{
						NetworkWorkerHarness::outbound_envelope("state:prompt", "main-" + std::to_string(index))
					});
				}
			}};

			std::thread cef_thread{[&harness, cef_item_count] {
				for (std::size_t index = 0; index < cef_item_count; ++index) {
					TokenExchangeCompletionItem completion;

					completion.exchange_identifier = 1000 + index;
					completion.response = successful_token_response();

					harness.post(std::move(completion));
				}
			}};

			io_thread.join();
			main_thread.join();
			cef_thread.join();
		}

		const std::size_t posted = io_item_count + main_item_count + cef_item_count;

		REQUIRE(harness.inbox.size() == posted);

		// One item per pass, each finished before the next pass takes another.
		for (std::size_t pass = 0; pass < posted; ++pass) {
			const std::size_t before = harness.loop.handled_item_count();

			REQUIRE(harness.run_pass());
			REQUIRE(harness.loop.handled_item_count() == before + 1);
		}

		CHECK(harness.inbox.size() == 0);
		CHECK(harness.loop.handled_item_count() == items_before + posted);
		total_items_handled += posted;

		// Each producer's order.
		std::vector<std::string> inbound_identifiers;

		for (const sesh_ai::transport::InboundEnvelope& envelope : harness.inbound_queue.drain()) {
			inbound_identifiers.push_back(envelope.request_id);
		}

		CHECK(inbound_identifiers == expected_inbound);
		CHECK(request_identifiers_of(harness.socket_connection.sent_envelope_texts) == numbered("main-", main_item_count));

		std::vector<std::string> certificate_lines;

		for (std::size_t index = log_lines_before; index < harness.log_lines.size(); ++index) {
			if (harness.log_lines[index].rfind("io-certificate-", 0) == 0) {
				certificate_lines.push_back(harness.log_lines[index]);
			}
		}

		CHECK(certificate_lines == expected_certificate_lines);

		// Every completion was for no current exchange, so each was discarded.
		CHECK(harness.log_lines_containing("Discarded a token exchange completion").size() == cef_item_count);

		// One owner: every recorder call so far was made on the loop's thread.
		CHECK(std::all_of(
			harness.record.component_call_threads.begin(),
			harness.record.component_call_threads.end(),
			[worker_thread](std::thread::id id) { return id == worker_thread; }
		));

		// Stopped, then every kind of item from every producer is posted again.
		harness.post(ShutDownItem{});
		REQUIRE_FALSE(harness.run_pass());

		const std::size_t events_after_stop = harness.record.events.size();
		const std::size_t log_lines_after_stop = harness.log_lines.size();
		const std::size_t handled_after_stop = harness.loop.handled_item_count();
		std::size_t dropped = 0;

		{
			std::vector<inbox_post_outcome> io_outcomes;
			std::vector<inbox_post_outcome> main_outcomes;
			std::vector<inbox_post_outcome> cef_outcomes;

			std::thread io_thread{[&harness, &io_outcomes] {
				io_outcomes.push_back(harness.inbox.post(SocketConnectedItem{}));
				io_outcomes.push_back(harness.inbox.post(SocketDisconnectedItem{}));
				io_outcomes.push_back(harness.inbox.post(HandshakeRejectedItem{"expired_token"}));
				io_outcomes.push_back(harness.inbox.post(InboundEnvelopeTextItem{"{}"}));
				io_outcomes.push_back(harness.inbox.post(CertificateRefusedItem{"late"}));
			}};

			std::thread main_thread{[&harness, &main_outcomes] {
				main_outcomes.push_back(harness.inbox.post(OutboundEnvelopeItem{NetworkWorkerHarness::outbound_envelope("state:prompt")}));
				main_outcomes.push_back(harness.inbox.post(BeginSignInItem{}));
				main_outcomes.push_back(harness.inbox.post(SignOutItem{}));
				main_outcomes.push_back(harness.inbox.post(
					sesh_ai::transport::RedirectObservedItem{sesh_ai::auth::secret_string{"https://late.example.invalid/"}}
				));
				main_outcomes.push_back(harness.inbox.post(ShutDownItem{}));
			}};

			std::thread cef_thread{[&harness, &cef_outcomes] {
				cef_outcomes.push_back(harness.inbox.post(TokenExchangeCompletionItem{}));
			}};

			io_thread.join();
			main_thread.join();
			cef_thread.join();

			for (const std::vector<inbox_post_outcome>* outcomes : {&io_outcomes, &main_outcomes, &cef_outcomes}) {
				for (inbox_post_outcome outcome : *outcomes) {
					dropped += outcome == inbox_post_outcome::dropped_after_close ? 1 : 0;
				}
			}
		}

		CHECK(dropped == 11);
		CHECK_FALSE(harness.run_pass());
		CHECK(harness.record.events.size() == events_after_stop);
		CHECK(harness.log_lines.size() == log_lines_after_stop);
		CHECK(harness.loop.handled_item_count() == handled_after_stop);
	}

	// Corpus guard: the property was checked over a real number of items.
	CHECK(total_items_handled > 400);
}

// ---------------------------------------------------------------------------
// Property 33: Network Worker — the next wake is the earliest deadline
//
// *For any* combination of a scheduled reconnection time, a scheduled refresh time
// (including the 30-second retry after a refresh transport failure), and a scheduled
// sign-in abandonment deadline, the worker's next wake time is the earliest of those
// scheduled; with none scheduled it waits only for the inbox; and a scheduled time
// already past when the worker would start waiting is acted on with no wait, before the
// next inbox item is handled. The abandonment deadline is always the time
// `present_authorization_page` was called plus 10 minutes.
//
// **Validates: Requirements 17.5, 17.11, 29.3, 29.9**
//
// Each case builds one combination through the loop itself: a refresh from a sign-in's
// lifetime, a retry from a refresh that could not reach the endpoint, a deadline from a
// begin sign-in, and a reconnection from up to four rejected handshakes. The expected
// times are worked out from the clock readings at which the test caused each one, not
// read back from the components. A refresh and a deadline cannot both be scheduled,
// because one needs `signed_in` and the other `awaiting_redirect`.
// ---------------------------------------------------------------------------

namespace {

	enum class token_schedule {
		none,
		refresh,
		refresh_retry,
		sign_in_deadline,
	};

}

TEST_CASE("Property 33: the next wake is the earliest deadline", "[transport][network_worker][property]")
{
	std::size_t unbounded_waits = 0;
	std::size_t reconnection_earliest = 0;
	std::size_t refresh_earliest = 0;
	std::size_t deadline_earliest = 0;

	for (std::uint32_t seed = 1; seed <= 300; ++seed) {
		DeterministicBytes bytes{seed};
		NetworkWorkerHarness harness;

		const token_schedule token = static_cast<token_schedule>(bytes.below(4));
		const std::chrono::seconds lifetime{300 + bytes.below(7000)};

		std::optional<network_worker_time_point> expected_refresh;
		std::optional<network_worker_time_point> expected_deadline;
		std::optional<network_worker_time_point> expected_reconnection;

		// Signed in, with the first handshake in flight.
		harness.sign_in(lifetime.count());

		REQUIRE(harness.token_manager.state() == authentication_state::signed_in);

		const network_worker_time_point signed_in_at = harness.clock.now();

		switch (token) {
			case token_schedule::none:
				harness.post(SignOutItem{});
				harness.run_until_inbox_is_empty();
				break;

			case token_schedule::refresh:
				expected_refresh = signed_in_at + (lifetime - sesh_ai::auth::refresh_lead_time(lifetime));
				break;

			case token_schedule::refresh_retry:
				// The refresh falls due, the endpoint is unreachable, and the retry is 30
				// seconds after the attempt completed.
				harness.clock.advance(lifetime - sesh_ai::auth::refresh_lead_time(lifetime));
				harness.run_pass();
				REQUIRE(harness.token_endpoint.received_requests.back().grant == token_grant::refresh_token);
				REQUIRE(harness.token_manager.state() == authentication_state::signed_in);
				expected_refresh = harness.clock.now() + sesh_ai::auth::refresh_retry_delay;
				break;

			case token_schedule::sign_in_deadline:
				harness.post(SignOutItem{});
				harness.run_until_inbox_is_empty();
				harness.clock.advance(std::chrono::seconds{bytes.below(120)});
				harness.post(BeginSignInItem{});
				harness.run_until_inbox_is_empty();
				REQUIRE(harness.token_manager.state() == authentication_state::awaiting_redirect);
				expected_deadline = harness.clock.now() + sign_in_abandonment_delay;

				// Always the moment the page was asked for, plus 10 minutes.
				CHECK(harness.loop.sign_in_deadline() == expected_deadline);
				break;
		}

		// Some time passes, short of the token schedule with room for the reconnection
		// set-up below, which advances the clock by at most 3.5 seconds.
		const std::optional<network_worker_time_point> token_time = expected_refresh.has_value() ? expected_refresh : expected_deadline;
		std::chrono::milliseconds headroom{600000};

		if (token_time.has_value()) {
			headroom = std::chrono::duration_cast<std::chrono::milliseconds>(*token_time - harness.clock.now()) - std::chrono::seconds{10};
		}

		harness.clock.advance(std::chrono::milliseconds{bytes.below(static_cast<std::size_t>(std::max<long long>(headroom.count(), 1)))});

		// Up to four rejected handshakes. Without a usable token a second attempt holds
		// for a sign-in rather than scheduling, so then at most one.
		const bool token_usable = harness.token_manager.has_usable_access_token();
		const std::size_t rejections = bytes.below(token_usable ? 5 : 2);

		for (std::size_t rejection = 1; rejection <= rejections; ++rejection) {
			if (rejection > 1) {
				harness.clock.advance(reconnection_delay_for_attempt(rejection - 1));
				harness.run_pass();
			}

			harness.post(HandshakeRejectedItem{""});
			harness.run_until_inbox_is_empty();

			if (rejection == rejections) {
				expected_reconnection = harness.clock.now() + reconnection_delay_for_attempt(rejection);
			}
		}

		// The wait the next empty pass makes.
		std::optional<network_worker_time_point> expected_wake;

		for (const std::optional<network_worker_time_point>& candidate : {expected_reconnection, expected_refresh, expected_deadline}) {
			if (candidate.has_value() && (!expected_wake.has_value() || *candidate < *expected_wake)) {
				expected_wake = candidate;
			}
		}

		harness.waits.clear();
		harness.run_pass();

		REQUIRE(harness.waits.size() == 1);
		CHECK(harness.waits.back() == expected_wake);

		if (!expected_wake.has_value()) {
			++unbounded_waits;

			continue;
		}

		reconnection_earliest += expected_wake == expected_reconnection ? 1 : 0;
		refresh_earliest += expected_wake == expected_refresh ? 1 : 0;
		deadline_earliest += expected_wake == expected_deadline ? 1 : 0;

		// The wake time passes, perhaps by more, while an item is posted. Whatever is
		// past is acted on in the next pass before the item is handled.
		harness.clock.advance(
			std::chrono::duration_cast<std::chrono::milliseconds>(*expected_wake - harness.clock.now())
			+ std::chrono::milliseconds{bytes.below(3) * 1000}
		);

		const std::size_t mark = harness.record.events.size();
		const network_worker_time_point now = harness.clock.now();

		harness.post(CertificateRefusedItem{"marker"});
		harness.run_pass();

		const std::size_t marker_index = harness.record.index_of("log marker", mark);

		REQUIRE(marker_index < harness.record.events.size());

		if (expected_reconnection.has_value() && *expected_reconnection <= now) {
			CHECK(harness.record.index_of(token_usable ? "socket open" : "socket close", mark) < marker_index);
		}

		if (expected_refresh.has_value() && *expected_refresh <= now) {
			CHECK(harness.record.index_of("token exchange refresh_token", mark) < marker_index);
		}

		if (expected_deadline.has_value() && *expected_deadline <= now) {
			CHECK(harness.record.index_of("login page dismiss", mark) < marker_index);
			CHECK(harness.token_manager.state() == authentication_state::signed_out);
		}
	}

	// Corpus guard: each of the three was the earliest at least once, and the
	// none-scheduled case occurred.
	CHECK(unbounded_waits > 0);
	CHECK(reconnection_earliest > 0);
	CHECK(refresh_earliest > 0);
	CHECK(deadline_earliest > 0);
}

// ---------------------------------------------------------------------------
// Property 37: Sign-in — a code is exchanged only for the pending sign-in
//
// *For any* sequence of begin-sign-in commands, redirects (with any combination of
// state, code, and error), deadline expiries, and sign-outs, the token endpoint receives
// an authorization code grant only for a redirect that is handled while a sign-in is
// awaiting the redirect, before its deadline, carrying no `error`, and carrying a state
// equal to that sign-in's nonce; and that grant carries the code verifier generated for
// that same sign-in. Every other redirect sends no token request. A redirect handled
// while no sign-in is pending leaves the state unchanged.
//
// **Validates: Requirements 17.11, 17.12, 17.13, 17.15**
//
// A model of the pending sign-in runs beside the loop: its nonce and code challenge read
// from the URL the login page was given, and its deadline from the clock at the begin.
// After every step the number of authorization code grants and the Token Manager's state
// must equal the model's. A grant's verifier is checked against the challenge the same
// sign-in published, through the PKCE transform. The exchange's answer is drawn at
// random, so a sign-in can end signed in or failed and the next redirect then finds no
// sign-in pending. A refresh that falls due during a long run is answered as
// unreachable, which keeps the session signed in and out of the model's way.
// ---------------------------------------------------------------------------

TEST_CASE("Property 37: a code is exchanged only for the pending sign-in", "[transport][network_worker][property]")
{
	std::size_t grants_expected_in_corpus = 0;
	std::size_t redirects_refused_in_corpus = 0;
	std::size_t redirects_with_none_pending = 0;
	std::size_t deadline_expiries = 0;

	const std::array<std::chrono::seconds, 6> advances{
		std::chrono::seconds{1},
		std::chrono::seconds{30},
		std::chrono::seconds{5 * 60},
		std::chrono::seconds{10 * 60 - 1},
		std::chrono::seconds{10 * 60},
		std::chrono::seconds{10 * 60 + 1},
	};

	for (std::uint32_t seed = 1; seed <= 300; ++seed) {
		DeterministicBytes bytes{seed};
		NetworkWorkerHarness harness;

		// The answer to the next authorization code grant, drawn per redirect.
		std::size_t next_answer = 0;

		harness.token_endpoint.respond = [&next_answer](const token_endpoint_request& request) {
			token_endpoint_response response;

			if (request.grant == token_grant::refresh_token || next_answer == 1) {
				response.transport_succeeded = false;

				return response;
			}

			if (next_answer == 2) {
				response.transport_succeeded = true;
				response.http_status_code = 400;
				response.error = "invalid_grant";

				return response;
			}

			return successful_token_response();
		};

		authentication_state model_state = authentication_state::signed_out;
		std::string model_nonce;
		std::string model_challenge;
		network_worker_time_point model_deadline{};
		std::size_t model_grants = 0;

		const auto expire_if_due = [&] {
			if (model_state == authentication_state::awaiting_redirect && harness.clock.now() >= model_deadline) {
				model_state = authentication_state::signed_out;
				++deadline_expiries;
			}
		};

		for (std::size_t step = 0; step < 25; ++step) {
			const std::size_t command = bytes.below(10);

			if (command < 3) {
				// Begin sign-in.
				harness.post(BeginSignInItem{});
				expire_if_due();
				harness.run_until_inbox_is_empty();

				if (model_state == authentication_state::signed_out || model_state == authentication_state::failed) {
					model_state = authentication_state::awaiting_redirect;
					model_nonce = harness.presented_state_nonce();
					model_challenge = harness.presented_code_challenge();
					model_deadline = harness.clock.now() + sign_in_abandonment_delay;
				}
			} else if (command < 7) {
				// A redirect with any combination of state, code, and error.
				const std::size_t state_choice = bytes.below(3);
				const bool has_code = bytes.below(4) != 0;
				const bool has_error = bytes.below(4) == 0;
				const std::string code = "code-" + std::to_string(seed) + "-" + std::to_string(step);

				std::optional<std::string> state;

				if (state_choice == 0) {
					state = model_nonce.empty() ? std::string{"no-nonce-yet"} : model_nonce;
				} else if (state_choice == 1) {
					state = std::string{"not-the-pending-nonce"};
				}

				next_answer = bytes.below(3);

				const std::size_t grants_before = harness.token_endpoint.authorization_code_grant_count();

				harness.post_redirect(NetworkWorkerHarness::redirect_url(
					state,
					has_code ? std::optional<std::string>{code} : std::nullopt,
					has_error ? std::optional<std::string>{"access_denied"} : std::nullopt
				));

				expire_if_due();

				const authentication_state state_before = model_state;

				harness.run_until_inbox_is_empty();

				if (state_before != authentication_state::awaiting_redirect) {
					// No sign-in pending: nothing exchanged, state unchanged.
					++redirects_with_none_pending;
					CHECK(harness.token_manager.state() == state_before);
				} else if (has_error || state != model_nonce || !has_code) {
					model_state = authentication_state::failed;
					++redirects_refused_in_corpus;
				} else {
					++model_grants;
					++grants_expected_in_corpus;
					model_state = next_answer == 0 ? authentication_state::signed_in : authentication_state::failed;

					REQUIRE(harness.token_endpoint.authorization_code_grant_count() == grants_before + 1);

					const token_endpoint_request& grant = harness.token_endpoint.received_requests.back();

					CHECK(grant.grant == token_grant::authorization_code);
					CHECK(grant.authorization_code.reveal() == code);

					// The verifier generated for this same sign-in.
					CHECK(sesh_ai::auth::pkce_code_challenge_from_verifier(grant.code_verifier.reveal()) == model_challenge);
				}

				if (state_before == authentication_state::awaiting_redirect) {
					model_nonce.clear();
				}
			} else if (command < 9) {
				// Time passes; a deadline may expire.
				harness.clock.advance(advances[bytes.below(advances.size())]);
				expire_if_due();
				harness.run_pass();
			} else {
				harness.post(SignOutItem{});
				expire_if_due();
				harness.run_until_inbox_is_empty();
				model_state = authentication_state::signed_out;
				model_nonce.clear();
			}

			REQUIRE(harness.token_endpoint.authorization_code_grant_count() == model_grants);
			REQUIRE(harness.token_manager.state() == model_state);
		}
	}

	// Corpus guard: every kind of outcome occurred.
	CHECK(grants_expected_in_corpus > 50);
	CHECK(redirects_refused_in_corpus > 50);
	CHECK(redirects_with_none_pending > 50);
	CHECK(deadline_expiries > 10);
}

#endif
