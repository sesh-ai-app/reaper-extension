// The token exchange completion slot — requirement 29.9's "exactly once", without CEF.
//
// Three things can complete an exchange: the CEF response, the 15-second timeout, and the
// teardown cancel. These cases pin down that the first one for the current identifier is
// the one handed to the waiter, that everything else is discarded with its tokens cleared,
// and that a completion from another thread wakes a waiter that is already asleep.
#include <chrono>
#include <thread>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include <auth/secret_string.h>
#include <auth/token_exchange_completion_slot.h>
#include <auth/token_manager.h>

#include "authentication_test_doubles.h"

using sesh_ai::auth::secret_string;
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
}

TEST_CASE("The first completion of an exchange is the one the waiter receives", "[auth][token_exchange_completion_slot]")
{
	ManualClock clock;
	TokenExchangeCompletionSlot slot{clock.reader()};

	const token_exchange_identifier identifier = slot.begin_exchange();

	REQUIRE(slot.complete_with_response(identifier, answered_response()));

	const token_exchange_completion completion = slot.wait_for_completion(identifier);

	CHECK(completion.source == token_exchange_completion_source::response);
	CHECK(completion.response.transport_succeeded);
	CHECK(completion.response.http_status_code == 200);
	CHECK(completion.response.access_token.reveal() == example_access_token);
}

TEST_CASE("A completion after the first is discarded with its tokens cleared", "[auth][token_exchange_completion_slot]")
{
	ManualClock clock;
	TokenExchangeCompletionSlot slot{clock.reader()};

	const token_exchange_identifier identifier = slot.begin_exchange();

	SECTION("A second response")
	{
		REQUIRE(slot.complete_with_response(identifier, answered_response()));

		token_endpoint_response late_response = answered_response();
		CHECK_FALSE(slot.complete_with_response(identifier, std::move(late_response)));
		CHECK(holds_no_token(late_response));

		CHECK(slot.wait_for_completion(identifier).source == token_exchange_completion_source::response);
	}

	SECTION("A response after the timeout")
	{
		clock.advance(token_exchange_timeout);
		REQUIRE(slot.complete_if_past_deadline(identifier));

		token_endpoint_response late_response = answered_response();
		CHECK_FALSE(slot.complete_with_response(identifier, std::move(late_response)));
		CHECK(holds_no_token(late_response));

		const token_exchange_completion completion = slot.wait_for_completion(identifier);
		CHECK(completion.source == token_exchange_completion_source::timeout);
		CHECK_FALSE(completion.response.transport_succeeded);
	}

	SECTION("A response after the completion was already taken")
	{
		REQUIRE(slot.complete_with_response(identifier, answered_response()));
		REQUIRE(slot.wait_for_completion(identifier).source == token_exchange_completion_source::response);

		token_endpoint_response late_response = answered_response();
		CHECK_FALSE(slot.complete_with_response(identifier, std::move(late_response)));
		CHECK(holds_no_token(late_response));
	}
}

TEST_CASE("A completion for an earlier exchange's identifier is discarded", "[auth][token_exchange_completion_slot]")
{
	ManualClock clock;
	TokenExchangeCompletionSlot slot{clock.reader()};

	const token_exchange_identifier timed_out_identifier = slot.begin_exchange();
	clock.advance(token_exchange_timeout);
	REQUIRE(slot.wait_for_completion(timed_out_identifier).source == token_exchange_completion_source::timeout);

	const token_exchange_identifier current_identifier = slot.begin_exchange();
	REQUIRE(current_identifier != timed_out_identifier);

	token_endpoint_response late_response = answered_response();
	CHECK_FALSE(slot.complete_with_response(timed_out_identifier, std::move(late_response)));
	CHECK(holds_no_token(late_response));

	// The current exchange is still open, and its own answer is the one that counts.
	REQUIRE(slot.complete_with_response(current_identifier, answered_response()));
	CHECK(slot.wait_for_completion(current_identifier).source == token_exchange_completion_source::response);
}

TEST_CASE("Reaching the deadline completes the exchange as a transport failure", "[auth][token_exchange_completion_slot]")
{
	ManualClock clock;
	TokenExchangeCompletionSlot slot{clock.reader()};

	const token_exchange_identifier identifier = slot.begin_exchange();

	clock.advance(token_exchange_timeout - std::chrono::seconds{1});
	CHECK_FALSE(slot.complete_if_past_deadline(identifier));

	clock.advance(std::chrono::seconds{1});
	const token_exchange_completion completion = slot.wait_for_completion(identifier);

	CHECK(completion.source == token_exchange_completion_source::timeout);
	CHECK_FALSE(completion.response.transport_succeeded);
	CHECK(holds_no_token(completion.response));
}

TEST_CASE("The teardown cancel completes the exchange as a transport failure", "[auth][token_exchange_completion_slot]")
{
	ManualClock clock;
	TokenExchangeCompletionSlot slot{clock.reader()};

	SECTION("An exchange pending when teardown cancels")
	{
		const token_exchange_identifier identifier = slot.begin_exchange();
		slot.cancel_for_teardown();

		token_endpoint_response late_response = answered_response();
		CHECK_FALSE(slot.complete_with_response(identifier, std::move(late_response)));
		CHECK(holds_no_token(late_response));

		const token_exchange_completion completion = slot.wait_for_completion(identifier);
		CHECK(completion.source == token_exchange_completion_source::teardown_cancel);
		CHECK_FALSE(completion.response.transport_succeeded);
	}

	SECTION("An exchange begun after teardown cancelled does not wait")
	{
		slot.cancel_for_teardown();
		const token_exchange_identifier identifier = slot.begin_exchange();

		const token_exchange_completion completion = slot.wait_for_completion(identifier);
		CHECK(completion.source == token_exchange_completion_source::teardown_cancel);
		CHECK_FALSE(completion.response.transport_succeeded);
	}
}

TEST_CASE("A completion from another thread wakes the waiting worker", "[auth][token_exchange_completion_slot]")
{
	// The real steady clock, so a missed wake would surface as a 15-second timeout
	// completion rather than as a hang.
	TokenExchangeCompletionSlot slot;

	const token_exchange_identifier identifier = slot.begin_exchange();

	std::thread cef_user_interface_thread{[&slot, identifier] {
		std::this_thread::sleep_for(std::chrono::milliseconds{50});
		slot.complete_with_response(identifier, answered_response());
	}};

	const token_exchange_completion completion = slot.wait_for_completion(identifier);
	cef_user_interface_thread.join();

	CHECK(completion.source == token_exchange_completion_source::response);
	CHECK(completion.response.access_token.reveal() == example_access_token);
}
