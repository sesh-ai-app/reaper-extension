// The CEF side of the UI seam.
//
// This header deliberately does not include CEF. Every CEF type is held inside
// `cef_state`, which is declared here and defined in the translation unit, so
// everything except `cef_browser_host.cpp` can talk about a CEF-backed browser host
// without a CEF distribution on its include path — and the Catch2 suite, which has
// none, still compiles.
//
// Same shape as `daw/reaper_render_host.h` and `entry/reaper_timer_registrar.h`: the
// interface and this header stay dependency-free, and one `*.cpp` is where the library
// lives. The interface itself, and all of this component's logic, is in `ui/ui_host.h`.
//
// ---------------------------------------------------------------------------
// The extension is a shared library, which decides most of what is below
//
// REAPER loads `reaper_sesh_ai.dylib` / `.dll` / `.so` into its own process, and that
// single fact drives the awkward parts:
//
//   - **The subprocess executable is always ours.** CEF's default way of starting a
//     renderer is to re-execute the host binary with process-type arguments. The host
//     binary is REAPER. So `browser_subprocess_path` is set on all three platforms, to
//     a small helper the extension ships — see `CefPlatformConfiguration`.
//   - **CEF is initialized once per process and never again.** `CefInitialize` and
//     `CefShutdown` are process-wide, and REAPER may load and unload an extension
//     during one run. So this object refuses a second initialization rather than
//     attempting one, and `shut_down_cef` is idempotent.
//   - **CEF's process sandbox is off on every platform.** Chromium's sandbox assumes it
//     owns the host process and its bundle or install, and inside REAPER it owns
//     neither. `CefPlatformConfiguration::process_sandbox_enabled` has the evidence.
//   - **CEF gets a directory of its own for each load.** `CefInitialize` and
//     `CefShutdown` bracket a fresh `root_cache_path` that no other REAPER or CEF
//     application shares (`ui/cef_root_cache_directory.h`).
//   - **The browser process is REAPER's, so Chromium's keychain use is too.** On macOS
//     the browser process runs with `use-mock-keychain`, so producers are never asked
//     to let REAPER read "Chromium Safe Storage"
//     (`CefPlatformConfiguration::browser_process_switches`).
//   - **The message loop differs per platform.** Windows supports CEF's
//     multi-threaded message loop, which is what keeps the panel responsive
//     independently of REAPER's main thread (requirements 15.5, 22.4). macOS and Linux
//     do not, so they use the external message pump and `CefDoMessageLoopWork` driven
//     from the extension's timer. Both arrangements leave the browser in its own
//     process; the difference is only which thread runs CEF's own loop.
//
// ---------------------------------------------------------------------------
// Not exercised by the suite
//
// The shared library compiles `cef_browser_host.cpp` against the pinned distribution,
// but the test target has none, so nothing here is run by the suite. What is asserted
// about it lives in `ui/ui_host.h` — the platform configuration, the URL rules, the
// teardown order, and the escaping of a payload on its way into the page. This file is
// the translation layer, and it is deliberately dull, because it is the one part of
// this component the suite cannot reach. Treat what it does at run time as unverified
// until checkpoint 28 opens the panel in REAPER.

#ifndef SESH_AI_UI_CEF_BROWSER_HOST_H
#define SESH_AI_UI_CEF_BROWSER_HOST_H

#include <auth/secret_string.h>
#include <ui/cef_root_cache_directory.h>
#include <ui/panel_browser_layout.h>
#include <ui/ui_host.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace sesh_ai::ui {

	// Where the runtime pieces of a CEF distribution were installed, alongside the
	// extension binary. Filled in by `entry::install_panel_browser_creator` from paths
	// found beside the binary; kept as plain strings so this header stays free of any
	// filesystem library.
	struct CefRuntimeLayout {
		// The helper the renderer, GPU, and utility processes run as, built by the
		// `sesh_ai_cef_subprocess_helper` target. Joined from the extension binary's
		// directory and `CefPlatformConfiguration::subprocess_executable_name` by
		// `entry/cef_subprocess_helper_location.h`.
		std::string subprocess_path;

		// Resolved beside the binary by `entry/cef_framework_location.h`, which says why
		// each is needed. The first on macOS and Windows, the other two on macOS only,
		// and all three empty on Linux.
		//
		// The library CEF's functions come from, loaded before any other CEF call. On
		// macOS the framework executable, `Chromium Embedded Framework.framework/Chromium
		// Embedded Framework`, handed to `cef_load_library`. On Windows `libcef.dll`,
		// handed to `load_cef_library_by_full_path` (`ui/cef_library_loading.h`).
		std::string framework_library_path;

		// macOS. The framework bundle itself, for CEF's `framework_dir_path`. Without it
		// CEF looks inside REAPER's own bundle.
		std::string framework_directory;

		// The plain helper bundle, for CEF's `main_bundle_path`.
		std::string main_bundle_path;

		// CEF's `Resources` directory — `.pak` files and `icudtl.dat`. Left empty on
		// every platform. On macOS they are inside the framework bundle, which
		// `framework_directory` names. On Windows and Linux CEF's default is the
		// directory of the module it is built into, `libcef.dll` or `libcef.so`, and
		// the build puts them beside it.
		std::string resource_directory;

		// CEF's `locales` directory. Empty for the same reasons.
		std::string locales_directory;

		// CEF's `cache_path`: where Chromium would keep the browser's profile on disk.
		// Deliberately left empty on every platform, which CEF treats as an in-memory
		// profile (requirements 17.7, 26.7). A profile on disk would keep the managed
		// login page's session cookies across launches, so a launch could sign in
		// without the producer, against 17.7's fresh sign-in on every launch, and it
		// would put credential-adjacent material on disk, against 17.4. The cost is that
		// the React assets are read from `file://` again on each launch, which is
		// negligible. Kept as a field so the decision is visible where the other paths
		// are, and so `initialize_cef` has one place that reads it.
		//
		// Not `root_cache_path`, which is a different setting: the directory for CEF's
		// installation-wide data and the parent of any disk profile. That one is never
		// empty; `CefPanelBrowserHost` creates it per load (`ui/cef_root_cache_directory.h`).
		// A non-empty value here would have to be inside it.
		std::string cache_path;

		// CEF's `remote_debugging_port`, zero for off, which it is unless a developer set
		// `SESH_AI_CEF_REMOTE_DEBUGGING_PORT` (`ui/cef_remote_debugging.h`). Chromium's
		// DevTools server then listens on 127.0.0.1 only.
		int remote_debugging_port = 0;
	};

	// The `BrowserHost` CEF actually backs.
	//
	// Named for the panel rather than for CEF, because CEF's own API already has a
	// `CefBrowserHost` — the type `CefBrowser::GetHost()` returns, and the one that
	// carries `CreateBrowser` and `CloseBrowser`. Two types of one name inside one
	// translation unit is a trap, and the trap springs as a confusing overload error
	// rather than as a name clash.
	class CefPanelBrowserHost final : public BrowserHost {
	public:
		// `parent_window_handle` is the native handle of REAPER's dockable panel — an
		// `HWND` on Windows and a SWELL `HWND` on macOS and Linux. Held as `void*` so
		// this header needs neither `windows.h` nor swell.
		CefPanelBrowserHost(
			void* parent_window_handle,
			CefRuntimeLayout runtime_layout,
			CefPlatformConfiguration platform_configuration =
				cef_platform_configuration_for(current_host_platform())
		);

		// Declared here and defined in the translation unit, because `cef_state` is
		// incomplete at this point and `std::unique_ptr` needs it complete to destroy.
		~CefPanelBrowserHost() override;

		CefPanelBrowserHost(const CefPanelBrowserHost&) = delete;
		CefPanelBrowserHost& operator=(const CefPanelBrowserHost&) = delete;
		CefPanelBrowserHost(CefPanelBrowserHost&&) = delete;
		CefPanelBrowserHost& operator=(CefPanelBrowserHost&&) = delete;

		// Calls `CefInitialize`. False when it failed or when CEF is already initialized
		// in this process; `failure_reason()` says which. Must be called before
		// `create_browser`.
		bool initialize_cef();

		bool cef_initialized() const;

		// Empty until something failed. The plugin entry logs it and shows the panel an
		// error rather than an empty browser.
		const std::string& failure_reason() const;

		// Something `initialize_cef` worked around or could not, whether or not CEF then
		// initialized. Empty otherwise. Today only the macOS compatibility-mode sysctl
		// (`ui/system_version_compatibility.h`) and the sweep of CEF data directories left
		// by a crash (`ui/cef_root_cache_directory.h`) write it. The plugin entry logs it
		// once.
		const std::string& initialization_notice() const;

		// Something `shut_down_cef` could not do after CEF itself shut down: today, remove
		// this load's CEF data directory. Empty otherwise. The plugin entry logs it.
		const std::string& shutdown_notice() const;

		// Call from the main-thread timer tick, on every platform.
		//
		// Two jobs. It drains the bridge hand-off (`ui/bridge_hand_off.h`), handing
		// messages from JavaScript and intercepted sign-in redirects to their handlers in
		// the order they arrived, which is what keeps them on REAPER's main thread
		// instead of a CEF thread. And
		// on macOS and Linux it pumps CEF's own loop, which those platforms need because
		// they do not support the multi-threaded message loop Windows uses.
		void pump_message_loop();

		// Where a message from JavaScript goes. Set by the plugin entry to
		// `UiHost::receive_from_javascript`. The handler is invoked on the main thread,
		// never on a CEF thread.
		//
		// The signature is the reason requirement 15.4 holds in this direction: the only
		// thing this object can hand over is a name and a `SerializedBridgePayload`.
		using MessageFromJavascriptHandler =
			std::function<void(std::string message_name, SerializedBridgePayload payload)>;

		void set_message_from_javascript_handler(MessageFromJavascriptHandler handler);

		// Where an intercepted sign-in redirect goes (requirement 17.8). Invoked on the
		// main thread, from `pump_message_loop`, once per navigation the request handler
		// cancelled, in the order the hand-off received it relative to messages from
		// JavaScript. The URL carries the authorization code, so it arrives as a secret
		// and is never logged. With no handler set, a redirect is dropped and zeroized.
		using InterceptedRedirectHandler = std::function<void(auth::secret_string redirect_url)>;

		void set_intercepted_redirect_handler(InterceptedRedirectHandler handler);

		// The configured redirect URI the request handler matches with
		// `auth::parse_redirect_url` (requirements 17.8, 17.9). Must be set before
		// `initialize_cef`, after which the request handler reads it on CEF's UI and IO
		// threads without a lock, so a later call is refused and returns false. Left
		// empty, nothing matches and nothing is intercepted.
		bool set_sign_in_redirect_uri(std::string redirect_uri);

		// Told whether the panel's browser exists: true from `OnAfterCreated`, false from
		// `OnBeforeClose`. Invoked on CEF's UI thread, which is the main thread on macOS
		// and Linux and CEF's own thread on Windows, so the observer must be safe to call
		// from either; an atomic store is. The seam the Login Page Presenter's
		// `PanelBrowserPresence` is meant to be driven from. Must be set before
		// `initialize_cef`, for the same reason as the redirect URI; a later call is
		// refused and returns false.
		using BrowserPresenceObserver = std::function<void(bool browser_exists)>;

		bool set_browser_presence_observer(BrowserPresenceObserver observer);

		// Main thread, once per tick. True when the application's own `file://` page
		// finished loading in the main frame since the previous call (requirement 30.5).
		bool take_application_page_loaded();

		// Measures the panel's client area, on the main thread, when `create_browser` is
		// called, so the browser is created filling the panel
		// (`ui/panel_browser_layout.h`). Without one, or when it measures nothing, the
		// browser is created at `unmeasured_panel_browser_view_size`.
		using PanelClientAreaReader = std::function<BrowserViewSize()>;

		void set_panel_client_area_reader(PanelClientAreaReader reader);

		// Main thread, once per tick. True once, on the first call after `OnAfterCreated`,
		// which is when the browser's view is inside the panel and can be fitted to it.
		bool take_browser_created();

		// Main thread, once per tick. The diagnostic lines the callbacks posted since the
		// previous call (`ui/bridge_hand_off.h`), for the plugin entry to log. None
		// quotes a URL.
		std::vector<std::string> take_diagnostic_lines();

		// The function the React application installs on `window` and the extension
		// calls into. One name, stated once, so the C++ and TypeScript sides cannot
		// disagree about it.
		static const char* javascript_bridge_receive_function();

		// The function the React application calls to send a message back. Installed in
		// the renderer by the helper's render process handler, in the main frame of the
		// panel's own page only; `ui/renderer_bridge_binding.h` says how that is decided
		// and why it is a process message rather than CEF's message router.
		static const char* javascript_bridge_send_function();

		// ------------------------------------------------------------------
		// BrowserHost
		// ------------------------------------------------------------------

		bool create_browser(const std::string& local_asset_url) override;
		bool navigate(const std::string& absolute_url) override;

		bool post_message_to_javascript(
			const std::string& message_name,
			const std::string& serialized_json
		) override;

		void close_browser() override;
		void shut_down_cef() override;

		// The CEF objects. Declared but not defined here, so the types its members are
		// made of never reach this header. Public only because the translation unit's own
		// helpers name it; nothing outside can do anything with an incomplete type.
		struct cef_state;

	private:
		std::unique_ptr<cef_state> state_;
		void* parent_window_handle_;
		CefRuntimeLayout runtime_layout_;
		CefPlatformConfiguration platform_configuration_;
		MessageFromJavascriptHandler message_from_javascript_handler_;
		InterceptedRedirectHandler intercepted_redirect_handler_;
		PanelClientAreaReader panel_client_area_reader_;
		CefRootCacheDirectory root_cache_directory_;
		std::string failure_reason_;
		std::string initialization_notice_;
		std::string shutdown_notice_;
		bool cef_initialized_ = false;
		bool cef_shut_down_ = false;
	};

}

#endif
