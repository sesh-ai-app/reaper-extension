// Reading the token endpoint's answer into `token_endpoint_response` (design "CEF Token
// Endpoint", requirement 29.10).
//
// The CEF Token Endpoint's request client collects the body here as CEF delivers it, and
// reads it here when the request completes, inside that callback. The adapter never
// holds the body anywhere else and never builds a JSON document.
//
// ---------------------------------------------------------------------------
// No document at all
//
// The design asks that the parsed document be discarded inside the callback, so that no
// JSON value holding a token outlives the request. This goes one step further and never
// builds one: the body is read with nlohmann/json's SAX interface, which hands each string
// over as a reference to the parser's own buffer. Every string is adopted into a
// `secret_string` on arrival, which zeroises that buffer, and only the fields the Token
// Manager reads are kept. The body itself is held in storage reserved once at its cap,
// so it never reallocates, and is overwritten as soon as it has been read.
//
// What is beyond reach, and stated so nobody assumes otherwise: nlohmann's lexer keeps a
// scratch copy of the raw characters of the token it is reading, for its error messages,
// and frees it without zeroing. CEF's own network buffers are the same.
//
// ---------------------------------------------------------------------------
// The cap
//
// 64 KiB. Cognito's token response is a few kilobytes: three JWTs and four short
// fields. A body past the cap is not read, and the response then carries the status and
// nothing else, which the Token Manager refuses as an unusable answer.
//
// Needs nlohmann/json. The library always has it; the suite guards its test with
// `__has_include`, as `tests/ui/bridge_parsing_test.cpp` does.

#ifndef SESH_AI_AUTH_TOKEN_ENDPOINT_RESPONSE_READING_H
#define SESH_AI_AUTH_TOKEN_ENDPOINT_RESPONSE_READING_H

#include <auth/secret_string.h>
#include <auth/token_manager.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

namespace sesh_ai::auth
{
	inline constexpr std::size_t maximum_token_endpoint_response_body_bytes = 64 * 1024;

	// The body as CEF delivers it, in pieces. Zeroised when read, when it overflows, and
	// when destroyed.
	class TokenEndpointResponseBody
	{
	public:
		TokenEndpointResponseBody()
		{
			bytes_.reserve(maximum_token_endpoint_response_body_bytes);
		}

		~TokenEndpointResponseBody()
		{
			clear();
		}

		TokenEndpointResponseBody(const TokenEndpointResponseBody&) = delete;
		TokenEndpointResponseBody& operator=(const TokenEndpointResponseBody&) = delete;
		TokenEndpointResponseBody(TokenEndpointResponseBody&&) = delete;
		TokenEndpointResponseBody& operator=(TokenEndpointResponseBody&&) = delete;

		void append(const void* data, std::size_t length)
		{
			if (overflowed_ || data == nullptr || length == 0)
			{
				return;
			}

			if (length > maximum_token_endpoint_response_body_bytes - bytes_.size())
			{
				overflowed_ = true;
				clear();
				return;
			}

			bytes_.append(static_cast<const char*>(data), length);
		}

		bool overflowed() const { return overflowed_; }

		std::string_view text() const { return bytes_; }

		void clear()
		{
			detail::overwrite_with_zeros(bytes_.data(), bytes_.size());
			bytes_.clear();
		}

	private:
		std::string bytes_;
		bool overflowed_ = false;
	};

	namespace detail
	{
		// A SAX consumer for nlohmann/json that keeps the top-level fields of a token
		// response and nothing else. The root has to be an object; nested values are
		// stepped over.
		class token_endpoint_response_reader
		{
		public:
			using json = nlohmann::json;

			explicit token_endpoint_response_reader(token_endpoint_response& response)
				: response_{response}
			{
			}

			bool null() { return value_read(); }
			bool boolean(bool) { return value_read(); }

			bool number_integer(json::number_integer_t value)
			{
				if (at_top_level() && current_key_ == "expires_in")
				{
					response_.expires_in_seconds = static_cast<long long>(value);
				}

				return value_read();
			}

			bool number_unsigned(json::number_unsigned_t value)
			{
				if (at_top_level() && current_key_ == "expires_in")
				{
					constexpr auto largest = static_cast<json::number_unsigned_t>(std::numeric_limits<long long>::max());
					response_.expires_in_seconds = static_cast<long long>(value > largest ? largest : value);
				}

				return value_read();
			}

			bool number_float(json::number_float_t, const json::string_t&) { return value_read(); }

			// `value` is the parser's own buffer. Adopting it zeroises it, whatever the
			// field turns out to be.
			bool string(json::string_t& value)
			{
				secret_string adopted = secret_string::adopt(value);

				if (at_top_level())
				{
					if (current_key_ == "access_token")
					{
						response_.access_token = std::move(adopted);
					}
					else if (current_key_ == "id_token")
					{
						response_.id_token = std::move(adopted);
					}
					else if (current_key_ == "refresh_token")
					{
						response_.refresh_token = std::move(adopted);
					}
					else if (current_key_ == "token_type")
					{
						response_.token_type = adopted.reveal();
					}
					else if (current_key_ == "error")
					{
						response_.error = adopted.reveal();
					}
					else if (current_key_ == "error_description")
					{
						response_.error_description = adopted.reveal();
					}
				}

				return value_read();
			}

			bool binary(json::binary_t&) { return value_read(); }

			bool start_object(std::size_t)
			{
				return open_container(true);
			}

			bool key(json::string_t& value)
			{
				if (depth_ == 1)
				{
					current_key_ = value;
				}

				return true;
			}

			bool end_object()
			{
				return close_container();
			}

			bool start_array(std::size_t)
			{
				return open_container(false);
			}

			bool end_array()
			{
				return close_container();
			}

			bool parse_error(std::size_t, const std::string&, const nlohmann::detail::exception&)
			{
				return false;
			}

		private:
			bool at_top_level() const { return depth_ == 1; }

			bool value_read()
			{
				// A bare value at the root is not a token response.
				if (depth_ == 0)
				{
					return false;
				}

				if (depth_ == 1)
				{
					current_key_.clear();
				}

				return true;
			}

			bool open_container(bool is_object)
			{
				if (depth_ == 0 && !is_object)
				{
					return false;
				}

				if (depth_ == 1)
				{
					current_key_.clear();
				}

				++depth_;
				return true;
			}

			bool close_container()
			{
				--depth_;
				return true;
			}

			token_endpoint_response& response_;
			std::size_t depth_ = 0;
			std::string current_key_;
		};
	}

	// The response the Token Manager is handed for an answered request. Called inside the
	// request client's completion callback. Clears `body` before it returns, whatever it
	// held.
	//
	// A body that is not a JSON object, or that overflowed the cap, yields the status and
	// nothing else. Any token read before a parse error is dropped, so a truncated body
	// cannot produce half a token set.
	inline token_endpoint_response read_token_endpoint_response(int http_status_code, TokenEndpointResponseBody& body)
	{
		token_endpoint_response response;

		response.transport_succeeded = true;
		response.http_status_code = http_status_code;

		if (!body.overflowed())
		{
			const std::string_view text = body.text();
			detail::token_endpoint_response_reader reader{response};

			const bool read_whole_object = nlohmann::json::sax_parse(
				text.data(),
				text.data() + text.size(),
				&reader,
				nlohmann::json::input_format_t::json,
				true,
				false);

			if (!read_whole_object)
			{
				token_endpoint_response unread;

				unread.transport_succeeded = true;
				unread.http_status_code = http_status_code;
				response = std::move(unread);
			}
		}

		body.clear();

		return response;
	}
}

#endif
