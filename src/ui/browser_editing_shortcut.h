// Command-key editing shortcuts the panel's browser leaves unhandled on macOS
// (requirement 15.1; design "UI Host").
//
// On macOS Blink does not run Copy, Paste, Cut, Select All, Undo, or Redo for Cmd+C, V,
// X, A, Z, and Shift+Cmd+Z. Its key-binding table leaves them out, with the comment "On
// OS X, we pipe these back to the browser, so that it can do menu item blinking"
// (`third_party/blink/renderer/core/editing/editing_behavior.cc`). A Mac browser answers
// them from its Edit menu. REAPER's Edit menu is REAPER's actions, and CEF hands an
// unhandled key-down to `[[NSApp mainMenu] performKeyEquivalent:]`
// (`libcef/browser/native/browser_platform_delegate_native_mac.mm`), so Cmd+V in the
// sign-in form would do nothing in the field, or paste REAPER items.
//
// So `CefKeyboardHandler::OnKeyEvent`, which CEF calls only for a key event the page did
// not handle, asks this which editing command the event is, runs it on the focused frame,
// and reports the event handled. A page that handles the shortcut itself never gets here.
// Windows and Linux are left alone: Blink binds Ctrl+C and the rest itself there.
//
// This header names no CEF type. `ui/cef_browser_host.cpp` copies the fields it needs out
// of `CefKeyEvent`.

#ifndef SESH_AI_UI_BROWSER_EDITING_SHORTCUT_H
#define SESH_AI_UI_BROWSER_EDITING_SHORTCUT_H

#include <string_view>

#include <ui/ui_host.h>

namespace sesh_ai::ui {

	enum class BrowserEditingCommand {
		none,
		copy,
		paste,
		cut,
		select_all,
		undo,
		redo
	};

	constexpr std::string_view describe(BrowserEditingCommand command) noexcept
	{
		switch (command) {
			case BrowserEditingCommand::none:
				return "none";
			case BrowserEditingCommand::copy:
				return "copy";
			case BrowserEditingCommand::paste:
				return "paste";
			case BrowserEditingCommand::cut:
				return "cut";
			case BrowserEditingCommand::select_all:
				return "select all";
			case BrowserEditingCommand::undo:
				return "undo";
			case BrowserEditingCommand::redo:
				return "redo";
		}

		return "unknown editing command";
	}

	// The parts of an unhandled `CefKeyEvent` the decision reads.
	struct UnhandledBrowserKeyEvent {
		// `KEYEVENT_RAWKEYDOWN` or `KEYEVENT_KEYDOWN`. A key-up or a character event runs
		// nothing, so a shortcut runs once per press.
		bool is_key_down = false;

		bool command_down = false;
		bool control_down = false;
		bool alt_down = false;
		bool shift_down = false;

		// `windows_key_code`, which CEF fills with the Windows virtual-key code on every
		// platform. Letters are their upper-case ASCII value.
		int windows_key_code = 0;
	};

	// The command an unhandled key event stands for, or `none`. Exactly Command, with or
	// without Shift where the shortcut uses it; Control or Option alongside it is some
	// other shortcut.
	constexpr BrowserEditingCommand browser_editing_command_for(
		const UnhandledBrowserKeyEvent& event,
		HostPlatform platform) noexcept
	{
		if (platform != HostPlatform::macos
			|| !event.is_key_down
			|| !event.command_down
			|| event.control_down
			|| event.alt_down) {
			return BrowserEditingCommand::none;
		}

		if (event.windows_key_code == 'Z') {
			return event.shift_down ? BrowserEditingCommand::redo : BrowserEditingCommand::undo;
		}

		if (event.shift_down) {
			return BrowserEditingCommand::none;
		}

		switch (event.windows_key_code) {
			case 'C':
				return BrowserEditingCommand::copy;
			case 'V':
				return BrowserEditingCommand::paste;
			case 'X':
				return BrowserEditingCommand::cut;
			case 'A':
				return BrowserEditingCommand::select_all;
			default:
				return BrowserEditingCommand::none;
		}
	}

	// Whether an unhandled key-down that is not an editing command is kept from REAPER's
	// main menu, which is what `OnKeyEvent` returning true does on macOS.
	//
	// CEF hands every unhandled key-down to `[[NSApp mainMenu] performKeyEquivalent:]`,
	// whatever its modifiers. Blink reports the key-down of a typed character as
	// unhandled, because the character event after it is what inserts the text. And SWELL
	// gives REAPER's menu items their action shortcuts as real key equivalents, a plain
	// letter with no modifier mask when the shortcut is one
	// (`SetMenuItemModifier` in `WDL/swell/swell-menu.mm`). So typing "d" into the sign-in
	// form put "d" in the field and then ran the Item menu's "Dynamic split items…", whose
	// default shortcut is D (task 48.2).
	//
	// Kept: everything without Command. Passed to the menu: Command combinations, so
	// Cmd+S, Cmd+Q and the rest of REAPER's menu shortcuts work while the panel has focus.
	// Windows and Linux: nothing is kept, since CEF does not route keys to a menu there.
	constexpr bool browser_keeps_unhandled_key_from_application_menu(
		const UnhandledBrowserKeyEvent& event,
		HostPlatform platform) noexcept
	{
		return platform == HostPlatform::macos && event.is_key_down && !event.command_down;
	}

}

#endif
