// The CEF Token Endpoint: the production `auth::TokenEndpoint` (decision D3, design
// "CEF Token Endpoint", requirements 17.1, 17.4, 26.3, 29.9, 29.10).
//
// One HTTPS POST to the Cognito token endpoint, made with `CefURLRequest` in the browser
// process. `exchange` runs on the Network Worker. It posts a task to CEF's UI thread that
// creates the request, because `CefURLRequest::Create` must be called on a thread CEF
// knows and the worker is not one, and then waits on the token exchange completion slot.
// The request's client completes the slot from CEF's UI thread.
//
// This header names no CEF type, so the composition root can construct the endpoint
// without CEF on its include path. Everything the endpoint decides is in
// `auth/token_endpoint_exchange.h` and `auth/token_endpoint_response_reading.h`, which
// the suite tests. `cef_token_endpoint.cpp` is the CEF calls alone, and like
// `cef_browser_host.cpp` the suite cannot compile it.
//
// ---------------------------------------------------------------------------
// Lifetimes and threads
//
// The completion slot is shared. Every request client CEF holds keeps its own reference,
// so the slot outlives the last client whatever order teardown destroys things in. The
// Network Worker reaches the same slot through the composition root, for its teardown
// cancel.
//
// `mark_cef_initialized` and `mark_cef_shut_down` are called on the main thread, after
// `CefPanelBrowserHost::initialize_cef` succeeds and before `shut_down_cef`. `exchange`
// reads the flag on the Network Worker, which is why it is atomic. Teardown stops and
// joins the worker before CEF shuts down, so no exchange posts to CEF after `CefShutdown`.
//
// The log writer is called on the Network Worker only, never on CEF's UI thread
// (`auth/token_endpoint_exchange.h` says why).

#ifndef SESH_AI_UI_CEF_TOKEN_ENDPOINT_H
#define SESH_AI_UI_CEF_TOKEN_ENDPOINT_H

#include <auth/token_endpoint_exchange.h>
#include <auth/token_exchange_completion_slot.h>
#include <auth/token_manager.h>

#include <atomic>
#include <functional>
#include <memory>

namespace sesh_ai::ui {

	class CefTokenEndpoint final : public auth::TokenEndpoint {
	public:
		using LogEntryWriter = std::function<void(const auth::token_exchange_log_entry&)>;

		CefTokenEndpoint(
			std::shared_ptr<auth::TokenExchangeCompletionSlot> completion_slot,
			LogEntryWriter write_log_entry
		);

		CefTokenEndpoint(const CefTokenEndpoint&) = delete;
		CefTokenEndpoint& operator=(const CefTokenEndpoint&) = delete;
		CefTokenEndpoint(CefTokenEndpoint&&) = delete;
		CefTokenEndpoint& operator=(CefTokenEndpoint&&) = delete;

		// Network Worker. Blocks until CEF answers, the 15-second timeout passes, or the
		// teardown cancel arrives. Fails as retryable at once when CEF is not initialized.
		auth::token_endpoint_response exchange(const auth::token_endpoint_request& request) override;

		// Main thread.
		void mark_cef_initialized();
		void mark_cef_shut_down();

	private:
		std::shared_ptr<auth::TokenExchangeCompletionSlot> completion_slot_;
		LogEntryWriter write_log_entry_;
		std::atomic<bool> cef_initialized_{false};
	};

}

#endif
