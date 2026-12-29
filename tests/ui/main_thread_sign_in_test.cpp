// The main thread's sign-in wiring (tasks 44.1 and 44.5; requirements 17.10, 28.5, 30.1,
// 30.5, 30.7).
//
// Driven through `MainThreadSignInHarness` (tests/ui/main_thread_sign_in_test_doubles.h)
// over the real Sign-in slot and UI Host. The gate's property across every sequence of
// clicks and states is Property 40, in `panel_sign_in_property_test.cpp`; these are the
// examples.
//
// Where the JSON dependencies are installed, the last case runs the gate against the
// vendored `panel-sign-in.schema.json` through the real `BundledSchemaValidator`.

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "main_thread_sign_in_test_doubles.h"

#include <auth/secret_string.h>
#include <ui/bridge_publishers.h>
#include <ui/main_thread_sign_in.h>
#include <ui/sign_in_view.h>
#include <ui/ui_host.h>

#if __has_include(<nlohmann/json.hpp>) && __has_include(<nlohmann/json-schema.hpp>)
	#define SESH_AI_TESTS_HAVE_REAL_SCHEMA_VALIDATION 1
#else
	#define SESH_AI_TESTS_HAVE_REAL_SCHEMA_VALIDATION 0
#endif

#if SESH_AI_TESTS_HAVE_REAL_SCHEMA_VALIDATION
	#include <filesystem>

	#include <nlohmann/json.hpp>

	#include <transport/schema_validator.h>
#endif

using sesh_ai::tests::MainThreadSignInHarness;
using sesh_ai::tests::one_setting_problem;
using sesh_ai::ui::PanelSignInDisposition;
using sesh_ai::ui::SignInPublicationReport;
using sesh_ai::ui::SignInViewState;
using sesh_ai::ui::sign_in_state_bridge_message_name;

namespace {

	constexpr std::string_view sign_in_page_url{
		"https://auth.sesh-ai.example.invalid/oauth2/authorize?state=nonce-value&code_challenge=challenge"
	};

	bool any_line_contains(const std::vector<std::string>& lines, std::string_view text)
	{
		for (const std::string& line : lines) {
			if (line.find(text) != std::string::npos) {
				return true;
			}
		}

		return false;
	}

}

// ---------------------------------------------------------------------------
// Draining the Sign-in slot
// ---------------------------------------------------------------------------

TEST_CASE("a pending navigation is performed on the panel's browser", "[ui][main_thread_sign_in]")
{
	MainThreadSignInHarness harness;
	harness.create_browser();
	harness.publish();

	harness.sign_in_slot.write_navigation_to_sign_in_page(sign_in_page_url);

	const SignInPublicationReport to_sign_in = harness.publish();

	CHECK(to_sign_in.navigation_taken);
	CHECK(to_sign_in.navigation_performed);
	REQUIRE(harness.browser_host.navigated_urls.size() == 1);
	CHECK(harness.browser_host.navigated_urls.back() == sign_in_page_url);
	CHECK(harness.ui_host.showing_sign_in_page());
	CHECK_FALSE(harness.sign_in_slot.has_pending_navigation());

	harness.sign_in_slot.write_return_to_application();

	const SignInPublicationReport back = harness.publish();

	CHECK(back.navigation_performed);
	REQUIRE(harness.browser_host.navigated_urls.size() == 2);
	CHECK(harness.browser_host.navigated_urls.back() == harness.browser_host.created_urls.front());
	CHECK_FALSE(harness.ui_host.showing_sign_in_page());
}

TEST_CASE("each navigation applied is logged once as information, without the sign-in page's query", "[ui][main_thread_sign_in]")
{
	MainThreadSignInHarness harness;

	harness.create_browser();
	harness.publish();

	harness.sign_in_slot.write_navigation_to_sign_in_page(sign_in_page_url);
	harness.publish();

	REQUIRE(harness.information_lines.size() == 1);
	CHECK(harness.information_lines.back() == "Showing the sign-in page at https://auth.sesh-ai.example.invalid.");

	harness.sign_in_slot.write_return_to_application();
	harness.publish();

	REQUIRE(harness.information_lines.size() == 2);
	CHECK(harness.information_lines.back() == "Returned the panel to the application at file:///opt/sesh-ai/ui/index.html.");

	// Routine, so nothing went to the writer for lines about something that failed.
	CHECK(harness.log_lines.empty());

	CHECK_FALSE(any_line_contains(harness.information_lines, "nonce-value"));
	CHECK_FALSE(any_line_contains(harness.information_lines, "challenge"));
}

TEST_CASE("a sign-in page that is not https is not navigated to, and its URL is not logged", "[ui][main_thread_sign_in]")
{
	MainThreadSignInHarness harness;
	harness.create_browser();
	harness.publish();

	harness.sign_in_slot.write_navigation_to_sign_in_page("http://auth.example.invalid/authorize?state=nonce-value");

	const SignInPublicationReport report = harness.publish();

	CHECK(report.navigation_taken);
	CHECK_FALSE(report.navigation_performed);
	CHECK(harness.browser_host.navigated_urls.empty());
	CHECK(any_line_contains(harness.log_lines, "Could not show the sign-in page"));
	CHECK_FALSE(any_line_contains(harness.log_lines, "nonce-value"));
}

TEST_CASE("a written view state is sent once as view:sign_in_state", "[ui][main_thread_sign_in]")
{
	MainThreadSignInHarness harness;
	harness.create_browser();

	harness.worker_writes(SignInViewState::awaiting_sign_in);

	const SignInPublicationReport first = harness.publish();

	CHECK(first.view_taken);
	CHECK(first.sign_in_state_published);
	CHECK(harness.main_thread_sign_in.current_state() == SignInViewState::awaiting_sign_in);
	REQUIRE(harness.sign_in_state_messages() == 1);
	CHECK(harness.browser_host.payloads_of(sign_in_state_bridge_message_name).back()
		== "{\"state\":\"awaitingSignIn\",\"settingProblems\":[]}");

	const SignInPublicationReport quiet = harness.publish();

	CHECK_FALSE(quiet.sign_in_state_published);
	CHECK(harness.sign_in_state_messages() == 1);
}

TEST_CASE("only the latest of several states written between two ticks is sent", "[ui][main_thread_sign_in]")
{
	MainThreadSignInHarness harness;
	harness.create_browser();

	harness.worker_writes(SignInViewState::awaiting_sign_in);
	harness.worker_writes(SignInViewState::exchanging_code);
	harness.worker_writes(SignInViewState::signed_in);

	harness.publish();

	REQUIRE(harness.sign_in_state_messages() == 1);
	CHECK(harness.browser_host.payloads_of(sign_in_state_bridge_message_name).back()
		== "{\"state\":\"signedIn\",\"settingProblems\":[]}");
}

TEST_CASE("the application page loading sends the current state again", "[ui][main_thread_sign_in]")
{
	MainThreadSignInHarness harness;
	harness.create_browser();

	harness.worker_writes(SignInViewState::failed);
	harness.publish();
	REQUIRE(harness.sign_in_state_messages() == 1);

	const std::size_t requests_before = harness.publication_requests;

	harness.main_thread_sign_in.note_application_page_loaded();

	CHECK(harness.publication_requests == requests_before + 1);

	const SignInPublicationReport reloaded = harness.publish();

	CHECK(reloaded.application_page_reloaded);
	CHECK(reloaded.sign_in_state_published);
	REQUIRE(harness.sign_in_state_messages() == 2);

	const std::vector<std::string> payloads = harness.browser_host.payloads_of(sign_in_state_bridge_message_name);

	CHECK(payloads[0] == payloads[1]);
}

TEST_CASE("a state written before the browser exists is sent once it does", "[ui][main_thread_sign_in]")
{
	MainThreadSignInHarness harness;

	harness.worker_writes(SignInViewState::signed_out);

	const SignInPublicationReport before = harness.publish();

	CHECK(before.publish_refusal == sesh_ai::ui::BridgeRefusalReason::browser_not_created);
	CHECK(harness.sign_in_state_messages() == 0);

	harness.create_browser();

	CHECK(harness.publish().sign_in_state_published);
	CHECK(harness.sign_in_state_messages() == 1);
}

TEST_CASE("a view that fails its schema is not sent and is logged", "[ui][main_thread_sign_in]")
{
	MainThreadSignInHarness harness;
	harness.create_browser();
	harness.validator.refuse_sign_in_state = true;

	harness.worker_writes(SignInViewState::signed_in);

	const SignInPublicationReport report = harness.publish();

	CHECK(report.sign_in_state_refused_by_schema);
	CHECK(harness.sign_in_state_messages() == 0);
	CHECK(any_line_contains(harness.log_lines, "not sending view:sign_in_state"));
}

// ---------------------------------------------------------------------------
// The panel:sign_in gate
// ---------------------------------------------------------------------------

TEST_CASE("panel:sign_in posts one begin sign-in from signedOut and from failed", "[ui][main_thread_sign_in]")
{
	for (const SignInViewState state : {SignInViewState::signed_out, SignInViewState::failed}) {
		MainThreadSignInHarness harness;

		harness.worker_writes(state);
		harness.publish();

		const std::size_t posts_before = harness.begin_sign_in_posts;

		CHECK(harness.click_sign_in());
		CHECK(harness.begin_sign_in_posts == posts_before + 1);
		CHECK(harness.main_thread_sign_in.current_state() == state);
		CHECK(harness.log_lines.empty());
	}
}

TEST_CASE("panel:sign_in in any other state is discarded with a line naming the state", "[ui][main_thread_sign_in]")
{
	for (const SignInViewState state : {
			 SignInViewState::awaiting_sign_in,
			 SignInViewState::exchanging_code,
			 SignInViewState::signed_in,
			 SignInViewState::refreshing,
			 SignInViewState::not_configured}) {
		MainThreadSignInHarness harness;

		harness.worker_writes(state);
		harness.publish();

		CHECK_FALSE(harness.click_sign_in());
		CHECK(harness.begin_sign_in_posts == 0);
		CHECK(harness.main_thread_sign_in.current_state() == state);
		REQUIRE(harness.log_lines.size() == 1);
		CHECK(harness.log_lines.front().find(std::string{sesh_ai::ui::to_schema_string(state)}) != std::string::npos);
		REQUIRE(harness.main_thread_sign_in.last_panel_sign_in_outcome().has_value());
		CHECK(harness.main_thread_sign_in.last_panel_sign_in_outcome()->disposition
			== PanelSignInDisposition::discarded_for_state);
	}
}

TEST_CASE("panel:sign_in that fails its schema is discarded with a line naming the schema", "[ui][main_thread_sign_in]")
{
	MainThreadSignInHarness harness;

	harness.worker_writes(SignInViewState::signed_out);
	harness.publish();

	CHECK_FALSE(harness.click_sign_in("{\"retry\":true}"));
	CHECK(harness.begin_sign_in_posts == 0);
	REQUIRE(harness.log_lines.size() == 1);
	CHECK(harness.log_lines.front().find("bridge-messages/panel-sign-in.schema.json") != std::string::npos);
	CHECK(harness.main_thread_sign_in.last_panel_sign_in_outcome()->disposition
		== PanelSignInDisposition::discarded_failed_validation);
}

// ---------------------------------------------------------------------------
// The automatic sign-in (task 44.5)
// ---------------------------------------------------------------------------

TEST_CASE("the first browser creation posts one automatic sign-in", "[ui][main_thread_sign_in]")
{
	MainThreadSignInHarness harness;

	harness.publish();
	CHECK(harness.begin_sign_in_posts == 0);

	const std::size_t requests_before = harness.publication_requests;

	harness.create_browser();

	CHECK(harness.publication_requests > requests_before);

	const SignInPublicationReport created = harness.publish();

	CHECK(created.automatic_sign_in_posted);
	CHECK(harness.begin_sign_in_posts == 1);
	CHECK(harness.main_thread_sign_in.automatic_sign_in_considered());
}

TEST_CASE("closing and reopening the dock posts no second automatic sign-in", "[ui][main_thread_sign_in]")
{
	MainThreadSignInHarness harness;
	harness.create_browser();
	harness.publish();
	REQUIRE(harness.begin_sign_in_posts == 1);

	// The sign-in was cancelled on the login page, so the producer is signed out again.
	harness.worker_writes(SignInViewState::signed_out);
	harness.close_and_reopen_dock();

	const SignInPublicationReport reopened = harness.publish();

	CHECK_FALSE(reopened.automatic_sign_in_posted);
	CHECK(harness.begin_sign_in_posts == 1);
}

TEST_CASE("no automatic sign-in while a setting problem is reported", "[ui][main_thread_sign_in]")
{
	MainThreadSignInHarness harness{one_setting_problem()};

	CHECK(harness.main_thread_sign_in.current_state() == SignInViewState::not_configured);

	harness.create_browser();

	const SignInPublicationReport created = harness.publish();

	CHECK_FALSE(created.automatic_sign_in_posted);
	CHECK(harness.begin_sign_in_posts == 0);

	harness.close_and_reopen_dock();
	harness.publish();

	CHECK(harness.begin_sign_in_posts == 0);

	// Nor through the button, which the panel does not show in this state.
	CHECK_FALSE(harness.click_sign_in());
	CHECK(harness.begin_sign_in_posts == 0);
}

// ---------------------------------------------------------------------------
// Intercepted redirects
// ---------------------------------------------------------------------------

TEST_CASE("an intercepted redirect is posted to the worker and not logged", "[ui][main_thread_sign_in]")
{
	MainThreadSignInHarness harness;

	const std::string redirect_url{"https://sesh-ai.example.invalid/auth/callback?code=secret-code&state=nonce-value"};

	harness.main_thread_sign_in.post_intercepted_redirect(sesh_ai::auth::secret_string{redirect_url});

	REQUIRE(harness.posted_redirects.size() == 1);
	CHECK(harness.posted_redirects.front() == redirect_url);
	CHECK(harness.main_thread_sign_in.posted_redirect_count() == 1);
	CHECK_FALSE(any_line_contains(harness.log_lines, "secret-code"));
}

// ---------------------------------------------------------------------------
// Against the vendored schema
// ---------------------------------------------------------------------------

#if SESH_AI_TESTS_HAVE_REAL_SCHEMA_VALIDATION
namespace {

	using Json = nlohmann::json;

	class BundledTextValidator final : public sesh_ai::transport::PayloadSchemaValidator<std::string> {
	public:
		explicit BundledTextValidator(sesh_ai::transport::BundledSchemaValidator& validator)
			: validator_{validator}
		{
		}

		sesh_ai::transport::SchemaValidationOutcome validate_against(
			std::string_view schema_path,
			const std::string& payload) override
		{
			const Json document = Json::parse(payload, nullptr, false);

			if (document.is_discarded()) {
				sesh_ai::transport::SchemaValidationOutcome outcome;

				outcome.schema_path = std::string{schema_path};
				outcome.errors.emplace_back("the payload is not JSON");

				return outcome;
			}

			return validator_.validate_against<Json>(schema_path, document);
		}

	private:
		sesh_ai::transport::BundledSchemaValidator& validator_;
	};

}

TEST_CASE("the gate accepts only the empty object under the vendored panel-sign-in schema", "[ui][main_thread_sign_in][schemas]")
{
	const std::filesystem::path schema_directory =
		std::filesystem::path{__FILE__}.parent_path().parent_path().parent_path() / "schemas";

	if (!std::filesystem::is_regular_file(schema_directory / "MANIFEST.json")) {
		SKIP("the vendored schema bundle is not reachable from this file's path.");
	}

	sesh_ai::transport::BundledSchemaValidator bundled_validator{schema_directory.string()};

	REQUIRE(bundled_validator.load().loaded);

	BundledTextValidator text_validator{bundled_validator};

	sesh_ai::ui::SignInSlot sign_in_slot;
	sesh_ai::tests::RecordingSignInBrowserHost browser_host;
	sesh_ai::tests::RefusingDispatcherSink dispatcher_sink;
	sesh_ai::ui::UiHost ui_host{browser_host, dispatcher_sink};
	sesh_ai::ui::PanelBrowserPresence presence;
	std::size_t posts = 0;
	std::vector<std::string> log_lines;

	sesh_ai::ui::MainThreadSignInDependencies dependencies;
	dependencies.bridge_payload_validator = &text_validator;
	dependencies.post_begin_sign_in = [&posts] { ++posts; };
	dependencies.write_log_line = [&log_lines](std::string_view line) { log_lines.emplace_back(line); };

	sesh_ai::ui::MainThreadSignIn main_thread_sign_in{sign_in_slot, ui_host, presence, std::move(dependencies)};

	CHECK(main_thread_sign_in.accept_panel_sign_in("{}"));
	CHECK_FALSE(main_thread_sign_in.accept_panel_sign_in("{\"extra\":1}"));
	CHECK_FALSE(main_thread_sign_in.accept_panel_sign_in("[]"));
	CHECK_FALSE(main_thread_sign_in.accept_panel_sign_in("not json"));
	CHECK(posts == 1);
	CHECK(log_lines.size() == 3);

	// The view the main thread starts with passes `sign-in-state.schema.json` too.
	const sesh_ai::ui::LocalAssetUrlResult entry_point = sesh_ai::ui::build_local_asset_url("/opt/sesh-ai/ui", "index.html");
	ui_host.create_browser(entry_point.url);
	main_thread_sign_in.note_application_page_loaded();

	CHECK(main_thread_sign_in.publish().sign_in_state_published);
}
#endif
