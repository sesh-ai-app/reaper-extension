// Reads the producer's email out of the ID token, to remember it for the next sign-in's
// `login_hint` (requirement 17.16, `auth/remembered_email.h`).
//
// ---------------------------------------------------------------------------
// Decoded without verifying the signature, on purpose
//
// The ID token is a JWT: three base64url parts separated by dots, the middle one a JSON
// object of claims. This reads the middle part and nothing else. It does not check the
// signature, the issuer, the audience, or the expiry, and that is safe here for two
// reasons:
//
//   - The token came straight from Cognito's token endpoint, in the response to this
//     process's own code exchange, over TLS with the certificate chain and host name
//     verified (requirement 26.3). Nothing between Cognito and this call could have
//     substituted it.
//   - The claim decides nothing. It becomes a prefill in the username field of the next
//     sign-in page, which the producer can see and change, and which Cognito checks
//     like any other typed username. A wrong value costs the producer a retype, not
//     access.
//
// Nothing else may be read from the token this way for a decision that matters. The
// server verifies the access token; the extension trusts no claim for authorisation.
//
// ---------------------------------------------------------------------------
// Which claim
//
// `email` only. `cognito:username` is not a fallback: the user pools this extension
// signs in to use the email as the username (`signInAliases: { email: true }` in
// infra/lib/platform-stack.js, which Cognito stores as `UsernameAttributes: [email]`),
// and in such a pool `cognito:username` is the user's opaque `sub` UUID. As a prefill it
// would be meaningless to the producer and could not be typed back. With the `email`
// scope requested (the default, `default_scopes`), Cognito always includes the claim; a
// configuration that drops the scope simply remembers nothing.
//
// The payload's other claims are personal data too. The decoded text and the parsed
// document live only inside this call.

#ifndef SESH_AI_AUTH_ID_TOKEN_EMAIL_CLAIM_H
#define SESH_AI_AUTH_ID_TOKEN_EMAIL_CLAIM_H

#include <auth/base64_url.h>
#include <auth/remembered_email.h>
#include <auth/secret_string.h>

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace sesh_ai::auth
{
	inline constexpr char id_token_email_claim_name[] = "email";

	// The `email` claim of a JWT, validated by `validated_remembered_email`, or nothing:
	// not three parts, a payload that is not base64url or not a JSON object, no `email`
	// string, or one that does not look like an email. Never throws.
	inline std::optional<std::string> email_claim_from_id_token(std::string_view id_token)
	{
		const std::size_t first_dot = id_token.find('.');

		if (first_dot == std::string_view::npos)
		{
			return std::nullopt;
		}

		const std::size_t second_dot = id_token.find('.', first_dot + 1);

		if (second_dot == std::string_view::npos || id_token.find('.', second_dot + 1) != std::string_view::npos)
		{
			return std::nullopt;
		}

		const std::optional<std::string> payload_text =
			base64_url_decode(id_token.substr(first_dot + 1, second_dot - first_dot - 1));

		if (!payload_text.has_value())
		{
			return std::nullopt;
		}

		const nlohmann::json payload = nlohmann::json::parse(*payload_text, nullptr, false);

		if (payload.is_discarded() || !payload.is_object())
		{
			return std::nullopt;
		}

		const auto claim = payload.find(id_token_email_claim_name);

		if (claim == payload.end() || !claim->is_string())
		{
			return std::nullopt;
		}

		return validated_remembered_email(claim->get_ref<const std::string&>());
	}

	inline std::optional<std::string> email_claim_from_id_token(const secret_string& id_token)
	{
		if (id_token.empty())
		{
			return std::nullopt;
		}

		return email_claim_from_id_token(id_token.reveal());
	}
}

#endif
