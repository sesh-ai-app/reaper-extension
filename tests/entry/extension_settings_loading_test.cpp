// Loading the Extension Settings at load (task 38.2, requirements 28.1, 28.3, 28.6, 28.7).
//
// The settings file's path on each platform's separator, the log line's content (every
// problem, the path, and no value), and that a load with no problem writes nothing. The
// cases that go through `load_extension_settings` need nlohmann/json and are compiled
// behind `__has_include`, as elsewhere in the suite.
#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <entry/extension_log.h>
#include <entry/extension_settings.h>
#include <entry/extension_settings_loading.h>

#if __has_include(<nlohmann/json.hpp>)
	#define SESH_AI_TESTS_HAVE_JSON 1
	#include <nlohmann/json.hpp>
#else
	#define SESH_AI_TESTS_HAVE_JSON 0
#endif

using sesh_ai::entry::ExtensionLog;
using sesh_ai::entry::LoadedExtensionSettings;
using sesh_ai::entry::LogSeverity;
using sesh_ai::entry::extension_settings_problems_log_line;
using sesh_ai::entry::log_extension_settings_problems;
using sesh_ai::entry::malformed_settings_file;
using sesh_ai::entry::resolve_extension_settings;
using sesh_ai::entry::settings_file_not_opened;
using sesh_ai::entry::settings_file_path_for_resource_path;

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

	struct WrittenLine {
		LogSeverity severity;
		std::string text;
	};

	struct RecordingLog {
		std::vector<WrittenLine> lines;
		ExtensionLog log{[this](LogSeverity severity, std::string_view text) {
			lines.push_back({severity, std::string{text}});
		}};
	};

	bool contains(std::string_view text, std::string_view part)
	{
		return text.find(part) != std::string_view::npos;
	}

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

}

TEST_CASE("the settings file path is built under the resource path with its own separator")
{
	CHECK(
		settings_file_path_for_resource_path("/Users/producer/Library/Application Support/REAPER")
		== "/Users/producer/Library/Application Support/REAPER/Sesh AI/settings.json"
	);
	CHECK(
		settings_file_path_for_resource_path("/home/producer/.config/REAPER/")
		== "/home/producer/.config/REAPER/Sesh AI/settings.json"
	);
	CHECK(
		settings_file_path_for_resource_path("C:\\Users\\producer\\AppData\\Roaming\\REAPER")
		== "C:\\Users\\producer\\AppData\\Roaming\\REAPER\\Sesh AI\\settings.json"
	);
	CHECK(
		settings_file_path_for_resource_path("D:\\Portable REAPER\\")
		== "D:\\Portable REAPER\\Sesh AI\\settings.json"
	);
	CHECK(
		settings_file_path_for_resource_path("C:/Portable REAPER")
		== "C:/Portable REAPER/Sesh AI/settings.json"
	);
}

TEST_CASE("no resource path gives no settings file path")
{
	CHECK(settings_file_path_for_resource_path("").empty());
}

TEST_CASE("the log line names every problem and the path, and no value")
{
	const std::vector<std::string> values_that_must_not_appear{
		"value-host.example:8443",
		"value client id",
		"http://value.example/callback",
	};

	LoadedExtensionSettings loaded;
	loaded.settings_file_path = "/Users/producer/REAPER/Sesh AI/settings.json";
	loaded.resolved = resolve_extension_settings(
		lookup_over({
			{"SESH_AI_SERVER_HOST", values_that_must_not_appear[0]},
			{"SESH_AI_COGNITO_CLIENT_ID", values_that_must_not_appear[1]},
			{"SESH_AI_COGNITO_REDIRECT_URI", values_that_must_not_appear[2]},
		}),
		malformed_settings_file()
	);

	REQUIRE(loaded.resolved.problems.size() == 6);

	RecordingLog recording;

	CHECK(log_extension_settings_problems(loaded, recording.log));
	REQUIRE(recording.lines.size() == 1);

	const WrittenLine& line = recording.lines.front();

	CHECK(line.severity == LogSeverity::warning);
	CHECK(contains(line.text, "malformedSettingsFile"));
	CHECK(contains(line.text, "SESH_AI_SERVER_HOST is invalid"));
	CHECK(contains(line.text, "SESH_AI_COGNITO_AUTHORIZATION_ENDPOINT is missing"));
	CHECK(contains(line.text, "SESH_AI_COGNITO_TOKEN_ENDPOINT is missing"));
	CHECK(contains(line.text, "SESH_AI_COGNITO_CLIENT_ID is invalid"));
	CHECK(contains(line.text, "SESH_AI_COGNITO_REDIRECT_URI is invalid"));
	CHECK_FALSE(contains(line.text, "SESH_AI_COGNITO_SCOPES"));
	CHECK(contains(line.text, "'/Users/producer/REAPER/Sesh AI/settings.json'"));

	for (const std::string& value : values_that_must_not_appear) {
		CHECK_FALSE(contains(line.text, value));
	}
}

TEST_CASE("the log line names the path even when the file could not be opened")
{
	const sesh_ai::entry::ResolvedExtensionSettings resolved =
		resolve_extension_settings(lookup_over({}), settings_file_not_opened());

	const std::string line =
		extension_settings_problems_log_line(resolved.problems, "C:\\REAPER\\Sesh AI\\settings.json");

	CHECK(contains(line, "SESH_AI_SERVER_HOST is missing"));
	CHECK(contains(line, "'C:\\REAPER\\Sesh AI\\settings.json'"));
	CHECK_FALSE(contains(line, "malformed"));
}

TEST_CASE("the log line says no file was looked for when there was no resource path")
{
	const sesh_ai::entry::ResolvedExtensionSettings resolved =
		resolve_extension_settings(lookup_over({}), settings_file_not_opened());

	const std::string line = extension_settings_problems_log_line(resolved.problems, "");

	CHECK(contains(line, "SESH_AI_COGNITO_CLIENT_ID is missing"));
	CHECK(contains(line, "No settings file was looked for"));
}

TEST_CASE("nothing is logged when no problem is reported")
{
	LoadedExtensionSettings loaded;
	loaded.settings_file_path = "/Users/producer/REAPER/Sesh AI/settings.json";
	loaded.resolved = resolve_extension_settings(lookup_over(complete_settings()), settings_file_not_opened());

	REQUIRE(loaded.resolved.configured());

	RecordingLog recording;

	CHECK_FALSE(log_extension_settings_problems(loaded, recording.log));
	CHECK(recording.lines.empty());
	CHECK(recording.log.lines_written() == 0);
	CHECK(recording.log.lines_dropped() == 0);
}

#if SESH_AI_TESTS_HAVE_JSON

TEST_CASE("load reads the settings file once, at the path built from the resource path")
{
	std::vector<std::string> paths_read;

	const LoadedExtensionSettings loaded = sesh_ai::entry::load_extension_settings<nlohmann::json>(
		lookup_over({}),
		"/Users/producer/REAPER",
		[&paths_read](const std::string& file_path) -> std::optional<std::string> {
			paths_read.push_back(file_path);

			return std::string{nlohmann::json(complete_settings()).dump()};
		}
	);

	REQUIRE(paths_read.size() == 1);
	CHECK(paths_read.front() == "/Users/producer/REAPER/Sesh AI/settings.json");
	CHECK(loaded.settings_file_path == paths_read.front());
	CHECK(loaded.resolved.configured());
}

TEST_CASE("load reads no file when there is no resource path")
{
	std::size_t read_count = 0;

	const LoadedExtensionSettings loaded = sesh_ai::entry::load_extension_settings<nlohmann::json>(
		lookup_over(complete_settings()),
		"",
		[&read_count](const std::string&) -> std::optional<std::string> {
			++read_count;

			return std::nullopt;
		}
	);

	CHECK(read_count == 0);
	CHECK(loaded.settings_file_path.empty());
	CHECK(loaded.resolved.configured());
}

#endif
