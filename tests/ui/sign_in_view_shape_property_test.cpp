// Property 36: Sign-in state view — the payload's shape follows the state.
//
// *For any* Token Manager state, settings problem list, and failure outcome, the serialized
// `view:sign_in_state` validates against `sign-in-state.schema.json`; carries exactly one of
// the seven states; carries a failure reason of 1 to 200 characters if and only if the
// state is `failed`; and carries a non-empty problem list, of at most seven entries, if and
// only if the state is `notConfigured`. A non-empty problem list always yields
// `notConfigured`.
//
// **Validates: Requirements 30.1, 30.3**
//
// ---------------------------------------------------------------------------
// The inputs
//
// Exhaustive over the six Token Manager states crossed with the eight failure inputs (no
// failure, and each of the seven `sign_in_failure` kinds), each crossed with a seeded run
// of problem lists from `generated_setting_problems`: empty, or up to one problem per
// setting plus one `malformedSettingsFile`, in any order. Every payload goes through
// `build_sign_in_view` and `serialise_sign_in_view`, then the real `BundledSchemaValidator`
// against the vendored schema, and through `validated_bridge_message_for`, which must send
// it and log nothing. The payload is then parsed and its shape checked against the
// inputs directly.
//
// Needs the JSON dependencies, like the schema cases in `sign_in_view_test.cpp` (task
// 39.5). Without them this file compiles to nothing. Coverage guards assert that every
// state, every failure kind, and a seven-entry problem list occurred.
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <auth/token_manager.h>
#include <entry/extension_settings.h>
#include <transport/schema_validator.h>
#include <ui/bridge_serialisation.h>
#include <ui/sign_in_view.h>

#include "sign_in_view_test_support.h"

#if SESH_AI_TESTS_SIGN_IN_VIEW_HAVE_REAL_SCHEMA_VALIDATION

using sesh_ai::auth::authentication_state;
using sesh_ai::auth::sign_in_failure;
using sesh_ai::entry::SettingProblem;
using sesh_ai::entry::setting_problem_kind_wire_name;
using sesh_ai::tests::SignInTextPayloadValidator;
using sesh_ai::tests::SignInViewDeterministicBytes;
using sesh_ai::tests::generated_setting_problems;
using sesh_ai::tests::locate_sign_in_schema_directory;
using sesh_ai::tests::sign_in_state_schema_path;
using sesh_ai::ui::SignInView;
using sesh_ai::ui::SignInViewState;
using sesh_ai::ui::build_sign_in_view;
using sesh_ai::ui::serialise_sign_in_view;
using sesh_ai::ui::sign_in_view_state_for;
using sesh_ai::ui::to_schema_string;

namespace {

	using Json = nlohmann::json;

	constexpr std::array<authentication_state, 6> every_token_manager_state{
		authentication_state::signed_out,
		authentication_state::awaiting_redirect,
		authentication_state::exchanging_code,
		authentication_state::signed_in,
		authentication_state::refreshing,
		authentication_state::failed,
	};

	constexpr std::array<std::optional<sign_in_failure>, 8> every_failure_input{
		std::optional<sign_in_failure>{},
		std::optional<sign_in_failure>{sign_in_failure::cancelled_or_refused},
		std::optional<sign_in_failure>{sign_in_failure::not_this_sign_in},
		std::optional<sign_in_failure>{sign_in_failure::token_endpoint_unreachable},
		std::optional<sign_in_failure>{sign_in_failure::code_rejected},
		std::optional<sign_in_failure>{sign_in_failure::refresh_token_refused},
		std::optional<sign_in_failure>{sign_in_failure::sign_in_page_could_not_be_opened},
		std::optional<sign_in_failure>{sign_in_failure::secure_random_source_unavailable},
	};

	constexpr std::array<std::string_view, 7> seven_state_spellings{
		"signedOut",
		"awaitingSignIn",
		"exchangingCode",
		"signedIn",
		"refreshing",
		"failed",
		"notConfigured",
	};

	constexpr std::uint32_t problem_lists_per_input = 60;

	bool is_one_of_the_seven_states(std::string_view state)
	{
		for (const std::string_view spelling : seven_state_spellings) {
			if (state == spelling) {
				return true;
			}
		}

		return false;
	}

}

TEST_CASE("Property 36: the sign-in payload's shape follows the state", "[ui][sign_in_view][schema][property]")
{
	const std::filesystem::path schema_directory = locate_sign_in_schema_directory();

	if (schema_directory.empty()) {
		SKIP("the vendored schema bundle is not reachable from this file's path.");
	}

	sesh_ai::transport::BundledSchemaValidator bundled_validator{schema_directory.string()};

	REQUIRE(bundled_validator.load().loaded);

	SignInTextPayloadValidator validator{bundled_validator};
	std::vector<std::string> log_lines;
	const sesh_ai::ui::BridgeLogLineWriter write_log_line = [&log_lines](std::string_view line) {
		log_lines.emplace_back(line);
	};

	std::set<std::string> states_seen;
	std::set<std::size_t> failure_kinds_shown;
	std::size_t largest_problem_list = 0;
	std::size_t not_configured_over_failed = 0;
	std::size_t failed_without_a_recorded_failure = 0;
	std::size_t payload_count = 0;

	for (const authentication_state token_manager_state : every_token_manager_state) {
		for (const std::optional<sign_in_failure>& failure : every_failure_input) {
			for (std::uint32_t seed = 1; seed <= problem_lists_per_input; ++seed) {
				SignInViewDeterministicBytes bytes{
					seed * 977u + static_cast<std::uint32_t>(token_manager_state) * 31u
					+ static_cast<std::uint32_t>(failure.has_value() ? 1 + static_cast<int>(*failure) : 0)};
				const std::vector<SettingProblem> problems = generated_setting_problems(bytes);
				const SignInView view = build_sign_in_view(token_manager_state, failure, problems);
				const std::string payload = serialise_sign_in_view(view);

				CAPTURE(static_cast<int>(token_manager_state), failure.has_value(), problems.size(), payload);

				// It validates against the bundled schema, and the guarded send sends it.
				const sesh_ai::transport::SchemaValidationOutcome outcome =
					validator.validate_against(sign_in_state_schema_path, payload);

				CAPTURE(sesh_ai::transport::render_validation_errors(outcome.errors, 1024));
				REQUIRE(outcome.valid);
				REQUIRE(sesh_ai::ui::validated_bridge_message_for(view, validator, write_log_line).has_value());

				// The shape, read back from the payload itself.
				const Json document = Json::parse(payload);

				REQUIRE(document.is_object());
				REQUIRE(document.contains("state"));
				REQUIRE(document["state"].is_string());

				const std::string state = document["state"].get<std::string>();
				const SignInViewState expected_state = problems.empty()
					? sign_in_view_state_for(token_manager_state)
					: SignInViewState::not_configured;

				REQUIRE(is_one_of_the_seven_states(state));
				REQUIRE(state == to_schema_string(expected_state));

				// A non-empty problem list always yields notConfigured.
				if (!problems.empty()) {
					REQUIRE(state == "notConfigured");
				}

				// A failure reason of 1 to 200 characters if and only if failed.
				REQUIRE(document.contains("failureReason") == (state == "failed"));

				if (state == "failed") {
					REQUIRE(document["failureReason"].is_string());

					const std::string reason = document["failureReason"].get<std::string>();

					REQUIRE(reason.size() >= 1);
					REQUIRE(reason.size() <= 200);

					failure_kinds_shown.insert(failure.has_value() ? 1 + static_cast<std::size_t>(*failure) : 0);
					failed_without_a_recorded_failure += failure.has_value() ? 0 : 1;
				}

				// A non-empty list of at most seven if and only if notConfigured, carrying
				// the problems reported.
				REQUIRE(document.contains("settingProblems"));
				REQUIRE(document["settingProblems"].is_array());

				const Json& listed = document["settingProblems"];

				REQUIRE(listed.size() <= 7);
				REQUIRE(listed.empty() == (state != "notConfigured"));

				if (state == "notConfigured") {
					REQUIRE(listed.size() == problems.size());

					for (std::size_t index = 0; index < problems.size(); ++index) {
						REQUIRE(listed[index]["kind"] == std::string{setting_problem_kind_wire_name(problems[index].kind)});
						REQUIRE(listed[index].contains("setting") == !problems[index].setting_name.empty());

						if (!problems[index].setting_name.empty()) {
							REQUIRE(listed[index]["setting"] == std::string{problems[index].setting_name});
						}
					}

					not_configured_over_failed += token_manager_state == authentication_state::failed ? 1 : 0;
				}

				states_seen.insert(state);
				largest_problem_list = problems.size() > largest_problem_list ? problems.size() : largest_problem_list;
				++payload_count;
			}
		}
	}

	CHECK(log_lines.empty());

	// Coverage guard: every state, every failure input in `failed`, the largest list the
	// Extension Settings can report, and notConfigured winning over failed.
	REQUIRE(payload_count == every_token_manager_state.size() * every_failure_input.size() * problem_lists_per_input);
	REQUIRE(states_seen.size() == 7);
	REQUIRE(failure_kinds_shown.size() == every_failure_input.size());
	REQUIRE(failed_without_a_recorded_failure > 0);
	REQUIRE(largest_problem_list == 7);
	REQUIRE(not_configured_over_failed > 0);
}

#endif
