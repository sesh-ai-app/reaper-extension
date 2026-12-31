// The composition root's translation half: the graph bound to nlohmann/json and to the
// REAPER C API (task 24.3, requirements 1.1, 2.4, 5.1, 5.2, 9.1, 15.4, 22.1).
//
// `entry/extension_composition.h` decides what goes where and what is reported when a
// piece is missing, and it is a header so the suite can drive all of it against stubs.
// This file is the dull half that header's comment promised: one instantiation, the
// nine REAPER-backed adapters constructed, and the three JSON seams filled in.
//
// It is also the file that makes the extension do anything at all. Until it existed,
// `ToolCallPayloadCodec::is_complete()` was false, the dispatch path in
// `ExecutorToolCallRouter` returned early on every call, all 42 tools were unregistered
// because every `register_*_tools` declines an incomplete codec, and
// `plugin_entry.cpp` passed a default-constructed `EnvelopeRouter` that the Main-Thread
// Dispatcher reads as "nothing routes yet".
//
// ---------------------------------------------------------------------------
// Where the 42 tools' JSON actually comes from
//
// None of it is here either. Tasks 24.1 and 24.2 put the readers and the writers in
// `src/transport/`, beside the schemas they answer to, and `entry/tool_payload_codecs.h`
// is where they are assembled — in a header rather than in this file, so that
// `tests/entry/tool_payload_codecs_test.cpp` can call the same two functions this file
// calls and assert the number of tools that register. That matters because a family left
// out of the assembly is not a compile error: every `register_*_tools` declines an
// incomplete codec, so the symptom is tools quietly absent from the registry. See that
// header's own comment.
//
// What is left here is the one thing that genuinely cannot move: turning the renderer's
// text into a document, which is the one call into nlohmann/json on the bridge path.
//
// ---------------------------------------------------------------------------
// The Network Worker (task 45.2)
//
// Constructed here over the graph, from the Extension Settings the plugin entry resolved
// once at load: the CEF Token Endpoint and the Login Page Presenter under the Token
// Manager, `SocketIoConnection` over a `NetworkWorkerSocketEventReceiver` posting into
// the inbox, the Transport Client over the graph's snapshot request flag and connection
// status slot, and the Envelope Codec over the vendored bundle. The wiring itself is
// `entry/network_worker_composition.h`, which the suite drives over recorders; this file
// supplies the production seams and the thread. The plugin entry starts the thread after
// the registrations are taken and stops it at teardown step two. Nothing connects at
// load. `ui/cef_token_endpoint.h` names no CEF type, so this file still includes no CEF
// header.
//
// ---------------------------------------------------------------------------
// The nine adapters
//
// Every REAPER-backed adapter in this tree takes `reaper_plugin_info_t*` and resolves
// its own function pointers through the registration table's `GetFunc`, so constructing
// all of them needs nothing from the SDK's import table and this file includes no SDK
// header. An adapter whose functions REAPER did not supply reports that through its own
// `unresolved_function_names`, which is a gap a log line can name rather than a null
// call inside a producer's session.
//
// ---------------------------------------------------------------------------
// Where the resolver's structural roles come from (task 30.1)
//
// Requirement 7.2 makes Structural_Role the resolver's third source, and requirement 6.6
// has the Project Context Builder deriving roles. Asking the builder for them would be
// a cycle: the builder is a member of the graph, and the track list source is one of
// the graph's inputs, constructed before it.
//
// The cycle is avoided by not going through the builder at all. The builder owns no
// part of the derivation. It reads the project through `project_context_source_` and
// hands the reading to `build_project_context_snapshot`, and requirement 18.3 makes the
// role a pure function of what that reading carries. `project_context_source_` is an
// input to the graph like the track list source, so the track list source's
// structural role reader takes it by reference and makes the same two calls
// (`bind_structural_role_reader` in `extension_composition.h`). Both inputs exist
// before the graph does, and neither refers to the graph.
//
// Two alternatives were rejected. Binding a reader into the builder after the graph is
// built would work, but it needs a lifetime argument for the window before binding and
// gains nothing. A second reader of the routing signals, in the track list source or a
// tool host, could drift from the context source's, and then the resolver and the
// snapshot would disagree about a track's role. Here there is one reader and one
// derivation, so they cannot disagree about the same project state.
// `tests/entry/structural_role_wiring_test.cpp` asserts that agreement against the
// snapshot the builder publishes.
//
// The roles are read when the resolver runs, during the tool call, rather than taken
// from the last snapshot. Names and aliases are read at call time, and taking roles
// from a snapshot that is a debounce interval old would match a role against a track
// list that may since have changed. "The submix" after the producer re-routed would
// then resolve to the track that used to be one. At call time the role is the one a
// snapshot taken at that moment would report. If the server's snapshot is older and
// the routing has changed since, the debounced snapshot that follows reports the same
// role the resolver used. The cost is one project read per tool call. That is the
// same read a snapshot makes, on the main thread, where the tool call already runs
// (requirement 22.3).
//
// So the claim is precise: for the same project state, the role the resolver matches
// for a track is the role the snapshot reports for it. The two walks are joined on
// GUID. The context source reads `GUID` through `GetSetMediaTrackInfo_String`, and the
// track list source formats `GetTrackGUID` with `guidToString`. Both produce REAPER's
// braced form, and the join ignores case. If REAPER spelled them differently, the
// track would carry no role and a role pattern would be refused, not misdirected.

#include <entry/composed_extension.h>

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <auth/platform_secure_random.h>
#include <auth/token_endpoint_exchange.h>
#include <auth/token_exchange_completion_slot.h>
#include <context/reaper_project_context_source.h>
#include <daw/alias_store.h>
#include <daw/object_resolver.h>
#include <daw/reaper_alias_storage.h>
#include <daw/reaper_fx_host.h>
#include <daw/reaper_render_host.h>
#include <daw/reaper_undo_stack.h>
#include <daw/render_coordinator.h>
#include <daw/stored_alias_lookup.h>
#include <daw/tools/reaper_item_host.h>
#include <daw/tools/reaper_marker_region_host.h>
#include <daw/tools/reaper_routing_host.h>
#include <daw/tools/reaper_track_state_host.h>
#include <daw/tools/reaper_track_structure_host.h>
#include <daw/undo_manager.h>
#include <entry/network_worker_composition.h>
#include <entry/reaper_remembered_email_store.h>
#include <entry/remembered_email_persistence.h>
#include <entry/tool_payload_codecs.h>
#include <transport/network_worker_inbox_items.h>
#include <transport/network_worker_socket_event_receiver.h>
#include <transport/network_worker_thread.h>
#include <transport/outbound_envelope_sender.h>
#include <transport/schema_validator.h>
#include <transport/transport_client.h>
#include <transport/transport_handler.h>
#include <ui/bridge_parsing.h>
#include <ui/cef_token_endpoint.h>

#include <nlohmann/json.hpp>

namespace sesh_ai::entry {

	namespace {

		using Json = nlohmann::json;

		// REAPER's active project, which is what its API takes a null project to mean.
		// Named rather than written as `nullptr` ten times, because "the project the
		// producer is looking at" is the decision and `nullptr` is only how it is spelled.
		ReaProject* const active_project = nullptr;

		// ---------------------------------------------------------------------------
		// The bridge
		// ---------------------------------------------------------------------------

		// One message from the renderer, parsed and then read.
		//
		// The parse is the only part of this that needs a JSON library, which is exactly
		// why `ui::read_inbound_bridge_message` takes an already-parsed document: every
		// decision it makes — direction, object-ness, the properties each schema
		// requires, and whether a `confirm:*` payload's `decision` agrees with the name it
		// arrived under — is then compiled and driven by the suite.
		//
		// `parse` with `allow_exceptions` off, because this is renderer-supplied text on
		// the thread that draws REAPER's UI. A throw here would unwind through CEF's C
		// callback, which is undefined behaviour and in practice a REAPER crash; a
		// discarded document is the same information as a value.
		BridgeMessageDispatcherSink<Json, transport::OutboundEnvelope>::MessageReader
		build_bridge_message_reader()
		{
			return [](std::string_view message_name, const std::string& serialized_json) {
				Json document = Json::parse(serialized_json, nullptr, false);

				std::optional<Json> parsed_payload;

				if (!document.is_discarded()) {
					parsed_payload = std::move(document);
				}

				return ui::read_inbound_bridge_message<Json>(message_name, std::move(parsed_payload));
			};
		}

		// ---------------------------------------------------------------------------
		// The graph, and everything under it
		// ---------------------------------------------------------------------------

		// Owns the vendored schema bundle and the Network Worker inbox, the nine
		// REAPER-backed adapters, the three sources, the graph over them, and the Network
		// Worker's side (task 45.2).
		//
		// Member declaration order is construction order and is load-bearing three times.
		// The adapters before the things that wrap them — the undo stack before the Undo
		// Manager, the alias storage before the Alias Store before the lookup that reads
		// it, the render host before the Render Coordinator — and all of them before the
		// graph, which holds every one by reference. The schema bundle and the inbox
		// before the graph too, because the graph's `MainThreadSignIn` holds the bridge
		// validator and posts into the inbox, and the plugin entry's dispatcher posts
		// into the inbox until teardown step three. And the network side after the graph,
		// because it holds the graph's Sign-in slot, presence flag, snapshot request flag,
		// and connection status slot.
		//
		// Read bottom-up it is the destruction order. The worker thread goes first, so it
		// is joined before anything it reaches is destroyed (its destructor stops it if
		// teardown step two did not); then the Transport Client and the Token Manager;
		// then the socket connection, whose io thread posts into the inbox; then the
		// graph; and the inbox and the bundle last.
		class ReaperBackedExtension final : public ComposedExtension {
		public:
			ReaperBackedExtension(ComposedExtensionDependencies dependencies)
				: write_main_thread_log_line_{dependencies.write_main_thread_log_line},
				write_network_thread_log_line_{dependencies.write_network_thread_log_line},
				schema_bundle_{dependencies.schema_directory},
				schema_bundle_load_{load_schema_bundle(schema_bundle_, dependencies.schema_directory)},
				schema_document_validator_{schema_bundle_},
				schema_text_validator_{schema_document_validator_},
				fx_host_{dependencies.plugin_info, active_project},
				item_host_{dependencies.plugin_info, active_project},
				marker_region_host_{dependencies.plugin_info, active_project},
				routing_host_{dependencies.plugin_info, active_project},
				track_state_host_{dependencies.plugin_info, active_project},
				track_structure_host_{dependencies.plugin_info, active_project},
				render_host_{dependencies.plugin_info, active_project},
				render_coordinator_{render_host_},
				undo_stack_{dependencies.plugin_info},
				undo_manager_{undo_stack_},
				alias_storage_{dependencies.plugin_info, active_project},
				alias_store_{alias_storage_},
				learned_aliases_{alias_store_},
				project_context_source_{dependencies.plugin_info, active_project},
				track_list_{
					dependencies.plugin_info,
					active_project,
					bind_structural_role_reader(project_context_source_)
				},
				transport_actions_{dependencies.plugin_info},
				graph_{
					build_graph_dependencies(dependencies),
					transport::ToolRequestReader{},
					transport::ToolResultWriter<Json>{}
				},
				token_exchange_completion_slot_{std::make_shared<auth::TokenExchangeCompletionSlot>()},
				token_endpoint_{
					token_exchange_completion_slot_,
					[write_line = write_network_thread_log_line_](const auth::token_exchange_log_entry& entry) {
						if (write_line) {
							write_line(entry.reports_failure ? LogSeverity::warning : LogSeverity::information, entry.line);
						}
					}
				},
				socket_event_receiver_{inbox_},
				remembered_email_slot_{dependencies.request_ui_state_publication},
				remembered_email_store_{dependencies.plugin_info},
				remembered_email_persistence_{
					remembered_email_slot_,
					remembered_email_store_,
					write_main_thread_log_line_
				}
			{
				write_schema_bundle_lines(dependencies.schema_directory);
				compose_network_worker(dependencies);
			}

			ReaperMessageDispatcher& message_dispatcher() override
			{
				return graph_.message_dispatcher();
			}

			// The graph's publish step, then the remembered sign-in email's ExtState write,
			// both on the main thread's tick (requirement 17.16).
			std::function<void()> ui_state_publisher() override
			{
				return [publish = graph_.ui_state_publisher(), this] {
					publish();
					remembered_email_persistence_.apply_pending_change();
				};
			}

			ui::UiHost& ui_host() override { return graph_.ui_host(); }

			ui::DeferredBrowserHost& deferred_browser_host() override
			{
				return graph_.deferred_browser_host();
			}

			ui::DeferredConnectionStatePresenter& connection_state_presenter() override
			{
				return graph_.connection_state_presenter();
			}

			ReaperProjectContextBuilder& project_context_builder() override
			{
				return graph_.project_context_builder();
			}

			context::ProjectContextSnapshotRequestFlag& project_context_snapshot_request() override
			{
				return graph_.project_context_snapshot_request();
			}

			ui::MainThreadSignIn& main_thread_sign_in() override
			{
				return graph_.main_thread_sign_in();
			}

			std::function<void(transport::OutboundEnvelope)> outbound_envelope_sender() override
			{
				return transport::outbound_envelope_sender_posting_to<
					transport::OutboundEnvelope,
					transport::OutboundEnvelopeItem
				>(inbox_);
			}

			bool start_network_worker() override
			{
				if (network_worker_thread_ == nullptr) {
					return false;
				}

				const transport::network_worker_start_outcome outcome = network_worker_thread_->start();

				if (outcome != transport::network_worker_start_outcome::started
					&& outcome != transport::network_worker_start_outcome::already_started) {
					// `thread_creation_failed` was logged by the thread itself.
					return false;
				}

				// Informational, so through the network side's writer, which carries a
				// severity and is safe from this thread too.
				if (write_network_thread_log_line_) {
					write_network_thread_log_line_(
						LogSeverity::information,
						"Started the Network Worker. It connects to the server after a sign-in completes."
					);
				}

				return true;
			}

			bool stop_network_worker() override
			{
				if (network_worker_thread_ == nullptr) {
					// Still closes the inbox, so a late post from the main thread reaches
					// nothing. With no worker there is nothing else to stop.
					inbox_.post(transport::ShutDownItem{});

					return true;
				}

				network_worker_thread_->stop();

				return network_worker_thread_->has_stopped() && !network_worker_thread_->is_running();
			}

			void note_cef_initialized() override { token_endpoint_.mark_cef_initialized(); }

			void note_cef_shutting_down() override { token_endpoint_.mark_cef_shut_down(); }

			const ToolRegistryCompositionReport& tool_registry_report() const override
			{
				return graph_.tool_registry_report();
			}

			std::size_t unavailable_tool_call_count() const override
			{
				return graph_.tool_call_router().unavailable_call_count();
			}

		private:
			// Loaded once, before the graph. An empty directory is the plugin entry's "not
			// found", which `write_schema_bundle_lines` reports instead of a load failure.
			static transport::SchemaBundleLoadOutcome load_schema_bundle(
				transport::BundledSchemaValidator& schema_bundle,
				const std::string& schema_directory)
			{
				if (schema_directory.empty()) {
					return transport::SchemaBundleLoadOutcome{};
				}

				return schema_bundle.load();
			}

			// One line when the bundle did not load, naming the first files that failed.
			// Without it every envelope is refused and no sign-in state reaches the panel.
			void write_schema_bundle_lines(const std::string& schema_directory)
			{
				if (schema_bundle_load_.loaded) {
					return;
				}

				std::string line{"The protocol schemas did not load, so every envelope will be refused and "
					"the panel will show no sign-in state."};

				if (schema_directory.empty()) {
					line.append(" No schema directory was found beside the extension binary.");
				} else {
					line.append(" Schema directory: '");
					line.append(schema_directory);
					line.append("'.");

					constexpr std::size_t named_error_limit = 3;
					std::size_t named_error_count = 0;

					for (const std::string& error : schema_bundle_load_.errors) {
						if (named_error_count == named_error_limit) {
							line.append(" And ");
							line.append(std::to_string(schema_bundle_load_.errors.size() - named_error_limit));
							line.append(" more.");

							break;
						}

						line.append(" ");
						line.append(error);
						++named_error_count;
					}
				}

				write_main_thread_line(line);
			}

			// The Network Worker, over the graph's slots, when there is a server to connect
			// to and a queue to answer into. Otherwise nothing is constructed, nothing is
			// started, and the panel still shows the settings problems: the graph's
			// `MainThreadSignIn` builds its first view from them.
			void compose_network_worker(const ComposedExtensionDependencies& dependencies)
			{
				if (dependencies.inbound_queue == nullptr) {
					write_main_thread_line(
						"Did not construct the Network Worker: there is no inbound queue for it. Sesh AI will "
						"not sign in or connect this launch."
					);

					return;
				}

				if (!dependencies.settings.server_endpoint.has_value()) {
					// The setting problem naming the host was already logged with the
					// rest, so this line says only what follows from it.
					write_main_thread_line(
						"Did not construct the Network Worker: the server host setting is missing or "
						"invalid, so there is nothing to connect to. Sesh AI will not sign in or connect "
						"this launch."
					);

					return;
				}

				socket_connection_ = std::make_unique<transport::SocketIoConnection>(socket_event_receiver_);

				transport::network_worker_log_writer write_worker_line =
					[write_line = write_network_thread_log_line_](std::string_view line) {
						if (write_line) {
							write_line(LogSeverity::information, line);
						}
					};

				network_worker_ = std::make_unique<NetworkWorkerComposition>(
					NetworkWorkerCompositionDependencies{
						inbox_,
						*socket_connection_,
						token_endpoint_,
						random_source_,
						*token_exchange_completion_slot_,
						schema_document_validator_,
						*dependencies.inbound_queue,
						graph_.sign_in_slot(),
						graph_.panel_browser_presence(),
						graph_.project_context_snapshot_request(),
						graph_.connection_state_presenter(),
						dependencies.settings.cognito_configuration,
						*dependencies.settings.server_endpoint,
						dependencies.settings.problems,
						write_worker_line,
						transport::network_worker_clock_reader{},
						transport::network_worker_inbox_wait{},

						// Read once, here on the main thread at load, before the worker
						// thread exists (requirement 17.16).
						remembered_email_persistence_.load_once(),
						[&slot = remembered_email_slot_](auth::RememberedEmailChange change) {
							slot.write(std::move(change));
						}
					}
				);

				network_worker_thread_ = std::make_unique<transport::ProductionNetworkWorkerThread>(
					network_worker_->loop(),
					inbox_,
					*token_exchange_completion_slot_,
					std::move(write_worker_line)
				);
			}

			void write_main_thread_line(std::string_view line) const
			{
				if (write_main_thread_log_line_) {
					write_main_thread_log_line_(line);
				}
			}

			// Built in the graph's position in the initialiser list, so every member it
			// takes a reference to is already constructed. A member function rather than
			// an inline brace-initialiser because the eleven host references read better
			// named than positional.
			ReaperExtensionObjectGraph::Dependencies build_graph_dependencies(
				const ComposedExtensionDependencies& dependencies)
			{
				ToolHostReferences hosts{
					fx_host_,
					item_host_,
					marker_region_host_,
					routing_host_,
					track_state_host_,
					track_structure_host_,
					render_coordinator_,
					undo_manager_,
					alias_store_,
					learned_aliases_
				};

				return ReaperExtensionObjectGraph::Dependencies{
					*dependencies.outbound_queue,
					hosts,
					track_list_,
					project_context_source_,
					transport_actions_,
					dependencies.request_ui_state_publication,
					build_tool_call_codec<transport::InboundEnvelope, Json>(),
					build_tool_payload_codecs<Json>(),
					build_bridge_message_reader(),
					&ui::serialise_verbatim_bridge_payload<Json>,

					// The main thread's end of sign-in (task 44.1), posting into the
					// Network Worker inbox. The bridge validator is the bundle's, which
					// answers nothing when it did not load: every `panel:sign_in` is then
					// discarded and no view is sent, each with a line.
					main_thread_sign_in_dependencies_posting_to(
						inbox_,
						&schema_text_validator_,
						write_main_thread_log_line_,
						dependencies.settings.problems,
						dependencies.write_main_thread_information_line
					),
					// Routine lines, so the information writer — or the warning writer when
					// there is none, which is what `ComposedExtensionDependencies` says an
					// empty information writer means.
					dependencies.write_main_thread_information_line
						? dependencies.write_main_thread_information_line
						: write_main_thread_log_line_
				};
			}

			// ---- the logs ----
			ui::BridgeLogLineWriter write_main_thread_log_line_;
			NetworkThreadLogWriter write_network_thread_log_line_;

			// ---- the vendored schema bundle, and both views of it ----
			//
			// The codec reads documents and the bridge reads text, so the bundle is
			// adapted twice. Before the graph, whose `MainThreadSignIn` holds the second.
			transport::BundledSchemaValidator schema_bundle_;
			transport::SchemaBundleLoadOutcome schema_bundle_load_;
			transport::BundledPayloadSchemaValidator<Json> schema_document_validator_;
			JsonTextPayloadSchemaValidator schema_text_validator_;

			// ---- the Network Worker inbox ----
			//
			// Before the graph, which posts into it, and before the socket connection,
			// whose io thread posts into it. Outlives the dispatcher's sender, which the
			// plugin entry destroys at teardown step three.
			transport::NetworkWorkerInbox inbox_;

			// ---- the nine REAPER-backed adapters ----
			daw::ReaperFxHost fx_host_;
			daw::tools::ReaperItemHost item_host_;
			daw::tools::ReaperMarkerRegionHost marker_region_host_;
			daw::tools::ReaperRoutingHost routing_host_;
			daw::tools::ReaperTrackStateHost track_state_host_;
			daw::tools::ReaperTrackStructureHost track_structure_host_;

			// Render reaches the tool layer through the Coordinator rather than the host,
			// because `render` is the one tool whose logic is a component of its own.
			daw::ReaperRenderHost render_host_;
			daw::render_coordinator render_coordinator_;

			// ADR 0015's undo discipline, over REAPER's own stack.
			daw::reaper_undo_stack undo_stack_;
			daw::undo_manager undo_manager_;

			// Both faces of the alias store are needed: the two alias tools write through
			// the store, and `list_tracks` and the resolver read through the lookup.
			daw::ReaperAliasStorage alias_storage_;
			daw::AliasStore alias_store_;
			daw::StoredAliasLookup learned_aliases_;

			// ---- the three sources the graph reads rather than registers over ----
			//
			// The context source before the track list source, because the track list
			// source's structural role reader holds it by reference. Destroyed after it,
			// so the reader can never reach a source that is gone. The graph is
			// destroyed before either, so no tool call can be running when they go.
			context::ReaperProjectContextSource project_context_source_;
			daw::ReaperTrackListSource track_list_;
			transport::ReaperTransportActionInvoker transport_actions_;

			// Holds every one of the above by reference.
			ReaperExtensionObjectGraph graph_;

			// ---- the Network Worker's side ----
			//
			// Shared with every request client CEF holds, so it outlives the last one
			// whatever order CEF releases them in (`ui/cef_token_endpoint.h`).
			std::shared_ptr<auth::TokenExchangeCompletionSlot> token_exchange_completion_slot_;
			ui::CefTokenEndpoint token_endpoint_;
			auth::PlatformSecureRandomSource random_source_;
			transport::NetworkWorkerSocketEventReceiver socket_event_receiver_;

			// The remembered sign-in email (requirement 17.16). Before the worker, which
			// writes into the slot, and destroyed after it. Only the persistence object
			// holds the store, and it is called on the main thread only.
			RememberedEmailSlot remembered_email_slot_;
			ReaperRememberedEmailStore remembered_email_store_;
			MainThreadRememberedEmailPersistence remembered_email_persistence_;

			// Empty when no worker was composed. See `compose_network_worker`.
			std::unique_ptr<transport::SocketIoConnection> socket_connection_;
			std::unique_ptr<NetworkWorkerComposition> network_worker_;

			// Last, so it is destroyed first: its destructor stops and joins the thread
			// before anything the loop reaches is gone.
			std::unique_ptr<transport::ProductionNetworkWorkerThread> network_worker_thread_;
		};

	}

	std::unique_ptr<ComposedExtension> compose_extension(
		ComposedExtensionDependencies dependencies)
	{
		// The one refusal. See the declaration's comment: a graph with no outbound queue
		// could be built and could not answer anything, and an empty handle is a
		// condition the plugin entry already has a log line and a startup path for.
		if (dependencies.outbound_queue == nullptr) {
			return nullptr;
		}

		return std::unique_ptr<ComposedExtension>(
			new ReaperBackedExtension{std::move(dependencies)}
		);
	}

}
