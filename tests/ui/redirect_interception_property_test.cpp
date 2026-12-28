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
using sesh_ai::ui::decide_resource_request;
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

	// Pages a frame might hold when it asks for something.
	constexpr std::array<const char*, 4> frame_pages{
		"file:///Applications/Sesh/ui/index.html",
		"https://sesh-ai.auth.us-east-1.amazoncognito.com/login?client_id=client",
		"https://accounts.google.example/signin",
		"about:blank",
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
		description.requesting_page_url = requesting_page_url_for(frame_report, requested_url);
		description.frame = frame_report.frame;
		description.resource_type = resource_type;
		description.is_redirect = is_redirect;

		return decide_resource_request(description, configured_redirect_uri);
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

				if (generated.expected_to_match) {
					REQUIRE_FALSE(verdict.permitted);
				}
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
