// The Token Manager (requirement 17, design "Token Manager").
//
// Runs the Cognito authorization code flow with PKCE against the managed login page,
// holds the resulting tokens in memory for the life of the REAPER session, refreshes the
// access token ahead of expiry, and hands the access token to the Socket.IO handshake.
// Nothing it holds outlives the process, and nothing it holds is ever written anywhere.
//
// ---------------------------------------------------------------------------
// In memory only, and why that is structural rather than a convention
//
// Requirement 17.4: all tokens in memory only — no persistent storage, no platform
// keychain, no secret material on disk. Requirement 26.1: Cognito tokens and the IVS
// publish token are the only credential material the extension ever sees. This repository
// is public, so "we were careful" is not a defence anybody can check. Four things make
// the no-disk property hard to violate by accident:
//
//   - **Persistence is not an expressible operation.** Neither seam below has a `save`,
//     `load`, `store`, or `keychain` method, and neither does this class. There is no
//     function to call, so there is no call to review. Nothing in src/auth includes
//     `<fstream>`, `<filesystem>`, or `<cstdio>`, and adding a write would mean adding
//     one of them to a component whose header says why it does not have them.
//   - **Tokens cannot be handed in from outside.** The only constructor takes a
//     configuration and three seams. There is no method that accepts a token, a refresh
//     token, or a serialised session. So there is no route by which a token saved during
//     one launch could be loaded into the next — which is requirement 17.7 holding
//     because the alternative is unrepresentable, not because a code path chose not to
//     take it. A freshly constructed manager is `signed_out`, always.
//   - **Tokens cannot be logged.** They are `secret_string` (see auth/secret_string.h):
//     no `operator<<`, no implicit conversion, no Catch2 stringifier, one deliberately
//     conspicuous `reveal()`. `describe_for_log` is what a log line gets, and it reports
//     lengths and times, never characters. The suite asserts that no token text appears
//     in it or in any failure reason this class produces.
//   - **Tokens are zeroised.** `secret_string` overwrites its buffer through a volatile
//     pointer on destruction, on reassignment, and on `clear()`, so a token does not
//     survive in the process image for a crash dump to collect. `sign_out` clears
//     everything, and so does the start of a new sign-in.
//
// This class is neither copyable nor movable. One token set exists, in one place, and it
// is not duplicated into a container or a lambda capture.
//
// ---------------------------------------------------------------------------
// Fresh sign-in on every launch (requirement 17.7)
//
// Nothing carries across launches — not the refresh token, not the ID token, not a
// session cookie this component owns. That follows from the paragraph above, but it is
// also the intended producer experience rather than an accepted cost: with a passkey on
// the platform authenticator, signing in is a Touch ID tap, so a fresh sign-in each
// launch is cheaper than remembering a password would be, and it means a stolen laptop
// yields no Sesh session.
//
// ---------------------------------------------------------------------------
// Refreshing ahead of expiry (requirement 17.5), and the lead time
//
// A Cognito access token lasts 60 minutes by default, configurable from 5 minutes to 24
// hours. `refresh_lead_time` returns `min(5 minutes, lifetime / 2)`.
//
// Five minutes because the refresh has to fit inside the lead: one HTTPS round trip to
// Cognito, and room for that round trip to fail and be retried, all on whatever network a
// studio happens to have. The Network Worker wakes at `refresh_at_` to make each attempt,
// and a failed attempt moves `refresh_at_` 30 seconds on (below), so even a lead of 2
// minutes 30 seconds — a 5-minute token's — holds at least four attempts that each run to
// their 15-second timeout. Five minutes covers that with room to spare, and costs one
// extra exchange per hour against a 60-minute token — which is the trade requirement 17.5
// is asking for: the producer is mid-take and must not be interrupted.
//
// Half the lifetime as a ceiling because a 5-minute token — Cognito's floor — with a
// 5-minute lead would be due for refresh the instant it was issued, and the manager would
// spend the session exchanging tokens. Capping at half the lifetime keeps at most one
// refresh per half-life whatever the pool is configured for, and the arithmetic stays
// correct at the extreme instead of needing a special case.
//
// A refresh failure is not the same as an expiry. A network failure — or an answer of 429
// or 5xx, which is Cognito unavailable rather than Cognito refusing (see
// `is_token_endpoint_unavailable_status`) — leaves the existing token in place and the
// state `signed_in`, and sets `refresh_at_` to 30 seconds after the failed attempt
// completed (decision D9), so the Network Worker, which wakes at
// `refresh_at_`, tries again then and the producer notices nothing. Without the delay
// `refresh_at_` would stay in the past, and a failure that returns in milliseconds — DNS
// with no network — would become a tight loop of token requests. The delay is measured
// from completion, so an attempt that ran to its 15-second timeout does not shorten it.
// Every further network failure moves it another 30 seconds on, and that continues past
// the access token's expiry: the refresh token is still good and is the only way back to
// a usable token. A refresh that succeeds schedules the next one from the new lifetime.
// A refresh the Transport Client asks for after `expired_token` (requirement 17.6) calls
// `refresh_access_token` directly and does not wait for the retry time, because that
// request is itself a reason to try now.
//
// A refused refresh token (a 4xx, such as `invalid_grant`) is terminal — it cannot be
// retried into working — so the
// tokens are cleared and the producer is asked to sign in again, which is the only honest
// outcome.
//
// ---------------------------------------------------------------------------
// Two seams, and neither of them is here
//
// Following `entry/timer_registration.h`: this component declares the narrowest
// interfaces it needs and nothing here includes CEF, the REAPER SDK, a TLS stack, or a
// JSON parser.
//
// `LoginPagePresenter` is the browser. In production it is the CEF browser the UI Host
// already owns (task 17.2) — design.md has the UI Host driving the Token Manager for
// exactly this reason, so the browser is created and shut down in one place rather than
// two. The CEF-backed implementation therefore lands with the UI Host, not here: the
// shared library always links CEF, but the Catch2 suite compiles this header and has no
// CEF distribution, so naming a CEF type here would put the whole flow out of the
// suite's reach.
//
// `TokenEndpoint` is one HTTPS POST. Its production implementation belongs with the
// transport layer, which is what brings the TLS stack and the JSON parser. It is declared
// so that everything either side of the exchange is testable now, and so the shape of the
// exchange — including the fact that the response is handed over already decomposed, with
// no JSON document for a token to be logged from — is fixed before anything implements it.
//
// What that leaves in this file is the whole of the flow's decision-making: PKCE
// generation, the authorization URL, redirect validation, the state nonce check, the
// exchange, expiry arithmetic, refresh scheduling, and the state machine. All of it runs
// in the suite without CEF.

#ifndef SESH_AI_AUTH_TOKEN_MANAGER_H
#define SESH_AI_AUTH_TOKEN_MANAGER_H

#include <auth/authorization_request.h>
#include <auth/pkce.h>
#include <auth/secret_string.h>
#include <auth/secure_random.h>

#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sesh_ai::auth
{
	// Monotonic on purpose. A token's lifetime arrives as "expires in N seconds", and the
	// wall clock is not a safe base for that: NTP steps it, the producer changes it, a
	// laptop resuming from sleep corrects it. A steady clock cannot go backwards, so a
	// token cannot appear to un-expire, and a refresh that is due cannot be un-due.
	//
	// Sleep is the honest caveat: a steady clock on macOS and Linux does not advance while
	// the machine is suspended, so a laptop closed for two hours wakes believing less time
	// passed than the authorization server thinks. The token is then expired server-side
	// while this side still considers it fresh — which is precisely the case requirement
	// 17.6 covers: the server drops the socket and the Transport Client reconnects with a
	// refreshed token, so the producer sees a reconnecting state rather than an error.
	// Trying to detect the gap by cross-checking a wall clock would trade that handled
	// case for a new class of bug on every clock adjustment.
	using steady_clock = std::chrono::steady_clock;
	using clock_reader = std::function<steady_clock::time_point()>;

	enum class authentication_state
	{
		// A freshly constructed manager, and a signed-out one. Holds nothing.
		signed_out,

		// The managed login page is showing. The producer is choosing a method, tapping a
		// platform authenticator, or typing a password. No token exists yet; the PKCE
		// verifier and state nonce do.
		awaiting_redirect,

		// The redirect arrived and carried a code; the exchange is in flight.
		exchanging_code,

		// Tokens held. The steady state for a session.
		signed_in,

		// A refresh is in flight. The existing access token is still valid and still
		// served — that is the point of refreshing ahead of expiry.
		refreshing,

		// This sign-in attempt cannot be recovered without starting over. `begin_sign_in`
		// is the only way out.
		failed
	};

	inline const char* describe_authentication_state(authentication_state state)
	{
		switch (state)
		{
			case authentication_state::signed_out: return "signed_out";
			case authentication_state::awaiting_redirect: return "awaiting_redirect";
			case authentication_state::exchanging_code: return "exchanging_code";
			case authentication_state::signed_in: return "signed_in";
			case authentication_state::refreshing: return "refreshing";
			case authentication_state::failed: return "failed";
		}

		return "unknown";
	}

	// What kind of failure an operation ended in, closed over the seven the panel can name
	// (design "Token Manager", "Failure reasons shown in the panel come from a fixed table").
	//
	// `failure_reason` is free text written for the log, and it can carry Cognito's
	// `error_description`, which has no length limit and is not ours. The sign-in view model
	// (`ui/sign_in_view.h`) therefore never reads it. It reads this, and maps each value to
	// one entry in a fixed table of producer-safe reasons. Every failure this class
	// produces sets one, at the site that produces it, so the classification is made where
	// the cause is known rather than recovered later by matching the text.
	enum class sign_in_failure
	{
		// The redirect carried Cognito's `error`, including the producer's cancel.
		cancelled_or_refused,

		// The redirect was not this sign-in's: a state value that did not match, no code,
		// no sign-in waiting, or a navigation that is not the redirect at all.
		not_this_sign_in,

		// The token endpoint never answered: DNS, TLS, a timeout, a refused connection. Also
		// an answer of 429 or 5xx, which is the endpoint unavailable rather than refusing.
		token_endpoint_unreachable,

		// The token endpoint refused the authorization code, or answered with a response
		// this client cannot use.
		code_rejected,

		// A refresh was refused or answered unusably, or there was no session or refresh
		// token to refresh with.
		refresh_token_refused,

		// The login page could not be presented. Also the classification for a
		// configuration `begin_sign_in` refuses, since that too is a sign-in that cannot
		// start; the panel never shows it, because the same problems are the Extension
		// Settings' finding and `notConfigured` wins (requirement 28.5).
		sign_in_page_could_not_be_opened,

		// The operating system's secure random source failed, so no verifier or nonce
		// could be generated.
		secure_random_source_unavailable
	};

	inline constexpr std::size_t sign_in_failure_count = 7;

	// For a log line, beside the full `failure_reason`.
	inline const char* describe_sign_in_failure(sign_in_failure failure)
	{
		switch (failure)
		{
			case sign_in_failure::cancelled_or_refused: return "cancelled_or_refused";
			case sign_in_failure::not_this_sign_in: return "not_this_sign_in";
			case sign_in_failure::token_endpoint_unreachable: return "token_endpoint_unreachable";
			case sign_in_failure::code_rejected: return "code_rejected";
			case sign_in_failure::refresh_token_refused: return "refresh_token_refused";
			case sign_in_failure::sign_in_page_could_not_be_opened: return "sign_in_page_could_not_be_opened";
			case sign_in_failure::secure_random_source_unavailable: return "secure_random_source_unavailable";
		}

		return "unknown";
	}

	// The result of any operation on the manager.
	//
	// `retryable` separates "the network was unavailable" from "the authorization server
	// said no". The first is worth another attempt on the next tick; the second needs the
	// producer, and retrying it is a loop that never terminates. Task 15.1's reconnect
	// logic reads exactly this distinction.
	//
	// `failure_reason` is written for a log line, which means it never contains token
	// material. The suite asserts that. It is not shown in the panel: `failure_kind` is
	// what the sign-in view model reads, for the reason `sign_in_failure` gives.
	struct operation_outcome
	{
		bool succeeded = false;
		bool retryable = false;
		std::string failure_reason;

		// Set on every failure this class produces. Empty on a success, and on a failure
		// built through the unclassified factory below, which only code outside this
		// class uses.
		std::optional<sign_in_failure> failure_kind;

		static operation_outcome success()
		{
			operation_outcome outcome;

			outcome.succeeded = true;

			return outcome;
		}

		static operation_outcome failure(sign_in_failure kind, std::string reason, bool retryable = false)
		{
			operation_outcome outcome = failure(std::move(reason), retryable);

			outcome.failure_kind = kind;

			return outcome;
		}

		static operation_outcome failure(std::string reason, bool retryable = false)
		{
			operation_outcome outcome;

			outcome.succeeded = false;
			outcome.retryable = retryable;
			outcome.failure_reason = std::move(reason);

			return outcome;
		}
	};

	enum class token_grant
	{
		authorization_code,
		refresh_token
	};

	// One POST to `token_endpoint`, `application/x-www-form-urlencoded`, over TLS.
	//
	// The fields are named rather than handed over as a form because two of them are
	// secrets: the implementation percent-encodes them into a body and does not get the
	// opportunity to put them anywhere else. There is no `client_secret` — see
	// authorization_request.h on why this is a public client.
	struct token_endpoint_request
	{
		std::string token_endpoint;
		std::string client_id;
		token_grant grant = token_grant::authorization_code;

		// `authorization_code` grant only. The redirect URI is echoed back for the
		// server's own binding check.
		std::string redirect_uri;
		secret_string authorization_code;
		secret_string code_verifier;

		// `refresh_token` grant only.
		secret_string refresh_token;
	};

	// The response, already decomposed.
	//
	// Deliberately not a JSON document. A parsed token response held as JSON is one
	// `dump()` away from a token in a log file, and the JSON dependency is optional in this
	// build anyway — keeping the parse on the other side of the seam means the whole flow
	// is testable without it, and means there is no document here for anything to
	// serialise.
	struct token_endpoint_response
	{
		// False when the request never got an answer: DNS, TLS, timeout, refused
		// connection. Distinguished from an answer that said no, because only this one, and
		// an answer of 429 or 5xx (`is_token_endpoint_unavailable_status`), is worth
		// retrying.
		bool transport_succeeded = false;

		int http_status_code = 0;

		// OAuth 2.0 error code and description when the endpoint refused, e.g.
		// `invalid_grant`. Public values, not credentials.
		std::string error;
		std::string error_description;

		secret_string access_token;
		secret_string id_token;

		// Absent on a refresh response — Cognito does not reissue one — and the manager
		// keeps the one it already has in that case.
		secret_string refresh_token;

		long long expires_in_seconds = 0;
		std::string token_type;
	};

	class TokenEndpoint
	{
	public:
		virtual ~TokenEndpoint() = default;

		virtual token_endpoint_response exchange(const token_endpoint_request& request) = 0;
	};

	// The browser showing Cognito's managed login page. CEF-backed in production, owned by
	// the UI Host — see the header comment.
	//
	// Two operations, because two is all this component needs. It does not create the
	// browser, size it, dock it, or know it is CEF. WebAuthn needs nothing here at all:
	// the platform authenticator dialog is presented by the operating system through
	// Chromium's own WebAuthn path inside the page, so from this side a passkey sign-in and
	// a password sign-in are the same navigation ending in the same redirect.
	class LoginPagePresenter
	{
	public:
		virtual ~LoginPagePresenter() = default;

		// False when no browser could be shown, which is a sign-in that cannot start.
		virtual bool present_authorization_page(const std::string& authorization_url) = 0;

		// Called once the flow has ended, whichever way it ended. Idempotent by contract:
		// the manager may call it on a flow that was never presented.
		virtual void dismiss_authorization_page() = 0;
	};

	// See the header comment for the reasoning. Exposed as a free function so the suite can
	// state it directly at both extremes of Cognito's configurable range.
	inline std::chrono::seconds refresh_lead_time(std::chrono::seconds access_token_lifetime)
	{
		constexpr std::chrono::seconds preferred_lead{5 * 60};

		if (access_token_lifetime <= std::chrono::seconds::zero())
		{
			return std::chrono::seconds::zero();
		}

		const std::chrono::seconds half_of_lifetime{access_token_lifetime.count() / 2};

		return half_of_lifetime < preferred_lead ? half_of_lifetime : preferred_lead;
	}

	// How long after a refresh that failed as a transport failure the next attempt is due,
	// measured from when the failed attempt completed. Decision D9 compares a fixed delay
	// with backoff; see the header comment.
	inline constexpr std::chrono::seconds refresh_retry_delay{30};

	// Whether an answer from the token endpoint says the endpoint is unavailable rather
	// than that it refused: 429 (Cognito throttling) or any 5xx. Such an answer says nothing
	// about the refresh token or the authorization code, so it is handled as a transport
	// failure (requirements 17.5 and 17.14): a refresh keeps the session and retries after
	// `refresh_retry_delay`, and a sign-in fails as retryable. The status decides before
	// any `error` in the body, because a server error may carry one too. Only a 4xx is a
	// refusal.
	inline bool is_token_endpoint_unavailable_status(int http_status_code)
	{
		constexpr int too_many_requests = 429;

		return http_status_code == too_many_requests || (http_status_code >= 500 && http_status_code <= 599);
	}

	class TokenManager
	{
	public:
		TokenManager(
			cognito_configuration configuration,
			LoginPagePresenter& login_page,
			TokenEndpoint& token_endpoint,
			SecureRandomSource& random_source,
			clock_reader read_clock = {})
			: configuration_{std::move(configuration)}
			, login_page_{login_page}
			, token_endpoint_{token_endpoint}
			, random_source_{random_source}
			, read_clock_{read_clock ? std::move(read_clock) : clock_reader{[] { return steady_clock::now(); }}}
		{
		}

		// One token set, in one place. See the header comment.
		TokenManager(const TokenManager&) = delete;
		TokenManager& operator=(const TokenManager&) = delete;
		TokenManager(TokenManager&&) = delete;
		TokenManager& operator=(TokenManager&&) = delete;

		authentication_state state() const { return state_; }

		const cognito_configuration& configuration() const { return configuration_; }

		// Requirements 17.1, 17.2, 17.3, 17.7. Generates a fresh PKCE pair and state nonce
		// and asks the presenter to show the managed login page.
		//
		// Clears whatever was held first, so a re-sign-in never leaves a stale token
		// reachable and a second call cannot reuse the first call's verifier.
		//
		// `login_hint` is the remembered email (requirement 17.16), or empty for none. It
		// only prefills the username field and narrows no sign-in method (17.3); see
		// `build_authorization_url`. The manager keeps no copy of it beyond the URL.
		operation_outcome begin_sign_in(std::string_view login_hint = {})
		{
			clear_all_secrets();

			const std::vector<configuration_problem> problems =
				find_configuration_problems(configuration_);

			if (!problems.empty())
			{
				state_ = authentication_state::failed;

				std::string reason = "Cognito is not configured: ";

				for (std::size_t index = 0; index < problems.size(); ++index)
				{
					if (index > 0)
					{
						reason += "; ";
					}

					reason += problems[index].field + " " + problems[index].reason;
				}

				return operation_outcome::failure(
					sign_in_failure::sign_in_page_could_not_be_opened, std::move(reason));
			}

			std::optional<pkce_pair> pair = generate_pkce_pair(random_source_);
			std::optional<std::string> nonce = generate_state_nonce(random_source_);

			if (!pair.has_value() || !nonce.has_value())
			{
				state_ = authentication_state::failed;

				// Retryable: an entropy source that failed once may not fail again, and
				// the alternative to retrying is not a weaker source — it is no sign-in.
				return operation_outcome::failure(
					sign_in_failure::secure_random_source_unavailable,
					"the operating system's secure random source is unavailable, so sign-in cannot start",
					true);
			}

			const std::string url =
				build_authorization_url(configuration_, pair->code_challenge, *nonce, login_hint);

			if (!login_page_.present_authorization_page(url))
			{
				state_ = authentication_state::failed;

				return operation_outcome::failure(
					sign_in_failure::sign_in_page_could_not_be_opened, "the sign-in page could not be opened", true);
			}

			pending_code_verifier_ = std::move(pair->code_verifier);
			pending_state_nonce_ = std::move(*nonce);
			authorization_url_ = url;
			state_ = authentication_state::awaiting_redirect;

			return operation_outcome::success();
		}

		// The authorization URL currently showing. Carries the code challenge, never the
		// verifier, and the suite checks that. Not to be logged whole: with a remembered
		// email it carries that email as `login_hint` (requirement 17.16).
		const std::string& authorization_url() const { return authorization_url_; }

		// Whether a navigation the browser observed is the redirect that ends the flow.
		//
		// The browser sees many navigations during a sign-in — the login page, its assets,
		// a social provider, whatever the WebAuthn ceremony touches — and only one of them
		// is this. The presenter's owner filters with this before calling
		// `complete_sign_in`.
		bool is_redirect_navigation(std::string_view navigated_url) const
		{
			return parse_redirect_url(navigated_url, configuration_.redirect_uri).matches_redirect_uri;
		}

		// Requirement 17.1. Validates the redirect, exchanges the code for tokens, and
		// dismisses the login page.
		//
		// Synchronous against the seam: the HTTPS POST happens inside this call. That is
		// the transport implementation's concern to schedule off the main thread — this
		// component does no threading of its own, so there is no half-completed exchange
		// for a caller to observe.
		operation_outcome complete_sign_in(std::string_view redirect_url)
		{
			if (state_ != authentication_state::awaiting_redirect)
			{
				return operation_outcome::failure(
					sign_in_failure::not_this_sign_in, "no sign-in is waiting for a redirect");
			}

			const redirect_parameters parameters =
				parse_redirect_url(redirect_url, configuration_.redirect_uri);

			if (!parameters.matches_redirect_uri)
			{
				// Not the redirect. The flow is untouched and still waiting, so this is not
				// a state change — the producer is probably still on the login page.
				return operation_outcome::failure(
					sign_in_failure::not_this_sign_in,
					"the navigation is not the configured redirect, so the sign-in is still waiting", true);
			}

			if (!parameters.error.empty())
			{
				// The producer cancelled, or the authorization server refused. Either way
				// there is no code and no retry that would change it.
				std::string reason = "sign-in was refused: " + parameters.error;

				if (!parameters.error_description.empty())
				{
					reason += " (" + parameters.error_description + ")";
				}

				abandon_flow();

				return operation_outcome::failure(sign_in_failure::cancelled_or_refused, std::move(reason));
			}

			// The CSRF check. A redirect whose state does not match the nonce this manager
			// generated is a redirect this manager did not ask for, and the code in it is
			// not to be exchanged. Compared without an early exit so the comparison does
			// not report how much of the nonce a caller guessed.
			if (parameters.state.empty() ||
				!detail::constant_time_equals(parameters.state, pending_state_nonce_))
			{
				abandon_flow();

				return operation_outcome::failure(
					sign_in_failure::not_this_sign_in,
					"the redirect carried an unexpected state value, so it was not this sign-in");
			}

			if (parameters.authorization_code.empty())
			{
				abandon_flow();

				return operation_outcome::failure(
					sign_in_failure::not_this_sign_in, "the redirect carried no authorization code");
			}

			state_ = authentication_state::exchanging_code;

			token_endpoint_request request;

			request.token_endpoint = configuration_.token_endpoint;
			request.client_id = configuration_.client_id;
			request.grant = token_grant::authorization_code;
			request.redirect_uri = configuration_.redirect_uri;
			request.authorization_code = secret_string{parameters.authorization_code};
			request.code_verifier = pending_code_verifier_;

			token_endpoint_response response = token_endpoint_.exchange(request);

			// A verifier and a nonce are single-use. Whatever the exchange did, they are
			// spent, and a retry means a new authorization request.
			pending_code_verifier_.clear();
			pending_state_nonce_.clear();

			login_page_.dismiss_authorization_page();
			authorization_url_.clear();

			const operation_outcome accepted = accept_token_response(response, true);

			if (!accepted.succeeded)
			{
				state_ = authentication_state::failed;
			}

			return accepted;
		}

		// Requirement 17.5. True once the access token is inside its refresh lead time.
		bool refresh_due() const
		{
			if (state_ != authentication_state::signed_in)
			{
				return false;
			}

			if (refresh_token_.empty() || !refresh_at_.has_value())
			{
				return false;
			}

			return read_clock_() >= *refresh_at_;
		}

		// What the main-thread dispatcher's tick calls. Empty when no refresh was due, so a
		// caller can tell "nothing to do" from "tried and succeeded".
		std::optional<operation_outcome> refresh_if_due()
		{
			if (!refresh_due())
			{
				return std::nullopt;
			}

			return refresh_access_token();
		}

		// Requirement 17.5, and the retry path task 15.1 uses when the server rejects a
		// handshake on an expired token (requirement 17.6).
		//
		// Makes the attempt whatever `refresh_at_` says. `refresh_if_due` is the scheduled
		// path and honours the retry time; a caller here has its own reason to try now.
		operation_outcome refresh_access_token()
		{
			if (state_ != authentication_state::signed_in)
			{
				return operation_outcome::failure(sign_in_failure::refresh_token_refused, "there is no session to refresh");
			}

			if (refresh_token_.empty())
			{
				return operation_outcome::failure(
					sign_in_failure::refresh_token_refused,
					"this session has no refresh token, so signing in again is the only way forward");
			}

			state_ = authentication_state::refreshing;

			token_endpoint_request request;

			request.token_endpoint = configuration_.token_endpoint;
			request.client_id = configuration_.client_id;
			request.grant = token_grant::refresh_token;
			request.refresh_token = refresh_token_;

			token_endpoint_response response = token_endpoint_.exchange(request);

			const bool endpoint_unavailable = !response.transport_succeeded ||
				is_token_endpoint_unavailable_status(response.http_status_code);

			if (endpoint_unavailable)
			{
				// No answer, or a 429 or 5xx, which is Cognito unavailable rather than
				// Cognito refusing (see `is_token_endpoint_unavailable_status`). The
				// existing token is untouched and very likely still valid — that is what
				// the lead time bought. Back to signed_in, and the next attempt is due 30
				// seconds after this one completed (decision D9), read from the clock now
				// that the exchange has returned so a slow failure does not eat into the
				// delay. This holds past the access token's expiry too.
				state_ = authentication_state::signed_in;
				refresh_at_ = read_clock_() + refresh_retry_delay;

				return unavailable_endpoint_failure(response);
			}

			const operation_outcome accepted = accept_token_response(response, false);

			if (!accepted.succeeded)
			{
				// The refresh token was refused, or the response was unusable. Neither
				// gets better on a retry, and continuing to serve an access token that is
				// about to expire only delays the same prompt.
				clear_all_secrets();
				state_ = authentication_state::failed;
			}

			return accepted;
		}

		// The access token, and the accessor the Socket.IO handshake `auth` uses (task 15.1)
		// and that any REST call to the server uses.
		//
		// Empty unless there is a token that is actually usable: signed in — or mid-refresh,
		// where the previous token is still the current one and still valid, which is the
		// whole point of refreshing ahead of expiry — and not past expiry. Handing out an
		// expired token would produce a handshake the server rejects, and the rejection
		// would look like a protocol fault rather than an expiry. An empty result is the
		// caller's signal to refresh (requirement 17.6) or to prompt a sign-in.
		std::optional<secret_string> usable_access_token() const
		{
			if (!is_token_currently_usable())
			{
				return std::nullopt;
			}

			if (access_token_.empty())
			{
				return std::nullopt;
			}

			return access_token_;
		}

		bool has_usable_access_token() const { return usable_access_token().has_value(); }

		// The OIDC identity token. Says who the producer is; it is not what authorises the
		// socket. Gated on the same validity as the access token, so a stale identity is not
		// handed out either.
		std::optional<secret_string> usable_id_token() const
		{
			if (!is_token_currently_usable())
			{
				return std::nullopt;
			}

			if (id_token_.empty())
			{
				return std::nullopt;
			}

			return id_token_;
		}

		// Zero when there is no token, or when it has already expired.
		std::chrono::seconds time_until_access_token_expiry() const
		{
			if (!access_token_expires_at_.has_value())
			{
				return std::chrono::seconds::zero();
			}

			const steady_clock::time_point now = read_clock_();

			if (now >= *access_token_expires_at_)
			{
				return std::chrono::seconds::zero();
			}

			return std::chrono::duration_cast<std::chrono::seconds>(*access_token_expires_at_ - now);
		}

		// Zero when a refresh is already due, or when there is nothing to refresh.
		std::chrono::seconds time_until_refresh_due() const
		{
			if (!refresh_at_.has_value())
			{
				return std::chrono::seconds::zero();
			}

			const steady_clock::time_point now = read_clock_();

			if (now >= *refresh_at_)
			{
				return std::chrono::seconds::zero();
			}

			return std::chrono::duration_cast<std::chrono::seconds>(*refresh_at_ - now);
		}

		// When the next scheduled refresh attempt is due, exactly, or empty when none is
		// scheduled: not signed in, or no refresh token. This is the time the Network Worker
		// wakes at (requirement 29.3). `time_until_refresh_due` cannot serve it, because it
		// rounds down to whole seconds and reads zero both when a refresh is due and when
		// none is scheduled.
		std::optional<steady_clock::time_point> scheduled_refresh_time() const
		{
			if (state_ != authentication_state::signed_in || refresh_token_.empty())
			{
				return std::nullopt;
			}

			return refresh_at_;
		}

		// The lifetime the authorization server reported for the current access token.
		std::chrono::seconds access_token_lifetime() const { return access_token_lifetime_; }

		// Clears everything and dismisses the login page if it is still up. The manager is
		// then indistinguishable from a freshly constructed one.
		void sign_out()
		{
			const bool login_page_is_showing = state_ == authentication_state::awaiting_redirect;

			clear_all_secrets();
			state_ = authentication_state::signed_out;

			if (login_page_is_showing)
			{
				login_page_.dismiss_authorization_page();
			}
		}

		// What a log line may say. Lengths and times, never characters — see
		// `secret_string::describe_for_log`.
		std::string describe_for_log() const
		{
			std::string description = "authentication state=";

			description += describe_authentication_state(state_);
			description += " access_token=" + access_token_.describe_for_log();
			description += " id_token=" + id_token_.describe_for_log();
			description += " refresh_token=" + refresh_token_.describe_for_log();
			description +=
				" expires_in=" + std::to_string(time_until_access_token_expiry().count()) + "s";
			description += " refresh_in=" + std::to_string(time_until_refresh_due().count()) + "s";

			return description;
		}

	private:
		// Whether the session is in a state where the tokens it holds are worth handing out.
		bool is_token_currently_usable() const
		{
			if (state_ != authentication_state::signed_in && state_ != authentication_state::refreshing)
			{
				return false;
			}

			if (!access_token_expires_at_.has_value())
			{
				return false;
			}

			return read_clock_() < *access_token_expires_at_;
		}

		// Validates a token response and takes it, or explains why it was not usable.
		//
		// `is_initial_exchange` distinguishes the two grants: the authorization code grant
		// must produce a refresh token to be worth anything for a long session, while a
		// refresh response legitimately omits one and the existing token is kept.
		operation_outcome accept_token_response(token_endpoint_response& response, bool is_initial_exchange)
		{
			// An unusable answer to the code grant is a rejected code, and to the refresh
			// grant a refused refresh token. Either way the producer has to sign in again.
			const sign_in_failure refused = is_initial_exchange
				? sign_in_failure::code_rejected
				: sign_in_failure::refresh_token_refused;

			// Checked before `error`: a 429 or 5xx is the endpoint unavailable, not a
			// refusal, even when the body names an error.
			if (!response.transport_succeeded || is_token_endpoint_unavailable_status(response.http_status_code))
			{
				return unavailable_endpoint_failure(response);
			}

			if (!response.error.empty())
			{
				std::string reason = "the token endpoint refused the exchange: " + response.error;

				if (!response.error_description.empty())
				{
					reason += " (" + response.error_description + ")";
				}

				return operation_outcome::failure(refused, std::move(reason));
			}

			if (response.http_status_code != 200)
			{
				return operation_outcome::failure(
					refused,
					"the token endpoint answered with status " + std::to_string(response.http_status_code));
			}

			if (response.access_token.empty())
			{
				return operation_outcome::failure(refused, "the token endpoint returned no access token");
			}

			// Cognito returns "Bearer". An empty value is tolerated because the token type
			// carries no security decision here — the token goes into the Socket.IO
			// handshake, not an Authorization header whose scheme has to match — but a
			// value that names some *other* scheme means the response is not what this
			// client understands.
			if (!response.token_type.empty() && !is_bearer_token_type(response.token_type))
			{
				return operation_outcome::failure(
					refused,
					"the token endpoint returned an unsupported token type");
			}

			if (response.expires_in_seconds <= 0)
			{
				return operation_outcome::failure(
					refused,
					"the token endpoint reported no usable access token lifetime");
			}

			if (is_initial_exchange && response.refresh_token.empty())
			{
				// Without a refresh token there is no way to satisfy requirement 17.5, and
				// the producer would be re-prompted mid-session at expiry. That is a
				// misconfigured app client, and failing loudly at sign-in is better than
				// discovering it an hour into a session.
				return operation_outcome::failure(
					refused,
					"the token endpoint returned no refresh token, so the session could not be kept alive");
			}

			const steady_clock::time_point now = read_clock_();
			const std::chrono::seconds lifetime{response.expires_in_seconds};

			access_token_ = std::move(response.access_token);
			id_token_ = std::move(response.id_token);

			if (!response.refresh_token.empty())
			{
				refresh_token_ = std::move(response.refresh_token);
			}

			access_token_lifetime_ = lifetime;
			access_token_expires_at_ = now + lifetime;
			refresh_at_ = now + (lifetime - refresh_lead_time(lifetime));
			state_ = authentication_state::signed_in;

			return operation_outcome::success();
		}

		// The retryable failure for an exchange that got no answer, or a 429 or 5xx. The
		// reason names the status and Cognito's `error` code, both public values, and never
		// `error_description`, which is not ours.
		static operation_outcome unavailable_endpoint_failure(const token_endpoint_response& response)
		{
			if (!response.transport_succeeded)
			{
				return operation_outcome::failure(
					sign_in_failure::token_endpoint_unreachable, "the token endpoint could not be reached", true);
			}

			std::string reason =
				"the token endpoint is unavailable: it answered with status " + std::to_string(response.http_status_code);

			if (!response.error.empty())
			{
				reason += " (" + response.error + ")";
			}

			return operation_outcome::failure(sign_in_failure::token_endpoint_unreachable, std::move(reason), true);
		}

		static bool is_bearer_token_type(std::string_view token_type)
		{
			static constexpr std::string_view bearer{"bearer"};

			if (token_type.size() != bearer.size())
			{
				return false;
			}

			for (std::size_t index = 0; index < bearer.size(); ++index)
			{
				char character = token_type[index];

				if (character >= 'A' && character <= 'Z')
				{
					character = static_cast<char>(character - 'A' + 'a');
				}

				if (character != bearer[index])
				{
					return false;
				}
			}

			return true;
		}

		// A sign-in that ended without tokens. The login page comes down and the
		// single-use material is spent.
		void abandon_flow()
		{
			pending_code_verifier_.clear();
			pending_state_nonce_.clear();
			authorization_url_.clear();
			state_ = authentication_state::failed;
			login_page_.dismiss_authorization_page();
		}

		void clear_all_secrets()
		{
			access_token_.clear();
			id_token_.clear();
			refresh_token_.clear();
			pending_code_verifier_.clear();
			pending_state_nonce_.clear();
			authorization_url_.clear();
			access_token_expires_at_.reset();
			refresh_at_.reset();
			access_token_lifetime_ = std::chrono::seconds::zero();
		}

		cognito_configuration configuration_;
		LoginPagePresenter& login_page_;
		TokenEndpoint& token_endpoint_;
		SecureRandomSource& random_source_;
		clock_reader read_clock_;

		authentication_state state_ = authentication_state::signed_out;

		secret_string access_token_;
		secret_string id_token_;
		secret_string refresh_token_;

		// In flight during a sign-in only. The verifier is a secret; the nonce is not, but
		// it is cleared on the same schedule because both are single-use.
		secret_string pending_code_verifier_;
		std::string pending_state_nonce_;

		std::string authorization_url_;

		std::optional<steady_clock::time_point> access_token_expires_at_;
		std::optional<steady_clock::time_point> refresh_at_;
		std::chrono::seconds access_token_lifetime_{0};
	};
}

#endif
