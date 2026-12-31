// Property 35: Redirect match — scheme, host, port, and path only.
//
// *For any* configured redirect URI that passes 28.8 and any URL, `parse_redirect_url`
// reports a match if and only if the two have equal schemes and hosts compared
// case-insensitively, equal ports with an omitted port equal to the scheme's default, and
// equal paths apart from one trailing slash, whatever query string and fragment the URL
// carries. Appending any query string or fragment to a matching URL keeps it matching;
// changing its scheme, host, port, or path to an unequal value makes it not match.
//
// **Validates: Requirements 17.8**
//
// ---------------------------------------------------------------------------
// What this adds to Property 31
//
// `tests/ui/redirect_interception_property_test.cpp` (task 43.3) already crosses 2,304
// URLs with four spellings of one redirect URI, `https://sesh-ai.app/auth/callback`. That
// fixes the configured side, so it never exercises a non-default port, an http loopback
// URI, an IP literal, an empty or root path, a configured trailing slash against a URL
// without one across many paths, or a percent-encoded path. This file varies the
// configured side instead: every case starts from a generated redirect URI that passes
// `find_configuration_problems` (28.8), then derives URLs from it that are the same URI
// respelled, and URLs that differ from it in exactly one of the four components.
//
// ---------------------------------------------------------------------------
// The oracle
//
// Each URL is assembled from components, and the expected answer is worked out from the
// components directly: schemes and hosts lowered and compared, ports compared as numbers
// with an omitted one replaced by 443 for https and 80 for http, and paths compared as
// strings after removing one trailing slash from each. The generator also states what it
// meant to build (a respelling or a one-component change), and the oracle has to agree
// with that before `parse_redirect_url` is asked, so a generator that accidentally built
// an equal "mutation" fails as a generator fault rather than as a code fault.
//
// Seeded with `DeterministicBytes`, the xorshift source the rest of the suite uses
// (`tests/ui/redirect_interception_property_test.cpp`). Catch2 in this build has no
// generator library. Coverage guards at the end of each case assert that every kind of
// respelling and every kind of one-component change actually occurred.
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <auth/authorization_request.h>

using sesh_ai::auth::cognito_configuration;
using sesh_ai::auth::find_configuration_problems;
using sesh_ai::auth::parse_redirect_url;

namespace {

	class DeterministicBytes {
	public:
		explicit DeterministicBytes(std::uint32_t seed)
			: state_{seed == 0 ? 0x9e3779b9u : seed}
		{
		}

		std::uint32_t next()
		{
			state_ ^= state_ << 13;
			state_ ^= state_ >> 17;
			state_ ^= state_ << 5;

			return state_;
		}

		std::size_t below(std::size_t bound) { return bound == 0 ? 0 : next() % bound; }

		bool coin() { return (next() & 1u) != 0; }

		// True with probability `numerator` in `denominator`.
		bool chance(std::size_t numerator, std::size_t denominator) { return below(denominator) < numerator; }

	private:
		std::uint32_t state_;
	};

	// A URL taken apart into what the match compares, as spelled.
	struct UrlComponents {
		std::string scheme;
		std::string host;

		// Digits as written, or empty for an omitted port.
		std::optional<std::string> port;

		// Empty, or starting with `/`.
		std::string path;
	};

	std::string assemble(const UrlComponents& components, std::string_view query_and_fragment = {})
	{
		std::string url = components.scheme + "://" + components.host;

		if (components.port.has_value()) {
			url += ":" + *components.port;
		}

		url += components.path;
		url += query_and_fragment;

		return url;
	}

	std::string lowered(std::string_view value)
	{
		std::string result{value};

		for (char& character : result) {
			if (character >= 'A' && character <= 'Z') {
				character = static_cast<char>(character - 'A' + 'a');
			}
		}

		return result;
	}

	unsigned long effective_port(const UrlComponents& components)
	{
		if (components.port.has_value()) {
			return std::stoul(*components.port);
		}

		return lowered(components.scheme) == "https" ? 443ul : 80ul;
	}

	unsigned long default_port_of(std::string_view lower_case_scheme)
	{
		return lower_case_scheme == "https" ? 443ul : 80ul;
	}

	std::string without_one_trailing_slash(std::string_view path)
	{
		if (!path.empty() && path.back() == '/') {
			path.remove_suffix(1);
		}

		return std::string{path};
	}

	// The match as 17.8 states it, from the components.
	bool components_match(const UrlComponents& url, const UrlComponents& configured)
	{
		return lowered(url.scheme) == lowered(configured.scheme)
			&& lowered(url.host) == lowered(configured.host)
			&& effective_port(url) == effective_port(configured)
			&& without_one_trailing_slash(url.path) == without_one_trailing_slash(configured.path);
	}

	// Randomly changes the case of each ASCII letter. The result is equal to the input
	// under a case-insensitive comparison and nothing else.
	std::string respelled_case(std::string_view value, DeterministicBytes& bytes)
	{
		std::string result{value};

		for (char& character : result) {
			if (!bytes.coin()) {
				continue;
			}

			if (character >= 'a' && character <= 'z') {
				character = static_cast<char>(character - 'a' + 'A');
			} else if (character >= 'A' && character <= 'Z') {
				character = static_cast<char>(character - 'A' + 'a');
			}
		}

		return result;
	}

	// ---------------------------------------------------------------------------
	// Configured redirect URIs that pass 28.8
	// ---------------------------------------------------------------------------

	enum class HostShape {
		domain_name,
		ipv4_literal,
		ipv6_literal,
		loopback_name,
		loopback_ipv4,
	};

	constexpr std::string_view label_characters{"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"};

	// RFC 3986 `unreserved`, which a path segment may carry unescaped.
	constexpr std::string_view path_characters{
		"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._~"};

	constexpr std::array<std::string_view, 4> percent_triplets{"%2F", "%41", "%2f", "%20"};

	std::string generated_domain_name(DeterministicBytes& bytes)
	{
		std::string host;
		const std::size_t label_count = 1 + bytes.below(3);

		for (std::size_t label = 0; label < label_count; ++label) {
			const std::size_t length = 1 + bytes.below(10);

			for (std::size_t index = 0; index < length; ++index) {
				// A hyphen only inside a label, never at either end.
				if (index > 0 && index + 1 < length && bytes.chance(1, 8)) {
					host.push_back('-');
				} else {
					host.push_back(label_characters[bytes.below(label_characters.size())]);
				}
			}

			host.push_back('.');
		}

		// A top-level label of letters only, so the name is never all digits and dots.
		host += bytes.coin() ? "example" : "INVALID";

		return host;
	}

	std::string generated_path(DeterministicBytes& bytes)
	{
		std::string path;
		const std::size_t segment_count = bytes.below(4);

		for (std::size_t segment = 0; segment < segment_count; ++segment) {
			path.push_back('/');

			const std::size_t length = 1 + bytes.below(8);

			for (std::size_t index = 0; index < length; ++index) {
				if (bytes.chance(1, 10)) {
					path += percent_triplets[bytes.below(percent_triplets.size())];
				} else {
					path.push_back(path_characters[bytes.below(path_characters.size())]);
				}
			}
		}

		// No segments and a trailing slash is the root path `/`.
		if (bytes.chance(1, 3)) {
			path.push_back('/');
		}

		return path;
	}

	struct ConfiguredRedirectUri {
		UrlComponents components;
		HostShape host_shape = HostShape::domain_name;
		std::string text;
	};

	ConfiguredRedirectUri generated_configured_redirect_uri(DeterministicBytes& bytes)
	{
		ConfiguredRedirectUri configured;
		UrlComponents& components = configured.components;

		// 28.8 checks the scheme as a lower-case prefix, so the configured scheme is
		// always written in lower case. Only the host's case varies on this side.
		if (bytes.chance(3, 4)) {
			components.scheme = "https";

			const std::size_t shape = bytes.below(10);

			if (shape < 7) {
				configured.host_shape = HostShape::domain_name;
				components.host = generated_domain_name(bytes);
			} else if (shape < 9) {
				configured.host_shape = HostShape::ipv4_literal;
				components.host = "203.0.113." + std::to_string(1 + bytes.below(254));
			} else {
				configured.host_shape = HostShape::ipv6_literal;
				components.host = "[2001:db8::" + std::string{bytes.coin() ? "a" : "B"}
					+ std::to_string(1 + bytes.below(9)) + "]";
			}
		} else {
			components.scheme = "http";

			if (bytes.coin()) {
				configured.host_shape = HostShape::loopback_name;
				components.host = "localhost";
			} else {
				configured.host_shape = HostShape::loopback_ipv4;
				components.host = "127.0.0.1";
			}
		}

		const unsigned long default_port = default_port_of(components.scheme);
		const std::size_t port_choice = bytes.below(20);

		if (port_choice < 10) {
			components.port.reset();
		} else if (port_choice < 13) {
			components.port = std::to_string(default_port);
		} else {
			unsigned long port = 1 + bytes.below(65535);

			if (port == default_port) {
				port = default_port + 1;
			}

			components.port = std::to_string(port);
		}

		components.path = generated_path(bytes);
		configured.text = assemble(components);

		return configured;
	}

	// The configured redirect URI inside an otherwise valid configuration, so the check is
	// 28.8's for the redirect URI and nothing else.
	bool passes_requirement_28_8(const std::string& redirect_uri)
	{
		cognito_configuration configuration;

		configuration.authorization_endpoint = "https://login.example.invalid/oauth2/authorize";
		configuration.token_endpoint = "https://login.example.invalid/oauth2/token";
		configuration.client_id = "example-app-client-id";
		configuration.redirect_uri = redirect_uri;
		configuration.scopes = {"openid"};

		return find_configuration_problems(configuration).empty();
	}

	// ---------------------------------------------------------------------------
	// Query strings and fragments
	// ---------------------------------------------------------------------------

	// Characters that are structural elsewhere in a URL, so a suffix carrying them tests
	// that nothing after the path is read for the match.
	constexpr std::string_view suffix_characters{"abcXYZ019=&%/:@?#.+-_~!$'()*,;[]"};

	std::string generated_suffix_body(DeterministicBytes& bytes)
	{
		std::string body;
		const std::size_t length = bytes.below(24);

		for (std::size_t index = 0; index < length; ++index) {
			body.push_back(suffix_characters[bytes.below(suffix_characters.size())]);
		}

		return body;
	}

	struct GeneratedSuffix {
		std::string text;
		bool has_query = false;
		bool has_fragment = false;
	};

	GeneratedSuffix generated_query_and_fragment(DeterministicBytes& bytes)
	{
		GeneratedSuffix suffix;

		if (bytes.coin()) {
			suffix.text += "?" + generated_suffix_body(bytes);
			suffix.has_query = true;
		}

		if (bytes.coin()) {
			suffix.text += "#" + generated_suffix_body(bytes);
			suffix.has_fragment = true;
		}

		return suffix;
	}

	// ---------------------------------------------------------------------------
	// URLs equal to the configured URI, respelled
	// ---------------------------------------------------------------------------

	struct RespellingCoverage {
		std::size_t scheme_case_changed = 0;
		std::size_t host_case_changed = 0;
		std::size_t default_port_written_out = 0;
		std::size_t default_port_omitted_against_written = 0;
		std::size_t port_with_leading_zero = 0;
		std::size_t trailing_slash_added = 0;
		std::size_t trailing_slash_removed = 0;
		std::size_t with_query = 0;
		std::size_t with_fragment = 0;
	};

	UrlComponents respelled(
		const UrlComponents& configured,
		DeterministicBytes& bytes,
		RespellingCoverage& coverage)
	{
		UrlComponents url;

		url.scheme = respelled_case(configured.scheme, bytes);
		url.host = respelled_case(configured.host, bytes);

		if (url.scheme != configured.scheme) {
			++coverage.scheme_case_changed;
		}

		if (url.host != configured.host) {
			++coverage.host_case_changed;
		}

		const unsigned long port = effective_port(configured);
		const bool port_is_default = port == default_port_of(configured.scheme);
		const std::size_t port_choice = bytes.below(3);

		if (port_is_default && port_choice == 0) {
			url.port.reset();

			if (configured.port.has_value()) {
				++coverage.default_port_omitted_against_written;
			}
		} else if (port_choice == 1) {
			url.port = "0" + std::to_string(port);
			++coverage.port_with_leading_zero;
		} else {
			url.port = std::to_string(port);

			if (port_is_default) {
				++coverage.default_port_written_out;
			}
		}

		const std::string normalised_path = without_one_trailing_slash(configured.path);

		url.path = bytes.coin() ? normalised_path : normalised_path + "/";

		if (url.path.size() > configured.path.size()) {
			++coverage.trailing_slash_added;
		} else if (url.path.size() < configured.path.size()) {
			++coverage.trailing_slash_removed;
		}

		return url;
	}

	// ---------------------------------------------------------------------------
	// URLs that differ from the configured URI in exactly one component
	// ---------------------------------------------------------------------------

	enum class ChangedComponent {
		scheme,
		host,
		port,
		path,
	};

	constexpr std::array<ChangedComponent, 4> every_changed_component{
		ChangedComponent::scheme,
		ChangedComponent::host,
		ChangedComponent::port,
		ChangedComponent::path,
	};

	struct ChangeCoverage {
		std::array<std::size_t, 4> by_component{};
		std::size_t host_suffix_appended = 0;
		std::size_t host_character_replaced = 0;
		std::size_t non_default_port_omitted = 0;
		std::size_t path_double_trailing_slash = 0;
		std::size_t path_letter_case_changed = 0;
		std::size_t path_character_percent_encoded = 0;
		std::size_t path_segment_dropped = 0;
		std::size_t path_character_appended = 0;
	};

	// A character different from `character` that is also different once both are lowered,
	// so a host stays unequal under a case-insensitive comparison.
	char different_host_character(char character, DeterministicBytes& bytes)
	{
		constexpr std::string_view replacements{"q7z"};

		for (std::size_t attempt = 0;; ++attempt) {
			const char candidate = replacements[(bytes.below(replacements.size()) + attempt) % replacements.size()];

			if (lowered(std::string_view{&candidate, 1}) != lowered(std::string_view{&character, 1})) {
				return candidate;
			}
		}
	}

	std::string changed_host(const UrlComponents& configured, DeterministicBytes& bytes, ChangeCoverage& coverage)
	{
		std::string host = respelled_case(configured.host, bytes);

		// A bracketed literal keeps its brackets, so the change is to the address and not
		// to whether the URL parses. The last character before `]` is a hexadecimal digit
		// or letter; it becomes another one.
		if (host.front() == '[') {
			const std::size_t index = host.size() - 2;

			host[index] = host[index] == '0' ? '1' : '0';
			++coverage.host_character_replaced;

			return host;
		}

		if (bytes.coin()) {
			host += ".evil.example";
			++coverage.host_suffix_appended;

			return host;
		}

		// Never a dot, so the replacement cannot merge or split labels into the same name.
		std::size_t index = bytes.below(host.size());

		while (host[index] == '.') {
			index = (index + 1) % host.size();
		}

		host[index] = different_host_character(host[index], bytes);
		++coverage.host_character_replaced;

		return host;
	}

	std::string changed_path(const std::string& configured_path, DeterministicBytes& bytes, ChangeCoverage& coverage)
	{
		const std::string normalised = without_one_trailing_slash(configured_path);
		const std::size_t choice = bytes.below(5);

		if (choice == 0) {
			// Two trailing slashes: only one is tolerated.
			++coverage.path_double_trailing_slash;

			return normalised + "//";
		}

		if (choice == 1) {
			for (std::size_t index = 0; index < normalised.size(); ++index) {
				const char character = normalised[index];

				// A letter inside a percent triplet is the escape's hexadecimal digit, and
				// changing its case changes the octets too, which is still an unequal path.
				if ((character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z')) {
					std::string path = normalised;

					path[index] = static_cast<char>(character ^ 0x20);
					++coverage.path_letter_case_changed;

					return path;
				}
			}
		}

		if (choice == 2) {
			for (std::size_t index = 0; index < normalised.size(); ++index) {
				const char character = normalised[index];

				if (character != '/' && character != '%' && path_characters.find(character) != std::string_view::npos) {
					// The same character, percent-encoded. Not decoded by the match, so
					// a different path.
					static constexpr char hexadecimal_digits[] = "0123456789ABCDEF";
					const unsigned char byte = static_cast<unsigned char>(character);
					std::string path = normalised.substr(0, index);

					path.push_back('%');
					path.push_back(hexadecimal_digits[(byte >> 4) & 0x0fu]);
					path.push_back(hexadecimal_digits[byte & 0x0fu]);
					path += normalised.substr(index + 1);
					++coverage.path_character_percent_encoded;

					return path;
				}
			}
		}

		if (choice == 3 && !normalised.empty()) {
			++coverage.path_segment_dropped;

			return normalised.substr(0, normalised.rfind('/'));
		}

		++coverage.path_character_appended;

		// An empty path takes `/x`, since a bare `x` would join the port.
		return normalised + (normalised.empty() || bytes.coin() ? "/x" : "x");
	}

	UrlComponents changed_in_one_component(
		const UrlComponents& configured,
		ChangedComponent component,
		DeterministicBytes& bytes,
		ChangeCoverage& coverage)
	{
		// The three components left alone are respelled but equal, so only the one being
		// changed can explain a non-match. The port is written out so a scheme change
		// does not also change the default port it stands for.
		UrlComponents url;

		url.scheme = respelled_case(configured.scheme, bytes);
		url.host = respelled_case(configured.host, bytes);
		url.port = std::to_string(effective_port(configured));
		url.path = without_one_trailing_slash(configured.path) + (bytes.coin() ? "/" : "");

		++coverage.by_component[static_cast<std::size_t>(component)];

		switch (component) {
		case ChangedComponent::scheme:
			url.scheme = respelled_case(lowered(configured.scheme) == "https" ? "http" : "https", bytes);
			break;

		case ChangedComponent::host:
			url.host = changed_host(configured, bytes, coverage);
			break;

		case ChangedComponent::port: {
			const unsigned long port = effective_port(configured);
			const bool port_is_default = port == default_port_of(lowered(configured.scheme));

			if (!port_is_default && bytes.coin()) {
				// Omitted, which stands for the default and not for the configured port.
				url.port.reset();
				++coverage.non_default_port_omitted;
			} else {
				unsigned long other = 1 + bytes.below(65535);

				if (other == port) {
					other = port == 65535 ? 1 : port + 1;
				}

				url.port = std::to_string(other);
			}

			break;
		}

		case ChangedComponent::path:
			url.path = changed_path(configured.path, bytes, coverage);
			break;
		}

		return url;
	}

	bool rule_matches(const std::string& url, const std::string& configured_redirect_uri)
	{
		const bool through_parse = parse_redirect_url(url, configured_redirect_uri).matches_redirect_uri;
		const bool through_component_match =
			sesh_ai::auth::detail::matches_redirect_uri_by_component(url, configured_redirect_uri);

		// The two are one rule; `parse_redirect_url` only adds the query reading.
		REQUIRE(through_parse == through_component_match);

		return through_parse;
	}

	constexpr std::uint32_t configured_uri_count = 600;
	constexpr std::size_t respellings_per_configured_uri = 4;
	constexpr std::size_t changes_per_component = 2;

}

TEST_CASE("Property 35: every generated configured redirect uri passes 28.8", "[auth][redirect_match][property]")
{
	std::array<std::size_t, 5> by_host_shape{};
	std::size_t with_explicit_default_port = 0;
	std::size_t with_non_default_port = 0;
	std::size_t with_empty_path = 0;
	std::size_t with_root_path = 0;
	std::size_t with_trailing_slash = 0;
	std::size_t with_percent_triplet = 0;

	for (std::uint32_t seed = 1; seed <= configured_uri_count; ++seed) {
		DeterministicBytes bytes{seed};
		const ConfiguredRedirectUri configured = generated_configured_redirect_uri(bytes);

		CAPTURE(seed, configured.text);
		REQUIRE(passes_requirement_28_8(configured.text));

		++by_host_shape[static_cast<std::size_t>(configured.host_shape)];

		const UrlComponents& components = configured.components;
		const bool port_is_default = effective_port(components) == default_port_of(components.scheme);

		with_explicit_default_port += components.port.has_value() && port_is_default ? 1 : 0;
		with_non_default_port += port_is_default ? 0 : 1;
		with_empty_path += components.path.empty() ? 1 : 0;
		with_root_path += components.path == "/" ? 1 : 0;
		with_trailing_slash += !components.path.empty() && components.path.back() == '/' ? 1 : 0;
		with_percent_triplet += components.path.find('%') != std::string::npos ? 1 : 0;
	}

	// Coverage guard: every shape of configured URI occurred.
	for (const std::size_t count : by_host_shape) {
		REQUIRE(count > 0);
	}

	REQUIRE(with_explicit_default_port > 0);
	REQUIRE(with_non_default_port > 0);
	REQUIRE(with_empty_path > 0);
	REQUIRE(with_root_path > 0);
	REQUIRE(with_trailing_slash > 0);
	REQUIRE(with_percent_triplet > 0);
}

TEST_CASE("Property 35: a respelled redirect uri matches, whatever query and fragment it carries", "[auth][redirect_match][property]")
{
	RespellingCoverage coverage;
	std::size_t matching_count = 0;

	for (std::uint32_t seed = 1; seed <= configured_uri_count; ++seed) {
		DeterministicBytes bytes{seed};
		const ConfiguredRedirectUri configured = generated_configured_redirect_uri(bytes);

		for (std::size_t respelling = 0; respelling < respellings_per_configured_uri; ++respelling) {
			const UrlComponents url = respelled(configured.components, bytes, coverage);
			const GeneratedSuffix suffix = generated_query_and_fragment(bytes);
			const std::string bare_url = assemble(url);
			const std::string suffixed_url = assemble(url, suffix.text);

			CAPTURE(seed, respelling, configured.text, bare_url, suffixed_url);

			// Generator guard: this was meant to be the same URI.
			REQUIRE(components_match(url, configured.components));

			REQUIRE(rule_matches(bare_url, configured.text));

			// Appending a query string or fragment keeps it matching.
			REQUIRE(rule_matches(suffixed_url, configured.text));

			coverage.with_query += suffix.has_query ? 1 : 0;
			coverage.with_fragment += suffix.has_fragment ? 1 : 0;
			++matching_count;
		}
	}

	// Coverage guard: every kind of respelling occurred.
	REQUIRE(matching_count == configured_uri_count * respellings_per_configured_uri);
	REQUIRE(coverage.scheme_case_changed > 0);
	REQUIRE(coverage.host_case_changed > 0);
	REQUIRE(coverage.default_port_written_out > 0);
	REQUIRE(coverage.default_port_omitted_against_written > 0);
	REQUIRE(coverage.port_with_leading_zero > 0);
	REQUIRE(coverage.trailing_slash_added > 0);
	REQUIRE(coverage.trailing_slash_removed > 0);
	REQUIRE(coverage.with_query > 0);
	REQUIRE(coverage.with_fragment > 0);
}

TEST_CASE("Property 35: changing the scheme, host, port, or path to an unequal value makes it not match", "[auth][redirect_match][property]")
{
	ChangeCoverage coverage;
	std::size_t non_matching_count = 0;

	for (std::uint32_t seed = 1; seed <= configured_uri_count; ++seed) {
		DeterministicBytes bytes{seed};
		const ConfiguredRedirectUri configured = generated_configured_redirect_uri(bytes);

		for (const ChangedComponent component : every_changed_component) {
			for (std::size_t change = 0; change < changes_per_component; ++change) {
				const UrlComponents url = changed_in_one_component(configured.components, component, bytes, coverage);
				const GeneratedSuffix suffix = generated_query_and_fragment(bytes);
				const std::string bare_url = assemble(url);
				const std::string suffixed_url = assemble(url, suffix.text);

				CAPTURE(seed, static_cast<int>(component), change, configured.text, bare_url, suffixed_url);

				// Generator guard: this was meant to differ in one component.
				REQUIRE_FALSE(components_match(url, configured.components));

				REQUIRE_FALSE(rule_matches(bare_url, configured.text));

				// No query string or fragment turns a non-match into a match.
				REQUIRE_FALSE(rule_matches(suffixed_url, configured.text));

				++non_matching_count;
			}
		}
	}

	// Coverage guard: every component was changed, every way.
	REQUIRE(non_matching_count == configured_uri_count * every_changed_component.size() * changes_per_component);

	for (const std::size_t count : coverage.by_component) {
		REQUIRE(count > 0);
	}

	REQUIRE(coverage.host_suffix_appended > 0);
	REQUIRE(coverage.host_character_replaced > 0);
	REQUIRE(coverage.non_default_port_omitted > 0);
	REQUIRE(coverage.path_double_trailing_slash > 0);
	REQUIRE(coverage.path_letter_case_changed > 0);
	REQUIRE(coverage.path_character_percent_encoded > 0);
	REQUIRE(coverage.path_segment_dropped > 0);
	REQUIRE(coverage.path_character_appended > 0);
}
