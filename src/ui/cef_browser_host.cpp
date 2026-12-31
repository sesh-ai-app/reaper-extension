// The one translation unit that includes CEF.
//
// Keeping CEF here is what makes the UI Host's logic testable without a CEF
// distribution: the suite substitutes a `BrowserHost` and never links this file. The
// same arrangement as `entry/reaper_timer_registrar.cpp` for the REAPER SDK.
//
// ---------------------------------------------------------------------------
// Compiled, not exercised
//
// The shared library always compiles this against the distribution `CMakeLists.txt`
// pins (154.0.28+g564dd6c+chromium-154.0.8037.58), so the compiler holds it to CEF's
// API at that version. Nothing in the suite runs it, and nothing will notice if what it
// does at run time is wrong until checkpoint 28 opens the panel in REAPER.
//
// Everything about this component that *can* be held to a contract was put in
// `ui/ui_host.h` for exactly that reason.
//
// ---------------------------------------------------------------------------
// Thread discipline
//
// Three threads touch this object and each one is allowed a different set of calls.
//
//   REAPER's main thread — the constructor, `initialize_cef`, `pump_message_loop`, and
//   every `BrowserHost` operation. These are the calls the UI Host makes, and the UI
//   Host only ever runs inside a timer tick (requirement 22.3).
//
//   CEF's UI thread — the callbacks. On Windows this is a thread CEF owns, because the
//   multi-threaded message loop is what keeps the panel repainting while REAPER's main
//   thread is busy (requirements 15.5, 22.4). On macOS and Linux it is the main thread,
//   pumped from the tick. Either way the browser reference is only ever read under the
//   lock.
//
//   CEF's IO and renderer threads — nothing here. `OnProcessMessageReceived` arrives on
//   the UI thread, and what it carries is put on a queue that `pump_message_loop` drains
//   on the main thread. A message from JavaScript must not reach the dispatcher on a CEF
//   thread: the dispatcher calls the REAPER C API.
//
// So every operation that CEF requires on its UI thread is posted there, and everything
// handed back to the extension is queued to the main thread. The lock covers only the
// browser reference and the inbound queue, and is never held across a CEF call.

#include <ui/cef_browser_host.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <auth/secret_string.h>
#include <ui/bridge_hand_off.h>
#include <ui/browser_diagnostics.h>
#include <ui/browser_editing_shortcut.h>
#include <ui/panel_browser_layout.h>
#include <ui/renderer_bridge_binding.h>
#include <ui/request_policy.h>

#include <include/cef_app.h>
#include <include/cef_browser.h>
#include <include/cef_client.h>
#include <include/cef_command_line.h>
#include <include/cef_frame.h>
#include <include/cef_keyboard_handler.h>
#include <include/cef_life_span_handler.h>
#include <include/cef_load_handler.h>
#include <include/cef_process_message.h>
#include <include/cef_request.h>
#include <include/cef_request_handler.h>
#include <include/cef_resource_request_handler.h>
#include <include/cef_task.h>
#include <include/cef_values.h>

#if defined(__APPLE__)
#include <include/wrapper/cef_library_loader.h>

#include <ui/application_exception_handling.h>
#include <ui/system_version_compatibility.h>
#endif

#if defined(_WIN32)
#include <windows.h>

#include <ui/cef_library_loading.h>
#endif

// Last, after <windows.h> on Windows. Through `auth/platform_secure_random.h` it defines
// WIN32_LEAN_AND_MEAN, which this translation unit deliberately does not compile under
// (see `sesh_ai_platform_floor` in CMakeLists.txt); included after <windows.h>, the
// definition no longer changes what <windows.h> declared.
#include <ui/platform_cef_root_cache_filesystem.h>

namespace sesh_ai::ui {

	namespace {

		// What Chromium paints before a document has a background of its own: the moment
		// between creating the view and the first paint of the chat panel or of the
		// managed login page. CEF's default is opaque white, which flashes against the
		// dark panel. This is `--sesh-bg` (#151519), the charcoal in
		// `ui/src/styles/brand-tokens.css`, which copies the monorepo's
		// branding/Sesh-AI-Branding-v0.2.md section 3; `ui/index.html` paints the same
		// value before its script loads. Change it there first, then here. Opaque, because
		// CEF reads a transparent alpha on a windowed browser as "use white".
		constexpr cef_color_t panel_background_color = CefColorSetARGB(0xFF, 0x15, 0x15, 0x19);

		// The arguments of one process message from the renderer, in the shape
		// `read_message_from_javascript` reads. The renderer half that writes them is the
		// helper's (`ui/cef_subprocess_helper_main.cpp`), and the positions both halves use
		// are `ui/renderer_bridge_binding.h`'s.
		class process_message_argument_list_view {
		public:
			explicit process_message_argument_list_view(CefRefPtr<CefListValue> arguments)
				: arguments_{std::move(arguments)}
			{
			}

			std::size_t size() const
			{
				return arguments_.get() == nullptr ? 0 : arguments_->GetSize();
			}

			bool is_string(std::size_t index) const
			{
				return arguments_->GetType(index) == VTYPE_STRING;
			}

			std::string string_at(std::size_t index) const
			{
				// UTF-16 in CEF, UTF-8 from here on, which is what the JSON parser and the
				// outbound queue expect.
				return arguments_->GetString(index).ToString();
			}

		private:
			CefRefPtr<CefListValue> arguments_;
		};

		// A task that runs an arbitrary callable on a CEF thread.
		//
		// Written out rather than using `CefCreateClosureTask`, because a hand-rolled
		// `CefTask` is the one spelling that has been stable across every CEF version this
		// project might end up on.
		template <typename CallableType>
		class posted_task final : public CefTask {
		public:
			explicit posted_task(CallableType callable)
				: callable_{std::move(callable)}
			{
			}

			void Execute() override
			{
				callable_();
			}

		private:
			CallableType callable_;

			IMPLEMENT_REFCOUNTING(posted_task);
		};

		// Runs `callable` on CEF's UI thread — immediately when already there, so that a
		// synchronous path stays synchronous.
		template <typename CallableType>
		void run_on_cef_ui_thread(CallableType callable)
		{
			if (CefCurrentlyOn(TID_UI)) {
				callable();
				return;
			}

			CefPostTask(TID_UI, new posted_task<CallableType>{std::move(callable)});
		}

		// The browser process's `CefApp`, which REAPER's process is. Its one job is the
		// switches `CefPlatformConfiguration::browser_process_switches` names, which has
		// the reasons. It gives CEF no browser process handler, so the external message
		// pump stays off (see `initialize_cef`). The helper has its own `CefApp`, and this
		// one is never handed to a subprocess.
		class browser_application final : public CefApp {
		public:
			explicit browser_application(std::vector<std::string> switches)
				: switches_{std::move(switches)}
			{
			}

			void OnBeforeCommandLineProcessing(
				const CefString& process_type,
				CefRefPtr<CefCommandLine> command_line) override
			{
				// Empty for the browser process. CEF calls this only in the process the
				// `CefApp` was given to, but the check costs nothing and matches cefclient.
				if (!process_type.empty() || command_line == nullptr) {
					return;
				}

				for (const std::string& name : switches_) {
					if (!command_line->HasSwitch(name)) {
						command_line->AppendSwitch(name);
					}
				}
			}

		private:
			std::vector<std::string> switches_;

			IMPLEMENT_REFCOUNTING(browser_application);
		};

		// A URL CEF reported, held as a secret from the moment it is converted. Any URL a
		// callback sees might be the sign-in redirect, whose query carries the
		// authorization code, so the UTF-8 copy is zeroized when it goes out of scope.
		// CEF's own UTF-16 `CefString` is beyond this code's reach.
		auth::secret_string url_as_secret(const CefString& url)
		{
			std::string converted = url.ToString();
			return auth::secret_string::adopt(converted);
		}

		// CEF's resource types, one for one (`ui/request_policy.h` says why the
		// description carries them). An unknown value, from a CEF newer than the pinned
		// one, is a subresource, which the policy treats no differently.
		ResourceRequestType to_resource_request_type(cef_resource_type_t resource_type)
		{
			switch (resource_type) {
			case RT_MAIN_FRAME:
				return ResourceRequestType::main_frame;
			case RT_SUB_FRAME:
				return ResourceRequestType::sub_frame;
			case RT_STYLESHEET:
				return ResourceRequestType::stylesheet;
			case RT_SCRIPT:
				return ResourceRequestType::script;
			case RT_IMAGE:
				return ResourceRequestType::image;
			case RT_FONT_RESOURCE:
				return ResourceRequestType::font_resource;
			case RT_SUB_RESOURCE:
				return ResourceRequestType::sub_resource;
			case RT_OBJECT:
				return ResourceRequestType::object;
			case RT_MEDIA:
				return ResourceRequestType::media;
			case RT_WORKER:
				return ResourceRequestType::worker;
			case RT_SHARED_WORKER:
				return ResourceRequestType::shared_worker;
			case RT_PREFETCH:
				return ResourceRequestType::prefetch;
			case RT_FAVICON:
				return ResourceRequestType::favicon;
			case RT_XHR:
				return ResourceRequestType::xhr;
			case RT_PING:
				return ResourceRequestType::ping;
			case RT_SERVICE_WORKER:
				return ResourceRequestType::service_worker;
			case RT_CSP_REPORT:
				return ResourceRequestType::csp_report;
			case RT_PLUGIN_RESOURCE:
				return ResourceRequestType::plugin_resource;
			case RT_NAVIGATION_PRELOAD_MAIN_FRAME:
				return ResourceRequestType::navigation_preload_main_frame;
			case RT_NAVIGATION_PRELOAD_SUB_FRAME:
				return ResourceRequestType::navigation_preload_sub_frame;
			default:
				return ResourceRequestType::sub_resource;
			}
		}

		// The backstop for requirement 17.9, and the run-time half of
		// `evaluate_resource_request` (task 43.2, decision D2).
		//
		// One per request, because `OnResourceRedirect` and the `OnBeforeResourceLoad`
		// that follows it belong to the same request and the redirect flag is that
		// request's alone. Every method runs on CEF's IO thread.
		//
		// The decision is `decide_resource_request`, made in `OnBeforeResourceLoad` from
		// the request's current URL. CEF restarts a redirected request and calls
		// `OnBeforeResourceLoad` again with the new URL, which is how a redirect to the
		// redirect URI is refused before it is sent. For a main-frame navigation,
		// `OnBeforeBrowse` has already run on the UI thread, at the start of the
		// navigation and again at each redirect, so a navigation to the redirect URI was
		// cancelled and handed off there before this sees it. This hands nothing off.
		//
		// A main-frame load is told apart by `CefRequest::GetResourceType()`, not by
		// `is_navigation` or the frame: CEF passes the frame as it is before the load
		// commits, and passed `is_navigation` false for the application's `file://` load
		// on macOS (`ui/request_policy.h` has the detail).
		//
		// A refusal is posted to the hand-off as one diagnostic line: the fixed reason
		// and the requested URL's scheme and host only (`url_for_log`), because the full
		// URL may carry the authorization code. A `file://` target also gets its path.
		// Repeats of a reason and host are not posted again this launch.
		//
		// The frame URL CEF passes here is the frame's committed page, so the
		// subresources of a page that is still loading arrive against the page before it,
		// or against no URL before the first commit. On macOS that refused the managed
		// login page's CloudFront assets (from a frame with no URL) and, after sign-in,
		// the application's own script (from a frame still on the Cognito page), which
		// left the panel blank. So a `file://` target is judged by itself, and a
		// main-frame subresource by the latest main-frame load this handler allowed for
		// the browser (`MainFrameLoadTargets`), which it records here, on the IO thread,
		// before any subresource of that page is requested (`ui/request_policy.h` has the
		// rules and the window this leaves).
		//
		// Unverified until checkpoint 28 runs it: the suite cannot reach this class, and
		// the ordering between `OnBeforeBrowse` and this callback, and the restart after a
		// redirect, are CEF's network-service behaviour at the pinned version.
		class panel_resource_request_handler final : public CefResourceRequestHandler {
		public:
			// `hand_off`, `refusal_log_limiter`, and `main_frame_load_targets` belong to the browser host's
			// `cef_state`, which is destroyed only after `CefShutdown` has returned, so
			// after the last IO-thread callback.
			panel_resource_request_handler(
				const std::string& configured_redirect_uri,
				std::string application_entry_point,
				bool is_navigation,
				BridgeHandOff& hand_off,
				RequestRefusalLogLimiter& refusal_log_limiter,
				MainFrameLoadTargets& main_frame_load_targets)
				: configured_redirect_uri_{configured_redirect_uri},
				application_entry_point_{std::move(application_entry_point)},
				is_navigation_{is_navigation},
				hand_off_{hand_off},
				refusal_log_limiter_{refusal_log_limiter},
				main_frame_load_targets_{main_frame_load_targets}
			{
			}

			ReturnValue OnBeforeResourceLoad(
				CefRefPtr<CefBrowser> browser,
				CefRefPtr<CefFrame> frame,
				CefRefPtr<CefRequest> request,
				CefRefPtr<CefCallback> callback) override
			{
				(void) callback;

				const auth::secret_string requested_url = url_as_secret(request->GetURL());

				// Read when the request is decided rather than when the handler was made,
				// so each hop of a redirected main-frame load sees the hop before it.
				const bool has_browser = browser.get() != nullptr;
				const int browser_identifier = has_browser ? browser->GetIdentifier() : 0;
				const auth::secret_string latest_main_frame_load_target = has_browser
					? main_frame_load_targets_.latest(browser_identifier)
					: auth::secret_string{};

				// A request with no frame (a service worker's) has no page to judge it
				// by, so its frame URL is empty, which `evaluate_resource_request` refuses.
				const bool has_frame = frame.get() != nullptr;
				const bool is_main_frame = has_frame && frame->IsMain();
				const auth::secret_string frame_url =
					has_frame ? url_as_secret(frame->GetURL()) : auth::secret_string{};

				const CefRefPtr<CefFrame> parent_frame =
					has_frame ? frame->GetParent() : CefRefPtr<CefFrame>{};
				const auth::secret_string parent_frame_url = parent_frame.get() != nullptr
					? url_as_secret(parent_frame->GetURL())
					: auth::secret_string{};

				ResourceRequestFrameReport frame_report;
				frame_report.is_navigation = is_navigation_;
				frame_report.frame =
					is_main_frame ? ResourceRequestFrame::main_frame : ResourceRequestFrame::subframe;
				frame_report.frame_url = frame_url.reveal();
				frame_report.parent_frame_url = parent_frame_url.reveal();
				frame_report.latest_main_frame_load_target = latest_main_frame_load_target.reveal();

				ResourceRequestDescription description;
				description.requested_url = requested_url.reveal();
				description.resource_type = to_resource_request_type(request->GetResourceType());
				description.requesting_page_url = requesting_page_url_for(frame_report, description.resource_type);
				description.frame = frame_report.frame;
				description.is_redirect = redirected_;

				const ResourceRequestVerdict verdict = decide_resource_request(
					description,
					configured_redirect_uri_,
					application_entry_point_
				);

				if (!verdict.permitted) {
					write_refusal_line(description, verdict, has_frame, is_main_frame);
				}

				// The page this browser's main frame is now loading, for the subresources
				// that follow. The redirect URI is never recorded: it was refused above.
				if (verdict.permitted && has_browser
					&& description.resource_type == ResourceRequestType::main_frame) {
					main_frame_load_targets_.record(browser_identifier, description.requested_url);
				}

				return verdict.permitted ? RV_CONTINUE : RV_CANCEL;
			}

			void OnResourceRedirect(
				CefRefPtr<CefBrowser> browser,
				CefRefPtr<CefFrame> frame,
				CefRefPtr<CefRequest> request,
				CefRefPtr<CefResponse> response,
				CefString& new_url) override
			{
				(void) browser;
				(void) frame;
				(void) request;
				(void) response;
				(void) new_url;

				// Recorded for the description only; the decision is the same either way.
				redirected_ = true;
			}

		private:
			// One line per distinct reason and requested host per launch
			// (`RequestRefusalLogLimiter`). The resource type and `is_navigation` are
			// named because they are what decides which rule applied. A `file://` target
			// is named with its path, which carries nothing secret and is what tells a
			// near miss of the entry point from something else; every other URL is named
			// by scheme and host only.
			void write_refusal_line(
				const ResourceRequestDescription& description,
				const ResourceRequestVerdict& verdict,
				bool has_frame,
				bool is_main_frame)
			{
				const std::string requested_host =
					url_for_log(description.requested_url, UrlLogDetail::scheme_and_host);

				if (!refusal_log_limiter_.first_refusal(verdict.refusal_reason, requested_host)) {
					return;
				}

				const bool is_local_target = classify_url_scheme(description.requested_url) == UrlSchemeKind::local_asset;
				const std::string requested = is_local_target
					? url_for_log(description.requested_url, UrlLogDetail::scheme_host_and_path)
					: requested_host;

				std::string line{"Refused a "};
				line.append(!has_frame ? "frameless" : is_main_frame ? "main-frame" : "subframe");
				line.append(" request (type ");
				line.append(describe(description.resource_type));
				line.append(is_navigation_ ? ", a navigation" : ", not a navigation");
				line.append(") for ");
				line.append(requested);

				if (description.resource_type == ResourceRequestType::main_frame) {
					line.append(" while the frame was on ");
				} else {
					line.append(" from a page at ");
				}

				line.append(url_for_log(description.requesting_page_url, UrlLogDetail::scheme_and_host));
				line.append(": ");
				line.append(verdict.refusal_reason);
				line.append(". Further refusals for this reason and host are not logged.");

				hand_off_.post_diagnostic_line(std::move(line));
			}

			// Copies, so the handler does not depend on the client outliving a request
			// CEF is still finishing on the IO thread.
			const std::string configured_redirect_uri_;
			const std::string application_entry_point_;
			const bool is_navigation_;
			BridgeHandOff& hand_off_;
			RequestRefusalLogLimiter& refusal_log_limiter_;
			MainFrameLoadTargets& main_frame_load_targets_;
			bool redirected_ = false;

			IMPLEMENT_REFCOUNTING(panel_resource_request_handler);
		};

		// The panel's native handle, in whatever `CefWindowHandle` is on this platform.
		//
		// Three different things, which is why it is a function rather than a cast at the
		// call site. An `HWND` on Windows and a `void*`-or-`NSView*` on macOS are both
		// pointers; an X11 `Window` on Linux is an integer, and a pointer does not convert
		// to one without going through `std::uintptr_t`.
		//
		// Two open items, both needing a running REAPER to settle, and neither of them
		// resolvable here:
		//
		//   - On macOS, REAPER's dock panel handle is a SWELL `HWND`, which is an
		//     Objective-C object rather than an `NSView*`. Whether CEF accepts it directly,
		//     or whether the view has to be pulled out of it first, is a question for the
		//     SDK validation step. If CEF's `cef_window_handle_t` turns out to be declared
		//     as `NSView*` rather than `void*` on this platform, this translation unit has
		//     to become Objective-C++ as well.
		//   - On Linux, REAPER under SWELL is GDK-backed, so the handle has to be resolved
		//     to an X11 window before CEF sees it.
		inline CefWindowHandle native_window_handle(void* parent_window_handle)
		{
#if defined(__linux__)
			return static_cast<CefWindowHandle>(
				reinterpret_cast<std::uintptr_t>(parent_window_handle)
			);
#else
			return static_cast<CefWindowHandle>(parent_window_handle);
#endif
		}

	}

	// The CEF objects, and the client that owns the callbacks.
	//
	// Defined here so that `cef_browser_host.h` names none of these types.
	struct CefPanelBrowserHost::cef_state {
		// The browser-process client. Holds the life-span handler that captures the
		// browser and the IPC entry point for messages from JavaScript.
		//
		// It is also the panel's request handler (task 43.2, decision D2), which enforces
		// at run time the two policies `ui/request_policy.h` decides: the sign-in redirect
		// is cancelled and handed off, and no frame loads what `evaluate_resource_request`
		// refuses or the redirect URI. And it is the load handler that tells the tick the
		// application page has loaded (requirement 30.5). And it is the keyboard handler
		// that runs the Command-key editing shortcuts Blink leaves to the browser on macOS
		// (`ui/browser_editing_shortcut.h`).
		class client final
			: public CefClient,
			public CefKeyboardHandler,
			public CefLifeSpanHandler,
			public CefLoadHandler,
			public CefRequestHandler {
		public:
			explicit client(cef_state& state)
				: state_{state}
			{
			}

			CefRefPtr<CefKeyboardHandler> GetKeyboardHandler() override
			{
				return this;
			}

			CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override
			{
				return this;
			}

			CefRefPtr<CefLoadHandler> GetLoadHandler() override
			{
				return this;
			}

			CefRefPtr<CefRequestHandler> GetRequestHandler() override
			{
				return this;
			}

			// ------------------------------------------------------------------
			// CefKeyboardHandler — CEF's UI thread
			// ------------------------------------------------------------------

			// Called only for a key event the page left unhandled. True stops CEF passing it
			// on to `[[NSApp mainMenu] performKeyEquivalent:]`, which is REAPER's menu.
			bool OnKeyEvent(
				CefRefPtr<CefBrowser> browser,
				const CefKeyEvent& event,
				CefEventHandle os_event) override
			{
				(void) os_event;

				UnhandledBrowserKeyEvent unhandled_event;
				unhandled_event.is_key_down = event.type == KEYEVENT_RAWKEYDOWN || event.type == KEYEVENT_KEYDOWN;
				unhandled_event.command_down = (event.modifiers & EVENTFLAG_COMMAND_DOWN) != 0;
				unhandled_event.control_down = (event.modifiers & EVENTFLAG_CONTROL_DOWN) != 0;
				unhandled_event.alt_down = (event.modifiers & EVENTFLAG_ALT_DOWN) != 0;
				unhandled_event.shift_down = (event.modifiers & EVENTFLAG_SHIFT_DOWN) != 0;
				unhandled_event.windows_key_code = event.windows_key_code;

				const BrowserEditingCommand command =
					browser_editing_command_for(unhandled_event, current_host_platform());

				if (command == BrowserEditingCommand::none || browser.get() == nullptr) {
					// A typed character's key-down reaches here unhandled, and CEF would
					// hand it to REAPER's menu next, where a plain-letter shortcut runs.
					return browser_keeps_unhandled_key_from_application_menu(
						unhandled_event,
						current_host_platform()
					);
				}

				CefRefPtr<CefFrame> frame = browser->GetFocusedFrame();

				if (frame.get() == nullptr) {
					frame = browser->GetMainFrame();
				}

				if (frame.get() == nullptr) {
					return false;
				}

				switch (command) {
					case BrowserEditingCommand::copy:
						frame->Copy();
						break;
					case BrowserEditingCommand::paste:
						frame->Paste();
						break;
					case BrowserEditingCommand::cut:
						frame->Cut();
						break;
					case BrowserEditingCommand::select_all:
						frame->SelectAll();
						break;
					case BrowserEditingCommand::undo:
						frame->Undo();
						break;
					case BrowserEditingCommand::redo:
						frame->Redo();
						break;
					case BrowserEditingCommand::none:
						return false;
				}

				return true;
			}

			// ------------------------------------------------------------------
			// CefLifeSpanHandler — CEF's UI thread
			// ------------------------------------------------------------------

			void OnAfterCreated(CefRefPtr<CefBrowser> browser) override
			{
				{
					const std::lock_guard<std::mutex> lock{state_.mutex};
					state_.browser = browser;
				}

				// The browser's view is inside the panel from here on, so the next tick
				// fits it to the panel (`ui/panel_browser_layout.h`).
				state_.browser_created_since_last_check.store(true, std::memory_order_release);

				// Outside the lock, which is never held across a call out of this file.
				if (state_.browser_presence_observer) {
					state_.browser_presence_observer(true);
				}
			}

			void OnBeforeClose(CefRefPtr<CefBrowser> browser) override
			{
				bool panel_browser_closed = false;

				{
					const std::lock_guard<std::mutex> lock{state_.mutex};

					if (state_.browser.get() != nullptr
						&& state_.browser->IsSame(browser)) {
						state_.browser = nullptr;
						panel_browser_closed = true;
					}
				}

				// Any browser on this client, popups included, and outside the lock above,
				// which `forget` takes itself.
				state_.main_frame_load_targets.forget(browser->GetIdentifier());

				if (panel_browser_closed && state_.browser_presence_observer) {
					state_.browser_presence_observer(false);
				}
			}

			// ------------------------------------------------------------------
			// CefRequestHandler — `OnBeforeBrowse` on CEF's UI thread,
			// `GetResourceRequestHandler` on its IO thread
			// ------------------------------------------------------------------

			// Requirement 17.8. Called before the navigation's request is made, and again
			// before each server redirect is followed (`is_redirect`), which is how
			// Cognito's 302 to the redirect URI is caught before the URI is requested.
			// `screen_main_frame_navigation` decides and posts the full URL to the
			// hand-off once; returning true cancels, so CEF makes no request for it and
			// calls `OnBeforeBrowse` for it no more. A subframe's navigation is left to
			// the resource request handler, which refuses the redirect URI and hands
			// nothing off.
			//
			// Every browser using this client is screened, including any popup the
			// login page opens, because cancelling is the safe half of the decision.
			// The URL is never logged.
			bool OnBeforeBrowse(
				CefRefPtr<CefBrowser> browser,
				CefRefPtr<CefFrame> frame,
				CefRefPtr<CefRequest> request,
				bool user_gesture,
				bool is_redirect) override
			{
				(void) browser;
				(void) user_gesture;

				if (frame.get() == nullptr || !frame->IsMain()) {
					return false;
				}

				const auth::secret_string target_url = url_as_secret(request->GetURL());

				MainFrameNavigation navigation;
				navigation.target_url = target_url.reveal();
				navigation.is_redirect = is_redirect;

				const bool cancelled = screen_main_frame_navigation(
					navigation,
					state_.sign_in_redirect_uri,
					state_.hand_off
				);

				if (cancelled) {
					state_.hand_off.post_diagnostic_line(
						"Cancelled the panel's navigation to the sign-in redirect uri at "
						+ url_for_log(navigation.target_url, UrlLogDetail::scheme_and_host)
						+ " and handed it to sign-in."
					);
				}

				return cancelled;
			}

			// Requirement 17.9, and `evaluate_resource_request` at run time. A handler
			// for every request rather than only suspicious ones, because which requests
			// are suspicious is the decision the handler makes; returning null would let
			// the request through undecided.
			CefRefPtr<CefResourceRequestHandler> GetResourceRequestHandler(
				CefRefPtr<CefBrowser> browser,
				CefRefPtr<CefFrame> frame,
				CefRefPtr<CefRequest> request,
				bool is_navigation,
				bool is_download,
				const CefString& request_initiator,
				bool& disable_default_handling) override
			{
				(void) browser;
				(void) frame;
				(void) request;
				(void) is_download;
				(void) request_initiator;
				(void) disable_default_handling;

				std::string application_entry_point;

				{
					const std::lock_guard<std::mutex> lock{state_.mutex};
					application_entry_point = state_.application_entry_point;
				}

				return new panel_resource_request_handler{
					state_.sign_in_redirect_uri,
					std::move(application_entry_point),
					is_navigation,
					state_.hand_off,
					state_.refusal_log_limiter,
					state_.main_frame_load_targets
				};
			}

			// ------------------------------------------------------------------
			// CefLoadHandler — CEF's UI thread
			// ------------------------------------------------------------------

			// Requirement 30.5. The application's page finished loading in the panel's
			// main frame, so the next tick resends the latest sign-in view state to it.
			// Not called for a navigation `OnBeforeBrowse` cancelled, since that never
			// commits.
			void OnLoadEnd(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, int http_status_code) override
			{
				(void) http_status_code;

				if (frame.get() == nullptr) {
					return;
				}

				{
					const std::lock_guard<std::mutex> lock{state_.mutex};

					if (state_.browser.get() == nullptr || !state_.browser->IsSame(browser)) {
						return;
					}
				}

				const std::string frame_url = frame->GetURL().ToString();

				if (is_application_page_load(frame->IsMain(), frame_url)) {
					state_.hand_off.note_application_page_loaded();
				}
			}

			// A main-frame load that failed, which otherwise leaves the panel blank with
			// nothing in the log. One line: Chromium's error code and name, and the URL's
			// scheme, host, and path without its query (`url_for_log`). `ERR_ABORTED` is
			// what a navigation cancelled by `OnBeforeBrowse` reports, and it is logged
			// too, because the line beside it says why.
			void OnLoadError(
				CefRefPtr<CefBrowser> browser,
				CefRefPtr<CefFrame> frame,
				ErrorCode error_code,
				const CefString& error_text,
				const CefString& failed_url) override
			{
				(void) browser;

				if (frame.get() == nullptr || !frame->IsMain()) {
					return;
				}

				const auth::secret_string url = url_as_secret(failed_url);

				state_.hand_off.post_diagnostic_line(
					"The panel's page did not load: error " + std::to_string(static_cast<int>(error_code))
					+ " (" + error_text.ToString() + ") for "
					+ url_for_log(url.reveal(), UrlLogDetail::scheme_host_and_path) + "."
				);
			}

			// ------------------------------------------------------------------
			// CefClient — CEF's UI thread
			// ------------------------------------------------------------------

			bool OnProcessMessageReceived(
				CefRefPtr<CefBrowser> browser,
				CefRefPtr<CefFrame> frame,
				CefProcessId source_process,
				CefRefPtr<CefProcessMessage> message) override
			{
				if (source_process != PID_RENDERER) {
					return false;
				}

				// The frame is judged again here, from the browser's own view of it,
				// rather than trusting that the renderer only bound the function where
				// `ui/renderer_bridge_binding.h` says it should. The renderer is the less
				// trusted of the two processes.
				const std::string frame_url =
					frame.get() == nullptr ? std::string{} : frame->GetURL().ToString();

				BridgeFrameDescription frame_description;
				frame_description.is_main_frame = frame.get() != nullptr && frame->IsMain();
				frame_description.url = frame_url;

				{
					const std::lock_guard<std::mutex> lock{state_.mutex};
					frame_description.belongs_to_panel_browser =
						state_.browser.get() != nullptr && state_.browser->IsSame(browser);
				}

				// Converted rather than compared directly: `CefString`'s comparison
				// overloads have moved around between CEF versions, and `ToString` has
				// not.
				MessageFromJavascriptRead read = read_message_from_javascript(
					message->GetName().ToString(),
					frame_description,
					process_message_argument_list_view{message->GetArgumentList()}
				);

				if (!read.consumed()) {
					return false;
				}

				// Ours and refused. Nothing is queued: the renderer code this extension
				// ships never sends one of these, so whatever did is not owed an answer.
				if (!read.readable()) {
					return true;
				}

				// Queued rather than handled. The handler reaches the Main-Thread
				// Dispatcher, and on Windows this is CEF's own thread rather than
				// REAPER's main one (requirement 22.3). `pump_message_loop`, called from
				// the timer tick, is what hands it over.
				state_.hand_off.post_message_from_javascript(
					std::move(read.message_name),
					std::move(read.serialized_json)
				);

				return true;
			}

		private:
			cef_state& state_;

			IMPLEMENT_REFCOUNTING(client);
		};

		// Guards `browser`, `application_entry_point`, and `main_frame_load_targets`, the
		// members here more than one thread touches after `CefInitialize`. Never held
		// across a CEF call. The hand-off and the refusal log limiter have their own
		// locks.
		std::mutex mutex;

		// The `file://` URL the panel's browser was created with, which is the one
		// `file://` page a main-frame load may put in it (`ui/request_policy.h`).
		// Written by `create_browser` on the main thread before it asks CEF for the
		// browser, read on CEF's IO thread by `GetResourceRequestHandler`.
		std::string application_entry_point;

		// The latest main-frame load the request handler allowed, per browser, which is
		// the page a main-frame subresource is judged by (`ui/request_policy.h`).
		// Guarded by `mutex`, which it takes itself; declared after it so it is
		// constructed with it.
		MainFrameLoadTargets main_frame_load_targets{mutex};

		// One refusal line per reason and host per launch, across every request handler.
		RequestRefusalLogLimiter refusal_log_limiter;

		// Set by `OnAfterCreated` on CEF's UI thread, taken by the tick.
		std::atomic<bool> browser_created_since_last_check{false};

		CefRefPtr<CefBrowser> browser;
		CefRefPtr<client> browser_client;

		// From CEF's UI thread to the main thread: messages from JavaScript, intercepted
		// sign-in redirects, and the application-page-loaded flag (`ui/bridge_hand_off.h`).
		BridgeHandOff hand_off;

		// Written on the main thread before `initialize_cef` only, and read without a
		// lock on CEF's UI and IO threads afterwards. CEF's threads are started by
		// `CefInitialize`, so every read happens after the last write.
		std::string sign_in_redirect_uri;
		CefPanelBrowserHost::BrowserPresenceObserver browser_presence_observer;

#if defined(__APPLE__)
		// Whether `cef_load_library` succeeded, so the destructor knows whether there is
		// anything to unload, and whether `CefInitialize` was ever reached, so it knows
		// whether unloading is safe.
		bool framework_loaded = false;
		bool cef_initialize_called = false;
#endif
	};

	CefPanelBrowserHost::CefPanelBrowserHost(
		void* parent_window_handle,
		CefRuntimeLayout runtime_layout,
		CefPlatformConfiguration platform_configuration)
		: state_{std::make_unique<cef_state>()},
		parent_window_handle_{parent_window_handle},
		runtime_layout_{std::move(runtime_layout)},
		platform_configuration_{std::move(platform_configuration)},
		root_cache_directory_{platform_cef_root_cache_filesystem()}
	{
	}

	CefPanelBrowserHost::~CefPanelBrowserHost()
	{
		// Deliberately not a shutdown. `CefShutdown` is process-wide and ordered against
		// the timer and the queues (requirement 1.2), so it belongs to
		// `ShutdownSequence` and to the plugin entry that drives it — not to whenever this
		// object happens to be destroyed. A destructor that shut CEF down would make the
		// ordering depend on declaration order in a file this component cannot see.

#if defined(__APPLE__)
		// The framework is unloaded only when CEF never started or was shut down
		// cleanly. Unloading it under a running CEF, or after a `CefInitialize` that
		// failed partway, could leave its threads executing unmapped code inside REAPER,
		// so then it stays loaded until the process exits.
		if (state_->framework_loaded && (!state_->cef_initialize_called || cef_shut_down_)) {
			cef_unload_library();
		}
#endif
	}

	const char* CefPanelBrowserHost::javascript_bridge_receive_function()
	{
		return "window.seshAiBridge.receive";
	}

	const char* CefPanelBrowserHost::javascript_bridge_send_function()
	{
		// The renderer installs the function under this name, so it is read from the
		// header both processes compile. `data()` is safe as a C string because the
		// view was made from a literal.
		return javascript_bridge_send_function_name.data();
	}

	bool CefPanelBrowserHost::cef_initialized() const
	{
		return cef_initialized_;
	}

	const std::string& CefPanelBrowserHost::failure_reason() const
	{
		return failure_reason_;
	}

	const std::string& CefPanelBrowserHost::initialization_notice() const
	{
		return initialization_notice_;
	}

	const std::string& CefPanelBrowserHost::shutdown_notice() const
	{
		return shutdown_notice_;
	}

	void CefPanelBrowserHost::set_message_from_javascript_handler(MessageFromJavascriptHandler handler)
	{
		message_from_javascript_handler_ = std::move(handler);
	}

	void CefPanelBrowserHost::set_intercepted_redirect_handler(InterceptedRedirectHandler handler)
	{
		intercepted_redirect_handler_ = std::move(handler);
	}

	bool CefPanelBrowserHost::set_sign_in_redirect_uri(std::string redirect_uri)
	{
		if (cef_initialized_ || cef_shut_down_) {
			return false;
		}

		state_->sign_in_redirect_uri = std::move(redirect_uri);
		return true;
	}

	bool CefPanelBrowserHost::set_browser_presence_observer(BrowserPresenceObserver observer)
	{
		if (cef_initialized_ || cef_shut_down_) {
			return false;
		}

		state_->browser_presence_observer = std::move(observer);
		return true;
	}

	bool CefPanelBrowserHost::take_application_page_loaded()
	{
		return state_->hand_off.take_application_page_loaded();
	}

	void CefPanelBrowserHost::set_panel_client_area_reader(PanelClientAreaReader reader)
	{
		panel_client_area_reader_ = std::move(reader);
	}

	bool CefPanelBrowserHost::take_browser_created()
	{
		return state_->browser_created_since_last_check.exchange(false, std::memory_order_acq_rel);
	}

	std::vector<std::string> CefPanelBrowserHost::take_diagnostic_lines()
	{
		return state_->hand_off.take_diagnostic_lines();
	}

	bool CefPanelBrowserHost::initialize_cef()
	{
		if (cef_initialized_) {
			failure_reason_ = "cef is already initialized in this process";
			return false;
		}

		if (cef_shut_down_) {
			// `CefInitialize` after `CefShutdown` is not supported in the same process.
			failure_reason_ = "cef has been shut down and cannot be initialized again";
			return false;
		}

		if (runtime_layout_.subprocess_path.empty()) {
			// Not a detail that can be defaulted. Without it CEF re-executes REAPER with
			// renderer arguments, and REAPER does not know what to do with them.
			failure_reason_ = "no cef subprocess executable path was supplied";
			return false;
		}

#if defined(__APPLE__)
		// The framework is not linked, because a linked framework is looked for
		// relative to REAPER's executable, and so is CefScopedLibraryLoader's
		// `LoadInMain`. The path is resolved beside this binary instead
		// (`entry/cef_framework_location.h`), and every CEF call below goes through the
		// function pointers `cef_load_library` fills.
		if (runtime_layout_.framework_library_path.empty()
			|| runtime_layout_.framework_directory.empty()
			|| runtime_layout_.main_bundle_path.empty()) {
			failure_reason_ = "the cef framework and main bundle paths were not supplied";
			return false;
		}

		if (!state_->framework_loaded) {
			if (cef_load_library(runtime_layout_.framework_library_path.c_str()) == 0) {
				failure_reason_ =
					"the chromium embedded framework could not be loaded from '"
					+ runtime_layout_.framework_library_path + "'";
				return false;
			}

			state_->framework_loaded = true;
		}
#endif

#if defined(_WIN32)
		// `libcef.dll` is delay-loaded, because an import would be looked for in REAPER's
		// search path. Loaded here by the path resolved beside this binary, before
		// anything below: `CefSettings` and `CefString` call into it as well as
		// `CefInitialize`, and a delay-load that cannot find it crashes REAPER rather than
		// failing. `ui/cef_library_loading.h` has the rest.
		if (runtime_layout_.framework_library_path.empty()) {
			failure_reason_ = "the path to libcef.dll was not supplied";
			return false;
		}

		const CefLibraryLoadOutcome cef_library_load =
			load_cef_library_by_full_path(runtime_layout_.framework_library_path);

		if (!cef_library_load.loaded) {
			failure_reason_ = cef_library_load.failure_reason;
			return false;
		}
#endif

		// This load's own `root_cache_path`, after removing any a crash left behind. If
		// none can be created CEF is not initialized: the fallback would be the default
		// directory every CEF application shares, with its process-singleton lock
		// (`ui/cef_root_cache_directory.h`). A failed `CefInitialize` below leaves the
		// directory for the next load's sweep, because CEF may still be using it.
		if (!root_cache_directory_.prepare()) {
			failure_reason_ = root_cache_directory_.failure_reason();
			return false;
		}

		initialization_notice_ = root_cache_directory_.notice();

#if defined(_WIN32)
		CefMainArgs main_args{::GetModuleHandleW(nullptr)};
#else
		CefMainArgs main_args{0, nullptr};
#endif

		CefSettings settings;

		// The browser gets its own process on every platform (requirements 15.5, 22.4).
		// There is no path here that sets `single_process`: that mode shares a process
		// with REAPER, which is the arrangement those two requirements exist to rule out.
		CefString(&settings.browser_subprocess_path).FromString(runtime_layout_.subprocess_path);

#if defined(__APPLE__)
		// Both deliberately. Without the first CEF looks for the framework, and so for
		// its resources and locales, inside REAPER's bundle. Without the second the
		// browser process and the helpers take different bundle identifiers and cannot
		// find each other's Mach services. `entry/cef_framework_location.h` has the
		// sources for both.
		CefString(&settings.framework_dir_path).FromString(runtime_layout_.framework_directory);
		CefString(&settings.main_bundle_path).FromString(runtime_layout_.main_bundle_path);
#endif

		if (!runtime_layout_.resource_directory.empty()) {
			CefString(&settings.resources_dir_path).FromString(runtime_layout_.resource_directory);
		}

		if (!runtime_layout_.locales_directory.empty()) {
			CefString(&settings.locales_dir_path).FromString(runtime_layout_.locales_directory);
		}

		// CEF's installation-wide data and the singleton lock go in this load's directory,
		// and nowhere shared.
		CefString(&settings.root_cache_path).FromString(root_cache_directory_.path());

		// The profile. Empty in every layout the extension builds, so CEF keeps it in
		// memory (requirements 17.7, 26.7). A profile on disk would carry the managed
		// login page's session cookies into the next launch; `CefRuntimeLayout::cache_path`
		// has the reasoning. CEF requires a non-empty value to be `root_cache_path` or a
		// directory inside it.
		if (!runtime_layout_.cache_path.empty()) {
			CefString(&settings.cache_path).FromString(runtime_layout_.cache_path);
		}

		// Off on every platform; `CefPlatformConfiguration::process_sandbox_enabled` says
		// why, and the helper is built without CEF's sandbox support to match.
		settings.no_sandbox = platform_configuration_.process_sandbox_enabled ? 0 : 1;

		// Zero, which is off, unless a developer set `SESH_AI_CEF_REMOTE_DEBUGGING_PORT`
		// (`ui/cef_remote_debugging.h`). CEF's DevTools server binds 127.0.0.1.
		settings.remote_debugging_port = runtime_layout_.remote_debugging_port;

		// Every browser's background until its document paints one. Set here rather than
		// on `CefBrowserSettings` so it also covers any browser CEF creates without
		// `create_browser`, such as a popup; a `CefBrowserSettings::background_color`
		// left at zero (transparent) defers to this value.
		settings.background_color = panel_background_color;

		// Adds the browser process's switches, `use-mock-keychain` on macOS, before CEF
		// reads its command line (`CefPlatformConfiguration::browser_process_switches`).
		// CEF keeps its own reference for as long as it runs.
		const CefRefPtr<CefApp> application{
			new browser_application{platform_configuration_.browser_process_switches}
		};

#if defined(_WIN32)
		// CEF runs its own loop on its own thread, so the panel keeps repainting while
		// REAPER's main thread is inside a tool call.
		settings.multi_threaded_message_loop = 1;
		settings.external_message_pump = 0;
#else
		// Neither macOS nor Linux supports the multi-threaded message loop, so CEF's loop
		// is driven from the extension's timer instead. The browser is still a separate
		// process; only CEF's own bookkeeping shares this thread.
		settings.multi_threaded_message_loop = 0;

		// Deliberately off, even though pumping is what happens below. CEF's external
		// message pump is the *optimised* form of this arrangement and it requires a
		// `CefBrowserProcessHandler::OnScheduleMessagePumpWork` to tell the host when work
		// is waiting — which means a browser process handler on the `CefApp` passed to
		// `CefInitialize` below, and `browser_application` has none: it only adds
		// command-line switches. The helper's `CefApp` is the renderer's and cannot do
		// this job. Turning the flag on without the handler asks CEF to wait for a callback
		// nothing will make. With it off, `CefDoMessageLoopWork` on a timer is
		// CEF's documented way to integrate with a loop the host already owns.
		settings.external_message_pump = 0;
#endif

#if defined(__APPLE__)
		state_->cef_initialize_called = true;

		// REAPER is built against the 10.12 SDK, so macOS runs it in 10.16 compatibility
		// mode, and Chromium's `MacOSVersion()` CHECKs against that version inside
		// `CefInitialize`. The mode is off for this one call and restored as soon as it
		// returns, whatever it returned; `ui/system_version_compatibility.h` has the
		// evidence and the condition for removing this.
		bool initialized = false;
		{
			SystemVersionCompatibilitySuspension version_compatibility{
				system_version_compatibility_access_for_this_process()
			};

			initialized = CefInitialize(main_args, settings, application, nullptr);

			version_compatibility.restore();

			// Chromium's `InitializeMac()` registers `NSApplicationCrashOnExceptions = YES`
			// for the whole process during `CefInitialize`, which made an AppKit exception in
			// REAPER's own Help menu fatal. Put back AppKit's default, whatever
			// `CefInitialize` returned, because REAPER keeps running either way;
			// `ui/application_exception_handling.h` has the detail.
			register_non_fatal_application_exceptions();

			const std::string& compatibility_notice = version_compatibility.notice();

			if (!compatibility_notice.empty()) {
				if (!initialization_notice_.empty()) {
					initialization_notice_.append("; ");
				}

				initialization_notice_.append(compatibility_notice);
			}
		}
#else
		const bool initialized = CefInitialize(main_args, settings, application, nullptr);
#endif

		if (!initialized) {
			failure_reason_ = "cef initialization failed";
			return false;
		}

		state_->browser_client = new cef_state::client{*state_};
		cef_initialized_ = true;
		failure_reason_.clear();

		return true;
	}

	bool CefPanelBrowserHost::create_browser(const std::string& local_asset_url)
	{
		if (!cef_initialized_ || cef_shut_down_) {
			return false;
		}

		if (parent_window_handle_ == nullptr) {
			// No dockable panel yet. Creating a windowless browser instead would show the
			// producer nothing and report success.
			return false;
		}

		{
			const std::lock_guard<std::mutex> lock{state_->mutex};

			if (state_->browser.get() != nullptr) {
				return false;
			}

			// Before `CreateBrowser`, so the browser's first load is judged against it.
			state_->application_entry_point = local_asset_url;
		}

		const std::string url = local_asset_url;
		CefRefPtr<cef_state::client> browser_client = state_->browser_client;
		void* const parent_window_handle = parent_window_handle_;

		// Measured here, on the main thread that owns the panel, rather than on CEF's UI
		// thread, which on Windows is another thread.
		const BrowserViewSize initial_size = browser_view_size_at_creation(
			panel_client_area_reader_ ? panel_client_area_reader_() : BrowserViewSize{}
		);

		// `CreateBrowser` is asynchronous: `OnAfterCreated` is what actually records the
		// browser. Returning true here means the request was made, which is all the UI
		// Host's `BrowserHost` contract claims.
		run_on_cef_ui_thread([url, browser_client, parent_window_handle, initial_size] {
			CefWindowInfo window_info;

			// Created filling the panel's client area. On macOS CEF gives the view a
			// width-and-height-sizable autoresizing mask, which keeps its distance from
			// each edge of the panel, so a view created smaller than the panel stays that
			// much smaller however the dock resizes. `ui/panel_browser_layout.h` has the
			// rest, including the fit after creation.
			window_info.SetAsChild(
				native_window_handle(parent_window_handle),
				CefRect{0, 0, initial_size.width, initial_size.height}
			);

			CefBrowserSettings browser_settings;

			// The marker the renderer reads in `OnBrowserCreated`, and the first of the
			// three things that decide whether a frame gets `seshAiBridgeSend`
			// (`ui/renderer_bridge_binding.h`). A popup is created without it.
			CefRefPtr<CefDictionaryValue> extra_info = CefDictionaryValue::Create();
			extra_info->SetBool(CefString{std::string{panel_browser_marker_key}}, true);

			::CefBrowserHost::CreateBrowser(
				window_info,
				browser_client,
				CefString{url},
				browser_settings,
				extra_info,
				nullptr
			);
		});

		return true;
	}

	bool CefPanelBrowserHost::navigate(const std::string& absolute_url)
	{
		if (!cef_initialized_ || cef_shut_down_) {
			return false;
		}

		CefRefPtr<CefBrowser> browser;

		{
			const std::lock_guard<std::mutex> lock{state_->mutex};
			browser = state_->browser;
		}

		if (browser.get() == nullptr) {
			return false;
		}

		const std::string url = absolute_url;

		run_on_cef_ui_thread([browser, url] {
			const CefRefPtr<CefFrame> frame = browser->GetMainFrame();

			if (frame.get() != nullptr) {
				frame->LoadURL(CefString{url});
			}
		});

		return true;
	}

	bool CefPanelBrowserHost::post_message_to_javascript(
		const std::string& message_name,
		const std::string& serialized_json)
	{
		if (!cef_initialized_ || cef_shut_down_) {
			return false;
		}

		CefRefPtr<CefBrowser> browser;

		{
			const std::lock_guard<std::mutex> lock{state_->mutex};
			browser = state_->browser;
		}

		if (browser.get() == nullptr) {
			return false;
		}

		// Both halves go through `to_javascript_string_literal`, which is where the
		// escaping is defined and where the suite holds it to its invariants. A payload
		// carries agent-authored conversation text, so this is an injection boundary
		// rather than a formatting one.
		std::string script{javascript_bridge_receive_function()};
		script.append("(")
			.append(to_javascript_string_literal(message_name))
			.append(", ")
			.append(to_javascript_string_literal(serialized_json))
			.append(");");

		run_on_cef_ui_thread([browser, script] {
			const CefRefPtr<CefFrame> frame = browser->GetMainFrame();

			if (frame.get() != nullptr) {
				// The URL and line number are for the page's own error reporting, and an
				// empty URL is what CEF documents for a script with no source file.
				frame->ExecuteJavaScript(CefString{script}, CefString{}, 0);
			}
		});

		return true;
	}

	void CefPanelBrowserHost::pump_message_loop()
	{
		// Drained and then handled with no lock held: the handlers reach the dispatcher,
		// which may publish back across the bridge. In arrival order, so a message the
		// page sent before a redirect was intercepted is handled before it.
		std::vector<BridgeHandOffItem> items = state_->hand_off.take_all();

		for (BridgeHandOffItem& item : items) {
			if (auto* const message = std::get_if<HandedOffMessageFromJavascript>(&item)) {
				if (message_from_javascript_handler_) {
					message_from_javascript_handler_(
						std::move(message->message_name),
						SerializedBridgePayload{std::move(message->serialized_json)}
					);
				}
				continue;
			}

			// With no handler the redirect is dropped here, and its secret zeroized
			// when `items` goes out of scope.
			if (auto* const redirect = std::get_if<InterceptedSignInRedirect>(&item)) {
				if (intercepted_redirect_handler_) {
					intercepted_redirect_handler_(std::move(redirect->redirect_url));
				}
			}
		}

#if !defined(_WIN32)
		if (cef_initialized_ && !cef_shut_down_) {
			CefDoMessageLoopWork();
		}
#endif
	}

	void CefPanelBrowserHost::close_browser()
	{
		if (!cef_initialized_ || cef_shut_down_) {
			return;
		}

		CefRefPtr<CefBrowser> browser;

		{
			const std::lock_guard<std::mutex> lock{state_->mutex};
			browser = state_->browser;
		}

		if (browser.get() == nullptr) {
			return;
		}

		// `true` forces the close: a `beforeunload` handler in the page must not be able
		// to keep REAPER from quitting.
		run_on_cef_ui_thread([browser] {
			browser->GetHost()->CloseBrowser(true);
		});

		// The browser is not cleared here — `OnBeforeClose` does that, and clearing it
		// early would leave CEF holding a browser this object no longer knows about.
		// `shut_down_cef` below is what gives CEF the chance to finish.
	}

	void CefPanelBrowserHost::shut_down_cef()
	{
		if (!cef_initialized_ || cef_shut_down_) {
			return;
		}

#if !defined(_WIN32)
		// The close requested above completes on CEF's UI thread, and `CefShutdown`
		// requires it to have finished. On macOS and Linux that thread is this one, so the
		// loop has to be pumped until the browser is gone.
		//
		// Bounded rather than unbounded. A page that will not close must not hang REAPER's
		// quit — the producer would report Sesh as having frozen their DAW, which is worse
		// than a helper process that outlives the shutdown by a moment. The bound is
		// generous relative to a close that is going to succeed.
		//
		// Not a loop on Windows: CEF's own thread runs the close there, and `CefShutdown`
		// blocks until that thread has finished. Spinning this one would be a busy-wait
		// that accomplishes nothing.
		constexpr int maximum_close_pump_iterations = 1000;

		for (int iteration = 0; iteration < maximum_close_pump_iterations; ++iteration) {
			{
				const std::lock_guard<std::mutex> lock{state_->mutex};

				if (state_->browser.get() == nullptr) {
					break;
				}
			}

			CefDoMessageLoopWork();
		}
#endif

		state_->browser_client = nullptr;

		// `CefShutdown`, and only then this load's CEF directory: CEF holds its lock and
		// files until it returns. A failed removal is one line for the plugin entry to
		// log, and the next load's sweep takes the directory.
		shutdown_notice_ = root_cache_directory_.shut_down_cef_then_remove([] { CefShutdown(); });

		cef_shut_down_ = true;
		cef_initialized_ = false;
	}

}
