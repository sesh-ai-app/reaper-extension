// The Extension Settings resolver (task 38.1, requirements 28.1, 28.2, 28.3, 28.4, 28.7,
// 28.8, design "Extension Settings" and decision D1).
//
// Six deployment-specific values, the server host and the five `SESH_AI_COGNITO_*`
// settings, are read from the producer's machine rather than built into the binary. Each
// comes from the first of three sources that holds a value for it:
//
//   1. an environment variable of the same name,
//   2. the key of the same name in `<REAPER resource path>/Sesh AI/settings.json`,
//   3. the built-in default: `openid email profile` for the scopes, empty for the rest.
//
// This header is the decision and nothing else. Finding the file, opening it read-only,
// and writing the load-time log line are task 38.2's adapter, so everything here is
// driven by the Catch2 suite with no REAPER, no filesystem, and no environment.
//
// ---------------------------------------------------------------------------
// Empty is absent
//
// A source holds a value only when the variable or key is present *and* non-empty. The
// layered lookup therefore returns nothing for an empty string. Returning the empty
// string and letting `cognito_configuration_from_lookup` treat it as absent later would
// stop the fall-through at the first source, so `SESH_AI_COGNITO_CLIENT_ID=""` in the
// environment would hide the file's client ID.
//
// ---------------------------------------------------------------------------
// A malformed file contributes nothing
//
// Not JSON, not an object, or any non-string value, including under a key that is not
// one of the six: one `malformedSettingsFile` problem, and no key is taken from the file.
// Taking the well-formed keys from a file that is partly wrong would give a configuration
// nobody wrote. A file that does not exist or cannot be opened is not a problem at all,
// since a producer who uses only environment variables needs no file.
//
// ---------------------------------------------------------------------------
// The validators are the existing ones
//
// The rules of requirement 28.8 are `find_configuration_problems` (after
// `cognito_configuration_from_lookup` splits the scopes) and `secure_endpoint_for_host`.
// This header calls them and maps their answers; it restates none of their rules. A
// setting that resolved to empty is `missing`, any other failure is `invalid`, and the
// list holds at most one entry per setting plus one for a malformed file, so never more
// than seven.
//
// ---------------------------------------------------------------------------
// Parsing the file text
//
// The core resolver takes a `SettingsFileReading`, the file already reduced to "not
// opened", "malformed", or the string values of the six keys. Reducing text to that is
// `read_settings_file_text<Json>`, a template that names no JSON library, for the reason
// `ui/bridge_parsing.h` gives: the suite builds on machines with no vcpkg, and the
// precedence and problem rules should be tested there too. The composition root
// instantiates it with `nlohmann::json`, which is already linked.
#ifndef SESH_AI_ENTRY_EXTENSION_SETTINGS_H
#define SESH_AI_ENTRY_EXTENSION_SETTINGS_H

#include <array>
#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <auth/authorization_request.h>
#include <transport/transport_client.h>

namespace sesh_ai::entry {

	// -----------------------------------------------------------------------
	// The six settings
	// -----------------------------------------------------------------------

	// In the order the problem list reports them.
	enum class ExtensionSetting {
		server_host,
		cognito_authorization_endpoint,
		cognito_token_endpoint,
		cognito_client_id,
		cognito_redirect_uri,
		cognito_scopes,
	};

	inline constexpr std::size_t extension_setting_count = 6;

	inline constexpr std::string_view server_host_setting_name{"SESH_AI_SERVER_HOST"};

	// One row per setting: the name a producer writes, and the `configuration_problem`
	// field `find_configuration_problems` reports it under. The five Cognito names are the
	// Token Manager's own constants, so the two cannot spell a setting differently. The
	// server host has no such field, because `secure_endpoint_for_host` reports nothing
	// but whether it built an endpoint.
	struct ExtensionSettingDescription {
		ExtensionSetting setting;
		std::string_view name;
		std::string_view configuration_problem_field;
	};

	inline constexpr std::array<ExtensionSettingDescription, extension_setting_count>
		extension_setting_descriptions{{
			{ExtensionSetting::server_host, server_host_setting_name, std::string_view{}},
			{
				ExtensionSetting::cognito_authorization_endpoint,
				auth::configuration_key_authorization_endpoint,
				"authorization_endpoint",
			},
			{ExtensionSetting::cognito_token_endpoint, auth::configuration_key_token_endpoint, "token_endpoint"},
			{ExtensionSetting::cognito_client_id, auth::configuration_key_client_id, "client_id"},
			{ExtensionSetting::cognito_redirect_uri, auth::configuration_key_redirect_uri, "redirect_uri"},
			{ExtensionSetting::cognito_scopes, auth::configuration_key_scopes, "scopes"},
		}};

	constexpr std::size_t extension_setting_index(ExtensionSetting setting)
	{
		return static_cast<std::size_t>(setting);
	}

	// The table is indexed by the enum, so each row must sit at its own setting's index.
	constexpr bool extension_setting_descriptions_are_in_enum_order()
	{
		for (std::size_t index = 0; index < extension_setting_count; ++index) {
			if (extension_setting_index(extension_setting_descriptions[index].setting) != index) {
				return false;
			}
		}

		return true;
	}

	static_assert(extension_setting_descriptions_are_in_enum_order());

	constexpr std::string_view extension_setting_name(ExtensionSetting setting)
	{
		return extension_setting_descriptions[extension_setting_index(setting)].name;
	}

	// The built-in default. `openid email profile` for the scopes, written from the Token
	// Manager's `default_scopes` rather than as a second literal, and empty for the other
	// five until a production environment exists (decision D1, open question 21).
	inline std::string built_in_default_for(ExtensionSetting setting)
	{
		if (setting != ExtensionSetting::cognito_scopes) {
			return std::string{};
		}

		std::string joined_scopes;

		for (const std::string& scope : auth::default_scopes()) {
			if (!joined_scopes.empty()) {
				joined_scopes.push_back(' ');
			}

			joined_scopes.append(scope);
		}

		return joined_scopes;
	}

	// -----------------------------------------------------------------------
	// The settings file, reduced
	// -----------------------------------------------------------------------

	enum class SettingsFileState {
		// It does not exist or could not be opened for reading. No value, no problem.
		not_opened,
		// Not JSON, not an object, or a non-string value under any key. No value, and
		// one problem.
		malformed,
		// A JSON object of strings.
		read,
	};

	struct SettingsFileReading {
		SettingsFileState state = SettingsFileState::not_opened;

		// The string values of whichever of the six keys the file has, empty ones
		// included, since falling through on empty is the resolver's rule rather than the
		// reader's. Filled only in the `read` state. Other keys are not kept.
		std::map<std::string, std::string, std::less<>> values;
	};

	inline SettingsFileReading settings_file_not_opened()
	{
		return SettingsFileReading{SettingsFileState::not_opened, {}};
	}

	inline SettingsFileReading malformed_settings_file()
	{
		return SettingsFileReading{SettingsFileState::malformed, {}};
	}

	inline bool is_extension_setting_name(std::string_view key)
	{
		for (const ExtensionSettingDescription& description : extension_setting_descriptions) {
			if (description.name == key) {
				return true;
			}
		}

		return false;
	}

	// Reduces a parsed document to a reading. Empty means the text was not JSON.
	//
	// Every value is checked before any is kept, so a non-string value anywhere, under a
	// known key or an unknown one, leaves no key taken.
	template <typename Document>
	SettingsFileReading read_settings_file_document(const std::optional<Document>& document)
	{
		if (!document.has_value() || !document->is_object()) {
			return malformed_settings_file();
		}

		SettingsFileReading reading;

		reading.state = SettingsFileState::read;

		for (const auto& entry : document->items()) {
			if (!entry.value().is_string()) {
				return malformed_settings_file();
			}

			if (is_extension_setting_name(entry.key())) {
				reading.values.insert_or_assign(
					std::string{entry.key()},
					entry.value().template get<std::string>()
				);
			}
		}

		return reading;
	}

	// Reduces the file's text, or empty for a file that could not be opened, to a reading.
	// `Document` is `nlohmann::json` in the extension; its non-throwing parse is used so
	// that bad text is a reported state rather than an exception at load.
	template <typename Document>
	SettingsFileReading read_settings_file_text(const std::optional<std::string>& settings_file_text)
	{
		if (!settings_file_text.has_value()) {
			return settings_file_not_opened();
		}

		Document document = Document::parse(*settings_file_text, nullptr, false);

		if (document.is_discarded()) {
			return read_settings_file_document<Document>(std::nullopt);
		}

		return read_settings_file_document<Document>(std::optional<Document>{std::move(document)});
	}

	// -----------------------------------------------------------------------
	// The resolved settings
	// -----------------------------------------------------------------------

	enum class ExtensionSettingSource {
		environment,
		settings_file,
		built_in_default,
	};

	struct ResolvedExtensionSetting {
		std::string value;
		ExtensionSettingSource source = ExtensionSettingSource::built_in_default;
	};

	// The kinds `sign-in-state.schema.json` enumerates for `settingProblems[].kind`.
	enum class SettingProblemKind {
		missing,
		invalid,
		malformed_settings_file,
	};

	constexpr std::string_view setting_problem_kind_wire_name(SettingProblemKind kind)
	{
		switch (kind) {
			case SettingProblemKind::missing:
				return "missing";
			case SettingProblemKind::invalid:
				return "invalid";
			case SettingProblemKind::malformed_settings_file:
				return "malformedSettingsFile";
		}

		return "invalid";
	}

	struct SettingProblem {
		SettingProblemKind kind = SettingProblemKind::invalid;

		// One of the six names for `missing` and `invalid`. Empty for
		// `malformedSettingsFile`, which the schema forbids a setting on.
		std::string_view setting_name;
	};

	struct ResolvedExtensionSettings {
		// Indexed by `extension_setting_index`. The only place the source is recorded.
		std::array<ResolvedExtensionSetting, extension_setting_count> settings;

		// What the Token Manager is constructed with. Carries the values only.
		auth::cognito_configuration cognito_configuration;

		// What the Transport Client connects to, or empty when the host is missing or
		// invalid. Carries the value only.
		std::optional<transport::SecureEndpoint> server_endpoint;

		// A malformed settings file first, then the settings in declaration order. At most
		// seven entries. While it is non-empty nothing signs in or connects
		// (requirement 28.5), which is the Network Worker's to enforce.
		std::vector<SettingProblem> problems;

		const ResolvedExtensionSetting& setting(ExtensionSetting which) const
		{
			return settings[extension_setting_index(which)];
		}

		bool configured() const { return problems.empty(); }
	};

	namespace detail {

		inline std::optional<std::string> non_empty_value(std::optional<std::string> value)
		{
			if (value.has_value() && !value->empty()) {
				return value;
			}

			return std::nullopt;
		}

		inline const ExtensionSettingDescription* description_for_problem_field(std::string_view field)
		{
			for (const ExtensionSettingDescription& description : extension_setting_descriptions) {
				if (!description.configuration_problem_field.empty()
					&& description.configuration_problem_field == field) {
					return &description;
				}
			}

			return nullptr;
		}

	}

	// Resolves the six settings once (requirement 28.1). Called by the plugin entry at
	// load, on the main thread, and never again in that REAPER session.
	//
	// `environment_lookup` is `std::getenv` wrapped in the extension and a map in the
	// suite. A null lookup holds no values.
	inline ResolvedExtensionSettings resolve_extension_settings(
		const auth::configuration_lookup& environment_lookup,
		const SettingsFileReading& settings_file
	)
	{
		ResolvedExtensionSettings resolved;

		for (const ExtensionSettingDescription& description : extension_setting_descriptions) {
			ResolvedExtensionSetting& setting = resolved.settings[extension_setting_index(description.setting)];

			std::optional<std::string> environment_value;

			if (environment_lookup) {
				environment_value = detail::non_empty_value(environment_lookup(description.name));
			}

			if (environment_value.has_value()) {
				setting = {std::move(*environment_value), ExtensionSettingSource::environment};
				continue;
			}

			if (settings_file.state == SettingsFileState::read) {
				const auto file_value = settings_file.values.find(description.name);

				if (file_value != settings_file.values.end() && !file_value->second.empty()) {
					setting = {file_value->second, ExtensionSettingSource::settings_file};
					continue;
				}
			}

			setting = {built_in_default_for(description.setting), ExtensionSettingSource::built_in_default};
		}

		// The Token Manager's own reader, over the resolved values, so the scopes are
		// split exactly as they would be anywhere else.
		resolved.cognito_configuration = auth::cognito_configuration_from_lookup(
			[&resolved](std::string_view key) -> std::optional<std::string> {
				for (const ExtensionSettingDescription& description : extension_setting_descriptions) {
					if (description.name == key) {
						return resolved.setting(description.setting).value;
					}
				}

				return std::nullopt;
			}
		);

		const std::string& server_host = resolved.setting(ExtensionSetting::server_host).value;

		if (!server_host.empty()) {
			resolved.server_endpoint = transport::secure_endpoint_for_host(server_host);
		}

		// Which settings failed, decided by the two validators. A Cognito field this
		// table does not know would be a validator added without a setting to report it
		// under; it cannot be named in the panel, and the Token Manager still refuses to
		// begin a sign-in on it.
		std::array<bool, extension_setting_count> failed{};

		failed[extension_setting_index(ExtensionSetting::server_host)] = !resolved.server_endpoint.has_value();

		for (const auth::configuration_problem& problem :
			auth::find_configuration_problems(resolved.cognito_configuration)) {
			const ExtensionSettingDescription* description = detail::description_for_problem_field(problem.field);

			if (description != nullptr) {
				failed[extension_setting_index(description->setting)] = true;
			}
		}

		if (settings_file.state == SettingsFileState::malformed) {
			resolved.problems.push_back({SettingProblemKind::malformed_settings_file, std::string_view{}});
		}

		for (const ExtensionSettingDescription& description : extension_setting_descriptions) {
			if (!failed[extension_setting_index(description.setting)]) {
				continue;
			}

			const bool missing = resolved.setting(description.setting).value.empty();

			resolved.problems.push_back({
				missing ? SettingProblemKind::missing : SettingProblemKind::invalid,
				description.name,
			});
		}

		return resolved;
	}

	// The same, from the file's text or empty for a file that could not be opened. What
	// task 38.2's adapter calls, with `Document` as `nlohmann::json`.
	template <typename Document>
	ResolvedExtensionSettings resolve_extension_settings_from_text(
		const auth::configuration_lookup& environment_lookup,
		const std::optional<std::string>& settings_file_text
	)
	{
		return resolve_extension_settings(environment_lookup, read_settings_file_text<Document>(settings_file_text));
	}

}

#endif
