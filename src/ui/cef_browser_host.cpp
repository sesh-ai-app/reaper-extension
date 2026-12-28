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

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <auth/secret_string.h>
#include <ui/bridge_hand_off.h>
#include <ui/renderer_bridge_binding.h>
#include <ui/request_policy.h>

#include <include/cef_app.h>
#include <include/cef_browser.h>
#include <include/cef_client.h>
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
#endif

#if defined(_WIN32)
#include <windows.h>

#include <ui/cef_library_loading.h>
#endif

namespace sesh_ai::ui {

	namespace {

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
		// Nothing is logged here. A refusal reason is fixed text, but the URL it was
		// about may carry the authorization code, and naming one without the other is no
		// use to a reader.
		//
		// Unverified until checkpoint 28 runs it: the suite cannot reach this class, and
		// the ordering between `OnBeforeBrowse` and this callback, and the restart after a
		// redirect, are CEF's network-service behaviour at the pinned version.
		class panel_resource_request_handler final : public CefResourceRequestHandler {
		public:
			panel_resource_request_handler(const std::string& configured_redirect_uri, bool is_navigation)
				: configured_redirect_uri_{configured_redirect_uri},
				is_navigation_{is_navigation}
			{
			}

			ReturnValue OnBeforeResourceLoad(
				CefRefPtr<CefBrowser> browser,
				CefRefPtr<CefFrame> frame,
				CefRefPtr<CefRequest> request,
				CefRefPtr<CefCallback> callback) override
			{
				(void) browser;
				(void) callback;

				const auth::secret_string requested_url = url_as_secret(request->GetURL());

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

				ResourceRequestDescription description;
				description.requested_url = requested_url.reveal();
				description.requesting_page_url =
					requesting_page_url_for(frame_report, description.requested_url);
				description.frame = frame_report.frame;
				description.resource_type = to_resource_request_type(request->GetResourceType());
				description.is_redirect = redirected_;

				const ResourceRequestVerdict verdict =
					decide_resource_request(description, configured_redirect_uri_);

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
			// A copy, so the handler does not depend on the client outliving a request
			// CEF is still finishing on the IO thread.
			const std::string configured_redirect_uri_;
			const bool is_navigation_;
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
		// application page has loaded (requirement 30.5).
		class client final
			: public CefClient,
			public CefLifeSpanHandler,
			public CefLoadHandler,
			public CefRequestHandler {
		public:
			explicit client(cef_state& state)
				: state_{state}
			{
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
			// CefLifeSpanHandler — CEF's UI thread
			// ------------------------------------------------------------------

			void OnAfterCreated(CefRefPtr<CefBrowser> browser) override
			{
				{
					const std::lock_guard<std::mutex> lock{state_.mutex};
					state_.browser = browser;
				}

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

				return screen_main_frame_navigation(
					navigation,
					state_.sign_in_redirect_uri,
					state_.hand_off
				);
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

				return new panel_resource_request_handler{state_.sign_in_redirect_uri, is_navigation};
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

		// Guards `browser`, the one member here two threads write. Never held across a
		// CEF call. The hand-off has its own lock.
		std::mutex mutex;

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
		platform_configuration_{std::move(platform_configuration)}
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

		// Empty in every layout the extension builds, so `root_cache_path` stays empty and
		// CEF keeps the profile in memory (requirements 17.7, 26.7). A profile on disk
		// would carry the managed login page's session cookies into the next launch;
		// `CefRuntimeLayout::cache_path` has the reasoning.
		if (!runtime_layout_.cache_path.empty()) {
			CefString(&settings.root_cache_path).FromString(runtime_layout_.cache_path);
		}

		settings.no_sandbox = platform_configuration_.process_sandbox_enabled ? 0 : 1;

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
		// is waiting — which means a browser-process `CefApp` passed to `CefInitialize`
		// below, and none is. The helper's `CefApp` is the renderer's and cannot do this
		// job. Turning the flag on without the handler asks CEF to wait for a callback
		// nothing will make. With it off, `CefDoMessageLoopWork` on a timer is
		// CEF's documented way to integrate with a loop the host already owns.
		settings.external_message_pump = 0;
#endif

#if defined(__APPLE__)
		state_->cef_initialize_called = true;
#endif

		if (!CefInitialize(main_args, settings, nullptr, nullptr)) {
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
		}

		const std::string url = local_asset_url;
		CefRefPtr<cef_state::client> browser_client = state_->browser_client;
		void* const parent_window_handle = parent_window_handle_;

		// `CreateBrowser` is asynchronous: `OnAfterCreated` is what actually records the
		// browser. Returning true here means the request was made, which is all the UI
		// Host's `BrowserHost` contract claims.
		run_on_cef_ui_thread([url, browser_client, parent_window_handle] {
			CefWindowInfo window_info;

			// The panel owns its own layout; REAPER resizes the child window. A zero rect
			// would leave the browser invisible until the first resize, so it is created
			// at a size the dock will immediately override.
			window_info.SetAsChild(
				native_window_handle(parent_window_handle),
				CefRect{0, 0, 480, 640}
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

		CefShutdown();

		cef_shut_down_ = true;
		cef_initialized_ = false;
	}

}
