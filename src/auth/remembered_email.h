// The remembered sign-in email (requirement 17.16).
//
// The producer's email is remembered between launches so the Cognito managed login page
// opens with it filled in, as `login_hint` on the authorization URL. It is the only
// thing about a sign-in that outlives the process. No password, token, authorization
// code, or PKCE verifier is ever stored (requirement 17.4): the email is not a
// credential, and knowing it signs nobody in.
//
// It is personal data all the same, and it is stored in plain text in REAPER's
// `reaper-extstate.ini` (`entry/remembered_email_persistence.h`). So it is never written
// to a log line and never sent to the panel in a view model.
//
// ---------------------------------------------------------------------------
// Validated wherever it enters
//
// `reaper-extstate.ini` is a text file the producer, or anything else, can edit, so a
// value read back from it is untrusted. `validated_remembered_email` is applied at load
// before the value reaches the Network Worker, and again to the ID token's claim before
// it is saved. A value that fails is dropped, never repaired: a hint that is not the
// producer's email is worse than no hint.
//
// The check is "looks like an email", not RFC 5322. Cognito decides what a valid
// username is; this only keeps out what would be wrong in a URL query or an ini file,
// or plainly not an address:
//
//   - 3 to 254 bytes. 254 is the longest address SMTP can carry (RFC 5321 section
//     4.5.3.1.3 limits a path to 256 octets, two of them the angle brackets).
//   - No control character (below 0x20, and 0x7F) and no space. A newline would split
//     the ini line REAPER writes.
//   - Exactly one `@`, with something before it, and a domain after it that contains a
//     dot that is neither its first nor its last character.
//
// Bytes from 0x80 up are allowed, so an internationalised address survives. Every
// byte outside RFC 3986's unreserved set is percent-encoded into the URL anyway.
//
// No JSON here, so the suite compiles it on a machine without nlohmann. Reading the
// claim out of the ID token is `auth/id_token_email_claim.h`.

#ifndef SESH_AI_AUTH_REMEMBERED_EMAIL_H
#define SESH_AI_AUTH_REMEMBERED_EMAIL_H

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace sesh_ai::auth
{
	inline constexpr std::size_t minimum_remembered_email_length = 3;
	inline constexpr std::size_t maximum_remembered_email_length = 254;

	// The value unchanged when it looks like an email, otherwise nothing. See the header
	// comment for what is checked and why.
	inline std::optional<std::string> validated_remembered_email(std::string_view candidate)
	{
		if (candidate.size() < minimum_remembered_email_length || candidate.size() > maximum_remembered_email_length)
		{
			return std::nullopt;
		}

		std::size_t at_sign_count = 0;

		for (const char character : candidate)
		{
			const unsigned char byte = static_cast<unsigned char>(character);

			if (byte < 0x20u || byte == 0x7fu || byte == ' ')
			{
				return std::nullopt;
			}

			if (character == '@')
			{
				++at_sign_count;
			}
		}

		if (at_sign_count != 1)
		{
			return std::nullopt;
		}

		const std::size_t at_sign = candidate.find('@');
		const std::string_view local_part = candidate.substr(0, at_sign);
		const std::string_view domain = candidate.substr(at_sign + 1);

		if (local_part.empty() || domain.size() < 3)
		{
			return std::nullopt;
		}

		const std::size_t dot = domain.find('.');

		if (dot == std::string_view::npos || domain.front() == '.' || domain.back() == '.')
		{
			return std::nullopt;
		}

		return std::string{candidate};
	}

	// What the Network Worker asks the main thread to do with the stored email. The worker
	// holds the remembered value in memory for `login_hint`, but REAPER's ExtState can only
	// be called on the main thread, so every write to it is one of these, carried by
	// `RememberedEmailSlot` (`entry/remembered_email_persistence.h`).
	enum class RememberedEmailChangeKind
	{
		// Store `email`, replacing whatever was stored.
		remember,

		// Delete the stored value.
		forget
	};

	struct RememberedEmailChange
	{
		RememberedEmailChangeKind kind = RememberedEmailChangeKind::forget;

		// Validated. Empty for `forget`.
		std::string email;

		static RememberedEmailChange remember(std::string validated_email)
		{
			RememberedEmailChange change;

			change.kind = RememberedEmailChangeKind::remember;
			change.email = std::move(validated_email);

			return change;
		}

		static RememberedEmailChange forget()
		{
			return RememberedEmailChange{};
		}
	};
}

#endif
