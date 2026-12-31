// Command-key editing shortcuts in the panel's browser on macOS.
//
// Blink leaves Cmd+C, V, X, A, Z, and Shift+Cmd+Z to the browser on macOS, so the
// keyboard handler runs them on the focused frame. Anything else, and every other
// platform, is left alone.

#include <catch2/catch_test_macros.hpp>

#include <ui/browser_editing_shortcut.h>

using sesh_ai::ui::BrowserEditingCommand;
using sesh_ai::ui::HostPlatform;
using sesh_ai::ui::UnhandledBrowserKeyEvent;
using sesh_ai::ui::browser_editing_command_for;

namespace {

	UnhandledBrowserKeyEvent command_key_down(int windows_key_code)
	{
		UnhandledBrowserKeyEvent event;
		event.is_key_down = true;
		event.command_down = true;
		event.windows_key_code = windows_key_code;

		return event;
	}

}

TEST_CASE("browser editing shortcut: each Command-key shortcut runs its command on macOS", "[ui][keyboard]")
{
	CHECK(browser_editing_command_for(command_key_down('C'), HostPlatform::macos) == BrowserEditingCommand::copy);
	CHECK(browser_editing_command_for(command_key_down('V'), HostPlatform::macos) == BrowserEditingCommand::paste);
	CHECK(browser_editing_command_for(command_key_down('X'), HostPlatform::macos) == BrowserEditingCommand::cut);
	CHECK(browser_editing_command_for(command_key_down('A'), HostPlatform::macos) == BrowserEditingCommand::select_all);
	CHECK(browser_editing_command_for(command_key_down('Z'), HostPlatform::macos) == BrowserEditingCommand::undo);

	UnhandledBrowserKeyEvent redo = command_key_down('Z');
	redo.shift_down = true;
	CHECK(browser_editing_command_for(redo, HostPlatform::macos) == BrowserEditingCommand::redo);
}

TEST_CASE("browser editing shortcut: other keys, modifiers, and platforms run nothing", "[ui][keyboard]")
{
	// Blink binds Ctrl+C and the rest itself on Windows and Linux.
	CHECK(browser_editing_command_for(command_key_down('V'), HostPlatform::windows) == BrowserEditingCommand::none);
	CHECK(browser_editing_command_for(command_key_down('V'), HostPlatform::linux) == BrowserEditingCommand::none);

	// Not a shortcut this handles: Cmd+S stays with REAPER's menu.
	CHECK(browser_editing_command_for(command_key_down('S'), HostPlatform::macos) == BrowserEditingCommand::none);

	UnhandledBrowserKeyEvent without_command = command_key_down('V');
	without_command.command_down = false;
	CHECK(browser_editing_command_for(without_command, HostPlatform::macos) == BrowserEditingCommand::none);

	UnhandledBrowserKeyEvent with_option = command_key_down('V');
	with_option.alt_down = true;
	CHECK(browser_editing_command_for(with_option, HostPlatform::macos) == BrowserEditingCommand::none);

	UnhandledBrowserKeyEvent with_control = command_key_down('C');
	with_control.control_down = true;
	CHECK(browser_editing_command_for(with_control, HostPlatform::macos) == BrowserEditingCommand::none);

	UnhandledBrowserKeyEvent shift_paste = command_key_down('V');
	shift_paste.shift_down = true;
	CHECK(browser_editing_command_for(shift_paste, HostPlatform::macos) == BrowserEditingCommand::none);

	// Once per press: the key-up runs nothing.
	UnhandledBrowserKeyEvent key_up = command_key_down('V');
	key_up.is_key_down = false;
	CHECK(browser_editing_command_for(key_up, HostPlatform::macos) == BrowserEditingCommand::none);
}

TEST_CASE("browser editing shortcut: a typed key is kept from REAPER's menu on macOS, a Command key is not", "[ui][keyboard]")
{
	using sesh_ai::ui::browser_keeps_unhandled_key_from_application_menu;

	// Task 48.2: "d" typed into the sign-in form also ran "Dynamic split items…", the
	// Item menu entry whose key equivalent SWELL set to a plain "d".
	UnhandledBrowserKeyEvent typed_d;
	typed_d.is_key_down = true;
	typed_d.windows_key_code = 'D';
	CHECK(browser_keeps_unhandled_key_from_application_menu(typed_d, HostPlatform::macos));

	UnhandledBrowserKeyEvent shifted = typed_d;
	shifted.shift_down = true;
	CHECK(browser_keeps_unhandled_key_from_application_menu(shifted, HostPlatform::macos));

	UnhandledBrowserKeyEvent with_option = typed_d;
	with_option.alt_down = true;
	CHECK(browser_keeps_unhandled_key_from_application_menu(with_option, HostPlatform::macos));

	// Cmd+S still saves the project from REAPER's menu while the panel has focus.
	CHECK_FALSE(browser_keeps_unhandled_key_from_application_menu(command_key_down('S'), HostPlatform::macos));

	// CEF hands only key-downs to the menu, and only on macOS.
	UnhandledBrowserKeyEvent key_up = typed_d;
	key_up.is_key_down = false;
	CHECK_FALSE(browser_keeps_unhandled_key_from_application_menu(key_up, HostPlatform::macos));
	CHECK_FALSE(browser_keeps_unhandled_key_from_application_menu(typed_d, HostPlatform::windows));
	CHECK_FALSE(browser_keeps_unhandled_key_from_application_menu(typed_d, HostPlatform::linux));
}
