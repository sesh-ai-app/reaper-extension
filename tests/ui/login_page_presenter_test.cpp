// The Login Page Presenter (requirements 17.1, 17.11).
//
// The presenter is the Token Manager's seam to the panel's browser, and it does two
// things: it refuses to present when the panel has no browser, and otherwise it leaves
// the latest navigation in the Sign-in slot for the tick. These cases pin down that a
// refusal writes nothing, that a presentation writes the URL it was given, and that a
// dismissal, once or twice and after a presentation or without one, leaves "return to
// application" in the slot.
#include <optional>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include <ui/bridge_publishers.h>
#include <ui/login_page_presenter.h>

using sesh_ai::ui::PanelBrowserPresence;
using sesh_ai::ui::PendingSignInNavigation;
using sesh_ai::ui::SignInNavigationKind;
using sesh_ai::ui::SignInSlot;
using sesh_ai::ui::SignInSlotLoginPagePresenter;

namespace
{
	const std::string example_authorization_url =
		"https://login.example.com/oauth2/authorize?response_type=code&state=example-state";
}

TEST_CASE("the Login Page Presenter refuses to present without a browser", "[login_page_presenter]")
{
	PanelBrowserPresence panel_browser_presence;
	SignInSlot sign_in_slot;
	SignInSlotLoginPagePresenter presenter{panel_browser_presence, sign_in_slot};

	SECTION("before the browser is created")
	{
		REQUIRE_FALSE(presenter.present_authorization_page(example_authorization_url));
		REQUIRE_FALSE(sign_in_slot.has_pending_navigation());
		REQUIRE(sign_in_slot.written_navigation_count() == 0);
	}

	SECTION("after the browser has closed")
	{
		panel_browser_presence.mark_browser_created();
		panel_browser_presence.mark_browser_closed();
		REQUIRE_FALSE(presenter.present_authorization_page(example_authorization_url));
		REQUIRE_FALSE(sign_in_slot.has_pending_navigation());
		REQUIRE(sign_in_slot.written_navigation_count() == 0);
	}
}

TEST_CASE("the Login Page Presenter writes the sign-in page into the slot when a browser exists", "[login_page_presenter]")
{
	PanelBrowserPresence panel_browser_presence;
	SignInSlot sign_in_slot;
	SignInSlotLoginPagePresenter presenter{panel_browser_presence, sign_in_slot};
	panel_browser_presence.mark_browser_created();

	REQUIRE(presenter.present_authorization_page(example_authorization_url));

	const std::optional<PendingSignInNavigation> taken = sign_in_slot.take_pending_navigation();
	REQUIRE(taken.has_value());
	REQUIRE(taken->kind == SignInNavigationKind::navigate_to_sign_in_page);
	REQUIRE(taken->sign_in_page_url.reveal() == example_authorization_url);
}

TEST_CASE("the Login Page Presenter's dismissal leaves the panel on the application", "[login_page_presenter]")
{
	PanelBrowserPresence panel_browser_presence;
	SignInSlot sign_in_slot;
	SignInSlotLoginPagePresenter presenter{panel_browser_presence, sign_in_slot};
	panel_browser_presence.mark_browser_created();

	SECTION("a dismissal after a presentation, before the tick ran")
	{
		REQUIRE(presenter.present_authorization_page(example_authorization_url));
		presenter.dismiss_authorization_page();

		const std::optional<PendingSignInNavigation> taken = sign_in_slot.take_pending_navigation();
		REQUIRE(taken.has_value());
		REQUIRE(taken->kind == SignInNavigationKind::return_to_application);
		REQUIRE(taken->sign_in_page_url.empty());
	}

	SECTION("a second dismissal leaves the same thing")
	{
		REQUIRE(presenter.present_authorization_page(example_authorization_url));
		presenter.dismiss_authorization_page();
		presenter.dismiss_authorization_page();

		const std::optional<PendingSignInNavigation> taken = sign_in_slot.take_pending_navigation();
		REQUIRE(taken.has_value());
		REQUIRE(taken->kind == SignInNavigationKind::return_to_application);
		REQUIRE_FALSE(sign_in_slot.has_pending_navigation());
	}

	SECTION("a dismissal of a flow that was never presented")
	{
		// The seam's contract allows it: the manager may dismiss a flow it never presented.
		presenter.dismiss_authorization_page();

		const std::optional<PendingSignInNavigation> taken = sign_in_slot.take_pending_navigation();
		REQUIRE(taken.has_value());
		REQUIRE(taken->kind == SignInNavigationKind::return_to_application);
	}
}
