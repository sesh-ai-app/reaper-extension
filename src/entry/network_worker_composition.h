// The Network Worker's side of the composition root (task 45.2, requirements 1.1, 3.1,
// 17.1, 17.10, 28.1, 28.5, 29.1, 29.8, design "Plugin Entry" and "Network Worker").
//
// `entry/extension_composition.h` builds the main thread's graph. This header builds
// what runs on the Network Worker: the Token Manager over the Login Page Presenter and a
// token endpoint, the Transport Client over the connection status slot, the snapshot
// request flag and the Token Manager's access tokens, the Envelope Codec, and the loop
// that owns all three. `entry/extension_composition.cpp` constructs it over the
// production seams (the CEF Token Endpoint, `SocketIoConnection`, the platform's
// entropy, and the vendored schema bundle) and runs the loop on
// `ProductionNetworkWorkerThread`. The suite constructs the same class over recorders
// and drives the loop one pass at a time (tests/entry/network_worker_composition_test.cpp).
//
// ---------------------------------------------------------------------------
// What is held by reference, and why
//
// Everything another thread can reach is held by reference and owned by the caller:
// the inbox, which the Socket.IO io thread, the main thread, and CEF's UI thread post
// into; the token exchange completion slot, which the CEF Token Endpoint's request
// clients hold too; the Sign-in slot, the panel browser presence flag, the snapshot
// request flag, and the connection status slot, which the main thread reads; and the
// inbound queue, which the tick drains. They must all outlive this object, and the
// worker thread must be joined before any of them is destroyed. Teardown step two
// joins it, before the queues go at step three and the graph at step four.
//
// The socket connection and the token endpoint are references for a different reason:
// each needs something this object does not own to be constructed (the inbox, through
// `NetworkWorkerSocketEventReceiver`, and the completion slot), and the suite replaces
// both.
//
// ---------------------------------------------------------------------------
// No connection at construction
//
// Nothing here connects. The Transport Client starts disconnected with the signed-out
// notice, and the loop's only `connect` is after a sign-in completes with a usable
// token (requirement 29.8). With a setting problem reported, the loop refuses every
// begin sign-in and never connects (requirement 28.5), and the view it publishes is
// `notConfigured`.

#ifndef SESH_AI_ENTRY_NETWORK_WORKER_COMPOSITION_H
#define SESH_AI_ENTRY_NETWORK_WORKER_COMPOSITION_H

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include <auth/authorization_request.h>
#include <auth/secret_string.h>
#include <auth/secure_random.h>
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
#include <ui/login_page_presenter.h>
#include <ui/main_thread_sign_in.h>

namespace sesh_ai::entry {

	// The bridge validator `MainThreadSignIn` takes: JSON text in, parsed, and validated
	// as a document by the validator behind it.
	//
	// `ui/bridge_serialisation.h` takes the payload as text so that it names no JSON
	// library, and this is the adapter its comment names. Text that does not parse fails
	// with one error, which `validated_bridge_message_for` reports as a refusal. Parsed
	// with exceptions off, because the main thread calls this from the tick.
	class JsonTextPayloadSchemaValidator final : public transport::PayloadSchemaValidator<std::string> {
	public:
		explicit JsonTextPayloadSchemaValidator(transport::PayloadSchemaValidator<nlohmann::json>& document_validator)
			: document_validator_{document_validator}
		{
		}

		transport::SchemaValidationOutcome validate_against(
			std::string_view schema_path,
			const std::string& payload) override
		{
			const nlohmann::json document = nlohmann::json::parse(payload, nullptr, false);

			if (document.is_discarded()) {
				transport::SchemaValidationOutcome outcome;

				outcome.schema_path = std::string{schema_path};
				outcome.errors.emplace_back("the payload is not JSON");

				return outcome;
			}

			return document_validator_.validate_against(schema_path, document);
		}

	private:
		transport::PayloadSchemaValidator<nlohmann::json>& document_validator_;
	};

	// The main thread's end of sign-in, posting to the Network Worker inbox (task 44.1's
	// seams, filled).
	//
	// `inbox` must outlive the graph the result is given to. A null validator is passed
	// on as null, which `MainThreadSignIn` reads as "send nothing, discard every
	// `panel:sign_in`".
	inline ui::MainThreadSignInDependencies main_thread_sign_in_dependencies_posting_to(
		transport::NetworkWorkerInbox& inbox,
		transport::PayloadSchemaValidator<std::string>* bridge_payload_validator,
		ui::BridgeLogLineWriter write_log_line,
		std::vector<SettingProblem> setting_problems,
		ui::BridgeLogLineWriter write_information_line = {})
	{
		ui::MainThreadSignInDependencies dependencies;

		dependencies.bridge_payload_validator = bridge_payload_validator;
		dependencies.post_begin_sign_in = [&inbox] { inbox.post(transport::BeginSignInItem{}); };
		dependencies.post_redirect_observed = [&inbox](auth::secret_string redirect_url) {
			inbox.post(transport::RedirectObservedItem{std::move(redirect_url)});
		};
		dependencies.write_log_line = std::move(write_log_line);
		dependencies.write_information_line = std::move(write_information_line);
		dependencies.setting_problems = std::move(setting_problems);

		return dependencies;
	}

	// What the Network Worker's components are built over. See the file comment for
	// which of these must outlive the composition and why.
	struct NetworkWorkerCompositionDependencies {
		transport::NetworkWorkerInbox& inbox;

		// `SocketIoConnection` in production, over a `NetworkWorkerSocketEventReceiver`
		// posting into `inbox`.
		transport::SocketConnection& socket_connection;

		// The CEF Token Endpoint in production.
		auth::TokenEndpoint& token_endpoint;

		auth::SecureRandomSource& random_source;

		// The same slot the token endpoint completes, for the worker's teardown cancel.
		auth::TokenExchangeCompletionSlot& completion_slot;

		// What the Envelope Codec validates against: the vendored bundle in production.
		transport::PayloadSchemaValidator<nlohmann::json>& envelope_payload_validator;

		// The network thread's half of the queue pair.
		transport::ConcurrentQueue<transport::InboundEnvelope>& inbound_queue;

		// The object graph's, read by the main thread's tick.
		ui::SignInSlot& sign_in_slot;
		const ui::PanelBrowserPresence& panel_browser_presence;
		transport::ProjectContextSnapshotPublisher& snapshot_publisher;
		transport::ConnectionStatePresenter& connection_status_slot;

		// From the Extension Settings, resolved once at load.
		auth::cognito_configuration cognito_configuration;
		transport::SecureEndpoint server_endpoint;
		std::vector<SettingProblem> setting_problems;

		// Called on the Network Worker. Must be safe from any thread.
		transport::network_worker_log_writer write_log_line;

		// Empty in production, which means the steady clock and the inbox's own wait.
		// The suite supplies a fake clock and a wait that returns at once.
		transport::network_worker_clock_reader read_clock;
		transport::network_worker_inbox_wait wait_for_inbox;

		// Requirement 17.16. What the main thread read from REAPER's ExtState at load,
		// validated, and the callable that hands a change back to the main thread
		// (`RememberedEmailSlot::write` in production). Both may be empty.
		std::optional<std::string> remembered_email = {};
		transport::remembered_email_change_publisher publish_remembered_email_change = {};
	};

	// The Token Manager, the Transport Client, the Envelope Codec, and the loop that owns
	// them. Constructed on the main thread at load; after that, everything but the
	// accessors' read-only uses belongs to the thread that runs `loop()`.
	//
	// Member order is construction order: the presenter before the Token Manager that
	// calls it, the Token Manager before the access token source that reads it, both
	// before the Transport Client, and the loop last because it holds every one of them.
	class NetworkWorkerComposition {
	public:
		explicit NetworkWorkerComposition(NetworkWorkerCompositionDependencies dependencies)
			: login_page_{dependencies.panel_browser_presence, dependencies.sign_in_slot},
			token_manager_{
				std::move(dependencies.cognito_configuration),
				login_page_,
				dependencies.token_endpoint,
				dependencies.random_source,
				dependencies.read_clock
			},
			access_token_source_{token_manager_},
			transport_client_{
				std::move(dependencies.server_endpoint),
				dependencies.socket_connection,
				access_token_source_,
				dependencies.snapshot_publisher,
				dependencies.connection_status_slot,
				dependencies.read_clock
			},
			envelope_codec_{dependencies.envelope_payload_validator},
			loop_{
				dependencies.inbox,
				transport_client_,
				token_manager_,
				envelope_codec_,
				dependencies.inbound_queue,
				dependencies.sign_in_slot,
				dependencies.completion_slot,
				transport::NetworkWorkerSettings{
					std::move(dependencies.setting_problems),
					std::move(dependencies.write_log_line),
					std::move(dependencies.read_clock),
					std::move(dependencies.wait_for_inbox),
					std::move(dependencies.remembered_email),
					std::move(dependencies.publish_remembered_email_change)
				}
			}
		{
		}

		// Every member holds a reference to another, and the loop to all of them.
		NetworkWorkerComposition(const NetworkWorkerComposition&) = delete;
		NetworkWorkerComposition& operator=(const NetworkWorkerComposition&) = delete;
		NetworkWorkerComposition(NetworkWorkerComposition&&) = delete;
		NetworkWorkerComposition& operator=(NetworkWorkerComposition&&) = delete;

		// What `ProductionNetworkWorkerThread` runs.
		transport::ProductionNetworkWorkerLoop& loop() { return loop_; }

		const auth::TokenManager& token_manager() const { return token_manager_; }
		const transport::TransportClient& transport_client() const { return transport_client_; }

	private:
		ui::SignInSlotLoginPagePresenter login_page_;
		auth::TokenManager token_manager_;
		transport::TokenManagerAccessTokenSource access_token_source_;
		transport::TransportClient transport_client_;
		transport::EnvelopeCodec<nlohmann::json> envelope_codec_;
		transport::ProductionNetworkWorkerLoop loop_;
	};

}

#endif
