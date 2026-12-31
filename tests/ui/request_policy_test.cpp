// Examples for the panel browser's request policy (requirements 17.8, 17.9).
//
// The navigation decision cancels the sign-in redirect and hands its full URL off; the
// resource decision refuses the redirect URI from any frame and hands nothing off. A
// main-frame load is judged by its target, and every other request by the page that
// asked for it, except that a file:// target is judged by whether it is inside the
// application's asset directory, and a main-frame subresource's page is the latest
// main-frame load the policy allowed. Property 31 (task 43.3) covers the same ground
// over generated inputs.
#include <mutex>
#include <string>
#include <utility>
#include <catch2/catch_test_macros.hpp>
#include <ui/request_policy.h>
using sesh_ai::ui::MainFrameLoadTargets;
using sesh_ai::ui::MainFrameNavigation;
using sesh_ai::ui::NavigationDecision;
using sesh_ai::ui::RequestRefusalLogLimiter;
using sesh_ai::ui::ResourceRequestDescription;
using sesh_ai::ui::ResourceRequestFrame;
using sesh_ai::ui::ResourceRequestFrameReport;
using sesh_ai::ui::ResourceRequestType;
using sesh_ai::ui::ResourceRequestVerdict;
using sesh_ai::ui::decide_main_frame_navigation;
using sesh_ai::ui::decide_resource_request;
using sesh_ai::ui::describe;
using sesh_ai::ui::is_application_asset_url;
using sesh_ai::ui::requesting_page_url_for;
namespace {
	constexpr const char* configured_redirect_uri = "https://sesh-ai.app/auth/callback";
	constexpr const char* redirect_with_code =
		"https://sesh-ai.app/auth/callback?code=authorization-code&state=nonce";
	constexpr const char* login_page_url =
		"https://sesh-ai.auth.us-east-1.amazoncognito.com/login?client_id=client";
	constexpr const char* application_page_url = "file:///Applications/Sesh/ui/index.html";
	// The shape of what the macOS run reported: the installed entry point, its assets, and
	// the dev pool's managed login page.
	constexpr const char* installed_entry_point =
		"file:///Users/producer/Library/Application%20Support/REAPER/UserPlugins/sesh_ai_ui/index.html";
	constexpr const char* installed_script =
		"file:///Users/producer/Library/Application%20Support/REAPER/UserPlugins/sesh_ai_ui/assets/index-CDG0w4xv.js";
	constexpr const char* installed_stylesheet =
		"file:///Users/producer/Library/Application%20Support/REAPER/UserPlugins/sesh_ai_ui/assets/index-B1x2y3z4.css";
	constexpr const char* installed_image =
		"file:///Users/producer/Library/Application%20Support/REAPER/UserPlugins/sesh_ai_ui/sesh-ai-waveform.svg";
	constexpr const char* cognito_login_page_url =
		"https://sesh-ai-dev-auth.auth.us-east-2.amazoncognito.com/login?client_id=client&response_type=code";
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
		const ResourceRequestVerdict verdict = decide_resource_request(request, configured_redirect_uri, application_page_url);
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
		configured_redirect_uri,
		application_page_url);
	CHECK(login_script.permitted);
	CHECK(login_script.refusal_reason.empty());
	const ResourceRequestVerdict application_bundle = decide_resource_request(
		ResourceRequestDescription{
			application_page_url,
			"file:///Applications/Sesh/ui/assets/index.js",
			ResourceRequestFrame::main_frame,
			ResourceRequestType::script,
			false},
		configured_redirect_uri,
		application_page_url);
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
		configured_redirect_uri,
		application_page_url);
	CHECK_FALSE(application_reaching_network.permitted);
	CHECK_FALSE(application_reaching_network.refusal_reason.empty());
	const ResourceRequestVerdict login_page_reading_disk = decide_resource_request(
		ResourceRequestDescription{
			login_page_url,
			"file:///Users/producer/secrets.txt",
			ResourceRequestFrame::subframe,
			ResourceRequestType::image,
			false},
		configured_redirect_uri,
		application_page_url);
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
		"",
		application_page_url);
	// Not refused as the redirect URI; the ordinary policy permits remote-to-remote.
	CHECK(resource.permitted);
}
TEST_CASE("request policy: a main-frame load of the entry point is allowed while the frame is still on the login page", "[ui][request_policy]")
{
	// What CEF reported on macOS when the panel returned to the application: resource
	// type main frame, `is_navigation` false, and the frame still on the login page.
	ResourceRequestFrameReport frame_report;
	frame_report.is_navigation = false;
	frame_report.frame = ResourceRequestFrame::main_frame;
	frame_report.frame_url = login_page_url;
	ResourceRequestDescription request;
	request.requested_url = application_page_url;
	request.resource_type = ResourceRequestType::main_frame;
	request.requesting_page_url = requesting_page_url_for(frame_report, request.resource_type);
	request.frame = ResourceRequestFrame::main_frame;
	CHECK(request.requesting_page_url == login_page_url);
	const ResourceRequestVerdict verdict =
		decide_resource_request(request, configured_redirect_uri, application_page_url);
	CHECK(verdict.permitted);
	CHECK(verdict.refusal_reason.empty());
	// The same with `is_navigation` true, and from a frame with no url at all.
	frame_report.is_navigation = true;
	frame_report.frame_url = "";
	request.requesting_page_url = requesting_page_url_for(frame_report, request.resource_type);
	CHECK(decide_resource_request(request, configured_redirect_uri, application_page_url).permitted);
}
TEST_CASE("request policy: a main-frame load of any other file:// url is refused", "[ui][request_policy]")
{
	for (const char* url : {
			"file:///Applications/Sesh/ui/other.html",
			"file:///Applications/Sesh/ui/index.html?x=1",
			"file:///Applications/Sesh/ui/index.html#fragment",
			"file:///Applications/Sesh/ui/INDEX.html",
			"file:///Users/producer/secrets.txt",
		}) {
		CAPTURE(url);
		ResourceRequestDescription request;
		request.requesting_page_url = login_page_url;
		request.requested_url = url;
		request.resource_type = ResourceRequestType::main_frame;
		const ResourceRequestVerdict verdict =
			decide_resource_request(request, configured_redirect_uri, application_page_url);
		CHECK_FALSE(verdict.permitted);
		CHECK_FALSE(verdict.refusal_reason.empty());
	}
	// With no entry point recorded, even the application's own url is refused.
	ResourceRequestDescription request;
	request.requesting_page_url = login_page_url;
	request.requested_url = application_page_url;
	request.resource_type = ResourceRequestType::main_frame;
	CHECK_FALSE(decide_resource_request(request, configured_redirect_uri, "").permitted);
}
TEST_CASE("request policy: a main-frame load of a remote page is judged by its target", "[ui][request_policy]")
{
	ResourceRequestDescription request;
	request.requesting_page_url = application_page_url;
	request.resource_type = ResourceRequestType::main_frame;
	request.requested_url = login_page_url;
	CHECK(decide_resource_request(request, configured_redirect_uri, application_page_url).permitted);
	request.requested_url = "http://sesh-ai.auth.us-east-1.amazoncognito.com/login";
	CHECK_FALSE(decide_resource_request(request, configured_redirect_uri, application_page_url).permitted);
	request.requested_url = "data:text/html,hello";
	CHECK_FALSE(decide_resource_request(request, configured_redirect_uri, application_page_url).permitted);
}
TEST_CASE("request policy: a main-frame load of the redirect uri is refused and hands nothing off", "[ui][request_policy]")
{
	for (const char* frame_url : {login_page_url, application_page_url, ""}) {
		CAPTURE(frame_url);
		ResourceRequestDescription request;
		request.requesting_page_url = frame_url;
		request.requested_url = redirect_with_code;
		request.resource_type = ResourceRequestType::main_frame;
		request.is_redirect = true;
		// `ResourceRequestVerdict` has no field for a URL, so a refusal hands nothing off.
		const ResourceRequestVerdict verdict =
			decide_resource_request(request, configured_redirect_uri, application_page_url);
		CHECK_FALSE(verdict.permitted);
		CHECK(verdict.refusal_reason.find("authorization-code") == std::string::npos);
	}
}
TEST_CASE("request policy: the application's own assets load while the frame still reports the login page or no url", "[ui][request_policy]")
{
	// What CEF reported on macOS after sign-in: the application's script, asked for by a
	// main frame whose url was still the Cognito page it was replacing.
	for (const char* frame_url : {cognito_login_page_url, ""}) {
		for (const char* tracked_target : {installed_entry_point, cognito_login_page_url, ""}) {
			for (const auto& [asset_url, resource_type] : {
					std::pair{installed_script, ResourceRequestType::script},
					std::pair{installed_stylesheet, ResourceRequestType::stylesheet},
					std::pair{installed_image, ResourceRequestType::image},
				}) {
				CAPTURE(frame_url, tracked_target, asset_url);
				ResourceRequestFrameReport frame_report;
				frame_report.frame = ResourceRequestFrame::main_frame;
				frame_report.frame_url = frame_url;
				frame_report.latest_main_frame_load_target = tracked_target;
				ResourceRequestDescription request;
				request.requested_url = asset_url;
				request.resource_type = resource_type;
				request.requesting_page_url = requesting_page_url_for(frame_report, resource_type);
				const ResourceRequestVerdict verdict =
					decide_resource_request(request, configured_redirect_uri, installed_entry_point);
				CHECK(verdict.permitted);
				CHECK(verdict.refusal_reason.empty());
			}
		}
	}
}
TEST_CASE("request policy: a file:// target outside the asset directory is refused from any page", "[ui][request_policy]")
{
	for (const char* requested_url : {
			"file:///Users/producer/Library/Application%20Support/REAPER/UserPlugins/sesh_ai_ui_other/index.js",
			"file:///Users/producer/Library/Application%20Support/REAPER/UserPlugins/sesh_ai_uiassets/index.js",
			"file:///Users/producer/Library/Application%20Support/REAPER/UserPlugins/reaper-extension.ini",
			"file:///Users/producer/Library/Application%20Support/REAPER/UserPlugins/sesh_ai_ui/",
			"file:///Users/producer/Library/Application%20Support/REAPER/UserPlugins/sesh_ai_ui/../secrets.txt",
			"file:///Users/producer/Library/Application%20Support/REAPER/UserPlugins/sesh_ai_ui/assets/../../secrets.txt",
			"file:///Users/producer/Library/Application%20Support/REAPER/UserPlugins/sesh_ai_ui/%2e%2e/secrets.txt",
			"file:///Users/producer/Library/Application%20Support/REAPER/UserPlugins/sesh_ai_ui/%2E%2E/secrets.txt",
			"file:///Users/producer/Library/Application%20Support/REAPER/UserPlugins/sesh_ai_ui/..%2fsecrets.txt",
			"file:///Users/producer/Library/Application%20Support/REAPER/UserPlugins/sesh_ai_ui/..%5csecrets.txt",
			"file:///Users/producer/Library/Application%20Support/REAPER/UserPlugins/sesh_ai_ui/%zz.js",
			"file:///Users/producer/Library/Application%20Support/REAPER/UserPlugins/sesh_ai_ui/a%00.js",
			"file://evil.example/Users/producer/Library/Application%20Support/REAPER/UserPlugins/sesh_ai_ui/index.js",
			"file:///Users/producer/.ssh/id_ed25519",
			"file:///etc/passwd",
		}) {
		for (const char* page_url : {installed_entry_point, cognito_login_page_url, ""}) {
			for (const ResourceRequestType resource_type : {
					ResourceRequestType::script,
					ResourceRequestType::image,
					ResourceRequestType::xhr,
					ResourceRequestType::sub_frame,
				}) {
				CAPTURE(requested_url, page_url, describe(resource_type));
				ResourceRequestDescription request;
				request.requesting_page_url = page_url;
				request.requested_url = requested_url;
				request.resource_type = resource_type;
				const ResourceRequestVerdict verdict =
					decide_resource_request(request, configured_redirect_uri, installed_entry_point);
				CHECK_FALSE(verdict.permitted);
				CHECK_FALSE(verdict.refusal_reason.empty());
			}
		}
	}
}
TEST_CASE("request policy: the asset directory is matched on the decoded path", "[ui][request_policy]")
{
	// The entry point carries `%20` for the space in "Application Support"; Chromium may
	// spell other characters differently, and both sides are decoded the same way.
	CHECK(is_application_asset_url(installed_script, installed_entry_point));
	CHECK(is_application_asset_url(
		"file:///Users/producer/Library/Application%20Support/REAPER/UserPlugins/sesh_ai_ui/assets/index.js?v=1",
		installed_entry_point));
	CHECK(is_application_asset_url(
		"file:///Users/producer/Library/Application%20Support/REAPER/UserPlugins/sesh%5Fai%5Fui/assets/index.js",
		installed_entry_point));
	CHECK(is_application_asset_url(
		"file:///Users/producer/Library/Application%20Support/REAPER/UserPlugins/sesh_ai_ui/assets/my..take.png",
		installed_entry_point));
	// Encoded once is a file name, not a parent segment.
	CHECK(is_application_asset_url(
		"file:///Users/producer/Library/Application%20Support/REAPER/UserPlugins/sesh_ai_ui/%252e%252e/index.js",
		installed_entry_point));
	// No entry point, or one at a filesystem root, makes no directory an asset directory.
	CHECK_FALSE(is_application_asset_url(installed_script, ""));
	CHECK_FALSE(is_application_asset_url("file:///etc/passwd", "file:///index.html"));
	CHECK_FALSE(is_application_asset_url("file:///C:/Windows/win.ini", "file:///C:/index.html"));
	CHECK(is_application_asset_url(
		"file:///C:/Users/producer/AppData/Roaming/REAPER/UserPlugins/sesh_ai_ui/assets/index.js",
		"file:///C:/Users/producer/AppData/Roaming/REAPER/UserPlugins/sesh_ai_ui/index.html"));
	CHECK_FALSE(is_application_asset_url(
		"file:///C:/Users/producer/AppData/Roaming/REAPER/UserPlugins/sesh_ai_ui\\..\\secrets.txt",
		"file:///C:/Users/producer/AppData/Roaming/REAPER/UserPlugins/sesh_ai_ui/index.html"));
}
TEST_CASE("request policy: a main-frame subresource is judged by the page the frame is loading", "[ui][request_policy]")
{
	constexpr const char* cloudfront_script = "https://d8mvw3yuxp9od.cloudfront.net/js/amplify-auth.js";
	ResourceRequestFrameReport frame_report;
	frame_report.frame = ResourceRequestFrame::main_frame;
	// The login page's script before the login page has committed: the frame reports no
	// url, and the tracked main-frame load is the Cognito page.
	frame_report.frame_url = "";
	frame_report.latest_main_frame_load_target = cognito_login_page_url;
	ResourceRequestDescription request;
	request.requested_url = cloudfront_script;
	request.resource_type = ResourceRequestType::script;
	request.requesting_page_url = requesting_page_url_for(frame_report, request.resource_type);
	CHECK(request.requesting_page_url == cognito_login_page_url);
	CHECK(decide_resource_request(request, configured_redirect_uri, installed_entry_point).permitted);
	// The same with the frame still on the application, the page being left.
	frame_report.frame_url = installed_entry_point;
	request.requesting_page_url = requesting_page_url_for(frame_report, request.resource_type);
	CHECK(decide_resource_request(request, configured_redirect_uri, installed_entry_point).permitted);
	// A remote script while the tracked load is the application is refused, whatever
	// the frame reports.
	frame_report.latest_main_frame_load_target = installed_entry_point;
	for (const char* frame_url : {cognito_login_page_url, installed_entry_point, ""}) {
		CAPTURE(frame_url);
		frame_report.frame_url = frame_url;
		request.requesting_page_url = requesting_page_url_for(frame_report, request.resource_type);
		CHECK(request.requesting_page_url == installed_entry_point);
		const ResourceRequestVerdict verdict =
			decide_resource_request(request, configured_redirect_uri, installed_entry_point);
		CHECK_FALSE(verdict.permitted);
		CHECK_FALSE(verdict.refusal_reason.empty());
	}
	// With nothing tracked, the frame's url is used, and no url refuses, as before.
	frame_report.latest_main_frame_load_target = "";
	frame_report.frame_url = "";
	request.requesting_page_url = requesting_page_url_for(frame_report, request.resource_type);
	CHECK_FALSE(decide_resource_request(request, configured_redirect_uri, installed_entry_point).permitted);
	// A subframe's subresource is judged by the subframe's own page, not the main frame's.
	frame_report.frame = ResourceRequestFrame::subframe;
	frame_report.frame_url = "https://accounts.google.example/signin";
	frame_report.latest_main_frame_load_target = installed_entry_point;
	CHECK(requesting_page_url_for(frame_report, ResourceRequestType::script) == "https://accounts.google.example/signin");
}
TEST_CASE("request policy: main-frame load targets are kept per browser", "[ui][request_policy]")
{
	std::mutex mutex;
	MainFrameLoadTargets targets{mutex};
	CHECK(targets.latest(1).empty());
	targets.record(1, cognito_login_page_url);
	targets.record(2, installed_entry_point);
	CHECK(targets.latest(1).reveal() == cognito_login_page_url);
	CHECK(targets.latest(2).reveal() == installed_entry_point);
	targets.record(1, installed_entry_point);
	CHECK(targets.latest(1).reveal() == installed_entry_point);
	targets.forget(1);
	CHECK(targets.latest(1).empty());
	CHECK(targets.latest(2).reveal() == installed_entry_point);
}
TEST_CASE("request policy: a subframe load is judged by the page that embeds it", "[ui][request_policy]")
{
	ResourceRequestFrameReport frame_report;
	frame_report.is_navigation = false;
	frame_report.frame = ResourceRequestFrame::subframe;
	frame_report.frame_url = "about:blank";
	frame_report.parent_frame_url = login_page_url;
	CHECK(requesting_page_url_for(frame_report, ResourceRequestType::sub_frame) == login_page_url);
	CHECK(requesting_page_url_for(frame_report, ResourceRequestType::image) == "about:blank");
	frame_report.is_navigation = true;
	CHECK(requesting_page_url_for(frame_report, ResourceRequestType::image) == login_page_url);
}
TEST_CASE("request policy: the refusal log limiter lets one line through per reason and host", "[ui][request_policy]")
{
	RequestRefusalLogLimiter limiter;
	CHECK(limiter.first_refusal("reason a", "https://d111111abcdef8.cloudfront.net"));
	CHECK_FALSE(limiter.first_refusal("reason a", "https://d111111abcdef8.cloudfront.net"));
	CHECK(limiter.first_refusal("reason a", "https://other.example"));
	CHECK(limiter.first_refusal("reason b", "https://d111111abcdef8.cloudfront.net"));
	CHECK_FALSE(limiter.first_refusal("reason b", "https://d111111abcdef8.cloudfront.net"));
}
