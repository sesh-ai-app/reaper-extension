// The main thread's sign-in wiring over recorders (tasks 44.1, 44.3, 44.5).
//
// `MainThreadSignIn` is driven against the real Sign-in slot, the real UI Host, and the
// real `PanelBrowserPresence`. What is substituted is CEF, which records what it was
// asked to publish and where it was asked to navigate, the two posts to the Network
// Worker inbox, which count, and the bridge validator.
//
// The validator applies the one rule `panel-sign-in.schema.json` states: no properties
// are declared and `additionalProperties` is false, so the empty object is the only
// payload that passes. Whitespace around and inside the braces is allowed, as it is in
// JSON. `sign-in-state.schema.json` is accepted unless a test asks for a refusal; what
// that schema says is Property 36's, in `tests/ui/sign_in_view_test.cpp`. Where the JSON
// dependencies are installed, `main_thread_sign_in_test.cpp` also runs the gate against
// the vendored schema itself.
//
// A header rather than a translation unit because the suite's source glob matches
// *.cpp. Needs no JSON library.
#ifndef SESH_AI_TESTS_UI_MAIN_THREAD_SIGN_IN_TEST_DOUBLES_H
#define SESH_AI_TESTS_UI_MAIN_THREAD_SIGN_IN_TEST_DOUBLES_H

#include <cctype>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <auth/secret_string.h>
#include <auth/token_manager.h>
#include <entry/extension_settings.h>
#include <transport/schema_validator.h>
#include <ui/bridge_publishers.h>
#include <ui/login_page_presenter.h>
#include <ui/main_thread_sign_in.h>
#include <ui/sign_in_view.h>
#include <ui/ui_host.h>

namespace sesh_ai::tests {

	// See the file comment.
	class TextBridgePayloadValidator final : public transport::PayloadSchemaValidator<std::string> {
	public:
		transport::SchemaValidationOutcome validate_against(
			std::string_view schema_path,
			const std::string& payload) override
		{
			validated_schema_paths.emplace_back(schema_path);

			transport::SchemaValidationOutcome outcome;
			outcome.schema_path = std::string{schema_path};

			if (schema_path == ui::panel_sign_in_schema_path) {
				outcome.valid = is_empty_object(payload);

				if (!outcome.valid) {
					outcome.errors.emplace_back("the payload is not the empty object");
				}

				return outcome;
			}

			outcome.valid = !refuse_sign_in_state;

			if (!outcome.valid) {
				outcome.errors.emplace_back("/state: the test refused this view");
			}

			return outcome;
		}

		static bool is_empty_object(std::string_view text)
		{
			std::string compact;

			for (const char character : text) {
				if (std::isspace(static_cast<unsigned char>(character)) == 0) {
					compact.push_back(character);
				}
			}

			return compact == "{}";
		}

		bool refuse_sign_in_state = false;
		std::vector<std::string> validated_schema_paths;
	};

	// CEF as a recorder.
	class RecordingSignInBrowserHost final : public ui::BrowserHost {
	public:
		struct PublishedMessage {
			std::string message_name;
			std::string serialized_json;
		};

		bool create_browser(const std::string& local_asset_url) override
		{
			created_urls.push_back(local_asset_url);

			return true;
		}

		bool navigate(const std::string& absolute_url) override
		{
			navigated_urls.push_back(absolute_url);

			return true;
		}

		bool post_message_to_javascript(
			const std::string& message_name,
			const std::string& serialized_json) override
		{
			published.push_back(PublishedMessage{message_name, serialized_json});

			return true;
		}

		void close_browser() override {}
		void shut_down_cef() override {}

		std::vector<std::string> payloads_of(std::string_view message_name) const
		{
			std::vector<std::string> payloads;

			for (const PublishedMessage& message : published) {
				if (message.message_name == message_name) {
					payloads.push_back(message.serialized_json);
				}
			}

			return payloads;
		}

		std::vector<std::string> created_urls;
		std::vector<std::string> navigated_urls;
		std::vector<PublishedMessage> published;
	};

	// The UI Host's sink. `panel:sign_in` does not come through here in these tests;
	// they call the gate directly, as the dispatcher sink does.
	class RefusingDispatcherSink final : public ui::DispatcherSink {
	public:
		bool accept_message_from_javascript(const ui::BridgeMessage&) override { return false; }
	};

	inline std::vector<entry::SettingProblem> one_setting_problem()
	{
		return {
			entry::SettingProblem{
				entry::SettingProblemKind::missing,
				entry::extension_setting_name(entry::ExtensionSetting::cognito_client_id)
			}
		};
	}

	// One view per state, as the Network Worker builds them.
	inline ui::SignInView sign_in_view_in(ui::SignInViewState state)
	{
		using auth::authentication_state;

		switch (state) {
		case ui::SignInViewState::signed_out:
			return ui::build_sign_in_view(authentication_state::signed_out, std::nullopt, {});
		case ui::SignInViewState::awaiting_sign_in:
			return ui::build_sign_in_view(authentication_state::awaiting_redirect, std::nullopt, {});
		case ui::SignInViewState::exchanging_code:
			return ui::build_sign_in_view(authentication_state::exchanging_code, std::nullopt, {});
		case ui::SignInViewState::signed_in:
			return ui::build_sign_in_view(authentication_state::signed_in, std::nullopt, {});
		case ui::SignInViewState::refreshing:
			return ui::build_sign_in_view(authentication_state::refreshing, std::nullopt, {});
		case ui::SignInViewState::failed:
			return ui::build_sign_in_view(
				authentication_state::failed,
				auth::sign_in_failure::cancelled_or_refused,
				{}
			);
		case ui::SignInViewState::not_configured:
			return ui::build_sign_in_view(authentication_state::signed_out, std::nullopt, one_setting_problem());
		}

		return ui::SignInView{};
	}

	// The whole main-thread end, over the recorders above.
	class MainThreadSignInHarness {
	public:
		explicit MainThreadSignInHarness(std::vector<entry::SettingProblem> setting_problems = {})
			: ui_host{browser_host, dispatcher_sink},
			sign_in_slot{[this] { ++publication_requests; }},
			main_thread_sign_in{
				sign_in_slot,
				ui_host,
				panel_browser_presence,
				dependencies(std::move(setting_problems)),
				[this] { ++publication_requests; }
			}
		{
		}

		MainThreadSignInHarness(const MainThreadSignInHarness&) = delete;
		MainThreadSignInHarness& operator=(const MainThreadSignInHarness&) = delete;
		MainThreadSignInHarness(MainThreadSignInHarness&&) = delete;
		MainThreadSignInHarness& operator=(MainThreadSignInHarness&&) = delete;

		// `UiHost::create_browser`, then `OnAfterCreated`.
		void create_browser()
		{
			const ui::LocalAssetUrlResult entry_point = ui::build_local_asset_url("/opt/sesh-ai/ui", "index.html");

			ui_host.create_browser(entry_point.url);
			main_thread_sign_in.observe_panel_browser_presence(true);
		}

		// `OnBeforeClose`, then `OnAfterCreated` for the browser that replaces it.
		void close_and_reopen_dock()
		{
			main_thread_sign_in.observe_panel_browser_presence(false);
			main_thread_sign_in.publish();
			main_thread_sign_in.observe_panel_browser_presence(true);
		}

		void worker_writes(ui::SignInViewState state) { sign_in_slot.write_view(sign_in_view_in(state)); }

		ui::SignInPublicationReport publish() { return main_thread_sign_in.publish(); }

		bool click_sign_in(std::string_view payload = "{}")
		{
			return main_thread_sign_in.accept_panel_sign_in(payload);
		}

		std::size_t sign_in_state_messages() const
		{
			return browser_host.payloads_of(ui::sign_in_state_bridge_message_name).size();
		}

		RecordingSignInBrowserHost browser_host;
		RefusingDispatcherSink dispatcher_sink;
		TextBridgePayloadValidator validator;
		ui::UiHost ui_host;
		ui::PanelBrowserPresence panel_browser_presence;

		std::size_t begin_sign_in_posts = 0;
		std::vector<std::string> posted_redirects;
		// What `write_log_line` received: something that did not work.
		std::vector<std::string> log_lines;
		// What `write_information_line` received: routine lines.
		std::vector<std::string> information_lines;
		std::size_t publication_requests = 0;

		ui::SignInSlot sign_in_slot;
		ui::MainThreadSignIn main_thread_sign_in;

	private:
		ui::MainThreadSignInDependencies dependencies(std::vector<entry::SettingProblem> setting_problems)
		{
			ui::MainThreadSignInDependencies built;

			built.bridge_payload_validator = &validator;
			built.post_begin_sign_in = [this] { ++begin_sign_in_posts; };
			built.post_redirect_observed = [this](auth::secret_string redirect_url) {
				posted_redirects.push_back(redirect_url.reveal());
			};
			built.write_log_line = [this](std::string_view line) { log_lines.emplace_back(line); };
			built.write_information_line = [this](std::string_view line) { information_lines.emplace_back(line); };
			built.setting_problems = std::move(setting_problems);

			return built;
		}
	};

}

#endif
