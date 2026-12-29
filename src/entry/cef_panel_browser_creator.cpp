// `make_panel_browser_creator`, over CEF.
//
// This is the only translation unit outside `src/ui/cef_browser_host.cpp` that names
// `CefPanelBrowserHost`, which is the whole reason it is a file of its own rather than
// part of `plugin_entry.cpp` or `extension_composition.cpp`. Keeping the name here keeps
// every header the Catch2 suite compiles free of anything that needs CEF to link.
//
// ---------------------------------------------------------------------------
// What the suite does not reach
//
// The library compiles and links this against the pinned distribution, but nothing
// in the suite calls it: running it needs REAPER's panel window and a CEF that can
// initialize. What it does is translation — build a host, initialize CEF, bind it,
// hand `UiHost` a `file://` URL — and every decision it could have made instead lives
// behind `UiHost` and `DeferredBrowserHost`, both of which the suite drives against
// recorders. Treat the ordering below as unverified until checkpoint 28 runs it in
// REAPER.

#include <entry/panel_browser_creator.h>

#include <entry/reaper_panel_window.h>
#include <ui/cef_browser_host.h>
#include <ui/cef_remote_debugging.h>
#include <ui/deferred_browser_host.h>
#include <ui/ui_host.h>

#include <cstdlib>
#include <memory>
#include <string>
#include <utility>

namespace sesh_ai::entry {

	namespace {

		// The reason line for a CEF that refused to initialize.
		//
		// `CefPanelBrowserHost::failure_reason()` is the only thing that knows which of
		// the several reasons applied — no distribution at runtime, a second
		// initialization in one process, a helper it could not launch — so it is quoted
		// rather than re-described.
		std::string cef_initialization_failure_reason(const ui::CefPanelBrowserHost& host)
		{
			std::string reason{"the CEF browser could not be initialized"};

			if (!host.failure_reason().empty()) {
				reason.append(": ");
				reason.append(host.failure_reason());
			}

			return reason;
		}

	}

	PanelBrowserInstallation make_panel_browser_creator(
		ui::UiHost& ui_host,
		ui::DeferredBrowserHost& deferred_browser_host,
		const PanelBrowserSettings& settings)
	{
		PanelBrowserInstallation installation;

		// The `file://` URL is built before anything is created, because
		// `build_local_asset_url` is the one thing here that can refuse for a reason
		// worth reporting — a relative directory, a path carrying a scheme, a parent
		// directory segment — and it costs nothing to find that out before CEF is
		// initialized in a process that cannot un-initialize it.
		const ui::LocalAssetUrlResult application_entry_point = ui::build_local_asset_url(
			settings.application_asset_directory,
			ui::default_application_entry_point
		);

		if (!application_entry_point.valid) {
			installation.unavailable_reason =
				std::string{"the React application's assets could not be addressed: "}
					+ application_entry_point.rejection_reason;

			return installation;
		}

		installation.creator = [
			&ui_host,
			&deferred_browser_host,
			state = installation.state,
			runtime_layout = settings.runtime_layout,
			sign_in_hooks = settings.sign_in_hooks,
			application_entry_point_url = application_entry_point.url
		](void* parent_window_handle) -> bool {
			if (parent_window_handle == nullptr) {
				state->last_failure_reason = "REAPER supplied no panel window";

				return false;
			}

			// The developer switch for DevTools, read from the environment only and off
			// when unset (`ui/cef_remote_debugging.h`). Its notice is logged with CEF's
			// own initialization notice, as a warning, every launch it is on.
			const ui::CefRemoteDebuggingChoice remote_debugging = ui::choose_cef_remote_debugging(
				std::getenv(std::string{ui::cef_remote_debugging_port_variable}.c_str())
			);

			ui::CefRuntimeLayout layout = runtime_layout;
			layout.remote_debugging_port = remote_debugging.port;

			auto host = std::make_unique<ui::CefPanelBrowserHost>(
				parent_window_handle,
				std::move(layout)
			);

			// Created filling the panel (`ui/panel_browser_layout.h`). The reader runs in
			// `create_browser`, on this thread.
			host->set_panel_client_area_reader([parent_window_handle] {
				return measure_panel_window_client_area(parent_window_handle);
			});

			// Sign-in (task 44.1). The redirect URI and the presence observer are read on
			// CEF's threads without a lock, so the host refuses them after
			// `CefInitialize`, and they are set here, before it. An empty URI intercepts
			// nothing.
			host->set_sign_in_redirect_uri(sign_in_hooks.sign_in_redirect_uri);

			if (sign_in_hooks.observe_browser_presence) {
				host->set_browser_presence_observer(sign_in_hooks.observe_browser_presence);
			}

			if (sign_in_hooks.post_intercepted_redirect) {
				host->set_intercepted_redirect_handler(sign_in_hooks.post_intercepted_redirect);
			}

			// `CefInitialize` is process-wide and cannot be undone, so it happens before
			// anything is bound and a failure leaves the deferred host unbound rather
			// than bound to a host that never came up.
			const bool cef_initialized = host->initialize_cef();

			state->initialization_notice = host->initialization_notice();

			if (!remote_debugging.notice.empty()) {
				if (!state->initialization_notice.empty()) {
					state->initialization_notice.append("; ");
				}

				state->initialization_notice.append(remote_debugging.notice);
			}

			if (!cef_initialized) {
				state->last_failure_reason = cef_initialization_failure_reason(*host);

				return false;
			}

			// The CEF Token Endpoint can post its request to CEF's UI thread from here on.
			// CEF stays initialized until teardown, so nothing undoes this before then.
			if (sign_in_hooks.note_cef_initialized) {
				sign_in_hooks.note_cef_initialized();
			}

			// Messages from JavaScript go to `UiHost::receive_from_javascript`, which is
			// what puts them through the dispatcher. Set before the browser is created,
			// so a message from a page that loads immediately has somewhere to go.
			host->set_message_from_javascript_handler(
				[&ui_host](std::string message_name, ui::SerializedBridgePayload payload) {
					ui_host.receive_from_javascript(std::move(message_name), std::move(payload));
				}
			);

			// Bound before the browser is created, because `UiHost::create_browser`
			// reaches the host through this and an unbound one refuses. `bind` returns
			// false for a second call, which is what a second `open_panel` getting past
			// `PluginEntry`'s own guard would look like — reported rather than replacing
			// a running browser nothing could then reach.
			if (!deferred_browser_host.bind(host.get())) {
				state->last_failure_reason = "a panel browser is already bound";

				// Not kept. Letting it go out of scope here destroys a host whose CEF is
				// initialized, which is the lesser of the two problems: the alternative
				// is holding a second host the extension has no route to.
				return false;
			}

			// Ownership moves into the shared state, which the plugin entry holds for as
			// long as the extension is loaded. It has to outlive the bind above, and the
			// bind is why it cannot simply be a local.
			ui::CefPanelBrowserHost* const cef_host = host.get();
			state->browser_host = std::move(host);

			// The tick calls this. It is what drains messages from JavaScript onto
			// REAPER's main thread, and on macOS and Linux what runs CEF's loop. Set
			// before the browser is created so the first tick after it pumps.
			//
			// After the pump, the "application page loaded" flag is read once, so a page
			// that reloaded is sent the current sign-in state on the next publish step
			// (requirement 30.5).
			//
			// On the first pump after the browser exists, its view is fitted to the panel
			// once, because it arrives after the docker's last `WM_SIZE`.
			//
			// Then the browser's diagnostic lines are moved into the state for the plugin
			// entry to log. The state is reached by raw pointer because it owns this
			// callable: a `shared_ptr` capture would keep it alive forever.
			PanelBrowserState* const state_for_pump = state.get();

			state->pump_browser_message_loop = [
				cef_host,
				parent_window_handle,
				state_for_pump,
				note_application_page_loaded = sign_in_hooks.note_application_page_loaded
			] {
				cef_host->pump_message_loop();

				if (cef_host->take_browser_created()) {
					fit_panel_window_children_to_client_area(parent_window_handle);
				}

				if (cef_host->take_application_page_loaded() && note_application_page_loaded) {
					note_application_page_loaded();
				}

				for (std::string& line : cef_host->take_diagnostic_lines()) {
					state_for_pump->diagnostic_lines.push_back(std::move(line));
				}
			};

			// Read by teardown step four after CEF shut down: whether this load's CEF data
			// directory could be removed.
			state->read_shutdown_notice = [cef_host] {
				return cef_host->shutdown_notice();
			};

			const ui::CreateBrowserOutcome outcome =
				ui_host.create_browser(application_entry_point_url);

			if (!outcome.created) {
				state->last_failure_reason =
					std::string{"the panel browser was refused: "}
						+ std::string{ui::describe(outcome.refusal)};
			}

			return outcome.created;
		};

		return installation;
	}

}
