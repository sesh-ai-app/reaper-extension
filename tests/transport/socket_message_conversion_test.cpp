// Conversion between a Socket.IO message tree and JSON text (task 40.1, requirements
// 4.5 and 29.4).
//
// The message side is a fake that implements the adapter interface
// socket_message_conversion.h documents, because the suite has no socket.io-client-cpp.
// The JSON side is the real nlohmann::json, because the text is what the Envelope Codec
// reads and a stand-in document would only agree with itself.
//
// Three groups: every kind survives a round trip, nesting past the limit is refused in
// both directions, and what JSON cannot carry is refused by name rather than dropped.

#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#if __has_include(<nlohmann/json.hpp>)
	#define SESH_AI_TESTS_HAVE_JSON 1
#else
	#define SESH_AI_TESTS_HAVE_JSON 0
#endif

#if SESH_AI_TESTS_HAVE_JSON
	#include <nlohmann/json.hpp>
#endif

#include <transport/socket_message_conversion.h>

#if SESH_AI_TESTS_HAVE_JSON

namespace {

	using sesh_ai::transport::SocketMessageConversionRefusal;
	using sesh_ai::transport::SocketMessageKind;
	using sesh_ai::transport::maximum_socket_message_depth;

	using Json = nlohmann::json;

	// One node of a fake message tree. Shaped like `sio::message`: a kind, one value
	// for that kind, and children held by shared pointer.
	struct FakeMessage {
		SocketMessageKind kind{SocketMessageKind::null};
		bool boolean{false};
		std::int64_t integer{0};
		double floating_point{0.0};
		std::string string;
		std::vector<std::shared_ptr<FakeMessage>> elements;
		std::map<std::string, std::shared_ptr<FakeMessage>> members;
	};

	using FakeMessagePointer = std::shared_ptr<FakeMessage>;

	FakeMessagePointer make_fake_message(const SocketMessageKind kind)
	{
		auto message = std::make_shared<FakeMessage>();
		message->kind = kind;
		return message;
	}

	struct FakeMessageAdapter {
		using message_pointer = FakeMessagePointer;

		static SocketMessageKind kind_of(const message_pointer& message)
		{
			return message->kind;
		}

		static bool boolean_value(const message_pointer& message)
		{
			return message->boolean;
		}

		static std::int64_t integer_value(const message_pointer& message)
		{
			return message->integer;
		}

		static double floating_point_value(const message_pointer& message)
		{
			return message->floating_point;
		}

		static const std::string& string_value(const message_pointer& message)
		{
			return message->string;
		}

		static const std::vector<message_pointer>& array_elements(const message_pointer& message)
		{
			return message->elements;
		}

		static const std::map<std::string, message_pointer>& object_members(
			const message_pointer& message
		)
		{
			return message->members;
		}

		static message_pointer make_null()
		{
			return make_fake_message(SocketMessageKind::null);
		}

		static message_pointer make_boolean(const bool value)
		{
			auto message = make_fake_message(SocketMessageKind::boolean);
			message->boolean = value;
			return message;
		}

		static message_pointer make_integer(const std::int64_t value)
		{
			auto message = make_fake_message(SocketMessageKind::integer);
			message->integer = value;
			return message;
		}

		static message_pointer make_floating_point(const double value)
		{
			auto message = make_fake_message(SocketMessageKind::floating_point);
			message->floating_point = value;
			return message;
		}

		static message_pointer make_string(std::string value)
		{
			auto message = make_fake_message(SocketMessageKind::string);
			message->string = std::move(value);
			return message;
		}

		static message_pointer make_array(std::vector<message_pointer> elements)
		{
			auto message = make_fake_message(SocketMessageKind::array);
			message->elements = std::move(elements);
			return message;
		}

		static message_pointer make_object(std::map<std::string, message_pointer> members)
		{
			auto message = make_fake_message(SocketMessageKind::object);
			message->members = std::move(members);
			return message;
		}
	};

	sesh_ai::transport::SocketMessageToTextOutcome to_text(const FakeMessagePointer& message)
	{
		return sesh_ai::transport::convert_socket_message_to_json_text<Json, FakeMessageAdapter>(
			message
		);
	}

	sesh_ai::transport::TextToSocketMessageOutcome<FakeMessagePointer> to_message(
		const std::string& text
	)
	{
		return sesh_ai::transport::convert_json_text_to_socket_message<Json, FakeMessageAdapter>(
			text
		);
	}

	// `depth` levels of arrays, the innermost holding nothing, so the tree's depth is
	// exactly `depth`.
	FakeMessagePointer nested_arrays(const std::size_t depth)
	{
		auto message = FakeMessageAdapter::make_array({});
		for (std::size_t level = 1; level < depth; ++level) {
			message = FakeMessageAdapter::make_array({message});
		}
		return message;
	}

	std::string nested_array_text(const std::size_t depth)
	{
		return std::string(depth, '[') + std::string(depth, ']');
	}

}

TEST_CASE("every kind JSON carries survives text to message and back")
{
	const std::string text =
		R"({"array":[1,-2,0.5,"two"],"false":false,"null":null,)"
		R"("object":{"nested":true},"string":"caf\u00e9","true":true})";

	const auto message_outcome = to_message(text);
	REQUIRE_FALSE(message_outcome.refusal);
	REQUIRE(message_outcome.message);

	const auto& members = message_outcome.message->members;
	REQUIRE(members.at("null")->kind == SocketMessageKind::null);
	REQUIRE(members.at("true")->kind == SocketMessageKind::boolean);
	REQUIRE(members.at("true")->boolean);
	REQUIRE_FALSE(members.at("false")->boolean);
	REQUIRE(members.at("string")->string == "caf\xc3\xa9");

	const auto& elements = members.at("array")->elements;
	REQUIRE(elements.size() == 4);
	REQUIRE(elements[0]->kind == SocketMessageKind::integer);
	REQUIRE(elements[0]->integer == 1);
	REQUIRE(elements[1]->kind == SocketMessageKind::integer);
	REQUIRE(elements[1]->integer == -2);
	REQUIRE(elements[2]->kind == SocketMessageKind::floating_point);
	REQUIRE(elements[2]->floating_point == 0.5);
	REQUIRE(elements[3]->string == "two");

	const auto text_outcome = to_text(message_outcome.message);
	REQUIRE_FALSE(text_outcome.refusal);
	REQUIRE(Json::parse(text_outcome.text) == Json::parse(text));
}

TEST_CASE("the extremes of the signed 64-bit range survive a round trip")
{
	const auto smallest = std::numeric_limits<std::int64_t>::min();
	const auto largest = std::numeric_limits<std::int64_t>::max();
	const auto message = FakeMessageAdapter::make_array({
		FakeMessageAdapter::make_integer(smallest),
		FakeMessageAdapter::make_integer(largest)
	});

	const auto text_outcome = to_text(message);
	REQUIRE_FALSE(text_outcome.refusal);

	const auto message_outcome = to_message(text_outcome.text);
	REQUIRE_FALSE(message_outcome.refusal);
	REQUIRE(message_outcome.message->elements[0]->integer == smallest);
	REQUIRE(message_outcome.message->elements[1]->integer == largest);
}

TEST_CASE("nesting up to the limit converts and one level more is refused")
{
	SECTION("a message tree")
	{
		REQUIRE_FALSE(to_text(nested_arrays(maximum_socket_message_depth)).refusal);

		const auto outcome = to_text(nested_arrays(maximum_socket_message_depth + 1));
		REQUIRE(outcome.refusal == SocketMessageConversionRefusal::too_deep);
		REQUIRE(outcome.text.empty());
	}

	SECTION("text")
	{
		REQUIRE_FALSE(to_message(nested_array_text(maximum_socket_message_depth)).refusal);

		const auto outcome = to_message(nested_array_text(maximum_socket_message_depth + 1));
		REQUIRE(outcome.refusal == SocketMessageConversionRefusal::too_deep);
		REQUIRE_FALSE(outcome.message);
	}
}

TEST_CASE("what JSON cannot carry is refused rather than dropped")
{
	SECTION("binary, even as one member among valid ones")
	{
		const auto message = FakeMessageAdapter::make_object({
			{"type", FakeMessageAdapter::make_string("state:prompt")},
			{"attachment", make_fake_message(SocketMessageKind::binary)}
		});

		const auto outcome = to_text(message);
		REQUIRE(outcome.refusal == SocketMessageConversionRefusal::binary_value);
		REQUIRE(outcome.text.empty());
	}

	SECTION("an empty pointer, which the library leaves for a value it could not read")
	{
		const auto message = FakeMessageAdapter::make_array({FakeMessagePointer{}});
		REQUIRE(to_text(message).refusal == SocketMessageConversionRefusal::missing_value);
	}

	SECTION("a non-finite double")
	{
		const auto message = FakeMessageAdapter::make_floating_point(
			std::numeric_limits<double>::quiet_NaN()
		);
		REQUIRE(to_text(message).refusal == SocketMessageConversionRefusal::non_finite_number);
	}

	SECTION("a kind the adapter does not recognise")
	{
		const auto message = make_fake_message(SocketMessageKind::unrecognised);
		REQUIRE(to_text(message).refusal == SocketMessageConversionRefusal::unrecognised_value);
	}

	SECTION("a string that is not UTF-8, which nlohmann throws for, without the exception escaping")
	{
		const auto outcome = to_text(FakeMessageAdapter::make_string("\xff\xfe"));
		REQUIRE(outcome.refusal == SocketMessageConversionRefusal::conversion_failed);
		REQUIRE(outcome.text.empty());
	}

	SECTION("an integer above the signed 64-bit range")
	{
		REQUIRE(to_message("[18446744073709551615]").refusal
			== SocketMessageConversionRefusal::integer_out_of_range);
	}

	SECTION("text that is not JSON")
	{
		const auto outcome = to_message(R"({"type":)");
		REQUIRE(outcome.refusal == SocketMessageConversionRefusal::malformed_text);
		REQUIRE_FALSE(outcome.message);
	}
}

#else

TEST_CASE("the Socket.IO message conversion needs nlohmann/json")
{
	SKIP(
		"nlohmann/json is not on the include path, so the conversion cannot be driven against "
		"real JSON text. Configure with a vcpkg toolchain."
	);
}

#endif
