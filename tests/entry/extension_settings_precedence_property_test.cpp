// Property 29: Extension settings — precedence is total and fixed (task 38.3).
//
// *For any* assignment to each of the six settings, in each of the environment and the
// settings file, of absent, empty string, or a non-empty string, the resolved value of
// each setting is the value from the highest-precedence source holding a non-empty
// string (environment, then settings file, then built-in default), and its recorded
// source names that source. An empty string in a source is treated exactly as absent. A
// settings file that is not JSON, not an object, or holds a non-string value for any key
// contributes no value, adds exactly one problem, and leaves every environment value and
// default applying as if the file were absent. A file that does not exist or cannot be
// opened contributes no value and adds no problem.
//
// **Validates: Requirements 28.1, 28.2, 28.4, 28.7**
//
// ---------------------------------------------------------------------------
// The oracle
//
// `expected_setting` below works the answer out from the generated assignment alone: it
// knows which source was given what, and it writes the built-in defaults from
// requirement 28.1's text rather than from `built_in_default_for` or `default_scopes`.
// The six setting names are written out from 28.1 as literals too, so a renamed constant
// in the code is a failure here rather than a silent agreement.
//
// ---------------------------------------------------------------------------
// Where the corpus comes from
//
// Each setting has nine (environment, file) holdings. Every assignment of all six is
// 9^6 = 531,441 cases, which took several seconds in a Release build and would take far
// longer in Debug, so the file-that-was-read sweep is 50,000 seeded assignments with a
// guard that every two settings were seen together in all 81 of their holding pairs.
// Every environment assignment, 3^6 = 729, is resolved exhaustively against a malformed
// file, a file that was not opened, and a read file with none of the six keys, and the
// three answers are compared with each other. The counts are asserted, so a sweep that
// stopped generating cannot pass vacuously.
//
// Seeded where it goes through text. The file text path needs nlohmann/json, so it is
// compiled behind `__has_include` as elsewhere in the suite. Each seeded assignment is
// written out as real file text, together with keys the resolver must ignore, and then
// broken in each of the malformed shapes 28.4 names, keeping the well-formed keys in
// the text so that "takes no value from any key" is what gets checked.
// `DeterministicBytes` is the xorshift source the rest of the suite uses
// (`tests/daw/alias_store_test.cpp`); Catch2 in this build has no generator library.
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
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
using sesh_ai::entry::SettingProblem;
using sesh_ai::entry::SettingProblemKind;
using sesh_ai::entry::SettingsFileReading;
using sesh_ai::entry::SettingsFileState;
using sesh_ai::entry::extension_setting_count;
using sesh_ai::entry::extension_setting_descriptions;
using sesh_ai::entry::malformed_settings_file;
using sesh_ai::entry::resolve_extension_settings;
using sesh_ai::entry::settings_file_not_opened;
namespace {
	using SettingValues = std::map<std::string, std::string, std::less<>>;
	// Requirement 28.1's six names, in its order, which is also the order of
	// `ExtensionSetting`.
	constexpr std::array<std::string_view, extension_setting_count> required_setting_names{
		"SESH_AI_SERVER_HOST",
		"SESH_AI_COGNITO_AUTHORIZATION_ENDPOINT",
		"SESH_AI_COGNITO_TOKEN_ENDPOINT",
		"SESH_AI_COGNITO_CLIENT_ID",
		"SESH_AI_COGNITO_REDIRECT_URI",
		"SESH_AI_COGNITO_SCOPES",
	};
	constexpr std::size_t scopes_setting_position = 5;
	// Requirement 28.1's built-in defaults.
	std::string required_default_for(std::size_t setting_position)
	{
		return setting_position == scopes_setting_position ? std::string{"openid email profile"} : std::string{};
	}
	ExtensionSetting setting_at(std::size_t setting_position)
	{
		return static_cast<ExtensionSetting>(setting_position);
	}
	enum class SourceHolding {
		absent,
		empty,
		non_empty,
	};
	constexpr std::array<SourceHolding, 3> every_source_holding{
		SourceHolding::absent,
		SourceHolding::empty,
		SourceHolding::non_empty,
	};
	// Non-empty values. Some are only whitespace, which is still a value under 28.2;
	// some need escaping in JSON. The two pools share no entry, so a value names the
	// source it came from as well as the recorded source does.
	constexpr std::array<std::string_view, 7> environment_value_pool{
		"environment-value",
		" ",
		"\t",
		"https://environment.example/oauth2/authorize",
		"environment value with spaces",
		"environment \"quoted\" \\ value",
		"environment-\xc3\xa9",
	};
	constexpr std::array<std::string_view, 7> settings_file_value_pool{
		"settings-file-value",
		"  ",
		"\n",
		"https://settings-file.example/oauth2/token",
		"settings file value with spaces",
		"settings file \"quoted\" \\ value",
		"settings-file-\xc3\xa9",
	};
	struct SettingAssignment {
		SourceHolding environment = SourceHolding::absent;
		std::string environment_value;
		SourceHolding settings_file = SourceHolding::absent;
		std::string settings_file_value;
	};
	using Assignment = std::array<SettingAssignment, extension_setting_count>;
	SettingValues environment_of(const Assignment& assignment)
	{
		SettingValues environment;
		for (std::size_t position = 0; position < extension_setting_count; ++position) {
			const SettingAssignment& setting = assignment[position];
			if (setting.environment == SourceHolding::empty) {
				environment.emplace(std::string{required_setting_names[position]}, std::string{});
			}
			else if (setting.environment == SourceHolding::non_empty) {
				environment.emplace(std::string{required_setting_names[position]}, setting.environment_value);
			}
		}
		return environment;
	}
	SettingValues settings_file_values_of(const Assignment& assignment)
	{
		SettingValues values;
		for (std::size_t position = 0; position < extension_setting_count; ++position) {
			const SettingAssignment& setting = assignment[position];
			if (setting.settings_file == SourceHolding::empty) {
				values.emplace(std::string{required_setting_names[position]}, std::string{});
			}
			else if (setting.settings_file == SourceHolding::non_empty) {
				values.emplace(std::string{required_setting_names[position]}, setting.settings_file_value);
			}
		}
		return values;
	}
	// An environment that records every key it is asked for, so that "resolved once"
	// (28.1) is checked as each of the six names asked for exactly once and nothing else.
	struct RecordingEnvironment {
		SettingValues values;
		std::map<std::string, std::size_t, std::less<>> queried_keys;
		sesh_ai::auth::configuration_lookup lookup()
		{
			return [this](std::string_view key) -> std::optional<std::string> {
				++queried_keys[std::string{key}];
				const auto found = values.find(key);
				if (found == values.end()) {
					return std::nullopt;
				}
				return found->second;
			};
		}
	};
	struct ExpectedSetting {
		std::string value;
		ExtensionSettingSource source = ExtensionSettingSource::built_in_default;
	};
	ExpectedSetting expected_setting(
		const SettingAssignment& setting,
		std::size_t setting_position,
		bool settings_file_contributes
	)
	{
		if (setting.environment == SourceHolding::non_empty) {
			return {setting.environment_value, ExtensionSettingSource::environment};
		}
		if (settings_file_contributes && setting.settings_file == SourceHolding::non_empty) {
			return {setting.settings_file_value, ExtensionSettingSource::settings_file};
		}
		return {required_default_for(setting_position), ExtensionSettingSource::built_in_default};
	}
	std::string_view holding_name(SourceHolding holding)
	{
		switch (holding) {
			case SourceHolding::absent:
				return "absent";
			case SourceHolding::empty:
				return "empty";
			case SourceHolding::non_empty:
				return "non-empty";
		}
		return "absent";
	}
	std::string_view source_name(ExtensionSettingSource source)
	{
		switch (source) {
			case ExtensionSettingSource::environment:
				return "environment";
			case ExtensionSettingSource::settings_file:
				return "settings file";
			case ExtensionSettingSource::built_in_default:
				return "built-in default";
		}
		return "built-in default";
	}
	std::string describe_assignment(const Assignment& assignment, std::string_view settings_file_outcome)
	{
		std::string description{"settings file "};
		description.append(settings_file_outcome);
		for (std::size_t position = 0; position < extension_setting_count; ++position) {
			const SettingAssignment& setting = assignment[position];
			description.append("\n  ");
			description.append(required_setting_names[position]);
			description.append(": environment ");
			description.append(holding_name(setting.environment));
			if (setting.environment == SourceHolding::non_empty) {
				description.append(" '" + setting.environment_value + "'");
			}
			description.append(", settings file ");
			description.append(holding_name(setting.settings_file));
			if (setting.settings_file == SourceHolding::non_empty) {
				description.append(" '" + setting.settings_file_value + "'");
			}
		}
		return description;
	}
	// The first way the resolution disagrees with the oracle, or nothing.
	std::optional<std::string> first_precedence_disagreement(
		const Assignment& assignment,
		const ResolvedExtensionSettings& resolved,
		bool settings_file_contributes
	)
	{
		for (std::size_t position = 0; position < extension_setting_count; ++position) {
			const ExpectedSetting expected =
				expected_setting(assignment[position], position, settings_file_contributes);
			const auto& actual = resolved.setting(setting_at(position));
			if (actual.value != expected.value || actual.source != expected.source) {
				return std::string{required_setting_names[position]} + " resolved to '" + actual.value + "' from the "
					+ std::string{source_name(actual.source)} + ", expected '" + expected.value + "' from the "
					+ std::string{source_name(expected.source)};
			}
		}
		return std::nullopt;
	}
	std::optional<std::string> first_query_disagreement(const RecordingEnvironment& environment)
	{
		if (environment.queried_keys.size() != extension_setting_count) {
			return std::string{"the environment was asked for "} + std::to_string(environment.queried_keys.size())
				+ " distinct keys, expected the six setting names";
		}
		for (const std::string_view name : required_setting_names) {
			const auto found = environment.queried_keys.find(name);
			if (found == environment.queried_keys.end() || found->second != 1) {
				return std::string{"the environment was not asked for "} + std::string{name} + " exactly once";
			}
		}
		return std::nullopt;
	}
	std::size_t malformed_problem_count(const ResolvedExtensionSettings& resolved)
	{
		std::size_t count = 0;
		for (const SettingProblem& problem : resolved.problems) {
			if (problem.kind == SettingProblemKind::malformed_settings_file) {
				++count;
			}
		}
		return count;
	}
	std::vector<SettingProblem> problems_without_malformed(const ResolvedExtensionSettings& resolved)
	{
		std::vector<SettingProblem> problems;
		for (const SettingProblem& problem : resolved.problems) {
			if (problem.kind != SettingProblemKind::malformed_settings_file) {
				problems.push_back(problem);
			}
		}
		return problems;
	}
	bool same_problems(const std::vector<SettingProblem>& left, const std::vector<SettingProblem>& right)
	{
		if (left.size() != right.size()) {
			return false;
		}
		for (std::size_t index = 0; index < left.size(); ++index) {
			if (left[index].kind != right[index].kind || left[index].setting_name != right[index].setting_name) {
				return false;
			}
		}
		return true;
	}
	// Everything a consumer of the resolution sees, compared field by field.
	bool same_resolution(const ResolvedExtensionSettings& left, const ResolvedExtensionSettings& right)
	{
		for (std::size_t position = 0; position < extension_setting_count; ++position) {
			const auto& left_setting = left.setting(setting_at(position));
			const auto& right_setting = right.setting(setting_at(position));
			if (left_setting.value != right_setting.value || left_setting.source != right_setting.source) {
				return false;
			}
		}
		const auto& left_cognito = left.cognito_configuration;
		const auto& right_cognito = right.cognito_configuration;
		if (left_cognito.authorization_endpoint != right_cognito.authorization_endpoint
			|| left_cognito.token_endpoint != right_cognito.token_endpoint
			|| left_cognito.client_id != right_cognito.client_id
			|| left_cognito.redirect_uri != right_cognito.redirect_uri
			|| left_cognito.scopes != right_cognito.scopes) {
			return false;
		}
		if (left.server_endpoint.has_value() != right.server_endpoint.has_value()) {
			return false;
		}
		return !left.server_endpoint.has_value() || left.server_endpoint->url() == right.server_endpoint->url();
	}
	// One of the nine (environment, file) holding pairs a setting can be in.
	std::size_t holding_pair_index(const SettingAssignment& setting)
	{
		return static_cast<std::size_t>(setting.environment) * 3 + static_cast<std::size_t>(setting.settings_file);
	}
	class DeterministicBytes {
	public:
		explicit DeterministicBytes(std::uint32_t seed)
			: state_{seed == 0 ? 0x9e3779b9u : seed}
		{
		}
		std::uint32_t next()
		{
			state_ ^= state_ << 13;
			state_ ^= state_ >> 17;
			state_ ^= state_ << 5;
			return state_;
		}
		std::size_t below(std::size_t bound) { return bound == 0 ? 0 : next() % bound; }
	private:
		std::uint32_t state_;
	};
	Assignment seeded_assignment(DeterministicBytes& bytes)
	{
		Assignment assignment;
		for (SettingAssignment& setting : assignment) {
			setting.environment = every_source_holding[bytes.below(every_source_holding.size())];
			setting.settings_file = every_source_holding[bytes.below(every_source_holding.size())];
			setting.environment_value = std::string{environment_value_pool[bytes.below(environment_value_pool.size())]};
			setting.settings_file_value =
				std::string{settings_file_value_pool[bytes.below(settings_file_value_pool.size())]};
		}
		return assignment;
	}
}
TEST_CASE("Property 29: the six settings are the six requirement 28.1 names", "[entry][extension_settings][property]")
{
	for (std::size_t position = 0; position < extension_setting_count; ++position) {
		CHECK(extension_setting_descriptions[position].name == required_setting_names[position]);
		CHECK(sesh_ai::entry::built_in_default_for(setting_at(position)) == required_default_for(position));
	}
}
TEST_CASE("Property 29: precedence over seeded assignments against a file that was read", "[entry][extension_settings][property]")
{
	constexpr std::size_t assignment_count = 50000;
	constexpr std::size_t holding_pair_count = 9;
	std::size_t checked_count = 0;
	std::size_t environment_answers = 0;
	std::size_t settings_file_answers = 0;
	std::size_t default_answers = 0;
	// Which (environment, file) holding pairs each two settings were seen in together.
	std::set<std::array<std::size_t, 4>> setting_pair_combinations_seen;
	DeterministicBytes bytes{0x2929u};
	for (std::size_t index = 0; index < assignment_count; ++index) {
		const Assignment assignment = seeded_assignment(bytes);
		for (std::size_t first = 0; first < extension_setting_count; ++first) {
			for (std::size_t second = first + 1; second < extension_setting_count; ++second) {
				setting_pair_combinations_seen.insert({
					first,
					second,
					holding_pair_index(assignment[first]),
					holding_pair_index(assignment[second]),
				});
			}
		}
		RecordingEnvironment environment{environment_of(assignment), {}};
		// Keys the resolver must not take: an unknown name, and a known name in the
		// wrong case. The reader would not keep them, and the resolver must not look.
		SettingValues file_values = settings_file_values_of(assignment);
		file_values.emplace("SESH_AI_UNKNOWN_SETTING", "unknown-value");
		file_values.emplace("sesh_ai_cognito_client_id", "wrong-case-value");
		const ResolvedExtensionSettings resolved = resolve_extension_settings(
			environment.lookup(),
			SettingsFileReading{SettingsFileState::read, file_values}
		);
		std::optional<std::string> disagreement = first_precedence_disagreement(assignment, resolved, true);
		if (!disagreement.has_value()) {
			disagreement = first_query_disagreement(environment);
		}
		if (!disagreement.has_value() && malformed_problem_count(resolved) != 0) {
			disagreement = "a file that was read reported a malformed settings file";
		}
		if (disagreement.has_value()) {
			FAIL(*disagreement << "\n" << describe_assignment(assignment, "read"));
		}
		for (std::size_t position = 0; position < extension_setting_count; ++position) {
			switch (resolved.setting(setting_at(position)).source) {
				case ExtensionSettingSource::environment:
					++environment_answers;
					break;
				case ExtensionSettingSource::settings_file:
					++settings_file_answers;
					break;
				case ExtensionSettingSource::built_in_default:
					++default_answers;
					break;
			}
		}
		++checked_count;
	}
	// Every two settings were seen in all 9 x 9 of their holding pairs together, and
	// every source answered somewhere.
	CHECK(checked_count == assignment_count);
	CHECK(setting_pair_combinations_seen.size() == 15 * holding_pair_count * holding_pair_count);
	CHECK(environment_answers > 0);
	CHECK(settings_file_answers > 0);
	CHECK(default_answers > 0);
}
TEST_CASE("Property 29: a malformed or unopened file leaves the environment and defaults as if it were absent", "[entry][extension_settings][property]")
{
	constexpr std::size_t environment_assignment_count = 3 * 3 * 3 * 3 * 3 * 3;
	std::size_t checked_count = 0;
	for (std::size_t index = 0; index < environment_assignment_count; ++index) {
		// Every environment holding, with the file holding a non-empty value for every
		// setting. A malformed file must hide all of them.
		Assignment assignment;
		std::size_t remaining = index;
		for (std::size_t position = 0; position < extension_setting_count; ++position) {
			SettingAssignment& setting = assignment[position];
			setting.environment = every_source_holding[remaining % 3];
			remaining /= 3;
			setting.environment_value =
				std::string{environment_value_pool[(index + position) % environment_value_pool.size()]};
			setting.settings_file = SourceHolding::non_empty;
			setting.settings_file_value =
				std::string{settings_file_value_pool[(index + position) % settings_file_value_pool.size()]};
		}
		RecordingEnvironment malformed_environment{environment_of(assignment), {}};
		RecordingEnvironment not_opened_environment{environment_of(assignment), {}};
		RecordingEnvironment empty_file_environment{environment_of(assignment), {}};
		const ResolvedExtensionSettings with_malformed_file =
			resolve_extension_settings(malformed_environment.lookup(), malformed_settings_file());
		const ResolvedExtensionSettings with_unopened_file =
			resolve_extension_settings(not_opened_environment.lookup(), settings_file_not_opened());
		// A read file with none of the six keys is the "file absent" baseline 28.4
		// compares with.
		const ResolvedExtensionSettings with_empty_file = resolve_extension_settings(
			empty_file_environment.lookup(),
			SettingsFileReading{SettingsFileState::read, {}}
		);
		std::optional<std::string> disagreement =
			first_precedence_disagreement(assignment, with_malformed_file, false);
		if (!disagreement.has_value()) {
			disagreement = first_precedence_disagreement(assignment, with_unopened_file, false);
		}
		if (!disagreement.has_value()) {
			disagreement = first_query_disagreement(malformed_environment);
		}
		if (!disagreement.has_value()) {
			disagreement = first_query_disagreement(not_opened_environment);
		}
		if (!disagreement.has_value() && malformed_problem_count(with_malformed_file) != 1) {
			disagreement = "a malformed file reported " + std::to_string(malformed_problem_count(with_malformed_file))
				+ " malformed problems, expected exactly one";
		}
		if (!disagreement.has_value() && malformed_problem_count(with_unopened_file) != 0) {
			disagreement = "a file that was not opened reported a malformed settings file";
		}
		if (!disagreement.has_value()
			&& !same_problems(problems_without_malformed(with_malformed_file), with_unopened_file.problems)) {
			disagreement = "a malformed file changed the problems reported for the settings themselves";
		}
		if (!disagreement.has_value()
			&& (!same_resolution(with_malformed_file, with_unopened_file)
				|| !same_resolution(with_unopened_file, with_empty_file))) {
			disagreement = "a malformed or unopened file resolved differently from an absent one";
		}
		if (disagreement.has_value()) {
			FAIL(*disagreement << "\n" << describe_assignment(assignment, "malformed, and not opened"));
		}
		++checked_count;
	}
	CHECK(checked_count == environment_assignment_count);
}
#if SESH_AI_TESTS_HAVE_JSON
namespace {
	using Json = nlohmann::json;
	Json settings_file_object_of(const Assignment& assignment)
	{
		Json document = Json::object();
		for (const auto& [key, value] : settings_file_values_of(assignment)) {
			document[key] = value;
		}
		// String keys the reader ignores.
		document["comment"] = "not one of the six";
		document["sesh_ai_server_host"] = "wrong-case.example";
		return document;
	}
	// The file text broken in one of 28.4's shapes, keeping the assignment's well-formed
	// keys in it wherever the shape allows, so that taking any of them would show.
	std::string malformed_text_of(const Assignment& assignment, std::size_t shape, DeterministicBytes& bytes)
	{
		Json document = settings_file_object_of(assignment);
		switch (shape) {
			case 0: {
				// Not JSON: the closing brace dropped.
				std::string text = document.dump();
				text.pop_back();
				return text;
			}
			case 1:
				// Not an object: the same object inside an array.
				return Json::array({document}).dump();
			case 2:
				// A number under one of the six keys.
				document[std::string{required_setting_names[bytes.below(required_setting_names.size())]}] = 443;
				return document.dump();
			case 3: {
				// A non-string value under a key that is not one of the six.
				const std::array<Json, 5> non_strings{Json(nullptr), Json(true), Json(1.5), Json::object(), Json::array()};
				document["comment"] = non_strings[bytes.below(non_strings.size())];
				return document.dump();
			}
			case 4:
				// A nested object under one of the six keys.
				document[std::string{required_setting_names[bytes.below(required_setting_names.size())]}] =
					Json::object({{"value", "nested"}});
				return document.dump();
			case 5: {
				// A top-level scalar, or a file with no text at all.
				const std::array<std::string_view, 5> scalars{"\"a string\"", "42", "null", "true", ""};
				return std::string{scalars[bytes.below(scalars.size())]};
			}
			default:
				return std::string{};
		}
	}
	constexpr std::size_t malformed_shape_count = 6;
}
TEST_CASE("Property 29: precedence holds through the settings file's text", "[entry][extension_settings][property]")
{
	using sesh_ai::entry::read_settings_file_text;
	using sesh_ai::entry::resolve_extension_settings_from_text;
	constexpr std::size_t seeded_assignment_count = 3000;
	DeterministicBytes bytes{0x29u};
	for (std::size_t iteration = 0; iteration < seeded_assignment_count; ++iteration) {
		const Assignment assignment = seeded_assignment(bytes);
		const SettingValues environment = environment_of(assignment);
		// A well-formed file: its six keys are read, and the other string keys dropped.
		const std::string text = settings_file_object_of(assignment).dump();
		const SettingsFileReading reading = read_settings_file_text<Json>(text);
		if (reading.state != SettingsFileState::read || reading.values != settings_file_values_of(assignment)) {
			FAIL("a well-formed file was not reduced to its six keys\n  text: " << text << "\n"
				<< describe_assignment(assignment, "read"));
		}
		RecordingEnvironment read_environment{environment, {}};
		const ResolvedExtensionSettings with_file =
			resolve_extension_settings_from_text<Json>(read_environment.lookup(), text);
		std::optional<std::string> disagreement = first_precedence_disagreement(assignment, with_file, true);
		if (!disagreement.has_value() && malformed_problem_count(with_file) != 0) {
			disagreement = "a well-formed file reported a malformed settings file";
		}
		if (disagreement.has_value()) {
			FAIL(*disagreement << "\n  text: " << text << "\n" << describe_assignment(assignment, "read"));
		}
		// No text: the file did not exist or could not be opened.
		RecordingEnvironment unopened_environment{environment, {}};
		const ResolvedExtensionSettings with_unopened_file =
			resolve_extension_settings_from_text<Json>(unopened_environment.lookup(), std::nullopt);
		disagreement = first_precedence_disagreement(assignment, with_unopened_file, false);
		if (!disagreement.has_value() && malformed_problem_count(with_unopened_file) != 0) {
			disagreement = "a file that was not opened reported a malformed settings file";
		}
		if (disagreement.has_value()) {
			FAIL(*disagreement << "\n" << describe_assignment(assignment, "not opened"));
		}
		// Each malformed shape: one problem, no key taken, and otherwise as if absent.
		for (std::size_t shape = 0; shape < malformed_shape_count; ++shape) {
			const std::string malformed_text = malformed_text_of(assignment, shape, bytes);
			RecordingEnvironment malformed_environment{environment, {}};
			const ResolvedExtensionSettings with_malformed_file =
				resolve_extension_settings_from_text<Json>(malformed_environment.lookup(), malformed_text);
			disagreement = first_precedence_disagreement(assignment, with_malformed_file, false);
			if (!disagreement.has_value() && malformed_problem_count(with_malformed_file) != 1) {
				disagreement = "a malformed file reported "
					+ std::to_string(malformed_problem_count(with_malformed_file))
					+ " malformed problems, expected exactly one";
			}
			if (!disagreement.has_value()
				&& !same_problems(problems_without_malformed(with_malformed_file), with_unopened_file.problems)) {
				disagreement = "a malformed file changed the problems reported for the settings themselves";
			}
			if (!disagreement.has_value() && !same_resolution(with_malformed_file, with_unopened_file)) {
				disagreement = "a malformed file resolved differently from an unopened one";
			}
			if (disagreement.has_value()) {
				FAIL(*disagreement << "\n  text: " << malformed_text << "\n"
					<< describe_assignment(assignment, "malformed"));
			}
		}
	}
}
#else
TEST_CASE("Property 29 through the settings file's text needs nlohmann/json", "[entry][extension_settings][property]")
{
	SKIP("nlohmann/json is not on the include path, so the settings file text cannot be parsed here.");
}
#endif
