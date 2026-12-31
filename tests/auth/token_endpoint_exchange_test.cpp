// The CEF Token Endpoint's decisions, driven without CEF (requirements 17.4, 29.9, 29.10).
//
// `ui/cef_token_endpoint.cpp` cannot be compiled here, so these cases cover what it hands
// to `auth/token_endpoint_exchange.h`: the form body, the log line, and the exchange over
// the completion slot with a recorder standing in for `CefPostTask`.
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <auth/secret_string.h>
#include <auth/token_endpoint_exchange.h>
#include <auth/token_exchange_completion_slot.h>
#include <auth/token_manager.h>

#include "authentication_test_doubles.h"

using sesh_ai::auth::exchange_through_completion_slot;
using sesh_ai::auth::secret_string;
using sesh_ai::auth::token_endpoint_request;
using sesh_ai::auth::token_endpoint_request_body;
using sesh_ai::auth::token_endpoint_response;
using sesh_ai::auth::token_exchange_completed_log_entry;
using sesh_ai::auth::token_exchange_completion;
using sesh_ai::auth::token_exchange_completion_source;
using sesh_ai::auth::token_exchange_identifier;
using sesh_ai::auth::token_exchange_log_entry;
using sesh_ai::auth::token_grant;
using sesh_ai::auth::TokenExchangeCompletionSlot;
using sesh_ai::tests::example_access_token;
using sesh_ai::tests::example_id_token;
using sesh_ai::tests::example_refresh_token;
using sesh_ai::tests::ManualClock;

namespace
{
	constexpr char example_authorization_code[] = "AUTHORIZATION.CODE.must.never.be.logged";
	constexpr char example_code_verifier[] = "CODE-VERIFIER_must~never.be.logged";
	constexpr char example_error_description[] = "DESCRIPTION.must.never.be.logged";

	token_endpoint_request authorization_code_request()
	{
		token_endpoint_request request;

		request.token_endpoint = "https://login.example.invalid/oauth2/token";
		request.client_id = "example-app-client-id";
		request.grant = token_grant::authorization_code;
		request.redirect_uri = "https://extension.example.invalid/signed-in";
		request.authorization_code = secret_string{example_authorization_code};
		request.code_verifier = secret_string{example_code_verifier};

		return request;
	}

	token_endpoint_request refresh_request()
	{
		token_endpoint_request request;

		request.token_endpoint = "https://login.example.invalid/oauth2/token";
		request.client_id = "example-app-client-id";
		request.grant = token_grant::refresh_token;
		request.refresh_token = secret_string{example_refresh_token};

		return request;
	}

	token_endpoint_response answered_response(int http_status_code = 200)
	{
		token_endpoint_response response;

		response.transport_succeeded = true;
		response.http_status_code = http_status_code;
		response.access_token = secret_string{example_access_token};
		response.id_token = secret_string{example_id_token};
		response.refresh_token = secret_string{example_refresh_token};
		response.expires_in_seconds = 3600;
		response.token_type = "Bearer";

		return response;
	}

	bool mentions_secret(const std::string& line)
	{
		for (const char* secret : {example_access_token, example_id_token, example_refresh_token,
				 example_authorization_code, example_code_verifier, example_error_description})
		{
			if (line.find(secret) != std::string::npos)
			{
				return true;
			}
		}

		return false;
	}

	// Stands in for `CefPostTask`. When `answer` is set it completes the slot at once, as
	// the request client would on CEF's UI thread.
	struct RecordingPoster
	{
		explicit RecordingPoster(TokenExchangeCompletionSlot& completion_slot)
			: slot{completion_slot}
		{
		}

		TokenExchangeCompletionSlot& slot;
		bool accept_post = true;
		bool answer = true;
		int answer_status = 200;
		std::vector<std::string> posted_bodies;
		std::vector<std::string> posted_endpoints;

		bool operator()(token_exchange_identifier identifier, const std::string& token_endpoint, const secret_string& body)
		{
			posted_endpoints.push_back(token_endpoint);
			posted_bodies.push_back(body.reveal());

			if (!accept_post)
			{
				return false;
			}

			if (answer)
			{
				slot.complete_with_response(identifier, answered_response(answer_status));
			}

			return true;
		}
	};
}

TEST_CASE("The authorization code grant posts the five form fields and no client secret", "[auth][token_endpoint_exchange]")
{
	const secret_string body = token_endpoint_request_body(authorization_code_request());

	CHECK(body.reveal()
		== "grant_type=authorization_code"
		   "&client_id=example-app-client-id"
		   "&code=AUTHORIZATION.CODE.must.never.be.logged"
		   "&redirect_uri=https%3A%2F%2Fextension.example.invalid%2Fsigned-in"
		   "&code_verifier=CODE-VERIFIER_must~never.be.logged");
	CHECK(body.reveal().find("client_secret") == std::string::npos);
}

TEST_CASE("The refresh grant posts only the grant, the client, and the refresh token", "[auth][token_endpoint_exchange]")
{
	const secret_string body = token_endpoint_request_body(refresh_request());

	CHECK(body.reveal()
		== "grant_type=refresh_token"
		   "&client_id=example-app-client-id"
		   "&refresh_token=REFRESH.TOKEN.MATERIAL.must.never.be.logged");
}

TEST_CASE("Form values are percent-encoded outside the unreserved characters", "[auth][token_endpoint_exchange]")
{
	token_endpoint_request request = refresh_request();
	request.refresh_token = secret_string{"a b&c=d+e/f%\xC3\xA9"};

	const secret_string body = token_endpoint_request_body(request);

	CHECK(body.reveal().substr(body.reveal().find("refresh_token=")) == "refresh_token=a%20b%26c%3Dd%2Be%2Ff%25%C3%A9");
}

TEST_CASE("The completed line names the grant, the status, and the error code only", "[auth][token_endpoint_exchange]")
{
	token_exchange_completion completion;
	completion.source = token_exchange_completion_source::response;
	completion.response = answered_response(400);
	completion.response.error = "invalid_grant";
	completion.response.error_description = example_error_description;

	const token_exchange_log_entry entry = token_exchange_completed_log_entry(token_grant::refresh_token, completion);

	CHECK(entry.reports_failure);
	CHECK(entry.line == "token exchange (refresh_token grant) answered with HTTP status 400, error 'invalid_grant'.");
	CHECK_FALSE(mentions_secret(entry.line));
}

TEST_CASE("A successful answer is logged without being reported as a failure", "[auth][token_endpoint_exchange]")
{
	token_exchange_completion completion;
	completion.source = token_exchange_completion_source::response;
	completion.response = answered_response();

	const token_exchange_log_entry entry = token_exchange_completed_log_entry(token_grant::authorization_code, completion);

	CHECK_FALSE(entry.reports_failure);
	CHECK(entry.line == "token exchange (authorization_code grant) answered with HTTP status 200.");
}

TEST_CASE("An error code that is not a plain word is described by its length", "[auth][token_endpoint_exchange]")
{
	token_exchange_completion completion;
	completion.source = token_exchange_completion_source::response;
	completion.response = answered_response(400);
	completion.response.error = std::string{"bad\nline "} + example_access_token;

	const token_exchange_log_entry entry = token_exchange_completed_log_entry(token_grant::refresh_token, completion);

	CHECK(entry.line.find('\n') == std::string::npos);
	CHECK(entry.line.find("<unrecognised error code, ") != std::string::npos);
	CHECK_FALSE(mentions_secret(entry.line));
}

TEST_CASE("The timeout, the teardown cancel, and an unanswered request each name themselves", "[auth][token_endpoint_exchange]")
{
	token_exchange_completion completion;
	completion.response.transport_succeeded = false;

	completion.source = token_exchange_completion_source::timeout;
	CHECK(token_exchange_completed_log_entry(token_grant::refresh_token, completion).line
		== "token exchange (refresh_token grant) timed out after 15 seconds. It fails as retryable.");

	completion.source = token_exchange_completion_source::teardown_cancel;
	CHECK(token_exchange_completed_log_entry(token_grant::refresh_token, completion).line
		== "token exchange (refresh_token grant) was cancelled at teardown. It fails as retryable.");

	completion.source = token_exchange_completion_source::response;
	const token_exchange_log_entry unanswered = token_exchange_completed_log_entry(token_grant::refresh_token, completion);
	CHECK(unanswered.reports_failure);
	CHECK(unanswered.line == "token exchange (refresh_token grant) got no answer from the token endpoint. It fails as retryable.");
}

TEST_CASE("With CEF not initialized the exchange fails as retryable without posting", "[auth][token_endpoint_exchange]")
{
	ManualClock clock;
	TokenExchangeCompletionSlot slot{clock.reader()};
	RecordingPoster poster{slot};
	std::vector<token_exchange_log_entry> entries;

	const token_endpoint_response response = exchange_through_completion_slot(
		refresh_request(), false, slot, poster, [&entries](const token_exchange_log_entry& entry) { entries.push_back(entry); });

	CHECK_FALSE(response.transport_succeeded);
	CHECK(poster.posted_bodies.empty());
	REQUIRE(entries.size() == 1);
	CHECK(entries.front().reports_failure);
	CHECK(entries.front().line == "token exchange (refresh_token grant) was not sent: CEF is not initialized. It fails as retryable.");
}

TEST_CASE("An answered exchange hands the response back and writes one line", "[auth][token_endpoint_exchange]")
{
	ManualClock clock;
	TokenExchangeCompletionSlot slot{clock.reader()};
	RecordingPoster poster{slot};
	std::vector<token_exchange_log_entry> entries;

	const token_endpoint_response response = exchange_through_completion_slot(
		authorization_code_request(), true, slot, poster, [&entries](const token_exchange_log_entry& entry) { entries.push_back(entry); });

	CHECK(response.transport_succeeded);
	CHECK(response.access_token.reveal() == example_access_token);
	REQUIRE(poster.posted_endpoints.size() == 1);
	CHECK(poster.posted_endpoints.front() == "https://login.example.invalid/oauth2/token");
	CHECK(poster.posted_bodies.front() == token_endpoint_request_body(authorization_code_request()).reveal());
	REQUIRE(entries.size() == 1);
	CHECK(entries.front().line == "token exchange (authorization_code grant) answered with HTTP status 200.");
	CHECK_FALSE(mentions_secret(entries.front().line));
}

TEST_CASE("A post CEF refuses completes at once as retryable", "[auth][token_endpoint_exchange]")
{
	ManualClock clock;
	TokenExchangeCompletionSlot slot{clock.reader()};
	RecordingPoster poster{slot};
	poster.accept_post = false;
	std::vector<token_exchange_log_entry> entries;

	const token_endpoint_response response = exchange_through_completion_slot(
		refresh_request(), true, slot, poster, [&entries](const token_exchange_log_entry& entry) { entries.push_back(entry); });

	CHECK_FALSE(response.transport_succeeded);
	REQUIRE(entries.size() == 1);
	CHECK(entries.front().line
		== "token exchange (refresh_token grant) was not sent: the request could not be posted to CEF's UI thread. It fails as retryable.");
}

TEST_CASE("An exchange begun after the teardown cancel completes as the cancel", "[auth][token_endpoint_exchange]")
{
	ManualClock clock;
	TokenExchangeCompletionSlot slot{clock.reader()};
	RecordingPoster poster{slot};
	std::vector<token_exchange_log_entry> entries;

	slot.cancel_for_teardown();

	const token_endpoint_response response = exchange_through_completion_slot(
		refresh_request(), true, slot, poster, [&entries](const token_exchange_log_entry& entry) { entries.push_back(entry); });

	CHECK_FALSE(response.transport_succeeded);
	CHECK(response.access_token.empty());
	REQUIRE(entries.size() == 1);
	CHECK(entries.front().line == "token exchange (refresh_token grant) was cancelled at teardown. It fails as retryable.");
}

TEST_CASE("An exchange nothing answers completes as the timeout", "[auth][token_endpoint_exchange]")
{
	ManualClock clock;
	TokenExchangeCompletionSlot slot{clock.reader()};
	RecordingPoster poster{slot};
	poster.answer = false;
	std::vector<token_exchange_log_entry> entries;

	// The clock is moved past the deadline from inside the post, which is after the
	// exchange began and before the worker waits, as the slot's header asks.
	const auto post_then_expire = [&poster, &clock](token_exchange_identifier identifier, const std::string& token_endpoint, const secret_string& body) {
		const bool posted = poster(identifier, token_endpoint, body);
		clock.advance(sesh_ai::auth::token_exchange_timeout);
		return posted;
	};

	const token_endpoint_response response = exchange_through_completion_slot(
		refresh_request(), true, slot, post_then_expire, [&entries](const token_exchange_log_entry& entry) { entries.push_back(entry); });

	CHECK_FALSE(response.transport_succeeded);
	REQUIRE(entries.size() == 1);
	CHECK(entries.front().line == "token exchange (refresh_token grant) timed out after 15 seconds. It fails as retryable.");
}
