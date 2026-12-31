// Reading the token endpoint's body into `token_endpoint_response` (requirement 29.10).
//
// What `ui/cef_token_endpoint.cpp` calls inside `OnRequestComplete`. These cases pin down
// that the fields the Token Manager reads are taken from the top level of the object only,
// that a body which is not a whole JSON object yields the status and no tokens, and that
// the body is cleared once it has been read.
//
// Needs nlohmann/json, which the suite links only when the toolchain has it, so the cases
// are guarded the way tests/ui/bridge_parsing_test.cpp guards its own.
#include <catch2/catch_test_macros.hpp>

#if __has_include(<nlohmann/json.hpp>)

#include <string>

#include <auth/token_endpoint_response_reading.h>
#include <auth/token_manager.h>

using sesh_ai::auth::maximum_token_endpoint_response_body_bytes;
using sesh_ai::auth::read_token_endpoint_response;
using sesh_ai::auth::token_endpoint_response;
using sesh_ai::auth::TokenEndpointResponseBody;

namespace
{
	token_endpoint_response read(int http_status_code, const std::string& text)
	{
		TokenEndpointResponseBody body;
		body.append(text.data(), text.size());

		return read_token_endpoint_response(http_status_code, body);
	}

	bool holds_no_token(const token_endpoint_response& response)
	{
		return response.access_token.empty() && response.id_token.empty() && response.refresh_token.empty();
	}
}

TEST_CASE("A token response is read into its fields", "[auth][token_endpoint_response_reading]")
{
	const token_endpoint_response response = read(
		200,
		R"({"access_token":"access","id_token":"identity","refresh_token":"refresh","expires_in":3600,"token_type":"Bearer"})");

	CHECK(response.transport_succeeded);
	CHECK(response.http_status_code == 200);
	CHECK(response.access_token.reveal() == "access");
	CHECK(response.id_token.reveal() == "identity");
	CHECK(response.refresh_token.reveal() == "refresh");
	CHECK(response.expires_in_seconds == 3600);
	CHECK(response.token_type == "Bearer");
	CHECK(response.error.empty());
}

TEST_CASE("A refusal is read into the error and its description", "[auth][token_endpoint_response_reading]")
{
	const token_endpoint_response response = read(
		400,
		R"({"error":"invalid_grant","error_description":"Refresh Token has expired"})");

	CHECK(response.transport_succeeded);
	CHECK(response.http_status_code == 400);
	CHECK(response.error == "invalid_grant");
	CHECK(response.error_description == "Refresh Token has expired");
	CHECK(holds_no_token(response));
}

TEST_CASE("A body delivered in pieces is read as a whole", "[auth][token_endpoint_response_reading]")
{
	const std::string text = R"({"access_token":"access","expires_in":60})";
	TokenEndpointResponseBody body;

	for (const char character : text)
	{
		body.append(&character, 1);
	}

	const token_endpoint_response response = read_token_endpoint_response(200, body);

	CHECK(response.access_token.reveal() == "access");
	CHECK(response.expires_in_seconds == 60);
	CHECK(body.text().empty());
}

TEST_CASE("Only top-level fields are read", "[auth][token_endpoint_response_reading]")
{
	const token_endpoint_response response = read(
		200,
		R"({"nested":{"access_token":"inner"},"list":["error"],"access_token":"outer","expires_in":5})");

	CHECK(response.access_token.reveal() == "outer");
	CHECK(response.error.empty());
	CHECK(response.expires_in_seconds == 5);
}

TEST_CASE("A body that is not a whole JSON object yields the status and no tokens", "[auth][token_endpoint_response_reading]")
{
	for (const char* text : {
			 R"({"access_token":"access","refresh_token":"refr)",
			 R"(["access_token","access"])",
			 R"("access")",
			 R"({"access_token":"access"} trailing)",
			 "",
			 "<html>Bad Gateway</html>"})
	{
		const token_endpoint_response response = read(502, text);

		CHECK(response.transport_succeeded);
		CHECK(response.http_status_code == 502);
		CHECK(holds_no_token(response));
		CHECK(response.error.empty());
	}
}

TEST_CASE("A body over the cap is not read", "[auth][token_endpoint_response_reading]")
{
	const std::string prefix = R"({"access_token":"access","padding":")";
	const std::string text = prefix + std::string(maximum_token_endpoint_response_body_bytes, 'x') + R"("})";

	TokenEndpointResponseBody body;
	body.append(text.data(), text.size());

	CHECK(body.overflowed());
	CHECK(body.text().empty());

	const token_endpoint_response response = read_token_endpoint_response(200, body);

	CHECK(response.transport_succeeded);
	CHECK(response.http_status_code == 200);
	CHECK(holds_no_token(response));
}

TEST_CASE("Reading clears the body", "[auth][token_endpoint_response_reading]")
{
	TokenEndpointResponseBody body;
	const std::string text = R"({"access_token":"access"})";
	body.append(text.data(), text.size());

	REQUIRE(body.text() == text);

	(void)read_token_endpoint_response(200, body);

	CHECK(body.text().empty());
}

#else

TEST_CASE("Reading the token endpoint's body needs nlohmann/json", "[auth][token_endpoint_response_reading]")
{
	SUCCEED(
		"nlohmann/json is not on the include path, so the token response reader cannot be driven "
		"here. The library build always has it.");
}

#endif
