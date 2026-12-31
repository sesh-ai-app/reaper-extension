// The Network Worker's half of the remembered sign-in email (requirement 17.16): the
// `login_hint` on every sign-in, remembering the ID token's email, overwriting it,
// forgetting it on sign-out and on the forget command, and never logging it or putting
// it in the sign-in view.

#if __has_include(<nlohmann/json.hpp>)

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "network_worker_test_doubles.h"

#include <auth/base64_url.h>
#include <auth/remembered_email.h>
#include <auth/secret_string.h>
#include <auth/token_manager.h>
#include <transport/network_worker_inbox_items.h>
#include <ui/bridge_serialisation.h>
#include <ui/sign_in_view.h>

using sesh_ai::auth::RememberedEmailChangeKind;
using sesh_ai::tests::NetworkWorkerHarness;
using sesh_ai::tests::successful_token_response;
using sesh_ai::transport::BeginSignInItem;
using sesh_ai::transport::ForgetRememberedEmailItem;
using sesh_ai::transport::SignOutItem;

namespace {

	std::string base64_url_of(std::string_view text)
	{
		return sesh_ai::auth::base64_url_encode(reinterpret_cast<const unsigned char*>(text.data()), text.size());
	}

	std::string id_token_for(std::string_view email)
	{
		return base64_url_of(R"({"alg":"RS256"})") + "."
			+ base64_url_of(std::string{R"({"sub":"0b6c1d2e","email":")"} + std::string{email} + "\"}") + ".c2ln";
	}

	// Begin sign-in, then a matching redirect answered with an ID token for `email`.
	void sign_in_as(NetworkWorkerHarness& harness, std::string_view email)
	{
		sesh_ai::auth::token_endpoint_response response = successful_token_response();

		response.id_token = sesh_ai::auth::secret_string{id_token_for(email)};
		harness.token_endpoint.scripted_responses.push_back(std::move(response));

		harness.post(BeginSignInItem{});
		harness.run_until_inbox_is_empty();
		harness.post_redirect(NetworkWorkerHarness::redirect_url(
			harness.presented_state_nonce(), std::string{"example-code"}, std::nullopt
		));
		harness.run_until_inbox_is_empty();

		REQUIRE(harness.token_manager.state() == sesh_ai::auth::authentication_state::signed_in);
	}

	bool any_log_line_contains(const NetworkWorkerHarness& harness, std::string_view fragment)
	{
		return !harness.log_lines_containing(fragment).empty();
	}

}

TEST_CASE("a remembered email is sent as an encoded login_hint on every sign-in", "[transport][network_worker][remembered_email]")
{
	NetworkWorkerHarness harness{{}, std::string{"producer+sesh@example.com"}};

	harness.post(BeginSignInItem{});
	harness.run_until_inbox_is_empty();

	REQUIRE(harness.login_page.presented_urls.size() == 1);
	CHECK(harness.login_page.presented_urls.back().find("&login_hint=producer%2Bsesh%40example.com")
		!= std::string::npos);

	// Abandoned at the deadline, then started again: the hint is still there.
	harness.clock.advance(sesh_ai::transport::sign_in_abandonment_delay);
	harness.run_pass();
	harness.post(BeginSignInItem{});
	harness.run_until_inbox_is_empty();

	REQUIRE(harness.login_page.presented_urls.size() == 2);
	CHECK(harness.login_page.presented_urls.back().find("login_hint=") != std::string::npos);
	CHECK_FALSE(any_log_line_contains(harness, "producer"));
}

TEST_CASE("no login_hint is sent when nothing is remembered", "[transport][network_worker][remembered_email]")
{
	NetworkWorkerHarness harness;

	harness.post(BeginSignInItem{});
	harness.run_until_inbox_is_empty();

	REQUIRE(harness.login_page.presented_urls.size() == 1);
	CHECK(harness.login_page.presented_urls.back().find("login_hint") == std::string::npos);
}

TEST_CASE("an invalid remembered value handed to the worker is dropped", "[transport][network_worker][remembered_email]")
{
	NetworkWorkerHarness harness{{}, std::string{"not an email\n"}};

	harness.post(BeginSignInItem{});
	harness.run_until_inbox_is_empty();

	CHECK(harness.login_page.presented_urls.back().find("login_hint") == std::string::npos);
}

TEST_CASE("a sign-in remembers the ID token's email, without logging it or putting it in the view", "[transport][network_worker][remembered_email]")
{
	NetworkWorkerHarness harness;

	sign_in_as(harness, "producer@example.com");

	REQUIRE(harness.published_remembered_email_changes.size() == 1);
	CHECK(harness.published_remembered_email_changes.back().kind == RememberedEmailChangeKind::remember);
	CHECK(harness.published_remembered_email_changes.back().email == "producer@example.com");

	CHECK(any_log_line_contains(harness, "Remembered the sign-in email"));
	CHECK_FALSE(any_log_line_contains(harness, "producer"));
	CHECK_FALSE(any_log_line_contains(harness, "example.com"));

	const std::optional<sesh_ai::ui::SignInView> view = harness.sign_in_slot.take_pending_view();

	REQUIRE(view.has_value());
	CHECK(view->state == sesh_ai::ui::SignInViewState::signed_in);
	CHECK(sesh_ai::ui::serialise_sign_in_view(*view).find("producer") == std::string::npos);
}

TEST_CASE("the same email is not written again, and a different one overwrites it", "[transport][network_worker][remembered_email]")
{
	NetworkWorkerHarness harness{{}, std::string{"producer@example.com"}};

	sign_in_as(harness, "producer@example.com");

	CHECK(harness.published_remembered_email_changes.empty());

	// Signed out on the Token Manager directly rather than with a sign-out item, which
	// would forget the email, so the next sign-in starts with it still remembered.
	harness.token_manager.sign_out();
	sign_in_as(harness, "someone.else@example.com");

	REQUIRE(harness.published_remembered_email_changes.size() == 1);
	CHECK(harness.published_remembered_email_changes.back().kind == RememberedEmailChangeKind::remember);
	CHECK(harness.published_remembered_email_changes.back().email == "someone.else@example.com");

	harness.token_manager.sign_out();
	harness.post(BeginSignInItem{});
	harness.run_until_inbox_is_empty();

	CHECK(harness.login_page.presented_urls.back().find("login_hint=someone.else%40example.com") != std::string::npos);
}

TEST_CASE("an ID token without a usable email changes nothing remembered", "[transport][network_worker][remembered_email]")
{
	NetworkWorkerHarness harness{{}, std::string{"producer@example.com"}};

	// The harness's own sign-in answers with an ID token that is not a JWT.
	harness.sign_in();

	CHECK(harness.published_remembered_email_changes.empty());

	harness.token_manager.sign_out();
	harness.post(BeginSignInItem{});
	harness.run_until_inbox_is_empty();

	CHECK(harness.login_page.presented_urls.back().find("login_hint=producer%40example.com") != std::string::npos);
}

TEST_CASE("an explicit sign-out forgets the remembered email", "[transport][network_worker][remembered_email]")
{
	NetworkWorkerHarness harness{{}, std::string{"producer@example.com"}};

	sign_in_as(harness, "producer@example.com");
	harness.post(SignOutItem{});
	harness.run_until_inbox_is_empty();

	REQUIRE(harness.published_remembered_email_changes.size() == 1);
	CHECK(harness.published_remembered_email_changes.back().kind == RememberedEmailChangeKind::forget);
	CHECK(harness.published_remembered_email_changes.back().email.empty());

	harness.post(BeginSignInItem{});
	harness.run_until_inbox_is_empty();

	CHECK(harness.login_page.presented_urls.back().find("login_hint") == std::string::npos);
	CHECK_FALSE(any_log_line_contains(harness, "producer"));
}

TEST_CASE("the forget command forgets without signing out", "[transport][network_worker][remembered_email]")
{
	NetworkWorkerHarness harness{{}, std::string{"producer@example.com"}};

	sign_in_as(harness, "producer@example.com");
	harness.post(ForgetRememberedEmailItem{});
	harness.run_until_inbox_is_empty();

	CHECK(harness.token_manager.state() == sesh_ai::auth::authentication_state::signed_in);
	REQUIRE(harness.published_remembered_email_changes.size() == 1);
	CHECK(harness.published_remembered_email_changes.back().kind == RememberedEmailChangeKind::forget);
}

TEST_CASE("an abandoned sign-in does not forget the remembered email", "[transport][network_worker][remembered_email]")
{
	NetworkWorkerHarness harness{{}, std::string{"producer@example.com"}};

	harness.post(BeginSignInItem{});
	harness.run_until_inbox_is_empty();
	harness.clock.advance(sesh_ai::transport::sign_in_abandonment_delay);
	harness.run_pass();

	CHECK(harness.token_manager.state() == sesh_ai::auth::authentication_state::signed_out);
	CHECK(harness.published_remembered_email_changes.empty());
}

#endif
