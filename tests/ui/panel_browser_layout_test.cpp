// Examples for the size the panel's browser is created at (`ui/panel_browser_layout.h`).

#include <catch2/catch_test_macros.hpp>

#include <ui/panel_browser_layout.h>

using sesh_ai::ui::BrowserViewSize;
using sesh_ai::ui::browser_view_size_at_creation;
using sesh_ai::ui::unmeasured_panel_browser_view_size;

TEST_CASE("panel browser layout: the browser is created filling the panel's client area", "[ui][panel_browser_layout]")
{
	// The dock measured in task 48.2: full width at the bottom of REAPER's window.
	CHECK(browser_view_size_at_creation(BrowserViewSize{1680, 330}) == BrowserViewSize{1680, 330});
	CHECK(browser_view_size_at_creation(BrowserViewSize{1, 1}) == BrowserViewSize{1, 1});
}

TEST_CASE("panel browser layout: an empty or unmeasured panel falls back to a visible size", "[ui][panel_browser_layout]")
{
	CHECK(browser_view_size_at_creation(BrowserViewSize{}) == unmeasured_panel_browser_view_size);
	CHECK(browser_view_size_at_creation(BrowserViewSize{0, 330}) == unmeasured_panel_browser_view_size);
	CHECK(browser_view_size_at_creation(BrowserViewSize{1680, 0}) == unmeasured_panel_browser_view_size);
	CHECK(browser_view_size_at_creation(BrowserViewSize{-5, 330}) == unmeasured_panel_browser_view_size);
	CHECK(unmeasured_panel_browser_view_size.width > 0);
	CHECK(unmeasured_panel_browser_view_size.height > 0);
}
