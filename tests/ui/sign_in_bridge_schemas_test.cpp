// Schema tests for the two sign-in bridge schemas (task 37.3, requirements 30.1, 30.2):
// `bridge-messages/sign-in-state.schema.json` and `bridge-messages/panel-sign-in.schema.json`.
//
// Hand-written payloads, validated by the real `BundledSchemaValidator` against the
// vendored bundle, so each case is about the schema and not about the serialiser that
// normally writes the payload.
//
// Two of the cases task 37.3 lists are already covered exactly in
// `tests/ui/sign_in_view_test.cpp` (task 39.5) and are not repeated here:
//
//   - valid payloads for each of the seven states pass: "each of the seven states
//     serialises to a payload the schema accepts";
//   - an eighth problem entry is refused: "a sign-in payload that fails its schema is not
//     sent and is logged".
//
// What is added beside the second is its boundary: seven entries, the most the
// Extension Settings can report, pass.
//
// Needs the JSON dependencies. Without them this file compiles to nothing, like the schema
// cases in `sign_in_view_test.cpp`.
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <transport/schema_validator.h>

#include "sign_in_view_test_support.h"

#if SESH_AI_TESTS_SIGN_IN_VIEW_HAVE_REAL_SCHEMA_VALIDATION

using sesh_ai::tests::locate_sign_in_schema_directory;
using sesh_ai::tests::panel_sign_in_schema_path;
using sesh_ai::tests::sign_in_state_schema_path;

namespace {

	using Json = nlohmann::json;

	// The bundle, loaded once per test case.
	struct SchemaFixture {
		SchemaFixture()
		{
			const std::filesystem::path schema_directory = locate_sign_in_schema_directory();

			if (schema_directory.empty()) {
				SKIP("the vendored schema bundle is not reachable from this file's path.");
			}

			validator = std::make_unique<sesh_ai::transport::BundledSchemaValidator>(schema_directory.string());

			REQUIRE(validator->load().loaded);
		}

		bool accepts(std::string_view schema_path, const std::string& payload_text)
		{
			const Json payload = Json::parse(payload_text);

			return validator->validate_against<Json>(schema_path, payload).valid;
		}

		bool sign_in_state_accepts(const std::string& payload_text)
		{
			return accepts(sign_in_state_schema_path, payload_text);
		}

		std::unique_ptr<sesh_ai::transport::BundledSchemaValidator> validator;
	};

	const std::string one_problem{R"([{"kind":"missing","setting":"SESH_AI_COGNITO_CLIENT_ID"}])"};

	// The six states that are not `failed`, each with the problem list it may carry.
	const std::vector<std::string> states_other_than_failed{
		R"("state":"signedOut","settingProblems":[])",
		R"("state":"awaitingSignIn","settingProblems":[])",
		R"("state":"exchangingCode","settingProblems":[])",
		R"("state":"signedIn","settingProblems":[])",
		R"("state":"refreshing","settingProblems":[])",
		R"("state":"notConfigured","settingProblems":)" + one_problem,
	};

	// The six states that are not `notConfigured`, each otherwise valid.
	const std::vector<std::string> states_other_than_not_configured{
		R"("state":"signedOut")",
		R"("state":"awaitingSignIn")",
		R"("state":"exchangingCode")",
		R"("state":"signedIn")",
		R"("state":"refreshing")",
		R"("state":"failed","failureReason":"The sign-in page could not be opened.")",
	};

	std::string failed_with_reason(const std::string& reason)
	{
		return R"({"state":"failed","failureReason":")" + reason + R"(","settingProblems":[]})";
	}

	std::string not_configured_with(const std::string& problems)
	{
		return R"({"state":"notConfigured","settingProblems":)" + problems + "}";
	}

}

// ---------------------------------------------------------------------------
// sign-in-state.schema.json
// ---------------------------------------------------------------------------

TEST_CASE("sign-in-state refuses a failureReason outside failed", "[ui][bridge][schemas][sign_in_state]")
{
	SchemaFixture fixture;

	for (const std::string& state : states_other_than_failed) {
		const std::string without_reason = "{" + state + "}";
		const std::string with_reason = "{" + state + R"(,"failureReason":"Something went wrong."})";

		CAPTURE(with_reason);

		// The same payload passes without it, so the reason is what is refused.
		REQUIRE(fixture.sign_in_state_accepts(without_reason));
		CHECK_FALSE(fixture.sign_in_state_accepts(with_reason));
	}
}

TEST_CASE("sign-in-state refuses failed without a failureReason", "[ui][bridge][schemas][sign_in_state]")
{
	SchemaFixture fixture;

	CHECK_FALSE(fixture.sign_in_state_accepts(R"({"state":"failed","settingProblems":[]})"));
}

TEST_CASE("sign-in-state holds failureReason to 1 to 200 characters", "[ui][bridge][schemas][sign_in_state]")
{
	SchemaFixture fixture;

	CHECK_FALSE(fixture.sign_in_state_accepts(failed_with_reason("")));
	CHECK(fixture.sign_in_state_accepts(failed_with_reason("x")));
	CHECK(fixture.sign_in_state_accepts(failed_with_reason(std::string(200, 'x'))));
	CHECK_FALSE(fixture.sign_in_state_accepts(failed_with_reason(std::string(201, 'x'))));
}

TEST_CASE("sign-in-state refuses a problem list outside notConfigured", "[ui][bridge][schemas][sign_in_state]")
{
	SchemaFixture fixture;

	for (const std::string& state : states_other_than_not_configured) {
		const std::string with_empty_list = "{" + state + R"(,"settingProblems":[]})";
		const std::string with_a_problem = "{" + state + R"(,"settingProblems":)" + one_problem + "}";

		CAPTURE(with_a_problem);

		REQUIRE(fixture.sign_in_state_accepts(with_empty_list));
		CHECK_FALSE(fixture.sign_in_state_accepts(with_a_problem));
	}
}

TEST_CASE("sign-in-state refuses notConfigured with an empty problem list", "[ui][bridge][schemas][sign_in_state]")
{
	SchemaFixture fixture;

	CHECK_FALSE(fixture.sign_in_state_accepts(not_configured_with("[]")));
}

TEST_CASE("sign-in-state accepts seven problems, the most the settings can report", "[ui][bridge][schemas][sign_in_state]")
{
	SchemaFixture fixture;

	CHECK(fixture.sign_in_state_accepts(not_configured_with(
		R"([{"kind":"malformedSettingsFile"},)"
		R"({"kind":"missing","setting":"SESH_AI_SERVER_HOST"},)"
		R"({"kind":"invalid","setting":"SESH_AI_COGNITO_AUTHORIZATION_ENDPOINT"},)"
		R"({"kind":"missing","setting":"SESH_AI_COGNITO_TOKEN_ENDPOINT"},)"
		R"({"kind":"invalid","setting":"SESH_AI_COGNITO_CLIENT_ID"},)"
		R"({"kind":"missing","setting":"SESH_AI_COGNITO_REDIRECT_URI"},)"
		R"({"kind":"invalid","setting":"SESH_AI_COGNITO_SCOPES"}])"
	)));
}

TEST_CASE("sign-in-state refuses a setting on malformedSettingsFile", "[ui][bridge][schemas][sign_in_state]")
{
	SchemaFixture fixture;

	REQUIRE(fixture.sign_in_state_accepts(not_configured_with(R"([{"kind":"malformedSettingsFile"}])")));
	CHECK_FALSE(fixture.sign_in_state_accepts(
		not_configured_with(R"([{"kind":"malformedSettingsFile","setting":"SESH_AI_SERVER_HOST"}])")));
}

TEST_CASE("sign-in-state refuses any property it does not declare", "[ui][bridge][schemas][sign_in_state]")
{
	SchemaFixture fixture;

	// At the top level, in every state, including names a credential would travel under.
	for (const std::string& state : states_other_than_failed) {
		for (const std::string_view undeclared : {"accessToken", "refreshToken", "expiresAt", "note"}) {
			const std::string payload = "{" + state + R"(,")" + std::string{undeclared} + R"(":"x"})";

			CAPTURE(payload);
			CHECK_FALSE(fixture.sign_in_state_accepts(payload));
		}
	}

	CHECK_FALSE(fixture.sign_in_state_accepts(
		R"({"state":"failed","failureReason":"x","settingProblems":[],"authorizationUrl":"https://x.invalid/"})"));

	// Inside a problem entry, for each kind.
	CHECK_FALSE(fixture.sign_in_state_accepts(
		not_configured_with(R"([{"kind":"missing","setting":"SESH_AI_SERVER_HOST","value":"x"}])")));
	CHECK_FALSE(fixture.sign_in_state_accepts(
		not_configured_with(R"([{"kind":"invalid","setting":"SESH_AI_SERVER_HOST","reason":"x"}])")));
	CHECK_FALSE(fixture.sign_in_state_accepts(
		not_configured_with(R"([{"kind":"malformedSettingsFile","path":"/x/settings.json"}])")));
}

// ---------------------------------------------------------------------------
// panel-sign-in.schema.json
// ---------------------------------------------------------------------------

TEST_CASE("panel-sign-in accepts {} and refuses everything else", "[ui][bridge][schemas][panel_sign_in]")
{
	SchemaFixture fixture;

	CHECK(fixture.accepts(panel_sign_in_schema_path, "{}"));

	for (const std::string_view refused : {
		R"({"state":"signedOut"})",
		R"({"signIn":true})",
		R"({"":null})",
		"[]",
		"[{}]",
		"null",
		"true",
		"0",
		R"("")",
		R"("{}")",
	}) {
		CAPTURE(refused);
		CHECK_FALSE(fixture.accepts(panel_sign_in_schema_path, std::string{refused}));
	}
}

#endif
