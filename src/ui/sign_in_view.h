// The sign-in view model: what `view:sign_in_state` tells the panel (task 39.5,
// requirements 17.4, 17.13, 17.14, 30.1, 30.2, 30.3, design "The CEF bridge contract"
// and "Token Manager").
//
// Two inputs decide the view: the Token Manager's state, and the problem list the
// Extension Settings reported at load. The view carries one of seven states, a failure
// reason only in `failed`, and the problem list only in `notConfigured`. The serialiser
// is `serialise_sign_in_view` in `ui/bridge_serialisation.h`, beside the other view
// models.
//
// ---------------------------------------------------------------------------
// `notConfigured` wins
//
// While any setting problem is reported the state is `notConfigured`, whatever the Token
// Manager holds. Nothing can start a sign-in in that case (requirement 28.5), so the
// Token Manager is `signed_out`, and the panel lists the problems in place of the sign-in
// button (requirement 30.3). Checking the problems first means no combination of inputs
// produces a view with both a failure reason and a problem list.
//
// ---------------------------------------------------------------------------
// The failure reason comes from a fixed table
//
// `auth::operation_outcome::failure_reason` is written for the log and can carry
// Cognito's `error_description`, which has no length limit and is not ours. The view
// never reads it. It reads `operation_outcome::failure_kind`, and shows the one entry of
// `sign_in_failure_reasons` for that kind. Every entry is a constant of 1 to 200 ASCII
// characters, checked at compile time below, so requirement 30.1's length limit and
// requirement 30.2's "no credential in the failure reason" hold by construction rather
// than by inspecting strings. The full `failure_reason` goes to the log through
// `describe_sign_in_failure_for_log`.
//
// Each entry also says whether the failure can be retried, in its text and in
// `can_be_retried`. That answers the producer's question: will pressing the sign-in
// button again, with nothing else changed, plausibly work (requirement 17.14)? It is not
// `operation_outcome::retryable`, which answers whether the extension may retry by
// itself. A cancel is not retried automatically, and the producer can still sign in again
// straight away.
//
// The text is English. The setting problems carry codes the UI translates, but this
// reason reaches the panel as written. Localising it would mean sending a reason code
// and letting react-i18next supply the text, which is a change to requirement 30.1 and
// is open question 24.
#ifndef SESH_AI_UI_SIGN_IN_VIEW_H
#define SESH_AI_UI_SIGN_IN_VIEW_H

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <auth/token_manager.h>
#include <entry/extension_settings.h>

namespace sesh_ai::ui {

	// ---------------------------------------------------------------------------
	// The seven states
	// ---------------------------------------------------------------------------

	enum class SignInViewState {
		signed_out,
		awaiting_sign_in,
		exchanging_code,
		signed_in,
		refreshing,
		failed,
		not_configured,
	};

	inline constexpr std::size_t sign_in_view_state_count = 7;

	// The spelling `sign-in-state.schema.json` enumerates for `state`.
	constexpr std::string_view to_schema_string(SignInViewState state)
	{
		switch (state) {
		case SignInViewState::signed_out:
			return "signedOut";
		case SignInViewState::awaiting_sign_in:
			return "awaitingSignIn";
		case SignInViewState::exchanging_code:
			return "exchangingCode";
		case SignInViewState::signed_in:
			return "signedIn";
		case SignInViewState::refreshing:
			return "refreshing";
		case SignInViewState::failed:
			return "failed";
		case SignInViewState::not_configured:
			return "notConfigured";
		}

		return "";
	}

	// The six Token Manager states map one to one. `not_configured` has no Token Manager
	// state, because it is the Extension Settings' finding.
	constexpr SignInViewState sign_in_view_state_for(auth::authentication_state state)
	{
		switch (state) {
		case auth::authentication_state::signed_out:
			return SignInViewState::signed_out;
		case auth::authentication_state::awaiting_redirect:
			return SignInViewState::awaiting_sign_in;
		case auth::authentication_state::exchanging_code:
			return SignInViewState::exchanging_code;
		case auth::authentication_state::signed_in:
			return SignInViewState::signed_in;
		case auth::authentication_state::refreshing:
			return SignInViewState::refreshing;
		case auth::authentication_state::failed:
			return SignInViewState::failed;
		}

		return SignInViewState::signed_out;
	}

	// ---------------------------------------------------------------------------
	// The failure reason table
	// ---------------------------------------------------------------------------

	struct SignInFailureReason {
		auth::sign_in_failure failure;

		// What the panel shows. English, ASCII, 1 to 200 characters.
		std::string_view text;

		// Whether pressing the sign-in button again, with nothing else changed, may
		// succeed. See the file comment for how this differs from
		// `operation_outcome::retryable`.
		bool can_be_retried;
	};

	// The schema's `failureReason` bounds.
	inline constexpr std::size_t minimum_sign_in_failure_reason_length = 1;
	inline constexpr std::size_t maximum_sign_in_failure_reason_length = 200;

	// One entry per `auth::sign_in_failure`, in its declaration order.
	inline constexpr std::array<SignInFailureReason, auth::sign_in_failure_count> sign_in_failure_reasons{{
		{
			auth::sign_in_failure::cancelled_or_refused,
			"Sign-in was cancelled or refused. You can try signing in again.",
			true,
		},
		{
			auth::sign_in_failure::not_this_sign_in,
			"The sign-in page answered for a different sign-in, so the answer was ignored. You can try signing in again.",
			true,
		},
		{
			auth::sign_in_failure::token_endpoint_unreachable,
			"The sign-in service could not be reached. Check your network connection, then try signing in again.",
			true,
		},
		{
			auth::sign_in_failure::code_rejected,
			"The sign-in service rejected this sign-in. Trying again is unlikely to help until the Sesh AI sign-in settings are corrected.",
			false,
		},
		{
			auth::sign_in_failure::refresh_token_refused,
			"Your session ended because it could not be renewed. You can sign in again to continue.",
			true,
		},
		{
			auth::sign_in_failure::sign_in_page_could_not_be_opened,
			"The sign-in page could not be opened. You can try signing in again.",
			true,
		},
		{
			auth::sign_in_failure::secure_random_source_unavailable,
			"Sign-in could not start because the system's secure random source was unavailable. You can try signing in again.",
			true,
		},
	}};

	namespace detail {

		constexpr bool sign_in_failure_reasons_are_in_enum_order()
		{
			for (std::size_t index = 0; index < sign_in_failure_reasons.size(); ++index) {
				if (static_cast<std::size_t>(sign_in_failure_reasons[index].failure) != index) {
					return false;
				}
			}

			return true;
		}

		// ASCII, so the schema's character count and the byte count agree, and no
		// control character a JSON writer would have to escape.
		constexpr bool is_printable_ascii(std::string_view text)
		{
			for (const char character : text) {
				if (character < 0x20 || character > 0x7e) {
					return false;
				}
			}

			return true;
		}

		constexpr bool sign_in_failure_reasons_fit_the_schema()
		{
			for (const SignInFailureReason& reason : sign_in_failure_reasons) {
				if (reason.text.size() < minimum_sign_in_failure_reason_length
					|| reason.text.size() > maximum_sign_in_failure_reason_length
					|| !is_printable_ascii(reason.text)) {
					return false;
				}
			}

			return true;
		}

	}

	static_assert(
		detail::sign_in_failure_reasons_are_in_enum_order(),
		"the failure reason table is indexed by auth::sign_in_failure"
	);

	static_assert(
		detail::sign_in_failure_reasons_fit_the_schema(),
		"every failure reason must be 1 to 200 printable ASCII characters (requirement 30.1)"
	);

	constexpr const SignInFailureReason& sign_in_failure_reason_for(auth::sign_in_failure failure)
	{
		return sign_in_failure_reasons[static_cast<std::size_t>(failure)];
	}

	// The kind the panel is shown for a failed outcome. Empty for a success.
	//
	// Every failure the Token Manager produces is classified at its source. An outcome
	// built through the unclassified `operation_outcome::failure` comes from outside the
	// Token Manager, and falls back on its `retryable` flag: the network entry if it may
	// be retried, the rejected-code entry if not, the two the design's redirect table
	// names for requirement 17.14.
	inline std::optional<auth::sign_in_failure> sign_in_failure_for(const auth::operation_outcome& outcome)
	{
		if (outcome.succeeded) {
			return std::nullopt;
		}

		if (outcome.failure_kind.has_value()) {
			return outcome.failure_kind;
		}

		return outcome.retryable
			? auth::sign_in_failure::token_endpoint_unreachable
			: auth::sign_in_failure::code_rejected;
	}

	// The log line for a failed outcome: the classification, what the panel was told, and
	// the full `failure_reason`, which is for the log and nowhere else. The Token Manager
	// writes no token material into `failure_reason`, and its suite asserts that.
	inline std::string describe_sign_in_failure_for_log(const auth::operation_outcome& outcome)
	{
		const std::optional<auth::sign_in_failure> failure = sign_in_failure_for(outcome);

		if (!failure.has_value()) {
			return "sign-in operation succeeded";
		}

		std::string line = "sign-in failed: ";

		line.append(auth::describe_sign_in_failure(*failure));
		line.append(sign_in_failure_reason_for(*failure).can_be_retried ? " (can be retried)" : " (cannot be retried)");
		line.append(": ");
		line.append(outcome.failure_reason);

		return line;
	}

	// ---------------------------------------------------------------------------
	// The view
	// ---------------------------------------------------------------------------

	struct SignInView {
		SignInViewState state = SignInViewState::signed_out;

		// Present in `failed` and in no other state.
		std::optional<SignInFailureReason> failure_reason;

		// Non-empty in `not_configured` and empty in every other state. Each entry's
		// `setting_name` points at one of the six constant setting names.
		std::vector<entry::SettingProblem> setting_problems;
	};

	// The view for a Token Manager state, the failure that put it in `failed` if it is
	// there, and the settings problem list.
	//
	// `last_failure` is read only in `failed`. If it is empty there, which nothing in the
	// extension produces, the rejected-code entry is shown: it is the one entry that
	// promises nothing about a retry.
	inline SignInView build_sign_in_view(
		auth::authentication_state token_manager_state,
		std::optional<auth::sign_in_failure> last_failure,
		const std::vector<entry::SettingProblem>& setting_problems)
	{
		SignInView view;

		if (!setting_problems.empty()) {
			view.state = SignInViewState::not_configured;
			view.setting_problems = setting_problems;

			return view;
		}

		view.state = sign_in_view_state_for(token_manager_state);

		if (view.state == SignInViewState::failed) {
			view.failure_reason = sign_in_failure_reason_for(
				last_failure.value_or(auth::sign_in_failure::code_rejected)
			);
		}

		return view;
	}

	// The same, reading the state from the Token Manager. Reads `state()` and nothing
	// else, so no token, verifier, nonce, or URL the manager holds can reach the view.
	inline SignInView build_sign_in_view(
		const auth::TokenManager& token_manager,
		std::optional<auth::sign_in_failure> last_failure,
		const std::vector<entry::SettingProblem>& setting_problems)
	{
		return build_sign_in_view(token_manager.state(), last_failure, setting_problems);
	}

}

#endif
