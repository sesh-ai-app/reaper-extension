// Property 31: Redirect interception — the callback is never loaded.
//
// *For any* navigation URL, the request handler cancels the navigation if and only if
// `parse_redirect_url` reports it matches the configured redirect URI, and every
// cancelled URL is handed to the bridge hand-off exactly once. *For any* resource
// request from any frame, of any resource type, redirected or not, a URL that matches
// the redirect URI is refused, and the refusal hands nothing to the bridge hand-off.
//
// **Validates: Requirements 17.8, 17.9**
//
// ---------------------------------------------------------------------------
// What is driven, and the oracle
//
// The CEF callbacks cannot be compiled here, so the property is checked against what
// they run: `screen_main_frame_navigation` (all of `OnBeforeBrowse` but the CEF types)
// and `requesting_page_url_for` with `decide_resource_request` (all of
// `OnBeforeResourceLoad` but the CEF types), over a real `BridgeHandOff`.
//
// The property names `parse_redirect_url` as the rule, so the decisions are compared
// with it. That alone would be close to circular, since the decisions call it, so the
// URLs are built from components and each one also carries an expected answer worked
// out from the components directly: scheme `https` and host `sesh-ai.app` in any case,
// no port or port 443, and the path `/auth/callback` with at most one trailing slash.
// Both have to agree with the handler.
//
// A main-frame load is judged by its target over every frame report CEF can give,
// because CEF reports the frame as it is before the load commits (the login page on
// the way back to the application) and `is_navigation` cannot be relied on for it. The
// cases are a main-frame load of the entry point (allowed), of any other `file://` URL
// (refused), and of the redirect URI (refused, with nothing handed off). Any other
// `file://` request is judged by its target alone: allowed exactly inside the entry
// point's directory, from any page, because the frame URL lags every navigation. A
// remote request is checked against `evaluate_resource_request` for the page that
// asked, which for a main-frame subresource is the latest main-frame load target the
// browser host recorded, when it has one.
//
// ---------------------------------------------------------------------------
// Where the corpus comes from
//
// Exhaustive over the component sets below, crossed with four spellings of the
// configured redirect URI that 17.8 says are the same URI. Then a deterministically
// seeded sequence of mixed navigations and resource requests, which is where
// "exactly once" and "hands nothing" are checked over a hand-off that is not empty.
// `DeterministicBytes` is the xorshift source the rest of the suite uses
// (`tests/daw/alias_store_test.cpp`). Catch2 in this build has no generator library,
// and a corpus guard asserts both matches and non-matches occur, so neither half of
// the "if and only if" passes vacuously.
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <auth/authorization_request.h>
#include <ui/bridge_hand_off.h>
#include <ui/request_policy.h>

using sesh_ai::auth::parse_redirect_url;
using sesh_ai::ui::BridgeHandOff;
using sesh_ai::ui::BridgeHandOffItem;
using sesh_ai::ui::InterceptedSignInRedirect;
using sesh_ai::ui::MainFrameNavigation;
using sesh_ai::ui::ResourceRequestDescription;
using sesh_ai::ui::ResourceRequestFrame;
using sesh_ai::ui::ResourceRequestFrameReport;
using sesh_ai::ui::ResourceRequestType;
using sesh_ai::ui::ResourceRequestVerdict;
using sesh_ai::ui::UrlSchemeKind;
using sesh_ai::ui::classify_url_scheme;
using sesh_ai::ui::decide_resource_request;
using sesh_ai::ui::evaluate_resource_request;
using sesh_ai::ui::is_application_asset_url;
using sesh_ai::ui::requesting_page_url_for;
using sesh_ai::ui::screen_main_frame_navigation;

namespace {

	// Four spellings of one redirect URI under 17.8's rule.
	constexpr std::array<const char*, 4> configured_redirect_uri_spellings{
		"https://sesh-ai.app/auth/callback",
		"HTTPS://Sesh-AI.app/auth/callback",
		"https://sesh-ai.app:443/auth/callback",
		"https://sesh-ai.app/auth/callback/",
	};

	struct UrlComponent {
		const char* text;
		bool matches;
	};

	constexpr std::array<UrlComponent, 3> schemes{{
		{"https://", true},
		{"HTTPS://", true},
		{"http://", false},
	}};

	constexpr std::array<UrlComponent, 4> hosts{{
		{"sesh-ai.app", true},
		{"SESH-AI.APP", true},
		{"evil.example", false},
		{"sesh-ai.app.evil.example", false},
	}};

	constexpr std::array<UrlComponent, 4> ports{{
		{"", true},
		{":443", true},
		{":8443", false},
		{":80", false},
	}};

	constexpr std::array<UrlComponent, 6> paths{{
		{"/auth/callback", true},
		{"/auth/callback/", true},
		{"/auth/callback//", false},
		{"/auth/callback-elsewhere", false},
		{"/auth", false},
		{"/AUTH/callback", false},
	}};

	// Neither changes whether a URL matches.
	constexpr std::array<const char*, 4> queries{
		"",
		"?code=authorization-code&state=nonce",
		"?error=access_denied&state=nonce",
		"?code=c%26d&state=s&code=again",
	};

	constexpr std::array<const char*, 2> fragments{"", "#fragment"};

	struct GeneratedUrl {
		std::string url;
		bool expected_to_match;
	};

	std::vector<GeneratedUrl> every_generated_url()
	{
		std::vector<GeneratedUrl> corpus;

		for (const UrlComponent& scheme : schemes) {
			for (const UrlComponent& host : hosts) {
				for (const UrlComponent& port : ports) {
					for (const UrlComponent& path : paths) {
						for (const char* query : queries) {
							for (const char* fragment : fragments) {
								GeneratedUrl generated;
								generated.url = std::string{scheme.text} + host.text + port.text
									+ path.text + query + fragment;
								generated.expected_to_match =
									scheme.matches && host.matches && port.matches && path.matches;
								corpus.push_back(std::move(generated));
							}
						}
					}
				}
			}
		}

		return corpus;
	}

	constexpr std::array<ResourceRequestType, 20> every_resource_type{
		ResourceRequestType::main_frame,
		ResourceRequestType::sub_frame,
		ResourceRequestType::stylesheet,
		ResourceRequestType::script,
		ResourceRequestType::image,
		ResourceRequestType::font_resource,
		ResourceRequestType::sub_resource,
		ResourceRequestType::object,
		ResourceRequestType::media,
		ResourceRequestType::worker,
		ResourceRequestType::shared_worker,
		ResourceRequestType::prefetch,
		ResourceRequestType::favicon,
		ResourceRequestType::xhr,
		ResourceRequestType::ping,
		ResourceRequestType::service_worker,
		ResourceRequestType::csp_report,
		ResourceRequestType::plugin_resource,
		ResourceRequestType::navigation_preload_main_frame,
		ResourceRequestType::navigation_preload_sub_frame,
	};

	// The URL the panel's browser was created with.
	constexpr const char* application_entry_point = "file:///Applications/Sesh/ui/index.html";

	// Pages a frame might hold when it asks for something. The empty one is a frame that
	// has committed nothing yet, which CEF reports with no URL.
	constexpr std::array<const char*, 5> frame_pages{
		application_entry_point,
		"https://sesh-ai.auth.us-east-1.amazoncognito.com/login?client_id=client",
		"https://accounts.google.example/signin",
		"about:blank",
		"",
	};

	// `file://` targets: the entry point, other files in its directory, and near misses
	// outside it (a sibling directory, `..` in three spellings, and an unrelated file).
	constexpr std::array<const char*, 10> local_targets{
		application_entry_point,
		"file:///Applications/Sesh/ui/index.html?x=1",
		"file:///Applications/Sesh/ui/other.html",
		"file:///Applications/Sesh/ui/INDEX.html",
		"file:///Applications/Sesh/ui/assets/index.js",
		"file:///Applications/Sesh/ui_other/index.js",
		"file:///Applications/Sesh/ui/../secrets.txt",
		"file:///Applications/Sesh/ui/%2e%2e/secrets.txt",
		"file:///Applications/Sesh/ui/assets/..%2f..%2fsecrets.txt",
		"file:///Users/producer/secrets.txt",
	};

	// `OnBeforeResourceLoad` without the CEF types.
	ResourceRequestVerdict screen_resource_request(
		const ResourceRequestFrameReport& frame_report,
		std::string_view requested_url,
		ResourceRequestType resource_type,
		bool is_redirect,
		std::string_view configured_redirect_uri)
	{
		ResourceRequestDescription description;
		description.requested_url = requested_url;
		description.resource_type = resource_type;
		description.requesting_page_url = requesting_page_url_for(frame_report, resource_type);
		description.frame = frame_report.frame;
		description.is_redirect = is_redirect;

		return decide_resource_request(description, configured_redirect_uri, application_entry_point);
	}

	// Every combination of what CEF can say about the frame of a request, crossed with
	// every latest main-frame load target the browser host may have recorded, none
	// included.
	std::vector<ResourceRequestFrameReport> every_frame_report()
	{
		std::vector<ResourceRequestFrameReport> reports;

		for (const bool is_navigation : {false, true}) {
			for (const ResourceRequestFrame frame : {ResourceRequestFrame::main_frame, ResourceRequestFrame::subframe}) {
				for (const char* frame_page : frame_pages) {
					for (const char* parent_page : frame_pages) {
						for (const char* tracked_target : frame_pages) {
							ResourceRequestFrameReport report;
							report.is_navigation = is_navigation;
							report.frame = frame;
							report.frame_url = frame_page;
							report.parent_frame_url = parent_page;
							report.latest_main_frame_load_target = tracked_target;
							reports.push_back(report);
						}
					}
				}
			}
		}

		return reports;
	}

	std::vector<std::string> revealed_redirects(std::vector<BridgeHandOffItem>& items)
	{
		std::vector<std::string> redirects;

		for (BridgeHandOffItem& item : items) {
			if (const auto* redirect = std::get_if<InterceptedSignInRedirect>(&item)) {
				redirects.push_back(redirect->redirect_url.reveal());
			}
		}

		return redirects;
	}

	class DeterministicBytes {
	public:
		explicit DeterministicBytes(std::uint32_t seed)
			: state_{seed == 0 ? 0x9e3779b9u : seed}
		{
		}

		std::uint32_t next()
		{
			state_ ^= state_ << 13;
			state_ ^= state_ >> 17;
			state_ ^= state_ << 5;

			return state_;
		}

		std::size_t below(std::size_t bound) { return bound == 0 ? 0 : next() % bound; }

		bool coin() { return (next() & 1u) != 0; }

	private:
		std::uint32_t state_;
	};

}

TEST_CASE("Property 31: a navigation is cancelled and handed off once exactly when it matches", "[ui][request_policy][property]")
{
	const std::vector<GeneratedUrl> corpus = every_generated_url();

	// 3 schemes x 4 hosts x 4 ports x 6 paths x 4 queries x 2 fragments.
	REQUIRE(corpus.size() == 2304);

	std::size_t matching_count = 0;
	std::size_t non_matching_count = 0;

	for (const char* configured_redirect_uri : configured_redirect_uri_spellings) {
		for (const GeneratedUrl& generated : corpus) {
			for (const bool is_redirect : {false, true}) {
				CAPTURE(configured_redirect_uri, generated.url, is_redirect);

				const bool rule_matches =
					parse_redirect_url(generated.url, configured_redirect_uri).matches_redirect_uri;
				REQUIRE(rule_matches == generated.expected_to_match);

				BridgeHandOff hand_off;
				const bool cancelled = screen_main_frame_navigation(
					MainFrameNavigation{generated.url, is_redirect},
					configured_redirect_uri,
					hand_off
				);

				REQUIRE(cancelled == rule_matches);

				std::vector<BridgeHandOffItem> items = hand_off.take_all();
				const std::vector<std::string> redirects = revealed_redirects(items);

				REQUIRE(items.size() == redirects.size());

				if (cancelled) {
					REQUIRE(redirects.size() == 1);
					REQUIRE(redirects.front() == generated.url);
					++matching_count;
				} else {
					REQUIRE(redirects.empty());
					++non_matching_count;
				}
			}
		}
	}

	// Corpus guard: both halves of the "if and only if" are exercised. The matching
	// components are 2 schemes, 2 hosts, 2 ports, and 2 paths, crossed with every
	// query, fragment, configured spelling, and redirect flag.
	REQUIRE(matching_count == 4 * 2 * (2 * 2 * 2 * 2) * 4 * 2);
	REQUIRE(non_matching_count > 0);
}

TEST_CASE("Property 31: a resource request for the redirect uri is refused from any frame and of any type", "[ui][request_policy][property]")
{
	const std::vector<GeneratedUrl> corpus = every_generated_url();

	std::size_t refused_matches = 0;

	for (const char* configured_redirect_uri : configured_redirect_uri_spellings) {
		for (const GeneratedUrl& generated : corpus) {
			if (!generated.expected_to_match) {
				continue;
			}

			for (const ResourceRequestType resource_type : every_resource_type) {
				for (const ResourceRequestFrame frame :
					{ResourceRequestFrame::main_frame, ResourceRequestFrame::subframe}) {
					for (const bool is_navigation : {false, true}) {
						for (const char* frame_page : frame_pages) {
							for (const bool is_redirect : {false, true}) {
								CAPTURE(configured_redirect_uri, generated.url, frame_page, is_navigation, is_redirect);

								ResourceRequestFrameReport frame_report;
								frame_report.is_navigation = is_navigation;
								frame_report.frame = frame;
								frame_report.frame_url = frame_page;
								frame_report.parent_frame_url = frame_pages[1];

								const ResourceRequestVerdict verdict = screen_resource_request(
									frame_report,
									generated.url,
									resource_type,
									is_redirect,
									configured_redirect_uri
								);

								REQUIRE_FALSE(verdict.permitted);
								REQUIRE(verdict.refusal_reason.find("authorization-code") == std::string::npos);
								++refused_matches;
							}
						}
					}
				}
			}
		}
	}

	REQUIRE(refused_matches > 0);
}

TEST_CASE("Property 31: over a mixed sequence, only cancelled navigations reach the hand-off, each once", "[ui][request_policy][property]")
{
	const std::vector<GeneratedUrl> corpus = every_generated_url();

	constexpr std::size_t sequence_count = 200;
	constexpr std::size_t events_per_sequence = 40;

	std::size_t total_cancelled = 0;
	std::size_t total_refused_matching_resources = 0;

	for (std::uint32_t seed = 1; seed <= sequence_count; ++seed) {
		DeterministicBytes bytes{seed};
		const char* configured_redirect_uri =
			configured_redirect_uri_spellings[bytes.below(configured_redirect_uri_spellings.size())];

		BridgeHandOff hand_off;
		std::vector<std::string> expected_redirects;

		for (std::size_t event = 0; event < events_per_sequence; ++event) {
			const GeneratedUrl& generated = corpus[bytes.below(corpus.size())];
			CAPTURE(seed, event, configured_redirect_uri, generated.url);

			if (bytes.coin()) {
				// A main-frame navigation. CEF also shows its request to the resource
				// request handler, unless `OnBeforeBrowse` cancelled it; both are run
				// here regardless, because the resource check must hand nothing off even
				// when it does see one.
				const bool is_redirect = bytes.coin();
				const bool cancelled = screen_main_frame_navigation(
					MainFrameNavigation{generated.url, is_redirect},
					configured_redirect_uri,
					hand_off
				);

				REQUIRE(cancelled == generated.expected_to_match);

				if (cancelled) {
					expected_redirects.push_back(generated.url);
					++total_cancelled;
				}

				ResourceRequestFrameReport frame_report;
				frame_report.is_navigation = true;
				frame_report.frame = ResourceRequestFrame::main_frame;
				frame_report.frame_url = frame_pages[bytes.below(frame_pages.size())];

				const ResourceRequestVerdict verdict = screen_resource_request(
					frame_report,
					generated.url,
					ResourceRequestType::main_frame,
					is_redirect,
					configured_redirect_uri
				);

				// Judged by its target whatever page the frame is on: the redirect URI is
				// refused, any other https page is allowed, and plain http is refused.
				const bool expected_permitted = !generated.expected_to_match
					&& classify_url_scheme(generated.url) == UrlSchemeKind::secure_remote;
				REQUIRE(verdict.permitted == expected_permitted);
			} else {
				// A resource request from either frame, of any type.
				ResourceRequestFrameReport frame_report;
				frame_report.is_navigation = bytes.coin();
				frame_report.frame =
					bytes.coin() ? ResourceRequestFrame::main_frame : ResourceRequestFrame::subframe;
				frame_report.frame_url = frame_pages[bytes.below(frame_pages.size())];
				frame_report.parent_frame_url = frame_pages[bytes.below(frame_pages.size())];

				const ResourceRequestVerdict verdict = screen_resource_request(
					frame_report,
					generated.url,
					every_resource_type[bytes.below(every_resource_type.size())],
					bytes.coin(),
					configured_redirect_uri
				);

				if (generated.expected_to_match) {
					REQUIRE_FALSE(verdict.permitted);
					++total_refused_matching_resources;
				}
			}
		}

		std::vector<BridgeHandOffItem> items = hand_off.take_all();
		const std::vector<std::string> redirects = revealed_redirects(items);

		CAPTURE(seed);
		REQUIRE(items.size() == redirects.size());
		REQUIRE(redirects == expected_redirects);
	}

	// Corpus guard: the sequences did cancel navigations and refuse matching resources.
	REQUIRE(total_cancelled > 0);
	REQUIRE(total_refused_matching_resources > 0);
}

// A main-frame load replaces the page in the frame, and CEF reports the frame as it is
// before the load commits, with `is_navigation` not to be relied on. So the target
// decides, whatever the frame report says: the entry point exactly, or an https page
// that is not the redirect URI. The redirect URI is refused here with nothing handed
// off, because `ResourceRequestVerdict` has nowhere to put a URL and this check never
// touches the hand-off; only `OnBeforeBrowse` hands it off.
TEST_CASE("Property 31: a main-frame load is judged by its target, whatever the frame report", "[ui][request_policy][property]")
{
	const std::vector<GeneratedUrl> corpus = every_generated_url();
	const std::vector<ResourceRequestFrameReport> frame_reports = every_frame_report();

	std::size_t entry_point_allowed_from_login_page = 0;
	std::size_t other_local_refused = 0;
	std::size_t redirect_refused = 0;

	for (const ResourceRequestFrameReport& frame_report : frame_reports) {
		for (const bool is_redirect : {false, true}) {
			for (const char* target : local_targets) {
				CAPTURE(frame_report.is_navigation, frame_report.frame_url, frame_report.parent_frame_url, target, is_redirect);

				const ResourceRequestVerdict verdict = screen_resource_request(
					frame_report,
					target,
					ResourceRequestType::main_frame,
					is_redirect,
					configured_redirect_uri_spellings[0]
				);

				const bool is_entry_point = std::string_view{target} == application_entry_point;
				REQUIRE(verdict.permitted == is_entry_point);

				if (is_entry_point && std::string_view{frame_report.frame_url} == frame_pages[1]) {
					++entry_point_allowed_from_login_page;
				}

				if (!is_entry_point) {
					++other_local_refused;
				}
			}
		}
	}

	for (const char* configured_redirect_uri : configured_redirect_uri_spellings) {
		for (const GeneratedUrl& generated : corpus) {
			for (std::size_t report_index = 0; report_index < frame_reports.size(); report_index += 7) {
				const ResourceRequestFrameReport& frame_report = frame_reports[report_index];
				CAPTURE(configured_redirect_uri, generated.url, frame_report.frame_url);

				const ResourceRequestVerdict verdict = screen_resource_request(
					frame_report,
					generated.url,
					ResourceRequestType::main_frame,
					true,
					configured_redirect_uri
				);

				const bool expected_permitted = !generated.expected_to_match
					&& classify_url_scheme(generated.url) == UrlSchemeKind::secure_remote;
				REQUIRE(verdict.permitted == expected_permitted);

				if (generated.expected_to_match) {
					REQUIRE(verdict.refusal_reason.find("authorization-code") == std::string::npos);
					++redirect_refused;
				}
			}
		}
	}

	// Corpus guard: each of the three cases the property names occurred.
	REQUIRE(entry_point_allowed_from_login_page > 0);
	REQUIRE(other_local_refused > 0);
	REQUIRE(redirect_refused > 0);
}

// A `file://` request that is not a main-frame load is judged by its target alone,
// because CEF's frame URL is the committed page and lags every navigation. The paths are
// built from a directory part and a file part, and the expected answer comes from the
// directory part alone: inside the entry point's directory (`/Applications/Sesh/ui/`)
// or not. Every frame report, tracked target, and non-main-frame resource type gives the
// same answer.
TEST_CASE("Property 31: a file:// request is allowed exactly inside the asset directory, from any page", "[ui][request_policy][property]")
{
	struct DirectoryPart {
		const char* text;
		bool inside_asset_directory;
	};

	constexpr std::array<DirectoryPart, 14> directory_parts{{
		{"file:///Applications/Sesh/ui/", true},
		{"file:///Applications/Sesh/ui/assets/", true},
		{"file:///Applications/Sesh/ui/assets/fonts/", true},
		{"file:///Applications/Sesh/ui/a%20b/", true},
		{"file:///Applications/Sesh/ui_other/", false},
		{"file:///Applications/Sesh/uiassets/", false},
		{"file:///Applications/Sesh/", false},
		{"file:///Applications/Sesh/ui/../", false},
		{"file:///Applications/Sesh/ui/assets/../../", false},
		{"file:///Applications/Sesh/ui/%2e%2e/", false},
		{"file:///Applications/Sesh/ui/%2E%2e/", false},
		{"file:///Applications/Sesh/ui/..%2f", false},
		{"file://evil.example/Applications/Sesh/ui/", false},
		{"file:///Users/producer/", false},
	}};

	constexpr std::array<const char*, 4> file_parts{
		"index.html",
		"index-CDG0w4xv.js",
		"index.css?v=1",
		"logo.svg#mark",
	};

	const std::vector<ResourceRequestFrameReport> frame_reports = every_frame_report();

	std::size_t allowed_while_frame_reports_login_or_nothing = 0;
	std::size_t refused_outside = 0;

	for (const DirectoryPart& directory_part : directory_parts) {
		for (const char* file_part : file_parts) {
			const std::string requested_url = std::string{directory_part.text} + file_part;

			for (const ResourceRequestType resource_type : every_resource_type) {
				if (resource_type == ResourceRequestType::main_frame) {
					continue;
				}

				for (std::size_t report_index = 0; report_index < frame_reports.size(); report_index += 3) {
					const ResourceRequestFrameReport& frame_report = frame_reports[report_index];
					CAPTURE(requested_url, frame_report.frame_url, frame_report.latest_main_frame_load_target);

					const ResourceRequestVerdict verdict = screen_resource_request(
						frame_report,
						requested_url,
						resource_type,
						false,
						configured_redirect_uri_spellings[0]
					);

					REQUIRE(verdict.permitted == directory_part.inside_asset_directory);

					const std::string_view frame_url = frame_report.frame_url;

					if (verdict.permitted && (frame_url == frame_pages[1] || frame_url.empty())) {
						++allowed_while_frame_reports_login_or_nothing;
					}

					if (!directory_part.inside_asset_directory) {
						REQUIRE_FALSE(verdict.refusal_reason.empty());
						++refused_outside;
					}
				}
			}
		}
	}

	// Corpus guard: the application's assets were allowed while the frame reported the
	// login page or nothing, and targets outside were refused.
	REQUIRE(allowed_while_frame_reports_login_or_nothing > 0);
	REQUIRE(refused_outside > 0);
}

// Every other request that is not a main-frame load is for a remote URL, and is judged
// by `evaluate_resource_request` for the page that asked: the embedding page for a
// subframe load; for a main-frame subresource, the latest main-frame load target the
// policy allowed when one is recorded, else the frame's own page; and otherwise the
// frame's own page. The redirect URI is refused throughout.
TEST_CASE("Property 31: a request that is not a main-frame load is judged by the page that asked", "[ui][request_policy][property]")
{
	const std::vector<GeneratedUrl> corpus = every_generated_url();
	const std::vector<ResourceRequestFrameReport> frame_reports = every_frame_report();

	std::vector<std::string> requested_urls{std::begin(local_targets), std::end(local_targets)};

	for (std::size_t index = 0; index < corpus.size(); index += 11) {
		requested_urls.push_back(corpus[index].url);
	}

	std::size_t permitted_count = 0;
	std::size_t refused_count = 0;
	std::size_t login_script_allowed_with_no_frame_url = 0;
	std::size_t remote_script_refused_for_application = 0;

	for (const ResourceRequestType resource_type : every_resource_type) {
		if (resource_type == ResourceRequestType::main_frame) {
			continue;
		}

		for (const ResourceRequestFrameReport& frame_report : frame_reports) {
			for (const std::string& requested_url : requested_urls) {
				CAPTURE(frame_report.is_navigation, frame_report.frame_url, frame_report.parent_frame_url, requested_url);

				const ResourceRequestVerdict verdict = screen_resource_request(
					frame_report,
					requested_url,
					resource_type,
					false,
					configured_redirect_uri_spellings[0]
				);

				const bool by_parent = resource_type == ResourceRequestType::sub_frame
					|| (frame_report.is_navigation && frame_report.frame == ResourceRequestFrame::subframe);
				const bool by_tracked_target = !by_parent
					&& frame_report.frame == ResourceRequestFrame::main_frame
					&& !frame_report.latest_main_frame_load_target.empty();
				const std::string_view asking_page = by_parent
					? frame_report.parent_frame_url
					: by_tracked_target ? frame_report.latest_main_frame_load_target : frame_report.frame_url;

				const bool matches =
					parse_redirect_url(requested_url, configured_redirect_uri_spellings[0]).matches_redirect_uri;
				const bool is_local_target = classify_url_scheme(requested_url) == UrlSchemeKind::local_asset;
				const bool expected_permitted = !matches
					&& (is_local_target
						? is_application_asset_url(requested_url, application_entry_point)
						: evaluate_resource_request(asking_page, requested_url).permitted);

				REQUIRE(verdict.permitted == expected_permitted);

				if (verdict.permitted) {
					++permitted_count;
				} else {
					++refused_count;
				}

				// The two remote cases the macOS run turned on: the login page's script
				// while the frame reports no url, and a remote script while the tracked
				// load is the application's page.
				const bool is_remote_script = resource_type == ResourceRequestType::script
					&& classify_url_scheme(requested_url) == UrlSchemeKind::secure_remote && !matches;

				if (is_remote_script && frame_report.frame == ResourceRequestFrame::main_frame && !by_parent) {
					const std::string_view tracked = frame_report.latest_main_frame_load_target;

					if (frame_report.frame_url.empty() && tracked == frame_pages[1]) {
						REQUIRE(verdict.permitted);
						++login_script_allowed_with_no_frame_url;
					}

					if (tracked == application_entry_point) {
						REQUIRE_FALSE(verdict.permitted);
						++remote_script_refused_for_application;
					}
				}
			}
		}
	}

	REQUIRE(permitted_count > 0);
	REQUIRE(refused_count > 0);
	REQUIRE(login_script_allowed_with_no_frame_url > 0);
	REQUIRE(remote_script_refused_for_application > 0);
}
