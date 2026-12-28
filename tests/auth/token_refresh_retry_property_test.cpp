// Property 38: Token refresh — a transport failure keeps the session and spaces the
// retries.
//
// A transport failure here is no answer at all, or an answer of 5xx or 429, which is the
// token endpoint unavailable rather than refusing (`is_token_endpoint_unavailable_status`).
// The generated refusals are all 4xx.
//
// *For any* sequence of refresh outcomes that are transport failures, each failure leaves
// the access, ID, and refresh tokens byte-for-byte unchanged and the state `signed_in`,
// and the next refresh attempt the worker makes on its own is no earlier than 30 seconds
// after the previous attempt completed. No two scheduled refresh attempts are less than 30
// seconds apart, however fast the failure. A refused refresh token clears every token and
// yields `failed` on the first refusal.
//
// **Validates: Requirements 17.5, 29.9**
//
// ---------------------------------------------------------------------------
// What is driven
//
// A real `TokenManager`, signed in through the doubles in
// `authentication_test_doubles.h`, then refreshed the way the Network Worker does it:
// wake at `scheduled_refresh_time()` and call `refresh_if_due()`. The worker here
// sometimes wakes late, and sometimes polls before the scheduled time, where it must find
// nothing to do and send nothing.
//
// The token endpoint is a double local to this file because the property is about time:
// each scripted outcome carries a latency, and the clock moves by that latency inside
// `exchange`, so an attempt has a start and a completion that differ. The existing
// examples in `token_manager_test.cpp` (task 39.3) fail in zero time; here a failure takes
// anything from no time to longer than the retry delay itself.
//
// "Byte-for-byte unchanged" is observed three ways, since the manager exposes no raw
// token: every refresh request carries exactly the current refresh token; while the
// access token is unexpired, `usable_access_token()` and `usable_id_token()` return
// exactly the last tokens issued; and past expiry, where neither is served,
// `describe_for_log()` still reports the same three lengths, so nothing was cleared.
//
// Seeded with SplitMix64 through `DeterministicRandomSource`'s sibling below, so each
// seed is one reproducible sequence. Coverage guards at the end assert that fast and slow
// failures, failures past expiry, early polls, late wakes, successes with and without a
// new refresh token, and refusals all occurred.
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <auth/secret_string.h>
#include <auth/token_manager.h>

#include "authentication_test_doubles.h"

using sesh_ai::auth::authentication_state;
using sesh_ai::auth::operation_outcome;
using sesh_ai::auth::refresh_lead_time;
using sesh_ai::auth::refresh_retry_delay;
using sesh_ai::auth::secret_string;
using sesh_ai::auth::steady_clock;
using sesh_ai::auth::token_endpoint_request;
using sesh_ai::auth::token_endpoint_response;
using sesh_ai::auth::token_grant;
using sesh_ai::auth::TokenManager;
using sesh_ai::tests::DeterministicRandomSource;
using sesh_ai::tests::RecordingLoginPagePresenter;
using sesh_ai::tests::sign_in;
using sesh_ai::tests::test_configuration;

namespace {

	using milliseconds = std::chrono::milliseconds;
	using seconds = std::chrono::seconds;

	// SplitMix64, as `DeterministicRandomSource` uses, for the sequence's own choices.
	class SequenceChoices {
	public:
		explicit SequenceChoices(std::uint64_t seed)
			: state_{seed}
		{
		}

		std::uint64_t next()
		{
			state_ += 0x9e3779b97f4a7c15ull;

			std::uint64_t value = state_;

			value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ull;
			value = (value ^ (value >> 27)) * 0x94d049bb133111ebull;

			return value ^ (value >> 31);
		}

		std::uint64_t below(std::uint64_t bound) { return bound == 0 ? 0 : next() % bound; }

		bool chance(std::uint64_t numerator, std::uint64_t denominator) { return below(denominator) < numerator; }

	private:
		std::uint64_t state_;
	};

	// A clock the endpoint can move while an exchange is in flight.
	struct MovableClock {
		steady_clock::time_point now = steady_clock::time_point{} + std::chrono::hours{24};

		sesh_ai::auth::clock_reader reader()
		{
			return [this] { return now; };
		}
	};

	struct ScriptedExchange {
		milliseconds latency{0};
		token_endpoint_response response;
	};

	struct ObservedExchange {
		token_endpoint_request request;
		steady_clock::time_point started;
		steady_clock::time_point completed;
	};

	// Answers each exchange with the next scripted response, after moving the clock by its
	// latency. Nothing scripted is a transport failure, as in `ScriptedTokenEndpoint`.
	class TimedTokenEndpoint final : public sesh_ai::auth::TokenEndpoint {
	public:
		explicit TimedTokenEndpoint(MovableClock& clock)
			: clock_{clock}
		{
		}

		token_endpoint_response exchange(const token_endpoint_request& request) override
		{
			ObservedExchange observed;

			observed.request = request;
			observed.started = clock_.now;

			token_endpoint_response response;

			if (!script.empty()) {
				clock_.now += script.front().latency;
				response = script.front().response;
				script.pop_front();
			}

			observed.completed = clock_.now;
			observed_exchanges.push_back(observed);

			return response;
		}

		std::deque<ScriptedExchange> script;
		std::vector<ObservedExchange> observed_exchanges;

	private:
		MovableClock& clock_;
	};

	constexpr std::string_view token_characters{
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_."};

	std::string generated_token(std::string_view role, std::size_t serial, SequenceChoices& choices)
	{
		std::string token{role};

		token += "." + std::to_string(serial) + ".";

		const std::size_t length = 16 + static_cast<std::size_t>(choices.below(64));

		for (std::size_t index = 0; index < length; ++index) {
			token.push_back(token_characters[choices.below(token_characters.size())]);
		}

		return token;
	}

	struct IssuedTokens {
		std::string access_token;
		std::string id_token;
		std::string refresh_token;
	};

	token_endpoint_response successful_response(
		const IssuedTokens& tokens,
		bool carries_refresh_token,
		seconds lifetime)
	{
		token_endpoint_response response;

		response.transport_succeeded = true;
		response.http_status_code = 200;
		response.token_type = "Bearer";
		response.expires_in_seconds = lifetime.count();
		response.access_token = secret_string{tokens.access_token};
		response.id_token = secret_string{tokens.id_token};

		if (carries_refresh_token) {
			response.refresh_token = secret_string{tokens.refresh_token};
		}

		return response;
	}

	token_endpoint_response refusal_response(SequenceChoices& choices)
	{
		token_endpoint_response response;

		response.transport_succeeded = true;

		if (choices.chance(1, 2)) {
			response.http_status_code = 400;
			response.error = "invalid_grant";
			response.error_description = "Refresh Token has been revoked";
		} else {
			response.http_status_code = 401;
		}

		return response;
	}

	// From no time at all to longer than the retry delay, weighted towards the fast end,
	// which is where a missing delay would show.
	milliseconds generated_failure_latency(SequenceChoices& choices)
	{
		switch (choices.below(4)) {
		case 0:
			return milliseconds{0};
		case 1:
			return milliseconds{1 + static_cast<long long>(choices.below(50))};
		case 2:
			return milliseconds{static_cast<long long>(choices.below(15000))};
		default:
			return milliseconds{static_cast<long long>(choices.below(45000))};
		}
	}

	// Cognito's configurable range is 5 minutes to 1 day; this keeps to the shorter end
	// so a sequence of failures reaches past expiry.
	seconds generated_lifetime(SequenceChoices& choices)
	{
		return seconds{300 + static_cast<long long>(choices.below(1800))};
	}

	// The part of `describe_for_log()` that reports the state and the three token lengths,
	// without the two durations, which move with the clock.
	std::string describe_tokens(const TokenManager& token_manager)
	{
		const std::string description = token_manager.describe_for_log();

		return description.substr(0, description.find(" expires_in="));
	}

	struct PropertyCoverage {
		std::size_t sequences = 0;
		std::size_t transport_failures = 0;
		std::size_t instant_failures = 0;
		std::size_t failures_slower_than_the_retry_delay = 0;
		std::size_t failures_past_expiry = 0;
		std::size_t failures_before_expiry = 0;
		std::size_t consecutive_failures = 0;
		std::size_t early_polls = 0;
		std::size_t late_wakes = 0;
		std::size_t successes = 0;
		std::size_t successes_without_new_refresh_token = 0;
		std::size_t refusals = 0;
		std::size_t refusals_after_failures = 0;
		std::size_t unanswered_failures = 0;
		std::size_t server_error_failures = 0;
		std::size_t throttled_failures = 0;
		std::size_t unavailable_answers_carrying_an_error = 0;
	};

	// A transport-style failure: no answer at all, or an answer of 5xx or 429, sometimes
	// with an `error` in the body, which does not make it a refusal.
	token_endpoint_response unavailable_response(SequenceChoices& choices, PropertyCoverage& coverage)
	{
		token_endpoint_response response;

		switch (choices.below(3)) {
		case 0:
			response.transport_succeeded = false;
			++coverage.unanswered_failures;
			return response;
		case 1:
			response.transport_succeeded = true;
			response.http_status_code = 500 + static_cast<int>(choices.below(100));
			++coverage.server_error_failures;
			break;
		default:
			response.transport_succeeded = true;
			response.http_status_code = 429;
			++coverage.throttled_failures;
			break;
		}

		if (choices.chance(1, 3)) {
			response.error = "invalid_grant";
			response.error_description = "Service unavailable";
			++coverage.unavailable_answers_carrying_an_error;
		}

		return response;
	}

	constexpr std::uint64_t sequence_count = 400;
	constexpr std::uint64_t maximum_steps_per_sequence = 30;

	// One generated sequence, checked as it runs.
	void run_sequence(std::uint64_t seed, PropertyCoverage& coverage)
	{
		SequenceChoices choices{seed};
		MovableClock clock;
		RecordingLoginPagePresenter login_page;
		TimedTokenEndpoint token_endpoint{clock};
		DeterministicRandomSource random_source{seed};
		TokenManager token_manager{test_configuration(), login_page, token_endpoint, random_source, clock.reader()};

		std::size_t token_serial = 0;
		seconds lifetime = generated_lifetime(choices);
		IssuedTokens current{
			generated_token("ACCESS", token_serial, choices),
			generated_token("ID", token_serial, choices),
			generated_token("REFRESH", token_serial, choices),
		};

		token_endpoint.script.push_back({milliseconds{0}, successful_response(current, true, lifetime)});
		sign_in(token_manager, login_page);

		REQUIRE(token_manager.state() == authentication_state::signed_in);
		REQUIRE(token_endpoint.observed_exchanges.size() == 1);

		steady_clock::time_point access_token_expires_at = token_endpoint.observed_exchanges.back().completed + lifetime;
		std::optional<steady_clock::time_point> previous_scheduled_attempt_start;
		bool previous_attempt_was_a_transport_failure = false;
		std::size_t failures_in_a_row = 0;

		++coverage.sequences;

		const std::uint64_t step_count = 1 + choices.below(maximum_steps_per_sequence);

		for (std::uint64_t step = 0; step < step_count; ++step) {
			CAPTURE(seed, step, lifetime.count());

			const std::optional<steady_clock::time_point> scheduled = token_manager.scheduled_refresh_time();

			REQUIRE(scheduled.has_value());

			// A worker polling early finds nothing due and sends nothing.
			if (clock.now < *scheduled && choices.chance(1, 3)) {
				const auto gap = std::chrono::duration_cast<milliseconds>(*scheduled - clock.now);

				clock.now += milliseconds{static_cast<long long>(choices.below(static_cast<std::uint64_t>(gap.count())))};

				const std::size_t requests_before = token_endpoint.observed_exchanges.size();

				REQUIRE_FALSE(token_manager.refresh_if_due().has_value());
				REQUIRE(token_endpoint.observed_exchanges.size() == requests_before);
				++coverage.early_polls;
			}

			// The worker wakes at the scheduled time, or later.
			if (clock.now < *scheduled) {
				clock.now = *scheduled;
			}

			if (choices.chance(1, 4)) {
				clock.now += milliseconds{1 + static_cast<long long>(choices.below(20000))};
				++coverage.late_wakes;
			}

			// What this attempt will meet.
			const std::uint64_t outcome_choice = choices.below(20);
			const bool is_refusal = outcome_choice == 0 || (step + 1 == step_count && choices.chance(1, 3));
			const bool is_success = !is_refusal && outcome_choice <= 3;

			IssuedTokens issued = current;
			bool carries_refresh_token = true;
			seconds issued_lifetime = lifetime;

			if (is_refusal) {
				token_endpoint.script.push_back(
					{milliseconds{static_cast<long long>(choices.below(2000))}, refusal_response(choices)});
			} else if (is_success) {
				++token_serial;
				issued.access_token = generated_token("ACCESS", token_serial, choices);
				issued.id_token = generated_token("ID", token_serial, choices);
				carries_refresh_token = choices.chance(1, 2);

				if (carries_refresh_token) {
					issued.refresh_token = generated_token("REFRESH", token_serial, choices);
				}

				issued_lifetime = generated_lifetime(choices);
				token_endpoint.script.push_back(
					{milliseconds{static_cast<long long>(choices.below(5000))},
						successful_response(issued, carries_refresh_token, issued_lifetime)});
			} else {
				const milliseconds latency = generated_failure_latency(choices);

				coverage.instant_failures += latency == milliseconds{0} ? 1 : 0;
				coverage.failures_slower_than_the_retry_delay += latency > refresh_retry_delay ? 1 : 0;

				// No answer, or a 5xx or 429, which is the endpoint unavailable and handled
				// the same way. Scripted so that it carries the latency.
				token_endpoint.script.push_back({latency, unavailable_response(choices, coverage)});
			}

			const std::string tokens_before = describe_tokens(token_manager);
			const steady_clock::time_point attempt_start = clock.now;
			const std::optional<operation_outcome> outcome = token_manager.refresh_if_due();

			REQUIRE(outcome.has_value());
			REQUIRE(token_endpoint.observed_exchanges.size() == 2 + step);

			const ObservedExchange& exchange = token_endpoint.observed_exchanges.back();

			// Every attempt carries the current refresh token, exactly.
			REQUIRE(exchange.request.grant == token_grant::refresh_token);
			REQUIRE(exchange.request.refresh_token.reveal() == current.refresh_token);
			REQUIRE(exchange.started == attempt_start);

			// No two scheduled attempts less than 30 seconds apart, and none sooner than
			// 30 seconds after a failed attempt completed.
			if (previous_scheduled_attempt_start.has_value()) {
				REQUIRE(attempt_start - *previous_scheduled_attempt_start >= refresh_retry_delay);
			}

			if (previous_attempt_was_a_transport_failure) {
				const ObservedExchange& previous = token_endpoint.observed_exchanges[token_endpoint.observed_exchanges.size() - 2];

				REQUIRE(attempt_start - previous.completed >= refresh_retry_delay);
			}

			previous_scheduled_attempt_start = attempt_start;

			if (is_refusal) {
				// Cleared on the first refusal, and nothing is tried again on its own.
				REQUIRE_FALSE(outcome->succeeded);
				REQUIRE_FALSE(outcome->retryable);
				REQUIRE(token_manager.state() == authentication_state::failed);
				REQUIRE_FALSE(token_manager.usable_access_token().has_value());
				REQUIRE_FALSE(token_manager.usable_id_token().has_value());
				REQUIRE_FALSE(token_manager.scheduled_refresh_time().has_value());
				REQUIRE(describe_tokens(token_manager)
					== "authentication state=failed access_token=<absent> id_token=<absent> refresh_token=<absent>");

				clock.now += refresh_retry_delay + seconds{1};

				REQUIRE_FALSE(token_manager.refresh_if_due().has_value());
				REQUIRE(token_endpoint.observed_exchanges.size() == 2 + step);

				++coverage.refusals;
				coverage.refusals_after_failures += failures_in_a_row > 0 ? 1 : 0;

				return;
			}

			if (is_success) {
				REQUIRE(outcome->succeeded);
				REQUIRE(token_manager.state() == authentication_state::signed_in);
				REQUIRE(token_manager.usable_access_token()->reveal() == issued.access_token);
				REQUIRE(token_manager.usable_id_token()->reveal() == issued.id_token);

				// Scheduled from the new lifetime, read when the exchange completed.
				REQUIRE(token_manager.scheduled_refresh_time()
					== exchange.completed + (issued_lifetime - refresh_lead_time(issued_lifetime)));

				current = issued;
				lifetime = issued_lifetime;
				access_token_expires_at = exchange.completed + issued_lifetime;
				previous_attempt_was_a_transport_failure = false;
				failures_in_a_row = 0;

				++coverage.successes;
				coverage.successes_without_new_refresh_token += carries_refresh_token ? 0 : 1;

				continue;
			}

			// A transport failure: signed in, tokens untouched, retry 30 seconds after
			// completion.
			REQUIRE_FALSE(outcome->succeeded);
			REQUIRE(outcome->retryable);
			REQUIRE(token_manager.state() == authentication_state::signed_in);
			REQUIRE(describe_tokens(token_manager) == tokens_before);
			REQUIRE(token_manager.scheduled_refresh_time() == exchange.completed + refresh_retry_delay);

			if (clock.now < access_token_expires_at) {
				REQUIRE(token_manager.usable_access_token()->reveal() == current.access_token);
				REQUIRE(token_manager.usable_id_token()->reveal() == current.id_token);
				++coverage.failures_before_expiry;
			} else {
				// Past expiry neither token is served, and the retries continue.
				REQUIRE_FALSE(token_manager.usable_access_token().has_value());
				REQUIRE_FALSE(token_manager.usable_id_token().has_value());
				++coverage.failures_past_expiry;
			}

			previous_attempt_was_a_transport_failure = true;
			++failures_in_a_row;
			++coverage.transport_failures;
			coverage.consecutive_failures += failures_in_a_row > 1 ? 1 : 0;
		}
	}

}

TEST_CASE("Property 38: a transport failure keeps the session and spaces the retries", "[auth][token_manager][property]")
{
	PropertyCoverage coverage;

	for (std::uint64_t seed = 1; seed <= sequence_count; ++seed) {
		run_sequence(seed, coverage);
	}

	// Coverage guard: every shape of sequence the property names occurred.
	REQUIRE(coverage.sequences == sequence_count);
	REQUIRE(coverage.transport_failures > 0);
	REQUIRE(coverage.instant_failures > 0);
	REQUIRE(coverage.failures_slower_than_the_retry_delay > 0);
	REQUIRE(coverage.failures_before_expiry > 0);
	REQUIRE(coverage.failures_past_expiry > 0);
	REQUIRE(coverage.consecutive_failures > 0);
	REQUIRE(coverage.early_polls > 0);
	REQUIRE(coverage.late_wakes > 0);
	REQUIRE(coverage.successes > 0);
	REQUIRE(coverage.successes_without_new_refresh_token > 0);
	REQUIRE(coverage.refusals > 0);
	REQUIRE(coverage.refusals_after_failures > 0);
	REQUIRE(coverage.unanswered_failures > 0);
	REQUIRE(coverage.server_error_failures > 0);
	REQUIRE(coverage.throttled_failures > 0);
	REQUIRE(coverage.unavailable_answers_carrying_an_error > 0);
}
