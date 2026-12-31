// The composition root's network side (task 45.3, requirements 3.3, 28.5, 29.7, 29.8).
//
// `entry/network_worker_composition.h` is what `extension_composition.cpp` constructs
// the Token Manager, the Transport Client, the Envelope Codec, and the Network Worker
// loop through, and `main_thread_sign_in_dependencies_posting_to` is what it fills the
// graph's sign-in seams with. This file builds both the way the production composition
// does: the real object graph over nlohmann/json and the real envelopes, the real
// Main-Thread Dispatcher with the production sender and requested work, the real inbox,
// queues, Sign-in slot, presence flag, snapshot request flag, and connection status
// slot, and the vendored schema bundle behind both validators. What is replaced is what
// those reach outward through: REAPER (the host stubs), CEF (a recording browser), the
// socket, the token endpoint, the entropy, and the clock. The worker's loop is driven
// one pass at a time on this thread.
//
// The four things the task names:
//
//   - A setting problem yields `notConfigured` in the panel, no begin sign-in, and no
//     connect, from either thread's gate.
//   - No connect before a sign-in completes, however long the sign-in takes.
//   - After a connection, the Transport Client's snapshot request becomes one
//     `state:project_context` on the outbound queue, which the dispatcher hands to the
//     inbox and the worker emits through its socket.
//   - The graph still registers all 42 tools with the network side composed beside it.
//
// Needs nlohmann/json and the schema validator, so it compiles only where they are.

#include <catch2/catch_test_macros.hpp>

#if __has_include(<nlohmann/json.hpp>) && __has_include(<nlohmann/json-schema.hpp>)
	#define SESH_AI_TESTS_HAVE_REAL_SCHEMA_VALIDATION 1
#else
	#define SESH_AI_TESTS_HAVE_REAL_SCHEMA_VALIDATION 0
#endif

#if SESH_AI_TESTS_HAVE_REAL_SCHEMA_VALIDATION

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include <auth/authorization_request.h>
#include <auth/secret_string.h>
#include <auth/token_exchange_completion_slot.h>
#include <auth/token_manager.h>
#include <context/project_context_snapshot_request.h>
#include <entry/extension_composition.h>
#include <entry/extension_settings.h>
#include <entry/main_thread_dispatcher.h>
#include <entry/network_worker_composition.h>
#include <entry/tool_payload_codecs.h>
#include <transport/envelope.h>
#include <transport/network_worker_inbox_items.h>
#include <transport/outbound_envelope_sender.h>
#include <transport/queue_pair.h>
#include <transport/schema_validator.h>
#include <transport/transport_client.h>
#include <ui/bridge_parsing.h>
#include <ui/bridge_serialisation.h>
#include <ui/ui_host.h>

#include "../auth/authentication_test_doubles.h"
#include "../context/project_context_test_doubles.h"
#include "../transport/network_worker_test_doubles.h"
#include "composition_test_doubles.h"

namespace {

	using Json = nlohmann::json;

	using Graph = sesh_ai::entry::ExtensionObjectGraph<
		Json,
		sesh_ai::transport::InboundEnvelope,
		sesh_ai::transport::OutboundEnvelope
	>;

	using Dispatcher = sesh_ai::entry::MainThreadDispatcher<
		sesh_ai::transport::InboundEnvelope,
		sesh_ai::transport::OutboundEnvelope
	>;

	using Queues = sesh_ai::transport::QueuePair<
		sesh_ai::transport::InboundEnvelope,
		sesh_ai::transport::OutboundEnvelope
	>;

	constexpr std::string_view sign_in_state_message_name{"view:sign_in_state"};

	// Found the way `tests/ui/sign_in_view_test.cpp` finds it, from this file's path.
	std::string schema_directory()
	{
		const std::filesystem::path directory =
			std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "schemas";

		return directory.string();
	}

	sesh_ai::transport::SchemaBundleLoadOutcome load_bundle(sesh_ai::transport::BundledSchemaValidator& bundle)
	{
		return bundle.load();
	}

	// The production graph's bridge reader: text parsed with exceptions off, then read.
	Graph::Sink::MessageReader json_bridge_message_reader()
	{
		return [](std::string_view message_name, const std::string& serialized_json) {
			Json document = Json::parse(serialized_json, nullptr, false);
			std::optional<Json> parsed_payload;

			if (!document.is_discarded()) {
				parsed_payload = std::move(document);
			}

			return sesh_ai::ui::read_inbound_bridge_message<Json>(message_name, std::move(parsed_payload));
		};
	}

	sesh_ai::entry::SettingProblem missing_client_identifier()
	{
		return sesh_ai::entry::SettingProblem{
			sesh_ai::entry::SettingProblemKind::missing,
			"SESH_AI_COGNITO_CLIENT_ID"
		};
	}

	// Everything `extension_composition.cpp` builds, over recorders where it reaches
	// REAPER, CEF, the network, or the clock. Member order is the production order:
	// the bundle and the inbox, then the graph, then the network side.
	class ComposedNetworkSide {
	public:
		explicit ComposedNetworkSide(std::vector<sesh_ai::entry::SettingProblem> setting_problems = {})
			: schema_bundle_load{load_bundle(schema_bundle)},
			socket_connection{record},
			token_endpoint{record}
		{
			project_context_source.reading = sesh_ai_tests::plain_reading();

			graph = std::make_unique<Graph>(
				Graph::Dependencies{
					queues.outbound(),
					sesh_ai::entry::ToolHostReferences{
						fx_host,
						item_host,
						marker_region_host,
						routing_host,
						track_state_host,
						track_structure_host,
						render_coordinator,
						undo_manager,
						alias_store,
						learned_aliases
					},
					track_list,
					project_context_source,
					transport_actions,
					[this] {
						if (dispatcher != nullptr) {
							dispatcher->request_ui_state_publication();
						}
					},
					sesh_ai::entry::build_tool_call_codec<sesh_ai::transport::InboundEnvelope, Json>(),
					sesh_ai::entry::build_tool_payload_codecs<Json>(),
					json_bridge_message_reader(),
					&sesh_ai::ui::serialise_verbatim_bridge_payload<Json>,
					sesh_ai::entry::main_thread_sign_in_dependencies_posting_to(
						inbox,
						&text_validator,
						[this](std::string_view line) { main_thread_log_lines.emplace_back(line); },
						setting_problems
					),
					[this](std::string_view line) { main_thread_log_lines.emplace_back(line); }
				},
				sesh_ai::transport::ToolRequestReader{},
				sesh_ai::transport::ToolResultWriter<Json>{}
			);

			Graph& composed = *graph;

			dispatcher = std::make_unique<Dispatcher>(
				queues,
				Dispatcher::EnvelopeRouter{},
				sesh_ai::transport::outbound_envelope_sender_posting_to<
					sesh_ai::transport::OutboundEnvelope,
					sesh_ai::transport::OutboundEnvelopeItem
				>(inbox),
				composed.ui_state_publisher(),
				sesh_ai::entry::TickBudget{},
				[this, &composed] {
					sesh_ai::context::publish_requested_project_context_snapshot(
						composed.project_context_snapshot_request(),
						composed.project_context_builder(),
						queues.outbound()
					);
				}
			);

			network = std::make_unique<sesh_ai::entry::NetworkWorkerComposition>(
				sesh_ai::entry::NetworkWorkerCompositionDependencies{
					inbox,
					socket_connection,
					token_endpoint,
					random_source,
					completion_slot,
					document_validator,
					queues.inbound(),
					composed.sign_in_slot(),
					composed.panel_browser_presence(),
					composed.project_context_snapshot_request(),
					composed.connection_state_presenter(),
					sesh_ai::tests::test_configuration(),
					*sesh_ai::transport::secure_endpoint_for_host("sesh-ai.example.invalid"),
					std::move(setting_problems),
					[this](std::string_view line) { worker_log_lines.emplace_back(line); },
					clock.reader(),
					[](std::optional<sesh_ai::transport::network_worker_time_point>) {}
				}
			);
		}

		ComposedNetworkSide(const ComposedNetworkSide&) = delete;
		ComposedNetworkSide& operator=(const ComposedNetworkSide&) = delete;
		ComposedNetworkSide(ComposedNetworkSide&&) = delete;
		ComposedNetworkSide& operator=(ComposedNetworkSide&&) = delete;

		// What the plugin entry's creator does when the panel opens: the browser is bound
		// and created, CEF reports it exists, and the application page finishes loading.
		void open_panel()
		{
			REQUIRE(graph->deferred_browser_host().bind(&browser_host));

			const auto application_entry_point =
				sesh_ai::ui::build_local_asset_url("/opt/sesh-ai/ui", "index.html");

			REQUIRE(application_entry_point.valid);
			REQUIRE(graph->ui_host().create_browser(application_entry_point.url).created);

			graph->main_thread_sign_in().observe_panel_browser_presence(true);
			graph->main_thread_sign_in().note_application_page_loaded();
		}

		sesh_ai::entry::TickReport tick() { return dispatcher->tick(); }

		// The worker, one pass at a time, until its inbox is empty. At least one pass, so
		// the view it publishes first reaches the Sign-in slot.
		void run_worker()
		{
			do {
				network->loop().run_one_pass();
			} while (inbox.size() > 0);
		}

		// The `state` of the last `view:sign_in_state` the panel was sent, or empty.
		std::string last_published_sign_in_state() const
		{
			for (auto message = browser_host.published.rbegin(); message != browser_host.published.rend(); ++message) {
				if (message->message_name == sign_in_state_message_name) {
					return Json::parse(message->serialized_json).at("state").get<std::string>();
				}
			}

			return {};
		}

		// The sign-in page the panel was navigated to, answered the way Cognito answers.
		std::string redirect_for_the_page_on_screen() const
		{
			const std::string state_nonce = sesh_ai::auth::parse_redirect_url(
				browser_host.loaded_url,
				sesh_ai::tests::test_configuration().authorization_endpoint
			).state;

			return sesh_ai::tests::NetworkWorkerHarness::redirect_url(
				state_nonce,
				std::string{"example-code"},
				std::nullopt
			);
		}

		// Sign in through both threads: the automatic begin sign-in from the panel's
		// creation, the navigation the tick performs, and the redirect the browser
		// intercepts, answered by a successful exchange.
		void sign_in()
		{
			token_endpoint.scripted_responses.push_back(sesh_ai::tests::successful_token_response());

			open_panel();
			tick();
			run_worker();
			tick();

			graph->main_thread_sign_in().post_intercepted_redirect(
				sesh_ai::auth::secret_string{redirect_for_the_page_on_screen()}
			);
			run_worker();
		}

		std::vector<std::string> main_thread_log_lines;
		std::vector<std::string> worker_log_lines;
		sesh_ai::tests::NetworkWorkerEventRecord record;
		sesh_ai::tests::FakeNetworkWorkerClock clock;

		sesh_ai::transport::BundledSchemaValidator schema_bundle{schema_directory()};
		sesh_ai::transport::SchemaBundleLoadOutcome schema_bundle_load;
		sesh_ai::transport::BundledPayloadSchemaValidator<Json> document_validator{schema_bundle};
		sesh_ai::entry::JsonTextPayloadSchemaValidator text_validator{document_validator};

		sesh_ai::transport::NetworkWorkerInbox inbox;
		Queues queues;

		sesh_ai_tests::StubFxHost fx_host;
		sesh_ai_tests::StubItemHost item_host;
		sesh_ai_tests::StubMarkerRegionHost marker_region_host;
		sesh_ai_tests::StubRoutingHost routing_host;
		sesh_ai_tests::StubTrackStateHost track_state_host;
		sesh_ai_tests::StubTrackStructureHost track_structure_host;
		sesh_ai_tests::StubRenderHost render_host;
		sesh_ai::daw::render_coordinator render_coordinator{render_host};
		sesh_ai_tests::StubUndoStack undo_stack;
		sesh_ai::daw::undo_manager undo_manager{undo_stack};
		sesh_ai_tests::StubAliasStorage alias_storage;
		sesh_ai::daw::AliasStore alias_store{alias_storage};
		sesh_ai_tests::StubLearnedAliasLookup learned_aliases;
		sesh_ai_tests::StubTrackListSource track_list;
		sesh_ai_tests::StubProjectContextSource project_context_source;
		sesh_ai_tests::StubTransportActionInvoker transport_actions;
		sesh_ai_tests::RecordingBrowserHost browser_host;

		std::unique_ptr<Graph> graph;
		std::unique_ptr<Dispatcher> dispatcher;

		sesh_ai::tests::RecordingWorkerSocketConnection socket_connection;
		sesh_ai::tests::RecordingWorkerTokenEndpoint token_endpoint;
		sesh_ai::tests::DeterministicRandomSource random_source;
		sesh_ai::auth::TokenExchangeCompletionSlot completion_slot{clock.reader()};

		std::unique_ptr<sesh_ai::entry::NetworkWorkerComposition> network;
	};

}

TEST_CASE("the composed network side loads the vendored bundle it validates against", "[entry][network_composition]")
{
	ComposedNetworkSide composed;

	REQUIRE(composed.schema_bundle_load.loaded);
}

TEST_CASE("a setting problem shows notConfigured, and nothing signs in or connects", "[entry][network_composition]")
{
	ComposedNetworkSide composed{{missing_client_identifier()}};

	composed.open_panel();
	composed.tick();

	// The main thread's own first view, sent when the page loaded.
	CHECK(composed.last_published_sign_in_state() == "notConfigured");

	// The worker's first view is the same state, and reaches the panel too.
	composed.run_worker();
	composed.tick();

	CHECK(composed.last_published_sign_in_state() == "notConfigured");

	SECTION("no automatic sign-in is posted when the panel's browser is created")
	{
		CHECK(composed.graph->main_thread_sign_in().posted_begin_sign_in_count() == 0);
		CHECK(composed.inbox.size() == 0);
	}

	SECTION("the panel's sign-in button is discarded on the main thread")
	{
		CHECK_FALSE(composed.graph->main_thread_sign_in().accept_panel_sign_in("{}"));
		CHECK(composed.inbox.size() == 0);
	}

	SECTION("a begin sign-in that reaches the worker anyway is refused there")
	{
		composed.inbox.post(sesh_ai::transport::BeginSignInItem{});
		composed.run_worker();

		CHECK(composed.network->token_manager().state() == sesh_ai::auth::authentication_state::signed_out);
		CHECK(composed.graph->sign_in_slot().take_pending_navigation() == std::nullopt);
	}

	CHECK(composed.token_endpoint.received_requests.empty());
	CHECK(composed.socket_connection.open_count() == 0);
	CHECK(composed.network->transport_client().state() == sesh_ai::transport::connection_state::disconnected);
}

TEST_CASE("no connection is opened before a sign-in completes", "[entry][network_composition]")
{
	ComposedNetworkSide composed;

	composed.token_endpoint.scripted_responses.push_back(sesh_ai::tests::successful_token_response());

	composed.open_panel();
	composed.tick();

	// The automatic sign-in, posted once when the browser was created.
	REQUIRE(composed.graph->main_thread_sign_in().posted_begin_sign_in_count() == 1);

	composed.run_worker();
	composed.tick();

	REQUIRE(composed.network->token_manager().state() == sesh_ai::auth::authentication_state::awaiting_redirect);
	CHECK(composed.browser_host.loaded_url.rfind(
		sesh_ai::tests::test_configuration().authorization_endpoint, 0) == 0);
	CHECK(composed.socket_connection.open_count() == 0);

	// Waiting on the sign-in page connects nothing, short of the abandonment deadline.
	composed.clock.advance(std::chrono::minutes{9});
	composed.run_worker();

	CHECK(composed.socket_connection.open_count() == 0);

	composed.graph->main_thread_sign_in().post_intercepted_redirect(
		sesh_ai::auth::secret_string{composed.redirect_for_the_page_on_screen()}
	);
	composed.run_worker();

	CHECK(composed.network->token_manager().state() == sesh_ai::auth::authentication_state::signed_in);
	REQUIRE(composed.socket_connection.open_count() == 1);
	CHECK(composed.socket_connection.presented_tokens.front() == sesh_ai::tests::example_access_token);
}

TEST_CASE("a connection's snapshot request reaches the socket as one state:project_context", "[entry][network_composition]")
{
	ComposedNetworkSide composed;

	composed.sign_in();
	REQUIRE(composed.socket_connection.open_count() == 1);

	// What the io thread posts when the server accepts the handshake.
	composed.inbox.post(sesh_ai::transport::SocketConnectedItem{});
	composed.run_worker();

	REQUIRE(composed.network->transport_client().state() == sesh_ai::transport::connection_state::connected);
	REQUIRE(composed.graph->project_context_snapshot_request().request_pending());

	// The tick builds one snapshot onto the outbound queue and hands it to the inbox.
	const sesh_ai::entry::TickReport report = composed.tick();

	CHECK(report.outbound_envelopes_sent == 1);
	CHECK_FALSE(report.requested_work_failed);
	CHECK(composed.inbox.size() == 1);
	CHECK_FALSE(composed.graph->project_context_snapshot_request().request_pending());

	// The worker encodes it, validates it against the bundle, and emits it.
	composed.run_worker();

	REQUIRE(composed.socket_connection.sent_envelope_types.size() == 1);
	CHECK(composed.socket_connection.sent_envelope_types.front() == "state:project_context");

	SECTION("a tick with no request builds nothing")
	{
		const sesh_ai::entry::TickReport quiet = composed.tick();

		CHECK(quiet.outbound_envelopes_sent == 0);
		CHECK(composed.inbox.size() == 0);
	}
}

TEST_CASE("the graph composed beside the network side still registers all 42 tools", "[entry][network_composition]")
{
	ComposedNetworkSide composed;

	const sesh_ai::entry::ToolRegistryCompositionReport& report = composed.graph->tool_registry_report();

	CHECK_FALSE(report.anything_was_refused());
	CHECK(report.every_constrained_tool_registered());
	CHECK(report.registered_tool_names.size() == 42);
}

#endif
