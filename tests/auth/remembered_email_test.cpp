// The remembered sign-in email's validation, the base64url decoder, and reading the
// `email` claim out of an ID token (requirement 17.16).

#include <optional>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include <auth/base64_url.h>
#include <auth/remembered_email.h>

using sesh_ai::auth::base64_url_decode;
using sesh_ai::auth::base64_url_encode;
using sesh_ai::auth::maximum_remembered_email_length;
using sesh_ai::auth::validated_remembered_email;

TEST_CASE("an address that looks like an email is kept unchanged", "[auth][remembered_email]")
{
	CHECK(validated_remembered_email("producer@example.com") == std::optional<std::string>{"producer@example.com"});
	CHECK(validated_remembered_email("first.last+sesh@studio.example.co.uk").has_value());
	CHECK(validated_remembered_email("a@b.c").has_value());

	const std::string longest = std::string(maximum_remembered_email_length - 12, 'a') + "@example.com";

	REQUIRE(longest.size() == maximum_remembered_email_length);
	CHECK(validated_remembered_email(longest).has_value());
}

TEST_CASE("a stored value that is not a usable email is dropped", "[auth][remembered_email]")
{
	CHECK_FALSE(validated_remembered_email("").has_value());
	CHECK_FALSE(validated_remembered_email("producer").has_value());
	CHECK_FALSE(validated_remembered_email("@example.com").has_value());
	CHECK_FALSE(validated_remembered_email("producer@").has_value());
	CHECK_FALSE(validated_remembered_email("producer@localhost").has_value());
	CHECK_FALSE(validated_remembered_email("producer@.example").has_value());
	CHECK_FALSE(validated_remembered_email("producer@example.").has_value());
	CHECK_FALSE(validated_remembered_email("two@at@example.com").has_value());
	CHECK_FALSE(validated_remembered_email("pro ducer@example.com").has_value());
	CHECK_FALSE(validated_remembered_email("producer@example.com\n[other]").has_value());
	CHECK_FALSE(validated_remembered_email(std::string{"producer@exa\0mple.com", 21}).has_value());
	CHECK_FALSE(validated_remembered_email("producer@example.com\x7f").has_value());
	CHECK_FALSE(validated_remembered_email("tab\t@example.com").has_value());

	const std::string too_long = std::string(maximum_remembered_email_length - 11, 'a') + "@example.com";

	REQUIRE(too_long.size() == maximum_remembered_email_length + 1);
	CHECK_FALSE(validated_remembered_email(too_long).has_value());
}

TEST_CASE("base64url decoding reverses encoding, with or without padding", "[auth][base64_url]")
{
	for (const std::string original : {"", "f", "fo", "foo", "foob", "fooba", "foobar", "\xff\xfe\x00?>"}) {
		const std::string encoded =
			base64_url_encode(reinterpret_cast<const unsigned char*>(original.data()), original.size());

		REQUIRE(base64_url_decode(encoded) == std::optional<std::string>{original});
	}

	CHECK(base64_url_decode("Zm9vYg==") == std::optional<std::string>{"foob"});
	CHECK(base64_url_decode("-_8") == std::optional<std::string>{"\xfb\xff"});
}

TEST_CASE("base64url decoding refuses characters outside the alphabet and impossible lengths", "[auth][base64_url]")
{
	CHECK_FALSE(base64_url_decode("Zm9v+g").has_value());
	CHECK_FALSE(base64_url_decode("Zm9v/g").has_value());
	CHECK_FALSE(base64_url_decode("Zm 9v").has_value());
	CHECK_FALSE(base64_url_decode("Zm9vY").has_value());
}

#if __has_include(<nlohmann/json.hpp>)

#include <string_view>

#include <auth/id_token_email_claim.h>
#include <auth/secret_string.h>

using sesh_ai::auth::email_claim_from_id_token;
using sesh_ai::auth::secret_string;

namespace
{
	std::string base64_url_of(std::string_view text)
	{
		return base64_url_encode(reinterpret_cast<const unsigned char*>(text.data()), text.size());
	}

	// A JWT with the given payload and a signature that is not checked.
	std::string id_token_with_payload(std::string_view payload_json)
	{
		return base64_url_of(R"({"alg":"RS256","kid":"test"})") + "." + base64_url_of(payload_json) + ".c2lnbmF0dXJl";
	}
}

TEST_CASE("the email claim is read from the ID token's payload", "[auth][remembered_email]")
{
	const secret_string id_token{id_token_with_payload(
		R"({"sub":"0b6c1d2e","email":"producer@example.com","cognito:username":"0b6c1d2e","email_verified":true})"
	)};

	CHECK(email_claim_from_id_token(id_token) == std::optional<std::string>{"producer@example.com"});
}

TEST_CASE("an ID token without a usable email claim gives nothing", "[auth][remembered_email]")
{
	// `cognito:username` is not a fallback: in an email-as-username pool it is the `sub`.
	CHECK_FALSE(email_claim_from_id_token(id_token_with_payload(R"({"cognito:username":"0b6c1d2e"})")).has_value());
	CHECK_FALSE(email_claim_from_id_token(id_token_with_payload(R"({"email":42})")).has_value());
	CHECK_FALSE(email_claim_from_id_token(id_token_with_payload(R"({"email":"not an email"})")).has_value());
	CHECK_FALSE(email_claim_from_id_token(id_token_with_payload(R"(["producer@example.com"])")).has_value());
	CHECK_FALSE(email_claim_from_id_token(id_token_with_payload("not json")).has_value());
	CHECK_FALSE(email_claim_from_id_token(std::string_view{"only.two"}).has_value());
	CHECK_FALSE(email_claim_from_id_token(std::string_view{"a.b.c.d"}).has_value());
	CHECK_FALSE(email_claim_from_id_token(std::string_view{"header.$$$.signature"}).has_value());
	CHECK_FALSE(email_claim_from_id_token(secret_string{}).has_value());
}

#endif
