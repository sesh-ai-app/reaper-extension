// The Login Page Presenter (requirements 17.1, 17.11; design "Login Page Presenter").
//
// The production `auth::LoginPagePresenter`, the Token Manager's seam to the panel's
// browser. It is called on the Network Worker, and it never touches CEF: it writes a
// pending navigation into the Sign-in slot, and the main-thread tick performs it through
// `UiHost::navigate_to_sign_in` or `UiHost::return_to_application`. That keeps every
// write to CEF inside the tick (requirement 2.3), and it means the suite can drive the
// whole presenter without a browser.
//
// ---------------------------------------------------------------------------
// Whether the panel's browser exists
//
// `present_authorization_page` returns false when there is no browser to show the page
// in, which `begin_sign_in` reports as a sign-in that cannot start. The presenter cannot
// ask CEF, because it runs on the Network Worker and the browser belongs to the main
// thread. So the UI Host keeps a `PanelBrowserPresence`, an atomic flag it sets on the
// main thread when the panel's browser is created and clears when the browser is
// closed, and the presenter reads it. The flag is a snapshot: the browser may close
// between the read and the tick, and the tick's navigation then fails the way any
// navigation to a missing browser does. The 10-minute sign-in deadline (17.11) still
// runs from the moment this call returned true, so a sign-in stranded that way is
// abandoned in time.
//
// ---------------------------------------------------------------------------
// Dismissal is idempotent
//
// `dismiss_authorization_page` writes "return to application", whatever was written
// before and whether or not a browser exists. The slot keeps only the latest
// navigation, so a second dismissal replaces the first with the same thing, and a
// dismissal that follows a presentation before the tick ran leaves the panel on the
// application, which is where it should end. Writing with no browser is harmless: the
// tick finds nothing to navigate, and the slot holds no URL.
#ifndef SESH_AI_UI_LOGIN_PAGE_PRESENTER_H
#define SESH_AI_UI_LOGIN_PAGE_PRESENTER_H

#include <atomic>
#include <string>

#include <auth/token_manager.h>
#include <ui/bridge_publishers.h>

namespace sesh_ai::ui {

	// Whether the panel's browser exists, set by the UI Host on the main thread and read
	// by the Login Page Presenter on the Network Worker.
	//
	// Release on the write and acquire on the read, so a presenter that sees `true`
	// also sees everything the main thread did before creating the browser. Nothing
	// here waits or locks.
	class PanelBrowserPresence {
	public:
		PanelBrowserPresence() = default;

		PanelBrowserPresence(const PanelBrowserPresence&) = delete;
		PanelBrowserPresence& operator=(const PanelBrowserPresence&) = delete;
		PanelBrowserPresence(PanelBrowserPresence&&) = delete;
		PanelBrowserPresence& operator=(PanelBrowserPresence&&) = delete;

		// Main thread, once the panel's browser has been created.
		void mark_browser_created()
		{
			browser_exists_.store(true, std::memory_order_release);
		}

		// Main thread, once the panel's browser has closed, and at teardown.
		void mark_browser_closed()
		{
			browser_exists_.store(false, std::memory_order_release);
		}

		// Any thread.
		bool browser_exists() const
		{
			return browser_exists_.load(std::memory_order_acquire);
		}

	private:
		std::atomic<bool> browser_exists_{false};
	};

	// Both references must outlive the presenter. The composition owns all three, and
	// the Token Manager that holds the presenter lives on the Network Worker, which is
	// joined before any of them is destroyed.
	class SignInSlotLoginPagePresenter final : public auth::LoginPagePresenter {
	public:
		SignInSlotLoginPagePresenter(
			const PanelBrowserPresence& panel_browser_presence,
			SignInSlot& sign_in_slot)
			: panel_browser_presence_{panel_browser_presence}
			, sign_in_slot_{sign_in_slot}
		{
		}

		// Network Worker. False, and nothing written, when the panel has no browser.
		bool present_authorization_page(const std::string& authorization_url) override
		{
			if (!panel_browser_presence_.browser_exists()) {
				return false;
			}
			sign_in_slot_.write_navigation_to_sign_in_page(authorization_url);
			return true;
		}

		// Network Worker. Idempotent: see the header comment.
		void dismiss_authorization_page() override
		{
			sign_in_slot_.write_return_to_application();
		}

	private:
		const PanelBrowserPresence& panel_browser_presence_;
		SignInSlot& sign_in_slot_;
	};
}

#endif
