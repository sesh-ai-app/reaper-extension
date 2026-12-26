// Conversion between a Socket.IO message tree and JSON text (task 40.1, requirements
// 4.5 and 29.4).
//
// socket.io-client-cpp hands every event's data over as a `sio::message` tree and takes
// one back to emit, while the Envelope Codec reads and writes text. This header is the
// step between the two, so the codec keeps its text interface and never learns what a
// `sio::message` is. Both directions run on the Network Worker or the library's io
// thread, never on the main thread.
//
// ---------------------------------------------------------------------------
// Written over a minimal message interface, not over `sio::message`
//
// The Catch2 suite compiles no src/*.cpp and has no socket.io include path, so this
// header cannot name the library. It is templated on a `MessageAdapter` instead, which
// transport_client.cpp implements over `sio::message` and the suite implements over a
// fake. An adapter provides:
//
//     using message_pointer = ...;   // copyable, default-constructs empty, tests as bool
//     static SocketMessageKind kind_of(const message_pointer&);
//     static bool boolean_value(const message_pointer&);
//     static std::int64_t integer_value(const message_pointer&);
//     static double floating_point_value(const message_pointer&);
//     static const std::string& string_value(const message_pointer&);
//     static const std::vector<message_pointer>& array_elements(const message_pointer&);
//     static const std::map<std::string, message_pointer>& object_members(const message_pointer&);
//     static message_pointer make_null();
//     static message_pointer make_boolean(bool);
//     static message_pointer make_integer(std::int64_t);
//     static message_pointer make_floating_point(double);
//     static message_pointer make_string(std::string);
//     static message_pointer make_array(std::vector<message_pointer>);
//     static message_pointer make_object(std::map<std::string, message_pointer>);
//
// Each reader is called only for a pointer whose `kind_of` named that kind, and never
// for an empty pointer, so an adapter can forward straight to the library's getters.
// That matters for `sio::message`, whose base-class getters `assert(false)`.
//
// It is also templated on the JSON type, as the Envelope Codec is, so this header names
// no JSON library either. transport_client.cpp instantiates it with nlohmann::json.
//
// ---------------------------------------------------------------------------
// Defensive in both directions
//
// The inbound tree is built by the library from the server's text, so it is untrusted.
// The outbound text is the codec's, and it is checked the same way rather than trusted
// for being ours. Four rules:
//
// **A depth limit.** Both walks recurse, one level per array or object, so a document
// nested deeply enough would exhaust the stack of whichever thread runs it.
// `maximum_socket_message_depth` bounds that. No envelope comes near it: the project
// context snapshot, the deepest bundled payload, nests about ten levels.
//
// **Refusal of what JSON cannot carry.** A binary message, a non-finite double, an
// integer outside the range of `std::int64_t` (the only integer `sio::message` holds),
// an empty pointer, and a kind the adapter does not recognise are each refused, by
// name. None is dropped or rewritten: nlohmann would write NaN as `null`, and dropping a
// member would hand the codec an envelope that is not the one that arrived. The empty
// pointer is not hypothetical. At the pinned commit, `from_json` in
// `src/internal/sio_packet.cpp` returns one for an integer above `INT64_MAX` and for a
// binary placeholder whose index is out of range.
//
// **No exception escapes.** Both entry points are `noexcept` and catch everything.
// They run inside the library's callbacks, where an exception ends the io thread, and
// nlohmann's `dump` throws for a string that is not valid UTF-8.
//
// **Text is parsed without exceptions** (`allow_exceptions` false), as the codec does,
// so malformed text is a refusal rather than a caught exception.
//
// The recursive helpers write through an out parameter and return only a refusal, and
// the outcomes are filled by assignment after default construction. No small helper
// returns a `std::string` into an aggregate initialiser, so the MSVC 14.52 miscompile
// recorded in compiler_workarounds.h has nothing here to act on.

#ifndef SESH_AI_TRANSPORT_SOCKET_MESSAGE_CONVERSION_H
#define SESH_AI_TRANSPORT_SOCKET_MESSAGE_CONVERSION_H

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sesh_ai::transport {

	// How many levels of nesting either direction accepts. A scalar at the top is depth
	// 1, and each array or object puts its contents one level deeper.
	inline constexpr std::size_t maximum_socket_message_depth{64};

	// The kinds a Socket.IO message can have, as the adapter reports them.
	// `unrecognised` is for anything the adapter cannot place, so a kind a later library
	// adds is refused rather than misread.
	enum class SocketMessageKind {
		null,
		boolean,
		integer,
		floating_point,
		string,
		binary,
		array,
		object,
		unrecognised
	};

	// Why a conversion was refused.
	enum class SocketMessageConversionRefusal {
		too_deep,
		missing_value,
		binary_value,
		non_finite_number,
		integer_out_of_range,
		unrecognised_value,
		malformed_text,
		conversion_failed
	};

	// A short, fixed description for the log line. It names the problem and nothing
	// from the message, which may hold anything the server sent.
	inline std::string_view describe_socket_message_conversion_refusal(
		const SocketMessageConversionRefusal refusal
	)
	{
		switch (refusal) {
			case SocketMessageConversionRefusal::too_deep:
				return "nested deeper than the conversion allows";
			case SocketMessageConversionRefusal::missing_value:
				return "a value in the message tree is missing";
			case SocketMessageConversionRefusal::binary_value:
				return "binary data cannot be carried as JSON text";
			case SocketMessageConversionRefusal::non_finite_number:
				return "a number is not finite";
			case SocketMessageConversionRefusal::integer_out_of_range:
				return "an integer is outside the signed 64-bit range";
			case SocketMessageConversionRefusal::unrecognised_value:
				return "a value has a type the conversion does not recognise";
			case SocketMessageConversionRefusal::malformed_text:
				return "the text is not JSON";
			case SocketMessageConversionRefusal::conversion_failed:
				return "the conversion failed";
		}

		return "the conversion failed";
	}

	// A message tree turned into text. `text` is empty when `refusal` is set.
	struct SocketMessageToTextOutcome {
		std::string text;
		std::optional<SocketMessageConversionRefusal> refusal;
	};

	// Text turned into a message tree. `message` is empty when `refusal` is set.
	template <typename MessagePointer>
	struct TextToSocketMessageOutcome {
		MessagePointer message;
		std::optional<SocketMessageConversionRefusal> refusal;
	};

	namespace detail {

		// Writes `message`, which sits at `depth`, into `document`.
		template <typename Json, typename MessageAdapter>
		std::optional<SocketMessageConversionRefusal> write_socket_message_into_document(
			const typename MessageAdapter::message_pointer& message,
			const std::size_t depth,
			Json& document
		)
		{
			if (depth > maximum_socket_message_depth) {
				return SocketMessageConversionRefusal::too_deep;
			}

			if (!message) {
				return SocketMessageConversionRefusal::missing_value;
			}

			switch (MessageAdapter::kind_of(message)) {
				case SocketMessageKind::null:
					document = nullptr;
					return std::nullopt;
				case SocketMessageKind::boolean:
					document = MessageAdapter::boolean_value(message);
					return std::nullopt;
				case SocketMessageKind::integer:
					document = MessageAdapter::integer_value(message);
					return std::nullopt;
				case SocketMessageKind::floating_point: {
					const double value = MessageAdapter::floating_point_value(message);
					if (!std::isfinite(value)) {
						return SocketMessageConversionRefusal::non_finite_number;
					}
					document = value;
					return std::nullopt;
				}
				case SocketMessageKind::string:
					document = MessageAdapter::string_value(message);
					return std::nullopt;
				case SocketMessageKind::binary:
					return SocketMessageConversionRefusal::binary_value;
				case SocketMessageKind::array: {
					document = Json::array();
					for (const auto& element : MessageAdapter::array_elements(message)) {
						Json element_document;
						const auto refusal = write_socket_message_into_document<Json, MessageAdapter>(
							element,
							depth + 1,
							element_document
						);
						if (refusal) {
							return refusal;
						}
						document.push_back(std::move(element_document));
					}
					return std::nullopt;
				}
				case SocketMessageKind::object: {
					document = Json::object();
					for (const auto& [key, value] : MessageAdapter::object_members(message)) {
						Json member_document;
						const auto refusal = write_socket_message_into_document<Json, MessageAdapter>(
							value,
							depth + 1,
							member_document
						);
						if (refusal) {
							return refusal;
						}
						document[key] = std::move(member_document);
					}
					return std::nullopt;
				}
				case SocketMessageKind::unrecognised:
					break;
			}

			return SocketMessageConversionRefusal::unrecognised_value;
		}

		// Builds the message for `document`, which sits at `depth`, into `message`.
		template <typename Json, typename MessageAdapter>
		std::optional<SocketMessageConversionRefusal> build_socket_message_from_document(
			const Json& document,
			const std::size_t depth,
			typename MessageAdapter::message_pointer& message
		)
		{
			using message_pointer = typename MessageAdapter::message_pointer;

			if (depth > maximum_socket_message_depth) {
				return SocketMessageConversionRefusal::too_deep;
			}

			if (document.is_null()) {
				message = MessageAdapter::make_null();
				return std::nullopt;
			}

			if (document.is_boolean()) {
				message = MessageAdapter::make_boolean(document.template get<bool>());
				return std::nullopt;
			}

			// Before the signed check, because nlohmann reports an unsigned integer as an
			// integer too, and a non-negative literal in the text parses as unsigned.
			if (document.is_number_unsigned()) {
				const auto value = document.template get<std::uint64_t>();
				if (value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
					return SocketMessageConversionRefusal::integer_out_of_range;
				}
				message = MessageAdapter::make_integer(static_cast<std::int64_t>(value));
				return std::nullopt;
			}

			if (document.is_number_integer()) {
				message = MessageAdapter::make_integer(document.template get<std::int64_t>());
				return std::nullopt;
			}

			if (document.is_number_float()) {
				const auto value = document.template get<double>();
				if (!std::isfinite(value)) {
					return SocketMessageConversionRefusal::non_finite_number;
				}
				message = MessageAdapter::make_floating_point(value);
				return std::nullopt;
			}

			if (document.is_string()) {
				message = MessageAdapter::make_string(document.template get<std::string>());
				return std::nullopt;
			}

			if (document.is_array()) {
				std::vector<message_pointer> elements;
				elements.reserve(document.size());
				for (const auto& element_document : document) {
					message_pointer element;
					const auto refusal = build_socket_message_from_document<Json, MessageAdapter>(
						element_document,
						depth + 1,
						element
					);
					if (refusal) {
						return refusal;
					}
					elements.push_back(std::move(element));
				}
				message = MessageAdapter::make_array(std::move(elements));
				return std::nullopt;
			}

			if (document.is_object()) {
				std::map<std::string, message_pointer> members;
				for (const auto& member : document.items()) {
					message_pointer value;
					const auto refusal = build_socket_message_from_document<Json, MessageAdapter>(
						member.value(),
						depth + 1,
						value
					);
					if (refusal) {
						return refusal;
					}
					members.emplace(member.key(), std::move(value));
				}
				message = MessageAdapter::make_object(std::move(members));
				return std::nullopt;
			}

			// Binary, or a discarded value. Neither comes out of parsing text, and
			// neither is something a Socket.IO message should be built from.
			return SocketMessageConversionRefusal::unrecognised_value;
		}

	}

	// The inbound direction: the tree the library delivered for an `envelope` event, as
	// the text the Envelope Codec decodes.
	template <typename Json, typename MessageAdapter>
	SocketMessageToTextOutcome convert_socket_message_to_json_text(
		const typename MessageAdapter::message_pointer& message
	) noexcept
	{
		SocketMessageToTextOutcome outcome;

		try {
			Json document;
			const auto refusal =
				detail::write_socket_message_into_document<Json, MessageAdapter>(message, 1, document);
			if (refusal) {
				outcome.refusal = refusal;
				return outcome;
			}

			outcome.text = document.dump();
		} catch (...) {
			outcome.text.clear();
			outcome.refusal = SocketMessageConversionRefusal::conversion_failed;
		}

		return outcome;
	}

	// The outbound direction: the text the Envelope Codec encoded, as the tree the
	// library emits.
	template <typename Json, typename MessageAdapter>
	TextToSocketMessageOutcome<typename MessageAdapter::message_pointer>
	convert_json_text_to_socket_message(const std::string_view text) noexcept
	{
		TextToSocketMessageOutcome<typename MessageAdapter::message_pointer> outcome;

		try {
			const Json document = Json::parse(text.begin(), text.end(), nullptr, false);
			if (document.is_discarded()) {
				outcome.refusal = SocketMessageConversionRefusal::malformed_text;
				return outcome;
			}

			typename MessageAdapter::message_pointer message;
			const auto refusal =
				detail::build_socket_message_from_document<Json, MessageAdapter>(document, 1, message);
			if (refusal) {
				outcome.refusal = refusal;
				return outcome;
			}

			outcome.message = std::move(message);
		} catch (...) {
			outcome.message = typename MessageAdapter::message_pointer{};
			outcome.refusal = SocketMessageConversionRefusal::conversion_failed;
		}

		return outcome;
	}

}

#endif
