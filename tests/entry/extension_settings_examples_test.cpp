// Extension Settings examples (task 38.5, requirements 28.3, 28.4, 28.6, 28.7, 28.8).
//
// Each rule of 28.8 at its boundary, a settings file that is missing and one that cannot
// be read, and the file left exactly as it was after load. The last two go through the
// real read-only reader, `read_settings_file_text_read_only`, against a scratch directory
// under the system's temporary directory, which each case removes again.
//
// Already covered, and not repeated here:
//
// - One example per malformed shape (not JSON, an array, a number value, a non-string
//   value under an unknown key) is `tests/entry/extension_settings_test.cpp`, "each
//   malformed shape takes no key", with "a malformed settings file adds one problem and
//   contributes no value" for what the resolver does with one.
// - The log line naming every problem and the path is
//   `tests/entry/extension_settings_loading_test.cpp`, "the log line names every
//   problem and the path, and no value".
//
// The real reader is `src/entry/extension_settings_sources.cpp`, compiled into this
// translation unit rather than linked, as `tests/transport/schema_validation_property_test.cpp`
// does for the schema validator: the suite links no source file from `src/`. It includes
// neither the SDK nor a JSON library. The cases that load from text need nlohmann/json and
// are compiled behind `__has_include`, as elsewhere in the suite.
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include <entry/extension_settings.h>
#include <entry/extension_settings_loading.h>
#include <entry/extension_settings_sources.h>
#include <entry/extension_settings_sources.cpp>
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
using sesh_ai::entry::extension_setting_name;
using sesh_ai::entry::read_settings_file_text_read_only;
using sesh_ai::entry::resolve_extension_settings;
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
	SettingValues complete_settings()
	{
		return {
			{"SESH_AI_SERVER_HOST", "sesh.example"},
			{"SESH_AI_COGNITO_AUTHORIZATION_ENDPOINT", "https://pool.example/oauth2/authorize"},
			{"SESH_AI_COGNITO_TOKEN_ENDPOINT", "https://pool.example/oauth2/token"},
			{"SESH_AI_COGNITO_CLIENT_ID", "client-id"},
			{"SESH_AI_COGNITO_REDIRECT_URI", "https://sesh.example/auth/callback"},
			{"SESH_AI_COGNITO_SCOPES", "openid"},
		};
	}
	// A directory of its own under the temporary directory, removed when the case ends.
	// Stands in for REAPER's resource path.
	class ScratchResourceDirectory {
	public:
		explicit ScratchResourceDirectory(std::string_view case_name)
		{
			const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
			path_ = std::filesystem::temp_directory_path()
				/ ("sesh-ai-settings-" + std::string{case_name} + "-" + std::to_string(tick));
			std::filesystem::create_directories(path_);
		}
		~ScratchResourceDirectory()
		{
			std::error_code ignored;
			// A case may have taken read permission away; give it back so removal works.
			std::filesystem::permissions(
				settings_file_path(),
				std::filesystem::perms::owner_all,
				std::filesystem::perm_options::add,
				ignored
			);
			std::filesystem::remove_all(path_, ignored);
		}
		ScratchResourceDirectory(const ScratchResourceDirectory&) = delete;
		ScratchResourceDirectory& operator=(const ScratchResourceDirectory&) = delete;
		const std::filesystem::path& path() const { return path_; }
		std::filesystem::path settings_directory() const { return path_ / "Sesh AI"; }
		std::filesystem::path settings_file_path() const { return settings_directory() / "settings.json"; }
		void write_settings_file(const std::string& text) const
		{
			std::filesystem::create_directories(settings_directory());
			std::ofstream file{settings_file_path(), std::ios::out | std::ios::binary | std::ios::trunc};
			file << text;
		}
	private:
		std::filesystem::path path_;
	};
	std::string file_text(const std::filesystem::path& path)
	{
		std::ifstream file{path, std::ios::in | std::ios::binary};
		return std::string{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
	}
	std::set<std::string> directory_entries(const std::filesystem::path& directory)
	{
		std::set<std::string> entries;
		for (const auto& entry : std::filesystem::recursive_directory_iterator{directory}) {
			entries.insert(entry.path().string());
		}
		return entries;
	}
	void check_resolved_from_environment_alone(const ResolvedExtensionSettings& resolved)
	{
		CHECK(resolved.problems.empty());
		for (const auto& setting : resolved.settings) {
			CHECK(setting.source == ExtensionSettingSource::environment);
		}
	}
}
TEST_CASE("each requirement 28.8 rule at its boundary", "[entry][extension_settings]")
{
	struct BoundaryCase {
		ExtensionSetting setting;
		std::string value;
		bool accepted;
	};
	const std::vector<BoundaryCase> boundary_cases{
		{ExtensionSetting::cognito_authorization_endpoint, "https://pool.example/oauth2/authorize", true},
		{ExtensionSetting::cognito_authorization_endpoint, "http://pool.example/oauth2/authorize", false},
		{ExtensionSetting::cognito_token_endpoint, "https://pool.example/oauth2/token", true},
		{ExtensionSetting::cognito_token_endpoint, "http://pool.example/oauth2/token", false},
		{ExtensionSetting::cognito_client_id, "client-id", true},
		{ExtensionSetting::cognito_client_id, "client id", false},
		{ExtensionSetting::cognito_client_id, "client\tid", false},
		{ExtensionSetting::cognito_redirect_uri, "http://localhost", true},
		{ExtensionSetting::cognito_redirect_uri, "http://localhost:8080/callback", true},
		{ExtensionSetting::cognito_redirect_uri, "http://127.0.0.1/callback", true},
		{ExtensionSetting::cognito_redirect_uri, "http://example.com", false},
		{ExtensionSetting::cognito_redirect_uri, "http://example.com/callback", false},
		{ExtensionSetting::cognito_redirect_uri, "https://sesh.example/auth/callback?next=1", false},
		{ExtensionSetting::cognito_redirect_uri, "https://sesh.example/auth/callback#fragment", false},
		{ExtensionSetting::cognito_redirect_uri, "http://localhost/callback?", false},
		{ExtensionSetting::cognito_scopes, "openid", true},
		{ExtensionSetting::cognito_scopes, "  openid  email ", true},
		{ExtensionSetting::cognito_scopes, " ", false},
		{ExtensionSetting::cognito_scopes, "   ", false},
		{ExtensionSetting::cognito_scopes, "openid\temail", false},
		{ExtensionSetting::server_host, "sesh.example", true},
		{ExtensionSetting::server_host, "sesh_ai-1.example", true},
		{ExtensionSetting::server_host, "sesh-.example", true},
		{ExtensionSetting::server_host, "sesh.example:8443", false},
		{ExtensionSetting::server_host, "-sesh.example", false},
		{ExtensionSetting::server_host, "sesh.example.", false},
		{ExtensionSetting::server_host, ".sesh.example", false},
		{ExtensionSetting::server_host, "https://sesh.example", false},
		{ExtensionSetting::server_host, "sesh.example/ws", false},
		{ExtensionSetting::server_host, "producer@sesh.example", false},
		{ExtensionSetting::server_host, "[::1]", false},
	};
	for (const BoundaryCase& boundary : boundary_cases) {
		const std::string name{extension_setting_name(boundary.setting)};
		SettingValues environment = complete_settings();
		environment[name] = boundary.value;
		const ResolvedExtensionSettings resolved =
			resolve_extension_settings(lookup_over(environment), sesh_ai::entry::settings_file_not_opened());
		INFO(name << " = '" << boundary.value << "'");
		if (boundary.accepted) {
			CHECK(resolved.problems.empty());
		}
		else {
			REQUIRE(resolved.problems.size() == 1);
			CHECK(resolved.problems.front().kind == SettingProblemKind::invalid);
			CHECK(resolved.problems.front().setting_name == name);
		}
	}
}
TEST_CASE("a settings file that does not exist is read as no file", "[entry][extension_settings]")
{
	const ScratchResourceDirectory resource_directory{"missing"};
	CHECK_FALSE(read_settings_file_text_read_only(resource_directory.settings_file_path().string()).has_value());
	// Looking for it created neither the file nor its directory (requirement 28.6).
	CHECK_FALSE(std::filesystem::exists(resource_directory.settings_directory()));
}
TEST_CASE("a settings file that cannot be read is read as no file", "[entry][extension_settings]")
{
	SECTION("the path names a directory")
	{
		const ScratchResourceDirectory resource_directory{"directory"};
		std::filesystem::create_directories(resource_directory.settings_file_path());
		CHECK_FALSE(read_settings_file_text_read_only(resource_directory.settings_file_path().string()).has_value());
	}
#ifndef _WIN32
	SECTION("the file has no read permission")
	{
		const ScratchResourceDirectory resource_directory{"unreadable"};
		resource_directory.write_settings_file(R"({"SESH_AI_COGNITO_CLIENT_ID": "file-client"})");
		std::filesystem::permissions(
			resource_directory.settings_file_path(),
			std::filesystem::perms::none,
			std::filesystem::perm_options::replace
		);
		// Permissions do not stop a superuser, so the case says nothing when run as one.
		if (std::ifstream{resource_directory.settings_file_path()}.is_open()) {
			SKIP("the file is still readable without permission, as it is for a superuser.");
		}
		CHECK_FALSE(read_settings_file_text_read_only(resource_directory.settings_file_path().string()).has_value());
	}
#endif
}
#if SESH_AI_TESTS_HAVE_JSON
TEST_CASE("loading with a missing or unreadable file reports no problem and takes no value", "[entry][extension_settings]")
{
	const ScratchResourceDirectory resource_directory{"load-unreadable"};
	SECTION("missing")
	{
		const sesh_ai::entry::LoadedExtensionSettings loaded = sesh_ai::entry::load_extension_settings<nlohmann::json>(
			lookup_over(complete_settings()),
			resource_directory.path().string(),
			read_settings_file_text_read_only
		);
		check_resolved_from_environment_alone(loaded.resolved);
		CHECK_FALSE(std::filesystem::exists(resource_directory.settings_directory()));
	}
	SECTION("a directory where the file should be")
	{
		std::filesystem::create_directories(resource_directory.settings_file_path());
		const sesh_ai::entry::LoadedExtensionSettings loaded = sesh_ai::entry::load_extension_settings<nlohmann::json>(
			lookup_over(complete_settings()),
			resource_directory.path().string(),
			read_settings_file_text_read_only
		);
		check_resolved_from_environment_alone(loaded.resolved);
	}
}
TEST_CASE("the settings file is exactly as it was after load", "[entry][extension_settings]")
{
	const std::vector<std::string> file_texts{
		// Well-formed, with a key the extension ignores and no trailing newline.
		R"({"SESH_AI_COGNITO_CLIENT_ID": "file-client", "comment": "kept"})",
		// Malformed, so nothing in it is taken, and still nothing is rewritten.
		"{\n\t\"SESH_AI_SERVER_HOST\": 443\n}\n",
	};
	for (const std::string& original_text : file_texts) {
		const ScratchResourceDirectory resource_directory{"unchanged"};
		resource_directory.write_settings_file(original_text);
		const std::filesystem::path settings_file_path = resource_directory.settings_file_path();
		const auto original_write_time = std::filesystem::last_write_time(settings_file_path);
		const auto original_permissions = std::filesystem::status(settings_file_path).permissions();
		const std::set<std::string> original_entries = directory_entries(resource_directory.path());
		const sesh_ai::entry::LoadedExtensionSettings loaded = sesh_ai::entry::load_extension_settings<nlohmann::json>(
			lookup_over({}),
			resource_directory.path().string(),
			read_settings_file_text_read_only
		);
		REQUIRE(loaded.settings_file_path == settings_file_path.string());
		REQUIRE_FALSE(loaded.resolved.configured());
		CHECK(file_text(settings_file_path) == original_text);
		// Compared outside the assertion, which cannot print a file time.
		const bool write_time_unchanged = std::filesystem::last_write_time(settings_file_path) == original_write_time;
		CHECK(write_time_unchanged);
		CHECK(std::filesystem::status(settings_file_path).permissions() == original_permissions);
		CHECK(directory_entries(resource_directory.path()) == original_entries);
	}
}
#endif
