// What the panel's browser may say about a URL in the log (task 48.2 follow-up).
//
// The browser's callbacks see URLs that can carry secrets: the sign-in redirect's query
// holds the authorization code, and the managed login page's query holds the state nonce
// and the PKCE challenge. So a diagnostic line never quotes a URL. It names the URL by
// `url_for_log`, which keeps the scheme and host, and the path where the caller asks for
// it, and drops the user information, query, and fragment. A path is asked for only for a
// page that failed to load in the main frame, where the path is what a developer needs
// and holds nothing secret: the application's own `file://` page, the login page's
// `/login` or `/oauth2/authorize`, or the redirect URI's path.
//
// No CEF type is named here, so the suite reaches every branch.

#ifndef SESH_AI_UI_BROWSER_DIAGNOSTICS_H
#define SESH_AI_UI_BROWSER_DIAGNOSTICS_H

#include <cstddef>
#include <string>
#include <string_view>

namespace sesh_ai::ui {

	enum class UrlLogDetail {
		scheme_and_host,
		scheme_host_and_path,
	};

	// `scheme://host[:port]`, and the path after it for `scheme_host_and_path`. A URL with
	// no `://` (`about:blank`, `data:…`) is named by its scheme alone, because whatever
	// follows the colon is the content rather than an address. Text with no scheme at all
	// is named `(no url)` rather than quoted.
	inline std::string url_for_log(std::string_view url, UrlLogDetail detail)
	{
		const std::size_t scheme_end = url.find(':');

		if (scheme_end == std::string_view::npos || scheme_end == 0) {
			return "(no url)";
		}

		const std::string_view scheme = url.substr(0, scheme_end);

		for (const char character : scheme) {
			const bool letter = (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z');
			const bool digit = character >= '0' && character <= '9';

			if (!letter && !digit && character != '+' && character != '-' && character != '.') {
				return "(no url)";
			}
		}

		constexpr std::string_view authority_marker{"://"};

		if (url.compare(scheme_end, authority_marker.size(), authority_marker) != 0) {
			return std::string{scheme} + ":";
		}

		const std::string_view after_marker = url.substr(scheme_end + authority_marker.size());
		const std::size_t authority_end = after_marker.find_first_of("/?#");
		std::string_view authority = after_marker.substr(0, authority_end);

		// User information is credentials, whatever else the URL is.
		const std::size_t user_information_end = authority.rfind('@');

		if (user_information_end != std::string_view::npos) {
			authority = authority.substr(user_information_end + 1);
		}

		std::string described{scheme};
		described.append(authority_marker);
		described.append(authority);

		if (detail == UrlLogDetail::scheme_host_and_path && authority_end != std::string_view::npos) {
			const std::string_view rest = after_marker.substr(authority_end);
			described.append(rest.substr(0, rest.find_first_of("?#")));
		}

		return described;
	}

	// The most diagnostic lines the browser writes in one launch. A page that keeps asking
	// for something it is refused could otherwise write a line per request, thirty ticks a
	// second, on REAPER's main thread. One further line says the rest were left out.
	inline constexpr std::size_t maximum_browser_diagnostic_lines = 100;

	inline constexpr std::string_view browser_diagnostic_lines_exhausted_line{
		"Further diagnostics from the panel's browser are not logged in this launch."
	};

}

#endif
