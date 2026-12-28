// What the sign-in view's property and schema tests share (tasks 37.3, 39.6, 39.7): a
// generator for the settings problem lists the Extension Settings can report, and the
// arrangement that checks a payload against the vendored `sign-in-state.schema.json`.
//
// A header rather than a translation unit because the suite's source glob matches *.cpp.
//
// The schema half is behind the same `__has_include` checks as
// `tests/ui/sign_in_view_test.cpp`. `BundledSchemaValidator`'s definitions are compiled into
// `tests/transport/schema_validation_property_test.cpp`, which includes
// `schema_validator.cpp` under those checks, so the symbols exist in exactly the builds
// where this half compiles.
#ifndef SESH_AI_TESTS_UI_SIGN_IN_VIEW_TEST_SUPPORT_H
#define SESH_AI_TESTS_UI_SIGN_IN_VIEW_TEST_SUPPORT_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <entry/extension_settings.h>
#include <transport/schema_validator.h>

#if __has_include(<nlohmann/json.hpp>) && __has_include(<nlohmann/json-schema.hpp>)
	#define SESH_AI_TESTS_SIGN_IN_VIEW_HAVE_REAL_SCHEMA_VALIDATION 1
#else
	#define SESH_AI_TESTS_SIGN_IN_VIEW_HAVE_REAL_SCHEMA_VALIDATION 0
#endif

#if SESH_AI_TESTS_SIGN_IN_VIEW_HAVE_REAL_SCHEMA_VALIDATION
	#include <nlohmann/json.hpp>
#endif

namespace sesh_ai::tests {

	// The xorshift source the suite's property tests use
	// (`tests/ui/redirect_interception_property_test.cpp`).
	class SignInViewDeterministicBytes {
	public:
		explicit SignInViewDeterministicBytes(std::uint32_t seed)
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

		bool chance(std::size_t numerator, std::size_t denominator) { return below(denominator) < numerator; }

	private:
		std::uint32_t state_;
	};

	inline constexpr std::array<entry::ExtensionSetting, entry::extension_setting_count> every_extension_setting{
		entry::ExtensionSetting::server_host,
		entry::ExtensionSetting::cognito_authorization_endpoint,
		entry::ExtensionSetting::cognito_token_endpoint,
		entry::ExtensionSetting::cognito_client_id,
		entry::ExtensionSetting::cognito_redirect_uri,
		entry::ExtensionSetting::cognito_scopes,
	};

	// A problem list of the shape requirement 28.3 and 28.4 allow: at most one problem per
	// setting, `missing` or `invalid`, plus at most one `malformedSettingsFile`, in any
	// order. Empty about a third of the time, so both halves of the "notConfigured if and
	// only if" are drawn.
	inline std::vector<entry::SettingProblem> generated_setting_problems(SignInViewDeterministicBytes& bytes)
	{
		std::vector<entry::SettingProblem> problems;

		if (bytes.chance(1, 3)) {
			return problems;
		}

		if (bytes.coin()) {
			problems.push_back({entry::SettingProblemKind::malformed_settings_file, std::string_view{}});
		}

		for (const entry::ExtensionSetting setting : every_extension_setting) {
			const std::size_t choice = bytes.below(3);

			if (choice == 0) {
				continue;
			}

			problems.push_back({
				choice == 1 ? entry::SettingProblemKind::missing : entry::SettingProblemKind::invalid,
				entry::extension_setting_name(setting),
			});
		}

		// Shuffled, since the schema does not depend on the order the resolver uses.
		for (std::size_t index = problems.size(); index > 1; --index) {
			std::swap(problems[index - 1], problems[bytes.below(index)]);
		}

		return problems;
	}

	// The vendored bundle, located from this file's path, or empty when it is not there.
	inline std::filesystem::path locate_sign_in_schema_directory()
	{
		std::filesystem::path schema_directory =
			std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "schemas";

		if (!std::filesystem::is_regular_file(schema_directory / "MANIFEST.json")) {
			return {};
		}

		return schema_directory;
	}

	inline constexpr std::string_view sign_in_state_schema_path{"bridge-messages/sign-in-state.schema.json"};
	inline constexpr std::string_view panel_sign_in_schema_path{"bridge-messages/panel-sign-in.schema.json"};

#if SESH_AI_TESTS_SIGN_IN_VIEW_HAVE_REAL_SCHEMA_VALIDATION
	// The composition root's arrangement: text in, parsed, validated as a document. Text
	// that does not parse fails with one error, as `validated_bridge_message_for` expects.
	class SignInTextPayloadValidator final : public transport::PayloadSchemaValidator<std::string> {
	public:
		explicit SignInTextPayloadValidator(transport::BundledSchemaValidator& validator)
			: validator_{validator}
		{
		}

		transport::SchemaValidationOutcome validate_against(
			std::string_view schema_path,
			const std::string& payload) override
		{
			const nlohmann::json document = nlohmann::json::parse(payload, nullptr, false);

			if (document.is_discarded()) {
				transport::SchemaValidationOutcome outcome;

				outcome.schema_path = std::string{schema_path};
				outcome.errors.emplace_back("the payload is not JSON");

				return outcome;
			}

			return validator_.validate_against<nlohmann::json>(schema_path, document);
		}

	private:
		transport::BundledSchemaValidator& validator_;
	};
#endif

}

#endif
