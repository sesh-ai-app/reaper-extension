// base64url without padding — RFC 4648 §5, as RFC 7636 §3 requires it for PKCE.
//
// Two differences from ordinary base64, and both matter here. The 62nd and 63rd
// characters are `-` and `_` rather than `+` and `/`, so the output survives a URL
// query string without percent-encoding; and the `=` padding is omitted, which RFC 7636
// states explicitly ("the base64url-encoded value ... with all trailing '=' characters
// omitted"). A code challenge carrying padding is rejected by the authorization server,
// and a code verifier carrying `+` or `/` is outside the `unreserved` character set the
// specification confines it to.
//
// The alphabet is also exactly the set of characters RFC 7636 allows in a code
// verifier (ALPHA / DIGIT / "-" / "." / "_" / "~" — a superset), which is why the
// verifier is produced by encoding random bytes rather than by sampling a custom
// alphabet: the encoding is the thing that guarantees the character set, and there is
// no modulo bias to reason about because every byte of input is used whole.
//
// Nothing in the authorization code flow decodes a base64url value: the challenge is
// sent, the verifier is sent, and neither is ever read back. The one decoder below is
// for reading the remembered email out of the ID token's payload
// (`auth/id_token_email_claim.h`), which a JWT carries base64url-encoded without
// padding (RFC 7515 section 2).

#ifndef SESH_AI_AUTH_BASE64_URL_H
#define SESH_AI_AUTH_BASE64_URL_H

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace sesh_ai::auth
{
	namespace detail
	{
		inline constexpr char base64_url_alphabet[] =
			"ABCDEFGHIJKLMNOPQRSTUVWXYZ"
			"abcdefghijklmnopqrstuvwxyz"
			"0123456789"
			"-_";
	}

	// Encoded length for `byte_count` input bytes: four characters per three bytes,
	// with the final partial group contributing two characters for one leftover byte
	// and three for two, rather than being padded out to four.
	inline constexpr std::size_t base64_url_encoded_length(std::size_t byte_count)
	{
		const std::size_t whole_groups = byte_count / 3;
		const std::size_t leftover_bytes = byte_count % 3;

		return (whole_groups * 4) + (leftover_bytes == 0 ? 0 : leftover_bytes + 1);
	}

	inline std::string base64_url_encode(const unsigned char* bytes, std::size_t length)
	{
		std::string encoded;

		encoded.reserve(base64_url_encoded_length(length));

		std::size_t index = 0;

		while (index + 3 <= length)
		{
			const unsigned int group =
				(static_cast<unsigned int>(bytes[index]) << 16) |
				(static_cast<unsigned int>(bytes[index + 1]) << 8) |
				static_cast<unsigned int>(bytes[index + 2]);

			encoded.push_back(detail::base64_url_alphabet[(group >> 18) & 0x3fu]);
			encoded.push_back(detail::base64_url_alphabet[(group >> 12) & 0x3fu]);
			encoded.push_back(detail::base64_url_alphabet[(group >> 6) & 0x3fu]);
			encoded.push_back(detail::base64_url_alphabet[group & 0x3fu]);

			index += 3;
		}

		const std::size_t leftover_bytes = length - index;

		if (leftover_bytes == 1)
		{
			const unsigned int group = static_cast<unsigned int>(bytes[index]) << 16;

			encoded.push_back(detail::base64_url_alphabet[(group >> 18) & 0x3fu]);
			encoded.push_back(detail::base64_url_alphabet[(group >> 12) & 0x3fu]);
		}
		else if (leftover_bytes == 2)
		{
			const unsigned int group =
				(static_cast<unsigned int>(bytes[index]) << 16) |
				(static_cast<unsigned int>(bytes[index + 1]) << 8);

			encoded.push_back(detail::base64_url_alphabet[(group >> 18) & 0x3fu]);
			encoded.push_back(detail::base64_url_alphabet[(group >> 12) & 0x3fu]);
			encoded.push_back(detail::base64_url_alphabet[(group >> 6) & 0x3fu]);
		}

		return encoded;
	}

	// The reverse of `base64_url_encode`. Padding is tolerated at the end, because some
	// encoders add it, and anything else outside the alphabet makes the whole value
	// undecodable: empty, rather than bytes that silently lost a character. A length that
	// leaves one character in the final group cannot come from any input and is refused
	// the same way.
	inline std::optional<std::string> base64_url_decode(std::string_view encoded)
	{
		while (!encoded.empty() && encoded.back() == '=')
		{
			encoded.remove_suffix(1);
		}

		if (encoded.size() % 4 == 1)
		{
			return std::nullopt;
		}

		const auto sextet_for = [](char character) -> int {
			if (character >= 'A' && character <= 'Z')
			{
				return character - 'A';
			}

			if (character >= 'a' && character <= 'z')
			{
				return (character - 'a') + 26;
			}

			if (character >= '0' && character <= '9')
			{
				return (character - '0') + 52;
			}

			if (character == '-')
			{
				return 62;
			}

			if (character == '_')
			{
				return 63;
			}

			return -1;
		};

		std::string decoded;

		decoded.reserve((encoded.size() * 3) / 4);

		unsigned int accumulated = 0;
		int accumulated_bit_count = 0;

		for (const char character : encoded)
		{
			const int sextet = sextet_for(character);

			if (sextet < 0)
			{
				return std::nullopt;
			}

			accumulated = (accumulated << 6) | static_cast<unsigned int>(sextet);
			accumulated_bit_count += 6;

			if (accumulated_bit_count >= 8)
			{
				accumulated_bit_count -= 8;
				decoded.push_back(static_cast<char>((accumulated >> accumulated_bit_count) & 0xffu));
			}
		}

		return decoded;
	}
}

#endif
