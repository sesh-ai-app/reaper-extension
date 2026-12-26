// The Extension Settings resolver (task 38.1, requirements 28.1, 28.2, 28.3, 28.4, 28.7,
// 28.8).
//
// Focused examples of each rule the resolver adds on top of the two validators it calls:
// precedence and the recorded source, the empty-string fall-through, an unopenable file,
// the malformed shapes, and the mapping of validator answers to setting names and kinds.
// The properties over every assignment are tasks 38.3 and 38.4; each 28.8 rule at its
// boundary is task 38.5.
//
// The core resolver takes a reduced file, so most cases run with no JSON library. The
// cases that start from file text need nlohmann/json and are compiled behind
// `__has_include`, as elsewhere in the suite.

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <entry/extension_settings.h>

#if __has_include(<nlohmann/json.hpp>)
	#define SESH_AI_TESTS_HAVE_JSON 1
	#include <nlohmann/json.hpp>
#else
	#define SESH_AI_TESTS_HAVE_JSON 0
#endif

using sesh_ai::entry::ExtensionSetting;
using sesh_ai::entry::ExtensionSettingSource;
using sesh_ai::entry::ResolvedExtensionSettings;
using sesh_ai::entry::SettingProblemKind;
using sesh_ai::entry::SettingsFileReading;
using sesh_ai::entry::SettingsFileState;
using sesh_ai::entry::malformed_settings_file;
using sesh_ai::entry::resolve_extension_settings;
using sesh_ai::entry::settings_file_not_opened;

namespace {

	using SettingValues = std::map<std::string, std::string, std::less<>>;

	sesh_ai::auth::configuration_lookup lookup_over(const SettingValues& values)
	{
		return [values](std::string_view key) -> std::optional<std::string> {
			const auto found = values.find(key);

			if (found == values.end()) {
				return std::nullopt;
			}

			return found->second;
		};
	}

	SettingsFileReading settings_file_of(SettingValues values)
	{
		return SettingsFileReading{SettingsFileState::read, std::move(values)};
	}

	// Every setting present and valid.
	SettingValues complete_settings()
	{
		return {
			{"SESH_AI_SERVER_HOST", "sesh.example"},
			{"SESH_AI_COGNITO_AUTHORIZATION_ENDPOINT", "https://pool.example/oauth2/authorize"},
			{"SESH_AI_COGNITO_TOKEN_ENDPOINT", "https://pool.example/oauth2/token"},
			{"SESH_AI_COGNITO_CLIENT_ID", "file-client"},
			{"SESH_AI_COGNITO_REDIRECT_URI", "https://sesh.example/auth/callback"},
			{"SESH_AI_COGNITO_SCOPES", "openid"},
		};
	}

	bool has_problem(
		const ResolvedExtensionSettings& resolved,
		SettingProblemKind kind,
		std::string_view setting_name
	)
	{
		for (const auto& problem : resolved.problems) {
			if (problem.kind == kind && problem.setting_name == setting_name) {
				return true;
			}
		}

		return false;
	}

}

TEST_CASE("an environment variable beats the settings file, which beats the built-in default")
{
	const ResolvedExtensionSettings resolved = resolve_extension_settings(
		lookup_over({{"SESH_AI_COGNITO_CLIENT_ID", "environment-client"}}),
		settings_file_of({
			{"SESH_AI_COGNITO_CLIENT_ID", "file-client"},
			{"SESH_AI_SERVER_HOST", "sesh.example"},
		})
	);

	CHECK(resolved.setting(ExtensionSetting::cognito_client_id).value == "environment-client");
	CHECK(resolved.setting(ExtensionSetting::cognito_client_id).source == ExtensionSettingSource::environment);

	CHECK(resolved.setting(ExtensionSetting::server_host).value == "sesh.example");
	CHECK(resolved.setting(ExtensionSetting::server_host).source == ExtensionSettingSource::settings_file);

	CHECK(resolved.setting(ExtensionSetting::cognito_scopes).value == "openid email profile");
	CHECK(resolved.setting(ExtensionSetting::cognito_scopes).source == ExtensionSettingSource::built_in_default);

	CHECK(resolved.setting(ExtensionSetting::cognito_token_endpoint).value.empty());
	CHECK(resolved.setting(ExtensionSetting::cognito_token_endpoint).source == ExtensionSettingSource::built_in_default);
}

TEST_CASE("an empty string in a source falls through to the next source")
{
	const ResolvedExtensionSettings resolved = resolve_extension_settings(
		lookup_over({
			{"SESH_AI_COGNITO_CLIENT_ID", ""},
			{"SESH_AI_COGNITO_SCOPES", ""},
		}),
		settings_file_of({
			{"SESH_AI_COGNITO_CLIENT_ID", "file-client"},
			{"SESH_AI_COGNITO_SCOPES", ""},
		})
	);

	CHECK(resolved.setting(ExtensionSetting::cognito_client_id).value == "file-client");
	CHECK(resolved.setting(ExtensionSetting::cognito_client_id).source == ExtensionSettingSource::settings_file);

	CHECK(resolved.setting(ExtensionSetting::cognito_scopes).value == "openid email profile");
	CHECK(resolved.setting(ExtensionSetting::cognito_scopes).source == ExtensionSettingSource::built_in_default);
}

TEST_CASE("a settings file that could not be opened adds no problem and no value")
{
	SettingValues environment = complete_settings();

	const ResolvedExtensionSettings resolved =
		resolve_extension_settings(lookup_over(environment), settings_file_not_opened());

	CHECK(resolved.problems.empty());
	CHECK(resolved.configured());

	for (const auto& setting : resolved.settings) {
		CHECK(setting.source == ExtensionSettingSource::environment);
	}
}

TEST_CASE("a malformed settings file adds one problem and contributes no value")
{
	const ResolvedExtensionSettings resolved = resolve_extension_settings(
		lookup_over({{"SESH_AI_COGNITO_CLIENT_ID", "environment-client"}}),
		malformed_settings_file()
	);

	REQUIRE_FALSE(resolved.problems.empty());
	CHECK(resolved.problems.front().kind == SettingProblemKind::malformed_settings_file);
	CHECK(resolved.problems.front().setting_name.empty());

	std::size_t malformed_count = 0;

	for (const auto& problem : resolved.problems) {
		if (problem.kind == SettingProblemKind::malformed_settings_file) {
			++malformed_count;
		}
	}

	CHECK(malformed_count == 1);

	// The environment and the defaults still apply.
	CHECK(resolved.setting(ExtensionSetting::cognito_client_id).source == ExtensionSettingSource::environment);
	CHECK(resolved.setting(ExtensionSetting::cognito_scopes).value == "openid email profile");
}

TEST_CASE("problems are named by setting, as missing or invalid, at most one each")
{
	SECTION("nothing set: five settings missing, and the scopes default passes")
	{
		const ResolvedExtensionSettings resolved =
			resolve_extension_settings(lookup_over({}), settings_file_not_opened());

		CHECK(resolved.problems.size() == 5);
		CHECK(has_problem(resolved, SettingProblemKind::missing, "SESH_AI_SERVER_HOST"));
		CHECK(has_problem(resolved, SettingProblemKind::missing, "SESH_AI_COGNITO_AUTHORIZATION_ENDPOINT"));
		CHECK(has_problem(resolved, SettingProblemKind::missing, "SESH_AI_COGNITO_TOKEN_ENDPOINT"));
		CHECK(has_problem(resolved, SettingProblemKind::missing, "SESH_AI_COGNITO_CLIENT_ID"));
		CHECK(has_problem(resolved, SettingProblemKind::missing, "SESH_AI_COGNITO_REDIRECT_URI"));
		CHECK_FALSE(resolved.server_endpoint.has_value());
	}

	SECTION("every setting invalid and the file malformed: seven problems, the most there can be")
	{
		const ResolvedExtensionSettings resolved = resolve_extension_settings(
			lookup_over({
				{"SESH_AI_SERVER_HOST", "sesh.example:8443"},
				{"SESH_AI_COGNITO_AUTHORIZATION_ENDPOINT", "http://pool.example/oauth2/authorize"},
				{"SESH_AI_COGNITO_TOKEN_ENDPOINT", "http://pool.example/oauth2/token"},
				{"SESH_AI_COGNITO_CLIENT_ID", "client id"},
				{"SESH_AI_COGNITO_REDIRECT_URI", "https://sesh.example/auth/callback?next=1"},
				{"SESH_AI_COGNITO_SCOPES", "   "},
			}),
			malformed_settings_file()
		);

		CHECK(resolved.problems.size() == 7);
		CHECK(resolved.problems.front().kind == SettingProblemKind::malformed_settings_file);
		CHECK(has_problem(resolved, SettingProblemKind::invalid, "SESH_AI_SERVER_HOST"));
		CHECK(has_problem(resolved, SettingProblemKind::invalid, "SESH_AI_COGNITO_AUTHORIZATION_ENDPOINT"));
		CHECK(has_problem(resolved, SettingProblemKind::invalid, "SESH_AI_COGNITO_TOKEN_ENDPOINT"));
		CHECK(has_problem(resolved, SettingProblemKind::invalid, "SESH_AI_COGNITO_CLIENT_ID"));
		CHECK(has_problem(resolved, SettingProblemKind::invalid, "SESH_AI_COGNITO_REDIRECT_URI"));
		CHECK(has_problem(resolved, SettingProblemKind::invalid, "SESH_AI_COGNITO_SCOPES"));
	}

	SECTION("the kinds carry the schema's wire names")
	{
		using sesh_ai::entry::setting_problem_kind_wire_name;

		CHECK(setting_problem_kind_wire_name(SettingProblemKind::missing) == "missing");
		CHECK(setting_problem_kind_wire_name(SettingProblemKind::invalid) == "invalid");
		CHECK(setting_problem_kind_wire_name(SettingProblemKind::malformed_settings_file) == "malformedSettingsFile");
	}
}

TEST_CASE("the resolved values feed the Token Manager's configuration and the Transport Client's endpoint")
{
	const ResolvedExtensionSettings resolved =
		resolve_extension_settings(lookup_over({}), settings_file_of(complete_settings()));

	REQUIRE(resolved.configured());

	CHECK(resolved.cognito_configuration.authorization_endpoint == "https://pool.example/oauth2/authorize");
	CHECK(resolved.cognito_configuration.token_endpoint == "https://pool.example/oauth2/token");
	CHECK(resolved.cognito_configuration.client_id == "file-client");
	CHECK(resolved.cognito_configuration.redirect_uri == "https://sesh.example/auth/callback");
	CHECK(resolved.cognito_configuration.scopes == std::vector<std::string>{"openid"});

	REQUIRE(resolved.server_endpoint.has_value());
	CHECK(resolved.server_endpoint->url() == "https://sesh.example:443/ws/");
}

#if SESH_AI_TESTS_HAVE_JSON

TEST_CASE("settings file text is reduced to values, or to malformed, or to not opened")
{
	using Json = nlohmann::json;
	using sesh_ai::entry::read_settings_file_text;

	SECTION("an object of strings keeps the six keys and ignores other string keys")
	{
		const SettingsFileReading reading = read_settings_file_text<Json>(std::string{
			R"({"SESH_AI_COGNITO_CLIENT_ID": "file-client", "SESH_AI_COGNITO_SCOPES": "", "comment": "ignored"})"
		});

		CHECK(reading.state == SettingsFileState::read);
		CHECK(reading.values == SettingValues{
			{"SESH_AI_COGNITO_CLIENT_ID", "file-client"},
			{"SESH_AI_COGNITO_SCOPES", ""},
		});
	}

	SECTION("each malformed shape takes no key")
	{
		const std::string malformed_texts[] = {
			"{ not json",
			R"(["SESH_AI_COGNITO_CLIENT_ID"])",
			R"({"SESH_AI_COGNITO_CLIENT_ID": "file-client", "SESH_AI_SERVER_HOST": 443})",
			R"({"SESH_AI_COGNITO_CLIENT_ID": "file-client", "comment": null})",
		};

		for (const std::string& text : malformed_texts) {
			const SettingsFileReading reading = read_settings_file_text<Json>(text);

			CHECK(reading.state == SettingsFileState::malformed);
			CHECK(reading.values.empty());
		}
	}

	SECTION("no text means the file could not be opened")
	{
		CHECK(read_settings_file_text<Json>(std::nullopt).state == SettingsFileState::not_opened);
	}

	SECTION("resolving from text applies the same precedence")
	{
		const ResolvedExtensionSettings resolved =
			sesh_ai::entry::resolve_extension_settings_from_text<Json>(
				lookup_over({}),
				std::string{R"({"SESH_AI_COGNITO_CLIENT_ID": "file-client"})"}
			);

		CHECK(resolved.setting(ExtensionSetting::cognito_client_id).value == "file-client");
		CHECK(resolved.setting(ExtensionSetting::cognito_client_id).source == ExtensionSettingSource::settings_file);
	}
}

#else

TEST_CASE("the settings file text reader needs nlohmann/json")
{
	SKIP("nlohmann/json is not on the include path, so the settings file text cannot be parsed here.");
}

#endif
