// The Network Worker loop over real components and recording seams (tasks 41.5 to 41.8).
//
// Everything the loop calls into is the production type: the inbox, the Transport
// Client, the Token Manager, the Envelope Codec over nlohmann::json, the inbound queue,
// the Sign-in slot, and the token exchange completion slot. What is substituted is what
// those components reach outward through: the socket, the token endpoint, the login
// page, the entropy source, and the schema validator, each recording what it was asked
// for and on which thread. The clock is a fake that moves only when a test moves it,
// and the inbox wait records the deadline it was given and returns at once, so a test
// drives the loop one pass at a time with no thread of the loop's own.
//
// Every recorder also appends a short line to one shared event list, so a test can
// assert the order in which the loop did things across components, which is what
// "acted on before the next inbox item" needs.
//
// A header rather than a translation unit because the suite's source glob matches
// *.cpp. Needs nlohmann/json, so the including test files compile it only where the
// dependency is installed.
#ifndef SESH_AI_TESTS_TRANSPORT_NETWORK_WORKER_TEST_DOUBLES_H
#define SESH_AI_TESTS_TRANSPORT_NETWORK_WORKER_TEST_DOUBLES_H

#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "../auth/authentication_test_doubles.h"

#include <auth/authorization_request.h>
#include <auth/secret_string.h>
#include <auth/token_exchange_completion_slot.h>
#include <auth/token_manager.h>
#include <entry/extension_settings.h>
#include <transport/envelope.h>
#include <transport/envelope_codec.h>
#include <transport/network_worker.h>
#include <transport/network_worker_inbox_items.h>
#include <transport/queue_pair.h>
#include <transport/schema_validator.h>
#include <transport/token_manager_access_token_source.h>
#include <transport/transport_client.h>
#include <ui/bridge_publishers.h>

namespace sesh_ai::tests {

	// Every recorder writes here, in the order things happened.
	struct NetworkWorkerEventRecord {
		std::vector<std::string> events;
		std::vector<std::thread::id> component_call_threads;

		void record(std::string event)
		{
			events.push_back(std::move(event));
			component_call_threads.push_back(std::this_thread::get_id());
		}

		// The index of the first event equal to `event` at or after `start`, or
		// `events.size()`.
		std::size_t index_of(std::string_view event, std::size_t start = 0) const
		{
			for (std::size_t index = start; index < events.size(); ++index) {
				if (events[index] == event) {
					return index;
				}
			}

			return events.size();
		}

		std::size_t count_of(std::string_view event) const
		{
			std::size_t count = 0;

			for (const std::string& recorded : events) {
				if (recorded == event) {
					++count;
				}
			}

			return count;
		}
	};

	// Moves only when a test moves it. Millisecond steps, because the Transport Client's
	// backoff is in milliseconds.
	class FakeNetworkWorkerClock {
	public:
		transport::network_worker_time_point now() const { return now_; }

		void advance(std::chrono::milliseconds amount) { now_ += amount; }

		transport::network_worker_clock_reader reader()
		{
			return [this] { return now_; };
		}

	private:
		transport::network_worker_time_point now_ =
			transport::network_worker_time_point{} + std::chrono::hours{24};
	};

	class RecordingWorkerSocketConnection final : public transport::SocketConnection {
	public:
		explicit RecordingWorkerSocketConnection(NetworkWorkerEventRecord& record)
			: record_{record}
		{
		}

		bool open(const transport::SecureEndpoint&, const transport::HandshakeAuth& handshake_auth) override
		{
			record_.record("socket open");
			presented_tokens.push_back(handshake_auth.access_token().reveal());

			return !refuse_to_open;
		}

		void close() override
		{
			record_.record("socket close");
		}

		void send_envelope(std::string envelope_type, std::string envelope_text) override
		{
			record_.record("socket send " + envelope_type);
			sent_envelope_types.push_back(std::move(envelope_type));
			sent_envelope_texts.push_back(std::move(envelope_text));
		}

		std::size_t open_count() const { return presented_tokens.size(); }

		bool refuse_to_open = false;
		std::vector<std::string> presented_tokens;
		std::vector<std::string> sent_envelope_types;
		std::vector<std::string> sent_envelope_texts;

	private:
		NetworkWorkerEventRecord& record_;
	};

	class CountingWorkerSnapshotPublisher final : public transport::ProjectContextSnapshotPublisher {
	public:
		bool publish_project_context_snapshot() override
		{
			++request_count;

			return true;
		}

		std::size_t request_count = 0;
	};

	class RecordingWorkerStatePresenter final : public transport::ConnectionStatePresenter {
	public:
		void present_connection_status(const transport::connection_status& status) override
		{
			presented.push_back(status);
		}

		std::vector<transport::connection_status> presented;
	};

	// Records each exchange, on which thread, and answers from a script. Unscripted
	// exchanges answer as an unreachable endpoint, as `ScriptedTokenEndpoint` does.
	class RecordingWorkerTokenEndpoint final : public auth::TokenEndpoint {
	public:
		explicit RecordingWorkerTokenEndpoint(NetworkWorkerEventRecord& record)
			: record_{record}
		{
		}

		auth::token_endpoint_response exchange(const auth::token_endpoint_request& request) override
		{
			record_.record(
				request.grant == auth::token_grant::authorization_code
					? "token exchange authorization_code"
					: "token exchange refresh_token"
			);
			received_requests.push_back(request);

			if (respond) {
				return respond(request);
			}

			if (next_response_index_ < scripted_responses.size()) {
				return scripted_responses[next_response_index_++];
			}

			auth::token_endpoint_response unreachable;

			unreachable.transport_succeeded = false;

			return unreachable;
		}

		std::size_t authorization_code_grant_count() const
		{
			std::size_t count = 0;

			for (const auth::token_endpoint_request& request : received_requests) {
				if (request.grant == auth::token_grant::authorization_code) {
					++count;
				}
			}

			return count;
		}

		// When set, answers every exchange in place of the script.
		std::function<auth::token_endpoint_response(const auth::token_endpoint_request&)> respond;

		std::vector<auth::token_endpoint_response> scripted_responses;
		std::vector<auth::token_endpoint_request> received_requests;

	private:
		NetworkWorkerEventRecord& record_;
		std::size_t next_response_index_ = 0;
	};

	class RecordingWorkerLoginPagePresenter final : public auth::LoginPagePresenter {
	public:
		explicit RecordingWorkerLoginPagePresenter(NetworkWorkerEventRecord& record)
			: record_{record}
		{
		}

		bool present_authorization_page(const std::string& authorization_url) override
		{
			record_.record("login page present");

			if (refuse_to_present) {
				return false;
			}

			presented_urls.push_back(authorization_url);

			return true;
		}

		void dismiss_authorization_page() override
		{
			record_.record("login page dismiss");
		}

		bool refuse_to_present = false;
		std::vector<std::string> presented_urls;

	private:
		NetworkWorkerEventRecord& record_;
	};

	// Valid unless the document, or the payload, is an object holding `"invalid": true`.
	// The decision is the test's; what the loop does with it is what is under test.
	class RecordingWorkerSchemaValidator final : public transport::PayloadSchemaValidator<nlohmann::json> {
	public:
		explicit RecordingWorkerSchemaValidator(NetworkWorkerEventRecord& record)
			: record_{record}
		{
		}

		transport::SchemaValidationOutcome validate_against(
			std::string_view schema_path,
			const nlohmann::json& payload
		) override
		{
			record_.record("validate " + std::string{schema_path});

			transport::SchemaValidationOutcome outcome;

			const bool invalid = payload.is_object()
				&& ((payload.contains("invalid") && payload.at("invalid") == true)
					|| (payload.contains("payload") && payload.at("payload").is_object()
						&& payload.at("payload").contains("invalid") && payload.at("payload").at("invalid") == true
						&& schema_path == transport::envelope_schema_path));

			outcome.valid = !invalid;

			if (invalid) {
				outcome.errors.push_back("/invalid: the test marked this payload invalid");
			}

			return outcome;
		}

	private:
		NetworkWorkerEventRecord& record_;
	};

	// The inbound queue, recording each push in the event list, so a test can see that
	// `on_disconnected` ran before the `error:authentication` envelope was pushed.
	class RecordingWorkerInboundQueue {
	public:
		using ItemType = transport::InboundEnvelope;

		explicit RecordingWorkerInboundQueue(NetworkWorkerEventRecord& record)
			: record_{record}
		{
		}

		void push(transport::InboundEnvelope envelope)
		{
			record_.record("inbound push " + envelope.type);
			queue_.push(std::move(envelope));
		}

		std::optional<transport::InboundEnvelope> try_pop() { return queue_.try_pop(); }

		std::vector<transport::InboundEnvelope> drain()
		{
			std::vector<transport::InboundEnvelope> drained;

			while (std::optional<transport::InboundEnvelope> envelope = queue_.try_pop()) {
				drained.push_back(std::move(*envelope));
			}

			return drained;
		}

	private:
		NetworkWorkerEventRecord& record_;
		transport::ConcurrentQueue<transport::InboundEnvelope> queue_;
	};

	using TestNetworkWorkerLoop = transport::NetworkWorkerLoop<
		transport::NetworkWorkerInbox,
		transport::TransportClient,
		auth::TokenManager,
		transport::EnvelopeCodec<nlohmann::json>,
		RecordingWorkerInboundQueue,
		ui::SignInSlot,
		auth::TokenExchangeCompletionSlot>;

	// The whole graph, constructed the way task 45.2 will construct it, over the
	// recorders above.
	class NetworkWorkerHarness {
	public:
		explicit NetworkWorkerHarness(
			std::vector<entry::SettingProblem> setting_problems = {},
			std::optional<std::string> remembered_email_at_load = std::nullopt)
			: socket_connection{record},
			token_endpoint{record},
			login_page{record},
			schema_validator{record},
			token_manager{test_configuration(), login_page, token_endpoint, random_source, clock.reader()},
			access_token_source{token_manager},
			transport_client{
				*transport::secure_endpoint_for_host("sesh-ai.example.invalid"),
				socket_connection,
				access_token_source,
				snapshot_publisher,
				state_presenter,
				clock.reader()
			},
			envelope_codec{schema_validator},
			inbound_queue{record},
			completion_slot{clock.reader()},
			loop{
				inbox,
				transport_client,
				token_manager,
				envelope_codec,
				inbound_queue,
				sign_in_slot,
				completion_slot,
				make_settings(std::move(setting_problems), std::move(remembered_email_at_load))
			}
		{
		}

		// One pass. The wait it ends with, if any, is recorded and returns at once.
		bool run_pass() { return loop.run_one_pass(); }

		// Passes until the inbox is empty, so every posted item has been handled.
		void run_until_inbox_is_empty()
		{
			while (inbox.size() > 0 && run_pass()) {
			}
		}

		void post(transport::NetworkWorkerInboxItem item) { inbox.post(std::move(item)); }

		// The state nonce of the sign-in on the login page, read back out of the URL the
		// presenter was given, which is where Cognito reads it.
		std::string presented_state_nonce() const
		{
			return auth::parse_redirect_url(
				login_page.presented_urls.back(), test_configuration().authorization_endpoint
			).state;
		}

		// The code challenge published for the sign-in on the login page.
		std::string presented_code_challenge() const
		{
			const std::string& url = login_page.presented_urls.back();
			const std::string marker{"code_challenge="};
			std::size_t start = url.find("?" + marker);

			start = start == std::string::npos ? url.find("&" + marker) : start;

			if (start == std::string::npos) {
				return {};
			}

			start += marker.size() + 1;

			const std::size_t end = url.find('&', start);

			return auth::percent_decode_component(
				url.substr(start, end == std::string::npos ? std::string::npos : end - start)
			);
		}

		static std::string redirect_url(
			std::optional<std::string> state,
			std::optional<std::string> code,
			std::optional<std::string> error)
		{
			std::string url = test_configuration().redirect_uri;
			char separator = '?';

			const auto append = [&url, &separator](std::string_view name, const std::string& value) {
				url.push_back(separator);
				url.append(name);
				url.push_back('=');
				url.append(auth::percent_encode_component(value));
				separator = '&';
			};

			if (code.has_value()) {
				append("code", *code);
			}

			if (state.has_value()) {
				append("state", *state);
			}

			if (error.has_value()) {
				append("error", *error);
			}

			return url;
		}

		void post_redirect(const std::string& url)
		{
			post(transport::RedirectObservedItem{auth::secret_string{url}});
		}

		// Begin sign-in, then a matching redirect answered by a successful exchange.
		void sign_in(long long expires_in_seconds = 3600)
		{
			token_endpoint.scripted_responses.push_back(successful_token_response(expires_in_seconds));
			post(transport::BeginSignInItem{});
			run_until_inbox_is_empty();
			post_redirect(redirect_url(presented_state_nonce(), std::string{"example-code"}, std::nullopt));
			run_until_inbox_is_empty();
		}

		// The server accepts the handshake the sign-in started.
		void accept_handshake()
		{
			post(transport::SocketConnectedItem{});
			run_until_inbox_is_empty();
		}

		static std::string inbound_envelope_text(
			std::string_view type,
			const nlohmann::json& payload,
			std::string_view request_id = {})
		{
			nlohmann::json document = nlohmann::json::object();

			document["type"] = std::string{type};
			document["payload"] = payload;

			if (!request_id.empty()) {
				document["requestId"] = std::string{request_id};
			}

			return document.dump();
		}

		static transport::OutboundEnvelope outbound_envelope(
			std::string_view type,
			std::string_view request_id = {},
			bool invalid = false)
		{
			transport::OutboundEnvelope envelope;

			envelope.type = std::string{type};
			envelope.request_id = std::string{request_id};
			envelope.payload = nlohmann::json::object();
			envelope.payload["text"] = "hello";

			if (invalid) {
				envelope.payload["invalid"] = true;
			}

			return envelope;
		}

		std::vector<std::string> log_lines_containing(std::string_view fragment) const
		{
			std::vector<std::string> matching;

			for (const std::string& line : log_lines) {
				if (line.find(fragment) != std::string::npos) {
					matching.push_back(line);
				}
			}

			return matching;
		}

		NetworkWorkerEventRecord record;
		FakeNetworkWorkerClock clock;
		std::vector<std::string> log_lines;

		// What the loop handed to the main thread for REAPER's ExtState (requirement 17.16).
		std::vector<auth::RememberedEmailChange> published_remembered_email_changes;

		// Every deadline a pass waited with, in order. Empty entries are waits with no
		// timeout.
		std::vector<std::optional<transport::network_worker_time_point>> waits;

		RecordingWorkerSocketConnection socket_connection;
		RecordingWorkerTokenEndpoint token_endpoint;
		RecordingWorkerLoginPagePresenter login_page;
		RecordingWorkerSchemaValidator schema_validator;
		DeterministicRandomSource random_source;
		CountingWorkerSnapshotPublisher snapshot_publisher;
		RecordingWorkerStatePresenter state_presenter;

		auth::TokenManager token_manager;
		transport::TokenManagerAccessTokenSource access_token_source;
		transport::TransportClient transport_client;
		transport::EnvelopeCodec<nlohmann::json> envelope_codec;

		transport::NetworkWorkerInbox inbox;
		RecordingWorkerInboundQueue inbound_queue;
		ui::SignInSlot sign_in_slot;
		auth::TokenExchangeCompletionSlot completion_slot;

		TestNetworkWorkerLoop loop;

	private:
		transport::NetworkWorkerSettings make_settings(
			std::vector<entry::SettingProblem> setting_problems,
			std::optional<std::string> remembered_email_at_load)
		{
			transport::NetworkWorkerSettings settings;

			settings.setting_problems = std::move(setting_problems);
			settings.remembered_email = std::move(remembered_email_at_load);
			settings.publish_remembered_email_change = [this](auth::RememberedEmailChange change) {
				published_remembered_email_changes.push_back(std::move(change));
			};
			settings.write_log_line = [this](std::string_view line) {
				log_lines.emplace_back(line);
				record.record("log " + std::string{line});
			};
			settings.read_clock = clock.reader();
			settings.wait_for_inbox = [this](std::optional<transport::network_worker_time_point> deadline) {
				waits.push_back(deadline);
			};

			return settings;
		}
	};

}

#endif
