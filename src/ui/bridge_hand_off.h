// The bridge hand-off (design "Architecture", the channel table; requirements 15.4,
// 17.8, 22.1, 30.5).
//
// The one channel from CEF's UI thread to REAPER's main thread. `CefPanelBrowserHost`
// posts into it from its callbacks and drains it in `pump_message_loop`, inside the
// timer tick. It carries three things:
//
//   - A message from JavaScript, as a name and a serialized payload. Nothing else can
//     be put in one, which is why requirement 15.4 holds in this direction: no REAPER
//     handle, and nothing that is not text, crosses from the page.
//   - The intercepted sign-in redirect (task 43.2). The request handler cancels a
//     main-frame navigation to the configured redirect URI and posts its full URL here,
//     once per cancelled navigation. The URL's query carries the authorization code, so
//     it is held as `auth::secret_string` from the moment it is posted, and the source
//     string it came from is zeroized. It is never logged.
//   - Whether the application's own `file://` page has finished loading since the tick
//     last asked, which is what makes the tick resend `view:sign_in_state` to a page
//     that reloaded (requirement 30.5). A flag rather than an item, because any number
//     of loads between two ticks call for one resend.
//
// Messages and redirects share one queue so the tick sees them in the order CEF
// produced them. Beside it, a capped list of diagnostic lines for the log (load errors,
// cancelled navigations, refused requests), none of which quotes a URL.
//
// Written without CEF so the suite can drive it. The decisions it is fed come from
// `ui/request_policy.h`; `screen_main_frame_navigation` below is `OnBeforeBrowse`
// without the CEF types, so Property 31 is checked against the same code the handler
// runs.
#ifndef SESH_AI_UI_BRIDGE_HAND_OFF_H
#define SESH_AI_UI_BRIDGE_HAND_OFF_H

#include <atomic>
#include <cstddef>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <auth/secret_string.h>
#include <ui/browser_diagnostics.h>
#include <ui/request_policy.h>
#include <ui/ui_host.h>

namespace sesh_ai::ui {

	// One message from JavaScript, read and accepted by `read_message_from_javascript`.
	struct HandedOffMessageFromJavascript {
		std::string message_name;
		std::string serialized_json;
	};

	// A main-frame navigation to the redirect URI that the request handler cancelled.
	struct InterceptedSignInRedirect {
		auth::secret_string redirect_url;
	};

	using BridgeHandOffItem = std::variant<HandedOffMessageFromJavascript, InterceptedSignInRedirect>;

	class BridgeHandOff {
	public:
		BridgeHandOff() = default;

		BridgeHandOff(const BridgeHandOff&) = delete;
		BridgeHandOff& operator=(const BridgeHandOff&) = delete;
		BridgeHandOff(BridgeHandOff&&) = delete;
		BridgeHandOff& operator=(BridgeHandOff&&) = delete;

		// CEF's UI thread.
		void post_message_from_javascript(std::string message_name, std::string serialized_json)
		{
			HandedOffMessageFromJavascript message;
			message.message_name = std::move(message_name);
			message.serialized_json = std::move(serialized_json);

			const std::lock_guard<std::mutex> lock{mutex_};
			items_.emplace_back(std::move(message));
		}

		// CEF's UI thread.
		void post_intercepted_redirect(auth::secret_string redirect_url)
		{
			InterceptedSignInRedirect redirect;
			redirect.redirect_url = std::move(redirect_url);

			const std::lock_guard<std::mutex> lock{mutex_};
			items_.emplace_back(std::move(redirect));
		}

		// Main thread. Everything posted since the last call, oldest first.
		std::vector<BridgeHandOffItem> take_all()
		{
			std::vector<BridgeHandOffItem> taken;

			const std::lock_guard<std::mutex> lock{mutex_};
			taken.swap(items_);

			return taken;
		}

		// CEF's UI thread, from `OnLoadEnd`.
		void note_application_page_loaded()
		{
			application_page_loaded_.store(true, std::memory_order_release);
		}

		// Main thread, once per tick. True when the application page finished loading
		// since the previous call, and the flag is cleared by reading it.
		bool take_application_page_loaded()
		{
			return application_page_loaded_.exchange(false, std::memory_order_acq_rel);
		}

		// CEF's UI and IO threads. One line for the extension's log: a main-frame load
		// error, a cancelled navigation, or a refused request. The caller builds it with
		// `url_for_log` (`ui/browser_diagnostics.h`) and never quotes a URL. Kept apart
		// from `take_all`'s queue, because nothing about its order relative to messages
		// and redirects matters to the reader of a log. At most
		// `maximum_browser_diagnostic_lines` per launch, then one line saying so.
		void post_diagnostic_line(std::string line)
		{
			const std::lock_guard<std::mutex> lock{mutex_};

			if (diagnostic_lines_posted_ > maximum_browser_diagnostic_lines) {
				return;
			}

			++diagnostic_lines_posted_;

			if (diagnostic_lines_posted_ > maximum_browser_diagnostic_lines) {
				diagnostic_lines_.emplace_back(browser_diagnostic_lines_exhausted_line);
				return;
			}

			diagnostic_lines_.push_back(std::move(line));
		}

		// Main thread. Every diagnostic line posted since the last call, oldest first.
		std::vector<std::string> take_diagnostic_lines()
		{
			std::vector<std::string> taken;

			const std::lock_guard<std::mutex> lock{mutex_};
			taken.swap(diagnostic_lines_);

			return taken;
		}

	private:
		std::mutex mutex_;
		std::vector<BridgeHandOffItem> items_;
		std::vector<std::string> diagnostic_lines_;
		std::size_t diagnostic_lines_posted_ = 0;
		std::atomic<bool> application_page_loaded_{false};
	};

	// `OnBeforeBrowse` for the main frame, without CEF: decide, and on a cancel post the
	// full URL to the hand-off exactly once. Returns whether to cancel, which is what
	// `OnBeforeBrowse` returns to CEF.
	//
	// The decision's copy of the URL is adopted into the secret rather than copied, so
	// the plaintext does not outlive the call in a string nothing zeroizes.
	inline bool screen_main_frame_navigation(
		const MainFrameNavigation& navigation,
		std::string_view configured_redirect_uri,
		BridgeHandOff& hand_off)
	{
		NavigationDecision decision = decide_main_frame_navigation(navigation, configured_redirect_uri);

		if (!decision.cancel) {
			return false;
		}

		if (decision.redirect_hand_off.has_value()) {
			hand_off.post_intercepted_redirect(auth::secret_string::adopt(*decision.redirect_hand_off));
		}

		return true;
	}

	// `OnLoadEnd`'s test: a load that finished in the main frame on a `file://` page is
	// the application's own page. No other `file://` page can be in the main frame:
	// `UiHost` only loads the application's entry point from disk, and Chromium does not
	// let a remote page navigate the frame to a `file://` URL.
	inline bool is_application_page_load(bool is_main_frame, std::string_view frame_url)
	{
		return is_main_frame && classify_url_scheme(frame_url) == UrlSchemeKind::local_asset;
	}

}

#endif
