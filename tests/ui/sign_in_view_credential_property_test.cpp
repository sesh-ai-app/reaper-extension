// Property 34: Sign-in state view — no credential crosses the bridge.
//
// *For any* Token Manager state and any token, verifier, code, and authorization URL
// values, including mid-exchange and mid-refresh and after any failure, the serialized
// `view:sign_in_state` payload contains none of the access token, ID token, refresh token,
// code verifier, authorization code, authorization URL, or token expiry as a property or as
// a substring of any value, including the failure reason and every setting problem.
//
// **Validates: Requirements 17.4, 26.4, 30.2**
//
// ---------------------------------------------------------------------------
// What is driven
//
// A real `TokenManager`, taken through a seeded sequence of the operations the extension
// performs on it: begin a sign-in (sometimes with the login page refusing, sometimes with
// the secure random source failing), complete it with the matching redirect, a redirect
// for another sign-in, a redirect carrying Cognito's `error`, or a navigation that is not
// the redirect; refresh on schedule and on demand; sign out; and let time pass. Each token
// exchange is answered with generated tokens, a transport failure, or a refusal.
//
// The payload is built the way the extension builds it: `build_sign_in_view` over the
// manager, the failure that put it in `failed`, and a generated problem list, then
// `serialise_sign_in_view`. It is checked after every operation, and also from inside each
// token exchange, which is the only place the manager is `exchanging_code` or `refreshing`.
//
// Every value generated or observed is added to the set of secrets the payload must not
// contain: each access, ID, and refresh token issued, each authorization code put on a
// redirect, each code verifier the endpoint received, each authorization URL and the
// state nonce in it, and each token lifetime and current time to expiry in seconds. The
// error description on a refused redirect carries the pending authorization URL and a
// code, so `failure_reason` (which goes to the log) holds a secret and the view must still
// not.
//
// "As a property" is checked by parsing the payload where the JSON dependency is present:
// the only names allowed are the ones the schema declares, `state`, `failureReason`,
// `settingProblems`, `kind`, and `setting`. Seeded with the suite's xorshift source;
// coverage guards assert that every Token Manager state, both mid-exchange states, the
// adversarial failure reason, and a problem list all reached a payload.
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <auth/authorization_request.h>
#include <auth/secret_string.h>
#include <auth/token_manager.h>
#include <entry/extension_settings.h>
#include <ui/bridge_serialisation.h>
#include <ui/sign_in_view.h>

#include "../auth/authentication_test_doubles.h"
#include "sign_in_view_test_support.h"

using sesh_ai::auth::authentication_state;
using sesh_ai::auth::operation_outcome;
using sesh_ai::auth::percent_encode_component;
using sesh_ai::auth::secret_string;
using sesh_ai::auth::sign_in_failure;
using sesh_ai::auth::token_endpoint_request;
using sesh_ai::auth::token_endpoint_response;
using sesh_ai::auth::TokenManager;
using sesh_ai::entry::SettingProblem;
using sesh_ai::tests::DeterministicRandomSource;
using sesh_ai::tests::ManualClock;
using sesh_ai::tests::RecordingLoginPagePresenter;
using sesh_ai::tests::SignInViewDeterministicBytes;
using sesh_ai::tests::generated_setting_problems;
using sesh_ai::tests::test_configuration;
using sesh_ai::ui::build_sign_in_view;
using sesh_ai::ui::serialise_sign_in_view;
using sesh_ai::ui::sign_in_failure_for;

namespace {

	constexpr std::string_view redirect_uri{"https://extension.example.invalid/signed-in"};
	constexpr std::string_view authorization_endpoint{"https://login.example.invalid/oauth2/authorize"};

	constexpr std::string_view secret_characters{
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"};

	std::string generated_secret(std::string_view role, SignInViewDeterministicBytes& bytes)
	{
		std::string secret{role};
		const std::size_t length = 16 + bytes.below(48);

		for (std::size_t index = 0; index < length; ++index) {
			secret.push_back(secret_characters[bytes.below(secret_characters.size())]);
		}

		return secret;
	}

	// Answers each exchange with the next scripted response, calling `during_exchange`
	// first, while the manager is `exchanging_code` or `refreshing`.
	class ObservingTokenEndpoint final : public sesh_ai::auth::TokenEndpoint {
	public:
		token_endpoint_response exchange(const token_endpoint_request& request) override
		{
			if (during_exchange) {
				during_exchange(request);
			}

			token_endpoint_response response;

			if (!script.empty()) {
				response = script.front();
				script.pop_front();
			}

			return response;
		}

		std::function<void(const token_endpoint_request&)> during_exchange;
		std::deque<token_endpoint_response> script;
	};

	struct CredentialCoverage {
		std::set<authentication_state> states_checked;
		std::size_t checked_mid_code_exchange = 0;
		std::size_t checked_mid_refresh = 0;
		std::size_t failure_reasons_holding_a_secret = 0;
		std::size_t payloads_with_problems = 0;
		std::size_t payloads_with_a_failure_reason = 0;
		std::size_t tokens_issued = 0;
		std::size_t payload_count = 0;
	};

	// One generated sequence and the checks it carries.
	class CredentialSequence {
	public:
		CredentialSequence(std::uint32_t seed, CredentialCoverage& coverage)
			: bytes_{seed}
			, random_source_{seed}
			, coverage_{coverage}
		{
			token_endpoint_.during_exchange = [this](const token_endpoint_request& request) {
				remember(request.code_verifier.reveal());
				remember(request.authorization_code.reveal());
				remember(request.refresh_token.reveal());

				if (token_manager_.state() == authentication_state::exchanging_code) {
					++coverage_.checked_mid_code_exchange;
				} else if (token_manager_.state() == authentication_state::refreshing) {
					++coverage_.checked_mid_refresh;
				}

				check_payloads();
			};
		}

		void run(std::size_t operation_count)
		{
			check_payloads();

			for (std::size_t operation = 0; operation < operation_count; ++operation) {
				CAPTURE(operation);
				perform_one_operation();
				check_payloads();
			}
		}

	private:
		void remember(const std::string& secret)
		{
			if (!secret.empty()) {
				secrets_.insert(secret);
			}
		}

		// A number long enough not to be a coincidence. The payload holds no digits today,
		// so a short one would pass too, but it would also fail on any future reason that
		// mentioned a count.
		void remember_number(long long value)
		{
			if (value >= 100) {
				secrets_.insert(std::to_string(value));
			}
		}

		void script_token_exchange()
		{
			const std::size_t choice = bytes_.below(10);

			if (choice < 6) {
				token_endpoint_response response;

				response.transport_succeeded = true;
				response.http_status_code = 200;
				response.token_type = "Bearer";
				response.expires_in_seconds = 300 + static_cast<long long>(bytes_.below(86100));

				const std::string access_token = generated_secret("access", bytes_);
				const std::string id_token = generated_secret("id", bytes_);

				response.access_token = secret_string{access_token};
				response.id_token = secret_string{id_token};
				remember(access_token);
				remember(id_token);
				remember_number(response.expires_in_seconds);

				if (bytes_.chance(3, 4)) {
					const std::string refresh_token = generated_secret("refresh", bytes_);

					response.refresh_token = secret_string{refresh_token};
					remember(refresh_token);
				}

				++coverage_.tokens_issued;
				token_endpoint_.script.push_back(response);
			} else if (choice < 8) {
				token_endpoint_response refused;

				refused.transport_succeeded = true;
				refused.http_status_code = 400;
				refused.error = "invalid_grant";
				token_endpoint_.script.push_back(refused);
			} else {
				token_endpoint_response unreachable;

				unreachable.transport_succeeded = false;
				token_endpoint_.script.push_back(unreachable);
			}
		}

		std::string pending_state_nonce() const
		{
			if (login_page_.presented_urls.empty()) {
				return {};
			}

			return sesh_ai::auth::parse_redirect_url(login_page_.presented_urls.back(), authorization_endpoint).state;
		}

		void begin_sign_in()
		{
			const bool refuse_to_present = bytes_.chance(1, 12);
			const bool fail_random_source = !refuse_to_present && bytes_.chance(1, 12);

			login_page_.refuse_to_present = refuse_to_present;
			random_source_.fail_next_fill = fail_random_source;

			record(token_manager_.begin_sign_in());

			login_page_.refuse_to_present = false;
			random_source_.fail_next_fill = false;

			const std::string& authorization_url = token_manager_.authorization_url();

			remember(authorization_url);

			if (!authorization_url.empty()) {
				remember(pending_state_nonce());
			}
		}

		void complete_sign_in()
		{
			const std::string code = generated_secret("code", bytes_);
			const std::string nonce = pending_state_nonce();

			remember(code);

			std::string url;

			switch (bytes_.below(6)) {
			case 0:
			case 1:
			case 2:
				url = std::string{redirect_uri} + "?code=" + code + "&state=" + percent_encode_component(nonce);
				script_token_exchange();
				break;

			case 3:
				url = std::string{redirect_uri} + "?code=" + code + "&state=" + generated_secret("other", bytes_);
				break;

			case 4: {
				// Cognito's `error_description` is not ours, and it reaches the log through
				// `failure_reason`. Here it carries the authorization URL and a code, so a
				// view that read `failure_reason` would fail.
				const std::string description =
					"for " + token_manager_.authorization_url() + " with " + code;

				url = std::string{redirect_uri} + "?error=access_denied&error_description="
					+ percent_encode_component(description) + "&state=" + percent_encode_component(nonce);
				adversarial_failure_reason_pending_ = true;
				break;
			}

			default:
				url = "https://login.example.invalid/oauth2/next?code=" + code;
				break;
			}

			record(token_manager_.complete_sign_in(url));
		}

		void refresh()
		{
			script_token_exchange();

			// On demand, as after `expired_token`, or on schedule. A scripted response that
			// nothing consumed is dropped after the operation.
			if (bytes_.coin()) {
				record(token_manager_.refresh_access_token());
			} else if (const std::optional<operation_outcome> outcome = token_manager_.refresh_if_due()) {
				record(*outcome);
			}
		}

		void perform_one_operation()
		{
			const std::size_t choice = bytes_.below(12);

			if (choice < 3) {
				begin_sign_in();
			} else if (choice < 7) {
				complete_sign_in();
			} else if (choice < 10) {
				refresh();
			} else if (choice == 10) {
				clock_.advance(std::chrono::seconds{static_cast<long long>(bytes_.below(4000))});
			} else {
				token_manager_.sign_out();
				last_failure_.reset();
			}

			token_endpoint_.script.clear();
			adversarial_failure_reason_pending_ = false;
		}

		// The extension keeps the failure that put the manager in `failed`.
		void record(const operation_outcome& outcome)
		{
			if (outcome.succeeded) {
				return;
			}

			if (adversarial_failure_reason_pending_ && !outcome.failure_reason.empty()) {
				for (const std::string& secret : secrets_) {
					if (outcome.failure_reason.find(secret) != std::string::npos) {
						++coverage_.failure_reasons_holding_a_secret;
						break;
					}
				}
			}

			if (token_manager_.state() == authentication_state::failed) {
				last_failure_ = sign_in_failure_for(outcome);
			}
		}

		void check_payloads()
		{
			remember_number(token_manager_.access_token_lifetime().count());
			remember_number(token_manager_.time_until_access_token_expiry().count());

			// The view with no problem reported, and with a generated list.
			const std::vector<SettingProblem> problems = generated_setting_problems(bytes_);

			check_payload(serialise_sign_in_view(build_sign_in_view(token_manager_, last_failure_, {})));
			check_payload(serialise_sign_in_view(build_sign_in_view(token_manager_, last_failure_, problems)));

			coverage_.states_checked.insert(token_manager_.state());
			coverage_.payloads_with_problems += problems.empty() ? 0 : 1;
		}

		void check_payload(const std::string& payload)
		{
			CAPTURE(payload, static_cast<int>(token_manager_.state()));

			// Checked without an assertion per secret, which would make the suite slow for
			// no gain; the first secret found is named in the failure.
			for (const std::string& secret : secrets_) {
				if (payload.find(secret) != std::string::npos) {
					FAIL("the payload carries the secret " << secret);
				}
			}

			// Nothing URL-shaped either, whatever was or was not remembered.
			REQUIRE(payload.find("://") == std::string::npos);

#if SESH_AI_TESTS_SIGN_IN_VIEW_HAVE_REAL_SCHEMA_VALIDATION
			// As a property: only the names the schema declares.
			const nlohmann::json document = nlohmann::json::parse(payload);

			for (const auto& member : document.items()) {
				REQUIRE((member.key() == "state" || member.key() == "failureReason" || member.key() == "settingProblems"));
			}

			for (const nlohmann::json& problem : document["settingProblems"]) {
				for (const auto& member : problem.items()) {
					REQUIRE((member.key() == "kind" || member.key() == "setting"));
				}
			}

			coverage_.payloads_with_a_failure_reason += document.contains("failureReason") ? 1 : 0;
#endif

			++coverage_.payload_count;
		}

		SignInViewDeterministicBytes bytes_;
		RecordingLoginPagePresenter login_page_;
		ObservingTokenEndpoint token_endpoint_;
		DeterministicRandomSource random_source_;
		ManualClock clock_;
		TokenManager token_manager_{test_configuration(), login_page_, token_endpoint_, random_source_, clock_.reader()};

		CredentialCoverage& coverage_;
		std::set<std::string> secrets_;
		std::optional<sign_in_failure> last_failure_;
		bool adversarial_failure_reason_pending_ = false;
	};

	constexpr std::uint32_t sequence_count = 300;
	constexpr std::size_t operations_per_sequence = 40;

}

TEST_CASE("Property 34: no credential crosses the bridge in the sign-in payload", "[ui][sign_in_view][property]")
{
	CredentialCoverage coverage;

	for (std::uint32_t seed = 1; seed <= sequence_count; ++seed) {
		CAPTURE(seed);

		CredentialSequence sequence{seed, coverage};

		sequence.run(operations_per_sequence);
	}

	// Coverage guard: every Token Manager state reached a payload, including the two that
	// exist only inside an exchange, and the failure reason the log gets held a secret
	// that the view then had to keep out.
	REQUIRE(coverage.states_checked.size() == 6);
	REQUIRE(coverage.checked_mid_code_exchange > 0);
	REQUIRE(coverage.checked_mid_refresh > 0);
	REQUIRE(coverage.failure_reasons_holding_a_secret > 0);
	REQUIRE(coverage.payloads_with_problems > 0);
	REQUIRE(coverage.tokens_issued > 0);
	REQUIRE(coverage.payload_count > 0);

#if SESH_AI_TESTS_SIGN_IN_VIEW_HAVE_REAL_SCHEMA_VALIDATION
	REQUIRE(coverage.payloads_with_a_failure_reason > 0);
#endif
}
