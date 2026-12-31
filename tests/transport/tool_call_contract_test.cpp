// The `request:<tool_name>` contract with the server, read from what the server sends.
//
// Every other case in this suite builds its own envelope, which is how the extension
// came to read tool input from the payload root while the Tool Relay nested it under
// `parameters`: both suites passed, and every tool call failed in REAPER with "it carried
// no readable input object". The envelopes here are not written in this file. They are
// `tests/fixtures/tool-call-requests.json`, generated from the real relay in the
// monorepo — see `tool_call_contract_fixture.h` for how each repository's CI keeps it
// honest.

#include <algorithm>
#include <cstddef>
#include <set>
#include <string>
#include <string_view>
#include <variant>

#include <catch2/catch_test_macros.hpp>

#if __has_include(<nlohmann/json.hpp>)
	#define SESH_AI_TESTS_HAVE_JSON 1
#else
	#define SESH_AI_TESTS_HAVE_JSON 0
#endif

#if SESH_AI_TESTS_HAVE_JSON
	#include <nlohmann/json.hpp>

	#include <transport/envelope.h>
	#include <transport/schema_validator.h>
	#include <transport/tool_call_reader.h>

	#include "tool_call_contract_fixture.h"
#endif

#if SESH_AI_TESTS_HAVE_JSON

namespace {

	using sesh_ai::transport::InboundEnvelope;
	using sesh_ai::transport::ToolCallReadOutcome;
	using sesh_ai::transport::read_tool_call_reporting;

	using Json = nlohmann::json;

}

TEST_CASE("the server's tool call fixture covers every tool this build implements", "[contract]")
{
	const sesh_ai_tests::ToolCallContractFixture fixture =
		sesh_ai_tests::load_tool_call_contract_fixture();

	INFO(fixture.problem);
	REQUIRE(fixture.problem.empty());

	std::set<std::string> implemented;

	for (const sesh_ai::transport::ToolOutputSchemaBinding& binding :
		sesh_ai::transport::tool_output_schema_bindings) {
		implemented.insert(std::string{binding.tool_name});
	}

	const std::set<std::string> sent(fixture.tool_names.begin(), fixture.tool_names.end());

	// The same 42 on both sides. A tool the server sends and this build does not know
	// is requirement 23.6's unknown tool; one this build implements and the server never
	// sends is dead code. Either is a protocol change that should be seen here.
	CHECK(sent == implemented);
	CHECK(sent.size() == 42);

	for (const std::string& tool_name : fixture.tool_names) {
		const std::size_t calls_for_tool = static_cast<std::size_t>(std::count_if(
			fixture.calls.begin(),
			fixture.calls.end(),
			[&tool_name](const sesh_ai_tests::ContractToolCall& call) {
				return call.tool_name == tool_name;
			}));

		INFO("tool: " << tool_name);
		CHECK(calls_for_tool > 0);
	}
}

TEST_CASE("every tool call the server sends reads as a call, with its input from parameters", "[contract]")
{
	const sesh_ai_tests::ToolCallContractFixture fixture =
		sesh_ai_tests::load_tool_call_contract_fixture();

	INFO(fixture.problem);
	REQUIRE(fixture.problem.empty());
	REQUIRE_FALSE(fixture.calls.empty());

	for (const sesh_ai_tests::ContractToolCall& call : fixture.calls) {
		const ToolCallReadOutcome<Json> outcome =
			read_tool_call_reporting<InboundEnvelope, Json>(call.tool_name, call.envelope);

		INFO("request: " << call.envelope.request_id << " problem: " << outcome.payload_problem);

		// Readable means every field the named tool takes read cleanly, and every
		// selector it addresses was read — `check_tool_input_fields` and
		// `read_track_selectors` both ran against the unwrapped input.
		REQUIRE(outcome.payload_was_readable());
		CHECK(outcome.call.tool_name == call.tool_name);
		CHECK(outcome.call.request_id == call.envelope.request_id);

		// And the input the handlers read is the `parameters` object, not the payload.
		REQUIRE(call.envelope.payload.contains("parameters"));
		CHECK(outcome.call.validated_input == &call.envelope.payload.at("parameters"));
	}
}

TEST_CASE("the server sends name patterns to the two track state tools, and they read as patterns", "[contract]")
{
	// `list_tracks` and `set_track_state` take the general `trackSelector`, so the
	// server's generators draw name patterns for them as for every other tool. A fixture
	// without one would let a reader that refused patterns pass the case above.
	const sesh_ai_tests::ToolCallContractFixture fixture =
		sesh_ai_tests::load_tool_call_contract_fixture();

	INFO(fixture.problem);
	REQUIRE(fixture.problem.empty());

	for (const std::string_view tool_name : {"list_tracks", "set_track_state"}) {
		std::size_t pattern_selectors = 0;

		for (const sesh_ai_tests::ContractToolCall& call : fixture.calls) {
			if (call.tool_name != tool_name) {
				continue;
			}

			const ToolCallReadOutcome<Json> outcome =
				read_tool_call_reporting<InboundEnvelope, Json>(call.tool_name, call.envelope);

			INFO("request: " << call.envelope.request_id << " problem: " << outcome.payload_problem);
			REQUIRE(outcome.payload_was_readable());

			pattern_selectors += static_cast<std::size_t>(std::count_if(
				outcome.call.track_selectors.begin(),
				outcome.call.track_selectors.end(),
				[](const sesh_ai::daw::TrackSelector& selector) {
					return std::holds_alternative<sesh_ai::daw::TrackNamePatternSelector>(selector);
				}));
		}

		INFO("tool: " << tool_name);
		CHECK(pattern_selectors > 0);
	}
}

#else

TEST_CASE("the tool call contract needs nlohmann/json")
{
	SKIP(
		"nlohmann/json is not on the include path, so the server's fixture cannot be read. "
		"Configure with a vcpkg toolchain."
	);
}

#endif
