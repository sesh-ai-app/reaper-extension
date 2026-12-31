// The `request:<tool_name>` envelopes the server actually sends, read from
// `tests/fixtures/tool-call-requests.json`.
//
// That file is generated in the Sesh AI monorepo by
// `server/mcp-server/scripts/tool-call-contract-fixture.js`, which drives the real Tool
// Relay against a capturing socket for every one of the 42 tools. It is the one
// artefact both sides of the wire are tested against. The relay nesting the tool input
// under `parameters` while this extension read it from the payload root passed both
// suites, because each side tested against its own idea of the envelope.
//
// The split of checks mirrors the schema bundle (ADR 0019 in the monorepo). The
// monorepo fails its own suite when this file is not what the relay emits today, which
// is the freshness half and the only place it can live. This repository runs its real
// reader over whatever was committed, which is the half only it can run.
//
// A missing fixture fails rather than skips. It ships in this repository, so its
// absence is a broken checkout, and a contract test that skips is one that tested
// nothing.

#ifndef SESH_AI_TESTS_TRANSPORT_TOOL_CALL_CONTRACT_FIXTURE_H
#define SESH_AI_TESTS_TRANSPORT_TOOL_CALL_CONTRACT_FIXTURE_H

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include <transport/envelope.h>

namespace sesh_ai_tests {

	inline constexpr std::string_view tool_request_envelope_prefix{"request:"};

	// One envelope from the fixture, in the parsed form the Message Dispatcher hands on.
	struct ContractToolCall {
		std::string tool_name;
		sesh_ai::transport::InboundEnvelope envelope;
	};

	struct ToolCallContractFixture {
		std::vector<std::string> tool_names;
		std::vector<ContractToolCall> calls;

		// Empty when the file was found and parsed.
		std::string problem;
	};

	// `tests/fixtures/tool-call-requests.json`, from this header's own path. `__FILE__`
	// is absolute under CMake, which hands the compiler absolute include paths.
	inline std::filesystem::path tool_call_contract_fixture_path()
	{
		return std::filesystem::path{__FILE__}.parent_path().parent_path()
			/ "fixtures" / "tool-call-requests.json";
	}

	inline ToolCallContractFixture load_tool_call_contract_fixture()
	{
		ToolCallContractFixture fixture;
		const std::filesystem::path path = tool_call_contract_fixture_path();

		std::ifstream stream{path};

		if (!stream) {
			fixture.problem = "could not open " + path.string();

			return fixture;
		}

		const nlohmann::json document = nlohmann::json::parse(stream, nullptr, false);

		if (document.is_discarded() || !document.is_object()
			|| !document.contains("toolNames") || !document.contains("envelopes")) {
			fixture.problem = path.string() + " is not the generated fixture";

			return fixture;
		}

		for (const nlohmann::json& tool_name : document.at("toolNames")) {
			fixture.tool_names.push_back(tool_name.get<std::string>());
		}

		for (const nlohmann::json& envelope : document.at("envelopes")) {
			ContractToolCall call;
			call.envelope.type = envelope.at("type").get<std::string>();
			call.envelope.request_id = envelope.value("requestId", std::string{});
			call.envelope.payload = envelope.at("payload");

			if (call.envelope.type.rfind(tool_request_envelope_prefix, 0) == 0) {
				call.tool_name = call.envelope.type.substr(tool_request_envelope_prefix.size());
			}

			fixture.calls.push_back(std::move(call));
		}

		return fixture;
	}

}

#endif
