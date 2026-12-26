// The sign-in view model, its failure reason table, and its serialiser (task 39.5,
// requirements 17.4, 17.13, 17.14, 30.1, 30.2, 30.3).
//
// Examples only. Properties 34 and 36 (tasks 39.6 and 39.7) generalise the credential and
// shape checks here over every input.
//
// The schema checks drive the real `BundledSchemaValidator` against the vendored
// `sign-in-state.schema.json`. Its definitions are compiled into
// `tests/transport/schema_validation_property_test.cpp`, which includes
// `schema_validator.cpp` under the same two `__has_include` checks used here, so the
// symbols exist in exactly the builds where those cases compile. The cases that compare
// payload text need no JSON library and always run.
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <auth/token_manager.h>
#include <entry/extension_settings.h>
#include <transport/schema_validator.h>
#include <ui/bridge_serialisation.h>
#include <ui/sign_in_view.h>

#include "../auth/authentication_test_doubles.h"

#if __has_include(<nlohmann/json.hpp>) && __has_include(<nlohmann/json-schema.hpp>)
	#define SESH_AI_TESTS_HAVE_REAL_SCHEMA_VALIDATION 1
#else
	#define SESH_AI_TESTS_HAVE_REAL_SCHEMA_VALIDATION 0
#endif

#if SESH_AI_TESTS_HAVE_REAL_SCHEMA_VALIDATION
	#include <nlohmann/json.hpp>
#endif

using sesh_ai::auth::authentication_state;
using sesh_ai::auth::operation_outcome;
using sesh_ai::auth::sign_in_failure;
using sesh_ai::auth::TokenManager;
using sesh_ai::entry::ExtensionSetting;
using sesh_ai::entry::SettingProblem;
using sesh_ai::entry::SettingProblemKind;
using sesh_ai::entry::extension_setting_name;
using sesh_ai::tests::DeterministicRandomSource;
using sesh_ai::tests::ManualClock;
using sesh_ai::tests::RecordingLoginPagePresenter;
using sesh_ai::tests::ScriptedTokenEndpoint;
using sesh_ai::tests::example_access_token;
using sesh_ai::tests::example_id_token;
using sesh_ai::tests::example_refresh_token;
using sesh_ai::tests::successful_token_response;
using sesh_ai::tests::test_configuration;
using sesh_ai::ui::SignInFailureReason;
using sesh_ai::ui::SignInView;
using sesh_ai::ui::SignInViewState;
using sesh_ai::ui::bridge_message_for;
using sesh_ai::ui::build_sign_in_view;
using sesh_ai::ui::describe_sign_in_failure_for_log;
using sesh_ai::ui::serialise_sign_in_view;
using sesh_ai::ui::sign_in_failure_for;
using sesh_ai::ui::sign_in_failure_reason_for;
using sesh_ai::ui::sign_in_failure_reasons;
using sesh_ai::ui::sign_in_state_bridge_message_name;

namespace {

	constexpr std::string_view redirect_uri{"https://extension.example.invalid/signed-in"};
	constexpr std::string_view authorization_endpoint{"https://login.example.invalid/oauth2/authorize"};
	constexpr std::string_view example_authorization_code{"example-authorization-code"};

	std::vector<SettingProblem> one_missing_client_id()
	{
		return {SettingProblem{
			SettingProblemKind::missing,
			extension_setting_name(ExtensionSetting::cognito_client_id),
		}};
	}

	// Doubles first, so they outlive the manager that holds references to them.
	struct SignInFixture {
		RecordingLoginPagePresenter login_page;
		ScriptedTokenEndpoint token_endpoint;
		DeterministicRandomSource random_source;
		ManualClock clock;
		TokenManager token_manager{
			test_configuration(), login_page, token_endpoint, random_source, clock.reader()};

		std::string redirect_with_code() const
		{
			const std::string state =
				sesh_ai::auth::parse_redirect_url(login_page.presented_urls.back(), authorization_endpoint).state;

			return std::string{redirect_uri} + "?code=" + std::string{example_authorization_code}
				+ "&state=" + sesh_ai::auth::percent_encode_component(state);
		}
	};

	// One view per state, built the way the extension builds them.
	std::vector<SignInView> one_view_per_state()
	{
		return {
			build_sign_in_view(authentication_state::signed_out, std::nullopt, {}),
			build_sign_in_view(authentication_state::awaiting_redirect, std::nullopt, {}),
			build_sign_in_view(authentication_state::exchanging_code, std::nullopt, {}),
			build_sign_in_view(authentication_state::signed_in, std::nullopt, {}),
			build_sign_in_view(authentication_state::refreshing, std::nullopt, {}),
			build_sign_in_view(authentication_state::failed, sign_in_failure::token_endpoint_unreachable, {}),
			build_sign_in_view(authentication_state::signed_out, std::nullopt, one_missing_client_id()),
		};
	}

#if SESH_AI_TESTS_HAVE_REAL_SCHEMA_VALIDATION
	using Json = nlohmann::json;

	std::filesystem::path locate_schema_directory()
	{
		std::filesystem::path schema_directory =
			std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "schemas";

		if (!std::filesystem::is_regular_file(schema_directory / "MANIFEST.json")) {
			return {};
		}

		return schema_directory;
	}

	// The composition root's arrangement: text in, parsed, validated as a document.
	// Text that does not parse fails with one error, as `validated_bridge_message_for`
	// expects.
	class TextPayloadValidator final : public sesh_ai::transport::PayloadSchemaValidator<std::string> {
	public:
		explicit TextPayloadValidator(sesh_ai::transport::BundledSchemaValidator& validator)
			: validator_{validator}
		{
		}

		sesh_ai::transport::SchemaValidationOutcome validate_against(
			std::string_view schema_path,
			const std::string& payload) override
		{
			const Json document = Json::parse(payload, nullptr, false);

			if (document.is_discarded()) {
				sesh_ai::transport::SchemaValidationOutcome outcome;

				outcome.schema_path = std::string{schema_path};
				outcome.errors.emplace_back("the payload is not JSON");

				return outcome;
			}

			return validator_.validate_against<Json>(schema_path, document);
		}

	private:
		sesh_ai::transport::BundledSchemaValidator& validator_;
	};

	constexpr std::string_view sign_in_state_schema_path{"bridge-messages/sign-in-state.schema.json"};
#endif

}

// ---------------------------------------------------------------------------
// The view model
// ---------------------------------------------------------------------------

TEST_CASE("each Token Manager state maps to its own view state", "[sign_in_view]")
{
	const std::vector<SignInView> views = one_view_per_state();

	REQUIRE(views.size() == sesh_ai::ui::sign_in_view_state_count);
	CHECK(views[0].state == SignInViewState::signed_out);
	CHECK(views[1].state == SignInViewState::awaiting_sign_in);
	CHECK(views[2].state == SignInViewState::exchanging_code);
	CHECK(views[3].state == SignInViewState::signed_in);
	CHECK(views[4].state == SignInViewState::refreshing);
	CHECK(views[5].state == SignInViewState::failed);
	CHECK(views[6].state == SignInViewState::not_configured);

	for (const SignInView& view : views) {
		CHECK(view.failure_reason.has_value() == (view.state == SignInViewState::failed));
		CHECK(view.setting_problems.empty() == (view.state != SignInViewState::not_configured));
	}
}

TEST_CASE("notConfigured wins over every Token Manager state while a problem is reported", "[sign_in_view]")
{
	const SignInView over_signed_in =
		build_sign_in_view(authentication_state::signed_in, std::nullopt, one_missing_client_id());

	CHECK(over_signed_in.state == SignInViewState::not_configured);
	CHECK(over_signed_in.setting_problems.size() == 1);

	// A failure reason is not carried alongside the problems, even from `failed`.
	const SignInView over_failed =
		build_sign_in_view(authentication_state::failed, sign_in_failure::code_rejected, one_missing_client_id());

	CHECK(over_failed.state == SignInViewState::not_configured);
	CHECK_FALSE(over_failed.failure_reason.has_value());
	CHECK(serialise_sign_in_view(over_signed_in).find("\"state\":\"notConfigured\"") != std::string::npos);
}

TEST_CASE("the failure reason table has one entry per failure, each 1 to 200 characters", "[sign_in_view]")
{
	REQUIRE(sign_in_failure_reasons.size() == sesh_ai::auth::sign_in_failure_count);

	for (std::size_t index = 0; index < sign_in_failure_reasons.size(); ++index) {
		const SignInFailureReason& reason = sign_in_failure_reasons[index];

		CHECK(static_cast<std::size_t>(reason.failure) == index);
		CHECK(reason.text.size() >= 1);
		CHECK(reason.text.size() <= 200);
	}

	// The two outcomes requirement 17.14 distinguishes.
	CHECK(sign_in_failure_reason_for(sign_in_failure::token_endpoint_unreachable).can_be_retried);
	CHECK_FALSE(sign_in_failure_reason_for(sign_in_failure::code_rejected).can_be_retried);
}

TEST_CASE("the Token Manager's failures are classified at their source", "[sign_in_view]")
{
	SECTION("a redirect carrying Cognito's error is cancelled or refused (17.13)")
	{
		SignInFixture fixture;

		REQUIRE(fixture.token_manager.begin_sign_in().succeeded);

		const operation_outcome cancelled = fixture.token_manager.complete_sign_in(
			std::string{redirect_uri} + "?error=access_denied&error_description=The+producer+cancelled");

		CHECK(sign_in_failure_for(cancelled) == sign_in_failure::cancelled_or_refused);
	}

	SECTION("an unreachable token endpoint, and a rejected code (17.14)")
	{
		SignInFixture unreachable_fixture;

		REQUIRE(unreachable_fixture.token_manager.begin_sign_in().succeeded);

		// Nothing scripted, so the endpoint reports a transport failure.
		const operation_outcome unreachable =
			unreachable_fixture.token_manager.complete_sign_in(unreachable_fixture.redirect_with_code());

		CHECK(sign_in_failure_for(unreachable) == sign_in_failure::token_endpoint_unreachable);

		SignInFixture rejected_fixture;
		sesh_ai::auth::token_endpoint_response refusal;

		refusal.transport_succeeded = true;
		refusal.http_status_code = 400;
		refusal.error = "invalid_grant";
		rejected_fixture.token_endpoint.scripted_responses.push_back(refusal);

		REQUIRE(rejected_fixture.token_manager.begin_sign_in().succeeded);

		const operation_outcome rejected =
			rejected_fixture.token_manager.complete_sign_in(rejected_fixture.redirect_with_code());

		CHECK(sign_in_failure_for(rejected) == sign_in_failure::code_rejected);
	}

	SECTION("a sign-in page that could not be opened, and no secure random source")
	{
		SignInFixture page_fixture;

		page_fixture.login_page.refuse_to_present = true;

		CHECK(sign_in_failure_for(page_fixture.token_manager.begin_sign_in())
			== sign_in_failure::sign_in_page_could_not_be_opened);

		SignInFixture random_fixture;

		random_fixture.random_source.fail_next_fill = true;

		CHECK(sign_in_failure_for(random_fixture.token_manager.begin_sign_in())
			== sign_in_failure::secure_random_source_unavailable);
	}

	SECTION("a success has no failure")
	{
		CHECK_FALSE(sign_in_failure_for(operation_outcome::success()).has_value());
	}
}

TEST_CASE("the full failure_reason goes to the log line and never to the view", "[sign_in_view]")
{
	SignInFixture fixture;

	REQUIRE(fixture.token_manager.begin_sign_in().succeeded);

	const std::string description = "Cognito-supplied text that is not ours";
	const operation_outcome cancelled = fixture.token_manager.complete_sign_in(
		std::string{redirect_uri} + "?error=access_denied&error_description="
		+ sesh_ai::auth::percent_encode_component(description));

	REQUIRE(fixture.token_manager.state() == authentication_state::failed);
	REQUIRE(cancelled.failure_reason.find(description) != std::string::npos);

	const std::string log_line = describe_sign_in_failure_for_log(cancelled);

	CHECK(log_line.find(cancelled.failure_reason) != std::string::npos);
	CHECK(log_line.find("cancelled_or_refused") != std::string::npos);

	const std::string payload = serialise_sign_in_view(
		build_sign_in_view(fixture.token_manager, sign_in_failure_for(cancelled), {}));

	CHECK(payload.find(description) == std::string::npos);
	CHECK(payload.find("access_denied") == std::string::npos);
	CHECK(payload.find(std::string{sign_in_failure_reason_for(sign_in_failure::cancelled_or_refused).text})
		!= std::string::npos);
}

// ---------------------------------------------------------------------------
// The serialiser
// ---------------------------------------------------------------------------

TEST_CASE("the sign-in view serialises as camelCase JSON in the schema's shape", "[sign_in_view][bridge]")
{
	CHECK(serialise_sign_in_view(build_sign_in_view(authentication_state::signed_in, std::nullopt, {}))
		== "{\"state\":\"signedIn\",\"settingProblems\":[]}");

	CHECK(serialise_sign_in_view(build_sign_in_view(authentication_state::failed, sign_in_failure::code_rejected, {}))
		== "{\"state\":\"failed\",\"failureReason\":\""
			+ std::string{sign_in_failure_reason_for(sign_in_failure::code_rejected).text}
			+ "\",\"settingProblems\":[]}");

	const std::vector<SettingProblem> problems{
		SettingProblem{SettingProblemKind::malformed_settings_file, std::string_view{}},
		SettingProblem{SettingProblemKind::invalid, extension_setting_name(ExtensionSetting::server_host)},
	};

	CHECK(serialise_sign_in_view(build_sign_in_view(authentication_state::signed_out, std::nullopt, problems))
		== "{\"state\":\"notConfigured\",\"settingProblems\":["
			"{\"kind\":\"malformedSettingsFile\"},"
			"{\"kind\":\"invalid\",\"setting\":\"SESH_AI_SERVER_HOST\"}]}");

	const sesh_ai::ui::BridgeMessage message =
		bridge_message_for(build_sign_in_view(authentication_state::signed_out, std::nullopt, {}));

	CHECK(message.message_name() == sign_in_state_bridge_message_name);
}

TEST_CASE("no token, verifier, code, or URL reaches the sign-in payload", "[sign_in_view][bridge]")
{
	SignInFixture fixture;

	fixture.token_endpoint.scripted_responses.push_back(successful_token_response());

	REQUIRE(fixture.token_manager.begin_sign_in().succeeded);

	const std::string authorization_url = fixture.token_manager.authorization_url();
	const std::string awaiting_payload =
		serialise_sign_in_view(build_sign_in_view(fixture.token_manager, std::nullopt, {}));

	REQUIRE(fixture.token_manager.complete_sign_in(fixture.redirect_with_code()).succeeded);
	REQUIRE(fixture.token_manager.state() == authentication_state::signed_in);
	REQUIRE(fixture.token_endpoint.received_requests.size() == 1);

	const std::string code_verifier = fixture.token_endpoint.received_requests[0].code_verifier.reveal();
	const std::string signed_in_payload =
		serialise_sign_in_view(build_sign_in_view(fixture.token_manager, std::nullopt, {}));

	REQUIRE_FALSE(code_verifier.empty());
	REQUIRE_FALSE(authorization_url.empty());

	const std::vector<std::string> credentials{
		example_access_token,
		example_id_token,
		example_refresh_token,
		code_verifier,
		std::string{example_authorization_code},
		authorization_url,
		std::string{authorization_endpoint},
		std::string{redirect_uri},
		// The token's lifetime, in case an expiry were ever written as a number.
		"3600",
	};

	for (const std::string& payload : {awaiting_payload, signed_in_payload}) {
		for (const std::string& credential : credentials) {
			CHECK(payload.find(credential) == std::string::npos);
		}
	}

	CHECK(signed_in_payload == "{\"state\":\"signedIn\",\"settingProblems\":[]}");
}

// ---------------------------------------------------------------------------
// Against the bundled schema
// ---------------------------------------------------------------------------

#if SESH_AI_TESTS_HAVE_REAL_SCHEMA_VALIDATION

TEST_CASE("each of the seven states serialises to a payload the schema accepts", "[sign_in_view][schema]")
{
	const std::filesystem::path schema_directory = locate_schema_directory();

	if (schema_directory.empty()) {
		SKIP("the vendored schema bundle is not reachable from this file's path.");
	}

	sesh_ai::transport::BundledSchemaValidator bundled_validator{schema_directory.string()};

	REQUIRE(bundled_validator.load().loaded);

	TextPayloadValidator validator{bundled_validator};
	std::vector<std::string> log_lines;
	const sesh_ai::ui::BridgeLogLineWriter write_log_line = [&log_lines](std::string_view line) {
		log_lines.emplace_back(line);
	};

	for (const SignInView& view : one_view_per_state()) {
		const std::optional<sesh_ai::ui::BridgeMessage> message =
			sesh_ai::ui::validated_bridge_message_for(view, validator, write_log_line);

		CHECKED_ELSE(message.has_value()) {
			FAIL_CHECK(serialise_sign_in_view(view));
		}
	}

	CHECK(log_lines.empty());
}

TEST_CASE("every failure reason in the table validates as the failed state's reason", "[sign_in_view][schema]")
{
	const std::filesystem::path schema_directory = locate_schema_directory();

	if (schema_directory.empty()) {
		SKIP("the vendored schema bundle is not reachable from this file's path.");
	}

	sesh_ai::transport::BundledSchemaValidator bundled_validator{schema_directory.string()};

	REQUIRE(bundled_validator.load().loaded);

	TextPayloadValidator validator{bundled_validator};

	for (const SignInFailureReason& reason : sign_in_failure_reasons) {
		const std::string payload =
			serialise_sign_in_view(build_sign_in_view(authentication_state::failed, reason.failure, {}));

		const sesh_ai::transport::SchemaValidationOutcome outcome =
			validator.validate_against(sign_in_state_schema_path, payload);

		CHECKED_ELSE(outcome.valid) {
			FAIL_CHECK(payload);
		}
	}
}

TEST_CASE("a sign-in payload that fails its schema is not sent and is logged", "[sign_in_view][schema]")
{
	const std::filesystem::path schema_directory = locate_schema_directory();

	if (schema_directory.empty()) {
		SKIP("the vendored schema bundle is not reachable from this file's path.");
	}

	sesh_ai::transport::BundledSchemaValidator bundled_validator{schema_directory.string()};

	REQUIRE(bundled_validator.load().loaded);

	TextPayloadValidator validator{bundled_validator};
	std::vector<std::string> log_lines;
	const sesh_ai::ui::BridgeLogLineWriter write_log_line = [&log_lines](std::string_view line) {
		log_lines.emplace_back(line);
	};

	// Eight problems, one more than the schema's `maxItems`. The Extension Settings
	// never reports that many, which is why it stands in for drift here.
	const std::vector<SettingProblem> eight_problems(
		8,
		SettingProblem{SettingProblemKind::missing, extension_setting_name(ExtensionSetting::server_host)}
	);

	const std::optional<sesh_ai::ui::BridgeMessage> message = sesh_ai::ui::validated_bridge_message_for(
		build_sign_in_view(authentication_state::signed_out, std::nullopt, eight_problems),
		validator,
		write_log_line
	);

	CHECK_FALSE(message.has_value());
	REQUIRE(log_lines.size() == 1);
	CHECK(log_lines[0].find("view:sign_in_state") != std::string::npos);
	CHECK(log_lines[0].find(sign_in_state_schema_path) != std::string::npos);
}

#endif
