// How big the panel's browser is made (task 48.2 follow-up, requirement 15.1).
//
// Measured live in REAPER 7.86 on macOS 15: the browser occupied a fixed strip at the
// left of a full-width dock and never followed the dock. `CefPanelBrowserHost` created
// it at a fixed 480 by 640, and the creation is asynchronous, so the view CEF adds to
// the panel arrives after the docker has already sized the panel and sent its `WM_SIZE`.
// CEF itself gives its view a width-and-height-sizable autoresizing mask on macOS
// (`CefBrowserPlatformDelegateNativeMac::CreateHostWindow`), which keeps the view's
// distance from each edge of the panel constant as the panel resizes. A view created
// smaller than the panel keeps that gap for good.
//
// So there are two parts, and either one alone fills the panel from then on:
//
//   - The browser is created at the panel's client area as measured when it is created,
//     which this header decides. A gap of zero is what the autoresizing mask preserves.
//   - Once the browser exists, the main thread fits the panel's children to its client
//     area once (`fit_panel_window_children_to_client_area`), covering a panel the docker
//     resized between the measurement and the view's arrival. Every later `WM_SIZE` does
//     the same in the panel's dialog procedure, which is what keeps Windows right, where
//     CEF's child `HWND` has no autoresizing.
//
// Pure, so the suite reaches it. The measurement and the fit are Win32 or SWELL calls in
// `entry/reaper_panel_window.cpp`.

#ifndef SESH_AI_UI_PANEL_BROWSER_LAYOUT_H
#define SESH_AI_UI_PANEL_BROWSER_LAYOUT_H

namespace sesh_ai::ui {

	// In the panel's client coordinates: points on macOS, pixels on Windows and Linux.
	struct BrowserViewSize {
		int width = 0;
		int height = 0;

		friend constexpr bool operator==(const BrowserViewSize& left, const BrowserViewSize& right) noexcept
		{
			return left.width == right.width && left.height == right.height;
		}
	};

	// The size used when the panel's client area could not be measured or measured empty:
	// a hidden panel, or no measurement wired. Never zero, because a zero-sized child is
	// invisible until something resizes it, and the fit after creation does that anyway.
	inline constexpr BrowserViewSize unmeasured_panel_browser_view_size{480, 640};

	// The size to create the browser at, given the panel's client area.
	constexpr BrowserViewSize browser_view_size_at_creation(BrowserViewSize panel_client_area) noexcept
	{
		if (panel_client_area.width <= 0 || panel_client_area.height <= 0) {
			return unmeasured_panel_browser_view_size;
		}

		return panel_client_area;
	}

}

#endif
