// The panel's keyboard hook (task 48.2's defect: typing "d" into the sign-in form ran
// REAPER's "Dynamic split items").
//
// A keystroke aimed at something inside the visible panel goes to the browser, and
// REAPER's shortcuts never see it. Everything else is REAPER's, unchanged. The window
// tree here is a small fake: REAPER's main window, the panel docked in it, CEF's view
// inside the panel, and REAPER's arrange view beside it.

#include <map>
#include <set>

#include <catch2/catch_test_macros.hpp>

#include <entry/panel_keyboard_routing.h>

using sesh_ai::entry::PanelKeystroke;
using sesh_ai::entry::PanelKeystrokeRoute;
using sesh_ai::entry::PanelWindowRelations;
using sesh_ai::entry::accelerator_result_eat_keystroke;
using sesh_ai::entry::accelerator_result_for;
using sesh_ai::entry::accelerator_result_not_our_window;
using sesh_ai::entry::accelerator_result_pass_to_window;
using sesh_ai::entry::accelerator_result_pass_to_window_including_system_keys;
using sesh_ai::entry::route_panel_keystroke;
using sesh_ai::ui::HostPlatform;

namespace {

	int main_window = 0;
	int arrange_view = 0;
	int panel_window = 0;
	int browser_view = 0;
	int browser_inner_view = 0;

	// Parent of each window, as `IsChild` walks it.
	struct window_tree {
		std::map<void*, void*> parent_of{
			{&arrange_view, &main_window},
			{&panel_window, &main_window},
			{&browser_view, &panel_window},
			{&browser_inner_view, &browser_view}
		};

		std::set<void*> hidden;

		PanelWindowRelations relations()
		{
			PanelWindowRelations result;

			result.is_visible = [this](void* window) {
				return hidden.count(window) == 0;
			};

			result.is_descendant = [this](void* ancestor, void* window) {
				auto parent = parent_of.find(window);

				while (parent != parent_of.end()) {
					if (parent->second == ancestor) {
						return true;
					}

					parent = parent_of.find(parent->second);
				}

				return false;
			};

			return result;
		}
	};

	PanelKeystroke keystroke_aimed_at(void* target)
	{
		PanelKeystroke keystroke;
		keystroke.panel_window = &panel_window;
		keystroke.target_window = target;
		keystroke.browser_accepts_keystrokes = true;

		return keystroke;
	}

	constexpr HostPlatform every_platform[] = {HostPlatform::macos, HostPlatform::windows, HostPlatform::linux};

}

TEST_CASE("panel keyboard routing: a key typed into the browser goes to the browser", "[entry][keyboard]")
{
	window_tree tree;

	CHECK(route_panel_keystroke(keystroke_aimed_at(&browser_view), HostPlatform::macos, tree.relations())
		== PanelKeystrokeRoute::forward_to_browser_and_eat);
	CHECK(route_panel_keystroke(keystroke_aimed_at(&browser_view), HostPlatform::windows, tree.relations())
		== PanelKeystrokeRoute::pass_to_browser);
	CHECK(route_panel_keystroke(keystroke_aimed_at(&browser_view), HostPlatform::linux, tree.relations())
		== PanelKeystrokeRoute::pass_to_browser);

	// CEF's focused view can sit deeper than the panel's direct child.
	CHECK(route_panel_keystroke(keystroke_aimed_at(&browser_inner_view), HostPlatform::macos, tree.relations())
		== PanelKeystrokeRoute::forward_to_browser_and_eat);
}

TEST_CASE("panel keyboard routing: keys aimed elsewhere stay REAPER's", "[entry][keyboard]")
{
	window_tree tree;

	for (const HostPlatform platform : every_platform) {
		// The arrange view, and REAPER's main window, which the panel is docked in.
		CHECK(route_panel_keystroke(keystroke_aimed_at(&arrange_view), platform, tree.relations())
			== PanelKeystrokeRoute::leave_to_reaper);
		CHECK(route_panel_keystroke(keystroke_aimed_at(&main_window), platform, tree.relations())
			== PanelKeystrokeRoute::leave_to_reaper);

		// The bare dialog has nothing to type into.
		CHECK(route_panel_keystroke(keystroke_aimed_at(&panel_window), platform, tree.relations())
			== PanelKeystrokeRoute::leave_to_reaper);

		CHECK(route_panel_keystroke(keystroke_aimed_at(nullptr), platform, tree.relations())
			== PanelKeystrokeRoute::leave_to_reaper);
	}
}

TEST_CASE("panel keyboard routing: a hidden panel, no browser, or teardown claims nothing", "[entry][keyboard]")
{
	for (const HostPlatform platform : every_platform) {
		// Hidden, though CEF's view is still the window's first responder.
		window_tree hidden_panel_tree;
		hidden_panel_tree.hidden.insert(&panel_window);

		CHECK(route_panel_keystroke(keystroke_aimed_at(&browser_view), platform, hidden_panel_tree.relations())
			== PanelKeystrokeRoute::leave_to_reaper);

		// The browser is not there yet, or teardown has started.
		window_tree tree;
		PanelKeystroke before_the_browser = keystroke_aimed_at(&browser_view);
		before_the_browser.browser_accepts_keystrokes = false;

		CHECK(route_panel_keystroke(before_the_browser, platform, tree.relations())
			== PanelKeystrokeRoute::leave_to_reaper);

		// No panel window, or nothing to ask.
		PanelKeystroke without_a_panel = keystroke_aimed_at(&browser_view);
		without_a_panel.panel_window = nullptr;

		CHECK(route_panel_keystroke(without_a_panel, platform, tree.relations())
			== PanelKeystrokeRoute::leave_to_reaper);
		CHECK(route_panel_keystroke(keystroke_aimed_at(&browser_view), platform, PanelWindowRelations{})
			== PanelKeystrokeRoute::leave_to_reaper);
	}
}

TEST_CASE("panel keyboard routing: the SDK return code for each route", "[entry][keyboard]")
{
	// The numbers `reaper_plugin.h` documents for `translateAccel`.
	CHECK(accelerator_result_not_our_window == 0);
	CHECK(accelerator_result_eat_keystroke == 1);
	CHECK(accelerator_result_pass_to_window == -1);
	CHECK(accelerator_result_pass_to_window_including_system_keys == -20);

	for (const HostPlatform platform : every_platform) {
		CHECK(accelerator_result_for(PanelKeystrokeRoute::leave_to_reaper, platform, false) == 0);
		CHECK(accelerator_result_for(PanelKeystrokeRoute::leave_to_reaper, platform, true) == 0);
	}

	CHECK(accelerator_result_for(PanelKeystrokeRoute::pass_to_browser, HostPlatform::windows, false) == -20);
	CHECK(accelerator_result_for(PanelKeystrokeRoute::pass_to_browser, HostPlatform::linux, false) == -1);

	// Forwarded on macOS: eaten, so neither REAPER nor SWELL's Escape and Return handling
	// sees it. Not forwarded: passed on, which still keeps REAPER's shortcuts off it.
	CHECK(accelerator_result_for(PanelKeystrokeRoute::forward_to_browser_and_eat, HostPlatform::macos, true) == 1);
	CHECK(accelerator_result_for(PanelKeystrokeRoute::forward_to_browser_and_eat, HostPlatform::macos, false) == -1);
}
