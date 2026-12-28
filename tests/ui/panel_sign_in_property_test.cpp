// Property 40: Panel sign-in — one command, only from signedOut or failed (task 44.3).
//
// **Validates: Requirements 17.10, 28.5, 30.1, 30.7**
//
// Two halves, as the design states the property:
//
//   - The main thread's gate. For any sequence of `panel:sign_in` messages, valid or not,
//     interleaved with sign-in view states and browser creations, exactly one begin
//     sign-in is posted per valid message that arrives while the current state is
//     `signedOut` or `failed`, none for any other, each discarded message writes one log
//     line, and the state is left as it was. Apart from the one automatic sign-in at the
//     first browser creation, nothing else posts. This half needs no JSON library.
//   - The gate and the worker together. The gate posts into the real Network Worker
//     inbox, the worker loop (task 41.3) writes its views into the same Sign-in slot the
//     gate reads, and `begin_sign_in` is called only while the Token Manager is
//     `signed_out` or `failed` and no setting problem is reported. Needs nlohmann/json,
//     as `tests/transport/network_worker_test_doubles.h` does.
//
// Catch2 in this build has no generator library, so the inputs come from the seeded
// xorshift source the rest of the suite uses, and each half states a corpus guard so it
// cannot pass vacuously.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "main_thread_sign_in_test_doubles.h"

#include <ui/main_thread_sign_in.h>
#include <ui/sign_in_view.h>

#if __has_include(<nlohmann/json.hpp>)
	#include <nlohmann/json.hpp>

	#include "../transport/network_worker_test_doubles.h"

	#include <auth/secret_string.h>
	#include <auth/token_manager.h>
	#include <transport/network_worker_inbox_items.h>
#endif

using sesh_ai::tests::MainThreadSignInHarness;
using sesh_ai::tests::TextBridgePayloadValidator;
using sesh_ai::tests::one_setting_problem;
using sesh_ai::ui::SignInViewState;
using sesh_ai::ui::sign_in_can_start_from;

namespace {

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

		std::size_t below(std::size_t bound) { return static_cast<std::size_t>(next() % bound); }

	private:
		std::uint32_t state_;
	};

	// Payloads the panel might send. The first two are the empty object and pass the
	// schema; the rest do not.
	constexpr std::array<std::string_view, 7> panel_sign_in_payloads{
		"{}",
		" { } ",
		"{\"again\":true}",
		"[]",
		"null",
		"",
		"{",
	};

	constexpr std::array<SignInViewState, 6> token_manager_view_states{
		SignInViewState::signed_out,
		SignInViewState::awaiting_sign_in,
		SignInViewState::exchanging_code,
		SignInViewState::signed_in,
		SignInViewState::refreshing,
		SignInViewState::failed,
	};

	constexpr std::uint32_t seed_count = 200;

}

TEST_CASE("Property 40: the main thread posts one begin sign-in per valid message from signedOut or failed", "[ui][main_thread_sign_in][property]")
{
	std::size_t posted_for_a_click = 0;
	std::size_t discarded_for_state = 0;
	std::size_t discarded_for_validation = 0;
	std::size_t automatic_sign_ins = 0;

	for (std::uint32_t seed = 1; seed <= seed_count; ++seed) {
		DeterministicBytes bytes{seed};
		const bool setting_problem_reported = bytes.below(5) == 0;

		MainThreadSignInHarness harness{
			setting_problem_reported ? one_setting_problem() : std::vector<sesh_ai::entry::SettingProblem>{}
		};

		// What the gate should hold as its current state: the latest view taken.
		SignInViewState expected_state =
			setting_problem_reported ? SignInViewState::not_configured : SignInViewState::signed_out;
		std::optional<SignInViewState> written_since_publish;
		bool browser_ever_created = false;
		bool automatic_sign_in_decided = false;
		std::size_t expected_posts = 0;

		const std::size_t step_count = 20 + bytes.below(60);

		for (std::size_t step = 0; step < step_count; ++step) {
			switch (bytes.below(5)) {
			case 0: {
				const SignInViewState state = setting_problem_reported
					? SignInViewState::not_configured
					: token_manager_view_states[bytes.below(token_manager_view_states.size())];

				harness.worker_writes(state);
				written_since_publish = state;
				break;
			}
			case 1: {
				harness.publish();

				if (written_since_publish.has_value()) {
					expected_state = *written_since_publish;
					written_since_publish.reset();
				}

				if (browser_ever_created && !automatic_sign_in_decided) {
					automatic_sign_in_decided = true;

					if (!setting_problem_reported && expected_state == SignInViewState::signed_out) {
						++expected_posts;
						++automatic_sign_ins;
					}
				}

				break;
			}
			case 2: {
				if (!browser_ever_created) {
					harness.create_browser();
					browser_ever_created = true;
				} else {
					harness.main_thread_sign_in.observe_panel_browser_presence(false);
					harness.main_thread_sign_in.observe_panel_browser_presence(true);
				}

				break;
			}
			default: {
				const std::string_view payload = panel_sign_in_payloads[bytes.below(panel_sign_in_payloads.size())];
				const bool valid = TextBridgePayloadValidator::is_empty_object(payload);
				const std::size_t posts_before = harness.begin_sign_in_posts;
				const std::size_t lines_before = harness.log_lines.size();

				const bool posted = harness.click_sign_in(payload);
				const bool expected = valid && sign_in_can_start_from(expected_state);

				REQUIRE(posted == expected);
				REQUIRE(harness.begin_sign_in_posts == posts_before + (expected ? 1 : 0));
				REQUIRE(harness.log_lines.size() == lines_before + (expected ? 0 : 1));
				REQUIRE(harness.main_thread_sign_in.current_state() == expected_state);

				if (expected) {
					++expected_posts;
					++posted_for_a_click;
				} else if (valid) {
					++discarded_for_state;
				} else {
					++discarded_for_validation;
				}

				break;
			}
			}
		}

		// Nothing posts but a click and the one automatic sign-in.
		REQUIRE(harness.begin_sign_in_posts == expected_posts);
	}

	CHECK(posted_for_a_click > 100);
	CHECK(discarded_for_state > 100);
	CHECK(discarded_for_validation > 100);
	CHECK(automatic_sign_ins > 20);
}

#if __has_include(<nlohmann/json.hpp>)

TEST_CASE("Property 40: with the worker, begin_sign_in runs only from signed_out or failed and never with a setting problem", "[ui][main_thread_sign_in][network_worker][property]")
{
	using sesh_ai::auth::authentication_state;
	using sesh_ai::tests::NetworkWorkerHarness;

	std::size_t begin_sign_in_calls = 0;
	std::size_t worker_refusals = 0;
	std::size_t gate_posts = 0;
	std::size_t gate_discards = 0;

	for (std::uint32_t seed = 1; seed <= seed_count; ++seed) {
		DeterministicBytes bytes{seed};
		const bool setting_problem_reported = bytes.below(5) == 0;
		const std::vector<sesh_ai::entry::SettingProblem> problems =
			setting_problem_reported ? one_setting_problem() : std::vector<sesh_ai::entry::SettingProblem>{};

		NetworkWorkerHarness worker{problems};
		worker.token_endpoint.respond = [](const sesh_ai::auth::token_endpoint_request&) {
			return sesh_ai::tests::successful_token_response(3600);
		};

		sesh_ai::tests::RecordingSignInBrowserHost browser_host;
		sesh_ai::tests::RefusingDispatcherSink dispatcher_sink;
		TextBridgePayloadValidator validator;
		sesh_ai::ui::UiHost ui_host{browser_host, dispatcher_sink};
		sesh_ai::ui::PanelBrowserPresence presence;
		std::vector<std::string> main_thread_log_lines;

		sesh_ai::ui::MainThreadSignInDependencies dependencies;
		dependencies.bridge_payload_validator = &validator;
		dependencies.post_begin_sign_in = [&worker] { worker.post(sesh_ai::transport::BeginSignInItem{}); };
		dependencies.post_redirect_observed = [&worker](sesh_ai::auth::secret_string redirect_url) {
			worker.post(sesh_ai::transport::RedirectObservedItem{std::move(redirect_url)});
		};
		dependencies.write_log_line = [&main_thread_log_lines](std::string_view line) {
			main_thread_log_lines.emplace_back(line);
		};
		dependencies.setting_problems = problems;

		sesh_ai::ui::MainThreadSignIn main_thread{worker.sign_in_slot, ui_host, presence, std::move(dependencies)};

		// The view the worker last wrote, which a publish step makes the gate's state.
		const auto worker_view_state = [&worker, setting_problem_reported] {
			return setting_problem_reported
				? SignInViewState::not_configured
				: sesh_ai::ui::sign_in_view_state_for(worker.token_manager.state());
		};

		SignInViewState expected_main_state =
			setting_problem_reported ? SignInViewState::not_configured : SignInViewState::signed_out;
		bool browser_created = false;
		bool automatic_decided = false;
		std::size_t expected_main_posts = 0;

		const std::size_t step_count = 30 + bytes.below(80);

		for (std::size_t step = 0; step < step_count; ++step) {
			switch (bytes.below(7)) {
			case 0:
			case 1: {
				const std::string_view payload = panel_sign_in_payloads[bytes.below(3)];
				const bool valid = TextBridgePayloadValidator::is_empty_object(payload);
				const std::size_t posts_before = main_thread.posted_begin_sign_in_count();

				const bool posted = main_thread.accept_panel_sign_in(payload);
				const bool expected = valid && sign_in_can_start_from(expected_main_state);

				REQUIRE(posted == expected);
				REQUIRE(main_thread.posted_begin_sign_in_count() == posts_before + (expected ? 1 : 0));
				REQUIRE(main_thread.current_state() == expected_main_state);

				expected_main_posts += expected ? 1 : 0;
				gate_posts += expected ? 1 : 0;
				gate_discards += expected ? 0 : 1;
				break;
			}
			case 2: {
				main_thread.publish();
				expected_main_state = worker_view_state();

				if (browser_created && !automatic_decided) {
					automatic_decided = true;

					if (!setting_problem_reported && expected_main_state == SignInViewState::signed_out) {
						++expected_main_posts;
					}
				}

				break;
			}
			case 3:
			case 4: {
				// One worker pass, which handles at most one item.
				const authentication_state state_before = worker.token_manager.state();
				const std::size_t presentations_before = worker.record.count_of("login page present");
				const std::size_t refusals_before = worker.log_lines_containing("Did not start a sign-in").size();

				worker.run_pass();

				const std::size_t presentations = worker.record.count_of("login page present");

				if (presentations != presentations_before) {
					REQUIRE(presentations == presentations_before + 1);
					REQUIRE_FALSE(setting_problem_reported);
					REQUIRE((state_before == authentication_state::signed_out
						|| state_before == authentication_state::failed));
					++begin_sign_in_calls;
				}

				worker_refusals += worker.log_lines_containing("Did not start a sign-in").size() - refusals_before;
				break;
			}
			case 5: {
				// The login page answers: a code for the pending sign-in, a cancel, or a
				// stale state, through the intercepted-redirect path.
				if (worker.login_page.presented_urls.empty()) {
					break;
				}

				const std::string nonce = worker.presented_state_nonce();
				std::string url;

				switch (bytes.below(3)) {
				case 0:
					url = NetworkWorkerHarness::redirect_url(nonce, std::string{"example-code"}, std::nullopt);
					break;
				case 1:
					url = NetworkWorkerHarness::redirect_url(nonce, std::nullopt, std::string{"access_denied"});
					break;
				default:
					url = NetworkWorkerHarness::redirect_url(std::string{"stale"}, std::string{"example-code"}, std::nullopt);
					break;
				}

				main_thread.post_intercepted_redirect(sesh_ai::auth::secret_string{url});
				break;
			}
			default: {
				if (!browser_created) {
					const sesh_ai::ui::LocalAssetUrlResult entry_point =
						sesh_ai::ui::build_local_asset_url("/opt/sesh-ai/ui", "index.html");

					ui_host.create_browser(entry_point.url);
					main_thread.observe_panel_browser_presence(true);
					browser_created = true;
				} else if (bytes.below(4) == 0) {
					worker.post(sesh_ai::transport::SignOutItem{});
				} else {
					main_thread.observe_panel_browser_presence(false);
					main_thread.observe_panel_browser_presence(true);
				}

				break;
			}
			}
		}

		REQUIRE(main_thread.posted_begin_sign_in_count() == expected_main_posts);

		if (setting_problem_reported) {
			REQUIRE(worker.record.count_of("login page present") == 0);
			REQUIRE(main_thread.posted_begin_sign_in_count() == 0);
		}
	}

	CHECK(begin_sign_in_calls > 50);
	CHECK(worker_refusals > 10);
	CHECK(gate_posts > 50);
	CHECK(gate_discards > 50);
}

#endif
