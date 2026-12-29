// The developer switch for inspecting the panel with Chrome's DevTools.
//
// `SESH_AI_CEF_REMOTE_DEBUGGING_PORT`, read from REAPER's environment when the panel's
// browser is first created, and nowhere else: it is not a setting in the Settings_File,
// has no schema entry, and is off when unset. When it holds a port, CEF's
// `remote_debugging_port` is set to it, and Chromium's DevTools server listens on
// 127.0.0.1 only (it binds the loopback address unless `--remote-debugging-address` is
// passed, which the extension never does). `chrome://inspect` in Chrome, with
// `localhost:<port>` added under "Configure…", then lists the panel's page.
//
// A developer tool with a real cost, which is why it is never on by default and why the
// extension logs a warning when the panel first opens with it on: anything on the machine that can reach
// the port can read and drive the panel's page, including what is typed into the managed
// login page. Tokens are in the extension's memory, not the page, so they are out of its
// reach.
//
// Pure, so the suite reaches it. `entry/cef_panel_browser_creator.cpp` reads the
// environment and logs the notice.

#ifndef SESH_AI_UI_CEF_REMOTE_DEBUGGING_H
#define SESH_AI_UI_CEF_REMOTE_DEBUGGING_H

#include <string>
#include <string_view>

namespace sesh_ai::ui {

	inline constexpr std::string_view cef_remote_debugging_port_variable{"SESH_AI_CEF_REMOTE_DEBUGGING_PORT"};

	// CEF accepts 1024 to 65535 and treats anything else as off.
	inline constexpr int minimum_cef_remote_debugging_port = 1024;
	inline constexpr int maximum_cef_remote_debugging_port = 65535;

	struct CefRemoteDebuggingChoice {
		// Zero is off, which is what CEF's `remote_debugging_port` reads as off.
		int port = 0;

		// The line to log, empty when the variable is unset or empty. Never quotes an
		// invalid value back, which could be anything the environment held.
		std::string notice;
	};

	// `variable_value` is null when the variable is unset.
	inline CefRemoteDebuggingChoice choose_cef_remote_debugging(const char* variable_value)
	{
		CefRemoteDebuggingChoice choice;

		if (variable_value == nullptr || *variable_value == '\0') {
			return choice;
		}

		const std::string_view value{variable_value};
		int port = 0;
		bool valid = value.size() <= 5;

		for (const char character : value) {
			if (!valid) {
				break;
			}

			if (character < '0' || character > '9') {
				valid = false;
				break;
			}

			port = port * 10 + (character - '0');
		}

		if (!valid || port < minimum_cef_remote_debugging_port || port > maximum_cef_remote_debugging_port) {
			choice.notice = std::string{cef_remote_debugging_port_variable}
				+ " is set but is not a port from 1024 to 65535, so remote debugging stays off.";

			return choice;
		}

		choice.port = port;
		choice.notice = "Remote debugging of the panel's browser is on at 127.0.0.1:" + std::to_string(port)
			+ " because " + std::string{cef_remote_debugging_port_variable}
			+ " is set. Anything on this machine can read and drive the panel while it is; unset it when you are done.";

		return choice;
	}

}

#endif
