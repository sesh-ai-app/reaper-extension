// Property 30: Extension settings — every problem is named (task 38.4).
//
// *For any* resolved settings, the reported problem list contains exactly one entry for
// each setting that resolved to empty (kind `missing`) or breaks a rule of 28.8 (kind
// `invalid`), as decided by `find_configuration_problems` and `secure_endpoint_for_host`,
// none for a setting that passes, and one more entry exactly when the settings file is
// malformed. The list therefore never exceeds seven entries. While it is non-empty, no
// "begin sign-in" reaches `begin_sign_in` and `connect` is never called.
//
// **Validates: Requirements 28.3, 28.5, 28.8, 30.1**
//
// ---------------------------------------------------------------------------
// What is checked here, and what is left to the Network Worker
//
// The problem list itself, and the bound requirement 30.1 states for the list the
// `view:sign_in_state` message carries: 0 to 7 entries, non-empty only in
// `notConfigured`, checked through `build_sign_in_view` for every Token Manager state.
// The second sentence of the property, no `begin_sign_in` and no `connect` while the list
// is non-empty (28.5), is the Network Worker's to enforce, and is exercised through it in
// task 41.8. It is not restated here against a stand-in.
//
// ---------------------------------------------------------------------------
// Two oracles
//
// The property names the two validators as the rule, so each case is compared with
// what `find_configuration_problems` and `secure_endpoint_for_host` say about the
// expected values. That alone would be close to circular, because the resolver calls
// them, so each case is also compared with `breaks_a_requirement_28_8_rule` below, which
// is written from 28.8's text and the design's validation table and calls neither. The
// expected value of each setting comes from the generation, not from the resolution: the
// generator knows where it put each value and whether the file was malformed.
//
// ---------------------------------------------------------------------------
// Where the corpus comes from
//
// Deterministically seeded. Each setting's value is drawn from boundary values for its
// own rules, an empty string, or text composed from rule-relevant prefixes and an
// alphabet that includes every character a rule turns on. Each value is placed in the
// environment or in the settings file, and the file is sometimes malformed, which hides
// the values placed in it. A corpus guard asserts every setting was seen passing,
// missing (the scopes excepted, which cannot be), and invalid, and that configured and
// not-configured resolutions both occurred, so no half passes vacuously.
// `DeterministicBytes` is the xorshift source the rest of the suite uses
// (`tests/daw/alias_store_test.cpp`).
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include <auth/authorization_request.h>
#include <auth/token_manager.h>
#include <entry/extension_settings.h>
#include <transport/transport_client.h>
#include <ui/sign_in_view.h>
using sesh_ai::entry::ExtensionSetting;
using sesh_ai::entry::ResolvedExtensionSettings;
using sesh_ai::entry::SettingProblem;
using sesh_ai::entry::SettingProblemKind;
using sesh_ai::entry::SettingsFileReading;
using sesh_ai::entry::SettingsFileState;
using sesh_ai::entry::extension_setting_count;
using sesh_ai::entry::extension_setting_name;
using sesh_ai::entry::resolve_extension_settings;
namespace {
	using SettingValues = std::map<std::string, std::string, std::less<>>;
	constexpr std::size_t server_host_position = 0;
	constexpr std::size_t authorization_endpoint_position = 1;
	constexpr std::size_t token_endpoint_position = 2;
	constexpr std::size_t client_id_position = 3;
	constexpr std::size_t redirect_uri_position = 4;
	constexpr std::size_t scopes_position = 5;
	ExtensionSetting setting_at(std::size_t setting_position)
	{
		return static_cast<ExtensionSetting>(setting_position);
	}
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
	// -----------------------------------------------------------------------
	// The oracle written from requirement 28.8
	// -----------------------------------------------------------------------
	bool begins_with(std::string_view value, std::string_view prefix)
	{
		return value.substr(0, prefix.size()) == prefix;
	}
	// The design's validation table: a space, tab, carriage return, or line feed.
	bool holds_whitespace(std::string_view value)
	{
		return value.find_first_of(" \t\r\n") != std::string_view::npos;
	}
	bool breaks_a_requirement_28_8_rule(std::size_t setting_position, std::string_view value)
	{
		switch (setting_position) {
			case server_host_position: {
				for (const char character : value) {
					const bool letter = (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z');
					const bool digit = character >= '0' && character <= '9';
					if (!letter && !digit && character != '-' && character != '.' && character != '_') {
						return true;
					}
				}
				return value.front() == '.' || value.back() == '.' || value.front() == '-';
			}
			case authorization_endpoint_position:
			case token_endpoint_position:
				return !begins_with(value, "https://");
			case client_id_position:
				return holds_whitespace(value);
			case redirect_uri_position:
				return !(begins_with(value, "https://") || begins_with(value, "http://localhost")
						|| begins_with(value, "http://127.0.0.1"))
					|| value.find_first_of("?#") != std::string_view::npos;
			case scopes_position: {
				bool any_scope = false;
				std::size_t position = 0;
				while (position <= value.size()) {
					const std::size_t separator = value.find(' ', position);
					const std::size_t end = separator == std::string_view::npos ? value.size() : separator;
					const std::string_view scope = value.substr(position, end - position);
					if (!scope.empty()) {
						any_scope = true;
						if (holds_whitespace(scope)) {
							return true;
						}
					}
					position = end + 1;
				}
				return !any_scope;
			}
			default:
				return false;
		}
	}
	// -----------------------------------------------------------------------
	// The generator
	// -----------------------------------------------------------------------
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
		bool coin() { return (next() & 1u) != 0; }
	private:
		std::uint32_t state_;
	};
	template <std::size_t Count>
	std::string pick(const std::array<std::string_view, Count>& pool, DeterministicBytes& bytes)
	{
		return std::string{pool[bytes.below(Count)]};
	}
	std::string composed_text(std::string_view alphabet, std::size_t maximum_length, DeterministicBytes& bytes)
	{
		std::string text;
		const std::size_t length = bytes.below(maximum_length + 1);
		for (std::size_t index = 0; index < length; ++index) {
			text.push_back(alphabet[bytes.below(alphabet.size())]);
		}
		return text;
	}
	// Every character any rule turns on, plus a non-ASCII byte pair.
	constexpr std::string_view general_alphabet{"abzAZ09-._:/?#@[] \t\r\n\xc3\xa9"};
	constexpr std::array<std::string_view, 15> server_host_boundaries{
		"",
		"sesh.example",
		"a",
		"sesh_ai-1.example",
		"sesh-.example",
		"sesh.example:8443",
		"-sesh.example",
		"sesh.example.",
		".sesh.example",
		"https://sesh.example",
		"sesh.example/ws",
		"producer@sesh.example",
		"[::1]",
		"sesh example",
		"-",
	};
	constexpr std::array<std::string_view, 8> endpoint_boundaries{
		"",
		"https://pool.example/oauth2/token",
		"https://",
		"http://pool.example/oauth2/token",
		"HTTPS://pool.example/oauth2/token",
		" https://pool.example/oauth2/token",
		"pool.example/oauth2/token",
		"ftp://pool.example",
	};
	constexpr std::array<std::string_view, 9> client_id_boundaries{
		"",
		"client-id",
		"a",
		"client id",
		"client\tid",
		"client\rid",
		"client\nid",
		" ",
		"client-id ",
	};
	constexpr std::array<std::string_view, 13> redirect_uri_boundaries{
		"",
		"https://sesh.example/auth/callback",
		"http://localhost",
		"http://localhost:8080/callback",
		"http://127.0.0.1/callback",
		"http://localhost.evil.example/callback",
		"http://example.com/callback",
		"http://127.0.0.2/callback",
		"https://sesh.example/auth/callback?next=1",
		"https://sesh.example/auth/callback#fragment",
		"HTTPS://sesh.example/auth/callback",
		"sesh.example/auth/callback",
		"http://",
	};
	constexpr std::array<std::string_view, 11> scopes_boundaries{
		"",
		"openid",
		"openid email profile",
		"  openid  email ",
		" ",
		"   ",
		"openid\temail",
		"\t",
		"openid\n",
		"openid,email",
		"\r",
	};
	constexpr std::array<std::string_view, 6> url_prefixes{
		"https://",
		"http://localhost",
		"http://127.0.0.1",
		"http://",
		"HTTPS://",
		"",
	};
	std::string generated_value(std::size_t setting_position, DeterministicBytes& bytes)
	{
		const bool use_boundary = bytes.coin();
		switch (setting_position) {
			case server_host_position:
				return use_boundary ? pick(server_host_boundaries, bytes)
									: composed_text(bytes.coin() ? "abZ09-._" : general_alphabet, 12, bytes);
			case authorization_endpoint_position:
			case token_endpoint_position:
				return use_boundary ? pick(endpoint_boundaries, bytes)
									: pick(url_prefixes, bytes) + composed_text(general_alphabet, 10, bytes);
			case client_id_position:
				return use_boundary ? pick(client_id_boundaries, bytes) : composed_text(general_alphabet, 10, bytes);
			case redirect_uri_position:
				return use_boundary ? pick(redirect_uri_boundaries, bytes)
									: pick(url_prefixes, bytes) + composed_text(general_alphabet, 10, bytes);
			case scopes_position:
				return use_boundary ? pick(scopes_boundaries, bytes) : composed_text("ab \t\r\n", 10, bytes);
			default:
				return std::string{};
		}
	}
	enum class Placement {
		environment,
		settings_file,
		nowhere,
	};
	struct GeneratedCase {
		std::array<std::string, extension_setting_count> values;
		std::array<Placement, extension_setting_count> placements{};
		bool settings_file_malformed = false;
	};
	GeneratedCase generated_case(DeterministicBytes& bytes)
	{
		GeneratedCase generated;
		for (std::size_t position = 0; position < extension_setting_count; ++position) {
			generated.values[position] = generated_value(position, bytes);
			const std::size_t placement = bytes.below(7);
			generated.placements[position] =
				placement < 3 ? Placement::environment : placement < 6 ? Placement::settings_file : Placement::nowhere;
		}
		generated.settings_file_malformed = bytes.below(5) == 0;
		return generated;
	}
	// What each setting resolves to, worked out from where the generator put it rather
	// than from the resolution. An empty value, an unplaced one, or one placed in a
	// malformed file leaves the built-in default from requirement 28.1.
	std::string expected_value(const GeneratedCase& generated, std::size_t setting_position)
	{
		const std::string& value = generated.values[setting_position];
		const Placement placement = generated.placements[setting_position];
		const bool reaches_resolver = placement == Placement::environment
			|| (placement == Placement::settings_file && !generated.settings_file_malformed);
		if (reaches_resolver && !value.empty()) {
			return value;
		}
		return setting_position == scopes_position ? std::string{"openid email profile"} : std::string{};
	}
	ResolvedExtensionSettings resolve(const GeneratedCase& generated)
	{
		SettingValues environment;
		SettingValues settings_file_values;
		for (std::size_t position = 0; position < extension_setting_count; ++position) {
			const std::string name{extension_setting_name(setting_at(position))};
			if (generated.placements[position] == Placement::environment) {
				environment.emplace(name, generated.values[position]);
			}
			else if (generated.placements[position] == Placement::settings_file) {
				settings_file_values.emplace(name, generated.values[position]);
			}
		}
		const SettingsFileReading reading = generated.settings_file_malformed
			? sesh_ai::entry::malformed_settings_file()
			: SettingsFileReading{SettingsFileState::read, settings_file_values};
		return resolve_extension_settings(lookup_over(environment), reading);
	}
	std::string printable(std::string_view value)
	{
		std::string text;
		for (const char character : value) {
			switch (character) {
				case '\t':
					text.append("\\t");
					break;
				case '\r':
					text.append("\\r");
					break;
				case '\n':
					text.append("\\n");
					break;
				default:
					text.push_back(character);
			}
		}
		return text;
	}
	std::string describe_case(const GeneratedCase& generated, const ResolvedExtensionSettings& resolved)
	{
		std::string description{"settings file "};
		description.append(generated.settings_file_malformed ? "malformed" : "read");
		for (std::size_t position = 0; position < extension_setting_count; ++position) {
			description.append("\n  ");
			description.append(extension_setting_name(setting_at(position)));
			description.append(" = '" + printable(expected_value(generated, position)) + "'");
		}
		description.append("\n  reported:");
		for (const SettingProblem& problem : resolved.problems) {
			description.append(" [");
			description.append(sesh_ai::entry::setting_problem_kind_wire_name(problem.kind));
			description.append(" ");
			description.append(problem.setting_name);
			description.append("]");
		}
		return description;
	}
	// The validators' verdict on the expected values, by setting position.
	std::array<bool, extension_setting_count> validators_refuse(const GeneratedCase& generated)
	{
		std::array<bool, extension_setting_count> refused{};
		refused[server_host_position] =
			!sesh_ai::transport::secure_endpoint_for_host(expected_value(generated, server_host_position)).has_value();
		SettingValues cognito_values;
		for (std::size_t position = authorization_endpoint_position; position < extension_setting_count; ++position) {
			cognito_values.emplace(
				std::string{extension_setting_name(setting_at(position))},
				expected_value(generated, position)
			);
		}
		const auto configuration = sesh_ai::auth::cognito_configuration_from_lookup(lookup_over(cognito_values));
		constexpr std::array<std::string_view, extension_setting_count> fields{
			"",
			"authorization_endpoint",
			"token_endpoint",
			"client_id",
			"redirect_uri",
			"scopes",
		};
		for (const auto& problem : sesh_ai::auth::find_configuration_problems(configuration)) {
			for (std::size_t position = authorization_endpoint_position; position < extension_setting_count; ++position) {
				if (problem.field == fields[position]) {
					refused[position] = true;
				}
			}
		}
		return refused;
	}
	// The first way the list disagrees with either oracle, or nothing.
	std::optional<std::string> first_problem_disagreement(
		const GeneratedCase& generated,
		const ResolvedExtensionSettings& resolved
	)
	{
		if (resolved.problems.size() > 7) {
			return std::string{"more than seven problems were reported"};
		}
		std::size_t malformed_count = 0;
		std::array<std::size_t, extension_setting_count> entries_per_setting{};
		std::array<std::optional<SettingProblemKind>, extension_setting_count> reported_kind{};
		for (const SettingProblem& problem : resolved.problems) {
			if (problem.kind == SettingProblemKind::malformed_settings_file) {
				++malformed_count;
				if (!problem.setting_name.empty()) {
					return std::string{"the malformed settings file problem names a setting"};
				}
				continue;
			}
			bool named_a_setting = false;
			for (std::size_t position = 0; position < extension_setting_count; ++position) {
				if (problem.setting_name == extension_setting_name(setting_at(position))) {
					++entries_per_setting[position];
					reported_kind[position] = problem.kind;
					named_a_setting = true;
				}
			}
			if (!named_a_setting) {
				return "a problem names '" + std::string{problem.setting_name} + "', which is not one of the six";
			}
		}
		if (malformed_count != (generated.settings_file_malformed ? 1u : 0u)) {
			return "the list holds " + std::to_string(malformed_count) + " malformed settings file entries";
		}
		const std::array<bool, extension_setting_count> refused_by_validators = validators_refuse(generated);
		for (std::size_t position = 0; position < extension_setting_count; ++position) {
			const std::string name{extension_setting_name(setting_at(position))};
			const std::string value = expected_value(generated, position);
			const bool missing = value.empty();
			const bool invalid = !missing && breaks_a_requirement_28_8_rule(position, value);
			if (refused_by_validators[position] != (missing || invalid)) {
				return name + ": requirement 28.8 and the validators disagree about '" + printable(value) + "'";
			}
			const std::size_t expected_entries = (missing || invalid) ? 1 : 0;
			if (entries_per_setting[position] != expected_entries) {
				return name + " has " + std::to_string(entries_per_setting[position]) + " entries, expected "
					+ std::to_string(expected_entries);
			}
			if (expected_entries == 1) {
				const SettingProblemKind expected_kind =
					missing ? SettingProblemKind::missing : SettingProblemKind::invalid;
				if (reported_kind[position] != expected_kind) {
					return name + " is reported with the wrong kind";
				}
			}
		}
		return std::nullopt;
	}
	// Requirement 30.1's bound, through the view the bridge carries.
	std::optional<std::string> first_view_disagreement(const ResolvedExtensionSettings& resolved)
	{
		using sesh_ai::auth::authentication_state;
		constexpr std::array<authentication_state, 6> every_token_manager_state{
			authentication_state::signed_out,
			authentication_state::awaiting_redirect,
			authentication_state::exchanging_code,
			authentication_state::signed_in,
			authentication_state::refreshing,
			authentication_state::failed,
		};
		for (const authentication_state state : every_token_manager_state) {
			const sesh_ai::ui::SignInView view = sesh_ai::ui::build_sign_in_view(state, std::nullopt, resolved.problems);
			const bool not_configured = view.state == sesh_ai::ui::SignInViewState::not_configured;
			if (not_configured == resolved.problems.empty()) {
				return std::string{"the view is notConfigured exactly when the list is non-empty, and it was not"};
			}
			if (view.setting_problems.size() > 7) {
				return std::string{"the view carries more than seven setting problems"};
			}
			if (view.setting_problems.size() != (not_configured ? resolved.problems.size() : 0)) {
				return std::string{"the view does not carry the reported list"};
			}
		}
		return std::nullopt;
	}
}
TEST_CASE("Property 30: every failing setting is named once, with its kind, and nothing else is", "[entry][extension_settings][property]")
{
	constexpr std::size_t seeded_case_count = 20000;
	DeterministicBytes bytes{0x30u};
	std::array<std::size_t, extension_setting_count> passing_seen{};
	std::array<std::size_t, extension_setting_count> missing_seen{};
	std::array<std::size_t, extension_setting_count> invalid_seen{};
	std::size_t configured_seen = 0;
	std::size_t not_configured_seen = 0;
	std::size_t malformed_seen = 0;
	for (std::size_t iteration = 0; iteration < seeded_case_count; ++iteration) {
		const GeneratedCase generated = generated_case(bytes);
		const ResolvedExtensionSettings resolved = resolve(generated);
		std::optional<std::string> disagreement = first_problem_disagreement(generated, resolved);
		if (!disagreement.has_value()) {
			disagreement = first_view_disagreement(resolved);
		}
		if (disagreement.has_value()) {
			FAIL(*disagreement << "\n" << describe_case(generated, resolved));
		}
		for (std::size_t position = 0; position < extension_setting_count; ++position) {
			const std::string value = expected_value(generated, position);
			if (value.empty()) {
				++missing_seen[position];
			}
			else if (breaks_a_requirement_28_8_rule(position, value)) {
				++invalid_seen[position];
			}
			else {
				++passing_seen[position];
			}
		}
		++(resolved.configured() ? configured_seen : not_configured_seen);
		malformed_seen += generated.settings_file_malformed ? 1 : 0;
	}
	// The corpus reached every outcome for every setting. The scopes cannot be missing,
	// because the built-in default always holds a value.
	for (std::size_t position = 0; position < extension_setting_count; ++position) {
		CHECK(passing_seen[position] > 0);
		CHECK(invalid_seen[position] > 0);
		if (position == scopes_position) {
			CHECK(missing_seen[position] == 0);
		}
		else {
			CHECK(missing_seen[position] > 0);
		}
	}
	CHECK(configured_seen > 0);
	CHECK(not_configured_seen > 0);
	CHECK(malformed_seen > 0);
}
