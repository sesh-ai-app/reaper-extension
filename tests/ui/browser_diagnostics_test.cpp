// Examples for what the panel's browser writes to the log about a URL, and for the cap
// on how many lines it writes in one launch (`ui/browser_diagnostics.h`,
// `ui/bridge_hand_off.h`).

#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <ui/bridge_hand_off.h>
#include <ui/browser_diagnostics.h>

using sesh_ai::ui::BridgeHandOff;
using sesh_ai::ui::UrlLogDetail;
using sesh_ai::ui::browser_diagnostic_lines_exhausted_line;
using sesh_ai::ui::maximum_browser_diagnostic_lines;
using sesh_ai::ui::url_for_log;

TEST_CASE("url for log: the sign-in redirect is named by scheme and host, never its code", "[ui][browser_diagnostics]")
{
	const char* const redirect = "https://sesh-ai.app/auth/callback?code=authorization-code&state=nonce#fragment";

	CHECK(url_for_log(redirect, UrlLogDetail::scheme_and_host) == "https://sesh-ai.app");
	CHECK(url_for_log(redirect, UrlLogDetail::scheme_host_and_path) == "https://sesh-ai.app/auth/callback");
}

TEST_CASE("url for log: the application page keeps its path, which is empty of secrets", "[ui][browser_diagnostics]")
{
	const char* const application_page = "file:///Users/producer/Library/Application%20Support/REAPER/UserPlugins/sesh_ai_ui/index.html";

	CHECK(url_for_log(application_page, UrlLogDetail::scheme_and_host) == "file://");
	CHECK(url_for_log(application_page, UrlLogDetail::scheme_host_and_path) == application_page);
}

TEST_CASE("url for log: user information and a port", "[ui][browser_diagnostics]")
{
	CHECK(url_for_log("https://user:password@example.invalid:8443/path?query", UrlLogDetail::scheme_host_and_path)
		== "https://example.invalid:8443/path");
	CHECK(url_for_log("https://example.invalid?state=nonce", UrlLogDetail::scheme_host_and_path) == "https://example.invalid");
}

TEST_CASE("url for log: a URL with no authority is named by its scheme, and text with none is not quoted", "[ui][browser_diagnostics]")
{
	CHECK(url_for_log("about:blank", UrlLogDetail::scheme_host_and_path) == "about:");
	CHECK(url_for_log("data:text/html,<script>secret</script>", UrlLogDetail::scheme_host_and_path) == "data:");
	CHECK(url_for_log("", UrlLogDetail::scheme_and_host) == "(no url)");
	CHECK(url_for_log("no scheme here?code=secret", UrlLogDetail::scheme_and_host) == "(no url)");
	CHECK(url_for_log(":leading-colon", UrlLogDetail::scheme_and_host) == "(no url)");
}

TEST_CASE("bridge hand-off: diagnostic lines come out in order, separately from the item queue", "[ui][browser_diagnostics]")
{
	BridgeHandOff hand_off;

	hand_off.post_diagnostic_line("first");
	hand_off.post_message_from_javascript("panel:sign_in", "{}");
	hand_off.post_diagnostic_line("second");

	CHECK(hand_off.take_all().size() == 1);
	CHECK(hand_off.take_diagnostic_lines() == std::vector<std::string>{"first", "second"});
	CHECK(hand_off.take_diagnostic_lines().empty());
}

TEST_CASE("bridge hand-off: diagnostic lines stop at the cap with one line saying so", "[ui][browser_diagnostics]")
{
	BridgeHandOff hand_off;

	for (std::size_t index = 0; index < maximum_browser_diagnostic_lines + 10; ++index) {
		hand_off.post_diagnostic_line("line " + std::to_string(index));
	}

	const std::vector<std::string> lines = hand_off.take_diagnostic_lines();

	REQUIRE(lines.size() == maximum_browser_diagnostic_lines + 1);
	CHECK(lines.front() == "line 0");
	CHECK(lines[maximum_browser_diagnostic_lines - 1] == "line " + std::to_string(maximum_browser_diagnostic_lines - 1));
	CHECK(lines.back() == browser_diagnostic_lines_exhausted_line);

	hand_off.post_diagnostic_line("after the cap");

	CHECK(hand_off.take_diagnostic_lines().empty());
}
