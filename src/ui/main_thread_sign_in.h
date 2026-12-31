// Sign-in on the main thread (task 44.1, requirements 17.10, 28.5, 30.1, 30.5, 30.7;
// design "Main-Thread Dispatcher" and "UI Host").
//
// The Network Worker owns the Token Manager, and the main thread owns the panel's
// browser. They meet in two places. The Sign-in slot (`ui/bridge_publishers.h`) carries
// the latest view state and the latest pending navigation from the worker to the tick.
// The Network Worker inbox carries "begin sign-in" and "redirect observed" the other way.
// This object is the main thread's end of both:
//
//   - In the publish step, beside the connection status slot, it takes the pending
//     navigation and performs it through `UiHost::navigate_to_sign_in` or
//     `UiHost::return_to_application`, and it takes the view state and sends it as
//     `view:sign_in_state`, validated against `sign-in-state.schema.json` first.
//   - It sends `view:sign_in_state` again when the application page has finished
//     loading since the last publish step, even if the state has not changed, so a page
//     that reloaded after the login page is not left without a state (requirement 30.5).
//   - It gates `panel:sign_in` (requirements 30.1, 30.7).
//   - It posts the one automatic sign-in of a launch (requirement 17.10).
//   - It posts intercepted redirects to the worker as "redirect observed".
//
// ---------------------------------------------------------------------------
// The current sign-in state
//
// The latest view this object has taken from the Sign-in slot. Before the worker has
// written one it is the view a launch starts in: `signedOut`, or `notConfigured` when a
// setting problem was reported at load, which is what the worker's first write will say
// too (requirement 17.7). It can be one tick behind the worker's, so the worker checks
// again before it calls `begin_sign_in` (task 41.3). The two checks together mean that a
// double click, or a click that races the automatic sign-in, starts one sign-in.
//
// The gate does not change the current state when it posts. Two valid clicks taken in
// one tick post two commands, and the worker refuses the second because the first moved
// the Token Manager out of `signed_out`. Property 40 states it that way.
//
// ---------------------------------------------------------------------------
// The automatic sign-in
//
// Posted on the first publish step that finds the panel's browser exists, if the current
// state is `signedOut` and no setting problem was reported. That publish step is the
// first one after `OnAfterCreated`, because the presence observer asks for a publish.
// The flag is set on that first step whatever it decides, so a later re-creation of the
// browser (closing and reopening the dock) never posts a second one, and a launch with a
// setting problem posts none for the rest of the session (requirement 28.5).
//
// It waits for the browser rather than being posted when the browser is requested,
// because `CreateBrowser` is asynchronous. A begin sign-in that reached the worker before
// `OnAfterCreated` would find `PanelBrowserPresence` false, the Login Page Presenter would
// refuse, and the launch would start in `failed` with no automatic retry.
//
// ---------------------------------------------------------------------------
// No JSON library and no inbox type here
//
// The two posts are callables. The inbox's item type includes `transport/envelope.h`,
// which needs nlohmann, and this header is compiled by the Catch2 suite on machines
// without it, through `entry/extension_composition.h`. The composition root binds them to
// `inbox.post(BeginSignInItem{})` and `inbox.post(RedirectObservedItem{...})`.
//
// The validator takes text, `PayloadSchemaValidator<std::string>`, for the reason
// `validated_bridge_message_for` gives. One validator answers for both schemas,
// `bridge-messages/sign-in-state.schema.json` and `bridge-messages/panel-sign-in.schema.json`.
//
// Main thread only, apart from `observe_panel_browser_presence`, which CEF calls on its
// UI thread (a separate thread on Windows).
#ifndef SESH_AI_UI_MAIN_THREAD_SIGN_IN_H
#define SESH_AI_UI_MAIN_THREAD_SIGN_IN_H

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <auth/secret_string.h>
#include <auth/token_manager.h>
#include <entry/extension_settings.h>
#include <transport/schema_validator.h>
#include <ui/bridge_publishers.h>
#include <ui/bridge_serialisation.h>
#include <ui/browser_diagnostics.h>
#include <ui/login_page_presenter.h>
#include <ui/sign_in_view.h>
#include <ui/ui_host.h>

namespace sesh_ai::ui {

	// ---------------------------------------------------------------------------
	// The seams
	// ---------------------------------------------------------------------------

	// Where `panel:sign_in` goes instead of the bridge parser.
	//
	// `BridgeMessageDispatcherSink` routes every `panel:` name here before it reads the
	// payload as a protocol message, because `read_inbound_bridge_message` would read it
	// as a prompt and refuse it for lacking `promptText`. True when a begin sign-in was
	// posted.
	class PanelSignInReceiver {
	public:
		virtual ~PanelSignInReceiver() = default;

		virtual bool accept_panel_sign_in(std::string_view serialized_json) = 0;
	};

	// Posts "begin sign-in" to the Network Worker inbox.
	using BeginSignInPoster = std::function<void()>;

	// Posts "redirect observed" to the Network Worker inbox. The URL carries the
	// authorization code, so it stays a secret all the way into the item.
	using RedirectObservedPoster = std::function<void(auth::secret_string redirect_url)>;

	inline constexpr std::string_view panel_sign_in_schema_path{"bridge-messages/panel-sign-in.schema.json"};

	static_assert(
		bridge_message_schema_path_for(panel_sign_in_bridge_message_name) == panel_sign_in_schema_path,
		"the gate validates against the schema ui_host.h declares for panel:sign_in"
	);

	// What the composition root supplies. Every member may be empty, and each empty one
	// fails safe: no validator means nothing is sent and every `panel:sign_in` is
	// discarded, and no poster means nothing reaches the worker.
	struct MainThreadSignInDependencies {
		// Must outlive this object. Answers for both bridge schemas.
		transport::PayloadSchemaValidator<std::string>* bridge_payload_validator = nullptr;

		BeginSignInPoster post_begin_sign_in;
		RedirectObservedPoster post_redirect_observed;

		// Lines about something that did not work.
		BridgeLogLineWriter write_log_line;

		// Routine lines: the panel was shown the sign-in page, or returned to the
		// application. Empty means they go to `write_log_line`.
		BridgeLogLineWriter write_information_line;

		// The Extension Settings' problem list, resolved once at load.
		std::vector<entry::SettingProblem> setting_problems;
	};

	// ---------------------------------------------------------------------------
	// What the gate decided
	// ---------------------------------------------------------------------------

	enum class PanelSignInDisposition {
		begin_sign_in_posted,

		// The payload failed `panel-sign-in.schema.json`, or there was no validator to
		// check it with.
		discarded_failed_validation,

		// Valid, but the current state is not `signedOut` or `failed`.
		discarded_for_state,

		// Valid and allowed, but nothing is connected to the worker's inbox.
		discarded_no_network_worker,
	};

	struct PanelSignInOutcome {
		PanelSignInDisposition disposition = PanelSignInDisposition::discarded_failed_validation;

		// The current state when the message arrived. The gate never changes it.
		SignInViewState state_at_arrival = SignInViewState::signed_out;

		// Empty when a begin sign-in was posted. Otherwise the one line written.
		std::string log_line;

		bool posted() const { return disposition == PanelSignInDisposition::begin_sign_in_posted; }
	};

	inline bool sign_in_can_start_from(SignInViewState state)
	{
		return state == SignInViewState::signed_out || state == SignInViewState::failed;
	}

	inline std::string describe_panel_sign_in_discarded_for_state(SignInViewState state)
	{
		std::string line{"Discarded panel:sign_in: the sign-in state is "};

		line.append(to_schema_string(state));
		line.append(", and a sign-in starts only from signedOut or failed.");

		return line;
	}

	inline std::string describe_panel_sign_in_failed_validation(const transport::SchemaValidationOutcome& outcome)
	{
		std::string line{"Discarded panel:sign_in: the payload failed "};

		line.append(panel_sign_in_schema_path);

		if (outcome.errors.empty()) {
			line.append(" (the validator does not hold that schema)");
		} else {
			line.append(": ");
			line.append(transport::render_validation_errors(
				outcome.errors,
				maximum_refused_bridge_payload_errors_length
			));
		}

		line.append(".");

		return line;
	}

	// ---------------------------------------------------------------------------
	// What one publish step did
	// ---------------------------------------------------------------------------

	struct SignInPublicationReport {
		// A navigation was taken from the slot, and whether the UI Host performed it.
		bool navigation_taken = false;
		bool navigation_performed = false;

		// A view was taken from the slot.
		bool view_taken = false;

		// The application page had loaded since the last publish step.
		bool application_page_reloaded = false;

		bool sign_in_state_published = false;

		// The view failed `sign-in-state.schema.json`, or there was no validator.
		bool sign_in_state_refused_by_schema = false;

		// The UI Host refused the publish. The send stays pending for the next step.
		BridgeRefusalReason publish_refusal = BridgeRefusalReason::none;

		bool automatic_sign_in_posted = false;
	};

	// ---------------------------------------------------------------------------
	// The main thread's end
	// ---------------------------------------------------------------------------

	class MainThreadSignIn final : public PanelSignInReceiver {
	public:
		// All three references must outlive this object. The extension's object graph
		// owns all four.
		MainThreadSignIn(
			SignInSlot& sign_in_slot,
			UiHost& ui_host,
			PanelBrowserPresence& panel_browser_presence,
			MainThreadSignInDependencies dependencies,
			UiStatePublicationRequest request_ui_state_publication = {})
			: sign_in_slot_{sign_in_slot},
			ui_host_{ui_host},
			panel_browser_presence_{panel_browser_presence},
			validator_{dependencies.bridge_payload_validator},
			post_begin_sign_in_{std::move(dependencies.post_begin_sign_in)},
			post_redirect_observed_{std::move(dependencies.post_redirect_observed)},
			write_log_line_{std::move(dependencies.write_log_line)},
			write_information_line_{std::move(dependencies.write_information_line)},
			setting_problem_reported_{!dependencies.setting_problems.empty()},
			current_view_{build_sign_in_view(
				auth::authentication_state::signed_out,
				std::nullopt,
				dependencies.setting_problems
			)},
			request_ui_state_publication_{std::move(request_ui_state_publication)}
		{
		}

		MainThreadSignIn(const MainThreadSignIn&) = delete;
		MainThreadSignIn& operator=(const MainThreadSignIn&) = delete;
		MainThreadSignIn(MainThreadSignIn&&) = delete;
		MainThreadSignIn& operator=(MainThreadSignIn&&) = delete;

		// CEF's UI thread, from `OnAfterCreated` and `OnBeforeClose`, through
		// `CefPanelBrowserHost::set_browser_presence_observer`. An atomic store and the
		// dispatcher's atomic request, so it is safe from any thread. The request is what
		// makes the next tick run the publish step that posts the automatic sign-in.
		void observe_panel_browser_presence(bool browser_exists)
		{
			if (browser_exists) {
				panel_browser_presence_.mark_browser_created();
			} else {
				panel_browser_presence_.mark_browser_closed();
			}

			request_publication();
		}

		// Main thread, when `CefPanelBrowserHost::take_application_page_loaded` returned
		// true. The next publish step sends the current state again.
		void note_application_page_loaded()
		{
			application_page_loaded_ = true;

			request_publication();
		}

		// Main thread, from `CefPanelBrowserHost::pump_message_loop`. Never logged.
		void post_intercepted_redirect(auth::secret_string redirect_url)
		{
			if (!post_redirect_observed_) {
				redirect_url.clear();
				write_log("Dropped an intercepted sign-in redirect: nothing is connected to the Network Worker.");

				return;
			}

			post_redirect_observed_(std::move(redirect_url));
			++posted_redirect_count_;
		}

		// Main thread, from `UiHost::receive_from_javascript` through the dispatcher sink.
		bool accept_panel_sign_in(std::string_view serialized_json) override
		{
			PanelSignInOutcome outcome = gate_panel_sign_in(serialized_json);
			const bool posted = outcome.posted();

			if (!posted) {
				++discarded_panel_sign_in_count_;
				write_log(outcome.log_line);
			}

			last_panel_sign_in_outcome_ = std::move(outcome);

			return posted;
		}

		// Main thread, in the publish step, beside the connection status slot.
		SignInPublicationReport publish()
		{
			SignInPublicationReport report;

			perform_pending_navigation(report);
			take_pending_view(report);

			if (application_page_loaded_) {
				application_page_loaded_ = false;
				report.application_page_reloaded = true;
				view_send_pending_ = true;
			}

			if (view_send_pending_) {
				send_current_view(report);
			}

			consider_automatic_sign_in(report);

			return report;
		}

		SignInViewState current_state() const { return current_view_.state; }
		const SignInView& current_view() const { return current_view_; }

		bool automatic_sign_in_considered() const { return automatic_sign_in_considered_; }

		std::size_t posted_begin_sign_in_count() const { return posted_begin_sign_in_count_; }
		std::size_t posted_redirect_count() const { return posted_redirect_count_; }
		std::size_t discarded_panel_sign_in_count() const { return discarded_panel_sign_in_count_; }
		std::size_t published_sign_in_state_count() const { return published_sign_in_state_count_; }

		const std::optional<PanelSignInOutcome>& last_panel_sign_in_outcome() const
		{
			return last_panel_sign_in_outcome_;
		}

	private:
		PanelSignInOutcome gate_panel_sign_in(std::string_view serialized_json)
		{
			PanelSignInOutcome outcome;
			outcome.state_at_arrival = current_view_.state;

			if (validator_ == nullptr) {
				outcome.disposition = PanelSignInDisposition::discarded_failed_validation;
				outcome.log_line = std::string{"Discarded panel:sign_in: no validator holds "}
					+ std::string{panel_sign_in_schema_path} + ", so it could not be validated.";

				return outcome;
			}

			const transport::SchemaValidationOutcome validation =
				validator_->validate_against(panel_sign_in_schema_path, std::string{serialized_json});

			if (!validation.valid) {
				outcome.disposition = PanelSignInDisposition::discarded_failed_validation;
				outcome.log_line = describe_panel_sign_in_failed_validation(validation);

				return outcome;
			}

			if (!sign_in_can_start_from(current_view_.state)) {
				outcome.disposition = PanelSignInDisposition::discarded_for_state;
				outcome.log_line = describe_panel_sign_in_discarded_for_state(current_view_.state);

				return outcome;
			}

			if (!post_begin_sign_in_) {
				outcome.disposition = PanelSignInDisposition::discarded_no_network_worker;
				outcome.log_line = "Discarded panel:sign_in: nothing is connected to the Network Worker.";

				return outcome;
			}

			post_begin_sign_in_();
			++posted_begin_sign_in_count_;
			outcome.disposition = PanelSignInDisposition::begin_sign_in_posted;

			return outcome;
		}

		void perform_pending_navigation(SignInPublicationReport& report)
		{
			std::optional<PendingSignInNavigation> navigation = sign_in_slot_.take_pending_navigation();

			if (!navigation.has_value()) {
				return;
			}

			report.navigation_taken = true;

			if (navigation->kind == SignInNavigationKind::return_to_application) {
				const CreateBrowserOutcome returned =
					ui_host_.return_to_application(ui_host_.application_entry_point());

				report.navigation_performed = returned.created;

				// One line per navigation applied, so a panel left blank afterwards can
				// be told apart from a navigation that never happened. The application's
				// own `file://` URL carries nothing secret, but goes through
				// `url_for_log` like every other URL in the log.
				if (returned.created) {
					write_information(
						"Returned the panel to the application at "
						+ url_for_log(returned.loaded_url, UrlLogDetail::scheme_host_and_path) + "."
					);
				}

				// A dismissal with no browser is harmless and expected (see
				// `ui/login_page_presenter.h`), so only a refusal from a browser that
				// exists is worth a line.
				if (!returned.created && returned.refusal != BridgeRefusalReason::browser_not_created) {
					write_log(
						std::string{"Could not return the panel to the application: "}
						+ std::string{describe(returned.refusal)} + "."
					);
				}

				return;
			}

			// Revealed once, to build the URL the browser is given. The rejection reasons
			// name what was wrong and never quote the URL, which carries the state nonce.
			const RemoteNavigationUrlResult sign_in_url =
				build_sign_in_navigation_url(navigation->sign_in_page_url.reveal());

			navigation->sign_in_page_url.clear();

			if (!sign_in_url.valid) {
				write_log("Could not show the sign-in page: " + sign_in_url.rejection_reason + ".");

				return;
			}

			const SignInNavigationOutcome navigated = ui_host_.navigate_to_sign_in(sign_in_url.url);

			report.navigation_performed = navigated.navigated;

			// Scheme and host only: the query carries the state nonce and the PKCE
			// challenge.
			if (navigated.navigated) {
				write_information(
					"Showing the sign-in page at "
					+ url_for_log(navigated.navigated_url, UrlLogDetail::scheme_and_host) + "."
				);
			}

			if (!navigated.navigated) {
				write_log(
					std::string{"Could not show the sign-in page: "}
					+ std::string{describe(navigated.refusal)} + "."
				);
			}
		}

		void take_pending_view(SignInPublicationReport& report)
		{
			std::optional<SignInView> view = sign_in_slot_.take_pending_view();

			if (!view.has_value()) {
				return;
			}

			report.view_taken = true;
			current_view_ = std::move(*view);
			view_send_pending_ = true;
		}

		void send_current_view(SignInPublicationReport& report)
		{
			if (validator_ == nullptr) {
				// Cleared, because the same view would be refused the same way on every
				// later step. A new view or a page load sets it again.
				view_send_pending_ = false;
				report.sign_in_state_refused_by_schema = true;
				write_log(
					"not sending view:sign_in_state: no validator holds bridge-messages/sign-in-state.schema.json"
				);

				return;
			}

			const std::optional<BridgeMessage> message =
				validated_bridge_message_for(current_view_, *validator_, write_log_line_);

			if (!message.has_value()) {
				view_send_pending_ = false;
				report.sign_in_state_refused_by_schema = true;

				return;
			}

			const PublishOutcome published = ui_host_.publish_to_javascript(*message);

			if (!published.published) {
				// Kept pending. Before the browser exists this is the common case, and
				// the page load that follows the browser's creation sends it anyway.
				report.publish_refusal = published.refusal;

				return;
			}

			view_send_pending_ = false;
			report.sign_in_state_published = true;
			++published_sign_in_state_count_;
		}

		void consider_automatic_sign_in(SignInPublicationReport& report)
		{
			if (automatic_sign_in_considered_ || !panel_browser_presence_.browser_exists()) {
				return;
			}

			automatic_sign_in_considered_ = true;

			if (setting_problem_reported_ || current_view_.state != SignInViewState::signed_out) {
				return;
			}

			if (!post_begin_sign_in_) {
				write_log("Did not start the automatic sign-in: nothing is connected to the Network Worker.");

				return;
			}

			post_begin_sign_in_();
			++posted_begin_sign_in_count_;
			report.automatic_sign_in_posted = true;
		}

		void request_publication()
		{
			if (request_ui_state_publication_) {
				request_ui_state_publication_();
			}
		}

		void write_log(std::string_view line)
		{
			if (write_log_line_) {
				write_log_line_(line);
			}
		}

		void write_information(std::string_view line)
		{
			if (write_information_line_) {
				write_information_line_(line);

				return;
			}

			write_log(line);
		}

		SignInSlot& sign_in_slot_;
		UiHost& ui_host_;
		PanelBrowserPresence& panel_browser_presence_;

		transport::PayloadSchemaValidator<std::string>* validator_;
		BeginSignInPoster post_begin_sign_in_;
		RedirectObservedPoster post_redirect_observed_;
		BridgeLogLineWriter write_log_line_;
		BridgeLogLineWriter write_information_line_;
		const bool setting_problem_reported_;

		SignInView current_view_;
		UiStatePublicationRequest request_ui_state_publication_;

		bool view_send_pending_ = false;
		bool application_page_loaded_ = false;
		bool automatic_sign_in_considered_ = false;

		std::size_t posted_begin_sign_in_count_ = 0;
		std::size_t posted_redirect_count_ = 0;
		std::size_t discarded_panel_sign_in_count_ = 0;
		std::size_t published_sign_in_state_count_ = 0;

		std::optional<PanelSignInOutcome> last_panel_sign_in_outcome_;
	};

}

#endif
