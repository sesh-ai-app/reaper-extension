// Examples for the bridge hand-off (requirements 15.4, 17.8, 22.1, 30.5) and the
// helpers the panel's request and load handlers run (task 43.2).
//
// The hand-off keeps messages from JavaScript and intercepted redirects in one queue in
// arrival order, holds the redirect as a secret, and turns any number of application
// page loads into one flag read. Property 31 (`redirect_interception_property_test.cpp`)
// covers the navigation and resource decisions over generated inputs.
#include <string>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <ui/bridge_hand_off.h>
#include <ui/request_policy.h>

using sesh_ai::auth::secret_string;
using sesh_ai::ui::BridgeHandOff;
using sesh_ai::ui::BridgeHandOffItem;
using sesh_ai::ui::HandedOffMessageFromJavascript;
using sesh_ai::ui::InterceptedSignInRedirect;
using sesh_ai::ui::MainFrameNavigation;
using sesh_ai::ui::ResourceRequestFrame;
using sesh_ai::ui::ResourceRequestFrameReport;
using sesh_ai::ui::is_application_page_load;
using sesh_ai::ui::requesting_page_url_for;
using sesh_ai::ui::screen_main_frame_navigation;

namespace {

	constexpr const char* configured_redirect_uri = "https://sesh-ai.app/auth/callback";
	constexpr const char* redirect_with_code =
		"https://sesh-ai.app/auth/callback?code=authorization-code&state=nonce";
	constexpr const char* login_page_url =
		"https://sesh-ai.auth.us-east-1.amazoncognito.com/login?client_id=client";
	constexpr const char* application_page_url = "file:///Applications/Sesh/ui/index.html";

}

TEST_CASE("bridge hand-off: messages and redirects come out in arrival order", "[ui][bridge_hand_off]")
{
	BridgeHandOff hand_off;

	hand_off.post_message_from_javascript("panel:sign_in", "{}");
	hand_off.post_intercepted_redirect(secret_string{redirect_with_code});
	hand_off.post_message_from_javascript("prompt:submit", "{\"text\":\"hello\"}");

	std::vector<BridgeHandOffItem> items = hand_off.take_all();

	REQUIRE(items.size() == 3);

	const auto* first = std::get_if<HandedOffMessageFromJavascript>(&items[0]);
	REQUIRE(first != nullptr);
	CHECK(first->message_name == "panel:sign_in");
	CHECK(first->serialized_json == "{}");

	const auto* second = std::get_if<InterceptedSignInRedirect>(&items[1]);
	REQUIRE(second != nullptr);
	CHECK(second->redirect_url.reveal() == redirect_with_code);

	const auto* third = std::get_if<HandedOffMessageFromJavascript>(&items[2]);
	REQUIRE(third != nullptr);
	CHECK(third->message_name == "prompt:submit");

	CHECK(hand_off.take_all().empty());
}

TEST_CASE("bridge hand-off: any number of application page loads is read once", "[ui][bridge_hand_off]")
{
	BridgeHandOff hand_off;

	CHECK_FALSE(hand_off.take_application_page_loaded());

	hand_off.note_application_page_loaded();
	hand_off.note_application_page_loaded();

	CHECK(hand_off.take_application_page_loaded());
	CHECK_FALSE(hand_off.take_application_page_loaded());

	// The flag is beside the queue, not in it.
	CHECK(hand_off.take_all().empty());
}

TEST_CASE("bridge hand-off: screening a navigation posts the redirect once and nothing else", "[ui][bridge_hand_off]")
{
	BridgeHandOff hand_off;

	CHECK_FALSE(screen_main_frame_navigation(
		MainFrameNavigation{login_page_url, false}, configured_redirect_uri, hand_off));
	CHECK(hand_off.take_all().empty());

	CHECK(screen_main_frame_navigation(
		MainFrameNavigation{redirect_with_code, true}, configured_redirect_uri, hand_off));

	std::vector<BridgeHandOffItem> items = hand_off.take_all();

	REQUIRE(items.size() == 1);

	const auto* redirect = std::get_if<InterceptedSignInRedirect>(&items[0]);
	REQUIRE(redirect != nullptr);
	CHECK(redirect->redirect_url.reveal() == redirect_with_code);

	// The secret's log form never carries the code.
	CHECK(redirect->redirect_url.describe_for_log().find("authorization-code") == std::string::npos);
}

TEST_CASE("bridge hand-off: only a main-frame file:// load is the application page", "[ui][bridge_hand_off]")
{
	CHECK(is_application_page_load(true, application_page_url));
	CHECK_FALSE(is_application_page_load(false, application_page_url));
	CHECK_FALSE(is_application_page_load(true, login_page_url));
	CHECK_FALSE(is_application_page_load(true, "about:blank"));
	CHECK_FALSE(is_application_page_load(true, ""));
}

TEST_CASE("request policy: the requesting page follows the frame's role in the request", "[ui][request_policy]")
{
	const std::string requested_url = "https://sesh-ai.auth.us-east-1.amazoncognito.com/static/login.js";

	ResourceRequestFrameReport subresource;
	subresource.is_navigation = false;
	subresource.frame = ResourceRequestFrame::subframe;
	subresource.frame_url = login_page_url;
	subresource.parent_frame_url = application_page_url;
	CHECK(requesting_page_url_for(subresource, requested_url) == login_page_url);

	ResourceRequestFrameReport subframe_navigation = subresource;
	subframe_navigation.is_navigation = true;
	CHECK(requesting_page_url_for(subframe_navigation, requested_url) == application_page_url);

	// The panel moves from its application to the login page and back, so a main-frame
	// navigation is judged by its target and not by the page it leaves.
	ResourceRequestFrameReport main_frame_navigation;
	main_frame_navigation.is_navigation = true;
	main_frame_navigation.frame = ResourceRequestFrame::main_frame;
	main_frame_navigation.frame_url = application_page_url;
	CHECK(requesting_page_url_for(main_frame_navigation, login_page_url) == login_page_url);
}
