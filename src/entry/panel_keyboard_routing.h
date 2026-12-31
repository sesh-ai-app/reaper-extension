// Which keystrokes belong to the panel's browser, and what REAPER's keyboard hook is told
// about them (requirement 15.1; design "Plugin Entry" and "UI Host").
//
// REAPER offers every keystroke to its action shortcuts before the focused window sees
// it. Without a hook, typing "d" into the Cognito email field ran "Dynamic split items"
// (task 48.2): the browser had keyboard focus, but REAPER claimed the key first. The
// "accelerator" registration is how an extension takes a place in that queue, and this
// header is what the hook decides. `entry/plugin_entry.cpp` registers it and asks the
// platform the two questions below; this side holds every branch, so the suite reaches
// it without the SDK.
//
// ---------------------------------------------------------------------------
// What the SDK says the hook may answer
//
// `accelerator_register_t::translateAccel` in `reaper_plugin.h` returns 0 when the
// window is not the extension's, 1 to eat the keystroke, -1 to pass it to the window,
// and -20 (Windows only) to pass it even when it is `WM_SYSKEY*` or `VK_MENU`, which
// would otherwise be dropped. The constants below are those numbers, named.
//
// ---------------------------------------------------------------------------
// Whose keystroke it is
//
// The keystroke is the panel's when its target is a descendant of the panel window and
// the panel is visible. "Descendant" and not "the panel itself": the dialog has no
// controls, so a keystroke aimed at the bare dialog has nothing to type into, and REAPER's
// shortcuts keep working. A hidden panel claims nothing, because a hidden view can stay a
// window's first responder on macOS, and a closed panel must not swallow the shortcuts of
// the window it was docked in.
//
// Docked or floating makes no difference. The dock reparents the same window, so the
// browser is a descendant of it either way.
//
// The target is whatever REAPER put in `MSG::hwnd`. On macOS SWELL fills it with the key
// window's first responder (`WDL/swell/swellappmain.mm`, `-[SWELLApplication
// sendEvent:]`), which is CEF's own `NSView`, not a SWELL window. SWELL's `IsChild` is
// `-[NSView isDescendantOf:]` for any view (`WDL/swell/swell-wnd.mm`), so the one
// descendant question works for it unchanged. On Windows `IsChild` walks the window
// parent chain, which includes CEF's `Chrome_WidgetWin` children.
//
// ---------------------------------------------------------------------------
// What the hook answers for a keystroke that is the panel's
//
//   - **Windows: -20.** The window gets every key, including Alt and the `WM_SYSKEY*`
//     messages AltGr produces on German, French, and Spanish layouts. ReaImGui answers the
//     same for its windows.
//   - **Linux: -1.** CEF's browser there is an X11 window that SWELL does not list as a
//     child, so this is rarely reached; when it is, the window gets the key.
//   - **macOS: forward, then 1.** Not -1. After a -1, SWELL's own `sendEvent:` turns
//     Escape into `IDCANCEL` for the window's content view and Return into
//     `SetFocus(content view)` for any first responder that is not an `NSTextView`, and
//     drops both. The browser would lose Return, which submits the sign-in form, and lose
//     focus with it. So the hook hands the event to the target view's own window, which
//     delivers it to the first responder directly, and eats it so neither REAPER nor
//     SWELL sees it again. That is what ReaImGui's `CocoaWindow::handleAccelerator` does.
//     If the event cannot be forwarded — no current key event, no window — the answer
//     falls back to -1, which still keeps REAPER's shortcuts off the key.
//
// Command-key combinations travel the same route on macOS. They reach CEF's view as key
// events and Blink sends Cmd+C, V, X, A, and Z back to the browser unhandled on macOS, so
// `ui/browser_editing_shortcut.h` turns them into the frame's editing commands.

#ifndef SESH_AI_ENTRY_PANEL_KEYBOARD_ROUTING_H
#define SESH_AI_ENTRY_PANEL_KEYBOARD_ROUTING_H

#include <functional>
#include <string_view>

#include <ui/ui_host.h>

namespace sesh_ai::entry {

	// `translateAccel`'s return values, from `reaper_plugin.h`.
	inline constexpr int accelerator_result_not_our_window = 0;
	inline constexpr int accelerator_result_eat_keystroke = 1;
	inline constexpr int accelerator_result_pass_to_window = -1;
	inline constexpr int accelerator_result_pass_to_window_including_system_keys = -20;

	// The two questions the hook asks the platform, as seams. Both take windows as `void*`,
	// the same way `PanelWindow` holds them.
	struct PanelWindowRelations {
		// `IsWindowVisible`.
		std::function<bool(void* window)> is_visible;

		// `IsChild(ancestor, window)`: true for a strict descendant, false for the window
		// itself.
		std::function<bool(void* ancestor, void* window)> is_descendant;

		bool complete() const { return static_cast<bool>(is_visible) && static_cast<bool>(is_descendant); }
	};

	// One keystroke REAPER offered the hook.
	struct PanelKeystroke {
		// The panel window, or null when it has not been created.
		void* panel_window = nullptr;

		// `MSG::hwnd`.
		void* target_window = nullptr;

		// False before the browser exists and from the moment teardown starts. The hook
		// stays registered until the exit step, after CEF has shut down, and a keystroke
		// forwarded into a browser that is gone has nowhere safe to land.
		bool browser_accepts_keystrokes = false;
	};

	enum class PanelKeystrokeRoute {
		// Not the panel's. REAPER handles it as it would without the extension.
		leave_to_reaper,

		// The browser's. Windows and Linux: REAPER passes it to the target window.
		pass_to_browser,

		// The browser's. macOS: forwarded to the target view's window, then eaten.
		forward_to_browser_and_eat
	};

	constexpr std::string_view describe(PanelKeystrokeRoute route) noexcept
	{
		switch (route) {
			case PanelKeystrokeRoute::leave_to_reaper:
				return "leave to reaper";
			case PanelKeystrokeRoute::pass_to_browser:
				return "pass to browser";
			case PanelKeystrokeRoute::forward_to_browser_and_eat:
				return "forward to browser and eat";
		}

		return "unknown route";
	}

	// Whose keystroke it is, and how it reaches the browser. The order of the checks is
	// cheapest first; none of them has a side effect.
	inline PanelKeystrokeRoute route_panel_keystroke(
		const PanelKeystroke& keystroke,
		ui::HostPlatform platform,
		const PanelWindowRelations& relations)
	{
		if (!keystroke.browser_accepts_keystrokes
			|| keystroke.panel_window == nullptr
			|| keystroke.target_window == nullptr
			|| keystroke.target_window == keystroke.panel_window
			|| !relations.complete()) {
			return PanelKeystrokeRoute::leave_to_reaper;
		}

		if (!relations.is_visible(keystroke.panel_window)) {
			return PanelKeystrokeRoute::leave_to_reaper;
		}

		if (!relations.is_descendant(keystroke.panel_window, keystroke.target_window)) {
			return PanelKeystrokeRoute::leave_to_reaper;
		}

		return platform == ui::HostPlatform::macos
			? PanelKeystrokeRoute::forward_to_browser_and_eat
			: PanelKeystrokeRoute::pass_to_browser;
	}

	// What `translateAccel` returns for a route. `forwarded` is read for the macOS route
	// only: whether the platform actually handed the event to the browser's window.
	constexpr int accelerator_result_for(PanelKeystrokeRoute route, ui::HostPlatform platform, bool forwarded) noexcept
	{
		switch (route) {
			case PanelKeystrokeRoute::leave_to_reaper:
				return accelerator_result_not_our_window;

			case PanelKeystrokeRoute::pass_to_browser:
				return platform == ui::HostPlatform::windows
					? accelerator_result_pass_to_window_including_system_keys
					: accelerator_result_pass_to_window;

			case PanelKeystrokeRoute::forward_to_browser_and_eat:
				return forwarded ? accelerator_result_eat_keystroke : accelerator_result_pass_to_window;
		}

		return accelerator_result_not_our_window;
	}

}

#endif
