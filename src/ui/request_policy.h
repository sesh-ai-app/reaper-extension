// The request policy for the panel's browser (requirements 17.8, 17.9; design "UI Host",
// decision D2).
//
// Two decisions, made over plain URLs and request descriptions so the suite can reach
// them without CEF. The `CefRequestHandler` installed on the panel's browser (task 43.2)
// translates CEF's arguments into these descriptions and does what the decision says.
//
// ---------------------------------------------------------------------------
// Navigation: cancel the sign-in redirect and hand it off
//
// Cognito ends a sign-in by sending the panel's browser to the configured redirect URI
// with the authorization code in the query string, usually through a 302 (`is_redirect`).
// Nothing serves that URI, and loading it would send the code to its host. So a
// main-frame navigation that `parse_redirect_url` reports as matching is cancelled before
// it is requested, and its full URL is handed to the bridge hand-off for the Token
// Manager. The match rule is the Token Manager's own, so the handler and
// `complete_sign_in` cannot disagree about which URL ends the flow. Every other
// navigation proceeds, and hands off nothing.
//
// A subframe's navigation is not a case here. It reaches the redirect URI only as a
// resource request of the subframe type, which the second decision refuses.
//
// ---------------------------------------------------------------------------
// Resource requests: the backstop, which hands off nothing
//
// Any resource request, from any frame and of any resource type, redirected or not, is
// refused when it matches the redirect URI or when `evaluate_resource_request` refuses
// it. The verdict has nowhere to put a URL, so this decision cannot hand anything off:
// a navigation that both callbacks see is handed off once, by the navigation decision.
// The refusal reasons are fixed text and never carry the URL, because the URL carries
// the authorization code and is never logged.
#include <optional>
#include <string>
#include <string_view>
#include <auth/authorization_request.h>
#include <ui/ui_host.h>
namespace sesh_ai::ui {
	// ---------------------------------------------------------------------------
	// Navigation
	// ---------------------------------------------------------------------------
	// A navigation of the main frame, as `OnBeforeBrowse` reports it.
	struct MainFrameNavigation {
		std::string_view target_url;
		// True for a server redirect (Cognito's 302 to the redirect URI). It does not
		// change the decision; it is here so the decision is visibly the same either way.
		bool is_redirect = false;
	};
	struct NavigationDecision {
		bool cancel = false;
		// The full URL to post to the bridge hand-off, present exactly when `cancel` is.
		std::optional<std::string> redirect_hand_off;
	};
	inline NavigationDecision decide_main_frame_navigation(
		const MainFrameNavigation& navigation,
		std::string_view configured_redirect_uri)
	{
		NavigationDecision decision;
		if (!auth::parse_redirect_url(navigation.target_url, configured_redirect_uri).matches_redirect_uri) {
			return decision;
		}
		decision.cancel = true;
		decision.redirect_hand_off = std::string{navigation.target_url};
		return decision;
	}
	// ---------------------------------------------------------------------------
	// Resource requests
	// ---------------------------------------------------------------------------
	enum class ResourceRequestFrame {
		main_frame,
		subframe,
	};
	// CEF's resource types (`cef_resource_type_t`), one for one. None of them changes the
	// decision; they are named so a test can say so for every one.
	enum class ResourceRequestType {
		main_frame,
		sub_frame,
		stylesheet,
		script,
		image,
		font_resource,
		sub_resource,
		object,
		media,
		worker,
		shared_worker,
		prefetch,
		favicon,
		xhr,
		ping,
		service_worker,
		csp_report,
		plugin_resource,
		navigation_preload_main_frame,
		navigation_preload_sub_frame,
	};
	// A resource request, as `GetResourceRequestHandler` reports it.
	struct ResourceRequestDescription {
		// The URL of the page in the requesting frame, which `evaluate_resource_request`
		// needs to tell the application page from the login page.
		std::string_view requesting_page_url;
		std::string_view requested_url;
		ResourceRequestFrame frame = ResourceRequestFrame::main_frame;
		ResourceRequestType resource_type = ResourceRequestType::sub_resource;
		bool is_redirect = false;
	};
	inline ResourceRequestVerdict decide_resource_request(
		const ResourceRequestDescription& request,
		std::string_view configured_redirect_uri)
	{
		if (auth::parse_redirect_url(request.requested_url, configured_redirect_uri).matches_redirect_uri) {
			ResourceRequestVerdict verdict;
			verdict.refusal_reason = "no frame loads the sign-in redirect uri";
			return verdict;
		}
		return evaluate_resource_request(request.requesting_page_url, request.requested_url);
	}
}
