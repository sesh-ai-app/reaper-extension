// Examples for the developer switch that turns on CEF's remote debugging
// (`ui/cef_remote_debugging.h`).

#include <string>

#include <catch2/catch_test_macros.hpp>

#include <ui/cef_remote_debugging.h>

using sesh_ai::ui::CefRemoteDebuggingChoice;
using sesh_ai::ui::choose_cef_remote_debugging;

TEST_CASE("cef remote debugging: off and silent when the variable is unset or empty", "[ui][cef_remote_debugging]")
{
	const CefRemoteDebuggingChoice unset = choose_cef_remote_debugging(nullptr);
	const CefRemoteDebuggingChoice empty = choose_cef_remote_debugging("");

	CHECK(unset.port == 0);
	CHECK(unset.notice.empty());
	CHECK(empty.port == 0);
	CHECK(empty.notice.empty());
}

TEST_CASE("cef remote debugging: a port from 1024 to 65535 turns it on, with a warning naming the loopback address", "[ui][cef_remote_debugging]")
{
	const CefRemoteDebuggingChoice choice = choose_cef_remote_debugging("9222");

	CHECK(choice.port == 9222);
	CHECK(choice.notice.find("127.0.0.1:9222") != std::string::npos);
	CHECK(choose_cef_remote_debugging("1024").port == 1024);
	CHECK(choose_cef_remote_debugging("65535").port == 65535);
}

TEST_CASE("cef remote debugging: anything else stays off, and the value is not quoted back", "[ui][cef_remote_debugging]")
{
	for (const char* const value : {"80", "1023", "65536", "99999", "123456", "9222 ", "-9222", "debugger", "9e3"}) {
		const CefRemoteDebuggingChoice choice = choose_cef_remote_debugging(value);

		CHECK(choice.port == 0);
		CHECK(choice.notice.find("stays off") != std::string::npos);
		CHECK(choice.notice.find(value) == std::string::npos);
	}
}
