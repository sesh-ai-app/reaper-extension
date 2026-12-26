// Examples for the panel browser's request policy (requirements 17.8, 17.9).
//
// The navigation decision cancels the sign-in redirect and hands its full URL off; the
// resource decision refuses the redirect URI from any frame and hands nothing off.
// Property 31 (task 43.3) covers the same ground over generated inputs.
#include <string>
#include <catch2/catch_test_macros.hpp>
#include <ui/request_policy.h>
using sesh_ai::ui::MainFrameNavigation;
using sesh_ai::ui::NavigationDecision;
using sesh_ai::ui::ResourceRequestDescription;
using sesh_ai::ui::ResourceRequestFrame;
using sesh_ai::ui::ResourceRequestType;
using sesh_ai::ui::ResourceRequestVerdict;
using sesh_ai::ui::decide_main_frame_navigation;
using sesh_ai::ui::decide_resource_request;
namespace {
	constexpr const char* configured_redirect_uri = "https://sesh-ai.app/auth/callback";
	constexpr const char* redirect_with_code =
		"https://sesh-ai.app/auth/callback?code=authorization-code&state=nonce";
	constexpr const char* login_page_url =
		"https://sesh-ai.auth.us-east-1.amazoncognito.com/login?client_id=client";
	constexpr const char* application_page_url = "file:///Applications/Sesh/ui/index.html";
}
TEST_CASE("request policy: a main-frame navigation to the redirect uri is cancelled and handed off", "[ui][request_policy]")
{
	const NavigationDecision direct =
		decide_main_frame_navigation(MainFrameNavigation{redirect_with_code, false}, configured_redirect_uri);
	CHECK(direct.cancel);
	REQUIRE(direct.redirect_hand_off.has_value());
	CHECK(*direct.redirect_hand_off == redirect_with_code);
	const NavigationDecision through_server_redirect =
		decide_main_frame_navigation(MainFrameNavigation{redirect_with_code, true}, configured_redirect_uri);
	CHECK(through_server_redirect.cancel);
	REQUIRE(through_server_redirect.redirect_hand_off.has_value());
	CHECK(*through_server_redirect.redirect_hand_off == redirect_with_code);
}
TEST_CASE("request policy: mixed case and an explicit default port still match", "[ui][request_policy]")
{
	// CEF reports canonical URLs, and the configured redirect URI is whatever was typed.
	const std::string canonical_url = redirect_with_code;
	const NavigationDecision against_mixed_case = decide_main_frame_navigation(
		MainFrameNavigation{canonical_url, true},
		"HTTPS://Sesh-AI.app/auth/callback");
	CHECK(against_mixed_case.cancel);
	CHECK(against_mixed_case.redirect_hand_off == canonical_url);
	const NavigationDecision against_default_port = decide_main_frame_navigation(
		MainFrameNavigation{canonical_url, true},
		"https://sesh-ai.app:443/auth/callback");
	CHECK(against_default_port.cancel);
	CHECK(against_default_port.redirect_hand_off == canonical_url);
	const std::string with_port_and_case = "https://SESH-AI.app:443/auth/callback?code=c&state=s";
	const NavigationDecision url_with_port_and_case =
		decide_main_frame_navigation(MainFrameNavigation{with_port_and_case, false}, configured_redirect_uri);
	CHECK(url_with_port_and_case.cancel);
	CHECK(url_with_port_and_case.redirect_hand_off == with_port_and_case);
}
TEST_CASE("request policy: other navigations proceed and hand off nothing", "[ui][request_policy]")
{
	for (const char* url : {
			login_page_url,
			application_page_url,
			"https://sesh-ai.app/auth/callback-elsewhere?code=c",
			"https://sesh-ai.app/auth/callback//?code=c",
			"https://sesh-ai.app:8443/auth/callback?code=c",
			"http://sesh-ai.app/auth/callback?code=c",
			"https://evil.example/auth/callback?code=c",
		}) {
		CAPTURE(url);
		const NavigationDecision decision =
			decide_main_frame_navigation(MainFrameNavigation{url, true}, configured_redirect_uri);
		CHECK_FALSE(decision.cancel);
		CHECK_FALSE(decision.redirect_hand_off.has_value());
	}
}
TEST_CASE("request policy: a subframe or prefetch request for the redirect uri is refused", "[ui][request_policy]")
{
	// `ResourceRequestVerdict` has no field that could carry a URL, so a refusal here
	// hands nothing to the bridge; what is checked is that it refuses, and that its
	// reason does not repeat the code-bearing URL.
	const ResourceRequestDescription subframe{
		login_page_url, redirect_with_code, ResourceRequestFrame::subframe, ResourceRequestType::sub_frame, false};
	const ResourceRequestDescription prefetch{
		login_page_url, redirect_with_code, ResourceRequestFrame::main_frame, ResourceRequestType::prefetch, false};
	const ResourceRequestDescription redirected_preload{
		login_page_url,
		redirect_with_code,
		ResourceRequestFrame::main_frame,
		ResourceRequestType::navigation_preload_main_frame,
		true};
	for (const ResourceRequestDescription& request : {subframe, prefetch, redirected_preload}) {
		const ResourceRequestVerdict verdict = decide_resource_request(request, configured_redirect_uri);
		CHECK_FALSE(verdict.permitted);
		CHECK_FALSE(verdict.refusal_reason.empty());
		CHECK(verdict.refusal_reason.find("authorization-code") == std::string::npos);
		CHECK(verdict.refusal_reason.find("sesh-ai.app") == std::string::npos);
	}
}
TEST_CASE("request policy: an otherwise-allowed resource is permitted", "[ui][request_policy]")
{
	const ResourceRequestVerdict login_script = decide_resource_request(
		ResourceRequestDescription{
			login_page_url,
			"https://sesh-ai.auth.us-east-1.amazoncognito.com/static/login.js",
			ResourceRequestFrame::main_frame,
			ResourceRequestType::script,
			false},
		configured_redirect_uri);
	CHECK(login_script.permitted);
	CHECK(login_script.refusal_reason.empty());
	const ResourceRequestVerdict application_bundle = decide_resource_request(
		ResourceRequestDescription{
			application_page_url,
			"file:///Applications/Sesh/ui/assets/index.js",
			ResourceRequestFrame::main_frame,
			ResourceRequestType::script,
			false},
		configured_redirect_uri);
	CHECK(application_bundle.permitted);
}
TEST_CASE("request policy: a resource evaluate_resource_request refuses stays refused", "[ui][request_policy]")
{
	const ResourceRequestVerdict application_reaching_network = decide_resource_request(
		ResourceRequestDescription{
			application_page_url,
			"https://example.com/collect",
			ResourceRequestFrame::main_frame,
			ResourceRequestType::xhr,
			false},
		configured_redirect_uri);
	CHECK_FALSE(application_reaching_network.permitted);
	CHECK_FALSE(application_reaching_network.refusal_reason.empty());
	const ResourceRequestVerdict login_page_reading_disk = decide_resource_request(
		ResourceRequestDescription{
			login_page_url,
			"file:///Users/producer/secrets.txt",
			ResourceRequestFrame::subframe,
			ResourceRequestType::image,
			false},
		configured_redirect_uri);
	CHECK_FALSE(login_page_reading_disk.permitted);
}
TEST_CASE("request policy: an empty configured redirect uri never matches", "[ui][request_policy]")
{
	const NavigationDecision navigation =
		decide_main_frame_navigation(MainFrameNavigation{redirect_with_code, true}, "");
	CHECK_FALSE(navigation.cancel);
	CHECK_FALSE(navigation.redirect_hand_off.has_value());
	const ResourceRequestVerdict resource = decide_resource_request(
		ResourceRequestDescription{
			login_page_url, redirect_with_code, ResourceRequestFrame::subframe, ResourceRequestType::sub_frame, false},
		"");
	// Not refused as the redirect URI; the ordinary policy permits remote-to-remote.
	CHECK(resource.permitted);
}
