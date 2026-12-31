// The Network Worker loop (task 41.3, requirements 3.3, 3.6, 17.5, 17.6, 17.10, 17.11,
// 28.5, 29.1 to 29.6, 29.8, design "Network Worker").
//
// One thread of the extension's own owns the Transport Client, the Token Manager, and
// the Envelope Codec, and is the only thread that calls into them (requirement 29.1).
// Every other thread reaches them by posting an item to the inbox
// (transport/network_worker_inbox_items.h). This file is the loop that thread runs. The
// thread itself is a thin wrapper in a `.cpp` (task 41.4).
//
// ---------------------------------------------------------------------------
// A template over its seams, and no thread
//
// The loop is written over the inbox, the Transport Client, the Token Manager, the
// Envelope Codec, the inbound queue, the Sign-in slot, and the token exchange completion
// slot, plus two function seams: the clock, and the wait on the inbox. Production uses
// the real types (`ProductionNetworkWorkerLoop` at the bottom) and the inbox's own wait.
// The suite substitutes a fake clock and a wait that moves that clock to the deadline it
// was asked for, so it drives the loop pass by pass with no thread and no real time.
//
// ---------------------------------------------------------------------------
// One pass, in order
//
//   1. Act on every scheduled time already past: `reconnect_if_due`, `refresh_if_due`,
//      and `sign_out` at the sign-in deadline. A time that passed while the previous
//      item was handled, or during a 15-second token exchange, is acted on here with no
//      wait (requirement 29.3). Doing this before the next item is what makes a redirect
//      taken after the deadline a redirect for an abandoned sign-in (requirement 17.11),
//      and it stops a busy inbox from starving the timers.
//   2. Take the oldest inbox item, if there is one, and handle it to completion
//      (requirement 29.2).
//   3. Publish the sign-in view state into the Sign-in slot if it changed.
//   4. If the inbox is empty, wait until the earliest scheduled time or a post. With
//      nothing scheduled, wait for a post alone.
//
// ---------------------------------------------------------------------------
// The wake time
//
// The three scheduled times are the Transport Client's reconnection, the Token
// Manager's refresh (including the 30-second retry after a refresh transport failure),
// and the sign-in deadline this loop keeps itself. The refresh is read as a time point
// through `scheduled_refresh_time`, and the deadline is one. The reconnection is read
// through `time_until_reconnection`, which rounds down to whole milliseconds, so one
// less than a millisecond away reads as zero, the same as one that is due. It is waited
// for not at all, so a due reconnection is never delayed, at the cost of at most a
// millisecond of passes that find it not yet due.
//
// ---------------------------------------------------------------------------
// The two sign-in rules this loop enforces
//
// **Begin sign-in is gated again here** (requirements 17.10, 28.5). The main thread
// already discards a `panel:sign_in` outside `signedOut` and `failed`, but its view of
// the state can be a tick behind. So this loop refuses a begin sign-in, with one log
// line, while any setting problem is reported or the Token Manager is not `signed_out`
// or `failed`. Otherwise it calls `begin_sign_in` and, on success, sets the sign-in
// deadline to its clock reading at that moment plus 10 minutes: the moment
// `present_authorization_page` returned success, not when the tick navigated or the page
// finished loading, so a slow page cannot extend it (requirement 17.11).
//
// **No connection without a usable token** (requirement 29.8). The only `connect` this
// loop makes is after a sign-in completes with tokens and the socket is not connected,
// and it checks `has_usable_access_token` first. A sign-in ends the Transport Client's
// "sign in again" hold, which `connect` refuses by design, so after a sign-in that hold
// is left through `reconnect_at_producer_request`: signing in is that producer action.
// A session conflict hold is not lifted by a sign-in, and `connect` refuses it.
//
// The deadline is cleared once a redirect has been handled, whatever the outcome, unless
// the Token Manager is still awaiting the redirect afterwards. That happens only for a
// URL that is not the redirect at all, which the request handler never hands off, and
// keeping the deadline then means a sign-in that is still pending can still be abandoned.
//
// ---------------------------------------------------------------------------
// Requirement 17.6: one reconnection attempt for an expired token
//
// When the server's token sweep finds the handshake token expired, it sends
// `error:authentication` with `expired_token` and then drops the socket. This loop
// passes the code to `on_disconnected` before pushing the envelope for the UI
// (requirement 29.5), and that starts the refresh and the one retry with no delay. The
// drop's own close notification arrives afterwards as a socket disconnected item, and
// must not schedule a second attempt. So once an `error:authentication` code has been
// passed on for the current connection, the next socket disconnected item is that same
// connection ending and is not passed on. The mark is cleared by a socket connected or
// handshake rejected item, because any drop of the old connection is reported before
// the next attempt can report anything: the library has one connection at a time.
//
// ---------------------------------------------------------------------------
// What is logged
//
// One line per event, through the log seam, from this thread (the extension's log is
// not safe to call from the io thread, which is why the io thread posts its log items
// here). No line carries a token, a verifier, an authorization code, a redirect URL, or
// the remembered sign-in email.
//
// ---------------------------------------------------------------------------
// The remembered sign-in email (requirement 17.16)
//
// The loop holds the email the main thread read from REAPER's ExtState at load and
// passes it to `begin_sign_in` as `login_hint`. When a sign-in completes, the ID token's
// `email` claim replaces it if it differs, and the change goes to the main thread through
// `publish_remembered_email_change`, because ExtState is REAPER's API and is called on
// the main thread only (`entry/remembered_email_persistence.h`). An explicit sign-out
// and a forget command clear it the same way. The abandoned sign-in deadline does not.
// A refused inbound envelope is logged by type, reason, and schema path only, because a
// validation message can quote the payload, and an inbound payload can carry a stream
// key.

#ifndef SESH_AI_TRANSPORT_NETWORK_WORKER_H
#define SESH_AI_TRANSPORT_NETWORK_WORKER_H

#include <auth/id_token_email_claim.h>
#include <auth/remembered_email.h>
#include <auth/token_exchange_completion_slot.h>
#include <auth/token_manager.h>
#include <entry/extension_settings.h>
#include <transport/envelope.h>
#include <transport/envelope_codec.h>
#include <transport/network_worker_inbox_items.h>
#include <transport/queue_pair.h>
#include <transport/schema_validator.h>
#include <transport/transport_client.h>
#include <ui/bridge_publishers.h>
#include <ui/sign_in_view.h>

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace sesh_ai::transport {

	// Requirement 17.11: a sign-in awaiting the redirect is abandoned 10 minutes after
	// the Token Manager asked for the navigation.
	inline constexpr std::chrono::minutes sign_in_abandonment_delay{10};

	// The envelope type whose `payload.code` the loop passes to `on_disconnected`
	// (requirement 29.5). It has no bundled payload schema, so the code is read
	// defensively.
	inline constexpr std::string_view authentication_error_envelope_type{"error:authentication"};
	inline constexpr std::string_view authentication_error_code_property{"code"};

	// How much of an outbound validation failure a log line carries. The payload is the
	// extension's own, so the failures are worth reading, and capped so one bad snapshot
	// cannot write a megabyte of log.
	inline constexpr std::size_t maximum_logged_validation_errors_length = 1024;

	inline constexpr std::string_view describe_outbound_encode_failure(OutboundEncodeFailureReason reason)
	{
		switch (reason) {
			case OutboundEncodeFailureReason::payload_schema_violation:
				return "the payload did not match its schema";
			case OutboundEncodeFailureReason::envelope_schema_violation:
				return "the envelope did not match the envelope schema";
		}

		return "it failed validation";
	}

	// The line for an outbound envelope that failed validation and was not emitted
	// (requirement 29.4). Names the type, the `requestId` it answered when it had one
	// — so a refused tool result can be matched to the call the server is still
	// waiting on — and the failure.
	inline std::string describe_outbound_envelope_not_emitted(
		const OutboundEncodeOutcome& outcome,
		std::string_view request_id = {})
	{
		std::string line{"Did not send an outbound "};

		line.append(outcome.envelope_type);
		line.append(" envelope");

		if (!request_id.empty()) {
			line.append(" (requestId ");
			line.append(request_id);
			line.append(")");
		}

		line.append(": ");
		line.append(
			outcome.failure_reason.has_value()
				? describe_outbound_encode_failure(*outcome.failure_reason)
				: std::string_view{"it failed validation"}
		);

		if (!outcome.payload_schema_path.empty()) {
			line.append(" (");
			line.append(outcome.payload_schema_path);
			line.append(")");
		}

		const std::string rendered =
			render_validation_errors(outcome.validation_errors, maximum_logged_validation_errors_length);

		if (!rendered.empty()) {
			line.append(": ");
			line.append(rendered);
		}

		line.push_back('.');

		return line;
	}

	// The line for inbound text the codec refused (requirement 29.4). Type, reason, and
	// schema path, and nothing from the payload.
	template <typename InboundEnvelopeType>
	std::string describe_inbound_envelope_text_refused(const InboundDecodeOutcome<InboundEnvelopeType>& outcome)
	{
		std::string line{"Refused an inbound "};

		line.append(outcome.envelope_type.empty() ? std::string_view{"untyped"} : std::string_view{outcome.envelope_type});
		line.append(" envelope: ");
		line.append(
			outcome.refusal_reason.has_value()
				? describe_inbound_refusal(*outcome.refusal_reason)
				: std::string_view{"it could not be decoded."}
		);

		if (!outcome.payload_schema_path.empty()) {
			line.append(" Schema: ");
			line.append(outcome.payload_schema_path);
			line.append(".");
		}

		line.append(" It was not passed to the panel.");

		return line;
	}

	inline std::string describe_begin_sign_in_refused(
		std::size_t setting_problem_count,
		auth::authentication_state token_manager_state
	)
	{
		if (setting_problem_count > 0) {
			return "Did not start a sign-in: Sesh AI is not configured ("
				+ std::to_string(setting_problem_count)
				+ (setting_problem_count == 1 ? " setting problem" : " setting problems")
				+ " reported at load).";
		}

		std::string line{"Did not start a sign-in: the Token Manager is "};

		line.append(auth::describe_authentication_state(token_manager_state));
		line.append(", and a sign-in starts only from signed_out or failed.");

		return line;
	}

	// Whether two views would show the panel the same thing.
	inline bool sign_in_views_are_equal(const ui::SignInView& left, const ui::SignInView& right)
	{
		if (left.state != right.state) {
			return false;
		}

		if (left.failure_reason.has_value() != right.failure_reason.has_value()) {
			return false;
		}

		if (left.failure_reason.has_value() && left.failure_reason->failure != right.failure_reason->failure) {
			return false;
		}

		if (left.setting_problems.size() != right.setting_problems.size()) {
			return false;
		}

		for (std::size_t index = 0; index < left.setting_problems.size(); ++index) {
			if (left.setting_problems[index].kind != right.setting_problems[index].kind
				|| left.setting_problems[index].setting_name != right.setting_problems[index].setting_name) {
				return false;
			}
		}

		return true;
	}

	using network_worker_time_point = std::chrono::steady_clock::time_point;
	using network_worker_clock_reader = std::function<network_worker_time_point()>;

	// The wait in step 4. Called only when the inbox is empty. Returns when an item is
	// posted or the deadline passes, or, with no deadline, when an item is posted.
	using network_worker_inbox_wait = std::function<void(std::optional<network_worker_time_point>)>;

	// One line per call, from the worker's thread.
	using network_worker_log_writer = std::function<void(std::string_view)>;

	// Called on the worker's thread. Must only hand the change to the main thread.
	using remembered_email_change_publisher = std::function<void(auth::RememberedEmailChange)>;

	// What the loop needs that is not a component it calls into.
	struct NetworkWorkerSettings {
		// The Extension Settings' problem list, resolved once at load. While it is
		// non-empty nothing signs in or connects (requirement 28.5).
		std::vector<entry::SettingProblem> setting_problems;

		network_worker_log_writer write_log_line;

		// Empty means `std::chrono::steady_clock::now`.
		network_worker_clock_reader read_clock;

		// Empty means the inbox's own `wait_for_item`.
		network_worker_inbox_wait wait_for_inbox;

		// The remembered sign-in email the main thread read from REAPER's ExtState at
		// load, already validated (requirement 17.16). Empty when none is remembered.
		std::optional<std::string> remembered_email;

		// Writes a change into the Remembered Email slot for the main thread to apply to
		// ExtState (`entry/remembered_email_persistence.h`). The loop never touches
		// ExtState itself. Empty means changes are kept in memory only.
		remembered_email_change_publisher publish_remembered_email_change;
	};

	template <
		typename InboxType,
		typename TransportClientType,
		typename TokenManagerType,
		typename EnvelopeCodecType,
		typename InboundQueueType,
		typename SignInSlotType,
		typename CompletionSlotType>
	class NetworkWorkerLoop {
	public:
		using time_point = network_worker_time_point;
		using InboundEnvelopeType = typename InboundQueueType::ItemType;

		NetworkWorkerLoop(
			InboxType& inbox,
			TransportClientType& transport_client,
			TokenManagerType& token_manager,
			EnvelopeCodecType& envelope_codec,
			InboundQueueType& inbound_queue,
			SignInSlotType& sign_in_slot,
			CompletionSlotType& completion_slot,
			NetworkWorkerSettings settings
		)
			: inbox_{inbox},
			transport_client_{transport_client},
			token_manager_{token_manager},
			envelope_codec_{envelope_codec},
			inbound_queue_{inbound_queue},
			sign_in_slot_{sign_in_slot},
			completion_slot_{completion_slot},
			setting_problems_{std::move(settings.setting_problems)},
			write_log_line_{std::move(settings.write_log_line)},
			read_clock_{
				settings.read_clock
					? std::move(settings.read_clock)
					: network_worker_clock_reader{[] { return std::chrono::steady_clock::now(); }}
			},
			wait_for_inbox_{std::move(settings.wait_for_inbox)},
			remembered_email_{
				settings.remembered_email.has_value()
					? auth::validated_remembered_email(*settings.remembered_email)
					: std::nullopt
			},
			publish_remembered_email_change_{std::move(settings.publish_remembered_email_change)}
		{
			if (!wait_for_inbox_) {
				wait_for_inbox_ = [this](std::optional<time_point> deadline) { inbox_.wait_for_item(deadline); };
			}
		}

		// The loop holds references to every component and a lambda that captures this.
		NetworkWorkerLoop(const NetworkWorkerLoop&) = delete;
		NetworkWorkerLoop& operator=(const NetworkWorkerLoop&) = delete;
		NetworkWorkerLoop(NetworkWorkerLoop&&) = delete;
		NetworkWorkerLoop& operator=(NetworkWorkerLoop&&) = delete;

		// What the thread runs. Returns once the shut down item has been handled.
		void run()
		{
			while (run_one_pass()) {
			}
		}

		// One pass, in the order the file comment gives. False once the shut down item
		// has been handled, and on every call after it, which then does nothing.
		bool run_one_pass()
		{
			if (has_shut_down_) {
				return false;
			}

			act_on_past_scheduled_times();

			std::optional<typename InboxType::ItemType> item = inbox_.try_take();

			if (item.has_value()) {
				++handled_item_count_;
				handle(std::move(*item));
			}

			write_connection_lines();

			publish_sign_in_view_if_changed();

			if (has_shut_down_) {
				return false;
			}

			if (inbox_.size() == 0) {
				wait_for_inbox_(next_wake_time());
			}

			return true;
		}

		// The earliest of the three scheduled times, or empty when none is scheduled.
		// A time at or before the clock's reading means "do not wait".
		std::optional<time_point> next_wake_time() const
		{
			const time_point now = read_clock_();
			std::optional<time_point> earliest;

			const auto consider = [&earliest](time_point candidate) {
				if (!earliest.has_value() || candidate < *earliest) {
					earliest = candidate;
				}
			};

			const std::optional<std::chrono::milliseconds> until_reconnection =
				transport_client_.time_until_reconnection();

			if (until_reconnection.has_value()) {
				consider(now + *until_reconnection);
			}

			const std::optional<time_point> refresh_time = token_manager_.scheduled_refresh_time();

			if (refresh_time.has_value()) {
				consider(*refresh_time);
			}

			if (sign_in_deadline_.has_value()) {
				consider(*sign_in_deadline_);
			}

			return earliest;
		}

		// The abandonment deadline of the sign-in awaiting the redirect, if there is one.
		std::optional<time_point> sign_in_deadline() const { return sign_in_deadline_; }

		bool has_shut_down() const { return has_shut_down_; }

		// Items taken from the inbox and handled, including the shut down item.
		std::size_t handled_item_count() const { return handled_item_count_; }

		const std::vector<entry::SettingProblem>& setting_problems() const { return setting_problems_; }

	private:
		// ---------------------------------------------------------------
		// Step 1
		// ---------------------------------------------------------------

		void act_on_past_scheduled_times()
		{
			transport_client_.reconnect_if_due();

			const std::optional<auth::operation_outcome> refreshed = token_manager_.refresh_if_due();

			if (refreshed.has_value() && refreshed->succeeded && transport_client_.is_holding_for_sign_in()) {
				// The retries outlasted the access token, a reconnection found no usable
				// token and held for a sign-in, and the refresh token has now produced one.
				// The session was never lost, so the connection comes back without one.
				connect_after_sign_in();
			}

			if (refreshed.has_value() && !refreshed->succeeded) {
				write_log(ui::describe_sign_in_failure_for_log(*refreshed));

				if (token_manager_.state() == auth::authentication_state::failed) {
					last_failure_ = ui::sign_in_failure_for(*refreshed);
				}
			}

			if (sign_in_deadline_.has_value() && read_clock_() >= *sign_in_deadline_) {
				sign_in_deadline_.reset();

				if (token_manager_.state() == auth::authentication_state::awaiting_redirect) {
					// Discards the verifier and nonce, and dismisses the login page, so the
					// panel returns to the application with the sign-in button.
					token_manager_.sign_out();
					last_failure_.reset();

					write_log("Abandoned the sign-in: no redirect arrived within 10 minutes of opening the sign-in page.");
				}
			}
		}

		// ---------------------------------------------------------------
		// Step 2
		// ---------------------------------------------------------------

		void handle(typename InboxType::ItemType&& item)
		{
			std::visit(
				[this](auto&& alternative) {
					this->handle_item(std::forward<decltype(alternative)>(alternative));
				},
				std::move(item)
			);
		}

		void handle_item(SocketConnectedItem&&)
		{
			disconnect_already_passed_on_ = false;
			transport_client_.on_connected();
		}

		void handle_item(SocketDisconnectedItem&&)
		{
			if (disconnect_already_passed_on_) {
				// The connection whose `error:authentication` was already passed to
				// `on_disconnected` has ended. See requirement 17.6 in the file comment.
				disconnect_already_passed_on_ = false;

				return;
			}

			transport_client_.on_disconnected();
		}

		void handle_item(HandshakeRejectedItem&& item)
		{
			disconnect_already_passed_on_ = false;
			server_code_for_connection_line_ = item.server_rejection_code;
			transport_client_.on_handshake_rejected(item.server_rejection_code);
		}

		void handle_item(InboundEnvelopeTextItem&& item)
		{
			InboundDecodeOutcome<InboundEnvelopeType> decoded =
				envelope_codec_.template decode_inbound<InboundEnvelopeType>(item.envelope_text);

			if (!decoded.accepted || !decoded.envelope.has_value()) {
				write_log(describe_inbound_envelope_text_refused(decoded));

				// Requirement 4.3: refused, and answered with an error. The answer goes
				// out the same way as any outbound envelope, so it is validated and is
				// dropped if the socket has gone.
				if (decoded.refusal_reason.has_value()) {
					send_outbound(build_validation_error_envelope<OutboundEnvelope>(
						*decoded.refusal_reason,
						decoded.envelope_type,
						decoded.request_id,
						decoded.validation_errors
					));
				}

				return;
			}

			if (decoded.envelope->type == authentication_error_envelope_type) {
				// Requirement 29.5: before the push, so the main thread never needs to
				// call into the Transport Client.
				const std::string code = read_authentication_error_code(decoded.envelope->payload);

				disconnect_already_passed_on_ = true;
				server_code_for_connection_line_ = code;
				transport_client_.on_disconnected(code);
			}

			inbound_queue_.push(std::move(*decoded.envelope));
		}

		void handle_item(OutboundEnvelopeItem&& item)
		{
			send_outbound(item.envelope);
		}

		void handle_item(BeginSignInItem&&)
		{
			const auth::authentication_state state = token_manager_.state();

			if (!setting_problems_.empty()
				|| (state != auth::authentication_state::signed_out && state != auth::authentication_state::failed)) {
				write_log(describe_begin_sign_in_refused(setting_problems_.size(), state));

				return;
			}

			// The remembered email prefills the login page's username field. It narrows no
			// sign-in method (requirement 17.3; see `build_authorization_url`).
			const auth::operation_outcome started = token_manager_.begin_sign_in(
				remembered_email_.has_value() ? std::string_view{*remembered_email_} : std::string_view{}
			);

			if (!started.succeeded) {
				sign_in_deadline_.reset();
				last_failure_ = ui::sign_in_failure_for(started);
				write_log(ui::describe_sign_in_failure_for_log(started));

				return;
			}

			// The moment `present_authorization_page` returned success.
			sign_in_deadline_ = read_clock_() + sign_in_abandonment_delay;
			last_failure_.reset();

			write_log("Started a sign-in: the sign-in page was requested.");
		}

		void handle_item(SignOutItem&&)
		{
			token_manager_.sign_out();
			sign_in_deadline_.reset();
			last_failure_.reset();

			write_log("Signed out.");

			// An explicit sign-out is the producer leaving, so the next person at this
			// REAPER is not shown their email (requirement 17.16).
			forget_remembered_email();
		}

		void handle_item(ForgetRememberedEmailItem&&)
		{
			forget_remembered_email();
		}

		void handle_item(RedirectObservedItem&& item)
		{
			const auth::authentication_state state_before = token_manager_.state();

			const auth::operation_outcome completed = token_manager_.complete_sign_in(item.redirect_url.reveal());

			// Zeroised now rather than when the item goes out of scope.
			item.redirect_url.clear();

			if (token_manager_.state() != auth::authentication_state::awaiting_redirect) {
				sign_in_deadline_.reset();
			}

			if (completed.succeeded) {
				last_failure_.reset();
				write_log("Signed in.");
				remember_signed_in_email();
				connect_after_sign_in();

				return;
			}

			write_log(ui::describe_sign_in_failure_for_log(completed));

			if (state_before != auth::authentication_state::awaiting_redirect) {
				// Requirement 17.15: no sign-in was pending, so nothing was exchanged and
				// the state is unchanged. The panel still returns to the application, in
				// case the link that produced the redirect navigated it away.
				sign_in_slot_.write_return_to_application();

				return;
			}

			if (token_manager_.state() == auth::authentication_state::failed) {
				last_failure_ = ui::sign_in_failure_for(completed);
			}
		}

		void handle_item(TokenExchangeCompletionItem&& item)
		{
			// The exchange it completes may already be complete, in which case the slot
			// discards it and zeroises its tokens (requirement 29.9).
			const bool accepted =
				completion_slot_.complete_with_response(item.exchange_identifier, std::move(item.response));

			if (!accepted) {
				write_log("Discarded a token exchange completion that arrived after its exchange had completed.");
			}
		}

		void handle_item(CertificateRefusedItem&& item)
		{
			write_log(item.log_line);
		}

		void handle_item(OutboundEnvelopeDroppedItem&& item)
		{
			write_log(describe_outbound_envelope_dropped(item.envelope_type, item.conversion_refusal));
		}

		void handle_item(InboundEnvelopeRefusedItem&& item)
		{
			write_log(describe_inbound_envelope_refused(item.conversion_refusal));
		}

		void handle_item(ShutDownItem&&)
		{
			// Before the socket closes, so an exchange still waiting on CEF completes as a
			// transport failure and every later one completes at once.
			completion_slot_.cancel_for_teardown();
			transport_client_.shut_down();
			sign_in_deadline_.reset();
			has_shut_down_ = true;
		}

		// ---------------------------------------------------------------
		// Shared by the handlers
		// ---------------------------------------------------------------

		// Requirements 29.4 and 29.6. Encoded and validated first; an invalid envelope
		// is not emitted. A valid one is dropped, with one line, while not connected.
		void send_outbound(const OutboundEnvelope& envelope)
		{
			OutboundEncodeOutcome encoded = envelope_codec_.encode_outbound(envelope);

			if (!encoded.accepted) {
				write_log(describe_outbound_envelope_not_emitted(encoded, envelope.request_id));

				return;
			}

			const envelope_send_outcome sent =
				transport_client_.send_envelope(encoded.envelope_type, std::move(encoded.message_text));

			if (sent == envelope_send_outcome::dropped_while_not_connected) {
				write_log(describe_outbound_envelope_dropped(encoded.envelope_type, std::nullopt));
			}
		}

		// Requirement 17.16. The ID token's `email` claim, read without verifying the
		// token (`auth/id_token_email_claim.h` says why that is safe here), replaces the
		// remembered email when it differs. A token without a usable claim changes
		// nothing. The line never names the email.
		void remember_signed_in_email()
		{
			const std::optional<auth::secret_string> id_token = token_manager_.usable_id_token();

			if (!id_token.has_value()) {
				return;
			}

			std::optional<std::string> email = auth::email_claim_from_id_token(*id_token);

			if (!email.has_value() || (remembered_email_.has_value() && *remembered_email_ == *email)) {
				return;
			}

			remembered_email_ = *email;

			if (publish_remembered_email_change_) {
				publish_remembered_email_change_(auth::RememberedEmailChange::remember(std::move(*email)));
			}

			write_log("Remembered the sign-in email for the next sign-in.");
		}

		// Requirement 17.16. Published whether or not one was held in memory, because the
		// main thread's delete is idempotent and this way nothing stored can outlive a
		// forget.
		void forget_remembered_email()
		{
			remembered_email_.reset();

			if (publish_remembered_email_change_) {
				publish_remembered_email_change_(auth::RememberedEmailChange::forget());
			}

			write_log("Forgot the remembered sign-in email.");
		}

		// Requirement 29.8. See the file comment on the sign-in hold.
		void connect_after_sign_in()
		{
			if (!setting_problems_.empty() || !token_manager_.has_usable_access_token()) {
				return;
			}

			if (transport_client_.state() == connection_state::connected) {
				return;
			}

			if (transport_client_.is_holding_for_sign_in()) {
				transport_client_.reconnect_at_producer_request();

				return;
			}

			transport_client_.connect();
		}

		template <typename PayloadType>
		static std::string read_authentication_error_code(const PayloadType& payload)
		{
			const std::string property{authentication_error_code_property};

			if (!payload.is_object() || !payload.contains(property)) {
				return {};
			}

			const PayloadType& code = payload.at(property);

			if (!code.is_string()) {
				return {};
			}

			return code.template get<std::string>();
		}

		// ---------------------------------------------------------------
		// Step 3
		// ---------------------------------------------------------------

		void publish_sign_in_view_if_changed()
		{
			ui::SignInView view = ui::build_sign_in_view(token_manager_.state(), last_failure_, setting_problems_);

			if (last_published_view_.has_value() && sign_in_views_are_equal(*last_published_view_, view)) {
				return;
			}

			last_published_view_ = view;
			sign_in_slot_.write_view(std::move(view));
		}

		// ---------------------------------------------------------------
		// Connection lines
		// ---------------------------------------------------------------

		// One line when the socket connects, when it stops being connected, when a
		// reconnection is scheduled, and when reconnecting stops to wait for the
		// producer. Compared with what the last pass left, so each change is written
		// once. Each line names the server's host, the Transport Client's classification
		// of the failure, and the server's error code when it sent one. No line names a
		// token: the client holds none outside a handshake, and the code is written only
		// when it has the shape of one of the server's codes.
		void write_connection_lines()
		{
			const connection_status& status = transport_client_.status();
			const std::string& host = transport_client_.endpoint().host();

			if (status.state == connection_state::connected && logged_connection_state_ != connection_state::connected) {
				write_log("Connected to the server at " + host + ".");
			}

			if (status.state != connection_state::connected && logged_connection_state_ == connection_state::connected) {
				write_log("Disconnected from the server at " + host + describe_connection_failure(status) + ".");
			}

			const std::optional<std::chrono::milliseconds> until_reconnection =
				transport_client_.time_until_reconnection();

			if (until_reconnection.has_value()) {
				if (!logged_reconnection_attempt_.has_value()
					|| *logged_reconnection_attempt_ != status.consecutive_failed_attempts) {
					write_log(
						"Scheduled a reconnection to the server at " + host + " in "
						+ std::to_string(status.reconnection_delay.count()) + " ms (consecutive failed attempts: "
						+ std::to_string(status.consecutive_failed_attempts) + ")"
						+ describe_connection_failure(status) + "."
					);
				}

				logged_reconnection_attempt_ = status.consecutive_failed_attempts;
			} else {
				logged_reconnection_attempt_.reset();
			}

			if (status.required_producer_action != producer_action::none
				&& status.required_producer_action != logged_producer_action_) {
				write_log(
					"Stopped reconnecting to the server at " + host + describe_connection_failure(status)
					+ ". Waiting for the producer: "
					+ std::string{describe_producer_action(status.required_producer_action)} + "."
				);
			}

			logged_connection_state_ = status.state;
			logged_producer_action_ = status.required_producer_action;
			server_code_for_connection_line_.clear();
		}

		// `: <classification>`, then ` (server code <code>)` when the server sent one this
		// pass, or `: the extension is shutting down`. Empty when there is nothing to say.
		std::string describe_connection_failure(const connection_status& status) const
		{
			if (transport_client_.has_shut_down()) {
				return ": the extension is shutting down";
			}

			std::string description;

			if (status.last_rejection.has_value()) {
				description.append(": ");
				description.append(describe_handshake_rejection(*status.last_rejection));
			}

			if (is_loggable_server_code(server_code_for_connection_line_)) {
				description.append(" (server code ");
				description.append(server_code_for_connection_line_);
				description.append(")");
			}

			return description;
		}

		// The server's codes are short snake_case words (`expired_token`,
		// `duplicate_client_type`). Anything else is not written, so the line cannot
		// carry whatever a misbehaving server put in the field.
		static bool is_loggable_server_code(std::string_view code)
		{
			constexpr std::size_t longest_loggable_code = 64;

			if (code.empty() || code.size() > longest_loggable_code) {
				return false;
			}

			for (const char character : code) {
				const bool lower_case_letter = character >= 'a' && character <= 'z';
				const bool digit = character >= '0' && character <= '9';

				if (!lower_case_letter && !digit && character != '_') {
					return false;
				}
			}

			return true;
		}

		void write_log(std::string_view line)
		{
			if (write_log_line_) {
				write_log_line_(line);
			}
		}

		InboxType& inbox_;
		TransportClientType& transport_client_;
		TokenManagerType& token_manager_;
		EnvelopeCodecType& envelope_codec_;
		InboundQueueType& inbound_queue_;
		SignInSlotType& sign_in_slot_;
		CompletionSlotType& completion_slot_;

		const std::vector<entry::SettingProblem> setting_problems_;
		network_worker_log_writer write_log_line_;
		network_worker_clock_reader read_clock_;
		network_worker_inbox_wait wait_for_inbox_;

		// Requirement 17.16. The `login_hint` for the next sign-in. Personal data, never
		// logged and never in a view.
		std::optional<std::string> remembered_email_;
		remembered_email_change_publisher publish_remembered_email_change_;

		std::optional<time_point> sign_in_deadline_;

		// What put the Token Manager in `failed`, for the view's reason.
		std::optional<auth::sign_in_failure> last_failure_;

		std::optional<ui::SignInView> last_published_view_;

		bool disconnect_already_passed_on_ = false;

		// What `write_connection_lines` last saw, so it writes each change once.
		connection_state logged_connection_state_ = connection_state::disconnected;
		producer_action logged_producer_action_ = producer_action::none;

		// The failed-attempt count of the reconnection last written as scheduled, while
		// one is still scheduled.
		std::optional<std::size_t> logged_reconnection_attempt_;

		// The server's error code from this pass's `error:authentication` or handshake
		// rejection, for the connection lines. Cleared at the end of each pass.
		std::string server_code_for_connection_line_;
		bool has_shut_down_ = false;
		std::size_t handled_item_count_ = 0;
	};

	// The loop over the production components (tasks 41.4 and 45.2).
	using ProductionNetworkWorkerLoop = NetworkWorkerLoop<
		NetworkWorkerInbox,
		TransportClient,
		auth::TokenManager,
		EnvelopeCodec<nlohmann::json>,
		ConcurrentQueue<InboundEnvelope>,
		ui::SignInSlot,
		auth::TokenExchangeCompletionSlot>;

}

#endif
