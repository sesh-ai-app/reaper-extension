// Property 39: Token exchange — completed exactly once.
//
// *For any* ordering of a CEF response, the 15-second timeout, and a teardown cancel for
// one token request, the Token Manager receives exactly one completion for it. It is a
// transport failure unless the response came first. Any completion after the first, and
// any completion for an earlier request's identifier, is discarded without reaching the
// Token Manager.
//
// `token_exchange_completion_slot_test.cpp` beside this file has the chosen examples.
// This file quantifies over the orderings, in two ways:
//
//   - **Every sequence, enumerated.** Each sequence of up to five events drawn from the
//     current exchange's response, a response for an earlier exchange's identifier, the
//     timeout, and the teardown cancel, with repeats, and with the worker's wait placed
//     after every prefix that holds at least one completion. A model says which event
//     completes the exchange, and every call's answer, the waiter's completion, and every
//     discarded token set is checked against it. The sweep counts what it generated and
//     asserts the count, so a sweep that stopped enumerating cannot pass vacuously.
//   - **Real threads, racing.** The response, the timeout, the cancel, and a stale
//     response each on their own thread, released together against a waiting worker,
//     many times over. Whichever wins, exactly one completion is accepted and it is the
//     one the worker receives.
//
// Catch2 in this build has no generator library, so the space is enumerated whole, as in
// tests/daw/undo_manager_property_test.cpp.
//
// **Validates: Requirements 29.9**
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <auth/secret_string.h>
#include <auth/token_exchange_completion_slot.h>
#include <auth/token_manager.h>

#include "authentication_test_doubles.h"

using sesh_ai::auth::clock_reader;
using sesh_ai::auth::secret_string;
using sesh_ai::auth::steady_clock;
using sesh_ai::auth::token_endpoint_response;
using sesh_ai::auth::token_exchange_completion;
using sesh_ai::auth::token_exchange_completion_source;
using sesh_ai::auth::token_exchange_identifier;
using sesh_ai::auth::token_exchange_timeout;
using sesh_ai::auth::TokenExchangeCompletionSlot;
using sesh_ai::tests::example_access_token;
using sesh_ai::tests::example_id_token;
using sesh_ai::tests::example_refresh_token;
using sesh_ai::tests::ManualClock;

namespace
{
	enum class exchange_event
	{
		current_response,
		stale_response,
		timeout,
		teardown_cancel
	};

	constexpr exchange_event every_event[] = {
		exchange_event::current_response,
		exchange_event::stale_response,
		exchange_event::timeout,
		exchange_event::teardown_cancel,
	};

	constexpr std::size_t maximum_sequence_length = 5;

	token_endpoint_response answered_response()
	{
		token_endpoint_response response;

		response.transport_succeeded = true;
		response.http_status_code = 200;
		response.access_token = secret_string{example_access_token};
		response.id_token = secret_string{example_id_token};
		response.refresh_token = secret_string{example_refresh_token};
		response.expires_in_seconds = 3600;
		response.token_type = "Bearer";

		return response;
	}

	bool holds_no_token(const token_endpoint_response& response)
	{
		return response.access_token.empty() && response.id_token.empty() && response.refresh_token.empty();
	}

	bool completes_the_current_exchange(exchange_event event)
	{
		return event != exchange_event::stale_response;
	}

	token_exchange_completion_source source_of(exchange_event event)
	{
		switch (event)
		{
			case exchange_event::current_response: return token_exchange_completion_source::response;
			case exchange_event::timeout: return token_exchange_completion_source::timeout;
			case exchange_event::teardown_cancel:
			case exchange_event::stale_response: break;
		}

		return token_exchange_completion_source::teardown_cancel;
	}

	// A slot with one earlier exchange already timed out and taken, so a stale
	// identifier exists, and a current exchange begun after it.
	struct exchange_under_test
	{
		ManualClock clock;
		TokenExchangeCompletionSlot slot{clock.reader()};
		token_exchange_identifier stale_identifier = 0;
		token_exchange_identifier current_identifier = 0;

		exchange_under_test()
		{
			stale_identifier = slot.begin_exchange();
			clock.advance(token_exchange_timeout);
			slot.complete_if_past_deadline(stale_identifier);
			(void)slot.wait_for_completion(stale_identifier);
			current_identifier = slot.begin_exchange();
		}
	};

	// Applies one event, and checks the slot's answer against the model: an event that
	// completes the current exchange is accepted only when nothing completed it first,
	// and a discarded response has had its tokens cleared.
	void apply_and_check(exchange_under_test& exchange, exchange_event event, std::optional<exchange_event>& first_completion)
	{
		const bool already_completed = first_completion.has_value();

		switch (event)
		{
			case exchange_event::current_response:
			case exchange_event::stale_response:
			{
				const token_exchange_identifier identifier = event == exchange_event::current_response
					? exchange.current_identifier
					: exchange.stale_identifier;
				token_endpoint_response response = answered_response();

				const bool accepted = exchange.slot.complete_with_response(identifier, std::move(response));
				const bool expected = event == exchange_event::current_response && !already_completed;

				CHECK(accepted == expected);
				CHECK(holds_no_token(response));
				break;
			}

			case exchange_event::timeout:
			{
				exchange.clock.advance(token_exchange_timeout);

				CHECK(exchange.slot.complete_if_past_deadline(exchange.current_identifier) == !already_completed);
				break;
			}

			case exchange_event::teardown_cancel:
				exchange.slot.cancel_for_teardown();
				break;
		}

		if (!already_completed && completes_the_current_exchange(event))
		{
			first_completion = event;
		}
	}

	void check_the_one_completion(const token_exchange_completion& completion, exchange_event first_completion)
	{
		CHECK(completion.source == source_of(first_completion));

		if (first_completion == exchange_event::current_response)
		{
			CHECK(completion.response.transport_succeeded);
			CHECK(completion.response.access_token.reveal() == example_access_token);
		}
		else
		{
			CHECK_FALSE(completion.response.transport_succeeded);
			CHECK(holds_no_token(completion.response));
		}
	}

	// A clock several threads can read while one moves it.
	class AtomicClock
	{
	public:
		clock_reader reader()
		{
			return [this] { return origin_ + std::chrono::nanoseconds{offset_.load()}; };
		}

		void advance(std::chrono::nanoseconds amount) { offset_.fetch_add(amount.count()); }

	private:
		steady_clock::time_point origin_ = steady_clock::time_point{} + std::chrono::hours{24};
		std::atomic<std::int64_t> offset_{0};
	};
}

TEST_CASE("Property 39: every ordering of completions yields exactly one", "[auth][token_exchange_completion_slot][property]")
{
	std::vector<std::vector<exchange_event>> sequences{{}};
	std::vector<std::vector<exchange_event>> frontier{{}};

	for (std::size_t length = 1; length <= maximum_sequence_length; ++length)
	{
		std::vector<std::vector<exchange_event>> extended;

		for (const std::vector<exchange_event>& prefix : frontier)
		{
			for (const exchange_event event : every_event)
			{
				std::vector<exchange_event> sequence = prefix;
				sequence.push_back(event);
				extended.push_back(sequence);
			}
		}

		sequences.insert(sequences.end(), extended.begin(), extended.end());
		frontier = std::move(extended);
	}

	std::size_t runs = 0;

	for (const std::vector<exchange_event>& sequence : sequences)
	{
		// The wait goes after event `wait_after - 1`, for every split whose prefix holds a
		// completion. Before that the worker would block on a real 15-second wait.
		for (std::size_t wait_after = 1; wait_after <= sequence.size(); ++wait_after)
		{
			std::optional<exchange_event> first_completion;
			exchange_under_test exchange;

			for (std::size_t index = 0; index < wait_after; ++index)
			{
				apply_and_check(exchange, sequence[index], first_completion);
			}

			if (!first_completion.has_value())
			{
				continue;
			}

			++runs;

			const token_exchange_completion completion = exchange.slot.wait_for_completion(exchange.current_identifier);
			check_the_one_completion(completion, *first_completion);

			for (std::size_t index = wait_after; index < sequence.size(); ++index)
			{
				apply_and_check(exchange, sequence[index], first_completion);
			}

			// The Token Manager asking again receives no second completion.
			const token_exchange_completion again = exchange.slot.wait_for_completion(exchange.current_identifier);
			CHECK_FALSE(again.response.transport_succeeded);
			CHECK(holds_no_token(again.response));
		}
	}

	// 1 + 4 + 16 + 64 + 256 + 1024 sequences, counting the empty one. Their splits number
	// the sum of length times 4^length, 6372, less the 453 whose prefix is stale
	// responses alone.
	CHECK(sequences.size() == 1365);
	CHECK(runs == 5919);
}

TEST_CASE("Property 39: racing completions on real threads yield exactly one", "[auth][token_exchange_completion_slot][property]")
{
	constexpr int iterations = 300;
	int response_wins = 0;
	int timeout_wins = 0;
	int cancel_wins = 0;

	for (int iteration = 0; iteration < iterations; ++iteration)
	{
		AtomicClock clock;
		TokenExchangeCompletionSlot slot{clock.reader()};

		const token_exchange_identifier stale_identifier = slot.begin_exchange();
		const token_exchange_identifier current_identifier = slot.begin_exchange();

		std::atomic<bool> released{false};
		std::atomic<bool> response_accepted{false};
		std::atomic<bool> timeout_accepted{false};
		std::atomic<bool> stale_accepted{false};
		std::atomic<bool> discarded_response_held_tokens{false};

		const auto wait_for_release = [&released] {
			while (!released.load())
			{
				std::this_thread::yield();
			}
		};

		std::thread response_thread{[&] {
			wait_for_release();
			token_endpoint_response response = answered_response();
			const bool accepted = slot.complete_with_response(current_identifier, std::move(response));
			response_accepted.store(accepted);
			if (!accepted && !holds_no_token(response))
			{
				discarded_response_held_tokens.store(true);
			}
		}};

		std::thread stale_thread{[&] {
			wait_for_release();
			token_endpoint_response response = answered_response();
			stale_accepted.store(slot.complete_with_response(stale_identifier, std::move(response)));
			if (!holds_no_token(response))
			{
				discarded_response_held_tokens.store(true);
			}
		}};

		std::thread timeout_thread{[&] {
			wait_for_release();
			clock.advance(token_exchange_timeout);
			timeout_accepted.store(slot.complete_if_past_deadline(current_identifier));
		}};

		std::thread cancel_thread{[&] {
			wait_for_release();
			slot.cancel_for_teardown();
		}};

		released.store(true);

		const token_exchange_completion completion = slot.wait_for_completion(current_identifier);

		response_thread.join();
		stale_thread.join();
		timeout_thread.join();
		cancel_thread.join();

		const token_exchange_completion again = slot.wait_for_completion(current_identifier);

		REQUIRE_FALSE(stale_accepted.load());
		REQUIRE_FALSE(discarded_response_held_tokens.load());
		REQUIRE_FALSE((response_accepted.load() && timeout_accepted.load()));
		REQUIRE(response_accepted.load() == (completion.source == token_exchange_completion_source::response));
		REQUIRE((!timeout_accepted.load() || completion.source == token_exchange_completion_source::timeout));
		REQUIRE(completion.response.transport_succeeded == (completion.source == token_exchange_completion_source::response));
		REQUIRE_FALSE(again.response.transport_succeeded);
		REQUIRE(holds_no_token(again.response));

		switch (completion.source)
		{
			case token_exchange_completion_source::response: ++response_wins; break;
			case token_exchange_completion_source::timeout: ++timeout_wins; break;
			case token_exchange_completion_source::teardown_cancel: ++cancel_wins; break;
		}
	}

	CHECK(response_wins + timeout_wins + cancel_wins == iterations);
}
