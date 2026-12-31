// The CEF Token Endpoint's decisions, without CEF (design "CEF Token Endpoint",
// decision D3, requirements 17.4, 29.9, 29.10).
//
// The production `TokenEndpoint` is `ui/cef_token_endpoint.cpp`, and the suite cannot
// compile it because it names CEF. So everything that endpoint decides is here, and the
// adapter is left with the CEF calls alone:
//
//   - **The request body.** The `application/x-www-form-urlencoded` form
//     `token_endpoint_request` names, built straight into a `secret_string`. There is no
//     `client_secret` field to fill, because this is a public client
//     (`auth/authorization_request.h`).
//   - **The log line.** The grant, how the exchange completed, the HTTP status, and
//     Cognito's `error` code. Never a token value and never the body (29.10).
//   - **The exchange itself**, as `exchange_through_completion_slot`: refuse when CEF is
//     not initialized, begin an exchange on the completion slot, post the request, wait,
//     and write the line. The posting is a callable, so the suite drives this with a
//     recorder and the adapter passes a `CefPostTask`.
//
// Parsing the response body needs nlohmann/json, which the suite does not always have,
// so that lives beside this in `auth/token_endpoint_response_reading.h`.
//
// ---------------------------------------------------------------------------
// Which thread writes the line
//
// The Network Worker, inside `exchange`, after the wait returns. The CEF callback writes
// nothing. `entry::ExtensionLog` is not safe off the thread that owns it: its counters
// are plain, and on Windows CEF's UI thread is a thread of its own. Everything the line
// needs (the status and Cognito's `error`) already travels back in
// `token_endpoint_response`, and how the exchange completed travels back in
// `token_exchange_completion`, so there is nothing the callback would know that the
// worker does not.
//
// ---------------------------------------------------------------------------
// CEF not initialized
//
// Fails as retryable, `transport_succeeded = false`, without beginning an exchange.
// CEF is initialized when the panel first opens, so a refresh due before that, which
// cannot happen in practice because sign-in needs the panel, would be tried again 30
// seconds later rather than ending the session (decision D9).

#ifndef SESH_AI_AUTH_TOKEN_ENDPOINT_EXCHANGE_H
#define SESH_AI_AUTH_TOKEN_ENDPOINT_EXCHANGE_H

#include <auth/secret_string.h>
#include <auth/token_exchange_completion_slot.h>
#include <auth/token_manager.h>

#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

namespace sesh_ai::auth
{
	// The `grant_type` value, which is also what the log line names.
	inline const char* describe_token_grant(token_grant grant)
	{
		switch (grant)
		{
			case token_grant::authorization_code: return "authorization_code";
			case token_grant::refresh_token: return "refresh_token";
		}

		return "unknown";
	}

	inline constexpr char token_endpoint_request_content_type[] = "application/x-www-form-urlencoded";

	namespace detail
	{
		// RFC 3986's unreserved characters. Everything else is percent-encoded, which every
		// form decoder accepts, so the encoding never has to decide what a `+` means.
		inline bool is_form_unreserved_character(unsigned char character)
		{
			return (character >= 'A' && character <= 'Z')
				|| (character >= 'a' && character <= 'z')
				|| (character >= '0' && character <= '9')
				|| character == '-' || character == '.' || character == '_' || character == '~';
		}

		inline std::size_t form_url_encoded_length(std::string_view value)
		{
			std::size_t length = 0;

			for (const char character : value)
			{
				length += is_form_unreserved_character(static_cast<unsigned char>(character)) ? 1 : 3;
			}

			return length;
		}

		inline void append_form_url_encoded(std::string& destination, std::string_view value)
		{
			constexpr char hexadecimal_digits[] = "0123456789ABCDEF";

			for (const char character : value)
			{
				const auto byte = static_cast<unsigned char>(character);

				if (is_form_unreserved_character(byte))
				{
					destination.push_back(character);
				}
				else
				{
					destination.push_back('%');
					destination.push_back(hexadecimal_digits[byte >> 4]);
					destination.push_back(hexadecimal_digits[byte & 0x0F]);
				}
			}
		}

		struct form_field
		{
			std::string_view name;
			std::string_view value;
		};

		// The body is built once into storage reserved at its final length, so it never
		// reallocates. A reallocation would free a partial copy of the code or the refresh
		// token without zeroing it.
		template <std::size_t field_count>
		secret_string encode_form(const std::array<form_field, field_count>& fields)
		{
			std::size_t length = 0;

			for (const form_field& field : fields)
			{
				length += form_url_encoded_length(field.name) + 1 + form_url_encoded_length(field.value);
			}

			length += field_count - 1;

			std::string body;
			body.reserve(length);

			for (std::size_t index = 0; index < field_count; ++index)
			{
				if (index > 0)
				{
					body.push_back('&');
				}

				append_form_url_encoded(body, fields[index].name);
				body.push_back('=');
				append_form_url_encoded(body, fields[index].value);
			}

			return secret_string::adopt(body);
		}
	}

	// The form body of one token request (RFC 6749 sections 4.1.3 and 6, with RFC 7636's
	// `code_verifier`). Only the fields the request's grant uses are written, and there
	// is no `client_secret` (requirement 17.4).
	inline secret_string token_endpoint_request_body(const token_endpoint_request& request)
	{
		const std::string_view grant_type = describe_token_grant(request.grant);

		if (request.grant == token_grant::refresh_token)
		{
			return detail::encode_form(std::array<detail::form_field, 3>{{
				{"grant_type", grant_type},
				{"client_id", request.client_id},
				{"refresh_token", request.refresh_token.reveal()},
			}});
		}

		return detail::encode_form(std::array<detail::form_field, 5>{{
			{"grant_type", grant_type},
			{"client_id", request.client_id},
			{"code", request.authorization_code.reveal()},
			{"redirect_uri", request.redirect_uri},
			{"code_verifier", request.code_verifier.reveal()},
		}});
	}

	// ---------------------------------------------------------------------------
	// The log line
	// ---------------------------------------------------------------------------

	// Longer than any OAuth 2.0 or Cognito error code.
	inline constexpr std::size_t maximum_logged_error_code_length = 64;

	// Cognito's `error`, as the log line may show it. A real error code is a short word
	// such as `invalid_grant`. Anything else, too long or carrying characters an error
	// code does not have, is described by its length instead, so a misbehaving endpoint
	// cannot put arbitrary text into the log through this field.
	inline std::string describe_error_code_for_log(std::string_view error)
	{
		bool looks_like_an_error_code = !error.empty() && error.size() <= maximum_logged_error_code_length;

		for (const char character : error)
		{
			const auto byte = static_cast<unsigned char>(character);
			const bool allowed = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z')
				|| (byte >= '0' && byte <= '9') || byte == '_' || byte == '-' || byte == '.';

			looks_like_an_error_code = looks_like_an_error_code && allowed;
		}

		if (looks_like_an_error_code)
		{
			return "'" + std::string{error} + "'";
		}

		return "<unrecognised error code, " + std::to_string(error.size()) + " characters>";
	}

	// One line, and whether it reports a failure, so the writer can pick a severity
	// without this header naming the extension log.
	struct token_exchange_log_entry
	{
		bool reports_failure = false;
		std::string line;
	};

	// The line for an exchange that was never sent.
	inline token_exchange_log_entry token_exchange_not_sent_log_entry(token_grant grant, std::string_view reason)
	{
		token_exchange_log_entry entry;

		entry.reports_failure = true;
		entry.line = "token exchange (";
		entry.line.append(describe_token_grant(grant));
		entry.line.append(" grant) was not sent: ");
		entry.line.append(reason);
		entry.line.append(". It fails as retryable.");

		return entry;
	}

	// The line for an exchange the completion slot completed. Reads the grant, the
	// completion's source, the HTTP status, and the `error` code. Nothing else in the
	// response is read, which is what keeps the tokens and `error_description` out.
	inline token_exchange_log_entry token_exchange_completed_log_entry(
		token_grant grant,
		const token_exchange_completion& completion)
	{
		token_exchange_log_entry entry;

		entry.line = "token exchange (";
		entry.line.append(describe_token_grant(grant));
		entry.line.append(" grant) ");

		const token_endpoint_response& response = completion.response;

		switch (completion.source)
		{
			case token_exchange_completion_source::timeout:
				entry.reports_failure = true;
				entry.line.append("timed out after ");
				entry.line.append(std::to_string(token_exchange_timeout.count()));
				entry.line.append(" seconds. It fails as retryable.");
				return entry;

			case token_exchange_completion_source::teardown_cancel:
				entry.reports_failure = true;
				entry.line.append("was cancelled at teardown. It fails as retryable.");
				return entry;

			case token_exchange_completion_source::response:
				break;
		}

		if (!response.transport_succeeded)
		{
			entry.reports_failure = true;
			entry.line.append("got no answer from the token endpoint. It fails as retryable.");
			return entry;
		}

		entry.reports_failure = response.http_status_code != 200 || !response.error.empty();
		entry.line.append("answered with HTTP status ");
		entry.line.append(std::to_string(response.http_status_code));

		if (!response.error.empty())
		{
			entry.line.append(", error ");
			entry.line.append(describe_error_code_for_log(response.error));
		}

		entry.line.append(".");

		return entry;
	}

	// ---------------------------------------------------------------------------
	// The exchange
	// ---------------------------------------------------------------------------

	inline token_endpoint_response token_exchange_transport_failure()
	{
		token_endpoint_response response;

		response.transport_succeeded = false;

		return response;
	}

	// What `CefTokenEndpoint::exchange` does, on the Network Worker.
	//
	// `post_request(identifier, token_endpoint, body)` hands the request to CEF's UI
	// thread and returns whether it was handed over. Whatever is posted completes the slot
	// with `identifier` once CEF answers. `write_log_entry(entry)` is called exactly once,
	// on this thread, before this returns.
	//
	// A post that fails completes the exchange on the spot, so the worker does not wait
	// 15 seconds for a request that was never made.
	template <typename PostRequest, typename WriteLogEntry>
	token_endpoint_response exchange_through_completion_slot(
		const token_endpoint_request& request,
		bool cef_initialized,
		TokenExchangeCompletionSlot& completion_slot,
		PostRequest&& post_request,
		WriteLogEntry&& write_log_entry)
	{
		if (!cef_initialized)
		{
			write_log_entry(token_exchange_not_sent_log_entry(request.grant, "CEF is not initialized"));
			return token_exchange_transport_failure();
		}

		const secret_string body = token_endpoint_request_body(request);
		const token_exchange_identifier identifier = completion_slot.begin_exchange();

		if (!post_request(identifier, request.token_endpoint, body))
		{
			const bool completed_here = completion_slot.complete_with_response(identifier, token_exchange_transport_failure());
			token_exchange_completion completion = completion_slot.wait_for_completion(identifier);

			// Not completed here means the teardown cancel got there first, and that is
			// the line worth writing.
			write_log_entry(completed_here
				? token_exchange_not_sent_log_entry(request.grant, "the request could not be posted to CEF's UI thread")
				: token_exchange_completed_log_entry(request.grant, completion));

			return token_exchange_transport_failure();
		}

		token_exchange_completion completion = completion_slot.wait_for_completion(identifier);

		write_log_entry(token_exchange_completed_log_entry(request.grant, completion));

		return std::move(completion.response);
	}
}

#endif
