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
// refused when it matches the redirect URI. The verdict has nowhere to put a URL, so
// this decision cannot hand anything off: a navigation that both callbacks see is
// handed off once, by the navigation decision. The refusal reasons are fixed text and
// never carry the URL, because the URL carries the authorization code and is never
// logged.
//
// Every other request is judged by one of three rules, chosen by its resource type and
// target:
//
//   - A main-frame load (resource type main frame) is judged by its target, because it
//     replaces the page in the frame rather than being asked for by it. It is allowed
//     when the target is exactly the application's entry point, or an https page (the
//     managed login page; `UiHost` only ever navigates to an absolute https URL or the
//     entry point). Any other `file://` target, a plaintext target, and a target with no
//     recognised scheme are refused.
//   - Any other request for a `file://` URL is judged by its target alone
//     (`is_application_asset_url`): allowed when it is inside the application's asset
//     directory, the directory of the entry point, and refused everywhere else on disk,
//     whatever page CEF says asked for it. The bundle there is the public MIT
//     application with no secrets in it, so a remote page that reads it learns nothing
//     it could not download; what must never happen is a page reading an arbitrary
//     local file, and that is still refused.
//   - Every other request, which is for a remote URL, is judged by the page that asked
//     for it, with `evaluate_resource_request`: the application's `file://` page loads
//     no remote code, and the sign-in page may load what it needs. Which page asked is
//     `requesting_page_url_for`, below.
//
// Why `file://` subresources are not judged by the page: the frame URL CEF reports to
// the resource request handler (`CefFrame::GetURL`) is the frame's committed page, and
// a page that is still loading has not committed. So the subresources of a page being
// loaded arrive against the page before it, or against no URL before the first commit.
// On macOS at the pinned CEF, the panel's return to the application was refused its own
// script, reported as asked for by the Cognito page it was replacing, and stayed blank.
//
// Why the resource type and not the frame or `is_navigation`: CEF hands a main-frame
// load the frame as it is before the load commits, so its URL is the page being left
// (the managed login page on the way back to the application). And `is_navigation`
// cannot be relied on for it. On macOS at the pinned CEF, the main-frame load of the
// application's `file://` entry point arrived with `is_navigation` false, so the earlier
// rule, which judged a main-frame request by its target only when `is_navigation` was
// true, judged it by the login page and refused it, leaving the panel blank. The
// resource type comes from the request itself (`network::ResourceRequest`), which
// Chromium sets to main frame for every main-frame navigation request.
#ifndef SESH_AI_UI_REQUEST_POLICY_H
#define SESH_AI_UI_REQUEST_POLICY_H
#include <cstddef>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <auth/authorization_request.h>
#include <auth/secret_string.h>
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
	// CEF's name for each type, for a log line.
	inline constexpr std::string_view describe(ResourceRequestType resource_type)
	{
		switch (resource_type) {
		case ResourceRequestType::main_frame:
			return "main_frame";
		case ResourceRequestType::sub_frame:
			return "sub_frame";
		case ResourceRequestType::stylesheet:
			return "stylesheet";
		case ResourceRequestType::script:
			return "script";
		case ResourceRequestType::image:
			return "image";
		case ResourceRequestType::font_resource:
			return "font_resource";
		case ResourceRequestType::sub_resource:
			return "sub_resource";
		case ResourceRequestType::object:
			return "object";
		case ResourceRequestType::media:
			return "media";
		case ResourceRequestType::worker:
			return "worker";
		case ResourceRequestType::shared_worker:
			return "shared_worker";
		case ResourceRequestType::prefetch:
			return "prefetch";
		case ResourceRequestType::favicon:
			return "favicon";
		case ResourceRequestType::xhr:
			return "xhr";
		case ResourceRequestType::ping:
			return "ping";
		case ResourceRequestType::service_worker:
			return "service_worker";
		case ResourceRequestType::csp_report:
			return "csp_report";
		case ResourceRequestType::plugin_resource:
			return "plugin_resource";
		case ResourceRequestType::navigation_preload_main_frame:
			return "navigation_preload_main_frame";
		case ResourceRequestType::navigation_preload_sub_frame:
			return "navigation_preload_sub_frame";
		}
		return "unknown";
	}
	// A resource request, as `GetResourceRequestHandler` reports it.
	struct ResourceRequestDescription {
		// The URL of the page that asked for the request (`requesting_page_url_for`),
		// which `evaluate_resource_request` needs to tell the application page from the
		// login page. Not consulted for a main-frame load or a `file://` target, which are
		// judged by the target.
		std::string_view requesting_page_url;
		std::string_view requested_url;
		ResourceRequestFrame frame = ResourceRequestFrame::main_frame;
		ResourceRequestType resource_type = ResourceRequestType::sub_resource;
		bool is_redirect = false;
	};
	// A main-frame load, judged by the page it will put in the frame. The redirect URI
	// has already been refused by the caller.
	inline ResourceRequestVerdict decide_main_frame_load_target(
		std::string_view requested_url,
		std::string_view application_entry_point)
	{
		ResourceRequestVerdict verdict;
		switch (classify_url_scheme(requested_url)) {
		case UrlSchemeKind::local_asset:
			if (!application_entry_point.empty() && requested_url == application_entry_point) {
				verdict.permitted = true;
				return verdict;
			}
			verdict.refusal_reason = "the only file:// page the panel loads is the application's entry point";
			return verdict;
		case UrlSchemeKind::secure_remote:
			verdict.permitted = true;
			return verdict;
		case UrlSchemeKind::plaintext_remote:
			verdict.refusal_reason = "a page the panel loads must use tls";
			return verdict;
		case UrlSchemeKind::unrecognised:
			break;
		}
		verdict.refusal_reason = "the requested url carries no recognised scheme";
		return verdict;
	}
	namespace detail {
		inline int hexadecimal_digit_value(char character)
		{
			if (character >= '0' && character <= '9') {
				return character - '0';
			}
			if (character >= 'a' && character <= 'f') {
				return character - 'a' + 10;
			}
			if (character >= 'A' && character <= 'F') {
				return character - 'A' + 10;
			}
			return -1;
		}
		// Every `%XX` escape decoded once, which is what the file loader does to a
		// `file://` path. Empty for a malformed escape or for one that decodes to a control
		// character (`%00` included), which the callers refuse.
		inline std::optional<std::string> percent_decode_local_path(std::string_view encoded)
		{
			std::string decoded;
			decoded.reserve(encoded.size());
			for (std::size_t index = 0; index < encoded.size(); ++index) {
				if (encoded[index] != '%') {
					decoded.push_back(encoded[index]);
					continue;
				}
				if (index + 2 >= encoded.size()) {
					return std::nullopt;
				}
				const int high = hexadecimal_digit_value(encoded[index + 1]);
				const int low = hexadecimal_digit_value(encoded[index + 2]);
				if (high < 0 || low < 0) {
					return std::nullopt;
				}
				decoded.push_back(static_cast<char>(high * 16 + low));
				index += 2;
			}
			if (contains_control_character(decoded)) {
				return std::nullopt;
			}
			return decoded;
		}
		// The part of a `file://` URL that names the file: everything after the scheme
		// (the host, empty for every URL this extension builds, and the path) up to any
		// query or fragment, percent-decoded once, with `\` read as `/`. Empty when the URL
		// is not `file://`, does not decode, or has a `..` segment once decoded, so
		// `%2e%2e` and `..%2f` are refused like a literal `..`. A `..` is refused rather
		// than resolved: Chromium resolves dot segments before the request is made, so a
		// URL that still carries one was built to get past a check like this one.
		inline std::optional<std::string> normalised_local_path(std::string_view url)
		{
			if (!has_prefix(url, local_asset_url_scheme)) {
				return std::nullopt;
			}
			std::string_view encoded = url.substr(local_asset_url_scheme.size());
			encoded = encoded.substr(0, encoded.find_first_of("?#"));
			std::optional<std::string> decoded = percent_decode_local_path(encoded);
			if (!decoded) {
				return std::nullopt;
			}
			std::string normalised = normalise_path_separators(*decoded);
			if (contains_parent_directory_segment(normalised)) {
				return std::nullopt;
			}
			return normalised;
		}
		// `/`, or a drive root such as `/C:/`. An entry point directly in one would make
		// the whole disk the asset directory, so none is accepted as one.
		inline bool is_filesystem_root(std::string_view directory)
		{
			return directory == "/"
				|| (directory.size() == 4 && directory.front() == '/'
					&& is_drive_letter_absolute_path(directory.substr(1)));
		}
	}
	// Whether `requested_url` is a file inside the application's asset directory, the
	// directory that holds the entry point (`.../UserPlugins/sesh_ai_ui/`), at any depth.
	// Both URLs are normalised the same way (`detail::normalised_local_path`) and compared
	// as paths, so a sibling directory whose name begins the same way, a `..` segment in
	// any spelling, and a different host are all outside. Case is compared exactly, so a
	// differently cased spelling of the directory is refused even on a case-insensitive
	// volume, which is the safe direction to be wrong in. An empty or unusable entry
	// point refuses everything.
	inline bool is_application_asset_url(std::string_view requested_url, std::string_view application_entry_point)
	{
		const std::optional<std::string> entry_point_path = detail::normalised_local_path(application_entry_point);
		if (!entry_point_path) {
			return false;
		}
		const std::size_t last_separator = entry_point_path->rfind('/');
		if (last_separator == std::string::npos) {
			return false;
		}
		const std::string_view asset_directory = std::string_view{*entry_point_path}.substr(0, last_separator + 1);
		if (detail::is_filesystem_root(asset_directory)) {
			return false;
		}
		const std::optional<std::string> requested_path = detail::normalised_local_path(requested_url);
		return requested_path.has_value()
			&& requested_path->size() > asset_directory.size()
			&& detail::has_prefix(*requested_path, asset_directory);
	}
	// A `file://` request that is not a main-frame load, judged by its target alone. The
	// redirect URI has already been refused by the caller.
	inline ResourceRequestVerdict decide_local_asset_request(
		std::string_view requested_url,
		std::string_view application_entry_point)
	{
		ResourceRequestVerdict verdict;
		if (is_application_asset_url(requested_url, application_entry_point)) {
			verdict.permitted = true;
			return verdict;
		}
		verdict.refusal_reason = "the only local files the panel reads are the application's own assets";
		return verdict;
	}
	// `application_entry_point` is the URL the panel's browser was created with
	// (`UiHost::application_entry_point()`). A main-frame load compares it exactly; any
	// other `file://` request must be inside its directory. Empty means none, which
	// refuses every `file://` request.
	inline ResourceRequestVerdict decide_resource_request(
		const ResourceRequestDescription& request,
		std::string_view configured_redirect_uri,
		std::string_view application_entry_point)
	{
		if (auth::parse_redirect_url(request.requested_url, configured_redirect_uri).matches_redirect_uri) {
			ResourceRequestVerdict verdict;
			verdict.refusal_reason = "no frame loads the sign-in redirect uri";
			return verdict;
		}
		if (request.resource_type == ResourceRequestType::main_frame) {
			return decide_main_frame_load_target(request.requested_url, application_entry_point);
		}
		if (classify_url_scheme(request.requested_url) == UrlSchemeKind::local_asset) {
			return decide_local_asset_request(request.requested_url, application_entry_point);
		}
		return evaluate_resource_request(request.requesting_page_url, request.requested_url);
	}
	// Which page counts as the requesting page for `ResourceRequestDescription`, from
	// what CEF reports about the frame (task 43.2). It decides only remote targets; a
	// `file://` target is judged by itself and a main-frame load by its target.
	//
	//   - A subframe navigation is asked for by the page that embeds the subframe, its
	//     parent frame. It is recognised by its resource type, or by `is_navigation` on
	//     a subframe.
	//   - A subresource of the main frame is asked for by the page the main frame is
	//     loading, which is the latest main-frame load target the policy allowed for
	//     that browser (`latest_main_frame_load_target`) whenever one has been recorded.
	//     The frame's own URL is used only when none has. CEF's frame URL is the
	//     committed page, so while a page loads it is the page before (or empty before
	//     the first commit) and would judge the new page's requests by the old one.
	//   - A subresource of a subframe is asked for by the page in that subframe.
	//   - A main-frame load is judged by its target (`decide_main_frame_load_target`),
	//     not by a requesting page. The same rule as a subresource gives its page, so a
	//     log line can name it.
	//
	// The tracked target replaces the frame URL from the moment the main-frame request
	// is allowed, which is before the new page commits, so there is a short window in
	// which a late request from the page being left is judged by the page replacing it.
	// A load that fails or is cancelled after being allowed leaves the old page showing
	// under the new target until the next main-frame load. Both are acceptable: the
	// application's page loads no remote resources, so the only thing the window can
	// let through is a request the application never makes, and the other direction
	// only refuses a late request of the sign-in page. Chromium's own same-origin rules,
	// and the `file://` rule above, apply whichever page is named.
	//
	// The CEF alternatives were checked against the pinned version (154) and rejected:
	// `request_initiator` on `GetResourceRequestHandler` is an origin, not a document,
	// and a `file://` page's origin is opaque, so it cannot tell the application from
	// another local page and is empty for a request the browser process starts itself
	// (an Early Hints preload). `CefRequest::GetReferrerURL` follows the page's referrer
	// policy and may be stripped. `CefLoadHandler` callbacks run on the UI thread, out of
	// order with the IO thread's resource checks, so a commit notice can arrive after the
	// page's first subresources. The main-frame request itself is seen on the IO thread
	// before any subresource of the page it loads.
	struct ResourceRequestFrameReport {
		bool is_navigation = false;
		ResourceRequestFrame frame = ResourceRequestFrame::main_frame;
		std::string_view frame_url;
		std::string_view parent_frame_url;
		// The latest main-frame load target allowed for this browser, empty when none has
		// been recorded (`MainFrameLoadTargets`).
		std::string_view latest_main_frame_load_target;
	};
	inline std::string_view requesting_page_url_for(
		const ResourceRequestFrameReport& report,
		ResourceRequestType resource_type)
	{
		if (resource_type == ResourceRequestType::sub_frame
			|| (report.is_navigation && report.frame == ResourceRequestFrame::subframe)) {
			return report.parent_frame_url;
		}
		if (report.frame == ResourceRequestFrame::main_frame && !report.latest_main_frame_load_target.empty()) {
			return report.latest_main_frame_load_target;
		}
		return report.frame_url;
	}
	// The latest main-frame load target the policy allowed, per browser, for
	// `ResourceRequestFrameReport::latest_main_frame_load_target`. Recorded by the
	// resource request handler when it allows a main-frame load, including each hop of a
	// redirected one, and forgotten when the browser closes.
	//
	// Recorded there and not in `OnBeforeBrowse`: `OnBeforeBrowse` runs on CEF's UI
	// thread and proceeds with targets the resource check then refuses (a `file://` page
	// other than the entry point), while the resource check runs on the IO thread, in
	// order with the subresource checks it informs.
	//
	// The lock is the browser host's own (`cef_state::mutex`), passed in, so this adds
	// no second lock to that state. Every method takes it, so none may be called while
	// it is held. Safe to call from any thread. A target is held as a `secret_string`
	// and never logged, as every URL in the request handler is: the managed login page's
	// URL carries the sign-in request's query.
	class MainFrameLoadTargets {
	public:
		explicit MainFrameLoadTargets(std::mutex& mutex)
			: mutex_{mutex}
		{
		}
		void record(int browser_identifier, std::string_view target_url)
		{
			const std::lock_guard<std::mutex> lock{mutex_};
			targets_[browser_identifier] = auth::secret_string{target_url};
		}
		// Empty when nothing has been recorded for the browser.
		auth::secret_string latest(int browser_identifier) const
		{
			const std::lock_guard<std::mutex> lock{mutex_};
			const auto found = targets_.find(browser_identifier);
			return found == targets_.end() ? auth::secret_string{} : found->second;
		}
		void forget(int browser_identifier)
		{
			const std::lock_guard<std::mutex> lock{mutex_};
			targets_.erase(browser_identifier);
		}
	private:
		std::mutex& mutex_;
		std::map<int, auth::secret_string> targets_;
	};
	// At most one refusal line per launch for each distinct reason and requested host,
	// so a page that keeps asking for something refused does not fill the log. The key
	// is built by the caller from the fixed reason and the host part `url_for_log`
	// gives, so it never holds a query string. Safe to call from any thread.
	class RequestRefusalLogLimiter {
	public:
		// True the first time a reason and host are seen, false after.
		bool first_refusal(std::string_view refusal_reason, std::string_view requested_host)
		{
			const std::lock_guard<std::mutex> lock{mutex_};
			return logged_.emplace(std::string{refusal_reason}, std::string{requested_host}).second;
		}
	private:
		std::mutex mutex_;
		std::set<std::pair<std::string, std::string>> logged_;
	};
}
#endif
